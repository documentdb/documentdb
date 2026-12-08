/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/distribution/distributed_hooks.c
 *
 * Implementation of API Hooks for a distributed execution.
 *-------------------------------------------------------------------------
 */
#include <postgres.h>
#include <ctype.h>
#include <miscadmin.h>
#include <utils/builtins.h>
#include <utils/timestamp.h>
#include <nodes/makefuncs.h>
#include <catalog/namespace.h>
#include <catalog/pg_type.h>
#include <utils/lsyscache.h>
#include <utils/memutils.h>
#include <metadata/index.h>
#include <parser/parse_func.h>

#include "io/bson_core.h"
#include "utils/query_utils.h"
#include "utils/guc_utils.h"
#include "utils/version_utils.h"
#include "utils/version_utils_private.h"
#include "metadata/metadata_cache.h"
#include "utils/documentdb_errors.h"

#include "metadata/collection.h"
#include "metadata/distributed_oid_cache.h"
#include "api_hooks_def.h"
#include "api_hooks.h"

#include "shard_colocation.h"
#include "distributed_hooks.h"

#include "distributed_index_operations.h"
#include "distributed_schema_operations.h"
#include "node_distributed_operations.h"

extern bool UseLocalExecutionShardQueries;
extern char *ApiDistributedSchemaName;
extern bool EnableNonBlockingUniqueIndexBuildOnMultiNode;

extern bool ShouldSetupIndexQueueInUdf;
extern bool EnableMetadataReferenceTableSync;
extern char *DistributedOperationsQuery;
extern char *DistributedApplicationNamePrefix;

/* Cached value for the current Global PID - can cache once
 * Since nodeId, Pid are stable.
 */
#define INVALID_CITUS_INTERNAL_BACKEND_GPID 0
static uint64 DocumentDBCitusGlobalPid = 0;

static RunOptionalUpgradeDataTables_HookType PrevRunOptionalUpgradeDataTablesHook = NULL;

/*
 * In Citus we query citus_is_coordinator() to get if
 * the current node is a metadata coordinator
 */
static bool
IsMetadataCoordinatorCore(void)
{
	bool readOnly = true;
	bool isNull = false;
	Datum resultBoolDatum = ExtensionExecuteQueryViaSPI(
		"SELECT citus_is_coordinator()", readOnly, SPI_OK_SELECT, &isNull);

	return !isNull && DatumGetBool(resultBoolDatum);
}


static bool
CheckClusterInitializedCore(bool isreadOnly)
{
	StringInfoData cmdStr = { 0 };
	initStringInfo(&cmdStr);
	appendStringInfo(&cmdStr,
					 "SELECT %s.bson_get_value_text(metadata, 'initialized_version') FROM "
					 "%s.%s_cluster_data;", CoreSchemaName, ApiDistributedSchemaName,
					 ExtensionObjectPrefix);

	bool isNull = false;
	ExtensionExecuteQueryViaSPI(cmdStr.data, isreadOnly, SPI_OK_SELECT, &isNull);

	pfree(cmdStr.data);

	return !isNull;
}


/*
 * Returns true if the cluster has been initialized (initialize_cluster has been called).
 * Checks for the presence of initialized_version in the cluster_data metadata table.
 */
static bool
IsClusterInitializedCore(void)
{
	bool readOnly = true;
	return CheckClusterInitializedCore(readOnly);
}


/*
 * Runs a command on the cluster's metadata holding coordinator node.
 */
static DistributedRunCommandResult
RunCommandOnMetadataCoordinatorCore(const char *query)
{
	const char *baseQuery =
		"SELECT nodeId, success, result FROM run_command_on_coordinator($1)";

	int nargs = 1;
	Oid argTypes[1] = { TEXTOID };
	Datum argValues[1] = { CStringGetTextDatum(query) };
	char argNulls[1] = { ' ' };
	bool readOnly = true;

	int numResultValues = 3;
	Datum resultDatums[3] = { 0 };
	bool resultNulls[3] = { 0 };
	ExtensionExecuteMultiValueQueryWithArgsViaSPI(
		baseQuery, nargs, argTypes, argValues, argNulls, readOnly, SPI_OK_SELECT,
		resultDatums, resultNulls, numResultValues);

	DistributedRunCommandResult result = { 0 };

	/* TODO: handle error in coordinator correctly as it could be an exception we need to honor. */
	if (resultNulls[0] || resultNulls[1])
	{
		result.success = false;
		return result;
	}

	result.nodeId = DatumGetInt32(resultDatums[0]);
	result.success = DatumGetBool(resultDatums[1]);
	result.response = NULL;
	if (!resultNulls[2])
	{
		result.response = DatumGetTextP(resultDatums[2]);
	}

	return result;
}


/*
 * Hook to run a query with commutative writes.
 *
 * This sets citus.all_modifications_commutative to true, before executing the query.
 * Enabling this setting allows Citus to optimize the execution of these modifications
 * across distributed shards in parallel, potentially improving performance for certain workloads.
 *
 * This setting should be used cautiously in various queries. Currently the use cases here are around
 * modifying reference tables based on the primary key only (where we know we only update the one
 * row).
 * See https://github.com/citusdata/citus/blob/a2315fdc677675b420913ca4f81116e165d52397/src/backend/distributed/executor/distributed_execution_locks.c#L149
 * for more details.
 */
static Datum
RunQueryWithCommutativeWritesCore(const char *query, int nargs, Oid *argTypes,
								  Datum *argValues, char *argNulls,
								  int expectedSPIOK, bool *isNull)
{
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("citus.all_modifications_commutative", "true");

	Datum result;
	bool readOnly = false;
	if (nargs > 0)
	{
		result = ExtensionExecuteQueryWithArgsViaSPI(query, nargs, argTypes, argValues,
													 argNulls, readOnly, expectedSPIOK,
													 isNull);
	}
	else
	{
		result = ExtensionExecuteQueryViaSPI(query, readOnly, expectedSPIOK, isNull);
	}

	RollbackGUCChange(savedGUCLevel);
	return result;
}


static void
RunMultiValueQueryWithCommutativeWritesCore(const char *query, SPIPlanPtr plan,
											int nargs, Oid *argTypes,
											Datum *argValues, char *argNulls,
											bool readOnly, long maxTupleCount)
{
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("citus.all_modifications_commutative", "true");

	if (plan != NULL)
	{
		SPI_execute_plan(plan, argValues, argNulls, readOnly, maxTupleCount);
	}
	else
	{
		SPI_execute_with_args(query, nargs, argTypes, argValues, argNulls,
							  readOnly, maxTupleCount);
	}

	RollbackGUCChange(savedGUCLevel);
}


static void
AllowCommutativeWritesInCurrentTransactionCore(void)
{
	SetGUCLocally("citus.all_modifications_commutative", "true");
}


static Datum
RunQueryWithSequentialModificationCore(const char *query, int expectedSPIOK, bool *isNull)
{
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("citus.multi_shard_modify_mode", "sequential");

	bool readOnly = false;
	Datum result = ExtensionExecuteQueryViaSPI(query, readOnly, expectedSPIOK, isNull);
	RollbackGUCChange(savedGUCLevel);
	return result;
}


static bool
IsShardTableForDocumentDbTableCore(const char *relName, const char *numEndPointer)
{
	/* The caller validates the relation name and locates its shard suffix.
	 * Note that this logic is a simpler form of the RelationIsAKnownShard
	 * function in Citus. However, that function does extract the shard_id
	 * and does a Scan on the pg_dist table as well to determine if it's really
	 * a shard. However, this is too expensive for the hotpath of every query.
	 * Consequently this simple check *should* be sufficient in the hot path.
	 *
	 * TODO: Could we do something like IsCitusTableType where we cache the results of
	 * this? Ideally we could map this to something in the Mongo Collection Cache. However
	 * the inverse lookup if it's not in the cache is not easily done in the query path.
	 */
	return numEndPointer != NULL && *numEndPointer == '_';
}


static bool
IsShardTableForRelationCore(const StringView *relName, size_t logicalNameLength)
{
	if (logicalNameLength > relName->length ||
		relName->length - logicalNameLength < 2 ||
		relName->string[logicalNameLength] != '_')
	{
		return false;
	}

	for (size_t digitIndex = logicalNameLength + 1;
		 digitIndex < relName->length; digitIndex++)
	{
		if (!isdigit((unsigned char) relName->string[digitIndex]))
		{
			return false;
		}
	}

	return true;
}


/*
 * Distributes a Postgres table across all the available node based on the
 * specified distribution column.
 *
 * returns the actual distribution column used in the table.
 */
static const char *
DistributePostgresTableCore(const char *postgresTable, const char *distributionColumn,
							const char *colocateWith, int shardCount)
{
	const char *distributionColumnUsed = distributionColumn;

	/*
	 * By default, Citus triggers are off as there are potential pitfalls if
	 * not used properly, such as, doing operations on the remote node. We use
	 * them here only for local operations.
	 */
	SetGUCLocally("citus.enable_unsafe_triggers", "on");

	/*
	 * Make sure that create_distributed_table does not parallelize shard creation,
	 * since that would prevent us from pushing down an insert_one or update_one
	 * call in the same transaction. When Citus pushes down a function call, it needs
	 * to see both a distributed table and a shard, and if those are created over
	 * separate connections that is not possible until commit.
	 *
	 * Setting multi_shard_modify_mode to sequential to enforce using a single
	 * connection is a temporary workaround until this is solved in Citus.
	 * https://github.com/citusdata/citus/issues/6169
	 */
	SetGUCLocally("citus.multi_shard_modify_mode", "sequential");

	/* Because ApiDataSchema.changes is created inside initialize/complete
	 * We need to skip checking cluster version there so do other checks first.
	 */
	const char *createQuery =
		"SELECT create_distributed_table($1::regclass, $2, colocate_with => $3, shard_count => $4)";
	int nargs = 4;
	Oid argTypes[4] = { TEXTOID, TEXTOID, TEXTOID, INT4OID };
	Datum argValues[4] = {
		CStringGetTextDatum(postgresTable),
		(Datum) 0,
		(Datum) 0,
		(Datum) 0,
	};

	if (distributionColumnUsed == NULL && shardCount != 0)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Unexpected - distribution column is null but shardCount is %d",
							shardCount),
						errdetail_log(
							"Unexpected - distribution column is null but shardCount is %d",
							shardCount)));
	}

	char argNulls[4] = { ' ', 'n', 'n', 'n' };

	if (distributionColumnUsed != NULL)
	{
		argValues[1] = CStringGetTextDatum(distributionColumnUsed);
		argNulls[1] = ' ';
	}

	if (colocateWith != NULL)
	{
		argValues[2] = CStringGetTextDatum(colocateWith);
		argNulls[2] = ' ';
	}
	else
	{
		bool innerReadOnly = true;
		bool isNull = true;
		ExtensionExecuteQueryViaSPI(
			FormatSqlQuery("SELECT 1 FROM pg_catalog.pg_dist_partition pdp "
						   " JOIN pg_class pc on pdp.logicalrelid = pc.oid "
						   " WHERE relname = 'changes' AND relnamespace = '%s'::regnamespace",
						   ApiDataSchemaName),
			innerReadOnly, SPI_OK_SELECT, &isNull);
		if (!isNull)
		{
			char changesTableName[NAMEDATALEN] = { 0 };
			sprintf(changesTableName, "%s.changes", ApiDataSchemaName);
			argValues[2] = CStringGetTextDatum(changesTableName);
			argNulls[2] = ' ';
		}
		else
		{
			/* If ApiDataSchema.changes doesn't exist - fall back into "none" */
			argValues[2] = CStringGetTextDatum("none");
			argNulls[2] = ' ';
		}
	}

	if (shardCount > 0)
	{
		argValues[3] = Int32GetDatum(shardCount);
		argNulls[3] = ' ';
	}

	bool readOnly = false;
	bool isNull = false;
	ExtensionExecuteQueryWithArgsViaSPI(createQuery, nargs,
										argTypes, argValues, argNulls, readOnly,
										SPI_OK_SELECT, &isNull);

	return distributionColumnUsed;
}


static void
AllowNestedDistributionInCurrentTransactionCore(void)
{
	SetGUCLocally("citus.allow_nested_distributed_execution", "true");
}


/*
 * Allows nested distributed execution in the current query for citus.
 */
static void
RunMultiValueQueryWithNestedDistributionCore(const char *query, int nArgs, Oid *argTypes,
											 Datum *argDatums, char *argNulls, bool
											 readOnly,
											 int expectedSPIOK, Datum *datums,
											 bool *isNull, int numValues)
{
	int gucLevel = NewGUCNestLevel();
	AllowNestedDistributionInCurrentTransactionCore();
	ExtensionExecuteMultiValueQueryWithArgsViaSPI(query, nArgs, argTypes, argDatums,
												  argNulls, readOnly,
												  expectedSPIOK, datums, isNull,
												  numValues);
	RollbackGUCChange(gucLevel);
}


/*
 * Given a relationId and a collectionId for the relation, tries to get
 * the shard tableName for the table if it is an unsharded table with a single shard.
 * e.g. for documents_1 returns documents_1_102011.
 * If shards are unavailable returns NULL - can be retried.
 * If the shard is remote and not loca - returns ""
 */
static const char *
TryGetShardNameForUnshardedCollectionCore(Oid relationId, uint64 collectionId, const
										  char *tableName, bool *isSingleShardTable)
{
	if (!UseLocalExecutionShardQueries)
	{
		/* Defensive - only turn this on with feature flag */
		*isSingleShardTable = false;
		return "";
	}

	const char *shardIdDetailsQuery =
		"SELECT shardid, shardminvalue, shardmaxvalue FROM pg_dist_shard WHERE logicalrelid = $1 LIMIT 1";

	Oid shardCountArgTypes[1] = { OIDOID };
	Datum shardCountArgValues[1] = { ObjectIdGetDatum(relationId) };
	char *argNullNone = NULL;
	bool readOnly = true;

	int numValues = 3;
	Datum resultDatums[3] = { 0 };
	bool resultNulls[3] = { 0 };

	ExtensionExecuteMultiValueQueryWithArgsViaSPI(
		shardIdDetailsQuery, 1, shardCountArgTypes, shardCountArgValues, argNullNone,
		readOnly, SPI_OK_SELECT, resultDatums, resultNulls, numValues);
	if (resultNulls[0])
	{
		/* Not a distributed table */
		*isSingleShardTable = false;
		return NULL;
	}

	int64_t shardIdValue = DatumGetInt64(resultDatums[0]);

	/* Only support this for single shard distributed
	 * This is only true if shardminvalue  and shardmaxvalue are NULL
	 */
	if (!resultNulls[1] || !resultNulls[2])
	{
		/* has at least some shard values */
		*isSingleShardTable = false;
		return "";
	}

	*isSingleShardTable = true;

	/* Construct the shard table name */
	char *shardTableName = psprintf("%s_%ld", tableName, shardIdValue);

	/*
	 * Verify the shard is actually placed on this node by checking
	 * pg_dist_placement against the local group id. A simple pg_class
	 * lookup is not sufficient because after citus_move_shard_placement
	 * the orphan shard table can still physically exist on the source
	 * node until Citus's deferred cleanup runs.
	 */
	const char *localPlacementQuery =
		"SELECT 1 FROM pg_dist_placement "
		"WHERE shardid = $1 AND groupid = (SELECT groupid FROM pg_dist_local_group)";
	Oid placementArgTypes[1] = { INT8OID };
	Datum placementArgValues[1] = { Int64GetDatum(shardIdValue) };
	bool placementIsNull = true;
	ExtensionExecuteQueryWithArgsViaSPI(
		localPlacementQuery, 1, placementArgTypes, placementArgValues,
		argNullNone, readOnly, SPI_OK_SELECT, &placementIsNull);
	if (!placementIsNull)
	{
		return shardTableName;
	}
	else
	{
		return "";
	}
}


/*
 * Gets distributed application for citus based applications.
 */
static const char *
GetDistributedApplicationNameCore(void)
{
	if (DocumentDBCitusGlobalPid == INVALID_CITUS_INTERNAL_BACKEND_GPID)
	{
		bool isNull;
		Datum result = ExtensionExecuteQueryViaSPI(
			"SELECT pg_catalog.citus_backend_gpid()", true, SPI_OK_SELECT, &isNull);

		if (isNull)
		{
			return NULL;
		}

		DocumentDBCitusGlobalPid = DatumGetUInt64(result);

		if (DocumentDBCitusGlobalPid == INVALID_CITUS_INTERNAL_BACKEND_GPID)
		{
			return NULL;
		}
	}

	/*
	 * Match the application name pattern for the citus run_command* internal backend
	 * so these don't count in the quota for max_client_backends for citus.
	 */
	return psprintf("citus_run_command gpid=%lu %s",
					DocumentDBCitusGlobalPid, GetExtensionApplicationName());
}


static bool
ExecuteMetadataChecksForReferenceTables(const char *tableName)
{
	/* First get the shard_id for the table */
	StringInfo queryStringInfo = makeStringInfo();
	appendStringInfo(queryStringInfo,
					 "SELECT shardid FROM pg_catalog.pg_dist_shard WHERE logicalrelid = '%s.%s'::regclass",
					 ApiCatalogSchemaName, tableName);

	bool isNull = false;
	Datum result = ExtensionExecuteQueryViaSPI(queryStringInfo->data, false,
											   SPI_OK_SELECT, &isNull);

	if (isNull)
	{
		return false;
	}

	int64 shardId = DatumGetInt64(result);

	/* Get the number of nodes for the primary group */
	result = ExtensionExecuteQueryViaSPI(
		"SELECT COUNT(*)::int4 FROM pg_catalog.pg_dist_node WHERE isactive AND noderole = 'primary'",
		false, SPI_OK_SELECT, &isNull);
	if (isNull)
	{
		return false;
	}

	int numNodes = DatumGetInt32(result);

	resetStringInfo(queryStringInfo);
	appendStringInfo(queryStringInfo,
					 "SELECT COUNT(*)::int4 FROM pg_catalog.pg_dist_placement WHERE shardid = %ld",
					 shardId);
	result = ExtensionExecuteQueryViaSPI(queryStringInfo->data, false, SPI_OK_SELECT,
										 &isNull);
	if (isNull)
	{
		return false;
	}

	int numPlacements = DatumGetInt32(result);

	if (numPlacements != numNodes)
	{
		/* There was an add node but the metadata table needed wasn't replicated: Call replicate_reference_tables first */
		ExtensionExecuteQueryOnLocalhostViaLibPQ(
			"SELECT pg_catalog.replicate_reference_tables('block_writes')");
		return true;
	}
	else
	{
		return false;
	}
}


static bool
EnsureMetadataTableReplicatedCore(const char *tableName)
{
	if (!EnableMetadataReferenceTableSync)
	{
		return false;
	}

	/* Set min messagees to reduce log spam in tests */
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("client_min_messages", "WARNING");
	bool result = ExecuteMetadataChecksForReferenceTables(tableName);
	RollbackGUCChange(savedGUCLevel);
	return result;
}


static char *
TryGetExtendedVersionRefreshQueryCore(void)
{
	/* Update the version check query to consider distributed versions */
	MemoryContext currContext = MemoryContextSwitchTo(TopMemoryContext);
	StringInfoData s = { 0 };
	initStringInfo(&s);
	appendStringInfo(&s,
					 "SELECT regexp_split_to_array(TRIM(%s.bson_get_value_text(metadata, 'last_deploy_version'), '\"'), '[-\\.]')::int4[] FROM %s.%s_cluster_data",
					 CoreSchemaName, ApiDistributedSchemaName, ExtensionObjectPrefix);
	MemoryContextSwitchTo(currContext);

	return s.data;
}


static char *
TryGetExtendedInitializedVersionRefreshQueryCore(void)
{
	/* Update the version check query to consider distributed versions */
	MemoryContext currContext = MemoryContextSwitchTo(TopMemoryContext);
	StringInfoData s = { 0 };
	initStringInfo(&s);
	appendStringInfo(&s,
					 "SELECT regexp_split_to_array(TRIM(%s.bson_get_value_text(metadata, 'initialized_version'), '\"'), '[-\\.]')::int4[] FROM %s.%s_cluster_data",
					 CoreSchemaName, ApiDistributedSchemaName, ExtensionObjectPrefix);
	MemoryContextSwitchTo(currContext);

	return s.data;
}


static void
AppendDocumentDBServerStatusCore(pgbson_writer *writer)
{
	PgbsonWriterAppendUtf8(writer, "initializedVersion", -1,
						   GetInitializedShortVersionStringForLogging());
}


static List *
GetShardIdsForCollection(Oid relationOid)
{
	const char *query =
		"SELECT array_agg(shardid) FROM pg_dist_shard WHERE logicalrelid = $1";

	int nargs = 1;
	Oid argTypes[1] = { OIDOID };
	Datum argValues[1] = { ObjectIdGetDatum(relationOid) };
	bool isReadOnly = true;
	bool isNull = true;
	Datum shardIds = ExtensionExecuteQueryWithArgsViaSPI(query, nargs, argTypes,
														 argValues,
														 NULL, isReadOnly, SPI_OK_SELECT,
														 &isNull);

	if (isNull)
	{
		return NIL;
	}

	ArrayType *arrayType = DatumGetArrayTypeP(shardIds);

	/* Need to build the result */
	const int slice_ndim = 0;
	ArrayMetaState *mState = NULL;
	ArrayIterator shardIterator = array_create_iterator(arrayType,
														slice_ndim, mState);

	List *shardIdList = NIL;
	Datum shardIdDatum;
	while (array_iterate(shardIterator, &shardIdDatum, &isNull))
	{
		if (isNull)
		{
			continue;
		}

		uint64_t *shardIdPointer = palloc(sizeof(uint64_t));
		*shardIdPointer = DatumGetInt64(shardIdDatum);
		shardIdList = lappend(shardIdList, shardIdPointer);
	}

	array_free_iterator(shardIterator);
	return shardIdList;
}


static void
GetShardIdsAndNamesForCollectionCore(Oid relationOid, const char *tableName,
									 Datum **shardOidArray, Datum **shardNameArray,
									 int32_t *shardCount)
{
	*shardOidArray = NULL;
	*shardNameArray = NULL;
	*shardCount = 0;

	ListCell *shardCell;
	List *shardIdList = GetShardIdsForCollection(relationOid);

	/* Need to build the result */
	int numItems = list_length(shardIdList);
	Datum *resultDatums = palloc0(sizeof(Datum) * numItems);
	Datum *resultNameDatums = palloc0(sizeof(Datum) * numItems);
	int resultCount = 0;
	foreach(shardCell, shardIdList)
	{
		uint64_t *shardIdPointer = (uint64_t *) lfirst(shardCell);
		char shardName[NAMEDATALEN] = { 0 };
		pg_sprintf(shardName, "%s_%lu", tableName, *shardIdPointer);

		RangeVar *rangeVar = makeRangeVar(ApiDataSchemaName, shardName, -1);
		bool missingOk = true;
		Oid shardRelationId = RangeVarGetRelid(rangeVar, AccessShareLock, missingOk);
		if (shardRelationId != InvalidOid)
		{
			Assert(resultCount < numItems);
			resultDatums[resultCount] = shardRelationId;
			resultNameDatums[resultCount] = CStringGetTextDatum(shardName);
			resultCount++;
		}
	}

	/* Now that we have the shard list as a Datum*, create an array type */
	if (resultCount > 0)
	{
		*shardOidArray = resultDatums;
		*shardNameArray = resultNameDatums;
		*shardCount = resultCount;
	}
	else
	{
		pfree(resultDatums);
		pfree(resultNameDatums);
	}

	list_free_deep(shardIdList);
}


/*
 * Get an index build request from the Index queue.
 */
static const char *
GetPidForIndexBuildCore(void)
{
	const char *queryStrDistributed = " citus_pid_for_gpid(iq.global_pid)";

	return queryStrDistributed;
}


static const char *
TryGetIndexBuildJobOpIdQueryCore(void)
{
	const char *queryStrDistributed =
		"SELECT citus_backend_gpid(), query_start FROM pg_stat_activity where pid = pg_backend_pid();";

	return queryStrDistributed;
}


static char *
TryGetCancelIndexBuildQueryCore(int32_t indexId, char cmdType)
{
	StringInfo cmdStr = makeStringInfo();
	appendStringInfo(cmdStr,
					 "SELECT citus_pid_for_gpid(iq.global_pid) AS pid, iq.start_time AS timestamp");
	appendStringInfo(cmdStr,
					 " FROM %s iq WHERE index_id = %d",
					 GetIndexQueueName(), indexId);

	return cmdStr->data;
}


static bool
ShouldScheduleIndexBuildsCore(void)
{
	return false;
}


static List *
GetDistributedShardIndexOidsCore(uint64_t collectionId, Oid indexOid, bool ignoreMissing)
{
	/* First for the given collection, get the shard ids associated with it */
	char tableName[NAMEDATALEN] = { 0 };
	pg_sprintf(tableName, DOCUMENT_DATA_TABLE_NAME_FORMAT, collectionId);

	Oid relationOid = get_relname_relid(tableName, ApiDataNamespaceOid());
	List *shardIdList = GetShardIdsForCollection(relationOid);

	AllowNestedDistributionInCurrentTransactionCore();

	List *indexShardList = NIL;
	ListCell *shardCell;
	const char *indexName = get_rel_name(indexOid);
	foreach(shardCell, shardIdList)
	{
		uint64_t *shardIdPointer = (uint64_t *) lfirst(shardCell);
		char shardIndexName[NAMEDATALEN] = { 0 };
		pg_sprintf(shardIndexName, "%s_%lu", indexName, *shardIdPointer);


		Oid shardIndexOid = get_relname_relid(shardIndexName, ApiDataNamespaceOid());
		if (shardIndexOid != InvalidOid)
		{
			indexShardList = lappend_oid(indexShardList, shardIndexOid);
		}
		else if (!ignoreMissing)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
							errmsg("failed to find index to get index metadata."
								   " This can happen if it's a multi-node cluster and is not yet supported")));
		}
	}

	return indexShardList;
}


static const char *
GetDistributedOperationCancellationQuery(int64 shardId, StringView *opIdView,
										 int *nargs, Oid **argTypes, Datum **argValues,
										 char **argNulls)
{
	StringInfo query = makeStringInfo();

	/*
	 * KillOp query attempts to cancel any operation that is still active but is a no-op
	 * when the operation is already finished the connection state is 'idle', in order to
	 * kill idle connection we have to force terminate the backend.
	 *
	 * For distributed cases we use citus overrides to cancel operations that are identified the
	 * gpid
	 */
	appendStringInfo(query,
					 " SELECT "
					 "  CASE WHEN state = 'idle' THEN pg_terminate_backend($1)"
					 "       ELSE pg_cancel_backend($1)"
					 "  END "
					 " FROM citus_stat_activity WHERE global_pid = $1 "
					 " AND (EXTRACT(epoch FROM query_start) * 1000000)::numeric(20,0) = $2::numeric(20,0) "
					 " AND NOT is_worker_query "
					 "LIMIT 1");

	*nargs = 2;
	*argTypes = palloc(sizeof(Oid) * (*nargs));
	*argValues = palloc(sizeof(Datum) * (*nargs));
	*argNulls = palloc0(sizeof(char) * (*nargs));
	(*argTypes)[0] = INT8OID;
	(*argValues)[0] = Int64GetDatum(shardId);
	(*argTypes)[1] = TEXTOID;
	(*argValues)[1] = CStringGetTextDatum(opIdView->string);

	(*argNulls)[0] = ' ';
	(*argNulls)[1] = ' ';

	return query->data;
}


/*
 * Citus distributed-execution rewrite: when a partial aggregate is pushed
 * down to a shard, the original Aggref's aggfnoid is replaced with Citus's
 * worker_partial_agg / worker_binary_partial_agg wrapper, whose first
 * argument is a Const carrying the underlying aggregate's regprocedure oid.
 *
 * This hook unwraps that wrapper so callers in the core extension (which is
 * intentionally Citus-agnostic) can classify the Aggref by its underlying
 * aggregate without knowing anything about Citus's worker-side functions.
 *
 * If the Aggref is not a recognized wrapper, returns false and leaves
 * *aggregateFunctionOid untouched.
 */
static bool
GetEffectiveAggregateFunctionOidCore(Aggref *aggref, Oid *aggregateFunctionOid)
{
	if ((aggref->aggfnoid != CitusWorkerPartialAggregateFunctionOid() &&
		 aggref->aggfnoid != CitusWorkerBinaryPartialAggregateFunctionOid()) ||
		aggref->args == NIL)
	{
		return false;
	}

	TargetEntry *firstArg = linitial(aggref->args);
	Expr *firstArgExpr = firstArg->expr;
	if (IsA(firstArgExpr, RelabelType))
	{
		firstArgExpr = ((RelabelType *) firstArgExpr)->arg;
	}

	if (!IsA(firstArgExpr, Const))
	{
		return false;
	}

	Const *functionConst = (Const *) firstArgExpr;
	if (functionConst->constisnull ||
		(functionConst->consttype != REGPROCEDUREOID &&
		 functionConst->consttype != OIDOID))
	{
		return false;
	}

	*aggregateFunctionOid = DatumGetObjectId(functionConst->constvalue);
	return true;
}


static bool
CanBuildNonBlockingUniqueIndexCore(void)
{
	if (EnableNonBlockingUniqueIndexBuildOnMultiNode)
	{
		return true;
	}

	return IsSingleNodeCluster();
}


static bool
ShouldRunOptionalCatalogUpgradesCore(void)
{
	bool missingOk = true;
	if (get_namespace_oid(ApiCatalogSchemaName, missingOk) == InvalidOid)
	{
		/* A fresh latest-version install creates the catalog in its final form. */
		return false;
	}

	/* We run the schema upgrades only in the case of creating a net new cluster, OR bringing up a new node
	 * in a cluster. In both of these cases the InitializedClusterVersion will be null. So we key off of that
	 * to run the schema upgrades.
	 */
	Oid namespaceOid = get_namespace_oid(ApiDistributedSchemaName, missingOk);

	/* The namespace isn't there yet - we can't have been installed */
	if (namespaceOid == InvalidOid)
	{
		return true;
	}

	Oid clusterDataTableOid = get_relname_relid(
		psprintf("%s_cluster_data", ExtensionObjectPrefix), namespaceOid);

	/* The cluster data table isn't there yet - install stuff */
	if (clusterDataTableOid == InvalidOid)
	{
		return true;
	}

	bool readOnly = false;
	return !CheckClusterInitializedCore(readOnly);
}


static void
RunDistributedOptionalUpgradeDataTables(int major, int minor, int patch)
{
	bool missingOk = true;
	Oid namespaceOid = get_namespace_oid(ApiDistributedSchemaName, missingOk);
	Oid clusterDataTableOid = namespaceOid == InvalidOid
							  ? InvalidOid
							  : get_relname_relid(
		psprintf("%s_cluster_data", ExtensionObjectPrefix), namespaceOid);

	if (major == 1 && minor == 0 && patch == 0 &&
		clusterDataTableOid != InvalidOid)
	{
		/* Ensure that the trigger is created for the versions table */
		CreateExtensionVersionsTrigger();
	}

	if (PrevRunOptionalUpgradeDataTablesHook != NULL)
	{
		PrevRunOptionalUpgradeDataTablesHook(major, minor, patch);
	}
}


static MongoCollection *
GetEmptyMergeSourceCollectionCore(MongoCollection *targetCollection)
{
	return GetMongoCollectionByNameDatum(
		CStringGetTextDatum(targetCollection->name.databaseName),
		CStringGetTextDatum("system.dbSentinel"), AccessShareLock);
}


/*
 * Register hook overrides for DocumentDB.
 */
void
InitializeDocumentDBDistributedHooks(void)
{
	is_metadata_coordinator_hook = IsMetadataCoordinatorCore;
	is_cluster_initialized_hook = IsClusterInitializedCore;
	get_empty_merge_source_collection_hook = GetEmptyMergeSourceCollectionCore;
	run_command_on_metadata_coordinator_hook = RunCommandOnMetadataCoordinatorCore;
	execute_transactional_command_on_metadata_coordinator_hook =
		ExecuteTransactionalCommandOnMetadataCoordinatorCore;
	execute_admin_write_command_on_all_nodes_hook =
		ExecuteAdminWriteCommandOnAllNodesCore;
	run_query_with_commutative_writes_hook = RunQueryWithCommutativeWritesCore;
	run_multi_value_query_with_commutative_writes_hook =
		RunMultiValueQueryWithCommutativeWritesCore;
	allow_commutative_writes_in_current_transaction_hook =
		AllowCommutativeWritesInCurrentTransactionCore;
	run_query_with_sequential_modification_mode_hook =
		RunQueryWithSequentialModificationCore;
	distribute_postgres_table_hook = DistributePostgresTableCore;
	run_query_with_nested_distribution_hook =
		RunMultiValueQueryWithNestedDistributionCore;
	allow_nested_distribution_in_current_transaction_hook =
		AllowNestedDistributionInCurrentTransactionCore;
	is_shard_table_for_documentdb_table_hook = IsShardTableForDocumentDbTableCore;
	is_shard_table_for_relation_hook = IsShardTableForRelationCore;
	try_get_shard_name_for_unsharded_collection_hook =
		TryGetShardNameForUnshardedCollectionCore;
	get_distributed_application_name_hook = GetDistributedApplicationNameCore;
	ensure_metadata_table_replicated_hook = EnsureMetadataTableReplicatedCore;
	DefaultInlineWriteOperations = false;
	ShouldUpgradeDataTables = false;
	ShouldSetupIndexQueueInUdf = false;
	CoordinatorRoutingTableName = "coordinator_routing";

	UpdateColocationHooks();

	try_get_extended_version_refresh_query_hook = TryGetExtendedVersionRefreshQueryCore;
	try_get_extended_initialized_version_refresh_query_hook =
		TryGetExtendedInitializedVersionRefreshQueryCore;
	append_documentdb_server_status_hook = AppendDocumentDBServerStatusCore;
	get_shard_ids_and_names_for_collection_hook = GetShardIdsAndNamesForCollectionCore;

	get_pid_for_index_build_hook = GetPidForIndexBuildCore;
	try_get_index_build_job_op_id_query_hook = TryGetIndexBuildJobOpIdQueryCore;
	try_get_cancel_index_build_query_hook = TryGetCancelIndexBuildQueryCore;

	should_schedule_index_builds_hook = ShouldScheduleIndexBuildsCore;

	get_shard_index_oids_hook = GetDistributedShardIndexOidsCore;

	update_postgres_index_hook = UpdateDistributedPostgresIndex;
	get_operation_cancellation_query_hook = GetDistributedOperationCancellationQuery;

	get_effective_aggregate_function_oid_hook = GetEffectiveAggregateFunctionOidCore;

	can_build_non_blocking_unique_index_hook = CanBuildNonBlockingUniqueIndexCore;

	should_run_optional_catalog_upgrades_hook = ShouldRunOptionalCatalogUpgradesCore;

	RegisterDistributedExplainStageHook();

	DistributedOperationsQuery =
		"SELECT * FROM pg_stat_activity LEFT JOIN pg_catalog.get_all_active_transactions() ON process_id = pid JOIN pg_catalog.pg_dist_local_group ON TRUE";
	DistributedApplicationNamePrefix = "citus_internal";

	PrevRunOptionalUpgradeDataTablesHook = run_optional_upgrade_data_tables_hook;
	run_optional_upgrade_data_tables_hook = RunDistributedOptionalUpgradeDataTables;
}
