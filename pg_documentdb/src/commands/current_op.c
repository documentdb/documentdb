
/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/commands/current_op.c
 *
 * The command and aggregation entry points share CurrentOpAggregateCore:
 * collect and enrich activity on each node, merge the BSON replies, then add
 * coordinator-owned queued/failed index builds. Relation OIDs, locks, and
 * progress views must be resolved on the node owning the activity.
 *
 * Backend admission, logical command identity, and progress are independent:
 * admitting a backend does not supply the namespace/index metadata needed
 * for result filtering. In particular, background unique validation runs in
 * the job session after physical creation has finished on a helper connection.
 *-------------------------------------------------------------------------
 */
#include <math.h>
#include <postgres.h>
#include <executor/spi.h>
#include <fmgr.h>
#include <funcapi.h>
#include <utils/builtins.h>
#include <utils/lsyscache.h>
#include <utils/tuplestore.h>
#include <catalog/namespace.h>
#include <catalog/pg_am_d.h>

#include "io/bson_core.h"
#include "metadata/index.h"
#include "metadata/metadata_cache.h"
#include "utils/documentdb_errors.h"
#include "utils/feature_counter.h"
#include "utils/hashset_utils.h"
#include "utils/version_utils.h"
#include "utils/query_utils.h"
#include "commands/parse_error.h"
#include "commands/commands_common.h"
#include "commands/diagnostic_commands_common.h"
#include "io/bson_set_returning_functions.h"
#include "metadata/collection.h"
#include "metadata/index.h"
#include "utils/guc_utils.h"
#include "index_am/index_am_utils.h"
#include "commands/diagnostic_commands.h"


/*
 * Options shared by the aggregation stage and command adapter. allUsers and
 * idleCursors are parsed but do not implement user filtering or separate cursor
 * enumeration here. idleConnections and idleSessions jointly control whether
 * non-active activity is retained; they do not select separate session types.
 */
typedef struct
{
	/* Show ops from all users */
	bool allUsers;

	/* Show ops from idle connections */
	bool idleConnections;

	/* Show ops from idle cursors */
	bool idleCursors;

	/* Show ops from idle sessions */
	bool idleSessions;

	/* Show ops from only current node */
	bool localOps;
} CurrentOpOptions;

typedef enum
{
	MAINTENANCE_PROGRESS_NONE = 0,
	MAINTENANCE_PROGRESS_VACUUM,
	MAINTENANCE_PROGRESS_ANALYZE
} MaintenanceProgressType;

typedef enum
{
	CURRENT_OP_COMMAND_VALUE_COLLECTION = 0,
	CURRENT_OP_COMMAND_VALUE_DATABASE,
	CURRENT_OP_COMMAND_VALUE_ONE,
	CURRENT_OP_COMMAND_VALUE_ZERO
} CurrentOpCommandValueType;

typedef struct
{
	const char *queryPrefix;
	const char *commandName;
	const char *queryType;
	CurrentOpCommandValueType valueType;
} CurrentOpCommandMapping;


/*
 * Wrapper holding a single activity in a worker.
 */
typedef struct
{
	/* the state field from pg_stat_activity */
	const char *state;

	/* The query string from pg_stat_activity */
	const char *query;

	/* the seconds since Epoch */
	int64 queryStart;

	/* Seconds that the command is running */
	int secsRunning;

	/* The operationId associated with this specific operation */
	const char *operationId;

	/* The raw mongo table (if it could be determined) */
	char *rawMongoTable;

	/* The wait_event_type in the pg_stat_activity */
	const char *waitEventType;

	/* The postgres PID for the operation */
	int64 statPid;

	/* The global pid for the operation */
	int64 globalPid;

	/* The seconds since the backend last state change */
	int64 state_change_since;

	/* The shard_id of the entity running this activity */
	int32 shardId;

	/* The backend type for the process */
	const char *backendType;

	/* The leader PID if this is a worker */
	int64 leaderPid;

	/* collection name determined from the table name */
	const char *processedMongoCollection;

	/* collection name determined from the table name */
	const char *processedMongoDatabase;

	/* During processing, whether or not to add index build stats */
	bool processedBuildIndexStatProgress;

	/* Progress type for a raw table maintenance command. */
	MaintenanceProgressType maintenanceProgressType;

	/* Progress phase reported by PostgreSQL. */
	const char *maintenanceProgressPhase;

	/* Number of heap or sample blocks processed. */
	int64 maintenanceBlocksDone;

	/* Total number of heap or sample blocks. */
	int64 maintenanceBlocksTotal;

	int64 maintenanceStatsComputed;
	int64 maintenanceStatsTotal;
	int64 maintenanceDeadTuples;
	int64 maintenanceIndexVacuumCount;

	/* Index spec for running create Index */
	IndexSpec *indexSpec;

	/* Index reported by pg_stat_progress_create_index. */
	Oid progressIndexOid;
} SingleWorkerActivity;

PG_FUNCTION_INFO_V1(command_current_op);
PG_FUNCTION_INFO_V1(command_current_op_command);
PG_FUNCTION_INFO_V1(command_current_op_worker);
PG_FUNCTION_INFO_V1(command_current_op_aggregation);

static pgbson * BuildAggregateSpecFromCommandSpec(pgbson *commandSpec,
												  pgbson **filterSpec);
static void CurrentOpAggregateCore(pgbson *spec, TupleDesc descriptor,
								   Tuplestorestate *tupleStore);
static void PopulateCurrentOpOptions(pgbson *bson, CurrentOpOptions *options);
static void MergeWorkerBsons(List *workerBsons, TupleDesc descriptor,
							 Tuplestorestate *tupleStore);
static pgbson * CurrentOpWorkerCore(void *spec);
static List * WorkerGetBaseActivities(void);
static void WriteBaseBackupActivities(pgbson_array_writer *activitiesWriter);
static void WriteOneActivityToDocument(SingleWorkerActivity *activity,
									   pgbson_writer *singleActivityWriter);
static const char * WriteCommandAndGetQueryType(const char *query,
												SingleWorkerActivity *activity,
												pgbson_writer *commandWriter);
static const char * WriteMappedCommand(const char *query,
									   SingleWorkerActivity *activity,
									   pgbson_writer *commandWriter,
									   const CurrentOpCommandMapping *mappings,
									   int mappingCount);
static void DetectMongoCollection(SingleWorkerActivity *activity);
static IndexSpec * GetIndexSpecForShardedCreateIndexQuery(SingleWorkerActivity *activity);
static IndexSpec * GetIndexSpecForIndexName(const char *relationName,
											SingleWorkerActivity *activity);
static void AddIndexBuilds(TupleDesc descriptor, Tuplestorestate *tupleStore);
static const char * WriteIndexBuildProgressAndGetMessage(SingleWorkerActivity *activity,
														 pgbson_writer *writer);
static const char * WriteMaintenanceProgressAndGetMessage(SingleWorkerActivity *activity,
														  pgbson_writer *writer);
static void WriteGlobalPidOfLockingProcess(SingleWorkerActivity *activity,
										   pgbson_writer *writer);
static void WriteIndexSpec(SingleWorkerActivity *activity, pgbson_writer *commandWriter);

extern char *CurrentOpApplicationName;
extern bool CurrentOpAddSqlCommand;

static const CurrentOpCommandMapping ApiCommandMappings[] = {
	{ ".update(", "update", "update", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".insert(", "insert", "insert", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".delete(", "delete", "remove", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".cursor_get_more(", "getMore", "getmore", CURRENT_OP_COMMAND_VALUE_ZERO },
	{ ".find_cursor_first_page(", "find", "query",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".find_and_modify(", "findAndModify", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".aggregate_cursor_first_page(", "aggregate", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ "_catalog.bson_aggregation_pipeline(", "aggregate", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".count_query(", "count", "command", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".distinct_query(", "distinct", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".list_collections_cursor_first_page(", "listCollections", "command",
	  CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".list_indexes_cursor_first_page(", "listIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".create_indexes(", "createIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".drop_indexes(", "dropIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".drop_indexes_concurrently(", "dropIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".coll_stats(", "collStats", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".create_collection_view(", "create", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".coll_mod(", "collMod", "command", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".shard_collection(", "shardCollection", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".drop_collection(", "drop", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".drop_database(", "dropDatabase", "command",
	  CURRENT_OP_COMMAND_VALUE_DATABASE },
	{ ".compact(", "compact", "command", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".validate(", "validate", "command", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".list_databases(", "listDatabases", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".insert_txn_proc(", "insert", "insert", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".update_txn_proc(", "update", "update", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".delete_txn_proc(", "delete", "remove", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".insert_bulk(", "insert", "insert", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".update_bulk(", "update", "update", CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".get_more(", "getMore", "getmore", CURRENT_OP_COMMAND_VALUE_ZERO },
	{ ".command_list_indexes_cursor_first_page(", "listIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".create_indexes_background(", "createIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".check_build_index_status(", "createIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".create_user(", "createUser", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".update_user(", "updateUser", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".drop_user(", "dropUser", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".users_info(", "usersInfo", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".reshard_collection(", "reshardCollection", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".unshard_collection(", "unshardCollection", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".rename_collection(", "renameCollection", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".kill_op(", "killOp", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".db_stats(", "dbStats", "command", CURRENT_OP_COMMAND_VALUE_DATABASE },
	{ ".connection_status(", "connectionStatus", "command",
	  CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".create_role(", "createRole", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".update_role(", "updateRole", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".drop_role(", "dropRole", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".roles_info(", "rolesInfo", "command", CURRENT_OP_COMMAND_VALUE_ONE },
	{ ".re_index(", "reIndex", "command", CURRENT_OP_COMMAND_VALUE_COLLECTION },
};

static const CurrentOpCommandMapping ApiInternalCommandMappings[] = {
	{ ".update_one(", "update", "workerCommand",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".insert_one(", "insert", "workerCommand",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".delete_one(", "delete", "workerCommand",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".create_indexes_non_concurrently(", "createIndexes", "command",
	  CURRENT_OP_COMMAND_VALUE_COLLECTION },
	{ ".delete_cursors(", "killCursors", "command", CURRENT_OP_COMMAND_VALUE_ONE },
};


/* Single node scenario - the global_pid can be assumed to be just the one for the coordinator */
char *DistributedOperationsQuery =
	"SELECT *, (" SINGLE_NODE_ID_STR
	" + pid)::int8 as global_pid, FALSE as worker_query, 0 AS groupid FROM pg_stat_activity";

/* Similar in logic to the distributed node-id calculation */
const char *FirstLockingPidQuery =
	"SELECT array_agg( (($2 / " SINGLE_NODE_ID_STR ") * " SINGLE_NODE_ID_STR
	") + pid::integer) FROM unnest(pg_blocking_pids($1::integer)) pid LIMIT 1";

/*
 * Normalize vacuum, analyze, and full-vacuum progress for a local PID. Preserve
 * the existing output name num_dead_tuples across the PG17 counter rename.
 * The selected row determines the current maintenance phase, which can differ
 * from the initial SQL classification while VACUUM ANALYZE advances.
 */
static const char *MaintenanceProgressQuery =
	"SELECT maintenance_type, phase, blocks_done, blocks_total,"
	" stats_computed, stats_total, num_dead_tuples, index_vacuum_count FROM ("
	" SELECT 'vacuum'::text AS maintenance_type, phase,"
	" heap_blks_scanned::bigint AS blocks_done,"
	" heap_blks_total::bigint AS blocks_total,"
	" 0::bigint AS stats_computed, 0::bigint AS stats_total,"
#if PG_VERSION_NUM >= 170000
	" num_dead_item_ids::bigint AS num_dead_tuples,"
#else
	" num_dead_tuples::bigint,"
#endif
	" index_vacuum_count::bigint"
	" FROM pg_catalog.pg_stat_progress_vacuum WHERE pid = $1"
	" UNION ALL"
	" SELECT 'analyze'::text, phase, sample_blks_scanned::bigint,"
	" sample_blks_total::bigint, ext_stats_computed::bigint,"
	" ext_stats_total::bigint, 0::bigint, 0::bigint"
	" FROM pg_catalog.pg_stat_progress_analyze WHERE pid = $1"
	" UNION ALL"
	" SELECT 'vacuum'::text, phase, heap_blks_scanned::bigint,"
	" heap_blks_total::bigint, 0::bigint, 0::bigint, 0::bigint, 0::bigint"
	" FROM pg_catalog.pg_stat_progress_cluster WHERE pid = $1"
	") progress LIMIT 1";


/* Application name of any distributed operation schedulers. */
char *DistributedApplicationNamePrefix = NULL;

/*
 * Command wrapper for CurrentOp. Tracks feature counter usage
 * and simply calls the common logic.
 * TODO: Deprecate this once the service doesn't depend on it.
 */
Datum
command_current_op_command(PG_FUNCTION_ARGS)
{
	ReportFeatureUsage(FEATURE_COMMAND_CURRENTOP);

	TupleDesc descriptor;
	Tuplestorestate *tupleStore = SetupBsonTuplestore(fcinfo, &descriptor);

	CurrentOpAggregateCore(PG_GETARG_PGBSON(0), descriptor, tupleStore);

	PG_RETURN_VOID();
}


Datum
command_current_op(PG_FUNCTION_ARGS)
{
	return current_op(PG_GETARG_PGBSON(0));
}


/*
 * Apply command predicates after collecting operation documents. An active/ns
 * predicate filters the response, not the backend admission query. COALESCE
 * preserves an empty inprog array when no operation matches.
 */
Datum
current_op(pgbson *commandSpec)
{
	ReportFeatureUsage(FEATURE_COMMAND_CURRENTOP);

	pgbson *filterSpec = NULL;
	pgbson *aggregateSpec = BuildAggregateSpecFromCommandSpec(commandSpec, &filterSpec);

	/* Now write the response */
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	StringInfo str = makeStringInfo();
	appendStringInfo(str,
					 "WITH currentOpQuery AS (SELECT %s.current_op_aggregation($1) AS document), "
					 "currentOpResponse AS (SELECT COALESCE(array_agg(document), '{}') AS \"inprog\", "
					 " 1::float AS \"ok\" FROM currentOpQuery WHERE $2 IS NULL OR document OPERATOR(%s.@@) $2) "
					 " SELECT %s.row_get_bson(currentOpResponse) FROM currentOpResponse",
					 ApiInternalSchemaNameV2, ApiCatalogSchemaName, CoreSchemaName);

	Oid argTypes[2] = { BsonTypeId(), BsonTypeId() };
	Datum argValues[2] = { PointerGetDatum(aggregateSpec), PointerGetDatum(filterSpec) };
	char argNulls[2] = { ' ', ' ' };
	if (filterSpec == NULL)
	{
		argNulls[1] = 'n';
	}

	bool readOnly = true;
	bool isNull = false;
	Datum result = ExtensionExecuteQueryWithArgsViaSPI(str->data, 2, argTypes, argValues,
													   argNulls, readOnly, SPI_OK_SELECT,
													   &isNull);
	if (isNull)
	{
		ereport(ERROR, (errmsg(
							"Unexpected - currentOp internal query returned a null response")));
	}

	PG_RETURN_DATUM(result);
}


/*
 * Aggregation top level function for CurrentOp.
 * Returns the set of commands as an SRF.
 */
Datum
command_current_op_aggregation(PG_FUNCTION_ARGS)
{
	TupleDesc descriptor;
	Tuplestorestate *tupleStore = SetupBsonTuplestore(fcinfo, &descriptor);

	CurrentOpAggregateCore(PG_GETARG_PGBSON(0), descriptor, tupleStore);
	PG_RETURN_VOID();
}


/*
 * EntryPoint for currentOp inside the worker nodes.
 * This collects the raw data on a per-command basis and posts
 * it to the coordinator. Note that we need to do this in the worker
 * since pg_class, pg_locks etc are not replicated tables and so they
 * need to be joined between pg_stat_activity on the node.
 * The processed rows are sent back to the coordinator as a single BSON.
 */
Datum
command_current_op_worker(PG_FUNCTION_ARGS)
{
	pgbson *currentOpSpec = PG_GETARG_PGBSON(0);

	pgbson *response = RunWorkerDiagnosticLogic(&CurrentOpWorkerCore, currentOpSpec);

	PG_RETURN_POINTER(response);
}


/*
 * Collect live activity locally or across nodes before adding synthetic queue
 * entries once on the coordinator. localOps changes activity collection only;
 * it does not omit the coordinator's queued and failed index-build records.
 */
static void
CurrentOpAggregateCore(pgbson *spec, TupleDesc descriptor,
					   Tuplestorestate *tupleStore)
{
	CurrentOpOptions options = { 0 };
	PopulateCurrentOpOptions(spec, &options);

	List *workerBsons = NIL;
	if (options.localOps)
	{
		workerBsons = list_make1(CurrentOpWorkerCore(spec));
	}
	else
	{
		int numValues = 1;
		Datum values[1] = { PointerGetDatum(spec) };
		Oid types[1] = { BsonTypeId() };
		workerBsons = RunQueryOnAllServerNodes("CurrentOp", values, types, numValues,
											   command_current_op_worker,
											   ApiToApiInternalSchemaName,
											   "current_op_worker");
	}

	MergeWorkerBsons(workerBsons, descriptor, tupleStore);

	/* The index queue and build status only needs to run on the coordinator
	 * run this only here.
	 */
	AddIndexBuilds(descriptor, tupleStore);
}


/*
 * Parse boolean-like options without implying full support for their semantics.
 * backtrace is accepted and ignored; see CurrentOpOptions for parsed-only fields.
 */
static void
PopulateCurrentOpOptions(pgbson *spec, CurrentOpOptions *options)
{
	bson_iter_t currentOpIter;
	PgbsonInitIterator(spec, &currentOpIter);
	while (bson_iter_next(&currentOpIter))
	{
		const char *path = bson_iter_key(&currentOpIter);
		const bson_value_t *value = bson_iter_value(&currentOpIter);
		EnsureTopLevelFieldIsBooleanLike(path, &currentOpIter);

		bool valueBool = BsonValueAsBool(value);
		if (strcmp(path, "allUsers") == 0)
		{
			options->allUsers = valueBool;
		}
		else if (strcmp(path, "idleConnections") == 0)
		{
			options->idleConnections = valueBool;
		}
		else if (strcmp(path, "idleCursors") == 0)
		{
			options->idleCursors = valueBool;
		}
		else if (strcmp(path, "idleSessions") == 0)
		{
			options->idleSessions = valueBool;
		}
		else if (strcmp(path, "localOps") == 0)
		{
			options->localOps = valueBool;
		}
		else if (strcmp(path, "backtrace") == 0)
		{
			/* ignore*/
		}
	}
}


/*
 * Append worker activities without deduplicating related job/helper/parallel
 * processes or promising row order. Consumers must select the desired identity
 * and progress phase rather than assuming the first active row is their build.
 * Worker errors fail the request instead of returning a successful partial view.
 */
static void
MergeWorkerBsons(List *workerBsons, TupleDesc descriptor, Tuplestorestate *tupleStore)
{
	ListCell *workerCell;
	foreach(workerCell, workerBsons)
	{
		pgbson *workerBson = lfirst(workerCell);
		bson_iter_t workerIter;
		PgbsonInitIterator(workerBson, &workerIter);

		int errorCode = 0;
		const char *errorMessage = NULL;
		while (bson_iter_next(&workerIter))
		{
			const char *key = bson_iter_key(&workerIter);
			if (strcmp(key, ErrCodeKey) == 0)
			{
				errorCode = BsonValueAsInt32(bson_iter_value(&workerIter));
			}
			else if (strcmp(key, ErrMsgKey) == 0)
			{
				const char *string = bson_iter_utf8(&workerIter, NULL);
				errorMessage = pstrdup(string);
			}
			else if (strcmp(key, "activities") == 0)
			{
				bson_iter_t activityIter;
				if (bson_iter_recurse(&workerIter, &activityIter))
				{
					while (bson_iter_next(&activityIter))
					{
						pgbson *docBson = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																			  &
																			  activityIter));

						Datum tupleValue[1] = { PointerGetDatum(docBson) };
						bool nulls[1] = { false };
						tuplestore_putvalues(tupleStore, descriptor, tupleValue, nulls);
					}
				}
			}
			else
			{
				ereport(ERROR, (errmsg("unknown field received from currentOp worker %s",
									   key)));
			}
		}

		if (errorMessage != NULL)
		{
			errorCode = errorCode == 0 ? ERRCODE_DOCUMENTDB_INTERNALERROR : errorCode;
			ereport(ERROR, (errcode(errorCode), errmsg("Error running currentOp: %s",
													   errorMessage)));
		}
	}
}


/*
 * Enrich activity before sending it to the coordinator: progress and relation
 * catalogs are node-local. Omit version-refresh traffic and, unless either idle
 * option is enabled, non-active sessions. Activity and progress are separate
 * samples, so an operation may finish before its counters are read.
 */
static pgbson *
CurrentOpWorkerCore(void *specPointer)
{
	pgbson *spec = (pgbson *) specPointer;
	CurrentOpOptions options = { 0 };
	PopulateCurrentOpOptions(spec, &options);

	List *activities = WorkerGetBaseActivities();

	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	pgbson_array_writer childWriter;
	PgbsonWriterStartArray(&writer, "activities", 10, &childWriter);

	ListCell *cell;
	foreach(cell, activities)
	{
		SingleWorkerActivity *activity = lfirst(cell);

		if (!options.idleConnections && !options.idleSessions &&
			strcmp(activity->state, "active") != 0)
		{
			/* Skip inactive sessions if not requested */
			continue;
		}

		if (activity->query != NULL &&
			IsVersionRefreshQueryString(activity->query))
		{
			/* Skip version refresh query calls */
			continue;
		}

		/* by default we would want to just send the activity up - but we really
		 * need to post-process the activity here. This is because things like
		 * index progress need to be handled fully on the worker (the tables aren't
		 * distributed).
		 */
		pgbson_writer singleActivityWriter;
		PgbsonArrayWriterStartDocument(&childWriter, &singleActivityWriter);
		WriteOneActivityToDocument(activity, &singleActivityWriter);
		PgbsonArrayWriterEndDocument(&childWriter, &singleActivityWriter);
	}

	list_free_deep(activities);

	WriteBaseBackupActivities(&childWriter);

	PgbsonWriterEndArray(&writer, &childWriter);
	return PgbsonWriterGetPgbson(&writer);
}


/*
 * Base backups are node-wide replication operations, independent of collection
 * sessions and application-name filtering. Do not assign PID-derived identities.
 */
static void
WriteBaseBackupActivities(pgbson_array_writer *activitiesWriter)
{
	MemoryContext callerContext = CurrentMemoryContext;
	SPI_connect();

	const bool readOnly = true;
	int status = SPI_execute(
		"SELECT phase, backup_total, backup_streamed "
		"FROM pg_catalog.pg_stat_progress_basebackup", readOnly, 0);
	if (status != SPI_OK_SELECT)
	{
		ereport(ERROR, (errmsg("Could not read base backup progress: %s",
							   SPI_result_code_string(status))));
	}

	MemoryContextSwitchTo(callerContext);
	for (uint64 row = 0; row < SPI_processed; row++)
	{
		CHECK_FOR_INTERRUPTS();
		HeapTuple tuple = SPI_tuptable->vals[row];
		TupleDesc descriptor = SPI_tuptable->tupdesc;
		pgbson_writer activityWriter;
		PgbsonArrayWriterStartDocument(activitiesWriter, &activityWriter);
		const bool isActive = true;
		PgbsonWriterAppendBool(&activityWriter, "active", 6, isActive);
		PgbsonWriterAppendUtf8(&activityWriter, "type", 4, "op");
		PgbsonWriterAppendUtf8(&activityWriter, "op", 2, "basebackup");

		pgbson_writer progressWriter;
		PgbsonWriterStartDocument(&activityWriter, "basebackup", 10, &progressWriter);
		bool isNull;
		Datum phase = SPI_getbinval(tuple, descriptor, 1, &isNull);
		if (isNull)
		{
			PgbsonWriterAppendNull(&progressWriter, "phase", 5);
		}
		else
		{
			PgbsonWriterAppendUtf8(&progressWriter, "phase", 5,
								   TextDatumGetCString(phase));
		}

		Datum backupTotal = SPI_getbinval(tuple, descriptor, 2, &isNull);
		if (isNull)
		{
			PgbsonWriterAppendNull(&progressWriter, "backup_total", 12);
		}
		else
		{
			PgbsonWriterAppendInt64(&progressWriter, "backup_total", 12,
									DatumGetInt64(backupTotal));
		}

		Datum backupStreamed = SPI_getbinval(tuple, descriptor, 3, &isNull);
		if (isNull)
		{
			PgbsonWriterAppendNull(&progressWriter, "backup_streamed", 15);
		}
		else
		{
			PgbsonWriterAppendInt64(&progressWriter, "backup_streamed", 15,
									DatumGetInt64(backupStreamed));
		}
		PgbsonWriterEndDocument(&activityWriter, &progressWriter);
		PgbsonArrayWriterEndDocument(activitiesWriter, &activityWriter);
	}

	SPI_finish();
}


/*
 * Collect local activity, one candidate collection from its locks, and index
 * progress. The lock lookup is not an enumeration of every collection touched.
 *
 * SELECT positions are a contract with the numbered SPI_getbinval calls below:
 * append selectors and extract them in matching attribute order. opid combines
 * global_pid with query-start microseconds; the PID alone identifies a backend,
 * not a particular query executed by a reused session.
 */
static List *
WorkerGetBaseActivities(void)
{
	/* Now that we're on the worker node, first get the query of operations */

	/* This is similar to the original currentOp query in SQL (Pre 1.9 )
	 * Add new fields to the end of the selectors only */
	StringInfo queryInfo = makeStringInfo();
	appendStringInfoString(queryInfo,
						   " SELECT "
						   " pa.query AS query, "
						   " pa.pid::bigint AS stat_pid, "
						   " pa.state AS state, "
						   " pa.global_pid::bigint AS global_pid, "
						   " collectionRawName AS mongo_collection_raw, "
						   " EXTRACT(epoch FROM pa.query_start)::bigint AS query_start, "
						   " EXTRACT(epoch FROM now() - pa.query_start)::bigint AS secs_running, "
						   " pa.wait_event_type AS wait_event_type, "
						   " pa.global_pid || ':' || (EXTRACT(epoch FROM pa.query_start) * 1000000)::numeric(20,0) AS op_id, "
						   " EXTRACT(epoch FROM now() - pa.state_change)::bigint AS state_change_since, "
						   " pa.groupid AS shard_id, "
						   " pa.backend_type AS backend_type, "
						   " pa.leader_pid::bigint AS leaderPid, "
						   " index_progress.pid IS NOT NULL AS has_index_build_progress, "
						   " index_progress.index_relid AS progress_index_oid "
						   " FROM (");

	appendStringInfoString(queryInfo, DistributedOperationsQuery);

	/* To get the collections associated with the command join with locks */
	appendStringInfoString(queryInfo, ") pa LEFT JOIN lateral "
									  " ( "
									  "	SELECT c.relname::text AS collectionRawName "
									  "	FROM pg_locks pl "
									  "	JOIN pg_class c ON (pl.relation = c.oid) "
									  "	JOIN pg_namespace nsp ON (c.relnamespace = nsp.oid) ");

	appendStringInfo(queryInfo,
					 "	WHERE nsp.nspname = '%s' AND c.relkind = 'r' AND pl.pid = pa.pid LIMIT 1",
					 ApiDataSchemaName);

	appendStringInfo(queryInfo,
					 " ) e2 ON true "
					 " LEFT JOIN pg_stat_progress_create_index index_progress ON index_progress.pid = pa.pid "
					 " WHERE (NOT query LIKE '%%%s.current_op%%') ",
					 ApiToApiInternalSchemaName);

	/*
	 * Keep background-build admission on the existing application-name path:
	 * the job sets CurrentOpApplicationName around its core work. Admitting any
	 * backend merely because it has index progress would broaden this filter
	 * to unrelated indexes, and still would not recover logical command identity.
	 * Automatic maintenance instead requires a current-database data relation.
	 */
	if (CurrentOpApplicationName != NULL &&
		strlen(CurrentOpApplicationName) > 0)
	{
		appendStringInfo(queryInfo,
						 " AND (application_name = '%s' OR application_name LIKE '%%%s'",
						 CurrentOpApplicationName, GetExtensionApplicationName());

		if (DistributedApplicationNamePrefix != NULL)
		{
			appendStringInfo(queryInfo,
							 " OR (application_name LIKE '%s%%' AND worker_query AND state != 'idle')",
							 DistributedApplicationNamePrefix);
		}

		appendStringInfoString(queryInfo,
							   " OR (pa.backend_type = 'autovacuum worker'"
							   " AND pa.datname = current_database()"
							   " AND collectionRawName IS NOT NULL)) ");
	}

	List *workerActivities = NIL;
	SPIParseOpenOptions parseOptions =
	{
		.read_only = true,
		.cursorOptions = 0,
		.params = NULL
	};

	/* Activities and retained strings must survive cursor fetches and SPI_finish. */
	MemoryContext priorMemoryContext = CurrentMemoryContext;
	SPI_connect();

	Portal currentOpPortal = SPI_cursor_parse_open("pgstatsportal", queryInfo->data,
												   &parseOptions);
	bool hasData = true;

	while (hasData)
	{
		SPI_cursor_fetch(currentOpPortal, true, 1);

		hasData = SPI_processed >= 1;
		if (!hasData)
		{
			break;
		}

		bool isNull;
		MemoryContext spiContext = NULL;
		SingleWorkerActivity *activity = MemoryContextAllocZero(priorMemoryContext,
																sizeof(
																	SingleWorkerActivity));

		/* Get Query (Attr 1)*/
		Datum resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
										  SPI_tuptable->tupdesc, 1,
										  &isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->query = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}
		else
		{
			activity->query = "";
		}

		/* stat_pid (Attr 2) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 2,
									&isNull);
		if (!isNull)
		{
			activity->statPid = DatumGetInt64(resultDatum);
		}

		/* state (Attr 3) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 3,
									&isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->state = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}
		else
		{
			activity->state = "unknown";
		}

		/* GlobalPid (Attr 4 ) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 4,
									&isNull);
		if (!isNull)
		{
			activity->globalPid = DatumGetInt64(resultDatum);
		}

		/* CollectionNameRaw (attr 5) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 5,
									&isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->rawMongoTable = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}
		else
		{
			activity->rawMongoTable = NULL;
		}

		/* Query_Start (Attr 6) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 6,
									&isNull);
		if (!isNull)
		{
			activity->queryStart = DatumGetInt64(resultDatum);
		}

		/* secs_running (Attr 7) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 7,
									&isNull);
		if (!isNull)
		{
			activity->secsRunning = DatumGetInt64(resultDatum);
		}

		/* wait_event_type (Attr 8) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 8,
									&isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->waitEventType = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}
		else
		{
			activity->waitEventType = "";
		}

		/* op_id (Attr 9) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 9,
									&isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->operationId = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}
		else
		{
			activity->operationId = "";
		}

		/* state_change_since (Attr 10) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 10,
									&isNull);
		if (!isNull)
		{
			activity->state_change_since = DatumGetInt64(resultDatum);
		}

		/* shard_id (Attr 11) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 11,
									&isNull);
		if (!isNull)
		{
			activity->shardId = DatumGetInt32(resultDatum);
		}

		/* backend_type (Attr 12) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 12,
									&isNull);
		if (!isNull)
		{
			spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->backendType = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}

		/* leader_pid (Attr 13) */
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 13,
									&isNull);
		if (!isNull)
		{
			activity->leaderPid = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 14,
									&isNull);
		if (!isNull)
		{
			activity->processedBuildIndexStatProgress = DatumGetBool(resultDatum);
		}

		/* progress_index_oid (Attr 15) */
		Datum progressIndexDatum = SPI_getbinval(SPI_tuptable->vals[0],
												 SPI_tuptable->tupdesc, 15, &isNull);
		Oid progressIndexOid = isNull ? InvalidOid : DatumGetObjectId(progressIndexDatum);

		/*
		 * Interpret progress OIDs locally under the current-database assumption.
		 * SQL catalog scans can hide physical indexes, so use the native lookup
		 * and the cached data-namespace accessor instead of another catalog join.
		 */
		if (OidIsValid(progressIndexOid) &&
			get_rel_namespace(progressIndexOid) != ApiDataNamespaceOid())
		{
			progressIndexOid = InvalidOid;
		}
		activity->progressIndexOid = progressIndexOid;

		spiContext = MemoryContextSwitchTo(priorMemoryContext);
		workerActivities = lappend(workerActivities, activity);
		MemoryContextSwitchTo(spiContext);
	}

	SPI_cursor_close(currentOpPortal);
	SPI_finish();

	return workerActivities;
}


/*
 * Resolve logical identity before command classification. Namespace, command,
 * and running time describe active queries; idle rows report time since state
 * change instead. currentOpTime derives from query start, not sampling time.
 *
 * op_prefix is the global backend PID used for blocker correlation, whereas
 * opid also identifies the query start. leaderOpPattern remains a local leader
 * PID, not a complete opid. Index progress takes precedence over maintenance
 * progress, and raw SQL is emitted only when CurrentOpAddSqlCommand is enabled.
 */
static void
WriteOneActivityToDocument(SingleWorkerActivity *workerActivity,
						   pgbson_writer *singleActivityWriter)
{
	DetectMongoCollection(workerActivity);

	char *shardId = psprintf("shard_%d", workerActivity->shardId);
	PgbsonWriterAppendUtf8(singleActivityWriter, "shard", 5, shardId);
	bool isActive = false;
	const char *type = "unknown";
	if (strcmp(workerActivity->state, "active") == 0)
	{
		isActive = true;
		type = "op";
	}
	else if (strcmp(workerActivity->state, "idle") == 0)
	{
		type = "idleSession";
	}
	else if (strcmp(workerActivity->state, "idle in transaction") == 0)
	{
		/* We mark these differently to provide info to the user */
		type = "idleSessionInTransaction";
	}
	else if (strcmp(workerActivity->state, "idle in transaction (aborted)") == 0)
	{
		/* We mark these differently to provide info to the user */
		type = "idleSessionInTransaction";
	}

	PgbsonWriterAppendBool(singleActivityWriter, "active", 6, isActive);
	PgbsonWriterAppendUtf8(singleActivityWriter, "type", 4, type);

	PgbsonWriterAppendUtf8(singleActivityWriter, "opid", 4, workerActivity->operationId);

	/* report the globalPid so that we can track locks back to this process */
	PgbsonWriterAppendInt64(singleActivityWriter, "op_prefix", 9,
							workerActivity->globalPid);


	if (workerActivity->backendType != NULL &&
		strcmp(workerActivity->backendType, "parallel worker") == 0)
	{
		PgbsonWriterAppendBool(singleActivityWriter, "parallelWorker", 14, true);
	}

	if (workerActivity->leaderPid != 0)
	{
		PgbsonWriterAppendInt64(singleActivityWriter, "leaderOpPattern", 14,
								workerActivity->leaderPid);
	}

	if (isActive)
	{
		/* ns is only valid for an active query. */
		int databaseNameLength = strlen(workerActivity->processedMongoDatabase);
		if (databaseNameLength > 0)
		{
			char mongoNamespace[MAX_NAMESPACE_NAME_LENGTH] = { 0 };
			memcpy(mongoNamespace, workerActivity->processedMongoDatabase,
				   databaseNameLength);

			int collectionLength = strlen(workerActivity->processedMongoCollection);
			if (collectionLength > 0)
			{
				mongoNamespace[databaseNameLength] = '.';
			}

			memcpy(&mongoNamespace[databaseNameLength + 1],
				   workerActivity->processedMongoCollection, collectionLength);
			PgbsonWriterAppendUtf8(singleActivityWriter, "ns", 2, mongoNamespace);
		}

		bson_value_t stagingValue = { 0 };
		if (workerActivity->queryStart > 0)
		{
			stagingValue.value_type = BSON_TYPE_DATE_TIME;
			stagingValue.value.v_datetime = workerActivity->queryStart * 1000;
			PgbsonWriterAppendValue(singleActivityWriter, "currentOpTime", 13,
									&stagingValue);
		}

		PgbsonWriterAppendInt64(singleActivityWriter, "secs_running", 12,
								workerActivity->secsRunning);

		pgbson_writer commandDocumentWriter;
		PgbsonWriterStartDocument(singleActivityWriter, "command", 7,
								  &commandDocumentWriter);

		const char *queryType = WriteCommandAndGetQueryType(workerActivity->query,
															workerActivity,
															&commandDocumentWriter);
		PgbsonWriterEndDocument(singleActivityWriter, &commandDocumentWriter);
		PgbsonWriterAppendUtf8(singleActivityWriter, "op", 2, queryType);
	}
	else if (workerActivity->state_change_since > 0)
	{
		PgbsonWriterAppendInt64(singleActivityWriter, "secs_idle", 9,
								workerActivity->state_change_since);
	}

	bool waitingForLock = false;
	if (strcmp(workerActivity->waitEventType, "Lock") == 0 ||
		strcmp(workerActivity->waitEventType, "Extension") == 0 ||
		strcmp(workerActivity->waitEventType, "LWLock") == 0)
	{
		waitingForLock = true;
	}

	PgbsonWriterAppendBool(singleActivityWriter, "waitingForLock", 14, waitingForLock);

	/* If we can extract it get the locking process (to help recover if needed) */
	if (waitingForLock)
	{
		WriteGlobalPidOfLockingProcess(workerActivity, singleActivityWriter);
	}

	if (CurrentOpAddSqlCommand)
	{
		/* If the command requested the SQL command, add it */
		PgbsonWriterAppendUtf8(singleActivityWriter, "sql", 3, workerActivity->query);
	}

	/* If the command requested logging index build progress, query and log it */
	if (workerActivity->processedBuildIndexStatProgress && workerActivity->statPid > 0)
	{
		pgbson_writer progressWriter;
		PgbsonWriterStartDocument(singleActivityWriter, "progress", 8, &progressWriter);
		const char *message = WriteIndexBuildProgressAndGetMessage(workerActivity,
																   &progressWriter);
		PgbsonWriterEndDocument(singleActivityWriter, &progressWriter);

		if (message != NULL)
		{
			PgbsonWriterAppendUtf8(singleActivityWriter, "msg", 3, message);
		}
	}
	else if (workerActivity->maintenanceProgressType != MAINTENANCE_PROGRESS_NONE)
	{
		pgbson_writer progressWriter;
		PgbsonWriterStartDocument(singleActivityWriter, "progress", 8, &progressWriter);
		const char *message = WriteMaintenanceProgressAndGetMessage(workerActivity,
																	&progressWriter);
		PgbsonWriterEndDocument(singleActivityWriter, &progressWriter);
		PgbsonWriterAppendUtf8(singleActivityWriter, "msg", 3, message);
	}
}


/*
 * Gets the command name and details for a command executing in the
 * API schema
 */
static const char *
DetectApiSchemaCommand(const char *topLevelQuery, const char *schemaName,
					   SingleWorkerActivity *activity,
					   pgbson_writer *commandWriter)
{
	const char *namespaceQuery = strstr(topLevelQuery, schemaName);
	if (namespaceQuery == NULL)
	{
		return NULL;
	}

	const char *query = namespaceQuery + strlen(schemaName);
	return WriteMappedCommand(query, activity, commandWriter, ApiCommandMappings,
							  lengthof(ApiCommandMappings));
}


/*
 * Gets the command name and details for a command executing in the
 * API internal schema
 */
static const char *
DetectApiInternalSchemaCommand(const char *topLevelQuery, const char *schemaName,
							   SingleWorkerActivity *activity,
							   pgbson_writer *commandWriter)
{
	const char *namespaceQuery = strstr(topLevelQuery, schemaName);
	if (namespaceQuery == NULL)
	{
		return NULL;
	}

	const char *query = namespaceQuery + strlen(schemaName);
	return WriteMappedCommand(query, activity, commandWriter,
							  ApiInternalCommandMappings,
							  lengthof(ApiInternalCommandMappings));
}


/*
 * Map a recognized function prefix to its command key, value kind, and op type.
 * The value kind preserves collection/database names versus numeric sentinels;
 * this is prefix recognition, not general SQL parsing.
 */
static const char *
WriteMappedCommand(const char *query, SingleWorkerActivity *activity,
				   pgbson_writer *commandWriter,
				   const CurrentOpCommandMapping *mappings, int mappingCount)
{
	for (int index = 0; index < mappingCount; index++)
	{
		const CurrentOpCommandMapping *mapping = &mappings[index];
		if (strncmp(query, mapping->queryPrefix, strlen(mapping->queryPrefix)) != 0)
		{
			continue;
		}

		switch (mapping->valueType)
		{
			case CURRENT_OP_COMMAND_VALUE_COLLECTION:
			{
				PgbsonWriterAppendUtf8(commandWriter, mapping->commandName,
									   strlen(mapping->commandName),
									   activity->processedMongoCollection);
				break;
			}

			case CURRENT_OP_COMMAND_VALUE_DATABASE:
			{
				PgbsonWriterAppendUtf8(commandWriter, mapping->commandName,
									   strlen(mapping->commandName),
									   activity->processedMongoDatabase);
				break;
			}

			case CURRENT_OP_COMMAND_VALUE_ONE:
			{
				PgbsonWriterAppendInt64(commandWriter, mapping->commandName,
										strlen(mapping->commandName), 1);
				break;
			}

			case CURRENT_OP_COMMAND_VALUE_ZERO:
			{
				PgbsonWriterAppendInt64(commandWriter, mapping->commandName,
										strlen(mapping->commandName), 0);
				break;
			}
		}

		return mapping->queryType;
	}

	return NULL;
}


/*
 * Parses the "query" of the pg_stat_activity and returns the top level "op"
 * for that query. Also updates the "command" document for the operation in the
 * writer.
 * Note that beyond standard commands, we add a "workerCommand" type for internal
 * queries e.g. the actual CREATE INDEX or ALTER TABLE, or the update_one calls.
 *
 * Preserve precedence: recognized EXPLAIN/API commands win over physical SQL
 * and the progress-based fallback. A progress row must not relabel collMod.
 * TODO: Can we figure out a way to do a binary search for this code?
 */
static const char *
WriteCommandAndGetQueryType(const char *query, SingleWorkerActivity *activity,
							pgbson_writer *commandWriter)
{
	if (strncmp(query, "EXPLAIN ", 8) == 0 &&
		(strstr(query, "_catalog.bson_aggregation_find") != NULL ||
		 strstr(query, "_catalog.bson_aggregation_pipeline") != NULL ||
		 strstr(query, "_catalog.bson_aggregation_count") != NULL ||
		 strstr(query, "_catalog.bson_aggregation_distinct") != NULL))
	{
		PgbsonWriterAppendUtf8(commandWriter, "explain", 7,
							   activity->processedMongoCollection);
		return "command";
	}

	/* Check for a command on the top level API namespace */
	const char *commandName = DetectApiSchemaCommand(query, ApiSchemaName, activity,
													 commandWriter);
	if (commandName != NULL)
	{
		return commandName;
	}

	/* Also check for ApiSchemaNameV2 explicitly */
	if (strcmp(ApiSchemaName, ApiSchemaNameV2) != 0)
	{
		commandName = DetectApiSchemaCommand(query, ApiSchemaNameV2, activity,
											 commandWriter);
		if (commandName != NULL)
		{
			return commandName;
		}
	}

	commandName = DetectApiInternalSchemaCommand(query, ApiInternalSchemaName, activity,
												 commandWriter);
	if (commandName != NULL)
	{
		return commandName;
	}

	/* Also check for ApiSchemaNameV2 explicitly */
	if (strcmp(ApiInternalSchemaName, DocumentDBApiInternalSchemaName) != 0)
	{
		commandName = DetectApiInternalSchemaCommand(query,
													 DocumentDBApiInternalSchemaName,
													 activity,
													 commandWriter);
		if (commandName != NULL)
		{
			return commandName;
		}
	}

	const char *compactCommandName =
		activity->backendType != NULL &&
		strcmp(activity->backendType, "autovacuum worker") == 0 ?
		"autocompact" : "compact";

	if (strstr(query, "CREATE INDEX") != NULL ||
		strstr(query, "CREATE  INDEX") != NULL)
	{
		WriteIndexSpec(activity, commandWriter);
		activity->processedBuildIndexStatProgress = true;
		return "workerCommand";
	}
	else if (strstr(query, "DROP INDEX") != NULL ||
			 strstr(query, "DROP  INDEX") != NULL)
	{
		PgbsonWriterAppendUtf8(commandWriter, "dropIndexes", 11,
							   activity->processedMongoCollection);
		return "workerCommand";
	}
	else if (strstr(query, "ALTER TABLE") != NULL &&
			 strstr(query, "ADD CONSTRAINT") != NULL)
	{
		WriteIndexSpec(activity, commandWriter);
		PgbsonWriterAppendBool(commandWriter, "unique", 6, true);
		activity->processedBuildIndexStatProgress = true;
		return "workerCommand";
	}
	else if (strstr(query, "REINDEX") != NULL)
	{
		PgbsonWriterAppendUtf8(commandWriter, "reIndex", 7,
							   activity->processedMongoCollection);
		activity->processedBuildIndexStatProgress = true;
		return "workerCommand";
	}
	else if (strstr(query, "VACUUM") != NULL)
	{
		PgbsonWriterAppendUtf8(commandWriter, compactCommandName,
							   strlen(compactCommandName),
							   activity->processedMongoCollection);
		if (strstr(query, "VACUUM FULL") != NULL)
		{
			PgbsonWriterAppendUtf8(commandWriter, "mode", 4, "full");
		}
		else if (strstr(query, "ANALYZE") != NULL)
		{
			PgbsonWriterAppendUtf8(commandWriter, "mode", 4, "updateStats");
			activity->maintenanceProgressType = MAINTENANCE_PROGRESS_ANALYZE;
		}

		if (activity->maintenanceProgressType == MAINTENANCE_PROGRESS_NONE)
		{
			activity->maintenanceProgressType = MAINTENANCE_PROGRESS_VACUUM;
		}
		return "workerCommand";
	}
	else if (strstr(query, "ANALYZE") != NULL)
	{
		PgbsonWriterAppendUtf8(commandWriter, compactCommandName,
							   strlen(compactCommandName),
							   activity->processedMongoCollection);
		PgbsonWriterAppendUtf8(commandWriter, "mode", 4, "updateStats");
		activity->maintenanceProgressType = MAINTENANCE_PROGRESS_ANALYZE;
		return "workerCommand";
	}
	else
	{
		/*
		 * Unique validation can leave the background job call as its query,
		 * with no CREATE INDEX text. Require resolved index metadata as well as
		 * progress so an arbitrary progress row is not a collection command.
		 */
		if (activity->processedBuildIndexStatProgress && activity->indexSpec != NULL)
		{
			WriteIndexSpec(activity, commandWriter);
			return "workerCommand";
		}

		return "command";
	}
}


/*
 * Resolve logical names from collection metadata, not from activity SQL.
 * During background validation, the progress index can recover collection and
 * index identity even when the lock-based relation lookup found nothing.
 * A name alone is insufficient: the index must resolve through our metadata.
 */
static void
DetectMongoCollection(SingleWorkerActivity *activity)
{
	activity->processedMongoDatabase = "";
	activity->processedMongoCollection = "";
	if (OidIsValid(activity->progressIndexOid))
	{
		activity->indexSpec = GetIndexSpecForIndexName(get_rel_name(
														   activity->progressIndexOid),
													   activity);
	}

	if (activity->rawMongoTable == NULL &&
		(strstr(activity->query, "CREATE INDEX") != NULL))
	{
		/* Get Index Spec for sharded create index query, for this activity->rawMongoTable could be null */
		IndexSpec *spec = GetIndexSpecForShardedCreateIndexQuery(activity);
		if (spec != NULL)
		{
			activity->indexSpec = spec;
		}
	}

	/* No raw collection found */
	if (activity->rawMongoTable == NULL ||
		strlen(activity->rawMongoTable) < 11 ||
		strncmp(activity->rawMongoTable, "documents_", 10) != 0)
	{
		return;
	}

	uint64 collectionId = (uint64) atoll(&activity->rawMongoTable[10]);
	if (collectionId == 0)
	{
		return;
	}

	const MongoCollection *collection = GetMongoCollectionByColId(collectionId, NoLock);
	if (collection != NULL)
	{
		activity->processedMongoDatabase = collection->name.databaseName;
		activity->processedMongoCollection = collection->name.collectionName;
	}
}


/*
 * GetIndexSpecForShardedCreateIndexQuery gets index_spec and collection_name for sharded CREATE INDEX query
 *  TODO: Remove citus dependency here.
 */
static IndexSpec *
GetIndexSpecForShardedCreateIndexQuery(SingleWorkerActivity *activity)
{
	ArrayType *indexAmIdsArray = NULL;
	int preloadedIndexAmCount = 4;

	/* Size of indexAmIdsDatum should be = (preloadedIndexAmCount + preloadedIndexAmCount)*/
	Datum indexAmIdsDatum[9] = { 0 };
	indexAmIdsDatum[0] = RumIndexAmId();
	indexAmIdsDatum[1] = PgVectorHNSWIndexAmId();
	indexAmIdsDatum[2] = PgVectorIvfFlatIndexAmId();
	indexAmIdsDatum[3] = GIST_AM_OID;

	/* TODO - Add diskann index am id */

	int arraySize = preloadedIndexAmCount + SetDynamicIndexAmOidsAndGetCount(
		indexAmIdsDatum, preloadedIndexAmCount);

	indexAmIdsArray = construct_array(indexAmIdsDatum, arraySize, OIDOID,
									  sizeof(Oid), true,
									  TYPALIGN_INT);

	StringInfo cmdStr = makeStringInfo();
	appendStringInfo(cmdStr,
					 "SELECT pc.relname::text AS relation_name FROM pg_stat_activity psa LEFT JOIN pg_locks pl ON psa.pid = pl.pid LEFT JOIN pg_class pc ON pl.relation = pc.oid WHERE psa.application_name = 'citus_internal gpid=%ld' AND pc.relam = ANY($1) LIMIT 1",
					 activity->globalPid);

	int argCount = 1;
	Oid argTypes[1] = { OIDARRAYOID };
	Datum argValues[1] = { PointerGetDatum(indexAmIdsArray) };
	char argNulls[1] = { ' ' };

	bool readOnly = true;
	bool isNull;
	Datum result = ExtensionExecuteQueryWithArgsViaSPI(cmdStr->data, argCount, argTypes,
													   argValues,
													   argNulls,
													   readOnly, SPI_OK_SELECT, &isNull);
	if (isNull)
	{
		return NULL;
	}
	char *relationName = text_to_cstring(DatumGetTextP(result));

	return GetIndexSpecForIndexName(relationName, activity);
}


/*
 * Share physical index-name decoding between helper-connection discovery and
 * progress-index discovery. Names may include a shard suffix; a dropped relation
 * can yield NULL. Do not require the logical index to be valid yet, since that
 * is only recorded after the build and unique validation complete.
 */
static IndexSpec *
GetIndexSpecForIndexName(const char *relationName, SingleWorkerActivity *activity)
{
	int indexId = 0;
	int prefixLength = strlen(DOCUMENT_DATA_TABLE_INDEX_NAME_FORMAT_PREFIX);

	if (relationName == NULL ||
		strncmp(relationName, DOCUMENT_DATA_TABLE_INDEX_NAME_FORMAT_PREFIX,
				prefixLength) != 0)
	{
		return NULL;
	}

	/* relationName = documents_rum_index_497_102044 or documents_rum_index_497 */
	relationName += prefixLength;
	const char *underscore = strchr(relationName, '_');

	char *numEndPointer = NULL;
	int parsedIndexId = (int) strtol(relationName, &numEndPointer, 10);

	if (numEndPointer == underscore || numEndPointer == NULL || *numEndPointer == '\0')
	{
		indexId = parsedIndexId;
	}
	else
	{
		return NULL;
	}

	IndexDetails *detail = IndexIdGetIndexDetails(indexId);

	/* assign right value to rawMongoTable */
	if (detail != NULL)
	{
		activity->rawMongoTable = (char *) palloc(NAMEDATALEN);
		snprintf(activity->rawMongoTable, NAMEDATALEN, DOCUMENT_DATA_TABLE_NAME_FORMAT,
				 detail->collectionId);

		return &(detail->indexSpec);
	}

	return NULL;
}


/*
 * Add coordinator-owned queued/failed create-index records as inactive
 * operations with index metadata and a status message. These are synthetic
 * records, not the live in-progress build: they have neither a PID-derived opid
 * nor progress counters and cannot substitute for observing unique validation.
 */
static void
AddIndexBuilds(TupleDesc descriptor, Tuplestorestate *tupleStore)
{
	/* This can be cleaned up to be better - but not in the current iteration */
	StringInfo queryInfo = makeStringInfo();
	appendStringInfo(queryInfo, " SELECT "
								" coll.database_name AS database_name, "
								" coll.collection_name AS collection_name, "
								" ci.index_spec AS index_spec, "
								" iq.index_cmd_status AS status, "
								" COALESCE(iq.comment::text, '') AS comment, "
								" coll.database_name || '.' || coll.collection_name AS ns "
								" FROM %s AS iq "
								" JOIN %s.collection_indexes AS ci ON (iq.index_id = ci.index_id) "
								" JOIN %s.collections AS coll ON (ci.collection_id = coll.collection_id) "
								" WHERE iq.cmd_type = 'C' AND ( "
								" iq.index_cmd_status IN (1, 3) "
								" )", GetIndexQueueName(), ApiCatalogSchemaName,
					 ApiCatalogSchemaName);

	SPIParseOpenOptions parseOptions =
	{
		.read_only = true,
		.cursorOptions = 0,
		.params = NULL
	};
	MemoryContext priorMemoryContext = CurrentMemoryContext;
	SPI_connect();

	Portal currentOpPortal = SPI_cursor_parse_open("failedIndexesPortal", queryInfo->data,
												   &parseOptions);
	bool hasData = true;
	while (hasData)
	{
		SPI_cursor_fetch(currentOpPortal, true, 1);

		hasData = SPI_processed >= 1;
		if (!hasData)
		{
			break;
		}

		bool isNull;
		AttrNumber databaseAttr = 1;
		Datum resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
										  SPI_tuptable->tupdesc, databaseAttr,
										  &isNull);
		if (isNull)
		{
			continue;
		}

		char *databaseName = TextDatumGetCString(SPI_datumTransfer(resultDatum, false,
																   -1));

		AttrNumber collectionAttr = 2;
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, collectionAttr,
									&isNull);
		if (isNull)
		{
			continue;
		}

		char *collectionName = TextDatumGetCString(SPI_datumTransfer(resultDatum, false,
																	 -1));

		AttrNumber indexSpecAttr = 3;
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, indexSpecAttr,
									&isNull);
		if (isNull)
		{
			continue;
		}

		IndexSpec *indexSpec = DatumGetIndexSpec(SPI_datumTransfer(resultDatum, false,
																   -1));

		AttrNumber statusAttr = 4;
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, statusAttr,
									&isNull);
		int32 status = DatumGetInt32(resultDatum);

		AttrNumber commentAttr = 5;
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, commentAttr,
									&isNull);
		char *comment = TextDatumGetCString(SPI_datumTransfer(resultDatum, false, -1));

		AttrNumber nsAttr = 6;
		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, nsAttr,
									&isNull);
		char *ns = TextDatumGetCString(SPI_datumTransfer(resultDatum, false, -1));

		char *msg = "";
		if (status == IndexCmdStatus_Failed)
		{
			pgbson *bsonDoc;
			if (IsBsonHexadecimalString(comment))
			{
				bsonDoc = PgbsonInitFromHexadecimalString(comment);
			}
			else
			{
				bsonDoc = PgbsonInitFromJson(comment);
			}

			const char *path = "err_msg";
			bson_iter_t pathIterator;
			if (PgbsonInitIteratorAtPath(bsonDoc, path, &pathIterator))
			{
				const bson_value_t *value = bson_iter_value(&pathIterator);
				msg = psprintf(
					"Index build failed with error '%s', Index build will be retried",
					value->value.v_utf8.str);
			}
		}
		else if (status == IndexCmdStatus_Inprogress)
		{
			msg = "Index build failed, Index build will be retried";
		}
		else if (status == IndexCmdStatus_Queued)
		{
			msg =
				"The index build is currently queued";
		}

		pgbson_writer finalWriter;
		PgbsonWriterInit(&finalWriter);
		PgbsonWriterAppendUtf8(&finalWriter, "shard", 5, "defaultShard");
		PgbsonWriterAppendUtf8(&finalWriter, "op", 2, "command");

		pgbson_writer commandWriter;
		PgbsonWriterStartDocument(&finalWriter, "command", 7, &commandWriter);
		WriteIndexSpecAsCurrentOpCommand(&commandWriter, databaseName, collectionName,
										 indexSpec);
		PgbsonWriterEndDocument(&finalWriter, &commandWriter);
		PgbsonWriterAppendUtf8(&finalWriter, "type", 4, "op");
		PgbsonWriterAppendUtf8(&finalWriter, "msg", 3, msg);
		PgbsonWriterAppendBool(&finalWriter, "active", 6, false);
		PgbsonWriterAppendUtf8(&finalWriter, "ns", 2, ns);
		pgbson *activity = PgbsonWriterGetPgbson(&finalWriter);

		MemoryContext spiContext = MemoryContextSwitchTo(priorMemoryContext);
		Datum values[1] = { PointerGetDatum(activity) };
		bool nulls[1] = { false };
		tuplestore_putvalues(tupleStore, descriptor, values, nulls);
		MemoryContextSwitchTo(spiContext);
	}

	SPI_cursor_close(currentOpPortal);
	SPI_finish();
}


static const char *
PhaseToUserMessage(const char *phaseString)
{
	if (strcmp(phaseString, "initializing") == 0)
	{
		return "Initializing index.";
	}
	else if (strcmp(phaseString, "building index: initializing") == 0)
	{
		return "Initializing index";
	}
	else if (strcmp(phaseString, "waiting for old snapshots") == 0)
	{
		return "Index is waiting for commands to reach snapshot threshold.";
	}
	else if (strstr(phaseString, "waiting for") != NULL)
	{
		return "Index is waiting for other concurrent commands.";
	}
	else if (strcmp(phaseString, "building index") == 0)
	{
		return "Building index.";
	}
	else if (strstr(phaseString, "index validation") != NULL)
	{
		return "Validating index.";
	}
	else if (strstr(phaseString, "scanning table") != NULL)
	{
		return "Scanning Table (building index).";
	}
	else if (strstr(phaseString, "sorting tuples (workers)") != NULL)
	{
		return "Concurrently Sorting tuples (building index).";
	}
	else if (strstr(phaseString, "sorting tuples") != NULL)
	{
		return "Sorting tuples (building index).";
	}
	else if (strstr(phaseString, "merging tuples (workers)") != NULL)
	{
		return "Concurrently merging tuples on workers (building index).";
	}
	else if (strstr(phaseString, "merging tuples") != NULL)
	{
		return "Merging tuples into index (building index).";
	}
	else if (strstr(phaseString, "writing WAL files") != NULL)
	{
		return "Writing WAL files (building index).";
	}
	else if (strstr(phaseString, "finalizing index") != NULL)
	{
		return "Finalizing index build.";
	}
	else if (strcmp(phaseString, "cleaning up") == 0)
	{
		return "Cleaning up.";
	}
	else if (strcmp(phaseString, "concurrent cleanup") == 0)
	{
		return "Concurrent cleanup.";
	}
	else if (strcmp(phaseString, "finalizing") == 0)
	{
		return "Finalizing.";
	}
	else if (strcmp(phaseString, "aborting") == 0)
	{
		return "Aborting.";
	}
	else if (strcmp(phaseString, "waiting for workers to join") == 0)
	{
		return "Waiting for workers to join.";
	}
	else if (strcmp(phaseString, "waiting for worker to finish") == 0)
	{
		return "Waiting for worker to finish.";
	}
	else if (strcmp(phaseString, "waiting for worker to start") == 0)
	{
		return "Awaiting initialization of worker process.";
	}
	else if (strcmp(phaseString, "waiting for worker to abort") == 0)
	{
		return "Waiting for worker to abort.";
	}
	else if (strcmp(phaseString, "waiting for worker to finalize") == 0)
	{
		return "Waiting for worker to finalize.";
	}
	else if (strcmp(phaseString, "waiting for worker to clean up") == 0)
	{
		return "Waiting for worker to clean up.";
	}
	else if (strcmp(phaseString, "(null)") == 0)
	{
		return "(null)";
	}
	else
	{
		ereport(WARNING, (errmsg("Index build is in an unknown phase %s",
								 phaseString)));
		return "Index is in an unknown phase";
	}
}


/*
 * Collect progress for the global operation, not just one local PID: a build
 * may use several helper connections. Preserve those records in progress.builds
 * and translate their phases for both the array and the top-level message.
 * Raw index-validation phases map to "Validating index.", not table-building
 * phases. A fast-path validation can finish without publishing a table walk.
 * Zero totals omit percentages rather than dividing by zero.
 * TODO: Remove citus dependency here.
 */
static const char *
WriteIndexBuildProgressAndGetMessage(SingleWorkerActivity *activity,
									 pgbson_writer *writer)
{
	/* For multi-shard operations like create index that uses multiple connections per node, we could see multiple entries in citus_stat_activity with same global_pid but different pids on same node. We should check for global_pid here */
	StringInfo str = makeStringInfo();

	/* NULLIF(blocks_total) ensures that "Progress" is NULL if blocks_total is 0 so we don't get div by zero errors and row_get_bson skips the field. */
	appendStringInfoString(str,
						   "WITH c1 AS (SELECT phase, command LIKE '%%CONCURRENTLY%%' AS concurrent, blocks_done, blocks_total, (blocks_done * 100.0 / NULLIF(blocks_total, 0)) AS \"Progress\", "
						   " tuples_done, tuples_total, "
						   " tuples_done AS \"terms_done\", tuples_total AS \"terms_total\", "
						   " (tuples_done * 100.0 / NULLIF(tuples_total, 0)) AS \"terms_progress\", ");

	if (DefaultInlineWriteOperations)
	{
		/* Match the distributed set up to say a single node has a global pid of node 1 + PID (Similar to citus logic) */
		appendStringInfoString(str,
							   " (" SINGLE_NODE_ID_STR
							   " + current_locker_pid)::int8 AS \"Waiting on op_prefix\""
							   " FROM pg_stat_progress_create_index WHERE ("
							   SINGLE_NODE_ID_STR " + pid)::int8 = $1), ");
	}
	else
	{
		appendStringInfoString(str,
							   " pg_catalog.citus_calculate_gpid(pg_catalog.citus_nodeid_for_gpid($1), current_locker_pid::integer) AS \"Waiting on op_prefix\""
							   " FROM pg_stat_progress_create_index WHERE pid IN (SELECT process_id FROM pg_catalog.get_all_active_transactions() WHERE global_pid = $1)), ");
	}

	appendStringInfo(str,
					 " c2 AS (SELECT %s.row_get_bson(c1) AS document FROM c1) "
					 " SELECT %s.bson_array_agg(c2.document, '') FROM c2", CoreSchemaName,
					 ApiCatalogSchemaName);

	Oid argTypes[1] = { INT8OID };
	Datum argValues[1] = {
		Int64GetDatum(activity->globalPid)
	};
	char argNulls[1] = { ' ' };
	bool readOnly = true;

	bool isNull = false;
	Datum result = ExtensionExecuteQueryWithArgsViaSPI(str->data, 1, argTypes, argValues,
													   argNulls,
													   readOnly, SPI_OK_SELECT, &isNull);
	if (isNull)
	{
		return "";
	}

	pgbson *resultBson = DatumGetPgBson(result);
	pgbsonelement resultElement;
	bson_iter_t arrayIter;
	PgbsonToSinglePgbsonElement(resultBson, &resultElement);

	if (resultElement.bsonValue.value_type != BSON_TYPE_ARRAY)
	{
		/* somehow we didn't get an array */
		return "";
	}

	BsonValueInitIterator(&resultElement.bsonValue, &arrayIter);

	/* Phase */
	StringInfo messageInfo = makeStringInfo();

	pgbson_array_writer progress_elem_writer;
	PgbsonWriterStartArray(writer, "builds", 6, &progress_elem_writer);
	while (bson_iter_next(&arrayIter))
	{
		/* Should be documents */
		bson_iter_t subDocument;
		if (BSON_ITER_HOLDS_DOCUMENT(&arrayIter) &&
			bson_iter_recurse(&arrayIter, &subDocument))
		{
			pgbson_writer singleWriter;
			PgbsonArrayWriterStartDocument(&progress_elem_writer, &singleWriter);
			while (bson_iter_next(&subDocument))
			{
				const char *key = bson_iter_key(&subDocument);
				if (strcmp(key, "phase") == 0)
				{
					uint32_t length;
					const char *phaseString = bson_iter_utf8(&subDocument, &length);
					const char *userString = PhaseToUserMessage(phaseString);
					appendStringInfo(messageInfo, "%s,", userString);
					PgbsonWriterAppendUtf8(&singleWriter, "phase", 5, userString);
				}
				else
				{
					PgbsonWriterAppendValue(&singleWriter, key, strlen(key),
											bson_iter_value(&subDocument));
				}
			}

			PgbsonArrayWriterEndDocument(&progress_elem_writer, &singleWriter);
		}
	}
	PgbsonWriterEndArray(writer, &progress_elem_writer);

	return messageInfo->data;
}


/*
 * Maintenance uses fields directly under progress, unlike progress.builds for
 * indexes. Vacuum emits dead-item/index-vacuum counters; analyze emits extended
 * statistics counters. Keep the existing capitalized Progress percentage key.
 * If the operation has not published a phase, report waiting to start with the
 * zero-initialized counters rather than inventing completed work.
 */
static const char *
WriteMaintenanceProgressAndGetMessage(SingleWorkerActivity *activity,
									  pgbson_writer *writer)
{
	Oid argTypes[1] = { INT4OID };
	Datum argValues[1] = { Int32GetDatum(activity->statPid) };
	char argNulls[1] = { ' ' };
	MemoryContext priorMemoryContext = CurrentMemoryContext;

	SPI_connect();
	int spiResult = SPI_execute_with_args(MaintenanceProgressQuery, 1, argTypes,
										  argValues, argNulls, true, 1);
	if (spiResult != SPI_OK_SELECT)
	{
		ereport(ERROR, (errmsg("Failed to get maintenance progress")));
	}

	if (SPI_processed > 0)
	{
		bool isNull;
		Datum resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
										  SPI_tuptable->tupdesc, 1, &isNull);
		if (!isNull)
		{
			MemoryContext spiContext = MemoryContextSwitchTo(priorMemoryContext);
			char *maintenanceType = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
			activity->maintenanceProgressType = strcmp(maintenanceType, "vacuum") == 0 ?
												MAINTENANCE_PROGRESS_VACUUM :
												MAINTENANCE_PROGRESS_ANALYZE;
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 2, &isNull);
		if (!isNull)
		{
			MemoryContext spiContext = MemoryContextSwitchTo(priorMemoryContext);
			activity->maintenanceProgressPhase = TextDatumGetCString(resultDatum);
			MemoryContextSwitchTo(spiContext);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 3, &isNull);
		if (!isNull)
		{
			activity->maintenanceBlocksDone = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 4, &isNull);
		if (!isNull)
		{
			activity->maintenanceBlocksTotal = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 5, &isNull);
		if (!isNull)
		{
			activity->maintenanceStatsComputed = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 6, &isNull);
		if (!isNull)
		{
			activity->maintenanceStatsTotal = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 7, &isNull);
		if (!isNull)
		{
			activity->maintenanceDeadTuples = DatumGetInt64(resultDatum);
		}

		resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
									SPI_tuptable->tupdesc, 8, &isNull);
		if (!isNull)
		{
			activity->maintenanceIndexVacuumCount = DatumGetInt64(resultDatum);
		}
	}
	SPI_finish();

	const char *operationName =
		activity->maintenanceProgressType == MAINTENANCE_PROGRESS_VACUUM ?
		"Vacuum" : "Analyze";
	const char *phase = activity->maintenanceProgressPhase == NULL ?
						"waiting to start" : activity->maintenanceProgressPhase;

	PgbsonWriterAppendUtf8(writer, "phase", 5, phase);
	PgbsonWriterAppendInt64(writer, "blocks_done", 11, activity->maintenanceBlocksDone);
	PgbsonWriterAppendInt64(writer, "blocks_total", 12,
							activity->maintenanceBlocksTotal);
	if (activity->maintenanceProgressType == MAINTENANCE_PROGRESS_ANALYZE)
	{
		PgbsonWriterAppendInt64(writer, "statsComputed", 13,
								activity->maintenanceStatsComputed);
		PgbsonWriterAppendInt64(writer, "statsTotal", 10,
								activity->maintenanceStatsTotal);
	}
	else
	{
		PgbsonWriterAppendInt64(writer, "num_dead_tuples", 15,
								activity->maintenanceDeadTuples);
		PgbsonWriterAppendInt64(writer, "index_vacuum_count", 18,
								activity->maintenanceIndexVacuumCount);
	}
	if (activity->maintenanceBlocksTotal > 0)
	{
		double progress = activity->maintenanceBlocksDone * 100.0 /
						  activity->maintenanceBlocksTotal;
		PgbsonWriterAppendDouble(writer, "Progress", 8, progress);
	}

	return psprintf("%s progress: %s.", operationName, phase);
}


/*
 * Correlate local blocking PIDs with global op_prefix values. waitingForLock
 * also covers Extension/LWLock waits that need not yield a blocker here.
 * writeConflicts is the returned blocker-array length, not a cumulative count
 * of conflicting writes; locking_op_prefixes is not a list of complete opids.
 */
static void
WriteGlobalPidOfLockingProcess(SingleWorkerActivity *activity, pgbson_writer *writer)
{
	Oid argTypes[2] = { INT8OID, INT8OID };
	Datum argValues[2] = {
		Int64GetDatum(activity->statPid), Int64GetDatum(activity->globalPid)
	};
	char argNulls[2] = { ' ', ' ' };
	bool readOnly = true;

	bool isNull = false;
	Datum result = ExtensionExecuteQueryWithArgsViaSPI(FirstLockingPidQuery, 2, argTypes,
													   argValues,
													   argNulls,
													   readOnly, SPI_OK_SELECT, &isNull);

	if (isNull)
	{
		return;
	}

	ArrayType *val_array = DatumGetArrayTypeP(result);

	Datum *val_datums;
	bool *val_is_null_marker;
	int val_count;

	deconstruct_array(val_array,
					  ARR_ELEMTYPE(val_array), sizeof(int64), true, TYPALIGN_INT,
					  &val_datums, &val_is_null_marker, &val_count);

	PgbsonWriterAppendInt32(writer, "writeConflicts", 14, val_count);

	pgbson_array_writer arrayWriter;
	PgbsonWriterStartArray(writer, "locking_op_prefixes", 19, &arrayWriter);

	for (int i = 0; i < val_count; i++)
	{
		if (!val_is_null_marker[i])
		{
			bson_value_t arrayValue = { 0 };
			arrayValue.value_type = BSON_TYPE_INT64;
			arrayValue.value.v_int64 = DatumGetInt64(val_datums[i]);
			PgbsonArrayWriterWriteValue(&arrayWriter, &arrayValue);
		}
	}

	PgbsonWriterEndArray(writer, &arrayWriter);

	pfree(val_array);
	pfree(val_datums);
	pfree(val_is_null_marker);
}


/*
 * Own the createIndexes field in both the full-spec and collection-only cases.
 * Callers must not also append it: recovering a spec during progress reporting
 * otherwise introduces duplicate BSON command fields. Keep the fallback for
 * physical builds whose index metadata is temporarily unavailable.
 */
static void
WriteIndexSpec(SingleWorkerActivity *activity,
			   pgbson_writer *commandWriter)
{
	if (activity->indexSpec == NULL)
	{
		PgbsonWriterAppendUtf8(commandWriter, "createIndexes", 13,
							   activity->processedMongoCollection);
		return;
	}
	WriteIndexSpecAsCurrentOpCommand(commandWriter, activity->processedMongoDatabase,
									 activity->processedMongoCollection,
									 activity->indexSpec);
}


/*
 * Adapt command syntax to aggregation options plus a separate result predicate.
 * The command includes idle sessions and lets predicates such as active filter
 * the finished documents. $all supplies allUsers; $ownOps is validated but its
 * ownership semantics are not implemented here.
 */
static pgbson *
BuildAggregateSpecFromCommandSpec(pgbson *commandSpec, pgbson **filterSpec)
{
	*filterSpec = NULL;
	bool allOps = false;
	bool hasFilter = false;
	bson_iter_t commandIter;
	PgbsonInitIterator(commandSpec, &commandIter);
	pgbson_writer filterWriter;
	PgbsonWriterInit(&filterWriter);
	while (bson_iter_next(&commandIter))
	{
		const char *key = bson_iter_key(&commandIter);
		if (strcmp(key, "currentOp") == 0)
		{
			continue;
		}
		else if (strcmp(key, "$all") == 0)
		{
			EnsureTopLevelFieldIsBooleanLike("$all", &commandIter);
			allOps = BsonValueAsBool(bson_iter_value(&commandIter));
		}
		else if (strcmp(key, "$ownOps") == 0)
		{
			EnsureTopLevelFieldIsBooleanLike("$ownOps", &commandIter);
		}
		else if (IsCommonSpecIgnoredField(key))
		{
			/* Ignore these */
		}
		else
		{
			/* Treat other field sas a filter */
			hasFilter = true;
			PgbsonWriterAppendValue(&filterWriter, key, strlen(key), bson_iter_value(
										&commandIter));
		}
	}

	if (hasFilter)
	{
		*filterSpec = PgbsonWriterGetPgbson(&filterWriter);
	}

	/* TODO: Handle ownOps */
	pgbson_writer specWriter;
	PgbsonWriterInit(&specWriter);
	PgbsonWriterAppendBool(&specWriter, "allUsers", 8, allOps);
	PgbsonWriterAppendBool(&specWriter, "idleConnections", 15, true);
	PgbsonWriterAppendBool(&specWriter, "idleSessions", 12, true);

	return PgbsonWriterGetPgbson(&specWriter);
}
