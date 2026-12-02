/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 * Licensed under the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * src/commands/delete.c
 *
 * Implementation of the delete command.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"

#include "access/xact.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/analyze.h"
#include "parser/parse_node.h"
#include "parser/parse_param.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/portal.h"
#include "utils/snapmgr.h"

#include "io/bson_core.h"
#include "io/bsonvalue_utils.h"
#include "aggregation/bson_project.h"
#include "aggregation/bson_query.h"
#include "collation/collation.h"
#include "commands/commands_common.h"
#include "commands/delete.h"
#include "commands/parse_error.h"
#include "commands/write_commands.h"
#include "metadata/collection.h"
#include "metadata/metadata_cache.h"
#include "query/query_operator.h"
#include "infrastructure/documentdb_plan_cache.h"
#include "sharding/sharding.h"
#include "commands/retryable_writes.h"
#include "io/pgbsonsequence.h"
#include "utils/error_utils.h"
#include "utils/documentdb_errors.h"
#include "utils/feature_counter.h"
#include "utils/guc_utils.h"
#include "utils/index_utils.h"
#include "utils/version_utils.h"
#include "utils/query_utils.h"
#include "utils/type_cache.h"
#include "api_hooks.h"

extern bool EnableCommutativeDeleteMany;
extern bool EnableDeleteWorkerPlanCache;
extern bool EnableDeleteManyWorkerPushdown;


/*
 * DeletionSpec describes a single delete operation.
 */
typedef struct
{
	DeleteOneParams deleteOneParams;

	/* delete limit (0 for all rows, 1 for 1 row) */
	int limit;
} DeletionSpec;


/*
 * BatchDeletionSpec describes a batch of delete operations.
 */
typedef struct
{
	/* collection in which to perform deletions */
	char *collectionName;

	/* DeletionSpec raw value */
	bson_value_t deletionValue;

	/* if ordered, stop after the first failure */
	bool isOrdered;

	/* The bsonSequence for the delete */
	pgbsonsequence *deletionSequence;

	/* DeletionSpec list describing the deletions */
	List *deletionsProcessed;

	/* parsed variable spec */
	bson_value_t variableSpec;
} BatchDeletionSpec;


/*
 * BatchDeletionResult contains the results that are sent to the
 * client after a delete command.
 */
typedef struct
{
	/* response status (seems to always be 1?) */
	double ok;

	/* Count of deleted rows */
	uint64 rowsDeleted;

	/* list of write errors for each deletion, or NIL */
	List *writeErrors;

	/* Memory context to write results/errors to */
	MemoryContext resultMemoryContext;

	/* Logical index names resolved while processing this request */
	HTAB *indexNameCache;
} BatchDeletionResult;


/*
 * DeleteQueryParserState stores a generated delete query and its bound parameters.
 */
typedef struct
{
	StringInfoData deleteQuery;
	int argCount;
	Oid *argTypes;
	Datum *argValues;
	char *argNulls;
	uint64 preparedQueryKey;
	int sortFieldsDocumentsLength;
	pgbson *variableSpecBson;
	pgbson *querySpecBson;
} DeleteQueryParserState;

PG_FUNCTION_INFO_V1(command_delete);
PG_FUNCTION_INFO_V1(command_delete_one);
PG_FUNCTION_INFO_V1(command_delete_worker);
PG_FUNCTION_INFO_V1(command_delete_txn_proc);


static BatchDeletionSpec * BuildBatchDeletionSpec(bson_iter_t *deleteCommandIter,
												  pgbsonsequence *deleteDocs,
												  Datum *databaseNameDatum);
static List * BuildDeletionSpecList(bson_iter_t *deleteArrayIter,
									const bson_value_t *variableSpec);
static List * BuildDeletionSpecListFromSequence(pgbsonsequence *sequence,
												const bson_value_t *variableSpec);
static DeletionSpec * BuildDeletionSpec(bson_iter_t *deletionIterator,
										const bson_value_t *variableSpec);
static void ProcessBatchDeletion(MongoCollection *collection,
								 BatchDeletionSpec *batchSpec,
								 bool forceInline, text *transactionId,
								 BatchDeletionResult *batchResult,
								 WriteMode writeMode);
static bool DoSingleDeletion(MongoCollection *collection,
							 DeletionSpec *deletionSpec,
							 bool forceInline, text *transactionId,
							 BatchDeletionResult *batchResult,
							 int deleteIndex);
static bool DoSingleDeletionWithSubTxn(MongoCollection *collection,
									   DeletionSpec *deletionSpec,
									   bool forceInline, text *transactionId,
									   BatchDeletionResult *batchResult,
									   int deleteIndex);

static pgbson * ProcessBatchDeleteUnsharded(MongoCollection *collection,
											BatchDeletionSpec *batchSpec,
											text *transactionId);
static uint64 ProcessDeletion(MongoCollection *collection, DeletionSpec *deletionSpec,
							  bool forceInlineWrites, text *transactionId);
static uint64 DeleteAllMatchingDocuments(MongoCollection *collection, pgbson *query,
										 const bson_value_t *variableSpec,
										 const char *collationString,
										 bool hasShardKeyValueFilter,
										 int64 shardKeyHash);
static uint64 CallDeleteWorkerForDeleteMany(MongoCollection *collection,
											const DeleteOneParams *deleteManyParams,
											bool hasShardKeyValueFilter,
											int64 shardKeyHash);
static pgbson * SerializeDeleteManyParams(const DeleteOneParams *deleteManyParams);
static void DeserializeDeleteManyWorkerSpec(const bson_value_t *workerSpecValue,
											DeleteOneParams *deleteManyParams);
static void FormDeleteAllMatchingDocumentsQuery(MongoCollection *collection,
												pgbson *queryDoc,
												const bson_value_t *variableSpec,
												const char *collationString,
												bool hasShardKeyValueFilter,
												int64 shardKeyHash,
												bool forceBsonOutput,
												DeleteQueryParserState *state);
static void DeleteOneInternal(MongoCollection *collection,
							  DeleteOneParams *deleteOneParams,
							  int64 shardKeyHash,
							  DeleteOneResult *result);
static void DeleteOneObjectId(MongoCollection *collection,
							  DeleteOneParams *deleteOneParams,
							  bson_value_t *objectId,
							  bool isIdValueCollationAware,
							  bool queryHasNonIdFilters,
							  bool forceInlineWrites,
							  text *transactionId, DeleteOneResult *result);
static List * ValidateQueryDocuments(BatchDeletionSpec *batchSpec,
									 MemoryContext requestContext,
									 HTAB **indexNameCache);
static pgbson * BuildResponseMessage(BatchDeletionResult *batchResult);
static void DeleteOneInternalCore(MongoCollection *collection, int64 shardKeyHash,
								  DeleteOneParams *deleteOneParams,
								  text *transactionId, DeleteOneResult *deleteOneResult);
static pgbson * CallDeleteWorker(MongoCollection *collection,
								 pgbson *serializedDeleteSpec,
								 int64 shardKeyHash,
								 text *transactionId,
								 pgbsonsequence *sequence);
static pgbson * SerializeDeleteOneParams(const DeleteOneParams *deleteParams);
static void DeserializeDeleteWorkerSpecForDeleteOne(const bson_value_t *workerSpecValue,
													DeleteOneParams *deleteOneParams);
static void DeserializeWorkerDeleteResultForDeleteOne(pgbson *resultBson,
													  DeleteOneResult *result);
static pgbson * SerializeDeleteOneResult(DeleteOneResult *result);
static void PostProcessDeleteBatchSpec(BatchDeletionSpec *spec);
static void DeserializeDeleteWorkerSpecForUnsharded(const
													bson_value_t *deleteInternalSpec,
													BatchDeletionSpec *batchDeletionSpec);
static pgbson * SerializeDeleteWorkerSpecForUnsharded(BatchDeletionSpec *batchSpec);
static Datum CommandDeleteCore(PG_FUNCTION_ARGS, WriteMode writeMode,
							   MemoryContext allocContext);
static inline void ReportDeleteFeatureUsage(int batchSize);
static Node * ReplaceQueryTreeArgsForDelete(Node *node, void *context);
static Query * TransformDeleteQuery(DeleteQueryParserState *state);
static void FormDeleteOneQuery(MongoCollection *collection,
							   DeleteOneParams *deleteOneParams,
							   int64 shardKeyHash, DeleteQueryParserState *state);


/*
 * command_delete handles a single delete on a collection.
 */
Datum
command_delete(PG_FUNCTION_ARGS)
{
	ReportFeatureUsage(FEATURE_COMMAND_DELETE);
	PG_RETURN_DATUM(CommandDeleteCore(fcinfo, WriteMode_Txn_Func, CurrentMemoryContext));
}


/*
 * command_delete_txn_proc handles the delete command invocation through a PostgreSQL procedure.
 * Skips subtransactions for single-document deletes, reducing WAL overhead.
 * Cannot be used inside an explicit client transaction block.
 */
Datum
command_delete_txn_proc(PG_FUNCTION_ARGS)
{
	ReportFeatureUsage(FEATURE_COMMAND_DELETE_PROC);

	bool isTopLevel = true;
	if (IsInTransactionBlock(isTopLevel))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_OPERATIONNOTSUPPORTEDINTRANSACTION),
						errmsg("the delete procedure cannot be used in transactions."
							   " Please use the delete function instead")));
	}

	/* Use function context as a stable memory context to store errors across transaction aborts */
	PG_RETURN_DATUM(CommandDeleteCore(fcinfo, WriteMode_Txn_Proc,
									  fcinfo->flinfo->fn_mcxt));
}


/*
 * CommandDeleteCore is the shared implementation for both
 * command_delete (function) and command_delete_txn_proc (procedure).
 */
static Datum
CommandDeleteCore(PG_FUNCTION_ARGS, WriteMode writeMode, MemoryContext allocContext)
{
	if (PG_ARGISNULL(1))
	{
		ereport(ERROR, (errmsg("delete document cannot be NULL")));
	}

	Datum databaseNameDatum = PG_ARGISNULL(0) ? (Datum) 0 : PG_GETARG_DATUM(0);
	pgbson *deleteSpec = PG_GETARG_PGBSON(1);

	pgbsonsequence *deleteDocs = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(2);

	text *transactionId = NULL;
	if (!PG_ARGISNULL(3))
	{
		transactionId = PG_GETARG_TEXT_P(3);
	}

	/* fetch TupleDesc for return value, not interested in resultTypeId */
	Oid *resultTypeId = NULL;
	TupleDesc resultTupDesc;
	TypeFuncClass resultTypeClass =
		get_call_result_type(fcinfo, resultTypeId, &resultTupDesc);

	if (resultTypeClass != TYPEFUNC_COMPOSITE)
	{
		ereport(ERROR, (errmsg("return type must be a row type")));
	}

	ThrowIfServerOrTransactionReadOnly();

	bson_iter_t deleteCommandIter;
	PgbsonInitIterator(deleteSpec, &deleteCommandIter);

	/*
	 * We first validate delete command BSON and build a specification.
	 */
	BatchDeletionSpec *batchSpec = BuildBatchDeletionSpec(&deleteCommandIter, deleteDocs,
														  &databaseNameDatum);

	pgbson *batchResponse;

	Datum collectionNameDatum = CStringGetTextDatum(batchSpec->collectionName);
	MongoCollection *collection =
		GetMongoCollectionByNameDatum(databaseNameDatum, collectionNameDatum,
									  RowExclusiveLock);
	if (collection != NULL)
	{
		Oid shardOid = TryGetCollectionShardTable(collection, NoLock);
		if (shardOid == InvalidOid)
		{
			/* Shard not valid on this node anymore (due to shard moves etc) */
			collection->shardTableName[0] = '\0';
		}

		if (DefaultInlineWriteOperations ||
			collection->shardKey != NULL || collection->shardTableName[0] != '\0')
		{
			BatchDeletionResult batchResult = { 0 };
			batchResult.resultMemoryContext = allocContext;
			bool forceInline = false;
			ProcessBatchDeletion(collection, batchSpec, forceInline, transactionId,
								 &batchResult, writeMode);
			batchResponse = BuildResponseMessage(&batchResult);
		}
		else
		{
			/* Unsharded and the shard table is in a remote node we can push the whole batch to the worker directly. */
			batchResponse = ProcessBatchDeleteUnsharded(collection, batchSpec,
														transactionId);
		}
	}
	else
	{
		BatchDeletionResult batchResult = { 0 };
		batchResult.resultMemoryContext = allocContext;
		text *collectionNameText = DatumGetTextPP(collectionNameDatum);
		StringView collectionView = {
			.length = VARSIZE_ANY_EXHDR(collectionNameText),
			.string = VARDATA_ANY(collectionNameText)
		};

		PostProcessDeleteBatchSpec(batchSpec);
		bool allowContribCollections = true;
		ValidateCollectionNameForValidSystemNamespace(&collectionView,
													  databaseNameDatum,
													  allowContribCollections);

		/*
		 * Delete on non-existent collection is a noop, but we still need to
		 * report (write) errors due to invalid query documents.
		 */
		batchResult.ok = 1;
		batchResult.rowsDeleted = 0;
		batchResult.writeErrors = ValidateQueryDocuments(batchSpec,
														 batchResult.
														 resultMemoryContext,
														 &batchResult.
														 indexNameCache);
		batchResponse = BuildResponseMessage(&batchResult);
	}

	Datum values[2];
	bool isNulls[2] = { false, false };

	/* The second value is true if we had any writeErrors set */
	bson_iter_t writeErrorsIter;
	bool hasWriteErrors = PgbsonInitIteratorAtPath(batchResponse, "writeErrors",
												   &writeErrorsIter);

	values[0] = PointerGetDatum(batchResponse);
	values[1] = BoolGetDatum(!hasWriteErrors);
	HeapTuple resultTuple = heap_form_tuple(resultTupDesc, values, isNulls);
	PG_RETURN_DATUM(HeapTupleGetDatum(resultTuple));
}


/*
 * BuildBatchDeletionSpec validates the delete command BSON and builds
 * a BatchDeletionSpec.
 */
static BatchDeletionSpec *
BuildBatchDeletionSpec(bson_iter_t *deleteCommandIter, pgbsonsequence *deleteDocs,
					   Datum *databaseNameDatum)
{
	const char *collectionName = NULL;
	bson_value_t deletions = { 0 };
	bson_value_t let = { 0 };
	bool isOrdered = true;
	bool hasDeletes = false;

	while (bson_iter_next(deleteCommandIter))
	{
		const char *field = bson_iter_key(deleteCommandIter);

		if (strcmp(field, "delete") == 0)
		{
			if (!BSON_ITER_HOLDS_UTF8(deleteCommandIter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg("Collection name contains an invalid data type %s",
									   BsonIterTypeName(deleteCommandIter))));
			}

			uint32_t collectionNameLength = 0;
			collectionName = bson_iter_utf8(deleteCommandIter, &collectionNameLength);
			ValidateNamespaceStringForEmbeddedNull(collectionName,
												   collectionNameLength);
		}
		else if (strcmp(field, "deletes") == 0)
		{
			EnsureTopLevelFieldType("delete.deletes", deleteCommandIter, BSON_TYPE_ARRAY);

			if (deleteDocs != NULL)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
								errmsg("Unexpected extra delete operations")));
			}

			deletions = *bson_iter_value(deleteCommandIter);
			hasDeletes = true;
		}
		else if (strcmp(field, "ordered") == 0)
		{
			EnsureTopLevelFieldType("delete.ordered", deleteCommandIter, BSON_TYPE_BOOL);

			isOrdered = bson_iter_bool(deleteCommandIter);
		}
		else if (strcmp(field, "maxTimeMS") == 0)
		{
			EnsureTopLevelFieldIsNumberLike("delete.maxTimeMS", bson_iter_value(
												deleteCommandIter));
			SetExplicitStatementTimeout(BsonValueAsInt32(bson_iter_value(
															 deleteCommandIter)));
		}
		else if (strcmp(field, "let") == 0)
		{
			ReportFeatureUsage(FEATURE_LET_TOP_LEVEL);
			bool hasValue = EnsureTopLevelFieldTypeNullOkUndefinedOK("let",
																	 deleteCommandIter,
																	 BSON_TYPE_DOCUMENT);
			if (hasValue)
			{
				let = *bson_iter_value(deleteCommandIter);
			}
		}
		else if (strcmp(field, "$db") == 0)
		{
			ValidateOrExtractDatabaseNameFromSpec(deleteCommandIter, databaseNameDatum);
		}
		else if (IsCommonSpecIgnoredField(field))
		{
			elog(DEBUG1, "Command field not recognized: delete.%s", field);

			/*
			 *  Silently ignore now, so that clients don't break
			 *  TODO: implement me
			 *      writeConcern
			 */
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_UNKNOWNBSONFIELD),
							errmsg(
								"The BSON field 'delete.%s' is not recognized as a valid field name.",
								field)));
		}
	}

	if (*databaseNameDatum == (Datum) 0)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
						errmsg("$db must not be NULL")));
	}

	if (collectionName == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg(
							"The required BSON field 'delete.delete' is not present in the data.")));
	}

	if (deleteDocs != NULL)
	{
		hasDeletes = true;
	}

	if (!hasDeletes)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg(
							"The required BSON field 'delete.deletes' is not present in the data.")));
	}

	BatchDeletionSpec *batchSpec = palloc0(sizeof(BatchDeletionSpec));

	batchSpec->collectionName = (char *) collectionName;
	batchSpec->deletionValue = deletions;
	batchSpec->isOrdered = isOrdered;
	batchSpec->deletionSequence = deleteDocs;

	/* parse and set let and time system variables */
	TimeSystemVariables *timeSysVars = NULL;
	pgbson *parsedVariables = ParseAndGetTopLevelVariableSpec(&let, timeSysVars);
	batchSpec->variableSpec = ConvertPgbsonToBsonValue(parsedVariables);


	return batchSpec;
}


/*
 * BuildDeletionSpecList iterates over an array of delete operations and
 * builds a Deletion for each object.
 */
static List *
BuildDeletionSpecList(bson_iter_t *deleteArrayIter, const bson_value_t *variableSpec)
{
	List *deletions = NIL;

	while (bson_iter_next(deleteArrayIter))
	{
		StringInfo fieldNameStr = makeStringInfo();
		int arrIdx = list_length(deletions);
		appendStringInfo(fieldNameStr, "delete.deletes.%d", arrIdx);

		EnsureTopLevelFieldType(fieldNameStr->data, deleteArrayIter, BSON_TYPE_DOCUMENT);

		bson_iter_t deleteOperationIter;
		bson_iter_recurse(deleteArrayIter, &deleteOperationIter);

		DeletionSpec *deletion = BuildDeletionSpec(&deleteOperationIter, variableSpec);

		deletions = lappend(deletions, deletion);
	}

	return deletions;
}


/*
 * Given a lazily initialized BatchDeletionSpec processes it into the
 * List of deleteSpecs needed for processing the deletes.
 */
static void
PostProcessDeleteBatchSpec(BatchDeletionSpec *spec)
{
	if (spec->deletionValue.value_type != BSON_TYPE_EOD)
	{
		bson_iter_t deletionIter;
		BsonValueInitIterator(&spec->deletionValue, &deletionIter);
		spec->deletionsProcessed = BuildDeletionSpecList(&deletionIter,
														 &spec->variableSpec);
	}
	else
	{
		spec->deletionsProcessed = BuildDeletionSpecListFromSequence(
			spec->deletionSequence, &spec->variableSpec);
	}

	int deletionCount = list_length(spec->deletionsProcessed);
	if (deletionCount == 0 || deletionCount > MaxWriteBatchSize)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INVALIDLENGTH),
						errmsg(
							"Write batch size must fall within the range of 1 to %d, but %d operations were provided.",
							MaxWriteBatchSize, deletionCount)));
	}

	ReportDeleteFeatureUsage(deletionCount);
}


/*
 * BuildDeletionSpecFromSequence builds a list of DeletionSpec from a BsonSequence.
 */
static List *
BuildDeletionSpecListFromSequence(pgbsonsequence *sequence,
								  const bson_value_t *variableSpec)
{
	List *deletions = NIL;

	List *documents = PgbsonSequenceGetDocumentBsonValues(sequence);
	ListCell *documentCell;
	foreach(documentCell, documents)
	{
		bson_iter_t deleteOperationIter;
		BsonValueInitIterator(lfirst(documentCell), &deleteOperationIter);

		DeletionSpec *deletion = BuildDeletionSpec(&deleteOperationIter,
												   variableSpec);

		deletions = lappend(deletions, deletion);
	}

	return deletions;
}


/*
 * BuildDeletionSpec builds a DeletionSpec from the BSON of a single delete
 * operation.
 */
static DeletionSpec *
BuildDeletionSpec(bson_iter_t *deletionIter, const bson_value_t *variableSpec)
{
	bson_value_t *query = NULL;
	int64 limit = -1;
	bool hasExplicitCollation = false;

	char collationString[MAX_ICU_COLLATION_LENGTH] = "\0";
	while (bson_iter_next(deletionIter))
	{
		const char *field = bson_iter_key(deletionIter);

		if (strcmp(field, "q") == 0)
		{
			EnsureTopLevelFieldType("delete.deletes.q", deletionIter, BSON_TYPE_DOCUMENT);

			query = CreateBsonValueCopy(bson_iter_value(deletionIter));
		}
		else if (strcmp(field, "limit") == 0)
		{
			const bson_value_t *limitValue = bson_iter_value(deletionIter);
			if (!BsonTypeIsNumber(limitValue->value_type))
			{
				/* we treats arbitrary types as valid limit 0 */
				limit = 0;
			}
			else
			{
				/* reject non-integral values instead of truncating them */
				if (!IsBsonValueFixedInteger(limitValue))
				{
					ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
									errmsg("BSON field 'delete.deletes.limit' must"
										   " be the integer 0 or 1.")));
				}

				limit = BsonValueAsInt64(limitValue);
				if (limit != 0 && limit != 1)
				{
					ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
									errmsg("The limit field in delete objects must be 0 "
										   "or 1. Got " INT64_FORMAT, limit)));
				}
			}
		}
		else if (strcmp(field, "collation") == 0)
		{
			ReportFeatureUsage(FEATURE_COLLATION);

			const bson_value_t *collationValue = bson_iter_value(deletionIter);
			if (EnableCollation)
			{
				if (EnsureTopLevelFieldIsDocumentNullOrEmptyOk(
						"delete.collation", deletionIter))
				{
					ParseAndGetCollationString(collationValue,
											   collationString);
					hasExplicitCollation = true;
				}
			}
			else
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
								errmsg(
									"Collation support is disabled. "
									"Enable it to use 'delete.deletes.collation'.")));
			}
		}
		else if (strcmp(field, "hint") == 0)
		{
			/* We ignore this for now (TODO Support this?) */
			continue;
		}
		else if (strcmp(field, "comment") == 0)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
							errmsg("BSON field 'delete.deletes.comment' is not yet "
								   "supported")));
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_UNKNOWNBSONFIELD),
							errmsg(
								"The BSON field 'delete.deletes.%s' is not recognized as a valid field.",
								field)));
		}
	}

	if (query == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg(
							"The BSON field 'delete.deletes.q' is not present, but it is required")));
	}

	if (limit == -1)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg(
							"The BSON field 'delete.deletes.limit' is not present, but it is required")));
	}

	DeletionSpec *deletionSpec = palloc0(sizeof(DeletionSpec));
	deletionSpec->limit = limit;
	deletionSpec->deleteOneParams.query = query;
	deletionSpec->deleteOneParams.variableSpec = variableSpec;
	deletionSpec->deleteOneParams.hasExplicitCollation = hasExplicitCollation;

	strlcpy((char *) deletionSpec->deleteOneParams.collationString, collationString,
			strlen(collationString) + 1);

	return deletionSpec;
}


/*
 * ProcessBatchDeletion iterates over the deletes array and executes each
 * deletion, handling errors appropriately based on the WriteMode.
 *
 * If batchSpec->isOrdered is false, we continue with remaining tasks on
 * error.
 *
 * When writeMode is WriteMode_Txn_Proc and there is a single delete without
 * a transactionId, subtransactions are skipped: the whole transaction is
 * aborted and restarted on error, reducing WAL overhead.
 * Otherwise, each delete runs in its own subtransaction.
 */
static void
ProcessBatchDeletion(MongoCollection *collection, BatchDeletionSpec *batchSpec,
					 bool forceInline, text *transactionId,
					 BatchDeletionResult *batchResult,
					 WriteMode writeMode)
{
	PostProcessDeleteBatchSpec(batchSpec);
	List *deletions = batchSpec->deletionsProcessed;
	bool isOrdered = batchSpec->isOrdered;

	batchResult->ok = 1;
	batchResult->rowsDeleted = 0;
	batchResult->writeErrors = NIL;

	if (list_length(deletions) == 1)
	{
		int deleteIndex = 0;
		DeletionSpec *deletionSpec = linitial(deletions);
		if (writeMode == WriteMode_Txn_Proc && transactionId == NULL)
		{
			DoSingleDeletion(collection, deletionSpec, forceInline,
							 transactionId, batchResult, deleteIndex);
		}
		else
		{
			DoSingleDeletionWithSubTxn(collection, deletionSpec, forceInline,
									   transactionId, batchResult, deleteIndex);
		}
		return;
	}

	/* Multiple deletions: always use subtransactions for each */
	int nextDeleteIndex = 0;
	ListCell *deletionCell = NULL;
	foreach(deletionCell, deletions)
	{
		CHECK_FOR_INTERRUPTS();

		DeletionSpec *deletionSpec = lfirst(deletionCell);
		bool isSuccess = DoSingleDeletionWithSubTxn(collection, deletionSpec,
													forceInline, transactionId,
													batchResult, nextDeleteIndex);
		nextDeleteIndex++;

		if (!isSuccess && isOrdered)
		{
			/* stop trying delete operations after a failure if using ordered:true */
			break;
		}
	}
}


/*
 * Performs a single deletion without a subtransaction.
 * On failure, aborts the current transaction and starts a new one.
 * Applicable only for deletes invoked via a procedure (WriteMode_Txn_Proc).
 */
static bool
DoSingleDeletion(MongoCollection *collection,
				 DeletionSpec *deletionSpec,
				 bool forceInline, text *transactionId,
				 BatchDeletionResult *batchResult,
				 int deleteIndex)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	volatile bool isSuccess = false;
	volatile uint64 rowsDeleted = 0;

	PG_TRY();
	{
		rowsDeleted = ProcessDeletion(collection, deletionSpec, forceInline,
									  transactionId);
		batchResult->rowsDeleted += rowsDeleted;
		isSuccess = true;
	}
	PG_CATCH();
	{
		MemoryContext oldContext = MemoryContextSwitchTo(
			batchResult->resultMemoryContext);
		ErrorData *errorData = CopyErrorDataAndFlush();
		MemoryContextSwitchTo(oldContext);

		if (IsOperatorInterventionError(errorData))
		{
			ReThrowError(errorData);
		}

		PopAllActiveSnapshots();
		AbortCurrentTransaction();
		StartTransactionCommand();

		oldContext = MemoryContextSwitchTo(batchResult->resultMemoryContext);
		batchResult->writeErrors = lappend(batchResult->writeErrors,
										   GetWriteErrorFromErrorData(errorData,
																	  deleteIndex,
																	  batchResult->
																	  resultMemoryContext,
																	  &batchResult->
																	  indexNameCache));
		MemoryContextSwitchTo(oldContext);
		FreeErrorData(errorData);
		isSuccess = false;
	}
	PG_END_TRY();
	return isSuccess;
}


/*
 * Performs a single deletion in a subtransaction, to allow us to continue
 * after an error.
 */
static bool
DoSingleDeletionWithSubTxn(MongoCollection *collection,
						   DeletionSpec *deletionSpec,
						   bool forceInline, text *transactionId,
						   BatchDeletionResult *batchResult,
						   int deleteIndex)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	volatile bool isSuccess = false;
	volatile uint64 rowsDeleted = 0;

	/* use a subtransaction to correctly handle failures */
	MemoryContext oldContext = CurrentMemoryContext;
	ResourceOwner oldOwner = CurrentResourceOwner;
	BeginInternalSubTransaction(NULL);

	PG_TRY();
	{
		rowsDeleted = ProcessDeletion(collection, deletionSpec, forceInline,
									  transactionId);

		/* Commit the inner transaction, return to outer xact context */
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;

		batchResult->rowsDeleted += rowsDeleted;
		isSuccess = true;
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldContext);
		ErrorData *errorData = CopyErrorDataAndFlush();

		/* Abort inner transaction */
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;

		if (IsOperatorInterventionError(errorData))
		{
			ReThrowError(errorData);
		}

		MemoryContextSwitchTo(batchResult->resultMemoryContext);
		batchResult->writeErrors = lappend(batchResult->writeErrors,
										   GetWriteErrorFromErrorData(errorData,
																	  deleteIndex,
																	  batchResult->
																	  resultMemoryContext,
																	  &batchResult->
																	  indexNameCache));
		MemoryContextSwitchTo(oldContext);
		FreeErrorData(errorData);
		isSuccess = false;
	}
	PG_END_TRY();
	return isSuccess;
}


static pgbson *
ProcessBatchDeleteUnsharded(MongoCollection *collection, BatchDeletionSpec *batchSpec,
							text *transactionId)
{
	Assert(collection->shardKey == NULL);

	pgbson *deleteWorkerSpecs = SerializeDeleteWorkerSpecForUnsharded(batchSpec);

	/* since this is unsharded, the keyHash is just the collection id. */
	int shardKeyHash = collection->collectionId;
	return CallDeleteWorker(collection, deleteWorkerSpecs,
							shardKeyHash, transactionId, batchSpec->deletionSequence);
}


/*
 * ProcessDeletion processes a single deletion operation defined in
 * deletionSpec on the given collection.
 */
static uint64
ProcessDeletion(MongoCollection *collection, DeletionSpec *deletionSpec,
				bool forceInlineWrites, text *transactionId)
{
	if (EnableCollation && !deletionSpec->deleteOneParams.hasExplicitCollation)
	{
		strlcpy((char *) deletionSpec->deleteOneParams.collationString,
				collection->options.collationString,
				sizeof(deletionSpec->deleteOneParams.collationString));
	}

	if (deletionSpec->deleteOneParams.returnDeletedDocument)
	{
		ereport(ERROR, (errmsg("cannot return deleted document via "
							   "regular delete")));
	}

	pgbson *query = PgbsonInitFromDocumentBsonValue(deletionSpec->deleteOneParams.query);

	/* determine whether query filters by a single shard key value */
	int64 shardKeyHash = 0;

	/* if the collection is sharded, check whether we can use a single hash value */
	bool isShardKeyValueCollationAware = false;
	bool hasShardKeyValueFilter =
		ComputeShardKeyHashForQuery(collection->shardKey, collection->collectionId, query,
									&shardKeyHash, &isShardKeyValueCollationAware);

	/* determine whether query filters by a single object ID */
	bson_iter_t queryDocIter;
	PgbsonInitIterator(query, &queryDocIter);

	uint64_t result = 0;
	const char *collationString = deletionSpec->deleteOneParams.collationString;
	bool applyCollationToShardKeyValue = IsCollationApplicable(collationString) &&
										 isShardKeyValueCollationAware;
	if (deletionSpec->limit == 0)
	{
		if (applyCollationToShardKeyValue)
		{
			/* if shard key value is collation sensitive, we distribute the query */
			/* by omitting the shard key value filter */
			hasShardKeyValueFilter = false;
		}

		/*
		 * Delete as many document as match the query. This is not a retryable
		 * operation, so we ignore transactionId.
		 *
		 * When EnableDeleteManyWorkerPushdown is set and the collection is
		 * distributed (sharded and not already on a local shard), push the
		 * delete to workers via delete_worker. Each worker runs the DELETE
		 * locally on its shard and returns the deleted count, avoiding CTE
		 * intermediate result overhead on the coordinator.
		 */
		bool useWorkerPath = EnableDeleteManyWorkerPushdown &&
							 collection->shardTableName[0] == '\0' &&
							 collection->shardKey != NULL;
		if (useWorkerPath)
		{
			result = CallDeleteWorkerForDeleteMany(
				collection, &deletionSpec->deleteOneParams,
				hasShardKeyValueFilter, shardKeyHash);
		}
		else
		{
			result = DeleteAllMatchingDocuments(
				collection, query,
				deletionSpec->deleteOneParams.variableSpec,
				collationString, hasShardKeyValueFilter,
				shardKeyHash);
		}
		pfree(query);
		return result;
	}

	bson_value_t idFromQueryDocument = { 0 };
	bool errorOnConflict = false;
	bool queryHasNonIdFilters = false;
	bool isIdFilterCollationAware = false;
	bool hasObjectIdFilter =
		TraverseQueryDocumentAndGetId(&queryDocIter, &idFromQueryDocument,
									  errorOnConflict, &queryHasNonIdFilters,
									  &isIdFilterCollationAware);
	DeleteOneResult deleteOneResult = { 0 };

	/* With limit = 1, we currently target only one shard for the deletion. */
	/* If the shard key value is collation-sensitive, we cannot target a single */
	/* shard with it.*/
	/* We then fall on any _id value filter. If none is provided, we fail. */
	bool useShardKeyValueFilter = hasShardKeyValueFilter &&
								  !applyCollationToShardKeyValue;
	if (useShardKeyValueFilter)
	{
		/*
		 * Delete at most 1 document that matches the query on a single shard.
		 *
		 * For unsharded collection, this is the shard that contains all the
		 * data.
		 */
		CallDeleteOne(collection, &deletionSpec->deleteOneParams, shardKeyHash,
					  transactionId, forceInlineWrites, &deleteOneResult);
	}
	else if (hasObjectIdFilter)
	{
		/*
		 * Delete at most 1 document that matches an _id equality filter from
		 * a sharded collection without specifying a a shard key filter.
		 */
		DeleteOneObjectId(collection, &deletionSpec->deleteOneParams,
						  &idFromQueryDocument, isIdFilterCollationAware,
						  queryHasNonIdFilters, forceInlineWrites,
						  transactionId, &deleteOneResult);
	}
	else
	{
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("delete query with limit 1 must include either "
							   "_id or%s shard key filter",
							   isShardKeyValueCollationAware ?
							   " collation-insensitive" : "")));
	}

	result = deleteOneResult.isRowDeleted ? 1 : 0;


	pfree(query);
	return result;
}


/*
 * DeleteAllMatchingDocuments deletes all documents that match the query.
 */
static void
FormDeleteAllMatchingDocumentsQuery(MongoCollection *collection,
									pgbson *queryDoc,
									const bson_value_t *variableSpec,
									const char *collationString,
									bool hasShardKeyValueFilter,
									int64 shardKeyHash,
									bool forceBsonOutput,
									DeleteQueryParserState *state)
{
	uint64 collectionId = collection->collectionId;

	bool applyCollation = IsCollationApplicable(collationString);

	bool queryHasNonIdFilters = false;
	bool isIdFilterCollationAware = false;
	pgbson *objectIdFilter = GetObjectIdFilterFromQueryDocument(queryDoc,
																&queryHasNonIdFilters,
																&isIdFilterCollationAware);
	bool applyObjectIdFilter = objectIdFilter != NULL;
	if (applyObjectIdFilter && applyCollation)
	{
		/* if the _id filter value is collation-sensitive, we will omit */
		/* filtering by _id in the WHERE clause. */
		applyObjectIdFilter = !isIdFilterCollationAware;
	}

	state->argCount = 0;
	int nextSqlArgIndex = 1;

	initStringInfo(&state->deleteQuery);
	appendStringInfoString(&state->deleteQuery,
						   forceBsonOutput ? "WITH d AS (DELETE FROM " :
						   "DELETE FROM ");

	if (collection->shardTableName[0] != '\0')
	{
		appendStringInfo(&state->deleteQuery, " %s.%s", ApiDataSchemaName,
						 collection->shardTableName);
	}
	else
	{
		appendStringInfo(&state->deleteQuery, " %s.documents_" UINT64_FORMAT,
						 ApiDataSchemaName,
						 collectionId);
	}

	pgbson *variableSpecBson = NULL;
	if (queryHasNonIdFilters)
	{
		variableSpecBson = variableSpec != NULL &&
						   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
						   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;
	}

	bool applyVariableSpec = variableSpecBson != NULL;
	if (applyVariableSpec || applyCollation)
	{
		/* utilize the collation and/or variables in matching the document */
		appendStringInfo(&state->deleteQuery,
						 " WHERE %s.bson_query_match(document, $1::%s.bson, $2::%s.bson, $3::text)",
						 DocumentDBApiInternalSchemaName, CoreSchemaName, CoreSchemaName);

		state->argCount += 3;
		nextSqlArgIndex = 4;
	}
	else
	{
		appendStringInfo(&state->deleteQuery,
						 " WHERE document OPERATOR(%s.@@) $1::%s",
						 ApiCatalogSchemaName, FullBsonTypeName);

		state->argCount++;
		nextSqlArgIndex = 2;
	}

	state->preparedQueryKey = (applyVariableSpec || applyCollation) ?
							  QUERY_DELETE_WITH_FILTER_LET_AND_COLLATION :
							  QUERY_DELETE_WITH_FILTER;

	int shardKeyArgIndex = -1;
	if (hasShardKeyValueFilter)
	{
		state->preparedQueryKey = (applyVariableSpec || applyCollation) ?
								  QUERY_DELETE_WITH_FILTER_SHARDKEY_LET_AND_COLLATION :
								  QUERY_DELETE_WITH_FILTER_SHARDKEY;
		appendStringInfo(&state->deleteQuery, " AND shard_key_value = $%d",
						 nextSqlArgIndex);

		state->argCount++;
		shardKeyArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
	}

	int objectIdArgIndex = -1;
	if (applyObjectIdFilter)
	{
		if (hasShardKeyValueFilter)
		{
			state->preparedQueryKey = (applyVariableSpec || applyCollation) ?
									  QUERY_DELETE_WITH_FILTER_SHARDKEY_ID_LET_AND_COLLATION
									  :
									  QUERY_DELETE_WITH_FILTER_SHARDKEY_ID;

			appendStringInfo(&state->deleteQuery,
							 " AND object_id OPERATOR(%s.=) $%d::%s",
							 CoreSchemaName, nextSqlArgIndex, FullBsonTypeName);
		}
		else
		{
			state->preparedQueryKey = (applyVariableSpec || applyCollation) ?
									  QUERY_DELETE_WITH_FILTER_ID_LET_AND_COLLATION :
									  QUERY_DELETE_WITH_FILTER_ID;

			appendStringInfo(&state->deleteQuery,
							 " AND object_id OPERATOR(%s.=) $%d::%s",
							 CoreSchemaName, nextSqlArgIndex, FullBsonTypeName);
		}

		state->argCount++;
		objectIdArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
	}

	state->argValues = palloc0(sizeof(Datum) * state->argCount);
	state->argTypes = palloc0(sizeof(Oid) * state->argCount);

	state->argNulls = palloc0(sizeof(char) * state->argCount);
	memset(state->argNulls, ' ', state->argCount);

	/* assign query value */
	Oid bsonTypeId = BsonTypeId();
	state->argTypes[0] = bsonTypeId;
	state->argValues[0] = PointerGetDatum(queryDoc);

	if (applyVariableSpec || applyCollation)
	{
		/* set the variable spec */
		state->argTypes[1] = bsonTypeId;
		state->argValues[1] = applyVariableSpec ?
							  PointerGetDatum(variableSpecBson) :
							  PointerGetDatum(PgbsonInitEmpty());

		/* set the collation string */
		state->argTypes[2] = TEXTOID;
		state->argValues[2] = applyCollation ? CStringGetTextDatum(collationString) :
							  CStringGetTextDatum("");
	}

	/* set shard key value */
	if (shardKeyArgIndex != -1)
	{
		state->argTypes[shardKeyArgIndex] = INT8OID;
		state->argValues[shardKeyArgIndex] = Int64GetDatum(shardKeyHash);
	}

	/* set object id value */
	if (objectIdArgIndex != -1)
	{
		state->argTypes[objectIdArgIndex] = BYTEAOID;
		state->argValues[objectIdArgIndex] = PointerGetDatum(
			CastPgbsonToBytea(objectIdFilter));
	}

	if (forceBsonOutput)
	{
		appendStringInfo(&state->deleteQuery,
						 " RETURNING 1) SELECT %s.bson_build_document('n'::text, COUNT(*)::int8, 'ok'::text, 1::float8) AS document FROM d",
						 CoreSchemaName);
	}
}


/*
 * DeleteAllMatchingDocuments deletes all documents that match the query.
 */
static uint64
DeleteAllMatchingDocuments(MongoCollection *collection, pgbson *queryDoc,
						   const bson_value_t *variableSpec,
						   const char *collationString, bool hasShardKeyValueFilter,
						   int64 shardKeyHash)
{
	SPI_connect();

	DeleteQueryParserState state = { 0 };

	/* Generate the executable DELETE form because this path runs it through SPI. */
	bool forceBsonOutput = false;
	FormDeleteAllMatchingDocumentsQuery(collection, queryDoc, variableSpec,
										collationString, hasShardKeyValueFilter,
										shardKeyHash, forceBsonOutput, &state);

	bool readOnly = false;
	long maxTupleCount = 0;
	SPIPlanPtr plan = GetSPIQueryPlanWithLocalShard(collection->collectionId,
													collection->shardTableName,
													state.preparedQueryKey,
													state.deleteQuery.data,
													state.argTypes,
													state.argCount);

	if (collection->shardKey != NULL && EnableCommutativeDeleteMany)
	{
		/*
		 * In distributed scenarios, enable commutative writes to improve
		 * deleteMany performance. The GUC is scoped to just this query
		 * execution to avoid leaking into subsequent operations (e.g., updates)
		 * in the same transaction.
		 */
		RunMultiValueQueryWithCommutativeWrites(state.deleteQuery.data, plan,
												state.argCount,
												state.argTypes, state.argValues,
												state.argNulls,
												readOnly, maxTupleCount);
	}
	else
	{
		SPI_execute_plan(plan, state.argValues, state.argNulls, readOnly,
						 maxTupleCount);
	}

	uint64 rowsDeleted = SPI_processed;

	pfree(state.deleteQuery.data);

	SPI_finish();

	return rowsDeleted;
}


/*
 * SerializeDeleteManyParams serializes the parameters of a deleteMany operation
 * into a BSON spec that is shipped to the delete worker.
 *
 * Format: {"deleteMany": {query: ..., collation: ..., variableSpec: ...}}
 */
static pgbson *
SerializeDeleteManyParams(const DeleteOneParams *deleteManyParams)
{
	pgbson_writer commandWriter;
	pgbson_writer writer;
	PgbsonWriterInit(&commandWriter);

	PgbsonWriterStartDocument(&commandWriter, "deleteMany", 10, &writer);

	if (deleteManyParams->query != NULL)
	{
		PgbsonWriterAppendValue(&writer, "query", 5, deleteManyParams->query);
	}

	if (deleteManyParams->variableSpec != NULL &&
		deleteManyParams->variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&writer, "variableSpec", 12,
								deleteManyParams->variableSpec);
	}

	if (IsCollationApplicable(deleteManyParams->collationString))
	{
		PgbsonWriterAppendUtf8(&writer, "collation", 9,
							   deleteManyParams->collationString);
	}

	PgbsonWriterEndDocument(&commandWriter, &writer);
	return PgbsonWriterGetPgbson(&commandWriter);
}


/*
 * DeserializeDeleteManyWorkerSpec reconstructs the deleteMany parameters from the
 * BSON spec produced by SerializeDeleteManyParams on a worker node.
 */
static void
DeserializeDeleteManyWorkerSpec(const bson_value_t *workerSpecValue,
								DeleteOneParams *deleteManyParams)
{
	bson_iter_t commandIter;
	BsonValueInitIterator(workerSpecValue, &commandIter);

	while (bson_iter_next(&commandIter))
	{
		const char *key = bson_iter_key(&commandIter);
		if (strcmp(key, "query") == 0)
		{
			deleteManyParams->query = CreateBsonValueCopy(bson_iter_value(
															  &commandIter));
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			deleteManyParams->variableSpec = CreateBsonValueCopy(
				bson_iter_value(&commandIter));
		}
		else if (strcmp(key, "collation") == 0)
		{
			const char *collationString = bson_iter_utf8(&commandIter, NULL);
			if (IsCollationValid(collationString))
			{
				strlcpy((char *) deleteManyParams->collationString,
						collationString,
						sizeof(deleteManyParams->collationString));
			}
		}
	}
}


/*
 * CallDeleteWorkerForDeleteMany pushes a deleteMany operation to worker nodes
 * via the delete_worker function. Each worker runs the DELETE locally on its
 * shard and returns the deleted count. The coordinator sums the counts from all
 * shards.
 *
 * When hasShardKeyValueFilter is true, the query is routed to a single shard.
 * Otherwise, it fans out to all shards.
 */
static uint64
CallDeleteWorkerForDeleteMany(MongoCollection *collection,
							  const DeleteOneParams *deleteManyParams,
							  bool hasShardKeyValueFilter,
							  int64 shardKeyHash)
{
	uint64 rowsDeleted = 0;

	int spiResult = SPI_connect();
	if (spiResult != SPI_OK_CONNECT)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("Could not connect to SPI for deleteMany worker")));
	}

	pgbson *serializedSpec = SerializeDeleteManyParams(deleteManyParams);

	int argCount = 6;
	Datum argValues[6] = { 0 };
	char argNulls[6] = { ' ', ' ', ' ', ' ', 'n', 'n' };
	Oid argTypes[6] = {
		INT8OID, INT8OID, REGCLASSOID, DocumentDBCoreBsonTypeId(),
		BYTEAOID, TEXTOID
	};

	argValues[0] = UInt64GetDatum(collection->collectionId);
	argValues[1] = Int64GetDatum(shardKeyHash);
	argValues[2] = ObjectIdGetDatum(InvalidOid);
	argValues[3] = PointerGetDatum(serializedSpec);

	StringInfoData queryBuf;
	initStringInfo(&queryBuf);

	/* Keep the shard-OID placeholder constant so generic plans can replace it. */
	appendStringInfo(&queryBuf,
					 "SELECT %s.delete_worker($1, $2, 0::pg_catalog.regclass, $4::%s.bson,"
					 " $5::%s.bsonsequence, $6) FROM %s.documents_"
					 UINT64_FORMAT,
					 DocumentDBApiInternalSchemaName,
					 CoreSchemaNameV2, CoreSchemaNameV2,
					 ApiDataSchemaName, collection->collectionId);

	if (hasShardKeyValueFilter)
	{
		appendStringInfoString(&queryBuf, " WHERE shard_key_value = $2");
	}

	bool readOnly = false;
	AllowNestedDistributionInCurrentTransaction();

	if (hasShardKeyValueFilter)
	{
		SPIPlanPtr plan = GetSPIQueryPlan(collection->collectionId,
										  QUERY_CALL_DELETE_MANY_WORKER_SHARDKEY,
										  queryBuf.data, argTypes, argCount);
		spiResult = SPI_execute_plan(plan, argValues, argNulls, readOnly, 0);
	}
	else
	{
		/* Fanout dispatch needs bound parameters during distributed planning. */
		spiResult = SPI_execute_with_args(queryBuf.data, argCount, argTypes,
										  argValues, argNulls, readOnly, 0);
	}

	if (spiResult != SPI_OK_SELECT)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("deleteMany worker query failed with SPI result %d",
							   spiResult)));
	}

	/* Aggregate deleted counts from all shards */
	for (uint64 i = 0; i < SPI_processed; i++)
	{
		bool valIsNull = false;
		Datum resultDatum = SPI_getbinval(SPI_tuptable->vals[i],
										  SPI_tuptable->tupdesc, 1, &valIsNull);
		if (valIsNull)
		{
			continue;
		}

		pgbson *resultBson = DatumGetPgBson(resultDatum);
		pgbsonelement resultElement;
		PgbsonToSinglePgbsonElement(resultBson, &resultElement);
		if (strcmp(resultElement.path, "d") != 0 ||
			resultElement.bsonValue.value_type != BSON_TYPE_INT64)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"delete_worker returned an unexpected delete count")));
		}

		rowsDeleted += resultElement.bsonValue.value.v_int64;
	}

	pfree(queryBuf.data);
	SPI_finish();

	return rowsDeleted;
}


static Node *
ReplaceQueryTreeArgsForDelete(Node *node, void *context)
{
	if (node == NULL)
	{
		return NULL;
	}

	if (IsA(node, Query))
	{
		return (Node *) query_tree_mutator((Query *) node,
										   ReplaceQueryTreeArgsForDelete,
										   context,
										   QTW_DONT_COPY_QUERY);
	}

	if (IsA(node, Param))
	{
		Param *param = (Param *) node;
		DeleteQueryParserState *state = (DeleteQueryParserState *) context;
		if (param->paramkind == PARAM_EXTERN)
		{
			int paramIndex = param->paramid - 1;
			Oid constType = state->argTypes[paramIndex];
			bool typByVal;
			int16 typLen;
			get_typlenbyval(param->paramtype, &typLen, &typByVal);
			return (Node *) makeConst(constType, -1, InvalidOid, typLen,
									  state->argValues[paramIndex],
									  state->argNulls[paramIndex] == 'n', typByVal);
		}
	}

	return expression_tree_mutator(node, ReplaceQueryTreeArgsForDelete, context);
}


static Query *
TransformDeleteQuery(DeleteQueryParserState *state)
{
	List *rawParseTree = pg_parse_query(state->deleteQuery.data);
	ParseState *pstate = make_parsestate(NULL);
	pstate->p_sourcetext = state->deleteQuery.data;
	setup_parse_fixed_parameters(pstate, state->argTypes, state->argCount);
	Query *querytree = transformTopLevelStmt(pstate, linitial(rawParseTree));
	querytree = (Query *) query_tree_mutator(querytree,
											 ReplaceQueryTreeArgsForDelete,
											 state, QTW_DONT_COPY_QUERY);
	free_parsestate(pstate);

	return querytree;
}


/*
 * Generates the delete query tree consumed by the planner hook without executing it.
 */
Query *
GenerateDeleteQuery(text *database, pgbson *deleteSpec, bool setStatementTimeout)
{
	ThrowIfServerOrTransactionReadOnly();

	bson_iter_t deleteCommandIter;
	PgbsonInitIterator(deleteSpec, &deleteCommandIter);

	pgbsonsequence *deleteDocs = NULL;
	Datum databaseDatum = database == NULL ? (Datum) 0 : PointerGetDatum(database);
	BatchDeletionSpec *batchSpec = BuildBatchDeletionSpec(&deleteCommandIter,
														  deleteDocs,
														  &databaseDatum);

	Datum collectionNameDatum = CStringGetTextDatum(batchSpec->collectionName);
	MongoCollection *collection =
		GetMongoCollectionByNameDatum(databaseDatum, collectionNameDatum,
									  RowExclusiveLock);

	PostProcessDeleteBatchSpec(batchSpec);

	if (list_length(batchSpec->deletionsProcessed) != 1)
	{
		ereport(ERROR, (errmsg(
							"delete request must contain exactly one delete document")));
	}

	DeletionSpec *deletionSpec = linitial(batchSpec->deletionsProcessed);
	if (EnableCollation && collection != NULL &&
		!deletionSpec->deleteOneParams.hasExplicitCollation)
	{
		strlcpy((char *) deletionSpec->deleteOneParams.collationString,
				collection->options.collationString,
				sizeof(deletionSpec->deleteOneParams.collationString));
	}

	ValidateQueryDocumentValue(deletionSpec->deleteOneParams.query);

	/* Preserve delete-spec validation before reporting a missing collection. */
	if (collection == NULL)
	{
		ereport(ERROR, (errmsg(
							"Cannot find collection \"%s\" in database for delete request",
							batchSpec->collectionName)));
	}

	Oid shardOid = TryGetCollectionShardTable(collection, NoLock);
	if (shardOid == InvalidOid)
	{
		collection->shardTableName[0] = '\0';
	}

	pgbson *query = PgbsonInitFromDocumentBsonValue(
		deletionSpec->deleteOneParams.query);
	int64 shardKeyHash = 0;
	bool isShardKeyValueCollationAware = false;
	bool hasShardKeyValueFilter =
		ComputeShardKeyHashForQuery(collection->shardKey, collection->collectionId,
									query, &shardKeyHash,
									&isShardKeyValueCollationAware);
	bool applyCollationToShardKeyValue =
		IsCollationApplicable(deletionSpec->deleteOneParams.collationString) &&
		isShardKeyValueCollationAware;
	if (applyCollationToShardKeyValue)
	{
		hasShardKeyValueFilter = false;
	}

	DeleteQueryParserState state = { 0 };
	if (deletionSpec->limit == 1)
	{
		bson_value_t idFromQueryDocument = { 0 };
		bool errorOnConflict = false;
		bool queryHasNonIdFilters = false;
		bool isIdFilterCollationAware = false;
		bson_iter_t queryDocIter;
		PgbsonInitIterator(query, &queryDocIter);
		bool hasObjectIdFilter =
			TraverseQueryDocumentAndGetId(&queryDocIter, &idFromQueryDocument,
										  errorOnConflict, &queryHasNonIdFilters,
										  &isIdFilterCollationAware);

		/* With limit = 1, we currently target only one shard for the deletion. */
		/* If the shard key value is collation-sensitive, we cannot target a single */
		/* shard with it.*/
		/* We then fall on any _id value filter. If none is provided, we fail. */
		bool useShardKeyValueFilter = hasShardKeyValueFilter &&
									  !applyCollationToShardKeyValue;
		if (useShardKeyValueFilter)
		{
			/*
			 * Delete at most 1 document that matches the query on a single shard.
			 *
			 * For unsharded collection, this is the shard that contains all the
			 * data.
			 */
			FormDeleteOneQuery(collection, &deletionSpec->deleteOneParams, shardKeyHash,
							   &state);
		}
		else if (hasObjectIdFilter)
		{
			/*
			 * Delete at most 1 document that matches an _id equality filter from
			 * a sharded collection without specifying a a shard key filter.
			 */
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg(
								"in query mode, delete query with limit 1 on a sharded collection "
								"must include the shard key when not using an _id filter")));
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("delete query with limit 1 must include either "
								   "_id or%s shard key filter",
								   isShardKeyValueCollationAware ?
								   " collation-insensitive" : "")));
		}
	}
	else
	{
		bool forceBsonOutput = true;
		FormDeleteAllMatchingDocumentsQuery(
			collection, query, deletionSpec->deleteOneParams.variableSpec,
			deletionSpec->deleteOneParams.collationString,
			hasShardKeyValueFilter, shardKeyHash, forceBsonOutput, &state);
	}

	return TransformDeleteQuery(&state);
}


void
CallDeleteOne(MongoCollection *collection, DeleteOneParams *deleteOneParams,
			  int64 shardKeyHash, text *transactionId, bool forceInlineWrites,
			  DeleteOneResult *result)
{
	/* In single node scenarios (like DocumentDB where we can inline the write, call the internal)
	 * delete functions directly.
	 * Alternatively in a distributed scenario, if the shard is colocated on the current node anyway,
	 * then we don't need to go remote - we can simply call the delete internal functions directly.
	 */
	if (DefaultInlineWriteOperations || collection->shardTableName[0] != '\0' ||
		forceInlineWrites)
	{
		DeleteOneInternalCore(collection, shardKeyHash, deleteOneParams,
							  transactionId, result);
	}
	else
	{
		/*
		 * If the cluster supports it, and we need to go remote, call the update worker
		 * function with the appropriate spec args.
		 */
		pgbsonsequence *docSequence = NULL;
		pgbson *workerResult = CallDeleteWorker(collection,
												SerializeDeleteOneParams(deleteOneParams),
												shardKeyHash, transactionId, docSequence);
		DeserializeWorkerDeleteResultForDeleteOne(workerResult, result);
	}
}


static pgbson *
CallDeleteWorker(MongoCollection *collection,
				 pgbson *serializedDeleteSpec,
				 int64 shardKeyHash,
				 text *transactionId,
				 pgbsonsequence *sequence)
{
	int argCount = 6;
	Datum argValues[6] = { 0 };

	/* whitespace means not null, n means null */
	char argNulls[6] = { ' ', ' ', ' ', ' ', 'n', 'n' };
	Oid argTypes[6] = { INT8OID, INT8OID, REGCLASSOID, BYTEAOID, BYTEAOID, TEXTOID };

	argValues[0] = UInt64GetDatum(collection->collectionId);

	/* p_shard_key_value */
	argValues[1] = Int64GetDatum(shardKeyHash);

	/* p_shard_oid */
	argValues[2] = ObjectIdGetDatum(InvalidOid);

	argValues[3] = PointerGetDatum(serializedDeleteSpec);

	if (sequence != NULL)
	{
		argValues[4] = PointerGetDatum(sequence);
		argNulls[4] = ' ';
	}

	if (transactionId != NULL)
	{
		argValues[5] = PointerGetDatum(transactionId);
		argNulls[5] = ' ';
	}

	bool readOnly = false;

	Datum resultDatum[1] = { 0 };
	bool isNulls[1] = { true };
	int numResults = 1;

	/* For generic plans, $3 stays a parameter because the plan is built before the values are known.
	 * The worker planner only replaces a constant with the shard OID, writing 0 in query text makes it constant in every plan.
	 */
	const char *shardOidArg = EnableDeleteWorkerPlanCache ? "0" :
							  "$3";
	StringInfoData deleteQuery;
	initStringInfo(&deleteQuery);
	appendStringInfo(&deleteQuery,
					 "SELECT %s.delete_worker($1, $2, %s, $4::%s.bson, $5::%s.bsonsequence, $6) FROM %s.documents_"
					 UINT64_FORMAT,
					 DocumentDBApiInternalSchemaName, shardOidArg, CoreSchemaNameV2,
					 CoreSchemaNameV2, ApiDataSchemaName, collection->collectionId);

	if (EnableDeleteWorkerPlanCache)
	{
		/* Keep the dispatch statement reusable across shard key values. */
		appendStringInfoString(&deleteQuery, " WHERE shard_key_value = $2");

		if (SPI_connect() != SPI_OK_CONNECT)
		{
			ereport(ERROR, (errmsg("could not connect to SPI manager")));
		}

		int gucLevel = NewGUCNestLevel();
		AllowNestedDistributionInCurrentTransaction();

		SPIPlanPtr plan = GetSPIQueryPlan(collection->collectionId,
										  QUERY_CALL_DELETE_WORKER,
										  deleteQuery.data, argTypes, argCount);

		long maxTupleCount = 1;
		if (SPI_execute_plan(plan, argValues, argNulls, readOnly, maxTupleCount) !=
			SPI_OK_SELECT)
		{
			ereport(ERROR, (errmsg("could not run SPI plan")));
		}

		if (SPI_processed > 0 && SPI_tuptable != NULL)
		{
			int columnNumber = 1;
			Datum tupleDatum = SPI_getbinval(SPI_tuptable->vals[0],
											 SPI_tuptable->tupdesc, columnNumber,
											 &isNulls[0]);
			if (!isNulls[0])
			{
				/* Preserve the BSON response after SPI_finish frees its context. */
				bool typeByValue = false;
				int typeLength = -1;
				resultDatum[0] = SPI_datumTransfer(tupleDatum, typeByValue,
												   typeLength);
			}
		}

		RollbackGUCChange(gucLevel);

		if (SPI_finish() != SPI_OK_FINISH)
		{
			ereport(ERROR, (errmsg("could not finish SPI connection")));
		}
	}
	else
	{
		appendStringInfo(&deleteQuery, " WHERE shard_key_value = %ld", shardKeyHash);
		RunMultiValueQueryWithNestedDistribution(deleteQuery.data, argCount, argTypes,
												 argValues, argNulls, readOnly,
												 SPI_OK_SELECT, resultDatum, isNulls,
												 numResults);
	}

	pfree(deleteQuery.data);

	if (isNulls[0])
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("delete_worker should not return null")));
	}
	pgbson *resultPgbson = DatumGetPgBson(resultDatum[0]);

	return resultPgbson;
}


static void
DeleteOneInternalCore(MongoCollection *collection, int64 shardKeyHash,
					  DeleteOneParams *deleteOneParams,
					  text *transactionId, DeleteOneResult *deleteOneResult)
{
	if (transactionId != NULL)
	{
		/* transaction ID specified, use retryable write path */
		RetryableWriteResult writeResult;

		/*
		 * If a retry record exists, delete it since only a single retry is allowed.
		 */
		if (DeleteRetryRecord(collection->collectionId, shardKeyHash, transactionId,
							  &writeResult))
		{
			/*
			 * Get rows affected from the retry record.
			 */
			deleteOneResult->isRowDeleted = writeResult.rowsAffected > 0;

			deleteOneResult->resultDeletedDocument = writeResult.resultDocument;
		}
		else
		{
			/*
			 * No retry record exists, delete the row and get the object ID.
			 */
			DeleteOneInternal(collection, deleteOneParams, shardKeyHash,
							  deleteOneResult);

			/*
			 * Remember that we performed a retryable write with the given
			 * transaction ID.
			 */
			InsertRetryRecord(collection->collectionId, shardKeyHash, transactionId,
							  deleteOneResult->objectId, deleteOneResult->isRowDeleted,
							  deleteOneResult->resultDeletedDocument);
		}
	}
	else
	{
		/*
		 * No transaction ID specified, do regular delete.
		 */
		DeleteOneInternal(collection, deleteOneParams, shardKeyHash, deleteOneResult);
	}
}


/*
 * command_delete_one handles a single deletion on a shard.
 */
Datum
command_delete_one(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errmsg("This function is deprecated and should not be called")));
}


Datum
command_delete_worker(PG_FUNCTION_ARGS)
{
	uint64 collectionId = PG_GETARG_INT64(0);
	int64 shardKeyHash = PG_GETARG_INT64(1);
	Oid shardOid = PG_GETARG_OID(2);
	pgbson *deleteInternalSpec = PG_GETARG_PGBSON_PACKED(3);

	if (shardOid == InvalidOid)
	{
		/* The planner is expected to replace this */
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("Explicit shardOid must be set - this is a server bug"),
						errdetail_log(
							"Explicit shardOid must be set - this is a server bug")));
	}

	pgbsonsequence *specDocuments = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(4);
	text *transactionId = PG_ARGISNULL(5) ? NULL : PG_GETARG_TEXT_PP(5);

	ThrowIfServerOrTransactionReadOnly();
	AllowNestedDistributionInCurrentTransaction();
	pgbsonelement commandElement;
	PgbsonToSinglePgbsonElement(deleteInternalSpec, &commandElement);

	pgbson *serializedResult;
	if (strcmp(commandElement.path, "deleteOne") == 0)
	{
		DeleteOneParams deleteOneParams = { 0 };
		DeserializeDeleteWorkerSpecForDeleteOne(&commandElement.bsonValue,
												&deleteOneParams);

		DeleteOneResult result;
		memset(&result, 0, sizeof(result));

		MongoCollection mongoCollection = { 0 };
		UpdateMongoCollectionUsingIds(&mongoCollection, collectionId, shardOid);

		DeleteOneInternalCore(&mongoCollection, shardKeyHash, &deleteOneParams,
							  transactionId,
							  &result);

		serializedResult = SerializeDeleteOneResult(&result);
	}
	else if (strcmp(commandElement.path, "deleteMany") == 0)
	{
		/*
		 * deleteMany on worker: run the DELETE locally on this shard and return
		 * the deleted count as BSON. The local shard table holds only this
		 * shard's rows, so no shard_key_value filter is needed here.
		 */
		DeleteOneParams deleteManyParams = { 0 };
		DeserializeDeleteManyWorkerSpec(&commandElement.bsonValue,
										&deleteManyParams);

		MongoCollection mongoCollection = { 0 };
		UpdateMongoCollectionUsingIds(&mongoCollection, collectionId, shardOid);

		pgbson *query = PgbsonInitFromDocumentBsonValue(deleteManyParams.query);
		bool hasShardKeyValueFilter = false;
		uint64 deletedCount = DeleteAllMatchingDocuments(
			&mongoCollection, query, deleteManyParams.variableSpec,
			deleteManyParams.collationString, hasShardKeyValueFilter,
			shardKeyHash);

		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		PgbsonWriterAppendInt64(&writer, "d", 1, (int64_t) deletedCount);
		serializedResult = PgbsonWriterGetPgbson(&writer);
	}
	else if (strcmp(commandElement.path, "deleteUnsharded") == 0)
	{
		BatchDeletionSpec batchDeletionSpec = { 0 };
		BatchDeletionResult result = { 0 };
		result.resultMemoryContext = CurrentMemoryContext;
		DeserializeDeleteWorkerSpecForUnsharded(&commandElement.bsonValue,
												&batchDeletionSpec);
		batchDeletionSpec.deletionSequence = specDocuments;

		MongoCollection mongoCollection = { 0 };
		UpdateMongoCollectionUsingIds(&mongoCollection, collectionId, InvalidOid);

		if (EnableCollation)
		{
			MongoCollection *catalogCollection =
				GetMongoCollectionByColId(collectionId, NoLock);
			if (catalogCollection == NULL)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
								errmsg(
									"Collection not found for collectionId %lu on command_delete_worker",
									collectionId)));
			}
			strlcpy(mongoCollection.options.collationString,
					catalogCollection->options.collationString,
					sizeof(mongoCollection.options.collationString));
		}

		bool forceInline = true;
		ProcessBatchDeletion(&mongoCollection, &batchDeletionSpec, forceInline,
							 transactionId, &result, WriteMode_Txn_Func);
		serializedResult = BuildResponseMessage(&result);
	}
	else
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Delete worker only supports deleteOne, deleteMany or deleteUnsharded call")));
	}

	PG_RETURN_POINTER(serializedResult);
}


/*
 * DeleteOneInternal deletes a single row with a specific shard key value filter.
 *
 * Returns 1 if a row was deleted, and 0 if No rows were found matching the provided query.
 */
static void
FormDeleteOneQuery(MongoCollection *collection, DeleteOneParams *deleteOneParams,
				   int64 shardKeyHash, DeleteQueryParserState *state)
{
	state->preparedQueryKey = QUERY_DELETE_ONE;
	bool applyCollation = IsCollationApplicable(deleteOneParams->collationString);

	List *sortFieldDocuments = deleteOneParams->sort == NULL ? NIL :
							   BsonValueDocumentDecomposeFields(deleteOneParams->sort);
	state->sortFieldsDocumentsLength = list_length(sortFieldDocuments);

	state->argCount = state->sortFieldsDocumentsLength;

	bool queryHasNonIdFilters = false;
	bool isIdFilterCollationAware = false;
	pgbson *objectIdFilter =
		GetObjectIdFilterFromQueryDocumentValue(deleteOneParams->query,
												&queryHasNonIdFilters,
												&isIdFilterCollationAware);

	bool applyObjectIdFilter = objectIdFilter != NULL;
	if (applyObjectIdFilter && applyCollation)
	{
		/* if the _id filter value is collation-sensitive, we will omit */
		/* filtering by _id in the WHERE clause. */
		applyObjectIdFilter = !isIdFilterCollationAware;
	}

	int nextSqlArgIndex = 1;

	/*
	 * We construct a query that the distribution layer can route to a single shard, which
	 * also allows us to use LIMIT 1 and FOR UPDATE in a subquery.
	 *
	 * The LIMIT 1 ensures we only delete a single row even if there are many
	 * that match the query.
	 *
	 * The FOR UPDATE ensures that the matching row does not change or disappear
	 * concurrently. Otherwise, the DELETE might incorrectly become a noop.
	 *
	 * Note that we cannot directly place the SELECT query into the USING clause
	 * due to the reason discussed in the pgsql-bug thread:
	 * https://www.postgresql.org/message-id/3798786.1655133396%40sss.pgh.pa.us.
	 * For this reason, here we use a materialized cte to compute the ctid of the
	 * tuple that needs to be deleted.
	 */
	initStringInfo(&state->deleteQuery);
	appendStringInfo(&state->deleteQuery, "WITH s AS MATERIALIZED (SELECT ctid FROM ");

	if (collection->shardTableName[0] != '\0')
	{
		appendStringInfo(&state->deleteQuery, " %s.%s", ApiDataSchemaName,
						 collection->shardTableName);
	}
	else
	{
		appendStringInfo(&state->deleteQuery, " %s.documents_" UINT64_FORMAT,
						 ApiDataSchemaName,
						 collection->collectionId);
	}

	appendStringInfo(&state->deleteQuery, " WHERE shard_key_value = $1 ");
	nextSqlArgIndex++;
	state->argCount++;

	const bson_value_t *variableSpec = deleteOneParams->variableSpec;
	pgbson *variableSpecBson = variableSpec != NULL &&
							   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
							   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;
	pgbson *querySpecBson = deleteOneParams->query != NULL &&
							deleteOneParams->query->value_type == BSON_TYPE_DOCUMENT ?
							PgbsonInitFromDocumentBsonValue(
		deleteOneParams->query) : NULL;
	state->variableSpecBson = variableSpecBson;
	state->querySpecBson = querySpecBson;

	bool applyVariableSpec = queryHasNonIdFilters && variableSpecBson != NULL;
	if (applyVariableSpec || applyCollation)
	{
		state->preparedQueryKey = QUERY_DELETE_ONE_LET_AND_COLLATION;

		/* utilize the collation and/or variables in matching the document */
		appendStringInfo(&state->deleteQuery,
						 " AND %s.bson_query_match(document, $2, $3, $4) ",
						 ApiInternalSchemaNameV2);

		nextSqlArgIndex += 3;
		state->argCount += 3;
	}
	else if (queryHasNonIdFilters)
	{
		appendStringInfo(&state->deleteQuery,
						 " AND document OPERATOR(%s.@@) $2::%s ",
						 ApiCatalogSchemaName, FullBsonTypeName);

		nextSqlArgIndex += 1;
		state->argCount += 1;
	}
	else
	{
		/* No query filter clause needed — only shard_key_value filter
		 * delete({})
		 */
		state->preparedQueryKey = QUERY_DELETE_ONE_NO_FILTER;
	}

	int objectIdArgIndex = -1;
	if (applyObjectIdFilter)
	{
		if (applyVariableSpec || applyCollation)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_ID_LET_AND_COLLATION;
		}
		else if (queryHasNonIdFilters)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_ID;
		}
		else
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_ID_ONLY;
		}

		appendStringInfo(&state->deleteQuery,
						 " AND object_id OPERATOR(%s.=) $%d::%s ",
						 CoreSchemaName, nextSqlArgIndex, FullBsonTypeName);

		objectIdArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
		state->argCount++;
	}

	state->argValues = palloc0(sizeof(Datum) * state->argCount);
	state->argTypes = palloc0(sizeof(Oid) * state->argCount);
	state->argNulls = palloc0(sizeof(char) * state->argCount);

	/* set shard key value */
	state->argTypes[0] = INT8OID;
	state->argValues[0] = Int64GetDatum(shardKeyHash);
	state->argNulls[0] = ' ';

	/* assign query value only when it is referenced in the SQL query */
	pgbson *query = NULL;
	if (state->preparedQueryKey != QUERY_DELETE_ONE_ID_ONLY)
	{
		query = querySpecBson;
	}

	Oid bsonTypeId = BsonTypeId();
	if (applyVariableSpec || applyCollation)
	{
		state->argTypes[1] = bsonTypeId;
		state->argValues[1] = PointerGetDatum(query);
		state->argNulls[1] = ' ';

		/* set the variable spec */
		state->argTypes[2] = bsonTypeId;
		state->argValues[2] = applyVariableSpec ? PointerGetDatum(variableSpecBson) :
							  PointerGetDatum(PgbsonInitEmpty());
		state->argNulls[2] = ' ';

		/* set the collation string */
		state->argTypes[3] = TEXTOID;
		state->argValues[3] = applyCollation ? CStringGetTextDatum(
			deleteOneParams->collationString) :
							  CStringGetTextDatum("");
		state->argNulls[3] = ' ';
	}
	else if (queryHasNonIdFilters)
	{
		state->argTypes[1] = bsonTypeId;
		state->argValues[1] = PointerGetDatum(query);
		state->argNulls[1] = ' ';
	}

	/* set id filter value */
	if (objectIdArgIndex != -1)
	{
		state->argTypes[objectIdArgIndex] = BYTEAOID;
		state->argValues[objectIdArgIndex] = PointerGetDatum(CastPgbsonToBytea(
																 objectIdFilter));
		state->argNulls[objectIdArgIndex] = ' ';
	}

	/* assign sorting values */
	if (state->sortFieldsDocumentsLength > 0)
	{
		appendStringInfoString(&state->deleteQuery, " ORDER BY");

		int sortItemSqlArgBaseIndex = nextSqlArgIndex;
		for (int i = 0; i < state->sortFieldsDocumentsLength; i++)
		{
			pgbson *sortDoc = list_nth(sortFieldDocuments, i);
			bool isAscending = ValidateOrderbyExpressionAndGetIsAscending(sortDoc);

			int sqlArgPosition = i + sortItemSqlArgBaseIndex;

			if (applyCollation)
			{
				appendStringInfo(&state->deleteQuery,
								 "%s %s.bson_orderby(document, $%d::%s.bson, $4) USING OPERATOR(%s.%s)",
								 i > 0 ? "," : "", ApiInternalSchemaNameV2,
								 sqlArgPosition, CoreSchemaNameV2,
								 ApiInternalSchemaNameV2, isAscending ? "<<<" : ">>>");
			}
			else
			{
				appendStringInfo(&state->deleteQuery,
								 "%s %s.bson_orderby(document, $%d) %s",
								 i > 0 ? "," : "", ApiCatalogSchemaName,
								 sqlArgPosition, isAscending ? "ASC" : "DESC");
			}

			state->argTypes[sqlArgPosition - 1] = BsonTypeId();
			state->argValues[sqlArgPosition - 1] = PointerGetDatum(sortDoc);
			state->argNulls[sqlArgPosition - 1] = ' ';
		}
	}

	appendStringInfo(&state->deleteQuery,
					 " LIMIT 1 FOR UPDATE)");

	/* Now build the actual delete query in the same string buffer */
	appendStringInfo(&state->deleteQuery, " DELETE FROM");

	if (collection->shardTableName[0] != '\0')
	{
		appendStringInfo(&state->deleteQuery, " %s.%s", ApiDataSchemaName,
						 collection->shardTableName);
	}
	else
	{
		appendStringInfo(&state->deleteQuery, " %s.documents_" UINT64_FORMAT,
						 ApiDataSchemaName,
						 collection->collectionId);
	}

	appendStringInfo(&state->deleteQuery,
					 " d USING s WHERE d.ctid = s.ctid AND shard_key_value = $1"
					 " RETURNING object_id");

	if (deleteOneParams->returnDeletedDocument)
	{
		if (state->preparedQueryKey == QUERY_DELETE_ONE_NO_FILTER)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_NO_FILTER_RETURN_DOCUMENT;
		}
		else if (state->preparedQueryKey == QUERY_DELETE_ONE_ID_ONLY)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_ID_ONLY_RETURN_DOCUMENT;
		}
		else if (state->preparedQueryKey == QUERY_DELETE_ONE_LET_AND_COLLATION)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_LET_AND_COLLATION_RETURN_DOCUMENT;
		}
		else if (state->preparedQueryKey == QUERY_DELETE_ONE_ID_LET_AND_COLLATION)
		{
			state->preparedQueryKey =
				QUERY_DELETE_ONE_ID_LET_AND_COLLATION_RETURN_DOCUMENT;
		}
		else if (state->preparedQueryKey == QUERY_DELETE_ONE)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_RETURN_DOCUMENT;
		}
		else if (state->preparedQueryKey == QUERY_DELETE_ONE_ID)
		{
			state->preparedQueryKey = QUERY_DELETE_ONE_ID_RETURN_DOCUMENT;
		}
		else
		{
			/* Error out the unexpected planId here. Every plan should have its own return document plan */
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"unexpected planId %lu when adding return document clause",
								state->preparedQueryKey)));
		}
		appendStringInfo(&state->deleteQuery, ", document");
	}
}


/*
 * DeleteOneInternal deletes a single row with a specific shard key value filter.
 *
 * Returns 1 if a row was deleted, and 0 if No rows were found matching the provided query.
 */
static void
DeleteOneInternal(MongoCollection *collection, DeleteOneParams *deleteOneParams,
				  int64 shardKeyHash, DeleteOneResult *result)
{
	MemoryContext outerContext = CurrentMemoryContext;

	SPI_connect();

	DeleteQueryParserState state = { 0 };
	FormDeleteOneQuery(collection, deleteOneParams, shardKeyHash, &state);

	bool readOnly = false;
	long maxTupleCount = 0;

	if (state.sortFieldsDocumentsLength > 0)
	{
		/* we can't cache sort query */
		SPI_execute_with_args(state.deleteQuery.data, state.argCount,
							  state.argTypes, state.argValues, state.argNulls,
							  readOnly, maxTupleCount);
	}
	else
	{
		SPIPlanPtr plan = GetSPIQueryPlanWithLocalShard(collection->collectionId,
														collection->shardTableName,
														state.preparedQueryKey,
														state.deleteQuery.data,
														state.argTypes,
														state.argCount);

		SPI_execute_plan(plan, state.argValues, state.argNulls, readOnly, maxTupleCount);
	}

	pfree(state.deleteQuery.data);
	uint64 rowsDeleted = SPI_processed;
	Assert(rowsDeleted <= 1);

	if (rowsDeleted > 0)
	{
		result->isRowDeleted = true;

		bool isNull = false;
		int columnNumber = 1;
		Datum objectIdDatum = SPI_getbinval(SPI_tuptable->vals[0],
											SPI_tuptable->tupdesc, columnNumber,
											&isNull);

		/* copy object ID into outer memory context */
		pgbson *objectId = DatumGetPgBson(objectIdDatum);
		result->objectId =
			CopyPgbsonIntoMemoryContext(objectId, outerContext);
	}
	else
	{
		/* No rows were found matching the provided query */
		result->isRowDeleted = false;
		result->objectId = NULL;
	}

	if (deleteOneParams->returnDeletedDocument)
	{
		if (rowsDeleted > 0)
		{
			bool isNull = false;
			int columnNumber = 2;
			Datum documentDatum = SPI_getbinval(SPI_tuptable->vals[0],
												SPI_tuptable->tupdesc, columnNumber,
												&isNull);

			pgbson *resultDeletedDocument = DatumGetPgBson(documentDatum);

			if (deleteOneParams->returnFields)
			{
				bool forceProjectId = false;
				bool allowInclusionExclusion = false;
				bson_iter_t projectIter;
				BsonValueInitIterator(deleteOneParams->returnFields, &projectIter);

				const BsonProjectionQueryState *projectionState =
					GetProjectionStateForBsonProjectFind(&projectIter,
														 forceProjectId,
														 allowInclusionExclusion,
														 state.variableSpecBson,
														 state.querySpecBson,
														 deleteOneParams->
														 collationString);
				resultDeletedDocument = ProjectDocumentWithState(resultDeletedDocument,
																 projectionState);
			}

			result->resultDeletedDocument =
				CopyPgbsonIntoMemoryContext(resultDeletedDocument, outerContext);
		}
		else
		{
			result->resultDeletedDocument = NULL;
		}
	}

	SPI_finish();
}


static pgbson *
SerializeDeleteOneParams(const DeleteOneParams *deleteParams)
{
	pgbson_writer commandWriter;
	pgbson_writer writer;
	PgbsonWriterInit(&commandWriter);

	PgbsonWriterStartDocument(&commandWriter, "deleteOne", 9, &writer);

	if (deleteParams->query != NULL)
	{
		PgbsonWriterAppendValue(&writer, "query", 5, deleteParams->query);
	}

	if (deleteParams->sort != NULL)
	{
		PgbsonWriterAppendValue(&writer, "sort", 4, deleteParams->sort);
	}

	PgbsonWriterAppendBool(&writer, "returnDeletedDocument", 21,
						   deleteParams->returnDeletedDocument);

	if (deleteParams->returnFields != NULL)
	{
		PgbsonWriterAppendValue(&writer, "returnFields", 12,
								deleteParams->returnFields);
	}

	if (deleteParams->variableSpec != NULL &&
		deleteParams->variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&writer, "variableSpec", 12,
								deleteParams->variableSpec);
	}

	if (IsCollationApplicable(deleteParams->collationString))
	{
		PgbsonWriterAppendUtf8(&writer, "collation", 9,
							   deleteParams->collationString);
	}

	PgbsonWriterEndDocument(&commandWriter, &writer);
	return PgbsonWriterGetPgbson(&commandWriter);
}


static void
DeserializeDeleteWorkerSpecForDeleteOne(const bson_value_t *workerSpecValue,
										DeleteOneParams *deleteOneParams)
{
	bson_iter_t commandIter;
	BsonValueInitIterator(workerSpecValue, &commandIter);

	while (bson_iter_next(&commandIter))
	{
		const char *key = bson_iter_key(&commandIter);
		if (strcmp(key, "query") == 0)
		{
			deleteOneParams->query = CreateBsonValueCopy(bson_iter_value(
															 &commandIter));
		}
		else if (strcmp(key, "sort") == 0)
		{
			deleteOneParams->sort = CreateBsonValueCopy(bson_iter_value(
															&commandIter));
		}
		else if (strcmp(key, "returnDeletedDocument") == 0)
		{
			deleteOneParams->returnDeletedDocument = bson_iter_bool(&commandIter);
		}
		else if (strcmp(key, "returnFields") == 0)
		{
			deleteOneParams->returnFields = CreateBsonValueCopy(
				bson_iter_value(&commandIter));
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			deleteOneParams->variableSpec = CreateBsonValueCopy(
				bson_iter_value(&commandIter));
		}
		else if (EnableCollation && strcmp(key, "collation") == 0)
		{
			deleteOneParams->hasExplicitCollation = true;
			strlcpy((char *) deleteOneParams->collationString,
					bson_iter_utf8(&commandIter, NULL),
					sizeof(deleteOneParams->collationString));
		}
	}
}


static void
DeserializeWorkerDeleteResultForDeleteOne(pgbson *resultBson, DeleteOneResult *result)
{
	bson_iter_t deleteResultIter;
	PgbsonInitIterator(resultBson, &deleteResultIter);

	while (bson_iter_next(&deleteResultIter))
	{
		const char *key = bson_iter_key(&deleteResultIter);
		if (strcmp(key, "isRowDeleted") == 0)
		{
			result->isRowDeleted = bson_iter_bool(&deleteResultIter);
		}
		else if (strcmp(key, "objectId") == 0)
		{
			result->objectId = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																   &deleteResultIter));
		}
		else if (strcmp(key, "resultDeletedDocument") == 0)
		{
			result->resultDeletedDocument = PgbsonInitFromDocumentBsonValue(
				bson_iter_value(&deleteResultIter));
		}
	}
}


static pgbson *
SerializeDeleteOneResult(DeleteOneResult *result)
{
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	PgbsonWriterAppendBool(&writer, "isRowDeleted", 12, result->isRowDeleted);

	if (result->objectId != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "objectId", 8, result->objectId);
	}

	if (result->resultDeletedDocument != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "resultDeletedDocument", 21,
								   result->resultDeletedDocument);
	}

	return PgbsonWriterGetPgbson(&writer);
}


static pgbson *
SerializeDeleteWorkerSpecForUnsharded(BatchDeletionSpec *batchSpec)
{
	pgbson_writer topWriter;
	pgbson_writer writer;
	PgbsonWriterInit(&topWriter);
	PgbsonWriterStartDocument(&topWriter, "deleteUnsharded", 15, &writer);
	PgbsonWriterAppendUtf8(&writer, "collectionName", 14, batchSpec->collectionName);

	if (batchSpec->deletionValue.value_type != BSON_TYPE_EOD)
	{
		PgbsonWriterAppendValue(&writer, "deletionValue", 13, &batchSpec->deletionValue);
	}

	PgbsonWriterAppendBool(&writer, "ordered", 7, batchSpec->isOrdered);

	if (batchSpec->variableSpec.value_type != BSON_TYPE_EOD)
	{
		PgbsonWriterAppendValue(&writer, "variableSpec", 12, &batchSpec->variableSpec);
	}

	PgbsonWriterEndDocument(&topWriter, &writer);
	return PgbsonWriterGetPgbson(&topWriter);
}


static void
DeserializeDeleteWorkerSpecForUnsharded(const bson_value_t *value,
										BatchDeletionSpec *batchDeletionSpec)
{
	bson_iter_t deleteResultIter;
	BsonValueInitIterator(value, &deleteResultIter);

	while (bson_iter_next(&deleteResultIter))
	{
		const char *key = bson_iter_key(&deleteResultIter);
		if (strcmp(key, "collectionName") == 0)
		{
			batchDeletionSpec->collectionName = bson_iter_dup_utf8(&deleteResultIter,
																   NULL);
		}
		else if (strcmp(key, "deletionValue") == 0)
		{
			batchDeletionSpec->deletionValue = *bson_iter_value(&deleteResultIter);
		}
		else if (strcmp(key, "ordered") == 0)
		{
			batchDeletionSpec->isOrdered = bson_iter_bool(&deleteResultIter);
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			batchDeletionSpec->variableSpec = *bson_iter_value(&deleteResultIter);
		}
	}
}


/*
 * DeleteOneObjectId handles the case where we are deleting a single document
 * by _id from a collection that is sharded on some other key. In this case,
 * we need to look across all shards for a matching _id, then delete only that
 * one.
 *
 * Citus does not support SELECT .. FOR UPDATE, and it is very difficult to
 * support efficiently without running into frequent deadlocks. Therefore,
 * we instead do a regular SELECT. The implication is that the document might
 * be deleted or updated concurrently. In that case, we try again.
 */
static void
DeleteOneObjectId(MongoCollection *collection, DeleteOneParams *deleteOneParams,
				  bson_value_t *objectId, bool isIdValueCollationAware, bool
				  queryHasNonIdFilters,
				  bool forceInlineWrites, text *transactionId, DeleteOneResult *result)
{
	const int maxTries = 5;

	if (transactionId != NULL)
	{
		RetryableWriteResult writeResult;

		/*
		 * Try to find a retryable write record for the transaction ID in any shard.
		 */
		if (FindRetryRecordInAnyShard(collection->collectionId, transactionId,
									  &writeResult))
		{
			/* found a record, return the previous result */
			result->isRowDeleted = writeResult.rowsAffected > 0;
			return;
		}
	}

	const bson_value_t *sort = NULL;
	for (int tryNumber = 0; tryNumber < maxTries; tryNumber++)
	{
		int64 shardKeyValue = 0;

		if (!FindShardKeyValueForDocumentId(collection, deleteOneParams->query, objectId,
											isIdValueCollationAware, queryHasNonIdFilters,
											sort,
											&shardKeyValue,
											deleteOneParams->variableSpec,
											deleteOneParams->collationString))
		{
			/* no document matches both the query and the object ID */
			return;
		}

		CallDeleteOne(collection, deleteOneParams, shardKeyValue, transactionId,
					  forceInlineWrites, result);

		if (result->isRowDeleted)
		{
			/* Document has been successfully removed */
			return;
		}
	}

	ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
					errmsg("Unable to remove document even after %d attempts",
						   maxTries)));
}


/*
 * ValidateQueryDocuments validates query document of each deletion specified
 * by given BatchDeletionSpec and returns a list of write errors.
 *
 * Stops after the first failure if the deletion mode is ordered.
 *
 * This is useful for performing query document validations when we certainly
 * know that the delete operation would become a noop due to non-existent
 * collection.
 *
 * Otherwise, i.e. if the delete operaton wouldn't become a noop, then it
 * doesn't make sense to call this function both because we already perform
 * those validations at the runtime and also because this is quite expensive,
 * meaning that this function indeed processes "query" documents as if we're
 * in the run-time to implicitly perform necessary validations.
 */
static List *
ValidateQueryDocuments(BatchDeletionSpec *batchSpec, MemoryContext requestContext,
					   HTAB **indexNameCache)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	List *volatile writeErrorList = NIL;

	/*
	 * Weirdly, compiler complains that writeErrorIdx might be clobbered by
	 * longjmp in PG_CATCH, so declare writeErrorIdx as volatile as well.
	 */
	for (volatile int writeErrorIdx = 0;
		 writeErrorIdx < list_length(batchSpec->deletionsProcessed);
		 writeErrorIdx++)
	{
		DeletionSpec *deletionSpec = list_nth(batchSpec->deletionsProcessed,
											  writeErrorIdx);

		/* declared volatile because of the longjmp in PG_CATCH */
		volatile bool isSuccess = false;

		MemoryContext oldContext = CurrentMemoryContext;
		PG_TRY();
		{
			ValidateQueryDocumentValue(deletionSpec->deleteOneParams.query);
			isSuccess = true;
		}
		PG_CATCH();
		{
			MemoryContextSwitchTo(oldContext);
			ErrorData *errorData = CopyErrorDataAndFlush();

			writeErrorList = lappend(writeErrorList, GetWriteErrorFromErrorData(errorData,
																				writeErrorIdx,
																				requestContext,
																				indexNameCache));
			isSuccess = false;
		}
		PG_END_TRY();

		if (!isSuccess && batchSpec->isOrdered)
		{
			/*
			 * Stop validating query documents after a failure if using
			 * ordered:true.
			 */
			break;
		}
	}

	return writeErrorList;
}


/*
 * BuildResponseMessage builds the response BSON for a delete command.
 */
static pgbson *
BuildResponseMessage(BatchDeletionResult *batchResult)
{
	pgbson_writer resultWriter;
	PgbsonWriterInit(&resultWriter);
	PgbsonWriterAppendInt32(&resultWriter, "n", 1, batchResult->rowsDeleted);
	PgbsonWriterAppendDouble(&resultWriter, "ok", 2, batchResult->ok);

	if (batchResult->writeErrors != NIL)
	{
		pgbson_array_writer writeErrorsArrayWriter;
		PgbsonWriterStartArray(&resultWriter, "writeErrors", 11, &writeErrorsArrayWriter);

		ListCell *writeErrorCell = NULL;
		foreach(writeErrorCell, batchResult->writeErrors)
		{
			WriteError *writeError = lfirst(writeErrorCell);

			pgbson_writer writeErrorWriter;
			PgbsonArrayWriterStartDocument(&writeErrorsArrayWriter, &writeErrorWriter);
			PgbsonWriterAppendInt32(&writeErrorWriter, "index", 5, writeError->index);
			PgbsonWriterAppendInt32(&writeErrorWriter, "code", 4, writeError->code);
			PgbsonWriterAppendUtf8(&writeErrorWriter, "errmsg", 6, writeError->errmsg);
			PgbsonArrayWriterEndDocument(&writeErrorsArrayWriter, &writeErrorWriter);
		}

		PgbsonWriterEndArray(&resultWriter, &writeErrorsArrayWriter);
	}

	return PgbsonWriterGetPgbson(&resultWriter);
}


static inline void
ReportDeleteFeatureUsage(int batchSize)
{
	if (batchSize == 1)
	{
		ReportFeatureUsage(FEATURE_COMMAND_DELETE_ONE);
	}
	else if (batchSize <= 100)
	{
		ReportFeatureUsage(FEATURE_COMMAND_DELETE_100);
	}
	else if (batchSize <= 500)
	{
		ReportFeatureUsage(FEATURE_COMMAND_DELETE_500);
	}
	else if (batchSize <= 1000)
	{
		ReportFeatureUsage(FEATURE_COMMAND_DELETE_1000);
	}
	else
	{
		ReportFeatureUsage(FEATURE_COMMAND_DELETE_EXTENDED);
	}
}
