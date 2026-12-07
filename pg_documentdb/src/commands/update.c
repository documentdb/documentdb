/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * src/commands/update.c
 *
 * Implementation of the update operation.
 *
 * We have 3 ways of doing an Update:
 *
 * 1) UpdateAllMatchingDocuments is used for multi:true scenarios and does a
 *    regular UPDATE across shards or with a shard_key_value filter. For
 *    unsharded collections we use shard_key_value = 0.
 *
 *    We perform a separate INSERT in case of upsert:true when the UPDATE
 *    matches 0 rows.
 *
 * 2) ExecuteUpdateOne is used for multi:false scenarios and calls the update_one
 *    UDF, which can potentially get delegated to the worker nodes that
 *    stores the shard_key_value. In case of an unsharded collection it
 *    is called with shard_key_value 0.
 *
 *    update_one does retryable write bookeeping on the shard to skip retries
 *    and also has logic to deal with multi:false and shard key value updates.
 *
 *    The update_one UDF first does a `SELECT ctid, update_bson_document(..) ..
 *    LIMIT 1 FOR UPDATE` to find exactly 1 document that matches the query
 *    and lock the document. Since the SELECT already returns the updated
 *    document, we can then compute the new shard key value. If it is the same
 *    as the original shard key value, we perform an update on the TID (tuple
 *    identifier) using UpdateDocumentByTID. Otherwise, we perform a delete
 *    on the TID using DeleteDocumentByTID. These operations are fast since
 *    the TID points directly to the right page and tuple index.
 *
 *    If the document was deleted, update_one sets "o_reinsert_document".
 *    ExecuteUpdateOne then calls InsertDocument to re-insert the document with
 *    its new shard key value.
 *
 *    We perform an INSERT within update_one in case of upsert:true when the
 *    SELECT .. FOR UPDATE matches 0 rows. If the shard key value changes,
 *    we use o_reinsert_document to perform the insert via coordinator.
 *
 * 3) UpdateOneByObjectId is used for multi:false scenarios involving an _id
 *    equals query on a sharded collection that is not sharded by _id.
 *    Since we do not know where the _id lives, and because there could be
 *    multiple documents with the same _id as long as they have different
 *    shard key values, we first do a regular SELECT to find a document
 *    with the given _id.
 *
 *    If found, we use the update_one UDF to update the document. However,
 *    since we do a regular SELECT the document can change/disappear before
 *    we manage to update it. Therefore, we repeat SELECT+update_one several
 *    times until we successfully updated a document.
 *
 *    To handle retryable writes, we look across all shards in the retry
 *    records table for the transaction ID before starting the process.
 *
 *    Upserts in this scenario are not supported currently.
 *
 *    Overall, updates in this scenario are very expensive and best avoided,
 *    but provided for compatibility.
 *
 * Batch updates are handled by ProcessBatchUpdate. Each update runs in
 * a subtransaction to be able to continue when the batch specifies
 * ordered:false and to return separate errors for each failed update.
 * We do not yet support retryable writes in a batch update.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "access/xact.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include "utils/typcache.h"
#include "tcop/tcopprot.h"
#include "parser/parse_node.h"
#include "nodes/nodeFuncs.h"
#include "nodes/makefuncs.h"
#include "utils/lsyscache.h"
#include "parser/parse_param.h"
#include "parser/analyze.h"

#include "io/bson_core.h"
#include "aggregation/bson_project.h"
#include "aggregation/bson_query.h"
#include "update/bson_update.h"
#include "commands/commands_common.h"
#include "commands/insert.h"
#include "commands/parse_error.h"
#include "commands/update.h"
#include "commands/update_query.h"
#include "metadata/collection.h"
#include "metadata/metadata_cache.h"
#include "infrastructure/documentdb_plan_cache.h"
#include "query/query_operator.h"
#include "opclass/bson_text_gin.h"
#include "sharding/sharding.h"
#include "commands/retryable_writes.h"
#include "commands/write_commands.h"
#include "io/pgbsonsequence.h"
#include "utils/error_utils.h"
#include "utils/feature_counter.h"
#include "utils/query_utils.h"
#include "utils/version_utils.h"
#include "utils/index_utils.h"
#include "utils/guc_utils.h"
#include "schema_validation/schema_validation.h"

#include "api_hooks.h"

/* from tid.c */
#define DatumGetItemPointer(X) ((ItemPointer) DatumGetPointer(X))
#define ItemPointerGetDatum(X) PointerGetDatum(X)
#define NeedExistingDocForValidation(state, collection) \
	((state != NULL) && \
	 (collection->schemaValidator.validationLevel == ValidationLevel_Moderate))

extern int NumBsonDocumentsUpdated;
extern int BatchUpdateLockTimeoutMs;

/* This guc is temporary and is used to handle whether the parameter “bypassDocumentValidation” could be set in the request command.*/
extern bool EnableBypassDocumentValidation;
extern bool EnableSchemaValidation;
extern bool EnableCollationWithSchemaValidation;
extern bool EnableUpdateManyWorkerPushdown;
extern bool EnableCommutativeUpdateMany;

/*
 * Feature flag (default off): when on, CallUpdateWorker parameterizes the
 * shard_key_value filter and reuses a cached prepared plan across the batch
 * instead of building + planning the dispatch query on every op.
 */
extern bool EnableUpdateWorkerPlanCache;

extern bool EnableUpdateWorkerSingleWriteNoSubTransaction;

/*
 * UpdateSpec describes a single update operation.
 */
typedef struct
{
	UpdateOneParams updateOneParams;

	/* whether to update multiple documents */
	int isMulti;
} UpdateSpec;


/*
 * UpdateCandidate represents an update candidate (might
 * turn into a delete if shard key value changes).
 */
typedef struct
{
	/* Source table oid */
	Oid tableOid;

	/* TID of the document */
	ItemPointer tid;

	/* object ID of the document */
	Datum objectId;

	/* old value of the document */
	Datum originalDocument;

	/* updated value of the document */
	Datum updatedDocument;
} UpdateCandidate;


/*
 * UpdateResult reflects the result of a single update command.
 */
typedef struct
{
	/* number of rows modified */
	uint64 rowsModified;

	/* number of rows that matched the query for update */
	uint64 rowsMatched;

	/* whether an upsert was performed as part of the update */
	bool performedUpsert;

	/* in case of an upsert, the object ID that was inserted */
	pgbson *upsertedObjectId;
} UpdateResult;


/*
 * UpsertResult represents an upsert result that is added to the
 * final output.
 */
typedef struct
{
	/* index of the update that resulted in an upsert */
	int index;

	/* object ID that was inserted */
	pgbson *objectId;
} UpsertResult;

/*
 * UpdateQueryParserState stores a generated update query and its bound parameters.
 */
typedef struct
{
	StringInfoData updateQuery;
	int argCount;

	Oid *argTypes;
	Datum *argValues;
	char *argNulls;

	bool useDirectUpdate;

	uint64 preparedQueryKey;

	char *tableName;
	bool isLocalShardQuery;
} UpdateQueryParserState;


/*
 * BatchUpdateSpec describes a batch of update operations.
 */
typedef struct
{
	/* collection in which to perform updates */
	char *collectionName;

	/* A pointer to the update value in the updateSpec */
	bson_value_t updateValue;

	/* A pointer to the bson sequence containing updates */
	pgbsonsequence *updateSequence;

	/* UpdateSpec list describing the updates (processed from one of the above) */
	List *updates;

	/* if ordered, stop after the first failure */
	bool isOrdered;

	/* whether any of the updates have upsert:true */
	bool hasUpsert;

	/* The optional shard level table OID for the update */
	Oid shardTableOid;

	/* False by default. It can be set to true in request command. */
	bool bypassDocumentValidation;

	/* parsed variable spec */
	bson_value_t variableSpec;
} BatchUpdateSpec;


/*
 * BatchUpdateResult contains the results that are sent to the
 * client after an update command.
 */
typedef struct
{
	/* response status (seems to always be 1?) */
	double ok;

	/* number of rows that matched the query for update (matched + upserted) */
	uint64 rowsMatched;

	/* number of rows modified */
	uint64 rowsModified;

	/* list of write errors for each update, or NIL */
	List *writeErrors;

	/* list of upserts */
	List *upserted;

	/* Memory context to write results/errors to */
	MemoryContext resultMemoryContext;

	/* Logical index names resolved while processing this request */
	HTAB *indexNameCache;
} BatchUpdateResult;


typedef struct
{
	bool isUpdateOne;
	bool isUpdateMany;
	pgbson *shardKeyBson;
	bool isOrdered;

	union
	{
		UpdateOneParams updateOne;
		bson_value_t updateBatch;
	} param;

	/* False by default. It can be set to true in request command. */
	bool bypassDocumentValidation;

	/*
	 * When true the caller handles a failure of this update by rolling back, so
	 * the worker must run the update without a sub-transaction and let any error
	 * propagate. Only set for a batch holding a single update.
	 */
	bool callerHandlesError;

	/* parsed variable spec */
	bson_value_t *variableSpec;
} WorkerUpdateParam;


static BatchUpdateSpec * BuildBatchUpdateSpec(bson_iter_t *updateCommandIter,
											  pgbsonsequence *updateDocs,
											  Datum *databaseNameDatum);
static List * BuildUpdateSpecList(bson_iter_t *updateArrayIter, bool *hasUpsert,
								  const bson_value_t *variableSpec,
								  bool allowInternalFields);
static List * BuildUpdateSpecListFromSequence(pgbsonsequence *updateDocs,
											  bool *hasUpsert,
											  const bson_value_t *variableSpec,
											  bool allowInternalFields);
static UpdateSpec * BuildUpdateSpec(bson_iter_t *updateIterator,
									const bson_value_t *variableSpec,
									bool allowInternalFields);
static void ProcessBatchUpdate(MongoCollection *collection,
							   BatchUpdateSpec *batchSpec,
							   text *transactionId,
							   BatchUpdateResult *batchResult,
							   ExprEvalState *stateForSchemaValidation,
							   WriteMode writeMode);
static void ProcessBatchUpdateCore(MongoCollection *collection, List *updates,
								   text *transactionId,
								   BatchUpdateResult *batchResult,
								   bool isOrdered, bool forceInlineWrites,
								   ExprEvalState *stateForSchemaValidation,
								   WriteMode writeMode);
static pgbson * ProcessBatchUpdateUnsharded(MongoCollection *collection,
											BatchUpdateSpec *batchSpec,
											text *transactionId,
											bool callerHandlesError,
											BatchUpdateResult *batchResult,
											bool *isResponseReady);
static bool IsSingleUpdateBatch(BatchUpdateSpec *batchSpec);
static pgbson * ProcessSingleUpdateUnshardedCallerHandlesError(
	MongoCollection *collection,
	BatchUpdateSpec *batchSpec,
	text *transactionId,
	BatchUpdateResult *
	batchResult,
	bool *isResponseReady);
static void ProcessUpdate(MongoCollection *collection, UpdateSpec *updateSpec,
						  text *transactionId, UpdateResult *result,
						  bool forceInlineWrites,
						  ExprEvalState *stateForSchemaValidation);
static UpdateAllMatchingDocsResult UpdateAllMatchingDocuments(MongoCollection *collection,
															  UpdateOneParams *
															  updateOneParams,
															  bool
															  hasShardKeyValueFilter,
															  int64 shardKeyHash,
															  pgbson *
															  schemaValidator,
															  bool *hasOnlyObjectIdFilter);
static void DispatchUpdateOne(MongoCollection *collection,
							  UpdateOneParams *updateOneParams,
							  int64 shardKeyHash, text *transactionId,
							  UpdateOneResult *result, bool forceInlineWrites,
							  ExprEvalState *stateForSchemaValidation);
static void ExecuteLocalUpdateOne(MongoCollection *collectionId,
								  UpdateOneParams *updateOneParams,
								  int64 shardKeyHash, UpdateOneResult *result,
								  ExprEvalState *stateForSchemaValidation);
static void ExecuteRetryableLocalUpdateOne(MongoCollection *collection, int64
										   shardKeyHash,
										   text *transactionId,
										   UpdateOneParams *updateOneParams,
										   UpdateOneResult *result,
										   ExprEvalState *stateForSchemaValidation);
static bool SelectUpdateCandidate(MongoCollection *collection, int64
								  shardKeyHash, UpdateOneParams *updateOneParams,
								  UpdateCandidate *updateCandidate,
								  bool getOriginalDocument, bool *hasOnlyObjectIdFilter);
static void ExtractUpdateCandidateFromSPI(UpdateOneParams *updateOneParams,
										  UpdateCandidate *updateCandidate,
										  bool getOriginalDocument,
										  MongoCollection *collection);
static bool UpdateDocumentByTID(uint64 collectionId, const char *shardTableName, int64
								shardKeyHash,
								ItemPointer tid, pgbson *updatedDocument);
static bool DeleteDocumentByTID(uint64 collectionId, int64 shardKeyHash,
								ItemPointer tid);
static void UpdateOneByObjectId(MongoCollection *collection,
								UpdateOneParams *updateOneParams,
								bson_value_t *objectId,
								bool queryHasNonIdFilters,
								bool isIdValueCollationAware,
								text *transactionId,
								UpdateOneResult *result,
								ExprEvalState *stateForSchemaValidation);
static pgbson * UpsertDocument(MongoCollection *collection, const bson_value_t *update,
							   const bson_value_t *query, const
							   bson_value_t *arrayFilters,
							   ExprEvalState *stateForSchemaValidation,
							   bool hasOnlyObjectIdFilter,
							   const bson_value_t *variableSpec,
							   const char *collationString);
static List * ValidateQueryAndUpdateDocuments(BatchUpdateSpec *batchSpec,
											  MemoryContext requestContext,
											  HTAB **indexNameCache);
static pgbson * BuildResponseMessage(BatchUpdateResult *batchResult,
									 bool *isResponseReady,
									 bool convertToWireErrorCodes);
static void BuildUpdates(BatchUpdateSpec *spec);
static void DeserializeUpdateWorkerSpec(pgbson *updateInternalSpec,
										WorkerUpdateParam *params);
static pgbson * SerializeBatchUpdateResult(BatchUpdateResult *result);
static pgbson * SerializeUpdateOneResult(UpdateOneResult *result);
static pgbson * SerializeUpdateOneParams(UpdateOneParams *params, pgbson *shardKeyBson);
static void DeserializeUpdateOneResult(pgbson *resultBson, UpdateOneResult *result);
static pgbson * SerializeUnshardedUpdateParams(const bson_value_t *updateSpec,
											   bool isOrdered,
											   bool bypassDocumentValidation,
											   bool callerHandlesError,
											   const bson_value_t *variableSpec);
static Datum CallUpdateWorker(MongoCollection *collection, pgbson *serializedSpec,
							  pgbsonsequence *updateDocs, int64 shardKeyHash,
							  text *transactionId);
static pgbson * ProcessUnshardedUpdateBatchWorker(MongoCollection *collection,
												  List *updates, bool isOrdered,
												  int64 shardKeyHash,
												  text *transactionId,
												  bool callerHandlesError,
												  ExprEvalState *stateForSchemaValidation);
static void ExecuteWorkerUpdateOne(MongoCollection *collection,
								   UpdateOneParams *updateOneParams,
								   int64 shardKeyHash, text *transactionId,
								   UpdateOneResult *result);
static pgbson * SerializeUpdateManyParams(UpdateOneParams *params);
static void DeserializeUpdateManyWorkerSpec(const bson_value_t *value,
											WorkerUpdateParam *params);
static UpdateAllMatchingDocsResult CallUpdateWorkerForUpdateMany(
	MongoCollection *collection, UpdateOneParams *updateOneParams,
	bool
	hasShardKeyEqualityFilter,
	int64 shardKeyHash,
	bool isUpsert,
	bool *
	hasOnlyObjectIdFilter);

static HeapTuple PerformUpdateCore(Datum *databaseNameDatum, pgbson *updateSpec,
								   pgbsonsequence *updateDocs, text *transactionId,
								   TupleDesc resultTupleDesc, WriteMode writeMode,
								   MemoryContext allocContext);

static pgbson * SerializeUpdateBatchParams(int *nextUpdateIndex, List *updates,
										   bool ordered, bool bypassDocumentValidation);
static void UpdateBatchResultFromWorkerResult(BatchUpdateResult *result, int32_t
											  updateIndex, pgbson *resultBson);
static void ProcessBatchUpdateNonTransactionalUnsharded(MongoCollection *collection,
														BatchUpdateSpec *spec,
														text *transactionId,
														BatchUpdateResult *batchResult);
static inline void PgbsonWriterAppendInt(pgbson_writer *writer, const char *path,
										 uint32_t pathLength, int64 value);
static inline void ReportUpdateFeatureUsage(int batchSize);
static inline void ReportUpdatedManyDocumentFeatureUsage(UpdateResult *result);
static void BuildUpdateOneByObjectIdPlanQuery(MongoCollection *collection,
											  UpdateSpec *updateSpec,
											  const bson_value_t *objectId,
											  bool queryHasNonIdFilters,
											  bool isIdFilterCollationAware,
											  UpdateQueryParserState *state);

static void BuildUpdateQuerySpec(MongoCollection *collection, UpdateOneParams *params,
								 bool hasShardKeyValueFilter, int64 shardKeyHash,
								 bool *hasOnlyObjectIdFilter,
								 UpdateQuerySpec *spec);
static UpdateAllMatchingDocsResult PerformUpdateAllLegacy(const UpdateQuerySpec *spec,
														  pgbson *schemaValidator);
static void BuildUpdateAllMatchingDocumentQueryLegacy(const UpdateQuerySpec *spec,
													  pgbson *schemaValidator,
													  bool forceBsonOutput,
													  UpdateQueryParserState *updateState);
static pgbson * PrepareUpdateManySchemaValidator(MongoCollection *collection,
												 pgbson *schemaValidator);

PG_FUNCTION_INFO_V1(command_update_bulk);
PG_FUNCTION_INFO_V1(command_update);
PG_FUNCTION_INFO_V1(command_update_txn_proc);
PG_FUNCTION_INFO_V1(command_update_one);
PG_FUNCTION_INFO_V1(command_update_worker);


/*
 * A wire protocol bulk update on a collection (non-transactional)
 * this is same as command_update but using procedure
 */
Datum
command_update_bulk(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(1))
	{
		ereport(ERROR, (errmsg("update document cannot be NULL")));
	}

	Datum databaseNameDatum = PG_ARGISNULL(0) ? (Datum) 0 : PG_GETARG_DATUM(0);
	pgbson *updateSpec = PG_GETARG_PGBSON(1);
	pgbsonsequence *updateDocs = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(2);

	text *transactionId = NULL;
	if (!PG_ARGISNULL(3))
	{
		transactionId = PG_GETARG_TEXT_P(3);
	}

	bool isTopLevel = true;
	if (IsInTransactionBlock(isTopLevel))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_OPERATIONNOTSUPPORTEDINTRANSACTION),
						errmsg("the bulk update procedure cannot be used in transactions."
							   " Please use the update function instead")));
	}

	ReportFeatureUsage(FEATURE_COMMAND_UPDATE_BULK);

	/* fetch TupleDesc for return value, not interested in resultTypeId */
	Oid *resultTypeId = NULL;
	TupleDesc resultTupDesc;
	TypeFuncClass resultTypeClass =
		get_call_result_type(fcinfo, resultTypeId, &resultTupDesc);

	if (resultTypeClass != TYPEFUNC_COMPOSITE)
	{
		ereport(ERROR, (errmsg("return type must be a row type")));
	}

	/* For results we need a stable memory context across transactions */
	MemoryContext stableContext = fcinfo->flinfo->fn_mcxt;

	HeapTuple resultTuple = PerformUpdateCore(&databaseNameDatum, updateSpec, updateDocs,
											  transactionId, resultTupDesc,
											  WriteMode_Bulk_Proc, stableContext);
	PG_RETURN_DATUM(HeapTupleGetDatum(resultTuple));
}


/*
 * command_update_txn_proc handles the update command invocation through a PostgreSQL procedure.
 * this function behaves the same way as command_update.
 */
Datum
command_update_txn_proc(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(1))
	{
		ereport(ERROR, (errmsg("update document cannot be NULL")));
	}

	Datum databaseNameDatum = PG_ARGISNULL(0) ? (Datum) 0 : PG_GETARG_DATUM(0);
	pgbson *updateSpec = PG_GETARG_PGBSON(1);

	pgbsonsequence *updateDocs = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(2);

	text *transactionId = NULL;
	if (!PG_ARGISNULL(3))
	{
		transactionId = PG_GETARG_TEXT_P(3);
	}

	ReportFeatureUsage(FEATURE_COMMAND_UPDATE);

	bool isTopLevel = true;
	if (IsInTransactionBlock(isTopLevel))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_OPERATIONNOTSUPPORTEDINTRANSACTION),
						errmsg("the update procedure cannot be used in transactions."
							   " Please use the update function instead")));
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

	/* Use function context as a stable memory context to store errors across transaction aborts */
	HeapTuple resultTuple = PerformUpdateCore(&databaseNameDatum, updateSpec, updateDocs,
											  transactionId, resultTupDesc,
											  WriteMode_Txn_Proc,
											  fcinfo->flinfo->fn_mcxt);
	PG_RETURN_DATUM(HeapTupleGetDatum(resultTuple));
}


/*
 * command_update handles a single update on a collection.
 */
Datum
command_update(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(1))
	{
		ereport(ERROR, (errmsg("update document cannot be NULL")));
	}

	Datum databaseNameDatum = PG_ARGISNULL(0) ? (Datum) 0 : PG_GETARG_DATUM(0);
	pgbson *updateSpec = PG_GETARG_PGBSON(1);

	pgbsonsequence *updateDocs = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(2);

	text *transactionId = NULL;
	if (!PG_ARGISNULL(3))
	{
		transactionId = PG_GETARG_TEXT_P(3);
	}

	ReportFeatureUsage(FEATURE_COMMAND_UPDATE);

	/* fetch TupleDesc for return value, not interested in resultTypeId */
	Oid *resultTypeId = NULL;
	TupleDesc resultTupDesc;
	TypeFuncClass resultTypeClass =
		get_call_result_type(fcinfo, resultTypeId, &resultTupDesc);

	if (resultTypeClass != TYPEFUNC_COMPOSITE)
	{
		ereport(ERROR, (errmsg("return type must be a row type")));
	}

	HeapTuple resultTuple = PerformUpdateCore(&databaseNameDatum, updateSpec, updateDocs,
											  transactionId, resultTupDesc,
											  WriteMode_Txn_Func, CurrentMemoryContext);
	PG_RETURN_DATUM(HeapTupleGetDatum(resultTuple));
}


inline static bool
IsUnshardedRemoteCollection(MongoCollection *collection)
{
	return collection->shardKey == NULL &&
		   collection->shardTableName[0] == '\0';
}


static HeapTuple
PerformUpdateCore(Datum *databaseNameDatum, pgbson *updateSpec,
				  pgbsonsequence *updateDocs, text *transactionId,
				  TupleDesc resultTupDesc, WriteMode writeMode,
				  MemoryContext allocContext)
{
	ThrowIfServerOrTransactionReadOnly();
	bson_iter_t updateCommandIter;
	PgbsonInitIterator(updateSpec, &updateCommandIter);

	BatchUpdateResult batchResult;
	memset(&batchResult, 0, sizeof(batchResult));
	batchResult.resultMemoryContext = allocContext;

	/*
	 * We first validate update command BSON and build a specification.
	 */
	MemoryContext oldContext = MemoryContextSwitchTo(allocContext);
	BatchUpdateSpec *batchSpec = BuildBatchUpdateSpec(&updateCommandIter, updateDocs,
													  databaseNameDatum);

	Datum collectionNameDatum = CStringGetTextDatum(batchSpec->collectionName);
	MongoCollection *collection =
		GetMongoCollectionByNameDatum(*databaseNameDatum, collectionNameDatum,
									  RowExclusiveLock);
	MemoryContextSwitchTo(oldContext);

	Datum values[2];
	bool isNulls[2] = { false, false };
	HeapTuple resultTuple;
	if (collection == NULL)
	{
		/* We have to create the update spec here to ensure we track hasUpsert */
		oldContext = MemoryContextSwitchTo(allocContext);
		BuildUpdates(batchSpec);
		MemoryContextSwitchTo(oldContext);

		ValidateCollectionNameForUnauthorizedSystemNs(batchSpec->collectionName,
													  *databaseNameDatum);

		if (batchSpec->hasUpsert)
		{
			/* upsert on a non-existent collection creates the collection */
			collection = CreateCollectionForInsert(*databaseNameDatum,
												   collectionNameDatum);
		}
		else
		{
			/*
			 * Pure update without upsert on non-existent collection is a noop,
			 * but we still need to report (write) errors due to invalid query
			 * / update documents.
			 */
			batchResult.ok = 1;
			batchResult.rowsMatched = 0;
			batchResult.rowsModified = 0;
			batchResult.writeErrors = ValidateQueryAndUpdateDocuments(
				batchSpec, batchResult.resultMemoryContext,
				&batchResult.indexNameCache);
			batchResult.upserted = NIL;

			bool isResponseReady;
			const bool convertToWireErrorCodes = true;
			pgbson *response = BuildResponseMessage(&batchResult, &isResponseReady,
													convertToWireErrorCodes);
			values[0] = PointerGetDatum(response);
			values[1] = BoolGetDatum(isResponseReady);
			resultTuple = heap_form_tuple(resultTupDesc, values, isNulls);
			return resultTuple;
		}
	}

	Oid shardOid = TryGetCollectionShardTable(collection, NoLock);
	if (shardOid == InvalidOid)
	{
		/* Shard not valid on this node anymore (due to shard moves etc) */
		collection->shardTableName[0] = '\0';
	}

	/*
	 * for unsharded collections, we can push the whole update to the worker directly
	 * so we don't create eval state here.
	 */
	ExprEvalState *state = NULL;

	/*
	 * For non-transactional updates, we can't delegate all to the worker, since if we do, the entire update
	 * will run as one transaction. Instead we need to run this in the Query coordinator, and dispatch batches
	 * to the worker. If it's "Single node" or sharded, we also have to process it here. If it is unsharded
	 * and the shard is local, we can process it locally.
	 */
	bool isResponseReady = false;
	const bool convertToWireErrorCodes = true;
	pgbson *result = NULL;
	if (DefaultInlineWriteOperations || !IsUnshardedRemoteCollection(collection))
	{
		/* Document validation occurs regardless of whether the validation action is set to error or warn.
		 * If validation fails and the action is error, an error is thrown; if the action is warn, a warning is logged.
		 * Since we do not need to log a warning in this context, we will avoid calling ValidateSchemaOnDocumentInsert when the validation action is set to warn.
		 */
		if (CheckSchemaValidationEnabled(collection, batchSpec->bypassDocumentValidation))
		{
			state = PrepareForSchemaValidation(collection->schemaValidator.validator,
											   allocContext,
											   collection->options.collationString);
		}

		ProcessBatchUpdate(collection, batchSpec, transactionId,
						   &batchResult, state, writeMode);
		result = BuildResponseMessage(&batchResult, &isResponseReady,
									  convertToWireErrorCodes);
	}
	else if (writeMode == WriteMode_Bulk_Proc)
	{
		/* Non transaction with an unsharded remote collection: Process in coordinator */
		oldContext = MemoryContextSwitchTo(allocContext);
		BuildUpdates(batchSpec);
		MemoryContextSwitchTo(oldContext);
		ProcessBatchUpdateNonTransactionalUnsharded(collection, batchSpec, transactionId,
													&batchResult);
		result = BuildResponseMessage(&batchResult, &isResponseReady,
									  convertToWireErrorCodes);
	}
	else
	{
		/* Unsharded and the shard table is in a remote node we can push the whole batch to the worker directly. */
		bool callerHandlesError = EnableUpdateWorkerSingleWriteNoSubTransaction &&
								  writeMode == WriteMode_Txn_Proc &&
								  transactionId == NULL &&
								  IsSingleUpdateBatch(batchSpec);

		if (callerHandlesError)
		{
			result = ProcessSingleUpdateUnshardedCallerHandlesError(collection,
																	batchSpec,
																	transactionId,
																	&batchResult,
																	&isResponseReady);
		}
		else
		{
			result = ProcessBatchUpdateUnsharded(collection, batchSpec, transactionId,
												 callerHandlesError,
												 &batchResult,
												 &isResponseReady);
		}
	}

	if (EnableSchemaValidation && state != NULL)
	{
		FreeExprEvalState(state, allocContext);
	}

	values[0] = PointerGetDatum(result);
	values[1] = BoolGetDatum(isResponseReady);
	resultTuple = heap_form_tuple(resultTupDesc, values, isNulls);
	return resultTuple;
}


/*
 * Does an insert or upsert for an update. If the original query was for an object_id
 * Does an InsertOrReplace. Otherwise does an Insert to fail if there's an object_id
 * constraint that fails.
 */
static inline void
DoInsertForUpdate(MongoCollection *collection, uint64_t shardKeyHash, pgbson *objectId,
				  pgbson *newDocument, bool hasOnlyObjectIdFilter,
				  const bson_value_t *updateSpecValue)
{
	if (hasOnlyObjectIdFilter)
	{
		InsertOrReplaceDocument(collection, collection->shardTableName,
								shardKeyHash, objectId, newDocument, updateSpecValue);
	}
	else
	{
		InsertDocument(collection->collectionId, collection->shardTableName,
					   shardKeyHash, objectId, newDocument);
	}
}


/*
 * Reentrant function that looks at the update spec
 * and parses the update list OR update sequence of documents
 * and builds a batch update spec.
 * This is done as a second pass so that in subsequent changes,
 * for single shard updates, we can skip the parse stage and just
 * send the entire spec to the worker.
 */
static void
BuildUpdates(BatchUpdateSpec *spec)
{
	if (spec->updates != NIL)
	{
		return;
	}

	List *updates = NIL;
	bool allowInternalFields = false;
	if (spec->updateSequence != NULL)
	{
		updates = BuildUpdateSpecListFromSequence(spec->updateSequence, &spec->hasUpsert,
												  &spec->variableSpec,
												  allowInternalFields);
	}
	else if (spec->updateValue.value_type == BSON_TYPE_ARRAY)
	{
		bson_iter_t updateArrayIter;
		BsonValueInitIterator(&spec->updateValue, &updateArrayIter);
		updates = BuildUpdateSpecList(&updateArrayIter, &spec->hasUpsert,
									  &spec->variableSpec, allowInternalFields);
	}
	else
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg("Required field 'update.updates' is missing")));
	}

	int updateCount = list_length(updates);
	if (updateCount == 0 || updateCount > MaxWriteBatchSize)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INVALIDLENGTH),
						errmsg("Batch sizes should always fall between 1 and %d. "
							   "Got %d operations.", MaxWriteBatchSize, updateCount),
						errdetail_log("Batch sizes should always fall between 1 and %d. "
									  "Got %d operations.", MaxWriteBatchSize,
									  updateCount)));
	}

	spec->updates = updates;
}


/*
 * BuildBatchUpdateSpec validates the update command BSON and builds
 * a BatchUpdateSpec.
 */
static BatchUpdateSpec *
BuildBatchUpdateSpec(bson_iter_t *updateCommandIter, pgbsonsequence *updateDocs,
					 Datum *databaseNameDatum)
{
	const char *collectionName = NULL;
	bool isOrdered = true;
	bool bypassDocumentValidation = false;

	bson_value_t let = { 0 };
	bson_value_t updateValue = { 0 };
	while (bson_iter_next(updateCommandIter))
	{
		const char *field = bson_iter_key(updateCommandIter);

		if (strcmp(field, "update") == 0)
		{
			if (!BSON_ITER_HOLDS_UTF8(updateCommandIter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg("collection name has invalid type %s",
									   BsonIterTypeName(updateCommandIter))));
			}

			uint32_t collectionNameLength = 0;
			collectionName = bson_iter_utf8(updateCommandIter, &collectionNameLength);
			ValidateNamespaceStringForEmbeddedNull(collectionName,
												   collectionNameLength);
		}
		else if (strcmp(field, "updates") == 0)
		{
			EnsureTopLevelFieldType("update.updates", updateCommandIter, BSON_TYPE_ARRAY);

			/* if both docs and spec are provided, fail */
			if (updateDocs != NULL)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
								errmsg("Unexpected further updates required")));
			}

			updateValue = *bson_iter_value(updateCommandIter);
		}
		else if (strcmp(field, "ordered") == 0)
		{
			EnsureTopLevelFieldType("update.ordered", updateCommandIter, BSON_TYPE_BOOL);

			isOrdered = bson_iter_bool(updateCommandIter);
		}
		else if (strcmp(field, "bypassDocumentValidation") == 0)
		{
			/* TODO: unsupport by default */
			if (!EnableBypassDocumentValidation)
			{
				continue;
			}

			EnsureTopLevelFieldType("update.bypassDocumentValidation", updateCommandIter,
									BSON_TYPE_BOOL);

			bypassDocumentValidation = bson_iter_bool(updateCommandIter);
		}
		else if (strcmp(field, "maxTimeMS") == 0)
		{
			EnsureTopLevelFieldIsNumberLike("update.maxTimeMS", bson_iter_value(
												updateCommandIter));
			SetExplicitStatementTimeout(BsonValueAsInt32(bson_iter_value(
															 updateCommandIter)));
		}
		else if (strcmp(field, "let") == 0)
		{
			ReportFeatureUsage(FEATURE_LET_TOP_LEVEL);
			bool hasValue = EnsureTopLevelFieldTypeNullOkUndefinedOK("let",
																	 updateCommandIter,
																	 BSON_TYPE_DOCUMENT);
			if (hasValue)
			{
				let = *bson_iter_value(updateCommandIter);
			}
		}
		else if (strcmp(field, "$db") == 0)
		{
			ValidateOrExtractDatabaseNameFromSpec(updateCommandIter, databaseNameDatum);
		}
		else if (IsCommonSpecIgnoredField(field))
		{
			elog(DEBUG1, "Unrecognized command field: update.%s", field);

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
								"The BSON field 'update.%s' is not recognized as a valid field",
								field)));
		}
	}

	if (*databaseNameDatum == (Datum) 0)
	{
		ereport(ERROR, (errmsg("database name must not be NULL")));
	}

	if (collectionName == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg("Required field 'update.update' is missing")));
	}

	BatchUpdateSpec *batchSpec = palloc0(sizeof(BatchUpdateSpec));
	batchSpec->collectionName = (char *) collectionName;
	batchSpec->updateValue = updateValue;
	batchSpec->updateSequence = updateDocs;
	batchSpec->isOrdered = isOrdered;
	batchSpec->bypassDocumentValidation = bypassDocumentValidation;

	/* parse and set let and time system variables */
	TimeSystemVariables *timeSysVars = NULL;
	pgbson *parsedVariables = ParseAndGetTopLevelVariableSpec(&let, timeSysVars);
	batchSpec->variableSpec = ConvertPgbsonToBsonValue(parsedVariables);
	return batchSpec;
}


/*
 * BuildUpdateSpecList iterates over an array of update operations and
 * builds a Update for each object.
 */
static List *
BuildUpdateSpecList(bson_iter_t *updateArrayIter, bool *hasUpsert,
					const bson_value_t *variableSpec, bool allowInternalFields)
{
	List *updates = NIL;

	while (bson_iter_next(updateArrayIter))
	{
		StringInfo fieldNameStr = makeStringInfo();
		int arrIdx = list_length(updates);
		appendStringInfo(fieldNameStr, "update.updates.%d", arrIdx);

		EnsureTopLevelFieldType(fieldNameStr->data, updateArrayIter, BSON_TYPE_DOCUMENT);

		bson_iter_t updateOperationIter;
		bson_iter_recurse(updateArrayIter, &updateOperationIter);

		UpdateSpec *update = BuildUpdateSpec(&updateOperationIter, variableSpec,
											 allowInternalFields);

		updates = lappend(updates, update);

		if (update->updateOneParams.isUpsert)
		{
			*hasUpsert = true;
		}
	}
	ReportUpdateFeatureUsage(list_length(updates));
	return updates;
}


/*
 * BuildUpdateSpecListFromSequence builds a list of UpdateSpecs from a BsonSequence.
 */
static List *
BuildUpdateSpecListFromSequence(pgbsonsequence *updateDocs, bool *hasUpsert,
								const bson_value_t *variableSpec,
								bool allowInternalFields)
{
	List *updates = NIL;

	List *documents = PgbsonSequenceGetDocumentBsonValues(updateDocs);
	ListCell *documentCell;
	foreach(documentCell, documents)
	{
		bson_iter_t updateOperationIter;
		BsonValueInitIterator(lfirst(documentCell), &updateOperationIter);

		UpdateSpec *update = BuildUpdateSpec(&updateOperationIter, variableSpec,
											 allowInternalFields);

		updates = lappend(updates, update);

		if (update->updateOneParams.isUpsert)
		{
			*hasUpsert = true;
		}
	}

	ReportUpdateFeatureUsage(list_length(updates));
	return updates;
}


/*
 * BuildUpdateSpec builds a UpdateSpec from the BSON of a single update
 * operation.
 */
static UpdateSpec *
BuildUpdateSpec(bson_iter_t *updateIter, const bson_value_t *variableSpec,
				bool allowInternalFields)
{
	bson_value_t *query = NULL;
	bson_value_t *update = NULL;
	bson_value_t *arrayFilters = NULL;
	bool isMulti = false;
	bool isUpsert = false;
	bson_value_t *sort = NULL;
	bool hasExplicitCollation = false;

	char collationStringBuffer[MAX_ICU_COLLATION_LENGTH] = { 0 };
	while (bson_iter_next(updateIter))
	{
		const char *field = bson_iter_key(updateIter);

		if (strcmp(field, "q") == 0)
		{
			EnsureTopLevelFieldType("update.updates.q", updateIter, BSON_TYPE_DOCUMENT);

			query = palloc(sizeof(bson_value_t));
			*query = *bson_iter_value(updateIter);
		}
		else if (strcmp(field, "u") == 0)
		{
			if (!BSON_ITER_HOLDS_DOCUMENT(updateIter) &&
				!BSON_ITER_HOLDS_ARRAY(updateIter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_TYPEMISMATCH),
								errmsg("BSON field 'update.updates.u' is the wrong type "
									   "'%s', expected type 'object' or 'array'",
									   BsonIterTypeName(updateIter))));
			}

			update = palloc(sizeof(bson_value_t));
			*update = *bson_iter_value(updateIter);
		}
		else if (strcmp(field, "multi") == 0)
		{
			if (EnsureTopLevelFieldTypeNullOkUndefinedOK("update.updates.multi",
														 updateIter, BSON_TYPE_BOOL))
			{
				isMulti = bson_iter_bool(updateIter);
			}
		}
		else if (strcmp(field, "upsert") == 0)
		{
			if (EnsureTopLevelFieldTypeNullOkUndefinedOK("update.updates.upsert",
														 updateIter, BSON_TYPE_BOOL))
			{
				isUpsert = bson_iter_bool(updateIter);
			}
		}
		else if (strcmp(field, "arrayFilters") == 0)
		{
			EnsureTopLevelFieldType("update.updates.arrayFilters", updateIter,
									BSON_TYPE_ARRAY);


			arrayFilters = palloc(sizeof(bson_value_t));
			*arrayFilters = *bson_iter_value(updateIter);
		}
		else if (strcmp(field, "collation") == 0)
		{
			ReportFeatureUsage(FEATURE_COLLATION);

			if (EnableCollation && IsClusterVersionAtleast(DocDB_V1, 1, 0))
			{
				if (EnsureTopLevelFieldIsDocumentNullOrEmptyOk(
						"update.updates.collation", updateIter))
				{
					/*
					 * TODO_COLLATION: Keep parse failures inside the per-update error boundary.
					 */
					ParseAndGetCollationString(bson_iter_value(updateIter),
											   collationStringBuffer);
					hasExplicitCollation = true;
				}
			}
			else
			{
				if (!IsClusterVersionAtleast(DocDB_V1, 1, 0))
				{
					ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
									errmsg(
										"BSON field 'update.updates.collation' is not yet "
										"supported")));
				}

				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
								errmsg(
									"Collation support is disabled. "
									"Enable it to use 'update.updates.collation'.")));
			}
		}
		else if (allowInternalFields && strcmp(field, "$_internalCollation") == 0)
		{
			EnsureTopLevelFieldType("update.updates.$_internalCollation",
									updateIter, BSON_TYPE_UTF8);

			const char *collationString = bson_iter_utf8(updateIter, NULL);
			strlcpy(collationStringBuffer, collationString,
					sizeof(collationStringBuffer));
			hasExplicitCollation = true;
		}
		else if (strcmp(field, "hint") == 0)
		{
			/* We ignore this for now (TODO: Support this?) */
			continue;
		}
		else if (strcmp(field, "comment") == 0)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
							errmsg("BSON field 'update.updates.comment' is not yet "
								   "supported")));
		}
		else if (strcmp(field, "sort") == 0)
		{
			EnsureTopLevelFieldType("update.updates.sort", updateIter,
									BSON_TYPE_DOCUMENT);

			sort = palloc(sizeof(bson_value_t));
			*sort = *bson_iter_value(updateIter);
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_UNKNOWNBSONFIELD),
							errmsg(
								"The field 'update.updates.%s' specified is not recognized as a valid field",
								field)));
		}
	}

	if (query == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg("The required field 'update.updates.q' is missing")));
	}

	if (update == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg("The required field 'update.updates.u' is missing")));
	}

	UpdateSpec *updateSpec = palloc0(sizeof(UpdateSpec));
	updateSpec->updateOneParams.query = query;
	updateSpec->updateOneParams.update = update;
	updateSpec->updateOneParams.isUpsert = isUpsert;
	updateSpec->updateOneParams.arrayFilters = arrayFilters;
	updateSpec->updateOneParams.returnDocument = UPDATE_RETURNS_NONE;
	updateSpec->updateOneParams.sort = sort;
	updateSpec->updateOneParams.variableSpec = variableSpec;
	updateSpec->isMulti = isMulti;
	updateSpec->updateOneParams.hasExplicitCollation = hasExplicitCollation;

	strlcpy(updateSpec->updateOneParams.collationString, collationStringBuffer,
			sizeof(updateSpec->updateOneParams.collationString));

	return updateSpec;
}


/*
 * Updates the result of a single update into the outer batchResult
 * for the multi-update scenario.
 */
inline static void
UpdateResultInBatch(BatchUpdateResult *batchResult, UpdateResult *updateResult,
					MemoryContext context, int updateIndex)
{
	batchResult->rowsMatched += updateResult->rowsMatched;
	batchResult->rowsModified += updateResult->rowsModified;

	if (updateResult->performedUpsert)
	{
		Assert(updateResult->upsertedObjectId != NULL);

		batchResult->rowsMatched += 1;

		MemoryContext currentContext = MemoryContextSwitchTo(context);
		UpsertResult *upsertResult = palloc0(sizeof(UpsertResult));
		upsertResult->index = updateIndex;
		upsertResult->objectId =
			CopyPgbsonIntoMemoryContext(updateResult->upsertedObjectId, context);

		batchResult->upserted = lappend(batchResult->upserted, upsertResult);
		MemoryContextSwitchTo(currentContext);
	}
}


/*
 * Updates a batch of updates in a single transaction. This is done optimistically
 * For scenarios where it's successful. Rolls back the sub-transaction in case of
 * failure.
 */
static bool
DoMultiUpdate(MongoCollection *collection, List *updates, text *transactionId,
			  BatchUpdateResult *batchResult, int batchStartIndex,
			  bool forceInlineWrites, int *batchUpdatesProcessed,
			  ExprEvalState *stateForSchemaValidation,
			  WriteMode writeMode, MemoryContext updateAttemptContext)
{
	/*
	 * Execute the query inside a sub-transaction, so we can restore order
	 * after a failure.
	 */
	MemoryContext oldContext = CurrentMemoryContext;
	ResourceOwner oldOwner = CurrentResourceOwner;

	/* declared volatile because of the longjmp in PG_CATCH */
	volatile int nextUpdateIndex = batchStartIndex;
	volatile int batchInputCount = 0;

	BatchUpdateResult batchResultInner;
	memset(&batchResultInner, 0, sizeof(batchResultInner));

	BeginInternalSubTransaction(NULL);

	PG_TRY();
	{
		MemoryContextSwitchTo(updateAttemptContext);
		if (writeMode == WriteMode_Bulk_Proc)
		{
			/* Set lock timeout inside the subtransaction so it is
			 * automatically reverted on rollback. */
			char *batchLockTimeoutStr = psprintf("%d", BatchUpdateLockTimeoutMs);
			SetGUCLocally("lock_timeout", batchLockTimeoutStr);
		}
		ListCell *updateCell;
		while (nextUpdateIndex < list_length(updates) &&
			   batchInputCount < BatchWriteSubTransactionCount)
		{
			CHECK_FOR_INTERRUPTS();
			updateCell = list_nth_cell(updates, nextUpdateIndex);
			UpdateSpec *updateSpec = lfirst(updateCell);
			UpdateResult updateResult = { 0 };
			ProcessUpdate(collection, updateSpec, transactionId, &updateResult,
						  forceInlineWrites, stateForSchemaValidation);
			UpdateResultInBatch(&batchResultInner, &updateResult,
								updateAttemptContext,
								nextUpdateIndex);
			nextUpdateIndex++;
			batchInputCount++;
		}

		/* Commit the inner transaction, return to outer xact context */
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;

		MemoryContextSwitchTo(batchResult->resultMemoryContext);
		batchResult->rowsMatched += batchResultInner.rowsMatched;
		batchResult->rowsModified += batchResultInner.rowsModified;

		ListCell *upsertCell;
		foreach(upsertCell, batchResultInner.upserted)
		{
			UpsertResult *innerUpsert = lfirst(upsertCell);
			UpsertResult *upsert = palloc(sizeof(UpsertResult));
			upsert->index = innerUpsert->index;
			upsert->objectId =
				CopyPgbsonIntoMemoryContext(innerUpsert->objectId,
											batchResult->resultMemoryContext);
			batchResult->upserted = lappend(batchResult->upserted, upsert);
		}
		MemoryContextSwitchTo(oldContext);
		MemoryContextReset(updateAttemptContext);
		*batchUpdatesProcessed = batchInputCount;
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldContext);
		ErrorData *errorData = CopyErrorDataAndFlush();

		/* Abort the inner transaction */
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;
		MemoryContextReset(updateAttemptContext);

		if (IsOperatorInterventionError(errorData))
		{
			ReThrowError(errorData);
		}

		*batchUpdatesProcessed = 0;
		batchInputCount = 0;

		if (EreportCodeIsDocumentDBError(errorData->sqlerrcode))
		{
			elog_unredacted(
				"Batch update failed; retrying sub-batch individually. Batch size: %d, start index: %d, DocumentDB error code: %d",
				list_length(updates), batchStartIndex, errorData->sqlerrcode);
		}
		else
		{
			elog_unredacted(
				"Batch update failed; retrying sub-batch individually. Batch size: %d, start index: %d, SQL error code: %d",
				list_length(updates), batchStartIndex, errorData->sqlerrcode);
		}
		FreeErrorData(errorData);
	}
	PG_END_TRY();
	return batchInputCount != 0;
}


/*
 * Updates a single update in a single sub-transaction.
 */
static bool
DoSingleUpdateWithSubTxn(MongoCollection *collection, UpdateSpec *updateSpec,
						 text *transactionId,
						 BatchUpdateResult *batchResult, int updateIndex, bool
						 forceInlineWrites,
						 ExprEvalState *volatile stateForSchemaValidation,
						 MemoryContext updateAttemptContext)
{
	/*
	 * Execute the query inside a sub-transaction, so we can restore order
	 * after a failure.
	 */
	MemoryContext oldContext = CurrentMemoryContext;
	ResourceOwner oldOwner = CurrentResourceOwner;

	/* declared volatile because of the longjmp in PG_CATCH */
	volatile bool isSuccess = false;

	UpdateResult updateResult;
	memset(&updateResult, 0, sizeof(updateResult));

	/* use a subtransaction to correctly handle failures */
	BeginInternalSubTransaction(NULL);

	PG_TRY();
	{
		MemoryContextSwitchTo(updateAttemptContext);
		ProcessUpdate(collection, updateSpec, transactionId, &updateResult,
					  forceInlineWrites, stateForSchemaValidation);

		/* Commit the inner transaction, return to outer xact context */
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;

		UpdateResultInBatch(batchResult, &updateResult,
							batchResult->resultMemoryContext, updateIndex);
		MemoryContextReset(updateAttemptContext);
		isSuccess = true;
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldContext);
		ErrorData *errorData = CopyErrorDataAndFlush();

		/* Abort the inner transaction */
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;
		MemoryContextReset(updateAttemptContext);

		if (IsOperatorInterventionError(errorData))
		{
			ReThrowError(errorData);
		}

		MemoryContextSwitchTo(batchResult->resultMemoryContext);
		batchResult->writeErrors = lappend(batchResult->writeErrors,
										   GetWriteErrorFromErrorData(errorData,
																	  updateIndex,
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
 * Updates a single update and rollback on failures.
 * Applicable only for update invoked via a procedure.
 */
static bool
DoSingleUpdate(MongoCollection *collection, UpdateSpec *updateSpec, text *transactionId,
			   BatchUpdateResult *batchResult, int updateIndex, bool forceInlineWrites,
			   ExprEvalState *volatile stateForSchemaValidation)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	volatile bool isSuccess = false;

	UpdateResult updateResult;
	memset(&updateResult, 0, sizeof(updateResult));

	PG_TRY();
	{
		ProcessUpdate(collection, updateSpec, transactionId, &updateResult,
					  forceInlineWrites, stateForSchemaValidation);
		UpdateResultInBatch(batchResult, &updateResult,
							batchResult->resultMemoryContext, updateIndex);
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
																	  updateIndex,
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
 * Updates a single update in a single sub-transaction.
 */
static void
DoUnshardedMultiUpdateViaUpdateWorker(MongoCollection *collection, List *updates,
									  text *transactionId,
									  BatchUpdateResult *batchResult,
									  int *nextUpdateIndex,
									  bool ordered, bool bypassDocumentValidation,
									  MemoryContext updateAttemptContext)
{
	/*
	 * Execute the query inside a sub-transaction, so we can restore order
	 * after a failure.
	 */
	MemoryContext oldContext = CurrentMemoryContext;
	ResourceOwner oldOwner = CurrentResourceOwner;

	/* Serialize the updates for the update worker */
	int batchStartIndex = *nextUpdateIndex;
	MemoryContextSwitchTo(updateAttemptContext);
	pgbson *workerSpec = SerializeUpdateBatchParams(nextUpdateIndex, updates,
													ordered, bypassDocumentValidation);
	MemoryContextSwitchTo(oldContext);
	BeginInternalSubTransaction(NULL);

	PG_TRY();
	{
		MemoryContextSwitchTo(updateAttemptContext);
		Datum resultDatum = CallUpdateWorker(collection, workerSpec, NULL,
											 (int64_t) collection->collectionId,
											 transactionId);

		/* Commit the inner transaction, return to outer xact context */
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;

		MemoryContextSwitchTo(batchResult->resultMemoryContext);

		pgbson *resultBson = DatumGetPgBsonPacked(resultDatum);

		UpdateBatchResultFromWorkerResult(batchResult, batchStartIndex, resultBson);
		pfree(resultBson);
		MemoryContextSwitchTo(oldContext);
		MemoryContextReset(updateAttemptContext);
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldContext);
		ErrorData *errorData = CopyErrorDataAndFlush();

		/* Abort the inner transaction */
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldContext);
		CurrentResourceOwner = oldOwner;
		MemoryContextReset(updateAttemptContext);

		/* This worker path should just return the result in write errors
		 * Failures in this path are bad so rethrow.
		 */
		ReThrowError(errorData);
	}
	PG_END_TRY();
}


static pgbson *
ProcessBatchUpdateUnsharded(MongoCollection *collection, BatchUpdateSpec *batchSpec,
							text *transactionId, bool callerHandlesError,
							BatchUpdateResult *batchResult,
							bool *isResponseReady)
{
	Assert(collection->shardKey == NULL);

	pgbsonsequence *updateSequence = batchSpec->updateSequence;
	const bson_value_t *updateValue = updateSequence == NULL ? &batchSpec->updateValue :
									  NULL;

	pgbson *updateSpecs = SerializeUnshardedUpdateParams(updateValue,
														 batchSpec->isOrdered,
														 batchSpec->
														 bypassDocumentValidation,
														 callerHandlesError,
														 &batchSpec->variableSpec);

	/* since this is unsharded, the keyHash is just the collection id. */
	int shardKeyHash = collection->collectionId;
	Datum workerResult = CallUpdateWorker(collection, updateSpecs, updateSequence,
										  shardKeyHash, transactionId);

	pgbson *response = DatumGetPgBson(workerResult);
	UpdateBatchResultFromWorkerResult(batchResult, 0, response);
	const bool convertToWireErrorCodes = true;
	return BuildResponseMessage(batchResult, isResponseReady, convertToWireErrorCodes);
}


/*
 * Checks whether the batch holds exactly one update, without parsing the whole
 * batch. Used to decide whether the single update optimization applies, so it
 * must not walk a large batch in full.
 */
static bool
IsSingleUpdateBatch(BatchUpdateSpec *batchSpec)
{
	if (batchSpec->updateSequence != NULL)
	{
		return PgbsonSequenceHasSingleDocument(batchSpec->updateSequence);
	}

	if (batchSpec->updateValue.value_type != BSON_TYPE_ARRAY)
	{
		return false;
	}

	bson_iter_t updateIter;
	BsonValueInitIterator(&batchSpec->updateValue, &updateIter);
	return bson_iter_next(&updateIter) && !bson_iter_next(&updateIter);
}


/*
 * Pushes a batch holding a single update to the worker and tells it to skip its
 * sub-transaction. Nothing follows the update, so instead of the worker writing
 * the WAL for a sub-transaction it would only roll back, the error propagates
 * here and the transaction is rolled back and reported as a write error.
 *
 * Only valid from a procedure (WriteMode_Txn_Proc), where the transaction being
 * aborted is the top level transaction of this command.
 */
static pgbson *
ProcessSingleUpdateUnshardedCallerHandlesError(MongoCollection *collection,
											   BatchUpdateSpec *batchSpec,
											   text *transactionId,
											   BatchUpdateResult *batchResult,
											   bool *isResponseReady)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	volatile bool isSuccess = false;
	pgbson *volatile result = NULL;

	PG_TRY();
	{
		bool callerHandlesError = true;

		/*
		 * The worker is not expected to return write errors. It immediately
		 * propagates any error it encounters, which is caught by this
		 * PG_TRY/PG_CATCH block.
		 */
		result = ProcessBatchUpdateUnsharded(collection, batchSpec, transactionId,
											 callerHandlesError,
											 batchResult,
											 isResponseReady);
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

		/*
		 * The worker did not roll back the failed update, so roll back the whole
		 * transaction here. This is the top level transaction of the procedure.
		 */
		PopAllActiveSnapshots();
		AbortCurrentTransaction();
		StartTransactionCommand();

		oldContext = MemoryContextSwitchTo(batchResult->resultMemoryContext);

		/* the batch holds a single update, so the failure is always at index 0 */
		int updateIndex = 0;
		batchResult->writeErrors = lappend(batchResult->writeErrors,
										   GetWriteErrorFromErrorData(errorData,
																	  updateIndex,
																	  batchResult->
																	  resultMemoryContext,
																	  &batchResult->
																	  indexNameCache));
		MemoryContextSwitchTo(oldContext);
		FreeErrorData(errorData);
		isSuccess = false;
	}
	PG_END_TRY();

	if (isSuccess)
	{
		return result;
	}

	batchResult->ok = 1;
	const bool convertToWireErrorCodes = true;
	return BuildResponseMessage(batchResult, isResponseReady, convertToWireErrorCodes);
}


static void
ProcessBatchUpdateNonTransactionalUnsharded(MongoCollection *collection,
											BatchUpdateSpec *spec, text *transactionId,
											BatchUpdateResult *batchResult)
{
	List *updates = spec->updates;

	batchResult->ok = 1;
	batchResult->rowsMatched = 0;
	batchResult->rowsModified = 0;
	batchResult->writeErrors = NIL;
	batchResult->upserted = NIL;

	MemoryContext updateAttemptContext =
		AllocSetContextCreate(batchResult->resultMemoryContext,
							  "DocumentDBUpdateAttempt",
							  ALLOCSET_DEFAULT_SIZES);

	text *subTransactionId = transactionId;
	if (list_length(updates) > 1)
	{
		/*
		 * We cannot pass the same transactionId to ProcessUpdate when there are
		 * multiple updates, since they would be considered retries of each
		 * other. We pass NULL for now to disable retryable writes.
		 */
		subTransactionId = NULL;
	}

	int nextUpdateIndex = 0;
	while (nextUpdateIndex < list_length(updates))
	{
		CHECK_FOR_INTERRUPTS();
		if (nextUpdateIndex > 0)
		{
			/* For each iteration of the loop, commit prior work */
			bool setSnapshot = false;
			CommitWriteProcedureAndReacquireCollectionLock(collection,
														   spec->shardTableOid,
														   setSnapshot);
		}

		DoUnshardedMultiUpdateViaUpdateWorker(collection, updates, subTransactionId,
											  batchResult, &nextUpdateIndex,
											  spec->isOrdered,
											  spec->bypassDocumentValidation,
											  updateAttemptContext);

		if (list_length(batchResult->writeErrors) > 0 && spec->isOrdered)
		{
			/* stop trying update operations after a failure if using ordered:true */
			break;
		}
	}
	MemoryContextDelete(updateAttemptContext);
}


static void
ProcessBatchUpdateCore(MongoCollection *collection, List *updates, text *transactionId,
					   BatchUpdateResult *batchResult, bool isOrdered,
					   bool forceInlineWrites, ExprEvalState *stateForSchemaValidation,
					   WriteMode writeMode)
{
	batchResult->ok = 1;
	batchResult->rowsMatched = 0;
	batchResult->rowsModified = 0;
	batchResult->writeErrors = NIL;
	batchResult->upserted = NIL;

	/* Successful subtransactions retain their allocations until the outer request ends. */
	MemoryContext updateAttemptContext =
		AllocSetContextCreate(batchResult->resultMemoryContext,
							  "DocumentDBUpdateAttempt",
							  ALLOCSET_DEFAULT_SIZES);

	text *subTransactionId = transactionId;

	if (list_length(updates) == 1)
	{
		int updateIndex = 0;
		if (writeMode == WriteMode_Txn_Proc && transactionId == NULL)
		{
			DoSingleUpdate(collection, linitial(updates), subTransactionId,
						   batchResult, updateIndex, forceInlineWrites,
						   stateForSchemaValidation);
			MemoryContextDelete(updateAttemptContext);
			return;
		}

		ereport(DEBUG1, (errmsg("Using single update with subtransaction")));
		DoSingleUpdateWithSubTxn(collection, linitial(updates), subTransactionId,
								 batchResult, updateIndex, forceInlineWrites,
								 stateForSchemaValidation, updateAttemptContext);
		MemoryContextDelete(updateAttemptContext);
		return;
	}
	else
	{
		/*
		 * We cannot pass the same transactionId to ProcessUpdate when there are
		 * multiple updates, since they would be considered retries of each
		 * other. We pass NULL for now to disable retryable writes.
		 */
		subTransactionId = NULL;
	}

	int nextUpdateIndex = 0;
	int singleUpdateFailureCount = 0;
	int nextBatchAttemptIndex = -1;
	bool hasBatchUpdateFailed = false;

	ListCell *updateCell = NULL;
	while (nextUpdateIndex < list_length(updates))
	{
		CHECK_FOR_INTERRUPTS();
		if (writeMode == WriteMode_Bulk_Proc && nextUpdateIndex > 0)
		{
			/* For each iteration of the loop, commit prior work */
			bool setSnapshot = false;
			Oid shardTableOid = InvalidOid;
			CommitWriteProcedureAndReacquireCollectionLock(collection, shardTableOid,
														   setSnapshot);
		}

		bool isSuccess = false;
		if (list_length(updates) > 1 && !hasBatchUpdateFailed)
		{
			int batchUpdatesProcessed = 0;

			/* Optimistically try to do multiple updates together, if it fails, try again one by one to figure out which one failed */
			isSuccess = DoMultiUpdate(collection, updates, subTransactionId,
									  batchResult, nextUpdateIndex, forceInlineWrites,
									  &batchUpdatesProcessed, stateForSchemaValidation,
									  writeMode, updateAttemptContext);

			if (!isSuccess || batchUpdatesProcessed == 0)
			{
				/* if batch failed, retry batch after the current batch */
				nextBatchAttemptIndex = nextUpdateIndex + BatchWriteSubTransactionCount;
				hasBatchUpdateFailed = true;
			}
			else
			{
				nextUpdateIndex += batchUpdatesProcessed;
			}

			continue;
		}
		updateCell = list_nth_cell(updates, nextUpdateIndex);
		UpdateSpec *updateSpec = lfirst(updateCell);
		isSuccess = DoSingleUpdateWithSubTxn(collection, updateSpec, subTransactionId,
											 batchResult, nextUpdateIndex,
											 forceInlineWrites,
											 stateForSchemaValidation,
											 updateAttemptContext);
		nextUpdateIndex++;

		if (!isSuccess)
		{
			singleUpdateFailureCount++;
		}

		if (hasBatchUpdateFailed && writeMode == WriteMode_Bulk_Proc &&
			(nextUpdateIndex > nextBatchAttemptIndex))
		{
			elog_unredacted(
				"Single-update retries for the current sub-batch encountered %d failures",
				singleUpdateFailureCount);

			nextBatchAttemptIndex = -1;
			hasBatchUpdateFailed = false;
			singleUpdateFailureCount = 0;
		}

		if (!isSuccess && isOrdered)
		{
			/* stop trying update operations after a failure if using ordered:true */
			break;
		}
	}

	if (hasBatchUpdateFailed)
	{
		elog_unredacted(
			"Single-update retries for the current sub-batch encountered %d failures",
			singleUpdateFailureCount);
	}
	MemoryContextDelete(updateAttemptContext);
}


/*
 * ProcessBatchUpdate iterates over the updates array and executes each
 * update in a subtransaction, to allow us to continue after an error.
 *
 * If batchSpec->isOrdered is false, we continue with remaining tasks on
 * error.
 *
 * Using subtransactions is slightly different from Mongo, which effectively
 * does each update operation in a separate transaction, but it has roughly
 * the same overall UX.
 */
static void
ProcessBatchUpdate(MongoCollection *collection, BatchUpdateSpec *batchSpec,
				   text *transactionId, BatchUpdateResult *batchResult,
				   ExprEvalState *stateForSchemaValidation,
				   WriteMode writeMode)
{
	MemoryContext oldContext = MemoryContextSwitchTo(batchResult->resultMemoryContext);
	BuildUpdates(batchSpec);
	MemoryContextSwitchTo(oldContext);

	/* Check if we can inline the updates */
	if (transactionId == NULL && collection->shardKey == NULL)
	{
		/* Technically ShareLock is okay here since we use SPI internally for the updates
		 * However, if we end up building the AST directly, then easier to use RowExclusiveLock.
		 */
		batchSpec->shardTableOid = TryGetCollectionShardTable(collection,
															  RowExclusiveLock);
	}

	List *updates = batchSpec->updates;
	bool isOrdered = batchSpec->isOrdered;

	/* We are in sharded scenario so we need to go through the planner to do the writes and then call the worker. */
	bool forceInlineWrites = false;
	ProcessBatchUpdateCore(collection, updates, transactionId, batchResult, isOrdered,
						   forceInlineWrites, stateForSchemaValidation,
						   writeMode);
}


pg_attribute_noreturn()
static void
ThrowUpdateUpsertRequiresSingleShardError(void)
{
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("An {upsert:true} update on a sharded collection "
						   "must target a single shard")));
}


pg_attribute_noreturn()
static void
ThrowCollationSensitiveShardKeyUpdateError(void)
{
	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INVALIDOPTIONS),
					errmsg("A {multi:false} update on a sharded collection "
						   "cannot be routed to a single shard when the "
						   "shard key value is collation-sensitive (string "
						   "type).")));
}


pg_attribute_noreturn()
static void
ThrowSingleUpdateRequiresShardKeyOrIdError(void)
{
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("A {multi:false} update on a sharded collection "
						   "must contain an exact match on _id or target a "
						   "single shard")));
}


/*
 * ProcessUpdate processes a single update operation defined in
 * updateSpec on the given collection.
 */
static void
ProcessUpdate(MongoCollection *collection, UpdateSpec *updateSpec,
			  text *transactionId, UpdateResult *result, bool forceInlineWrites,
			  ExprEvalState *stateForSchemaValidation)
{
	const bson_value_t *query = updateSpec->updateOneParams.query;
	const bson_value_t *update = updateSpec->updateOneParams.update;
	const bson_value_t *arrayFilters = updateSpec->updateOneParams.arrayFilters;
	bool isUpsert = updateSpec->updateOneParams.isUpsert;
	bool isMulti = updateSpec->isMulti;

	if (EnableCollation && !updateSpec->updateOneParams.hasExplicitCollation)
	{
		strlcpy(updateSpec->updateOneParams.collationString,
				collection->options.collationString,
				sizeof(updateSpec->updateOneParams.collationString));
	}

	/* sort cannot be performed when multi is set to true  */
	if (isMulti && updateSpec->updateOneParams.sort != NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
						errmsg("sort option can not be set when multi=true")));
	}

	/* determine whether query filters by a single shard key value */
	int64 shardKeyHash = 0;
	bool isShardKeyValueCollationAware = false;
	bool hasShardKeyValueFilter =
		ComputeShardKeyHashForQueryValue(collection->shardKey, collection->collectionId,
										 query,
										 &shardKeyHash, &isShardKeyValueCollationAware);
	const char *collationString = updateSpec->updateOneParams.collationString;
	bool applyCollation = IsCollationApplicable(collationString);
	bool applyCollationToShardKeyValue = applyCollation &&
										 isShardKeyValueCollationAware;
	bool useShardKeyValueFilter = hasShardKeyValueFilter &&
								  !applyCollationToShardKeyValue;

	result->rowsMatched = 0;
	result->rowsModified = 0;
	result->performedUpsert = false;
	result->upsertedObjectId = NULL;

	if (isMulti)
	{
		if (DetermineUpdateType(update) == UpdateType_ReplaceDocument)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
							errmsg(
								"multi=true and replace-style updates cannot be used together.")));
		}

		ReportFeatureUsage(FEATURE_UPDATE_MANY);

		/*
		 * Update as many document as match the query. This is not a retryable
		 * operation, so we ignore transactionId.
		 */
		bool hasOnlyObjectIdFilter = false;
		pgbson *validatorInfo = EnableSchemaValidation && stateForSchemaValidation !=
								NULL ?
								collection->schemaValidator.validator : NULL;

		/*
		 * When EnableUpdateManyWorkerPushdown is set and the collection is distributed
		 * (not already on a local shard), push the update to workers via
		 * update_worker. Each worker runs the UPDATE locally and returns
		 * matched/modified counts, avoiding CTE intermediate result overhead.
		 * TODO : Extend worker pushdown for schema validation case as well.
		 */
		bool useWorkerPath = EnableUpdateManyWorkerPushdown &&
							 collection->shardTableName[0] == '\0' &&
							 collection->shardKey != NULL &&
							 validatorInfo == NULL;

		UpdateAllMatchingDocsResult updateAllResult;
		if (useWorkerPath)
		{
			updateAllResult = CallUpdateWorkerForUpdateMany(
				collection, &updateSpec->updateOneParams,
				useShardKeyValueFilter, shardKeyHash,
				isUpsert, &hasOnlyObjectIdFilter);
		}
		else
		{
			updateAllResult = UpdateAllMatchingDocuments(
				collection, &updateSpec->updateOneParams,
				useShardKeyValueFilter,
				shardKeyHash, validatorInfo,
				&hasOnlyObjectIdFilter);
		}

		result->rowsMatched = updateAllResult.matchedDocs;
		result->rowsModified = updateAllResult.rowsUpdated;

		ReportUpdatedManyDocumentFeatureUsage(result);

		/*
		 * In case of an upsert,
		 */
		if (isUpsert && result->rowsMatched == 0)
		{
			/*
			 * If the update had a retry record, we must have performed the upsert
			 * as well, so skip it.
			 */
			result->performedUpsert = true;
			result->upsertedObjectId = UpsertDocument(collection, update, query,
													  arrayFilters,
													  stateForSchemaValidation,
													  hasOnlyObjectIdFilter,
													  updateSpec->updateOneParams.
													  variableSpec,
													  updateSpec->updateOneParams.
													  collationString);
		}

		return;
	}

	/* Handle single document update (multi: false) */
	UpdateOneResult updateOneResult;
	memset(&updateOneResult, 0, sizeof(UpdateOneResult));

	if (useShardKeyValueFilter)
	{
		/*
		 * Update at most 1 document that matches the query on a single shard.
		 *
		 * For unsharded collection, this is the shard that contains all the
		 * data.
		 */
		ExecuteUpdateOne(collection, &updateSpec->updateOneParams, shardKeyHash,
						 transactionId, &updateOneResult, forceInlineWrites,
						 stateForSchemaValidation);
	}
	else if (isUpsert)
	{
		/*
		 * Upsert on a shard collection without a shard key filter is not supported currently.
		 *
		 * TODO: Use ErrorCodes.ShardKeyNotFound
		 */
		ThrowUpdateUpsertRequiresSingleShardError();
	}
	else
	{
		/* determine whether query filters by a single object ID */
		bson_iter_t queryDocIter;
		BsonValueInitIterator(query, &queryDocIter);
		bson_value_t idFromQueryDocument = { 0 };
		bool errorOnConflict = false;
		bool queryHasNonIdFilters = false;
		bool isIdFilterCollationAware = false;
		bool hasObjectIdFilter =
			TraverseQueryDocumentAndGetId(&queryDocIter, &idFromQueryDocument,
										  errorOnConflict, &queryHasNonIdFilters,
										  &isIdFilterCollationAware);

		if (hasObjectIdFilter)
		{
			/*
			 * Update at most 1 document that matches an _id equality filter from
			 * a sharded collection without specifying a a shard key filter.
			 */
			UpdateOneByObjectId(collection, &updateSpec->updateOneParams,
								&idFromQueryDocument, queryHasNonIdFilters,
								isIdFilterCollationAware, transactionId,
								&updateOneResult,
								stateForSchemaValidation);
		}
		else if (applyCollationToShardKeyValue)
		{
			ThrowCollationSensitiveShardKeyUpdateError();
		}
		else
		{
			ThrowSingleUpdateRequiresShardKeyOrIdError();
		}
	}

	result->rowsModified = updateOneResult.isRowUpdated ? 1 : 0;
	result->rowsMatched = updateOneResult.isRowUpdated ||
						  updateOneResult.updateSkipped ? 1 : 0;

	if (isUpsert && !updateOneResult.isRowUpdated && !updateOneResult.updateSkipped)
	{
		result->performedUpsert = true;
		result->upsertedObjectId = updateOneResult.upsertedObjectId;
	}
}


/*
 * Builds the shared matching specification for single and multi-document updates.
 */
static void
BuildUpdateQuerySpec(MongoCollection *collection, UpdateOneParams *params,
					 bool hasShardKeyValueFilter, int64 shardKeyHash,
					 bool *hasOnlyObjectIdFilter,
					 UpdateQuerySpec *spec)
{
	spec->collection = collection;
	spec->updateParams = params;
	spec->shardKeyHash = shardKeyHash;

	bool queryHasNonIdFilters = false;
	bool isIdFilterCollationAware = false;
	spec->objectIdFilter = GetObjectIdFilterFromQueryDocumentValue(params->query,
																   &queryHasNonIdFilters,
																   &
																   isIdFilterCollationAware);
	if (spec->objectIdFilter)
	{
		spec->queryFlags |= UPDATE_QUERY_FLAG_HAS_OBJECT_ID;
	}
	if (queryHasNonIdFilters)
	{
		spec->queryFlags |= UPDATE_QUERY_FLAG_HAS_NON_ID_FILTERS;
	}
	if (isIdFilterCollationAware)
	{
		spec->queryFlags |= UPDATE_QUERY_FLAG_HAS_COLLATION_AWARE_ID_FILTER;
	}
	if (hasShardKeyValueFilter)
	{
		spec->queryFlags |= UPDATE_QUERY_FLAG_HAS_SHARD_KEY;
	}

	/* Determine if the query has only an object ID filter */
	if (UpdateQueryHasFlag(spec, UPDATE_QUERY_FLAG_HAS_OBJECT_ID) &&
		!UpdateQueryHasFlag(spec, UPDATE_QUERY_FLAG_HAS_NON_ID_FILTERS))
	{
		*hasOnlyObjectIdFilter = true;
		spec->queryFlags |= UPDATE_QUERY_FLAG_HAS_ONLY_OBJECT_ID_FILTER;
	}

	spec->isCollationApplicable = IsCollationApplicable(params->collationString);
}


/*
 * Builds the query and parameters used to update every matching document.
 */
static void
BuildUpdateAllMatchingDocumentQuery(MongoCollection *collection,
									UpdateOneParams *currentUpdate,
									bool hasShardKeyValueFilter,
									int64 shardKeyHash,
									pgbson *schemaValidator,
									bool *hasOnlyObjectIdFilter,
									bool forceBsonOutput,
									UpdateQueryParserState *updateState)
{
	UpdateQuerySpec spec;
	memset(&spec, 0, sizeof(UpdateQuerySpec));
	BuildUpdateQuerySpec(collection, currentUpdate, hasShardKeyValueFilter,
						 shardKeyHash, hasOnlyObjectIdFilter, &spec);

	BuildUpdateAllMatchingDocumentQueryLegacy(&spec, schemaValidator, forceBsonOutput,
											  updateState);
}


static void
BuildUpdateAllMatchingDocumentQueryLegacy(const UpdateQuerySpec *spec,
										  pgbson *schemaValidator,
										  bool forceBsonOutput,
										  UpdateQueryParserState *updateState)
{
	MongoCollection *collection = spec->collection;
	UpdateOneParams *currentUpdate = spec->updateParams;
	bool hasShardKeyValueFilter = UpdateQueryHasFlag(spec,
													 UPDATE_QUERY_FLAG_HAS_SHARD_KEY);
	int64 shardKeyHash = spec->shardKeyHash;
	updateState->tableName = collection->tableName;
	updateState->isLocalShardQuery = false;
	bool setShardKeyValueFilter = false;
	if (collection->shardTableName[0] != '\0')
	{
		/* If we can push down to the local shard, then prefer that. */
		updateState->tableName = collection->shardTableName;
		updateState->isLocalShardQuery = true;
		NumBsonDocumentsUpdated = 0;
	}
	else if (!DefaultInlineWriteOperations)
	{
		setShardKeyValueFilter = true;
	}

	/* Here we need to create a document wrapper to preserve the type */
	pgbson *updateDoc = BsonValueToDocumentPgbson(currentUpdate->update);
	pgbson *arrayFilters = currentUpdate->arrayFilters == NULL ? NULL :
						   BsonValueToDocumentPgbson(currentUpdate->arrayFilters);

	bool queryHasNonIdFilters = UpdateQueryHasFlag(spec,
												   UPDATE_QUERY_FLAG_HAS_NON_ID_FILTERS);
	bool isIdFilterCollationAware = UpdateQueryHasFlag(spec,
													   UPDATE_QUERY_FLAG_HAS_COLLATION_AWARE_ID_FILTER);
	pgbson *objectIdFilter = spec->objectIdFilter;

	const bson_value_t *variableSpec = currentUpdate->variableSpec;
	pgbson *variableSpecBson = NULL;
	if (queryHasNonIdFilters)
	{
		variableSpecBson = variableSpec != NULL &&
						   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
						   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;
	}

	bool applyVariableSpec = variableSpecBson != NULL;
	bool applyCollation = IsCollationApplicable(currentUpdate->collationString);
	bool useVariableSpecOrCollationArgs = applyVariableSpec || applyCollation;
	bool applyObjectIdFilter = objectIdFilter != NULL &&
							   !(applyCollation && isIdFilterCollationAware);

	updateState->argCount = 0;
	int nextSqlArgIndex = 1;

	/* When EnableUpdateManyWorkerPushdown is active for distributed collections,
	 * this CTE-based path is bypassed in favor of pushing the update to each
	 * worker node via update_worker (see CallUpdateWorkerForUpdateMany).
	 *
	 * For the legacy/local path below:
	 * We use a CTE with the UPDATE document and then select the count of number of rows to get the matched docs,
	 * and the sum of the RETURNING value, which returns 1 if a document was updated and 0
	 * if not, that way we can get the total updated documents in order to return the correct result.
	 *
	 * COUNT(*) = Total documents matched.
	 * SUM(updated) = Total documents updated.
	 *
	 * When calling bson_update_returned_value we need to pass a column as an argument so that the
	 * function call is not evaluated as a constant and it is executed as part of every row update
	 * in the UPDATE query.
	 *
	 * The reason behind having UPDATE being a CTE is so that we can use RETURNING and access the result
	 * via the CTE in a SELECT statement. We could've done this with a CTE that did a SELECT update_bson_document
	 * and then pass the result of that SELECT to the UPDATE statement, however that is very innefficient as the CTE would be
	 * pushed down to every worker node, whereas here we just execute the UPDATE in every worker node.
	 *
	 * With this approach we always update the row either to the new value or its current value, the only way to avoid writing the current
	 * value if no update is needed is with the multi CTE approach mentioned above, which is a lot slower.
	 *
	 */
	initStringInfo(&updateState->updateQuery);

	int shardKeyArgIndex = -1;
	int objectIdArgIndex = -1;
	int validationLevelArgIndex = -1;

	updateState->preparedQueryKey = 0;
	updateState->useDirectUpdate = false;
	char *additionalArgs = "";
	if (IsClusterVersionAtleast(DocDB_V0, 111, 0) &&
		collection->options.updateDescriptionEnabled)
	{
		additionalArgs = ", ctid, tableoid";
	}

	if (EnableSchemaValidation && schemaValidator != NULL)
	{
		/*
		 * If schemaValidator is not NULL, we need to validate the document against the schema.
		 * We do this by calling the schema_validation_against_update function which will return true if the document matches the schema.
		 * We then use this result to determine if the document should be updated or not.
		 * We use the same approach as above, but we add a CTE to validate the document against the schema.
		 * A tricky here is that sourceDoc is not always necessary, only if validation level is moderate and newDoc does not match the schema.
		 * So there is a conditional to add sourceDoc to the CTE if validation level is moderate.
		 * The preformance of this approach is not ideal, but it is the best we can do with the current architecture.
		 * WITH filtered_documents AS (
		 * SELECT
		 * object_id,
		 * shard_key_value,
		 * document,
		 * COALESCE(update_bson_document(
		 *      document,
		 *      $1::bson,
		 *      $2::bson,
		 *      $3::bson,
		 *      $4::bson,
		 *      $5::TEXT
		 * ), document) AS newDocument
		 * FROM documents_
		 * WHERE document OPERATOR(@@) $1::bson
		 * AND shard_key_value = $4
		 * ),
		 * v AS (
		 * SELECT
		 * object_id,
		 * shard_key_value,
		 * newDocument,
		 * ApiInternalSchemaName.schema_validation_against_update($5, filtered_documents.newDocument, filtered_documents.document, false)
		 * FROM filtered_documents
		 * ),
		 * u AS (
		 * UPDATE documents_
		 * SET document = newDocument
		 * FROM v
		 * WHERE documents_.object_id OPERATOR(=) v.object_id
		 * AND documents_.shard_key_value = v.shard_key_value
		 * RETURNING bson_update_returned_value(documents_.shard_key_value) AS updated
		 * )
		 * SELECT
		 * (SELECT COUNT(*) FROM filtered_documents) AS total_count,
		 * SUM(updated) AS total_updated
		 * FROM u;
		 */
		appendStringInfo(&updateState->updateQuery,
						 "WITH filtered_documents AS ("
						 "SELECT object_id, shard_key_value, document,"
						 " COALESCE(%s.update_bson_document(document, $1::%s, "
						 "$2::%s, $3::%s, %s::%s, %s::TEXT%s), document) as newDocument FROM %s.%s ",
						 ApiInternalSchemaNameV2, FullBsonTypeName,
						 FullBsonTypeName, FullBsonTypeName,
						 useVariableSpecOrCollationArgs ? "$4" : "NULL",
						 FullBsonTypeName,
						 useVariableSpecOrCollationArgs ? "$5" : "NULL",
						 additionalArgs,
						 ApiDataSchemaName, updateState->tableName
						 );

		if (useVariableSpecOrCollationArgs)
		{
			appendStringInfo(&updateState->updateQuery,
							 " WHERE %s.bson_query_match(document, $2::%s, $4::%s, $5::text) ",
							 DocumentDBApiInternalSchemaName, FullBsonTypeName,
							 FullBsonTypeName);

			nextSqlArgIndex += 5;
			updateState->argCount += 5;
		}
		else
		{
			appendStringInfo(&updateState->updateQuery,
							 " WHERE document OPERATOR(%s.@@) $2::%s ",
							 ApiCatalogSchemaName, FullBsonTypeName);

			nextSqlArgIndex += 3;
			updateState->argCount += 3;
		}

		if (hasShardKeyValueFilter)
		{
			appendStringInfo(&updateState->updateQuery, "AND shard_key_value = $%d ",
							 nextSqlArgIndex);

			shardKeyArgIndex = nextSqlArgIndex - 1;
			nextSqlArgIndex++;
			updateState->argCount++;
		}

		if (applyObjectIdFilter)
		{
			appendStringInfo(&updateState->updateQuery,
							 "AND object_id OPERATOR(%s.=) $%d::%s",
							 CoreSchemaName,
							 nextSqlArgIndex,
							 FullBsonTypeName);

			objectIdArgIndex = nextSqlArgIndex - 1;
			nextSqlArgIndex++;
			updateState->argCount++;
		}

		/* Use bson overload when version >= 0.114.0, otherwise bytea version */
		const char *schemaValidatorTypeCast = IsClusterVersionAtleast(DocDB_V0, 114, 0) ?
											  FullBsonTypeName : "bytea";

		if (collection->schemaValidator.validationLevel == ValidationLevel_Moderate)
		{
			appendStringInfo(&updateState->updateQuery,
							 "), v as (select object_id, shard_key_value, newDocument, %s.schema_validation_against_update($%d::%s, filtered_documents.newDocument, filtered_documents.document, true) from filtered_documents), ",
							 ApiInternalSchemaName,
							 nextSqlArgIndex, schemaValidatorTypeCast);
		}
		else
		{
			appendStringInfo(&updateState->updateQuery,
							 "), v as (select object_id, shard_key_value, newDocument, %s.schema_validation_against_update($%d::%s, filtered_documents.newDocument, filtered_documents.document, false) from filtered_documents), ",
							 ApiInternalSchemaName,
							 nextSqlArgIndex, schemaValidatorTypeCast);
		}

		validationLevelArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
		updateState->argCount++;

		appendStringInfo(&updateState->updateQuery,
						 " u as (update %s.%s set document = newDocument from v where %s.%s.object_id OPERATOR(%s.=) v.object_id and %s.%s.shard_key_value = v.shard_key_value",
						 ApiDataSchemaName, updateState->tableName,
						 ApiDataSchemaName, updateState->tableName,
						 CoreSchemaName, ApiDataSchemaName, updateState->tableName);

		appendStringInfo(&updateState->updateQuery,
						 " RETURNING %s.bson_update_returned_value(%s.%s.shard_key_value) as updated)"
						 " SELECT (SELECT COUNT(*) FROM filtered_documents) as total_count, SUM(updated) FROM u",
						 ApiInternalSchemaName, ApiDataSchemaName,
						 updateState->tableName);
	}
	else
	{
		/*
		 * When isLocalShardQuery and EnableUpdateManyWorkerPushdown, skip the CTE
		 * wrapper and issue UPDATE ... RETURNING directly. Otherwise use
		 * the CTE: WITH u AS (UPDATE ... RETURNING ...) SELECT COUNT(*), SUM(updated) FROM u
		 */
		updateState->useDirectUpdate = updateState->isLocalShardQuery &&
									   EnableUpdateManyWorkerPushdown &&
									   !forceBsonOutput;

		if (!updateState->useDirectUpdate)
		{
			appendStringInfo(&updateState->updateQuery, "WITH u AS (");
		}

		appendStringInfo(&updateState->updateQuery,
						 "UPDATE %s.%s"
						 " SET document = COALESCE(%s.update_bson_document(document, $1::%s,"
						 " $2::%s, $3::%s, %s::%s, %s::TEXT%s), document) ",
						 ApiDataSchemaName, updateState->tableName,
						 ApiInternalSchemaNameV2,
						 FullBsonTypeName, FullBsonTypeName, FullBsonTypeName,
						 useVariableSpecOrCollationArgs ? "$4" : "NULL",
						 FullBsonTypeName,
						 useVariableSpecOrCollationArgs ? "$5" : "NULL",
						 additionalArgs);


		if (useVariableSpecOrCollationArgs)
		{
			updateState->preparedQueryKey = QUERY_UPDATE_MANY_WITH_QUERY_FILTER_FUNCTION;
			appendStringInfo(&updateState->updateQuery,
							 " WHERE %s.bson_query_match(document, $2::%s, $4::%s, $5::text) ",
							 DocumentDBApiInternalSchemaName,
							 FullBsonTypeName, FullBsonTypeName);

			nextSqlArgIndex += 5;
			updateState->argCount += 5;
		}
		else
		{
			updateState->preparedQueryKey = QUERY_UPDATE_MANY_WITH_QUERY_FILTER_OPERATOR;
			appendStringInfo(&updateState->updateQuery,
							 " WHERE document OPERATOR(%s.@@) $2::%s ",
							 ApiCatalogSchemaName, FullBsonTypeName);

			nextSqlArgIndex += 3;
			updateState->argCount += 3;
		}

		if (applyObjectIdFilter && hasShardKeyValueFilter)
		{
			/* We align this query key to be 2 more than the base plan: Note that the combo will be 3 more
			 * which needs to be defined in the header file.
			 */
			updateState->preparedQueryKey += QUERY_UPDATE_MANY_OBJECTID_QUERY_OFFSET;

			appendStringInfo(&updateState->updateQuery, "AND shard_key_value = $%d ",
							 nextSqlArgIndex);

			shardKeyArgIndex = nextSqlArgIndex - 1;
			nextSqlArgIndex++;
			updateState->argCount++;

			appendStringInfo(&updateState->updateQuery,
							 "AND object_id OPERATOR(%s.=) $%d::%s",
							 CoreSchemaName,
							 nextSqlArgIndex,
							 FullBsonTypeName);

			objectIdArgIndex = nextSqlArgIndex - 1;
			nextSqlArgIndex++;
			updateState->argCount++;
		}
		else if (hasShardKeyValueFilter &&
				 (collection->shardKey != NULL ||
				  setShardKeyValueFilter))
		{
			/* We align this query key to be 1 more than the base plan */
			updateState->preparedQueryKey += QUERY_UPDATE_MANY_SHARD_KEY_QUERY_OFFSET;
			appendStringInfo(&updateState->updateQuery, "AND shard_key_value = $%d ",
							 nextSqlArgIndex);

			shardKeyArgIndex = nextSqlArgIndex - 1;
			nextSqlArgIndex++;
			updateState->argCount++;
		}

		if (updateState->useDirectUpdate)
		{
			updateState->preparedQueryKey += QUERY_UPDATE_MANY_PUSHDOWN_QUERY_OFFSET;

			/*
			 * No RETURNING clause needed: matchedDocs = SPI_processed,
			 * modifiedCount = NumBsonDocumentsUpdated (incremented inside
			 * update_bson_document for each actual modification).
			 */
		}
		else if (forceBsonOutput)
		{
			appendStringInfo(&updateState->updateQuery,
							 " RETURNING %s.bson_update_returned_value(shard_key_value) as updated)"
							 " SELECT %s.bson_build_document('n'::text, COUNT(*)::int8, 'nModified'::text, SUM(updated)::int8, 'ok'::text, 1::float8) AS document FROM u",
							 ApiInternalSchemaName, CoreSchemaName);
		}
		else
		{
			appendStringInfo(&updateState->updateQuery,
							 " RETURNING %s.bson_update_returned_value(shard_key_value) as updated)"
							 " SELECT COUNT(*), SUM(updated) FROM u",
							 ApiInternalSchemaName);
		}
	}

	updateState->argTypes = palloc0(updateState->argCount * sizeof(Oid));
	updateState->argValues = palloc0(updateState->argCount * sizeof(Datum));

	updateState->argNulls = palloc0(updateState->argCount * sizeof(char));
	memset(updateState->argNulls, ' ', updateState->argCount);

	Oid bsonTypeId = BsonTypeId();
	updateState->argTypes[0] = BYTEAOID;
	updateState->argValues[0] = PointerGetDatum(CastPgbsonToBytea(updateDoc));

	pgbson *queryDoc = PgbsonInitFromDocumentBsonValue(currentUpdate->query);
	updateState->argTypes[1] = bsonTypeId;
	updateState->argValues[1] = PointerGetDatum(queryDoc);

	updateState->argTypes[2] = BYTEAOID;
	if (arrayFilters == NULL)
	{
		updateState->argValues[2] = 0;
		updateState->argNulls[2] = 'n';
	}
	else
	{
		updateState->argValues[2] = PointerGetDatum(CastPgbsonToBytea(arrayFilters));
	}

	if (useVariableSpecOrCollationArgs)
	{
		updateState->argTypes[3] = BsonTypeId();
		updateState->argValues[3] = applyVariableSpec ?
									PointerGetDatum(variableSpecBson) :
									PointerGetDatum(PgbsonInitEmpty());

		updateState->argTypes[4] = TEXTOID;
		updateState->argValues[4] = CStringGetTextDatum(applyCollation ?
														currentUpdate->collationString :
														"");
	}

	/* set shard key value filter, if any */
	if (shardKeyArgIndex != -1)
	{
		updateState->argTypes[shardKeyArgIndex] = INT8OID;
		updateState->argValues[shardKeyArgIndex] = Int64GetDatum(shardKeyHash);
	}

	/* set the objectId filter, if any */
	if (objectIdArgIndex != -1)
	{
		updateState->argTypes[objectIdArgIndex] = BYTEAOID;
		updateState->argValues[objectIdArgIndex] = PointerGetDatum(CastPgbsonToBytea(
																	   objectIdFilter));
	}

	/* set the schema validation rule, if any */
	if (validationLevelArgIndex != -1)
	{
		schemaValidator = PrepareUpdateManySchemaValidator(collection, schemaValidator);

		if (IsClusterVersionAtleast(DocDB_V0, 114, 0))
		{
			/* New version: pass bson validator */
			updateState->argTypes[validationLevelArgIndex] = BsonTypeId();
			updateState->argValues[validationLevelArgIndex] = PointerGetDatum(
				schemaValidator);
		}
		else
		{
			/* Old version: pass bytea converted from pgbson */
			updateState->argTypes[validationLevelArgIndex] = BYTEAOID;
			updateState->argValues[validationLevelArgIndex] = PointerGetDatum(
				CastPgbsonToBytea(
					schemaValidator));
		}
	}
}


/*
 * Validation uses the collection collation, independently of command matching.
 * Keep its encoding and schema guard identical for SQL and native queries.
 */
static pgbson *
PrepareUpdateManySchemaValidator(MongoCollection *collection, pgbson *schemaValidator)
{
	if (EnableCollationWithSchemaValidation &&
		IsCollationApplicable(collection->options.collationString))
	{
		if (!IsClusterVersionAtleast(DocDB_V1, 2, 0))
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
							errmsg(
								"Multi-document validator on a collated collection requires a cluster schema upgrade")));
		}

		bson_value_t validatorValue = ConvertPgbsonToBsonValue(schemaValidator);
		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		PgbsonWriterAppendValue(&writer, "$__schema_validator", 19, &validatorValue);
		PgbsonWriterAppendUtf8(&writer, "collation", 9,
							   collection->options.collationString);
		return PgbsonWriterGetPgbson(&writer);
	}
	return schemaValidator;
}


/*
 * UpdateAllMatchingDocuments updates documents that match the query
 * and need to be updated based on the update document. Returns the
 * number of updated rows and matched documents for the query.
 */
static UpdateAllMatchingDocsResult
UpdateAllMatchingDocuments(MongoCollection *collection,
						   UpdateOneParams *currentUpdate,
						   bool hasShardKeyValueFilter, int64 shardKeyHash,
						   pgbson *schemaValidator,
						   bool *hasOnlyObjectIdFilter)
{
	SPI_connect();

	UpdateQuerySpec spec;
	memset(&spec, 0, sizeof(UpdateQuerySpec));

	BuildUpdateQuerySpec(collection, currentUpdate, hasShardKeyValueFilter,
						 shardKeyHash, hasOnlyObjectIdFilter, &spec);

	/* Keep the optimized ID-only path and its prepared plans in legacy execution. */
	UpdateAllMatchingDocsResult result = { 0 };

	if (IsUpdateAstEnabled(*hasOnlyObjectIdFilter))
	{
		spec.schemaValidator = EnableSchemaValidation && schemaValidator != NULL ?
							   PrepareUpdateManySchemaValidator(collection,
																schemaValidator) : NULL;
		result = PerformUpdateAll(&spec);
	}
	else
	{
		result = PerformUpdateAllLegacy(&spec, schemaValidator);
	}

	SPI_finish();
	return result;
}


static UpdateAllMatchingDocsResult
PerformUpdateAllLegacy(const UpdateQuerySpec *spec, pgbson *schemaValidator)
{
	MongoCollection *collection = spec->collection;
	UpdateAllMatchingDocsResult result = { 0 };
	UpdateQueryParserState state = { 0 };
	bool forceBsonOutput = false;
	BuildUpdateAllMatchingDocumentQueryLegacy(spec, schemaValidator, forceBsonOutput,
											  &state);

	bool readOnly = false;
	long maxTupleCount = 0;

	/* Reset before SPI execution so update_bson_document increments from zero */
	if (state.useDirectUpdate)
	{
		NumBsonDocumentsUpdated = 0;
	}

	if (state.preparedQueryKey != 0)
	{
		SPIPlanPtr plan = state.isLocalShardQuery ?
						  GetSPIQueryPlanWithLocalShard(collection->collectionId,
														state.tableName,
														state.preparedQueryKey,
														state.updateQuery.data,
														state.argTypes,
														state.argCount)
						  : GetSPIQueryPlan(collection->collectionId,
											state.preparedQueryKey,
											state.updateQuery.data, state.argTypes,
											state.argCount);

		if (collection->shardKey != NULL && EnableCommutativeUpdateMany)
		{
			/*
			 * In distributed scenarios, enable commutative writes to improve
			 * updateMany performance. The GUC is scoped to just this query
			 * execution to avoid leaking into subsequent operations (e.g., deletes)
			 * in the same transaction.
			 */
			RunMultiValueQueryWithCommutativeWrites(state.updateQuery.data, plan,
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
	}
	else
	{
		SPI_execute_with_args(state.updateQuery.data, state.argCount, state.argTypes,
							  state.argValues, state.argNulls,
							  readOnly, maxTupleCount);
	}

	if (state.useDirectUpdate)
	{
		/*
		 * Direct UPDATE path (no RETURNING): SPI_processed gives matched
		 * count, NumBsonDocumentsUpdated (incremented in update_bson_document
		 * for each actual modification) gives the modified count.
		 */
		result.matchedDocs = SPI_processed;
		result.rowsUpdated = NumBsonDocumentsUpdated;
	}
	else if (SPI_processed > 0)
	{
		bool isNull = false;

		int columnNumber = 1;

		/* matched_docs */
		Datum matchedDocsDatum = SPI_getbinval(SPI_tuptable->vals[0],
											   SPI_tuptable->tupdesc,
											   columnNumber, &isNull);

		Assert(!isNull);

		result.matchedDocs = DatumGetUInt64(matchedDocsDatum);

		columnNumber = 2;

		/* updated_rows */
		Datum updatedRowsDatum = SPI_getbinval(SPI_tuptable->vals[0],
											   SPI_tuptable->tupdesc,
											   columnNumber, &isNull);

		result.rowsUpdated = isNull ? 0 : DatumGetUInt64(updatedRowsDatum);
	}

	return result;
}


/*
 * ExecuteUpdateOne is the top-level function for updates with multi:false. It internally
 * calls ApiInternalSchemaName.update_one(..) to perform an update or delete of a single
 * row on a specific shard. If update_one returns a reinsert flag, which indicates
 * a change of shard_key_value, it additionally reinserts the document.
 */
void
ExecuteUpdateOne(MongoCollection *collection, UpdateOneParams *updateOneParams,
				 int64 shardKeyHash, text *transactionId, UpdateOneResult *result,
				 bool forceInlineWrites, ExprEvalState *stateForSchemaValidation)
{
	DispatchUpdateOne(collection, updateOneParams, shardKeyHash, transactionId, result,
					  forceInlineWrites, stateForSchemaValidation);

	/* check for shard key value changes */
	if (result->reinsertDocument)
	{
		/* compute new shard key hash */
		int64 newShardKeyHash =
			ComputeShardKeyHashForDocument(collection->shardKey, collection->collectionId,
										   result->reinsertDocument);

		/* extract object ID */
		pgbson *objectId = PgbsonGetDocumentId(result->reinsertDocument);

		/* If we have to reinsert the document in a different shard */
		bool queryHasNonIdFilters = false;
		bool isIdFilterCollationAwareIgnore = false;
		pgbson *objectIdFilter = GetObjectIdFilterFromQueryDocumentValue(
			updateOneParams->query, &queryHasNonIdFilters,
			&isIdFilterCollationAwareIgnore);
		bool hasOnlyObjectIdFilter = objectIdFilter != NULL && !queryHasNonIdFilters;

		DoInsertForUpdate(collection, newShardKeyHash, objectId, result->reinsertDocument,
						  hasOnlyObjectIdFilter, updateOneParams->update);
	}
}


static void
DispatchUpdateOne(MongoCollection *collection, UpdateOneParams *updateOneParams,
				  int64 shardKeyHash, text *transactionId, UpdateOneResult *result,
				  bool forceInlineWrites, ExprEvalState *stateForSchemaValidation)
{
	/* If we can simply execute the update here, don't bother trying to spin up an SPI runtime
	 * to dispatch it again.
	 * In the scenarios where we can thunk directly to the table since the table (shard) is on the same
	 * node as the query coordinator, call the functions directly here.
	 */
	if (forceInlineWrites || DefaultInlineWriteOperations ||
		collection->shardTableName[0] != '\0')
	{
		if (transactionId != NULL)
		{
			ExecuteRetryableLocalUpdateOne(collection, shardKeyHash,
										   transactionId, updateOneParams,
										   result, stateForSchemaValidation);
		}
		else
		{
			ExecuteLocalUpdateOne(collection, updateOneParams,
								  shardKeyHash, result, stateForSchemaValidation);
		}
	}
	else
	{
		/* Otherwise, call the worker via worker update one */
		/* pass down bypassDocumentValidation to updateOne*/
		updateOneParams->bypassDocumentValidation = !EnableSchemaValidation ||
													stateForSchemaValidation == NULL;
		ExecuteWorkerUpdateOne(collection, updateOneParams, shardKeyHash,
							   transactionId, result);
	}
}


static Datum
CallUpdateWorker(MongoCollection *collection, pgbson *serializedSpec,
				 pgbsonsequence *updateDocs, int64 shardKeyHash, text *transactionId)
{
	int argCount = 6;
	Datum argValues[6];

	/* whitespace means not null, n means null */
	char argNulls[6] = { ' ', ' ', ' ', ' ', 'n', 'n' };
	Oid argTypes[6] = { INT8OID, INT8OID, REGCLASSOID, BYTEAOID, BYTEAOID, TEXTOID };

	argValues[0] = UInt64GetDatum(collection->collectionId);

	/* p_shard_key_value */
	argValues[1] = Int64GetDatum(shardKeyHash);

	/* p_shard_oid: We set this to InvalidOid here. The planner hook on the worker node will set this to
	 * non-InvalidOid before the actual function is executed.
	 */
	argValues[2] = ObjectIdGetDatum(InvalidOid);
	argValues[3] = PointerGetDatum(serializedSpec);

	if (updateDocs != NULL)
	{
		argValues[4] = PointerGetDatum(updateDocs);
		argNulls[4] = ' ';
	}

	if (transactionId != NULL)
	{
		argValues[5] = PointerGetDatum(transactionId);
		argNulls[5] = ' ';
	}

	bool readOnly = false;

	Datum resultDatum[1] = { 0 };
	bool isNulls[1] = { false };
	int numResults = 1;

	/*
	 * Build the common update_worker dispatch, then append the shard_key_value
	 * filter that differs by mode. With plan caching enabled we bind it as a
	 * parameter ($2) so the query text is constant per collection and a prepared
	 * plan can be reused across the batch; otherwise we inline it as a literal so
	 * the one-shot dispatch is router-pruned at plan time.
	 */
	StringInfoData updateQuery;
	initStringInfo(&updateQuery);
	appendStringInfo(&updateQuery,
					 " SELECT %s.update_worker($1, $2, $3, $4::%s.bson, $5::%s.bsonsequence, $6) FROM %s.documents_"
					 UINT64_FORMAT,
					 DocumentDBApiInternalSchemaName, CoreSchemaNameV2, CoreSchemaNameV2,
					 ApiDataSchemaName, collection->collectionId);


	/*
	 * forceDelegation assumes nested distribution. Reuse the parameterized dispatch
	 * plan when caching is enabled; otherwise inline the shard key for per-operation
	 * router pruning.
	 */
	if (EnableUpdateWorkerPlanCache)
	{
		appendStringInfoString(&updateQuery, " WHERE shard_key_value = $2");
		if (SPI_connect() != SPI_OK_CONNECT)
		{
			ereport(ERROR, (errmsg("could not connect to SPI manager")));
		}

		int gucLevel = NewGUCNestLevel();
		AllowNestedDistributionInCurrentTransaction();

		SPIPlanPtr plan = GetSPIQueryPlan(collection->collectionId,
										  QUERY_CALL_UPDATE_WORKER,
										  updateQuery.data, argTypes, argCount);

		ereport(DEBUG1, (errmsg("executing \"%s\" via cached SPI plan",
								updateQuery.data)));

		long maxTupleCount = 1;
		if (SPI_execute_plan(plan, argValues, argNulls, readOnly, maxTupleCount) !=
			SPI_OK_SELECT)
		{
			ereport(ERROR, (errmsg("could not run SPI plan")));
		}

		isNulls[0] = true;
		if (SPI_processed > 0 && SPI_tuptable != NULL)
		{
			int columnNumber = 1;
			resultDatum[0] = SPI_getbinval(SPI_tuptable->vals[0],
										   SPI_tuptable->tupdesc, columnNumber,
										   &isNulls[0]);
			if (!isNulls[0])
			{
				/* Preserve the BSON response after SPI_finish frees its context. */
				bool typeByValue = false;
				int typeLength = -1;
				resultDatum[0] = SPI_datumTransfer(resultDatum[0], typeByValue,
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
		appendStringInfo(&updateQuery, " WHERE shard_key_value = %ld", shardKeyHash);
		RunMultiValueQueryWithNestedDistribution(updateQuery.data, argCount, argTypes,
												 argValues, argNulls, readOnly,
												 SPI_OK_SELECT, resultDatum, isNulls,
												 numResults);
	}

	if (isNulls[0])
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("update_worker should not return null")));
	}

	return resultDatum[0];
}


static void
ExecuteWorkerUpdateOne(MongoCollection *collection,
					   UpdateOneParams *updateOneParams,
					   int64 shardKeyHash, text *transactionId,
					   UpdateOneResult *result)
{
	/* initialize result */
	memset(result, 0, sizeof(UpdateOneResult));

	pgbson *workerParams = SerializeUpdateOneParams(updateOneParams,
													collection->shardKey);
	Datum resultDatum = CallUpdateWorker(collection, workerParams, NULL,
										 shardKeyHash, transactionId);

	pfree(workerParams);
	pgbson *resultPgbson = DatumGetPgBson(resultDatum);
	DeserializeUpdateOneResult(resultPgbson, result);
}


static void
ExecuteRetryableLocalUpdateOne(MongoCollection *collection, int64 shardKeyHash,
							   text *transactionId, UpdateOneParams *updateOneParams,
							   UpdateOneResult *result,
							   ExprEvalState *stateForSchemaValidation)
{
	RetryableWriteResult writeResult;

	/* if a retry record exists, delete it since only a single retry is allowed */
	if (DeleteRetryRecord(collection->collectionId, shardKeyHash, transactionId,
						  &writeResult))
	{
		/* get rows affected from the retry record */
		result->isRowUpdated = writeResult.rowsAffected;

		/* even if we reinserted the first time, there is no need to do more work */
		result->reinsertDocument = NULL;

		/* this is a retry */
		result->isRetry = true;

		result->resultDocument = writeResult.resultDocument;

		/* return the _id generated in the first try */
		result->upsertedObjectId = writeResult.objectId;
	}
	else
	{
		/* no retry record exists, update the row and get the object ID */
		ExecuteLocalUpdateOne(collection, updateOneParams, shardKeyHash,
							  result, stateForSchemaValidation);

		pgbson *objectId = NULL;

		/* we only care about object ID in case of upsert */
		if (updateOneParams->isUpsert)
		{
			objectId = result->upsertedObjectId;
		}

		/*
		 * Remember that we performed a retryable write with the given
		 * transaction ID.
		 */
		InsertRetryRecord(collection->collectionId, shardKeyHash, transactionId,
						  objectId, result->isRowUpdated, result->resultDocument);
	}
}


/*
 * command_update_one handles a single update on a shard.
 */
Datum
command_update_one(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errmsg("This function is deprecated and should not be called")));
}


/*
 * Worker function for the update on a remote shard.
 */
Datum
command_update_worker(PG_FUNCTION_ARGS)
{
	uint64 collectionId = PG_GETARG_INT64(0);
	int64 shardKeyHash = PG_GETARG_INT64(1);
	Oid shardOid = PG_GETARG_OID(2);

	pgbson *updateInternalSpec = PG_GETARG_MAYBE_NULL_PGBSON(3);
	pgbsonsequence *updateSequence = PG_GETARG_MAYBE_NULL_PGBSON_SEQUENCE(4);
	text *transactionId = PG_ARGISNULL(5) ? NULL : PG_GETARG_TEXT_P(5);

	if (shardOid == InvalidOid)
	{
		/* The planner is expected to replace this */
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("Explicit shardOid must be set - this is a server bug"),
						errdetail_log(
							"Explicit shardOid must be set - this is a server bug")));
	}

	if (updateSequence == NULL && updateInternalSpec == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"update spec or update documents argument must be not null.")));
	}

	ThrowIfServerOrTransactionReadOnly();

	WorkerUpdateParam params;
	memset(&params, 0, sizeof(WorkerUpdateParam));
	DeserializeUpdateWorkerSpec(updateInternalSpec, &params);

	AllowNestedDistributionInCurrentTransaction();

	MongoCollection *mongoCollection = GetMongoCollectionByColId(collectionId, NoLock);

	if (mongoCollection == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Collection not found for collectionId %lu on command_update_worker. This could be a metadata sync issue",
							collectionId),
						errdetail_log(
							"Collection not found for collectionId %lu on command_update_worker. This could be a metadata sync issue.",
							collectionId)));
	}

	UpdateMongoCollectionUsingIds(mongoCollection, collectionId, shardOid);

	if (params.shardKeyBson)
	{
		/* TODO : Do we really need it ? Need To validate in all update_worker paths and remove it */
		mongoCollection->shardKey = params.shardKeyBson;
	}

	/* Document validation occurs regardless of whether the validation action is set to error or warn.
	 * If validation fails and the action is error, an error is thrown; if the action is warn, a warning is logged.
	 * Since we do not need to log a warning in this context, we will avoid calling ValidateSchemaOnDocumentInsert when the validation action is set to warn.
	 * To reduce unnecessary overhead, we create evalState separately for updateOne and updateBatch.
	 */
	ExprEvalState *stateForSchemaValidation = NULL;

	if (CheckSchemaValidationEnabled(mongoCollection, params.bypassDocumentValidation))
	{
		stateForSchemaValidation = PrepareForSchemaValidation(
			mongoCollection->schemaValidator.validator,
			CurrentMemoryContext, mongoCollection->options.collationString);
	}

	if (params.isUpdateOne)
	{
		UpdateOneResult result;
		memset(&result, 0, sizeof(result));

		if (transactionId != NULL)
		{
			/* transaction ID specified, use retryable write path */
			ExecuteRetryableLocalUpdateOne(mongoCollection, shardKeyHash,
										   transactionId,
										   &params.param.updateOne, &result,
										   stateForSchemaValidation);
		}
		else
		{
			/* no transaction ID specified, do regular update */
			ExecuteLocalUpdateOne(mongoCollection, &params.param.updateOne,
								  shardKeyHash, &result, stateForSchemaValidation);
		}

		pgbson *serializedResult = SerializeUpdateOneResult(&result);

		if (EnableSchemaValidation && stateForSchemaValidation != NULL)
		{
			FreeExprEvalState(stateForSchemaValidation, CurrentMemoryContext);
		}

		PG_RETURN_POINTER(serializedResult);
	}

	if (params.isUpdateMany)
	{
		/*
		 * The shared update-all boundary chooses native or legacy execution.
		 * Schema validation is excluded by the coordinator's worker-pushdown gate.
		 */
		bool hasOnlyObjectIdFilter = false;
		bool hasShardKeyValueFilter = false;
		UpdateAllMatchingDocsResult updateResult = UpdateAllMatchingDocuments(
			mongoCollection, &params.param.updateOne, hasShardKeyValueFilter,
			shardKeyHash, NULL, &hasOnlyObjectIdFilter);

		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		PgbsonWriterAppendInt64(&writer, "m", 1, (int64_t) updateResult.matchedDocs);
		PgbsonWriterAppendInt64(&writer, "d", 1, (int64_t) updateResult.rowsUpdated);
		PG_RETURN_POINTER(PgbsonWriterGetPgbson(&writer));
	}

	/* we have a batch unsharded update. */
	bool hasUpsertIgnore = false;
	bool allowInternalFields = true;
	List *updates = NIL;
	if (updateSequence != NULL)
	{
		updates = BuildUpdateSpecListFromSequence(updateSequence, &hasUpsertIgnore,
												  params.variableSpec,
												  allowInternalFields);
	}
	else
	{
		bson_iter_t arrayIter;
		BsonValueInitIterator(&params.param.updateBatch, &arrayIter);
		updates = BuildUpdateSpecList(&arrayIter, &hasUpsertIgnore, params.variableSpec,
									  allowInternalFields);
	}

	pgbson *result = ProcessUnshardedUpdateBatchWorker(mongoCollection,
													   updates,
													   params.isOrdered,
													   shardKeyHash,
													   transactionId,
													   params.callerHandlesError,
													   stateForSchemaValidation);

	if (EnableSchemaValidation && stateForSchemaValidation != NULL)
	{
		FreeExprEvalState(stateForSchemaValidation, CurrentMemoryContext);
	}

	PG_RETURN_POINTER(result);
}


/*
 * This process an unsharded batch update on the worker itself. It constructs the mongo collection metadata based on the collection id
 * and iterates the list of update specs, applies them and serializes and returns the batch update result to send back to the coordinator.
 */
static pgbson *
ProcessUnshardedUpdateBatchWorker(MongoCollection *collection, List *updates,
								  bool isOrdered, int64 shardKeyHash,
								  text *transactionId,
								  bool callerHandlesError,
								  ExprEvalState *stateForSchemaValidation)
{
	int updateCount = list_length(updates);
	if (updateCount == 0 || updateCount > MaxWriteBatchSize)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INVALIDLENGTH),
						errmsg("Batch sizes should always fall between 1 and %d. "
							   "Got %d operations.", MaxWriteBatchSize, updateCount),
						errdetail_log("Batch sizes should always fall between 1 and %d. "
									  "Got %d operations.", MaxWriteBatchSize,
									  updateCount)));
	}

	/* we're unsharded and at the worker so we can force inlining the writes when processing the batch. */
	bool forceInlineWrites = true;

	BatchUpdateResult batchUpdateResult;
	memset(&batchUpdateResult, 0, sizeof(BatchUpdateResult));
	batchUpdateResult.resultMemoryContext = CurrentMemoryContext;

	if (callerHandlesError && updateCount == 1 && transactionId == NULL)
	{
		/*
		 * The caller sent a single update and rolls back and reports the failure
		 * itself, so there is nothing left to resume here after an error. Run the
		 * update directly and let any error propagate rather than paying for a
		 * sub-transaction that would only be rolled back.
		 *
		 * This deliberately does not reuse the WriteMode_Txn_Proc path of
		 * ProcessBatchUpdateCore. That path aborts and restarts the current
		 * transaction, which is only valid on the coordinator where the
		 * transaction is the top level one for the command.
		 */
		batchUpdateResult.ok = 1;

		UpdateResult updateResult;
		memset(&updateResult, 0, sizeof(updateResult));

		int updateIndex = 0;
		ProcessUpdate(collection, linitial(updates), transactionId, &updateResult,
					  forceInlineWrites, stateForSchemaValidation);
		UpdateResultInBatch(&batchUpdateResult, &updateResult,
							batchUpdateResult.resultMemoryContext, updateIndex);

		return SerializeBatchUpdateResult(&batchUpdateResult);
	}

	/* In the worker we're always transactional */
	ProcessBatchUpdateCore(collection, updates, transactionId, &batchUpdateResult,
						   isOrdered, forceInlineWrites, stateForSchemaValidation,
						   WriteMode_Txn_Func);

	return SerializeBatchUpdateResult(&batchUpdateResult);
}


/* Serializes the update spec if any and if it is ordered or not as a pgbson to send to the worker. */
static pgbson *
SerializeUnshardedUpdateParams(const bson_value_t *updateSpec, bool isOrdered,
							   bool bypassDocumentValidation,
							   bool callerHandlesError,
							   const bson_value_t *variableSpec)
{
	if (updateSpec != NULL && updateSpec->value_type != BSON_TYPE_ARRAY)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_LOCATION40414),
						errmsg("Required field 'update.updates' is missing")));
	}

	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	pgbson_writer innerWriter;
	PgbsonWriterInit(&innerWriter);

	PgbsonWriterStartDocument(&writer, "updateUnsharded", -1, &innerWriter);

	if (updateSpec != NULL)
	{
		PgbsonWriterAppendValue(&innerWriter, "specs", -1, updateSpec);
	}

	PgbsonWriterAppendBool(&innerWriter, "isOrdered", -1, isOrdered);
	PgbsonWriterAppendBool(&innerWriter, "bypassDocumentValidation", -1,
						   bypassDocumentValidation);

	/*
	 * Only emitted when set so that the spec stays byte identical to the
	 * previous shape otherwise. Older workers reject unknown fields.
	 */
	if (callerHandlesError)
	{
		PgbsonWriterAppendBool(&innerWriter, "callerHandlesError", -1, true);
	}

	if (variableSpec != NULL &&
		variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&innerWriter, "variableSpec", -1, variableSpec);
	}

	PgbsonWriterEndDocument(&writer, &innerWriter);

	return PgbsonWriterGetPgbson(&writer);
}


static void
WriteUpdateOneParamsAsUpdateSpec(UpdateOneParams *params, pgbson_writer *writer)
{
	if (params->query != NULL)
	{
		PgbsonWriterAppendValue(writer, "q", 1, params->query);
	}

	PgbsonWriterAppendValue(writer, "u", 1, params->update);

	PgbsonWriterAppendBool(writer, "upsert", -1, params->isUpsert != 0);

	if (params->sort != NULL)
	{
		PgbsonWriterAppendValue(writer, "sort", 4, params->sort);
	}

	if (params->arrayFilters != NULL)
	{
		PgbsonWriterAppendValue(writer, "arrayFilters", 12,
								params->arrayFilters);
	}

	if (params->hasExplicitCollation)
	{
		PgbsonWriterAppendUtf8(writer, "$_internalCollation", 19,
							   params->collationString);
	}
}


static pgbson *
SerializeUpdateBatchParams(int *nextUpdateIndex, List *updates,
						   bool ordered, bool bypassDocumentValidation)
{
	pgbson_writer commandWriter;
	PgbsonWriterInit(&commandWriter);

	/* Make it just look like an updateUnsharded */
	pgbson_writer topLevelWriter;
	PgbsonWriterStartDocument(&commandWriter, "updateUnsharded", -1, &topLevelWriter);

	const bson_value_t *variableSpec = { 0 };
	pgbson_array_writer specsWriter;
	PgbsonWriterStartArray(&topLevelWriter, "specs", 5, &specsWriter);
	int batchInputCount = 0;
	ListCell *updateCell;
	while (*nextUpdateIndex < list_length(updates) &&
		   batchInputCount < BatchWriteSubTransactionCount)
	{
		CHECK_FOR_INTERRUPTS();

		updateCell = list_nth_cell(updates, *nextUpdateIndex);
		UpdateSpec *updateSpec = lfirst(updateCell);
		pgbson_writer specWriter;
		PgbsonArrayWriterStartDocument(&specsWriter, &specWriter);

		/* we will not serialize the variableSpec as part of the nested
		 * updateSpec, since the updateSpec does not have a variableSpec field.
		 * Instead, we will serialize it as part of the top level.
		 */
		if (variableSpec == NULL &&
			updateSpec->updateOneParams.variableSpec != NULL &&
			updateSpec->updateOneParams.variableSpec->value_type == BSON_TYPE_DOCUMENT)
		{
			variableSpec = updateSpec->updateOneParams.variableSpec;
		}

		/*
		 * $_internalCollation was added to the worker spec in version 1.2.
		 * Older workers reject this field.
		 */
		if (IsCollationValid(updateSpec->updateOneParams.collationString) &&
			!IsClusterVersionAtleast(DocDB_V1, 2, 0))
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COMMANDNOTSUPPORTED),
							errmsg(
								"BSON field 'update.updates.collation' is not supported "
								"for remote bulk updates")));
		}

		WriteUpdateOneParamsAsUpdateSpec(&updateSpec->updateOneParams, &specWriter);
		PgbsonWriterAppendBool(&specWriter, "multi", 5, updateSpec->isMulti);
		PgbsonArrayWriterEndDocument(&specsWriter, &specWriter);
		(*nextUpdateIndex)++;
		batchInputCount++;
	}

	PgbsonWriterEndArray(&topLevelWriter, &specsWriter);

	PgbsonWriterAppendBool(&topLevelWriter, "isOrdered", -1, ordered);
	PgbsonWriterAppendBool(&topLevelWriter, "bypassDocumentValidation", -1,
						   bypassDocumentValidation);

	if (variableSpec != NULL && variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&topLevelWriter, "variableSpec", -1, variableSpec);
	}

	PgbsonWriterEndDocument(&commandWriter, &topLevelWriter);
	return PgbsonWriterGetPgbson(&commandWriter);
}


/* Serializes the update one params and shardkey bson as a pgbson to send down to the worker. */
static pgbson *
SerializeUpdateOneParams(UpdateOneParams *params, pgbson *shardKeyBson)
{
	pgbson_writer commandWriter;
	PgbsonWriterInit(&commandWriter);

	pgbson_writer writer;
	PgbsonWriterStartDocument(&commandWriter, "updateOne", -1, &writer);

	if (params->query != NULL)
	{
		PgbsonWriterAppendValue(&writer, "query", -1, params->query);
	}

	if (shardKeyBson != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "shardKeyBson", -1, shardKeyBson);
	}

	/* Back-compat (to handle new coordinator, old worker)
	 * write it as a document that is { "": value }
	 * TODO: See if this can be elided in the future
	 */
	pgbson_writer valueWriter;
	PgbsonWriterStartDocument(&writer, "update", -1, &valueWriter);
	PgbsonWriterAppendValue(&valueWriter, "", 0, params->update);
	PgbsonWriterEndDocument(&writer, &valueWriter);

	PgbsonWriterAppendBool(&writer, "isUpsert", -1, params->isUpsert != 0);

	PgbsonWriterAppendBool(&writer, "bypassDocumentValidation", -1,
						   params->bypassDocumentValidation);

	if (params->sort != NULL)
	{
		PgbsonWriterAppendValue(&writer, "sort", 4, params->sort);
	}

	PgbsonWriterAppendInt32(&writer, "returnDocument", -1, (int) params->returnDocument);

	if (params->returnFields != NULL)
	{
		PgbsonWriterAppendValue(&writer, "returnFields", -1, params->returnFields);
	}

	if (params->arrayFilters != NULL)
	{
		/*
		 * back compat: To handle new coordinator old worker scenario, write it in the
		 * prior format of { "": value }
		 * TODO: See if this can be elided in the future
		 */
		PgbsonWriterStartDocument(&writer, "arrayFilters", -1, &valueWriter);
		PgbsonWriterAppendValue(&valueWriter, "", 0, params->arrayFilters);
		PgbsonWriterEndDocument(&writer, &valueWriter);
	}

	if (params->variableSpec != NULL &&
		params->variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&writer, "variableSpec", -1, params->variableSpec);
	}

	if (IsCollationValid(params->collationString))
	{
		PgbsonWriterAppendUtf8(&writer, "collation", 9,
							   params->collationString);
	}

	PgbsonWriterEndDocument(&commandWriter, &writer);
	return PgbsonWriterGetPgbson(&commandWriter);
}


/* Deserializes the unsharded update spec provided as a pgbson on the worker*/
static void
DeserializeUpdateUnshardedWorkerSpec(const bson_value_t *value, WorkerUpdateParam *params)
{
	bson_iter_t iter;
	BsonValueInitIterator(value, &iter);
	while (bson_iter_next(&iter))
	{
		const char *key = bson_iter_key(&iter);
		if (strcmp(key, "specs") == 0)
		{
			if (!BSON_ITER_HOLDS_ARRAY(&iter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																				"Update worker expects updateUnsharded.specs to be an array."))));
			}

			params->param.updateBatch = *bson_iter_value(&iter);
		}
		else if (strcmp(key, "isOrdered") == 0)
		{
			if (!BSON_ITER_HOLDS_BOOL(&iter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																				"Update worker expects updateUnsharded.isOrdered to be a bool."))));
			}

			params->isOrdered = BsonValueAsBool(bson_iter_value(&iter));
		}
		else if (strcmp(key, "bypassDocumentValidation") == 0)
		{
			if (!EnableBypassDocumentValidation)
			{
				continue;
			}

			if (!BSON_ITER_HOLDS_BOOL(&iter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																				"Update worker expects updateUnsharded.bypassDocumentValidation to be a bool."))));
			}

			params->bypassDocumentValidation = BsonValueAsBool(bson_iter_value(&iter));
		}
		else if (strcmp(key, "callerHandlesError") == 0)
		{
			if (!BSON_ITER_HOLDS_BOOL(&iter))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																				"Update worker expects updateUnsharded.callerHandlesError to be a bool."))));
			}

			params->callerHandlesError = BsonValueAsBool(bson_iter_value(&iter));
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			params->variableSpec = CreateBsonValueCopy(bson_iter_value(&iter));
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																			"Unknown field to update worker for updateUnsharded document, '%s'.",
																			key),
																		errdetail_log(
																			"Unknown field to update worker for updateUnsharded document, '%s'.",
																			key))));
		}
	}
}


/* Deserializes the pgbson representing the update worker spec. It can have the following shapes:
 *  {"updateUnsharded": {specs: [{updateSpec1}, ...], isOrdered: bool, ...}}
 *
 *  for sharded updateOne:
 *  {"updateOne": {updateOneParams} }
 *
 *  for sharded updateMany (pushed to workers):
 *  {"updateMany": {query: ..., update: ..., arrayFilters: ..., ...}}
 */
static void
DeserializeUpdateWorkerSpec(pgbson *updateInternalSpec,
							WorkerUpdateParam *params)
{
	pgbsonelement singleElement;
	bson_iter_t internalIter;

	params->shardKeyBson = NULL;
	params->isUpdateOne = false;
	params->isUpdateMany = false;
	params->bypassDocumentValidation = false;
	params->callerHandlesError = false;

	/* The top level is a pgbsonelement describing a type of update
	 * Right now the only supported mode is single doc update (updateOne)
	 */
	PgbsonToSinglePgbsonElement(updateInternalSpec, &singleElement);

	if (strcmp(singleElement.path, "updateUnsharded") == 0 &&
		singleElement.bsonValue.value_type == BSON_TYPE_DOCUMENT)
	{
		DeserializeUpdateUnshardedWorkerSpec(&singleElement.bsonValue, params);
		return;
	}
	else if (strcmp(singleElement.path, "updateMany") == 0 &&
			 singleElement.bsonValue.value_type == BSON_TYPE_DOCUMENT)
	{
		DeserializeUpdateManyWorkerSpec(&singleElement.bsonValue, params);
		return;
	}
	else if (strcmp(singleElement.path, "updateOne") != 0 ||
			 singleElement.bsonValue.value_type != BSON_TYPE_DOCUMENT)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR), (errmsg(
																		"Update worker only supports updateOne, updateMany, or updateUnsharded as a document"))));
	}

	params->isUpdateOne = true;
	UpdateOneParams *updateOneParams = &params->param.updateOne;
	BsonValueInitIterator(&singleElement.bsonValue, &internalIter);
	while (bson_iter_next(&internalIter))
	{
		const char *key = bson_iter_key(&internalIter);
		if (strcmp(key, "shardKeyBson") == 0)
		{
			params->shardKeyBson = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																	   &internalIter));
		}
		else if (strcmp(key, "isUpsert") == 0)
		{
			updateOneParams->isUpsert = bson_iter_bool(&internalIter);
		}
		else if (strcmp(key, "arrayFilters") == 0)
		{
			/* From a compat perspective, this is serialized as { "": value } */
			pgbsonelement arrayFilterElement;
			const bson_value_t *itervalue = bson_iter_value(&internalIter);
			BsonValueToPgbsonElement(itervalue, &arrayFilterElement);
			updateOneParams->arrayFilters = CreateBsonValueCopy(
				&arrayFilterElement.bsonValue);
		}
		else if (strcmp(key, "query") == 0)
		{
			updateOneParams->query = CreateBsonValueCopy(bson_iter_value(
															 &internalIter));
		}
		else if (strcmp(key, "sort") == 0)
		{
			updateOneParams->sort = CreateBsonValueCopy(bson_iter_value(
															&internalIter));
		}
		else if (strcmp(key, "update") == 0)
		{
			pgbsonelement updateElement;
			const bson_value_t *itervalue = bson_iter_value(&internalIter);
			BsonValueToPgbsonElement(itervalue, &updateElement);
			updateOneParams->update = CreateBsonValueCopy(
				&updateElement.bsonValue);
		}
		else if (strcmp(key, "returnFields") == 0)
		{
			updateOneParams->returnFields = CreateBsonValueCopy(
				bson_iter_value(&internalIter));
		}
		else if (strcmp(key, "returnDocument") == 0)
		{
			updateOneParams->returnDocument =
				(UpdateReturnValue) bson_iter_int32(&internalIter);
		}
		else if (strcmp(key, "bypassDocumentValidation") == 0)
		{
			params->bypassDocumentValidation = bson_iter_bool(&internalIter);
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			updateOneParams->variableSpec = CreateBsonValueCopy(bson_iter_value(
																	&internalIter));
		}
		else if (strcmp(key, "collation") == 0)
		{
			const char *collationString = bson_iter_utf8(&internalIter, NULL);
			updateOneParams->hasExplicitCollation = true;
			strlcpy(updateOneParams->collationString, collationString,
					sizeof(updateOneParams->collationString));
		}
	}
}


static pgbson *
SerializeUpdateOneResult(UpdateOneResult *result)
{
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	PgbsonWriterAppendBool(&writer, "isRowUpdated", -1, result->isRowUpdated);
	PgbsonWriterAppendBool(&writer, "updateSkipped", -1, result->updateSkipped);
	PgbsonWriterAppendBool(&writer, "isRetry", -1, result->isRetry);

	if (result->reinsertDocument != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "reinsertDocument", -1,
								   result->reinsertDocument);
	}

	if (result->resultDocument != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "resultDocument", -1, result->resultDocument);
	}

	if (result->upsertedObjectId != NULL)
	{
		PgbsonWriterAppendDocument(&writer, "upsertedObjectId", -1,
								   result->upsertedObjectId);
	}

	return PgbsonWriterGetPgbson(&writer);
}


/* Serializes the raw batch update result for the coordinator. */
static pgbson *
SerializeBatchUpdateResult(BatchUpdateResult *result)
{
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	bool isResponseReady;
	const bool convertToWireErrorCodes = false;
	pgbson *response = BuildResponseMessage(result, &isResponseReady,
											convertToWireErrorCodes);
	PgbsonWriterAppendDocument(&writer, "response", -1, response);
	PgbsonWriterAppendBool(&writer, "ok", -1, result->writeErrors == NIL);

	return PgbsonWriterGetPgbson(&writer);
}


static void
DeserializeUpdateOneResult(pgbson *resultBson, UpdateOneResult *result)
{
	bson_iter_t updateIter;
	PgbsonInitIterator(resultBson, &updateIter);

	while (bson_iter_next(&updateIter))
	{
		const char *key = bson_iter_key(&updateIter);
		if (strcmp(key, "isRowUpdated") == 0)
		{
			result->isRowUpdated = bson_iter_bool(&updateIter);
		}
		else if (strcmp(key, "updateSkipped") == 0)
		{
			result->updateSkipped = bson_iter_bool(&updateIter);
		}
		else if (strcmp(key, "isRetry") == 0)
		{
			result->isRetry = bson_iter_bool(&updateIter);
		}
		else if (strcmp(key, "reinsertDocument") == 0)
		{
			result->reinsertDocument = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																		   &updateIter));
		}
		else if (strcmp(key, "resultDocument") == 0)
		{
			result->resultDocument = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																		 &updateIter));
		}
		else if (strcmp(key, "upsertedObjectId") == 0)
		{
			result->upsertedObjectId = PgbsonInitFromDocumentBsonValue(bson_iter_value(
																		   &updateIter));
		}
	}
}


static void
DeserializeWriterErrorsResult(bson_iter_t *responseIter, int updateIndex,
							  BatchUpdateResult *result)
{
	bson_iter_t writerErrorsIter;
	if (!bson_iter_recurse(responseIter, &writerErrorsIter))
	{
		ereport(ERROR, (errmsg("Could not recurse into the update writeErrors")));
	}

	/* It's an array of errors */
	while (bson_iter_next(&writerErrorsIter))
	{
		bson_iter_t singleError;
		if (!bson_iter_recurse(&writerErrorsIter, &singleError))
		{
			ereport(ERROR, (errmsg("Could not recurse into the update writeErrors")));
		}

		int32_t index = -1;
		int32_t code = -1;
		const char *errMsg = NULL;
		while (bson_iter_next(&singleError))
		{
			const char *key = bson_iter_key(&singleError);
			if (strcmp(key, "index") == 0)
			{
				index = (int32_t) bson_iter_as_int64(&singleError);
			}
			else if (strcmp(key, "code") == 0)
			{
				code = (int32_t) bson_iter_as_int64(&singleError);
			}
			else if (strcmp(key, "errmsg") == 0)
			{
				errMsg = bson_iter_utf8(&singleError, NULL);
			}
			else
			{
				ereport(ERROR, (errmsg("Unknown worker writeErrors field %s", key)));
			}
		}

		if (index < 0 || code < 0 || errMsg == NULL)
		{
			ereport(ERROR, (errmsg("Worker error should have index, code and errorMsg")));
		}

		MemoryContext oldContext = MemoryContextSwitchTo(result->resultMemoryContext);
		WriteError *error = palloc(sizeof(WriteError));
		error->code = code;
		error->index = index + updateIndex;
		error->errmsg = pstrdup(errMsg);
		result->writeErrors = lappend(result->writeErrors, error);
		MemoryContextSwitchTo(oldContext);
	}
}


static void
DeserializeUpsertedResult(bson_iter_t *responseIter, int updateIndex,
						  BatchUpdateResult *result)
{
	bson_iter_t writerErrorsIter;
	if (!bson_iter_recurse(responseIter, &writerErrorsIter))
	{
		ereport(ERROR, (errmsg("Could not recurse into the update upserted documents")));
	}

	/* It's an array of upserts */
	while (bson_iter_next(&writerErrorsIter))
	{
		bson_iter_t singleUpsert;
		if (!bson_iter_recurse(&writerErrorsIter, &singleUpsert))
		{
			ereport(ERROR, (errmsg("Could not recurse into the update upsert entity")));
		}

		int32_t index = -1;
		bson_value_t upsertId = { 0 };
		while (bson_iter_next(&singleUpsert))
		{
			const char *key = bson_iter_key(&singleUpsert);
			if (strcmp(key, "index") == 0)
			{
				index = (int32_t) bson_iter_as_int64(&singleUpsert);
			}
			else if (strcmp(key, "_id") == 0)
			{
				upsertId = *bson_iter_value(&singleUpsert);
			}
			else
			{
				ereport(ERROR, (errmsg("Unknown worker upserted field %s", key)));
			}
		}

		if (index < 0 || upsertId.value_type == BSON_TYPE_EOD)
		{
			ereport(ERROR, (errmsg("upserted should have index, and id")));
		}

		MemoryContext oldContext = MemoryContextSwitchTo(result->resultMemoryContext);
		UpsertResult *error = palloc(sizeof(UpsertResult));
		error->index = index + updateIndex;
		error->objectId = BsonValueToDocumentPgbson(&upsertId);
		result->upserted = lappend(result->upserted, error);
		MemoryContextSwitchTo(oldContext);
	}
}


static void
UpdateBatchResultFromWorkerResult(BatchUpdateResult *result, int32_t updateIndex,
								  pgbson *resultBson)
{
	bson_iter_t bulkWorkerUpdateResult;
	PgbsonInitIterator(resultBson, &bulkWorkerUpdateResult);

	while (bson_iter_next(&bulkWorkerUpdateResult))
	{
		if (strcmp(bson_iter_key(&bulkWorkerUpdateResult), "response") == 0)
		{
			/* parse the actual response */
			bson_iter_t responseIter;
			if (!bson_iter_recurse(&bulkWorkerUpdateResult, &responseIter))
			{
				ereport(ERROR, (errmsg("Could not recurse into the update response")));
			}

			while (bson_iter_next(&responseIter))
			{
				const char *key = bson_iter_key(&responseIter);
				if (strcmp(key, "ok") == 0)
				{
					result->ok = bson_iter_double(&responseIter);
				}
				else if (strcmp(key, "nModified") == 0)
				{
					result->rowsModified += bson_iter_as_int64(&responseIter);
				}
				else if (strcmp(key, "n") == 0)
				{
					result->rowsMatched += bson_iter_as_int64(&responseIter);
				}
				else if (strcmp(key, "writeErrors") == 0)
				{
					DeserializeWriterErrorsResult(&responseIter, updateIndex, result);
				}
				else if (strcmp(key, "upserted") == 0)
				{
					DeserializeUpsertedResult(&responseIter, updateIndex, result);
				}
			}
		}
	}
}


/*
 * ExecuteLocalUpdateOne updates a single document with a specific shard key value filter.
 * Returns whether a document was updated and if so sets the updatedDocument and
 * whether reinsertion will be required (due to shard key value change).
 */
static void
ExecuteLocalUpdateOne(MongoCollection *collection, UpdateOneParams *updateOneParams,
					  int64 shardKeyHash, UpdateOneResult *result,
					  ExprEvalState *stateForSchemaValidation)
{
	/* initialize result */
	memset(result, 0, sizeof(UpdateOneResult));

	UpdateCandidate updateCandidate = { 0 };

	bool getExistingDoc = updateOneParams->returnDocument != UPDATE_RETURNS_NONE ||
						  updateOneParams->returnFields != NULL ||
						  NeedExistingDocForValidation(stateForSchemaValidation,
													   collection);
	bool hasOnlyObjectIdFilter = false;
	bool foundDocument = SelectUpdateCandidate(collection,
											   shardKeyHash,
											   updateOneParams,
											   &updateCandidate,
											   getExistingDoc,
											   &hasOnlyObjectIdFilter);

	if (!foundDocument)
	{
		/* no documents matched the query */

		if (updateOneParams->isUpsert)
		{
			pgbson *emptyDocument = PgbsonInitEmpty();

			/*
			 * Perform regular bson update document because this is an upsert case without
			 * update change tracking
			 */
			pgbson *newDoc = BsonUpdateDocument(emptyDocument, updateOneParams->update,
												updateOneParams->query,
												updateOneParams->arrayFilters,
												updateOneParams->variableSpec,
												updateOneParams->collationString);

			pgbson *objectId = PgbsonGetDocumentId(newDoc);

			int64 newShardKeyHash =
				ComputeShardKeyHashForDocument(collection->shardKey,
											   collection->collectionId, newDoc);

			if (EnableSchemaValidation && stateForSchemaValidation != NULL)
			{
				bson_value_t newDocValue = ConvertPgbsonToBsonValue(newDoc);
				ValidateSchemaOnDocumentInsert(stateForSchemaValidation, &newDocValue,
											   FAILED_VALIDATION_ERROR_MSG);
			}

			if (newShardKeyHash == shardKeyHash)
			{
				/* shard key unchanged, upsert now */
				DoInsertForUpdate(collection, newShardKeyHash, objectId, newDoc,
								  hasOnlyObjectIdFilter, updateOneParams->update);
				result->reinsertDocument = NULL;
			}
			else
			{
				/* shard key changed, reinsert via coordinator */
				result->reinsertDocument = newDoc;
			}

			if (updateOneParams->returnDocument == UPDATE_RETURNS_NEW)
			{
				result->resultDocument = newDoc;
			}

			result->upsertedObjectId = objectId;
		}
		else
		{
			/*
			 * Update becomes a noop if we couldn't match any documents and
			 * upsert is false, but we still need to report errors due to
			 * invalid update documents.
			 */
			ValidateUpdateDocument(updateOneParams->update,
								   updateOneParams->query,
								   updateOneParams->arrayFilters,
								   updateOneParams->variableSpec,
								   updateOneParams->collationString);
		}
	}
	else
	{
		/* if NULL no update was performed */
		if (updateCandidate.updatedDocument != (Datum) 0)
		{
			pgbson *updatedPgbson = DatumGetPgBson(updateCandidate.updatedDocument);
			int64 newShardKeyHash =
				ComputeShardKeyHashForDocument(collection->shardKey,
											   collection->collectionId,
											   updatedPgbson);

			if (EnableSchemaValidation && stateForSchemaValidation != NULL)
			{
				pgbson *sourceDocument = updateCandidate.originalDocument != (Datum) 0
										 ? DatumGetPgBson(
					updateCandidate.originalDocument)
										 : NULL;
				ValidateSchemaOnDocumentUpdate(
					collection->schemaValidator.validationLevel, stateForSchemaValidation,
					sourceDocument,
					updatedPgbson, FAILED_VALIDATION_ERROR_MSG);
			}

			if (newShardKeyHash == shardKeyHash)
			{
				/*
				 * Shard key is not affected by the update. Do an "in-place" update
				 * (in the same shard placement).
				 */
				result->isRowUpdated =
					UpdateDocumentByTID(collection->collectionId,
										collection->shardTableName,
										shardKeyHash, updateCandidate.tid,
										updatedPgbson);

				result->reinsertDocument = NULL;
			}
			else
			{
				/*
				 * Shard key is changed by the update. Delete the row and request
				 * reinsertion.
				 */
				result->isRowUpdated =
					DeleteDocumentByTID(collection->collectionId, shardKeyHash,
										updateCandidate.tid);

				result->reinsertDocument = updatedPgbson;
			}

			if (updateOneParams->returnDocument == UPDATE_RETURNS_NEW)
			{
				/* output of update_bson_document */
				result->resultDocument = updatedPgbson;
			}
			else if (updateOneParams->returnDocument == UPDATE_RETURNS_OLD)
			{
				/* input of update_bson_document */
				result->resultDocument = DatumGetPgBson(updateCandidate.originalDocument);
			}
		}
		else
		{
			/* No update was performed */
			result->reinsertDocument = NULL;
			result->updateSkipped = true;
			result->resultDocument = updateCandidate.originalDocument == (Datum) 0 ?
									 NULL :
									 DatumGetPgBson(updateCandidate.originalDocument);
		}
	}

	/* project result document if requested */
	if (updateOneParams->returnFields != NULL && result->resultDocument != NULL)
	{
		bool forceProjectId = false;
		bool allowInclusionExclusion = false;
		bson_iter_t projectIter;
		BsonValueInitIterator(updateOneParams->returnFields, &projectIter);

		const bson_value_t *variableSpec = updateOneParams->variableSpec;
		pgbson *variableSpecBson = variableSpec != NULL &&
								   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
								   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;

		pgbson *querySpecBson = updateOneParams->query != NULL &&
								updateOneParams->query->value_type == BSON_TYPE_DOCUMENT ?
								PgbsonInitFromDocumentBsonValue(
			updateOneParams->query) : NULL;

		const BsonProjectionQueryState *projectionState =
			GetProjectionStateForBsonProjectFind(&projectIter,
												 forceProjectId,
												 allowInclusionExclusion,
												 variableSpecBson,
												 querySpecBson,
												 updateOneParams->collationString);
		result->resultDocument = ProjectDocumentWithState(result->resultDocument,
														  projectionState);
	}
}


/*
 * SelectUpdateCandidate finds at most 1 document to update, locks the row,
 * writes the updated value of the document to updateCandidate (if no update happened it sets it to NULL),
 * and returns whether a document was found.
 */
static void
BuildSelectUpdateCandidateQuery(const UpdateQuerySpec *spec,
								UpdateQueryParserState *state)
{
	MongoCollection *collection = spec->collection;
	UpdateOneParams *updateOneParams = spec->updateParams;
	int64 shardKeyHash = spec->shardKeyHash;
	state->preparedQueryKey = QUERY_UPDATE_SELECT_UPDATE_CANDIDATE;

	List *sortFieldDocuments = updateOneParams->sort != NULL ?
							   BsonValueDocumentDecomposeFields(updateOneParams->sort) :
							   NIL;
	state->argCount = list_length(sortFieldDocuments);

	bool queryHasNonIdFilters = UpdateQueryHasFlag(spec,
												   UPDATE_QUERY_FLAG_HAS_NON_ID_FILTERS);
	bool isIdFilterCollationAware = UpdateQueryHasFlag(spec,
													   UPDATE_QUERY_FLAG_HAS_COLLATION_AWARE_ID_FILTER);
	pgbson *objectIdFilter = spec->objectIdFilter;

	int nextSqlArgIndex = 1;
	appendStringInfo(&state->updateQuery,
					 "SELECT ctid, object_id, document, tableoid FROM");

	if (collection->shardTableName[0] != '\0')
	{
		state->tableName = collection->shardTableName;
		appendStringInfo(&state->updateQuery, " %s.%s", ApiDataSchemaName,
						 collection->shardTableName);
	}
	else
	{
		appendStringInfo(&state->updateQuery, " %s.documents_" UINT64_FORMAT,
						 ApiDataSchemaName,
						 collection->collectionId);
	}

	appendStringInfo(&state->updateQuery, " WHERE ");

	const bson_value_t *variableSpec = updateOneParams->variableSpec;
	pgbson *variableSpecBson = NULL;
	if (queryHasNonIdFilters)
	{
		variableSpecBson = variableSpec != NULL &&
						   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
						   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;
	}

	bool applyVariableSpec = variableSpecBson != NULL;
	bool applyCollation = IsCollationApplicable(updateOneParams->collationString);
	bool useVariableSpecOrCollationArgs = applyVariableSpec || applyCollation;
	bool hasFilter = false;
	int collationArgIndex = -1;
	if (useVariableSpecOrCollationArgs)
	{
		state->preparedQueryKey =
			QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_NON_OBJECT_ID_LET_AND_COLLATION;
		appendStringInfo(&state->updateQuery,
						 " %s.bson_query_match(document, $1::%s.bson, $2::%s.bson, $3::text)",
						 DocumentDBApiInternalSchemaName, CoreSchemaName,
						 CoreSchemaName);

		hasFilter = true;
		state->argCount += 3;
		nextSqlArgIndex += 3;
		collationArgIndex = 3;
	}
	else if (queryHasNonIdFilters)
	{
		state->preparedQueryKey = QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_NON_OBJECT_ID;
		appendStringInfo(&state->updateQuery, " document OPERATOR(%s.@@) $1::%s",
						 ApiCatalogSchemaName, FullBsonTypeName);

		hasFilter = true;
		nextSqlArgIndex++;
		state->argCount++;
	}
	else
	{
		/* for only the query spec */
		nextSqlArgIndex++;
		state->argCount++;
	}

	int objectIdArgIndex = -1;
	int shardKeyArgIndex = -1;
	bool setShardKeyValueFilter = collection->shardTableName[0] == '\0' &&
								  !DefaultInlineWriteOperations;
	bool applyObjectIdFilter = objectIdFilter != NULL &&
							   !(applyCollation && isIdFilterCollationAware);
	if (applyObjectIdFilter)
	{
		state->preparedQueryKey = useVariableSpecOrCollationArgs ?
								  QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_BOTH_FILTER_LET_AND_COLLATION
								  :
								  queryHasNonIdFilters ?
								  QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_BOTH_FILTER :
								  QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_ONLY_OBJECT_ID;

		/* We need to add the shard_key_value filter here */
		int shardKeySqlArg = nextSqlArgIndex;
		shardKeyArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
		state->argCount++;
		int objectidSqlArg = nextSqlArgIndex;
		objectIdArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
		state->argCount++;

		appendStringInfo(&state->updateQuery,
						 "%s shard_key_value = $%d"
						 " AND object_id OPERATOR(%s.=) $%d::%s",
						 hasFilter ? " AND " : "", shardKeySqlArg,
						 CoreSchemaName,
						 objectidSqlArg, FullBsonTypeName);
		hasFilter = true;
	}
	else if (!queryHasNonIdFilters ||
			 collection->shardKey != NULL || setShardKeyValueFilter)
	{
		if (state->preparedQueryKey ==
			QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_NON_OBJECT_ID_LET_AND_COLLATION)
		{
			state->preparedQueryKey =
				QUERY_UPDATE_SELECT_UPDATE_CANDIDATE_NON_OBJECT_ID_LET_AND_COLLATION_WITH_SHARD_KEY;
		}

		/* query match handles adding shard_key_value filter in general so we add shard_key_value here only
		 * if needed
		 */
		appendStringInfo(&state->updateQuery, "%s shard_key_value = $%d",
						 hasFilter ? " AND " : "", nextSqlArgIndex);
		shardKeyArgIndex = nextSqlArgIndex - 1;
		nextSqlArgIndex++;
		state->argCount++;
		hasFilter = true;
	}

	/*
	 * The index only orders the sort when the query also carries the matching
	 * full scan qual, so emit one per sort field the way the sort stage does.
	 * The planner drops the qual when no index can serve it, leaving the sort
	 * to run at runtime. An object id equality filter matches at most one row,
	 * so ordering cannot help there.
	 */
	List *indexTermSortDocs = NIL;
	int fullScanArgBaseIndex = nextSqlArgIndex;
	int fullScanQualCount = 0;
	if (applyCollation)
	{
		ListCell *sortDocCell;
		foreach(sortDocCell, sortFieldDocuments)
		{
			pgbson *indexTermSortDoc = GetIndexTermOrderbySpec(lfirst(sortDocCell));
			indexTermSortDocs = lappend(indexTermSortDocs, indexTermSortDoc);

			if (indexTermSortDoc == NULL || applyObjectIdFilter)
			{
				continue;
			}

			appendStringInfo(&state->updateQuery,
							 "%s %s.bson_dollar_fullscan(document, $%d::%s.bson)",
							 hasFilter ? " AND" : "", DocumentDBApiInternalSchemaName,
							 nextSqlArgIndex, CoreSchemaName);
			hasFilter = true;
			nextSqlArgIndex++;
			state->argCount++;
			fullScanQualCount++;
		}
	}

	state->argTypes = palloc(sizeof(Oid) * state->argCount);
	state->argValues = palloc(sizeof(Datum) * state->argCount);
	state->argNulls = palloc(sizeof(char) * state->argCount);

	Oid bsonTypeId = BsonTypeId();
	pgbson *query = PgbsonInitFromDocumentBsonValue(updateOneParams->query);

	/* set query value*/
	state->argTypes[0] = bsonTypeId;
	state->argValues[0] = PointerGetDatum(query);
	state->argNulls[0] = ' ';

	/* set variableSpec and collationString, if applicable */
	if (useVariableSpecOrCollationArgs)
	{
		state->argTypes[1] = bsonTypeId;
		state->argValues[1] = applyVariableSpec ? PointerGetDatum(variableSpecBson) :
							  PointerGetDatum(PgbsonInitEmpty());
		state->argNulls[1] = ' ';

		state->argTypes[2] = TEXTOID;
		state->argValues[2] = CStringGetTextDatum(applyCollation ?
												  updateOneParams->collationString : "");
		state->argNulls[2] = ' ';
	}

	/* set id filter value */
	if (objectIdArgIndex != -1)
	{
		state->argTypes[objectIdArgIndex] = BYTEAOID;
		state->argValues[objectIdArgIndex] = PointerGetDatum(CastPgbsonToBytea(
																 objectIdFilter));
		state->argNulls[objectIdArgIndex] = ' ';
	}

	if (shardKeyArgIndex != -1)
	{
		/* set shard key value */
		state->argTypes[shardKeyArgIndex] = INT8OID;
		state->argValues[shardKeyArgIndex] = Int64GetDatum(shardKeyHash);
		state->argNulls[shardKeyArgIndex] = ' ';
	}

	/* set full scan values */
	if (fullScanQualCount > 0)
	{
		int fullScanArgNumber = fullScanArgBaseIndex;
		for (int i = 0; i < list_length(indexTermSortDocs); i++)
		{
			if (list_nth(indexTermSortDocs, i) == NULL)
			{
				continue;
			}

			pgbson *fullScanSpec = GetFullScanSortSpec(list_nth(sortFieldDocuments, i),
													   updateOneParams->collationString);
			state->argTypes[fullScanArgNumber - 1] = BYTEAOID;
			state->argValues[fullScanArgNumber - 1] =
				PointerGetDatum(CastPgbsonToBytea(fullScanSpec));
			state->argNulls[fullScanArgNumber - 1] = ' ';
			fullScanArgNumber++;
		}
	}

	/* set sort value */
	if (list_length(sortFieldDocuments) > 0)
	{
		state->preparedQueryKey = 0;
		appendStringInfoString(&state->updateQuery, " ORDER BY");

		int sortItemSqlArgBaseIndex = nextSqlArgIndex;
		for (int i = 0; i < list_length(sortFieldDocuments); i++)
		{
			int sqlArgNumber = i + sortItemSqlArgBaseIndex;
			pgbson *sortDoc = list_nth(sortFieldDocuments, i);
			bool isAscending = ValidateOrderbyExpressionAndGetIsAscending(sortDoc);
			if (applyCollation)
			{
				Assert(collationArgIndex > 0);

				pgbson *indexTermSortDoc = list_nth(indexTermSortDocs, i);
				if (indexTermSortDoc != NULL)
				{
					sortDoc = indexTermSortDoc;
					appendStringInfo(&state->updateQuery,
									 "%s %s.bson_orderby_index%s(document, $%d::%s.bson, $%d) %s",
									 i > 0 ? "," : "", ApiInternalSchemaNameV2,
									 isAscending ? "" : "_reverse",
									 sqlArgNumber, CoreSchemaNameV2,
									 collationArgIndex,
									 isAscending ? "ASC" : "DESC");
				}
				else
				{
					/* $meta has no index term, so it sorts at runtime. */
					appendStringInfo(&state->updateQuery,
									 "%s %s.bson_orderby(document, $%d::%s.bson, $%d) USING OPERATOR(%s.%s)",
									 i > 0 ? "," : "", ApiInternalSchemaNameV2,
									 sqlArgNumber, CoreSchemaNameV2,
									 collationArgIndex, ApiInternalSchemaNameV2,
									 isAscending ? "<<<" : ">>>");
				}
			}
			else
			{
				appendStringInfo(&state->updateQuery,
								 "%s %s.bson_orderby(document, $%d::%s) %s",
								 i > 0 ? "," : "", ApiCatalogSchemaName, sqlArgNumber,
								 FullBsonTypeName,
								 isAscending ? "ASC" : "DESC");
			}

			state->argTypes[sqlArgNumber - 1] = BYTEAOID;
			state->argValues[sqlArgNumber - 1] =
				PointerGetDatum(CastPgbsonToBytea(sortDoc));
			state->argNulls[sqlArgNumber - 1] = ' ';
		}
	}

	appendStringInfo(&state->updateQuery,
					 " LIMIT 1 FOR UPDATE");
}


/*
 * SelectUpdateCandidate finds at most 1 document to update, locks the row,
 * writes the updated value of the document to updateCandidate (if no update happened it sets it to NULL),
 * and returns whether a document was found.
 */
static bool
SelectUpdateCandidate(MongoCollection *collection, int64 shardKeyHash,
					  UpdateOneParams *updateOneParams, UpdateCandidate *updateCandidate,
					  bool getOriginalDocument, bool *hasOnlyObjectIdFilter)
{
	SPI_connect();

	UpdateQuerySpec spec = { 0 };
	bool hasShardKeyValueFilter = true;
	BuildUpdateQuerySpec(collection, updateOneParams, hasShardKeyValueFilter,
						 shardKeyHash, hasOnlyObjectIdFilter, &spec);

	bool foundDocument;

	/* Schema validation runs on the extracted candidate, independently of selection. */
	if (IsUpdateAstEnabled(*hasOnlyObjectIdFilter) &&
		UpdateQueryHasFlag(&spec, UPDATE_QUERY_FLAG_HAS_NON_ID_FILTERS))
	{
		foundDocument = SelectUpdateCandidateQueryAst(&spec);
	}
	else
	{
		UpdateQueryParserState state = { 0 };
		initStringInfo(&state.updateQuery);
		BuildSelectUpdateCandidateQuery(&spec, &state);
		bool readOnly = false;
		long maxTupleCount = 1;

		if (state.preparedQueryKey == 0)
		{
			SPI_execute_with_args(state.updateQuery.data, state.argCount, state.argTypes,
								  state.argValues, state.argNulls,
								  readOnly, maxTupleCount);
		}
		else
		{
			SPIPlanPtr plan = GetSPIQueryPlanWithLocalShard(collection->collectionId,
															collection->shardTableName,
															state.preparedQueryKey,
															state.updateQuery.data,
															state.argTypes,
															state.argCount);
			SPI_execute_plan(plan, state.argValues, state.argNulls, readOnly,
							 maxTupleCount);
		}
		Assert(SPI_processed <= 1);
		foundDocument = SPI_processed > 0;
	}

	if (foundDocument && updateCandidate != NULL)
	{
		ExtractUpdateCandidateFromSPI(updateOneParams, updateCandidate,
									  getOriginalDocument, collection);
	}

	SPI_finish();
	return foundDocument;
}


/*
 * ExtractUpdateCandidateFromSPI extracts the update candidate fields from
 * the current SPI result set. Must be called while SPI context is still
 * active (before SPI_finish) so that SPI_datumTransfer can copy data out.
 *
 * Expects columns: ctid, object_id, document, tableoid.
 */
static void
ExtractUpdateCandidateFromSPI(UpdateOneParams *updateOneParams,
							  UpdateCandidate *updateCandidate,
							  bool getOriginalDocument,
							  MongoCollection *collection)
{
	int rowIndex = 0;

	bool typeByValue = false;
	bool isNull = false;

	int columnNumber = 1;
	Datum tidDatum = SPI_getbinval(SPI_tuptable->vals[rowIndex],
								   SPI_tuptable->tupdesc,
								   columnNumber, &isNull);
	Assert(!isNull);

	int typeLength = sizeof(ItemPointerData);
	tidDatum = SPI_datumTransfer(tidDatum, typeByValue, typeLength);

	updateCandidate->tid = DatumGetItemPointer(tidDatum);

	columnNumber = 2;
	Datum objectIdDatum = SPI_getbinval(SPI_tuptable->vals[rowIndex],
										SPI_tuptable->tupdesc,
										columnNumber, &isNull);
	Assert(!isNull);

	typeLength = -1;
	objectIdDatum = SPI_datumTransfer(objectIdDatum, typeByValue, typeLength);

	updateCandidate->objectId = objectIdDatum;

	columnNumber = 3;
	Datum originalDocumentDatum = SPI_getbinval(SPI_tuptable->vals[rowIndex],
												SPI_tuptable->tupdesc,
												columnNumber, &isNull);
	Assert(!isNull);

	columnNumber = 4;
	Datum tableOidDatum = SPI_getbinval(SPI_tuptable->vals[rowIndex],
										SPI_tuptable->tupdesc,
										columnNumber, &isNull);
	Assert(!isNull);
	updateCandidate->tableOid = DatumGetObjectId(tableOidDatum);

	/* Do this inside the SPI context so that the memory gets cleaned up once we close the SPI session. */
	pgbson *originalDoc = DatumGetPgBson(originalDocumentDatum);
	pgbson *updatedDocument;
	if (collection->options.updateDescriptionEnabled)
	{
		updatedDocument =
			BsonUpdateDocumentWithSource(originalDoc, updateOneParams->update,
										 updateOneParams->query,
										 updateOneParams->arrayFilters,
										 updateOneParams->variableSpec,
										 updateOneParams->collationString,
										 updateCandidate->tid,
										 updateCandidate->tableOid);
	}
	else
	{
		updatedDocument =
			BsonUpdateDocument(originalDoc, updateOneParams->update,
							   updateOneParams->query,
							   updateOneParams->arrayFilters,
							   updateOneParams->variableSpec,
							   updateOneParams->collationString);
	}

	if (updatedDocument != NULL)
	{
		Datum updatedDatum = PointerGetDatum(updatedDocument);
		updateCandidate->updatedDocument = SPI_datumTransfer(updatedDatum,
															 typeByValue, typeLength);
	}
	else
	{
		updateCandidate->updatedDocument = (Datum) 0;
	}

	if (getOriginalDocument)
	{
		typeLength = -1;
		originalDocumentDatum = SPI_datumTransfer(originalDocumentDatum,
												  typeByValue, typeLength);
		updateCandidate->originalDocument = originalDocumentDatum;
	}
	else
	{
		updateCandidate->originalDocument = (Datum) 0;
	}
}


/*
 * UpdateDocumentByTID performs a TID update on a single shard.
 *
 * The TID must be obtained via SelectUpdateCandidate in the current transaction.
 */
static bool
UpdateDocumentByTID(uint64 collectionId, const char *shardTableName,
					int64 shardKeyHash, ItemPointer tid,
					pgbson *updatedDocument)
{
	StringInfoData updateQuery;
	int argCount = 3;
	Oid argTypes[3];
	Datum argValues[3];

	/* whitespace means not null, n means null */
	char argNulls[3] = { ' ', ' ', ' ' };

	SPI_connect();

	initStringInfo(&updateQuery);

	appendStringInfo(&updateQuery, "UPDATE ");

	if (shardTableName != NULL && shardTableName[0] != '\0')
	{
		appendStringInfo(&updateQuery, "%s.%s", ApiDataSchemaName, shardTableName);
	}
	else
	{
		appendStringInfo(&updateQuery, "%s.documents_" UINT64_FORMAT,
						 ApiDataSchemaName, collectionId);
	}

	bool compressDocument = IsDocumentCompressionEligible(shardTableName);
	if (compressDocument)
	{
		appendStringInfoString(&updateQuery, " SET document = $3");
	}
	else
	{
		appendStringInfo(&updateQuery, " SET document = $3::%s", FullBsonTypeName);
	}

	appendStringInfoString(&updateQuery, " WHERE ctid = $2 AND shard_key_value = $1");

	argTypes[0] = INT8OID;
	argValues[0] = Int64GetDatum(shardKeyHash);

	argTypes[1] = TIDOID;
	argValues[1] = ItemPointerGetDatum(tid);

	/* we use bytea because bson may not have the same OID on all nodes */
	argTypes[2] = compressDocument ? BsonTypeId() : BYTEAOID;
	argValues[2] = PointerGetDatum(CastPgbsonToBytea(updatedDocument));

	bool readOnly = false;
	long maxTupleCount = 0;

	SPIPlanPtr plan = GetSPIQueryPlanWithLocalShard(collectionId, shardTableName,
													compressDocument ?
													QUERY_ID_UPDATE_BY_TID_COMPRESSED :
													QUERY_ID_UPDATE_BY_TID,
													updateQuery.data, argTypes, argCount);

	if (compressDocument)
	{
		ExecuteSPIPlanWithCompressedDocument(plan, argValues, argTypes, argCount, 2,
											 readOnly, maxTupleCount);
	}
	else
	{
		SPI_execute_plan(plan, argValues, argNulls, readOnly, maxTupleCount);
	}

	Assert(SPI_processed == 1);

	SPI_finish();

	return true;
}


/*
 * DeleteDocumentByTID performs a TID delete on a single shard.
 *
 * The TID must be obtained via SelectUpdateCandidate in the current transaction.
 */
static bool
DeleteDocumentByTID(uint64 collectionId, int64 shardKeyHash, ItemPointer tid)
{
	StringInfoData deleteQuery;
	int argCount = 2;
	Oid argTypes[2];
	Datum argValues[2];

	SPI_connect();

	initStringInfo(&deleteQuery);
	appendStringInfo(&deleteQuery,
					 "DELETE FROM %s.documents_" UINT64_FORMAT
					 " WHERE ctid = $2 AND shard_key_value = $1",
					 ApiDataSchemaName, collectionId);

	argTypes[0] = INT8OID;
	argValues[0] = Int64GetDatum(shardKeyHash);

	argTypes[1] = TIDOID;
	argValues[1] = ItemPointerGetDatum(tid);

	char *argNulls = NULL;
	bool readOnly = false;
	long maxTupleCount = 0;

	SPIPlanPtr plan = GetSPIQueryPlan(collectionId, QUERY_ID_DELETE_BY_TID,
									  deleteQuery.data, argTypes, argCount);

	SPI_execute_plan(plan, argValues, argNulls, readOnly, maxTupleCount);

	Assert(SPI_processed == 1);

	SPI_finish();

	return true;
}


/*
 * UpdateOneByObjectId handles the case where we are updating a single document
 * by _id from a collection that is sharded on some other key. In this case,
 * we need to look across all shards for a matching _id, then update only that
 * one.
 *
 * Citus does not support SELECT .. FOR UPDATE, and it is very difficult to
 * support efficiently without running into frequent deadlocks. Therefore,
 * we instead do a regular SELECT. The implication is that the document might
 * be deleted or updated concurrently. In that case, we try again.
 */
static void
UpdateOneByObjectId(MongoCollection *collection, UpdateOneParams *updateOneParams,
					bson_value_t *objectId, bool queryHasNonIdFilters,
					bool isIdValueCollationAware, text *transactionId,
					UpdateOneResult *result, ExprEvalState *stateForSchemaValidation)
{
	/* initialize result */
	memset(result, 0, sizeof(UpdateOneResult));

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
			/* found a retry record, return the previous result */
			result->isRetry = true;
			result->isRowUpdated = writeResult.rowsAffected;

			/* these writes are never upserts */
			result->upsertedObjectId = NULL;

			return;
		}
	}

	for (int tryNumber = 0; tryNumber < maxTries; tryNumber++)
	{
		int64 shardKeyValue = 0;
		if (!FindShardKeyValueForDocumentId(collection, updateOneParams->query, objectId,
											isIdValueCollationAware, queryHasNonIdFilters,
											updateOneParams->sort,
											&shardKeyValue, updateOneParams->variableSpec,
											updateOneParams->collationString))
		{
			/* no document matches both the query and the object ID */
			return;
		}

		/* we do not support upsert without shard key filter */
		Assert(updateOneParams->isUpsert == false);

		bool forceInlineWrites = false;
		DispatchUpdateOne(collection, updateOneParams, shardKeyValue,
						  transactionId, result, forceInlineWrites,
						  stateForSchemaValidation);

		if (result->isRowUpdated || result->updateSkipped)
		{
			if (result->reinsertDocument != NULL)
			{
				/* we could support reinsert here? */
				ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								errmsg("shard key value update is only supported when "
									   "filtering by the full shard key and specifying "
									   "multi:false")));
			}

			/* updated the document or no update is needed */
			return;
		}
	}

	ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
					errmsg("failed to update document after %d tries", maxTries)));
}


/*
 * UpsertDocument performs an insert when an update did not match any rows
 * and returns the inserted object ID.
 */
static pgbson *
UpsertDocument(MongoCollection *collection, const bson_value_t *update,
			   const bson_value_t *query, const bson_value_t *arrayFilters,
			   ExprEvalState *stateForSchemaValidation,
			   bool hasOnlyObjectIdFilter, const bson_value_t *variableSpec,
			   const char *collationString)
{
	pgbson *emptyDocument = PgbsonInitEmpty();

	/*
	 * Perform regular bson update document because this is an upsert case without
	 * update change tracking
	 */
	pgbson *newDoc = BsonUpdateDocument(emptyDocument, update, query, arrayFilters,
										variableSpec, collationString);

	int64 newShardKeyHash =
		ComputeShardKeyHashForDocument(collection->shardKey, collection->collectionId,
									   newDoc);

	pgbson *objectId = PgbsonGetDocumentId(newDoc);

	if (EnableSchemaValidation && stateForSchemaValidation != NULL)
	{
		bson_value_t newDocValue = ConvertPgbsonToBsonValue(newDoc);
		ValidateSchemaOnDocumentInsert(stateForSchemaValidation, &newDocValue,
									   FAILED_VALIDATION_ERROR_MSG);
	}

	DoInsertForUpdate(collection, newShardKeyHash, objectId, newDoc,
					  hasOnlyObjectIdFilter, update);
	return objectId;
}


/*
 * ValidateQueryAndUpdateDocuments validates query and update documents of
 * each update specified by given BatchUpdateSpec and returns a list of write
 * errors.
 *
 * Stops after the first failure if the update mode is ordered.
 *
 * This is useful for performing query / update document validations when we
 * certainly know that the update operation would become a noop due to
 * non-existent collection.
 *
 * Otherwise, i.e. if the update operaton wouldn't become a noop, then it
 * doesn't make sense to call this function both because we already perform
 * those validations at the runtime and also because this is quite expensive,
 * meaning that this function indeed processes "query" and "update" documents
 * as if we're in the run-time to implicitly perform necessary validations.
 */
static List *
ValidateQueryAndUpdateDocuments(BatchUpdateSpec *batchSpec,
								MemoryContext requestContext,
								HTAB **indexNameCache)
{
	/* declared volatile because of the longjmp in PG_CATCH */
	List *volatile writeErrorList = NIL;

	/*
	 * Weirdly, compiler complains that writeErrorIdx might be clobbered by
	 * longjmp in PG_CATCH, so declare writeErrorIdx as volatile as well.
	 */
	for (volatile int writeErrorIdx = 0;
		 writeErrorIdx < list_length(batchSpec->updates);
		 writeErrorIdx++)
	{
		UpdateSpec *updateSpec = list_nth(batchSpec->updates, writeErrorIdx);

		/* declared volatile because of the longjmp in PG_CATCH */
		volatile bool isSuccess = false;

		MemoryContext oldContext = CurrentMemoryContext;
		PG_TRY();
		{
			ValidateQueryDocumentValue(updateSpec->updateOneParams.query);
			ValidateUpdateDocument(updateSpec->updateOneParams.update,
								   updateSpec->updateOneParams.query,
								   updateSpec->updateOneParams.arrayFilters,
								   updateSpec->updateOneParams.variableSpec,
								   updateSpec->updateOneParams.collationString);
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
			 * Stop validating query / update documents after a failure if
			 * using ordered:true.
			 */
			break;
		}
	}

	return writeErrorList;
}


/*
 * BuildResponseMessage builds the response BSON for an update command.
 */
static pgbson *
BuildResponseMessage(BatchUpdateResult *batchResult, bool *isResponseReady,
					 bool convertToWireErrorCodes)
{
	*isResponseReady = true;

	pgbson_writer resultWriter;
	PgbsonWriterInit(&resultWriter);
	PgbsonWriterAppendDouble(&resultWriter, "ok", 2, batchResult->ok);

	/* Some drivers expect int32 values, so we must support both int32 and int64 cases. */
	PgbsonWriterAppendInt(&resultWriter, "nModified", 9, batchResult->rowsModified);
	PgbsonWriterAppendInt(&resultWriter, "n", 1, batchResult->rowsMatched);

	if (batchResult->upserted != NIL)
	{
		pgbson_array_writer upsertedArrayWriter;
		PgbsonWriterStartArray(&resultWriter, "upserted", 8, &upsertedArrayWriter);

		ListCell *upsertedCell = NULL;
		foreach(upsertedCell, batchResult->upserted)
		{
			UpsertResult *upsertResult = lfirst(upsertedCell);

			/* extract the object ID value */
			pgbsonelement objectIdElement;
			PgbsonToSinglePgbsonElement(upsertResult->objectId, &objectIdElement);

			pgbson_writer upsertResultWriter;
			PgbsonArrayWriterStartDocument(&upsertedArrayWriter, &upsertResultWriter);
			PgbsonWriterAppendInt32(&upsertResultWriter, "index", 5, upsertResult->index);
			PgbsonWriterAppendValue(&upsertResultWriter, "_id", 3,
									&objectIdElement.bsonValue);
			PgbsonArrayWriterEndDocument(&upsertedArrayWriter, &upsertResultWriter);
		}

		PgbsonWriterEndArray(&resultWriter, &upsertedArrayWriter);
	}


	if (batchResult->writeErrors != NIL)
	{
		ListCell *writeErrorCell = NULL;
		if (convertToWireErrorCodes)
		{
			foreach(writeErrorCell, batchResult->writeErrors)
			{
				WriteError *writeError = lfirst(writeErrorCell);
				int wireErrorCode;
				if (!TryGetWireErrorCode(writeError->code, &wireErrorCode))
				{
					*isResponseReady = false;
					break;
				}
			}
		}
		else
		{
			*isResponseReady = false;
		}

		pgbson_array_writer writeErrorsArrayWriter;
		PgbsonWriterStartArray(&resultWriter, "writeErrors", 11, &writeErrorsArrayWriter);

		foreach(writeErrorCell, batchResult->writeErrors)
		{
			WriteError *writeError = lfirst(writeErrorCell);
			int responseErrorCode = writeError->code;
			if (*isResponseReady && convertToWireErrorCodes)
			{
				bool hasWireErrorCode PG_USED_FOR_ASSERTS_ONLY =
					TryGetWireErrorCode(writeError->code, &responseErrorCode);
				Assert(hasWireErrorCode);
			}

			pgbson_writer writeErrorWriter;
			PgbsonArrayWriterStartDocument(&writeErrorsArrayWriter, &writeErrorWriter);
			PgbsonWriterAppendInt32(&writeErrorWriter, "index", 5, writeError->index);
			PgbsonWriterAppendInt32(&writeErrorWriter, "code", 4, responseErrorCode);
			PgbsonWriterAppendUtf8(&writeErrorWriter, "errmsg", 6, writeError->errmsg);
			PgbsonArrayWriterEndDocument(&writeErrorsArrayWriter, &writeErrorWriter);
		}

		PgbsonWriterEndArray(&resultWriter, &writeErrorsArrayWriter);
	}

	return PgbsonWriterGetPgbson(&resultWriter);
}


/*
 * PgbsonWriterAppendInt appends an integer value to the pgbson writer.
 * If the value is within the range of int32, it appends it as int32,
 * otherwise as int64.
 */
static inline void
PgbsonWriterAppendInt(pgbson_writer *writer, const char *path,
					  uint32_t pathLength, int64 value)
{
	if (value <= INT32_MAX)
	{
		PgbsonWriterAppendInt32(writer, path, pathLength, value);
	}
	else
	{
		PgbsonWriterAppendInt64(writer, path, pathLength, value);
	}
}


static inline void
ReportUpdateFeatureUsage(int batchSize)
{
	if (batchSize == 1)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATE_ONE);
	}
	else if (batchSize <= 100)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATE_100);
	}
	else if (batchSize <= 500)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATE_500);
	}
	else if (batchSize <= 1000)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATE_1000);
	}
	else
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATE_EXTENDED);
	}
}


/*
 * SerializeUpdateManyParams serializes updateMany parameters into a BSON
 * document for transport to worker nodes via update_worker.
 * Format: {"updateMany": {query: ..., update: ..., arrayFilters: ..., collation: ...}}
 */
static pgbson *
SerializeUpdateManyParams(UpdateOneParams *params)
{
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	pgbson_writer innerWriter;
	PgbsonWriterStartDocument(&writer, "updateMany", -1, &innerWriter);

	if (params->query != NULL)
	{
		PgbsonWriterAppendValue(&innerWriter, "query", 5, params->query);
	}

	if (params->update != NULL)
	{
		PgbsonWriterAppendValue(&innerWriter, "update", 6, params->update);
	}

	if (params->arrayFilters != NULL)
	{
		PgbsonWriterAppendValue(&innerWriter, "arrayFilters", 12,
								params->arrayFilters);
	}

	if (params->variableSpec != NULL &&
		params->variableSpec->value_type == BSON_TYPE_DOCUMENT)
	{
		PgbsonWriterAppendValue(&innerWriter, "variableSpec", 12,
								params->variableSpec);
	}

	if (IsCollationValid(params->collationString))
	{
		PgbsonWriterAppendUtf8(&innerWriter, "collation", 9,
							   params->collationString);
	}

	PgbsonWriterEndDocument(&writer, &innerWriter);

	return PgbsonWriterGetPgbson(&writer);
}


/*
 * DeserializeUpdateManyWorkerSpec deserializes an updateMany spec received
 * on a worker node. Populates the WorkerUpdateParam with updateMany parameters.
 */
static void
DeserializeUpdateManyWorkerSpec(const bson_value_t *value, WorkerUpdateParam *params)
{
	params->isUpdateMany = true;
	UpdateOneParams *updateManyParams = &params->param.updateOne;
	memset(updateManyParams, 0, sizeof(UpdateOneParams));

	bson_iter_t iter;
	BsonValueInitIterator(value, &iter);
	while (bson_iter_next(&iter))
	{
		const char *key = bson_iter_key(&iter);
		if (strcmp(key, "query") == 0)
		{
			updateManyParams->query = CreateBsonValueCopy(bson_iter_value(&iter));
		}
		else if (strcmp(key, "update") == 0)
		{
			updateManyParams->update = CreateBsonValueCopy(bson_iter_value(&iter));
		}
		else if (strcmp(key, "arrayFilters") == 0)
		{
			updateManyParams->arrayFilters = CreateBsonValueCopy(
				bson_iter_value(&iter));
		}
		else if (strcmp(key, "variableSpec") == 0)
		{
			/*
			 * updateMany execution consumes variableSpec from UpdateOneParams
			 * (see UpdateAllMatchingDocuments/currentUpdate->variableSpec).
			 * Store it there to preserve let variables across worker-path updateMany.
			 */
			params->variableSpec = CreateBsonValueCopy(bson_iter_value(&iter));
			updateManyParams->variableSpec = params->variableSpec;
		}
		else if (strcmp(key, "collation") == 0)
		{
			uint32_t collationStringLength = 0;
			const char *collationString = bson_iter_utf8(&iter,
														 &collationStringLength);
			updateManyParams->hasExplicitCollation = true;
			if (IsCollationValid(collationString))
			{
				const uint32_t maxCopyLength =
					(uint32_t) sizeof(updateManyParams->collationString) - 1;
				uint32_t copyLength = Min(collationStringLength, maxCopyLength);
				memcpy(updateManyParams->collationString, collationString, copyLength);
				updateManyParams->collationString[copyLength] = '\0';
			}
		}
	}
}


/*
 * CallUpdateWorkerForUpdateMany pushes an updateMany operation to worker nodes
 * via the existing update_worker function. Each worker runs the UPDATE locally
 * on its shard and returns matched/modified counts. The coordinator collects
 * and aggregates results from all shards.
 *
 * When hasShardKeyEqualityFilter is true, the query is routed to a single shard.
 * Otherwise, it fans out to all shards.
 */
static UpdateAllMatchingDocsResult
CallUpdateWorkerForUpdateMany(MongoCollection *collection,
							  UpdateOneParams *updateOneParams,
							  bool hasShardKeyEqualityFilter,
							  int64 shardKeyHash,
							  bool isUpsert,
							  bool *hasOnlyObjectIdFilter)
{
	UpdateAllMatchingDocsResult result;
	memset(&result, 0, sizeof(UpdateAllMatchingDocsResult));


	int spiResult = SPI_connect();
	if (spiResult != SPI_OK_CONNECT)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("Could not connect to SPI for updateMany worker")));
	}

	pgbson *serializedSpec = SerializeUpdateManyParams(updateOneParams);

	int argCount = 6;
	Datum argValues[6];
	char argNulls[6] = { ' ', ' ', ' ', ' ', 'n', 'n' };
	Oid argTypes[6] = { INT8OID, INT8OID, REGCLASSOID, BYTEAOID, BYTEAOID, TEXTOID };

	argValues[0] = UInt64GetDatum(collection->collectionId);
	argValues[1] = Int64GetDatum(shardKeyHash);
	argValues[2] = ObjectIdGetDatum(InvalidOid);
	argValues[3] = PointerGetDatum(serializedSpec);

	StringInfoData queryBuf;
	initStringInfo(&queryBuf);

	if (hasShardKeyEqualityFilter)
	{
		appendStringInfo(&queryBuf,
						 "SELECT %s.update_worker($1, $2, $3, $4::%s.bson,"
						 " $5::%s.bsonsequence, $6) FROM %s.documents_"
						 UINT64_FORMAT " WHERE shard_key_value = %ld",
						 DocumentDBApiInternalSchemaName,
						 CoreSchemaNameV2, CoreSchemaNameV2,
						 ApiDataSchemaName, collection->collectionId,
						 shardKeyHash);
	}
	else
	{
		appendStringInfo(&queryBuf,
						 "SELECT %s.update_worker($1, $2, $3, $4::%s.bson,"
						 " $5::%s.bsonsequence, $6) FROM %s.documents_"
						 UINT64_FORMAT,
						 DocumentDBApiInternalSchemaName,
						 CoreSchemaNameV2, CoreSchemaNameV2,
						 ApiDataSchemaName, collection->collectionId);
	}

	bool readOnly = false;
	AllowNestedDistributionInCurrentTransaction();

	spiResult = SPI_execute_with_args(queryBuf.data, argCount, argTypes,
									  argValues, argNulls, readOnly, 0);

	if (spiResult != SPI_OK_SELECT)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("updateMany worker query failed with SPI result %d",
							   spiResult)));
	}

	/* Aggregate results from all shards */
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
		bson_iter_t resultIter;
		PgbsonInitIterator(resultBson, &resultIter);
		while (bson_iter_next(&resultIter))
		{
			const char *key = bson_iter_key(&resultIter);
			if (strcmp(key, "m") == 0) /* matched */
			{
				result.matchedDocs += bson_iter_as_int64(&resultIter);
			}
			else if (strcmp(key, "d") == 0) /* modified */
			{
				result.rowsUpdated += bson_iter_as_int64(&resultIter);
			}
		}
	}

	SPI_finish();

	/* Determine hasOnlyObjectIdFilter for the upsert path */
	if (isUpsert && result.matchedDocs == 0)
	{
		bool queryHasNonIdFilters = false;
		bool isIdFilterCollationAwareIgnore = false;
		pgbson *objectIdFilter =
			GetObjectIdFilterFromQueryDocumentValue(updateOneParams->query,
													&queryHasNonIdFilters,
													&isIdFilterCollationAwareIgnore);
		*hasOnlyObjectIdFilter = objectIdFilter != NULL && !queryHasNonIdFilters;
	}

	return result;
}


static inline void
ReportUpdatedManyDocumentFeatureUsage(UpdateResult *result)
{
	if (result == NULL || result->rowsMatched == 0 ||
		result->rowsMatched == result->rowsModified)
	{
		return;
	}

	uint64 rowsNotUpdated = result->rowsMatched - result->rowsModified;

	if (rowsNotUpdated <= 10)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATEMANY_10_NOOP);
	}
	else if (rowsNotUpdated <= 100)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATEMANY_100_NOOP);
	}
	else if (rowsNotUpdated <= 1000)
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATEMANY_1000_NOOP);
	}
	else
	{
		ReportFeatureUsage(FEATURE_COMMAND_UPDATEMANY_EXTENDED_NOOP);
	}
}


static Node *
ReplaceQueryTreeArgsForUpdate(Node *node, void *context)
{
	if (node == NULL)
	{
		return node;
	}

	if (IsA(node, Query))
	{
		return (Node *) query_tree_mutator((Query *) node,
										   ReplaceQueryTreeArgsForUpdate,
										   context,
										   QTW_DONT_COPY_QUERY);
	}

	if (IsA(node, Param))
	{
		Param *param = (Param *) node;
		UpdateQueryParserState *state = (UpdateQueryParserState *) context;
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

	return expression_tree_mutator(node,
								   ReplaceQueryTreeArgsForUpdate,
								   context);
}


static void
BuildUpdateOneByObjectIdPlanQuery(MongoCollection *collection,
								  UpdateSpec *updateSpec,
								  const bson_value_t *objectId,
								  bool queryHasNonIdFilters,
								  bool isIdFilterCollationAware,
								  UpdateQueryParserState *state)
{
	ShardKeyLookupQueryState lookupState = { 0 };
	BuildShardKeyValueForDocumentIdQuery(
		collection, updateSpec->updateOneParams.query,
		objectId, isIdFilterCollationAware,
		queryHasNonIdFilters, updateSpec->updateOneParams.sort,
		updateSpec->updateOneParams.variableSpec,
		updateSpec->updateOneParams.collationString, &lookupState);

	initStringInfo(&state->updateQuery);
	appendStringInfo(
		&state->updateQuery,
		"SELECT %s.bson_build_document('n'::text, COUNT(*)::int8, 'nModified'::text, 0::int8, 'ok'::text, 1::float8) AS document "
		"FROM (%s) AS shard_lookup",
		CoreSchemaName, lookupState.query.data);
	state->argCount = lookupState.argCount;
	state->argTypes = lookupState.argTypes;
	state->argValues = lookupState.argValues;
	state->argNulls = lookupState.argNulls;
}


/*
 * Generates the update query tree consumed by the planner hook without executing it.
 */
Query *
GenerateUpdateQuery(text *database, pgbson *updateSpec, bool setStatementTimeout)
{
	ThrowIfServerOrTransactionReadOnly();
	bson_iter_t updateCommandIter;
	PgbsonInitIterator(updateSpec, &updateCommandIter);

	pgbsonsequence *updateDocs = NULL;
	Datum databaseDatum = database == NULL ? (Datum) 0 : PointerGetDatum(database);
	BatchUpdateSpec *batchSpec = BuildBatchUpdateSpec(&updateCommandIter, updateDocs,
													  &databaseDatum);

	Datum collectionNameDatum = CStringGetTextDatum(batchSpec->collectionName);
	MongoCollection *collection =
		GetMongoCollectionByNameDatum(databaseDatum, collectionNameDatum,
									  RowExclusiveLock);

	BuildUpdates(batchSpec);

	if (list_length(batchSpec->updates) != 1)
	{
		ereport(ERROR, (errmsg(
							"update request must contain exactly one update document")));
	}

	UpdateSpec *updateSingleSpec = linitial(batchSpec->updates);
	if (EnableCollation && collection != NULL &&
		!updateSingleSpec->updateOneParams.hasExplicitCollation)
	{
		strlcpy(updateSingleSpec->updateOneParams.collationString,
				collection->options.collationString,
				sizeof(updateSingleSpec->updateOneParams.collationString));
	}

	if (updateSingleSpec->isMulti &&
		updateSingleSpec->updateOneParams.sort != NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
						errmsg("sort option can not be set when multi=true")));
	}

	if (updateSingleSpec->isMulti &&
		DetermineUpdateType(updateSingleSpec->updateOneParams.update) ==
		UpdateType_ReplaceDocument)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_FAILEDTOPARSE),
						errmsg(
							"multi=true and replace-style updates cannot be used together.")));
	}

	ValidateQueryDocumentValue(updateSingleSpec->updateOneParams.query);
	ValidateUpdateDocument(updateSingleSpec->updateOneParams.update,
						   updateSingleSpec->updateOneParams.query,
						   updateSingleSpec->updateOneParams.arrayFilters,
						   updateSingleSpec->updateOneParams.variableSpec,
						   updateSingleSpec->updateOneParams.collationString);

	/* Preserve update-spec validation before reporting a missing collection. */
	if (collection == NULL)
	{
		ereport(ERROR, (errmsg(
							"Cannot find collection \"%s\" in database for update request",
							batchSpec->collectionName)));
	}

	Oid shardOid = TryGetCollectionShardTable(collection, NoLock);
	if (shardOid == InvalidOid)
	{
		/* Shard not valid on this node anymore (due to shard moves etc) */
		collection->shardTableName[0] = '\0';
	}

	int64 shardKeyHash = 0;
	bool isShardKeyValueCollationAware = false;
	bool hasOnlyObjectIdFilter = false;
	bool forceBsonOutput = true;
	bool hasShardKeyValueFilter =
		ComputeShardKeyHashForQueryValue(collection->shardKey, collection->collectionId,
										 updateSingleSpec->updateOneParams.query,
										 &shardKeyHash, &isShardKeyValueCollationAware);
	const char *collationString = updateSingleSpec->updateOneParams.collationString;
	bool applyCollation = IsCollationApplicable(collationString);
	bool applyCollationToShardKeyValue = applyCollation &&
										 isShardKeyValueCollationAware;
	bool useShardKeyValueFilter = hasShardKeyValueFilter &&
								  !applyCollationToShardKeyValue;
	UpdateQueryParserState state = { 0 };
	if (updateSingleSpec->isMulti)
	{
		pgbson *validatorInfo =
			CheckSchemaValidationEnabled(collection,
										 batchSpec->bypassDocumentValidation) ?
			collection->schemaValidator.validator : NULL;
		BuildUpdateAllMatchingDocumentQuery(collection,
											&updateSingleSpec->updateOneParams,
											useShardKeyValueFilter,
											shardKeyHash,
											validatorInfo,
											&hasOnlyObjectIdFilter,
											forceBsonOutput,
											&state);
	}
	else if (useShardKeyValueFilter)
	{
		UpdateQuerySpec spec = { 0 };
		BuildUpdateQuerySpec(collection, &updateSingleSpec->updateOneParams,
							 useShardKeyValueFilter, shardKeyHash,
							 &hasOnlyObjectIdFilter, &spec);
		initStringInfo(&state.updateQuery);

		appendStringInfo(&state.updateQuery, "WITH base AS (");

		/* This does the SELECT ctid, object_id, document, tableoid FROM .. LIMIT 1 */
		BuildSelectUpdateCandidateQuery(&spec, &state);

		appendStringInfo(&state.updateQuery, ") ");

		/* TODO: Apply the actual update with UPDATE document with TID here */
		appendStringInfo(&state.updateQuery,
						 "SELECT %s.bson_build_document('n'::text, COUNT(*)::int8, 'nModified'::text, 0::int8, 'ok'::text, 1::float8) AS document FROM base",
						 CoreSchemaName);
	}
	else
	{
		if (updateSingleSpec->updateOneParams.isUpsert)
		{
			ThrowUpdateUpsertRequiresSingleShardError();
		}

		bool queryHasNonIdFilters = false;
		bool isIdFilterCollationAware = false;
		bson_iter_t queryDocIter;
		BsonValueInitIterator(updateSingleSpec->updateOneParams.query, &queryDocIter);
		bson_value_t idFromQueryDocument = { 0 };
		bool errorOnConflict = false;
		bool hasObjectIdFilter =
			TraverseQueryDocumentAndGetId(&queryDocIter, &idFromQueryDocument,
										  errorOnConflict, &queryHasNonIdFilters,
										  &isIdFilterCollationAware);

		if (hasObjectIdFilter)
		{
			BuildUpdateOneByObjectIdPlanQuery(
				collection, updateSingleSpec, &idFromQueryDocument,
				queryHasNonIdFilters, isIdFilterCollationAware, &state);
		}
		else if (applyCollationToShardKeyValue)
		{
			ThrowCollationSensitiveShardKeyUpdateError();
		}
		else
		{
			ThrowSingleUpdateRequiresShardKeyOrIdError();
		}
	}

	/* Now state.updateQuery has the query string of the raw update. */
	List *rawParseTree = pg_parse_query(state.updateQuery.data);
	ParseState *pstate = make_parsestate(NULL);
	pstate->p_sourcetext = state.updateQuery.data;
	setup_parse_fixed_parameters(pstate, state.argTypes, state.argCount);

	Query *querytree = transformTopLevelStmt(pstate, linitial(rawParseTree));

	/* This query now has Params for the args. However, we need to build the actual
	 * Consts.
	 */
	querytree = (Query *) query_tree_mutator(querytree, ReplaceQueryTreeArgsForUpdate,
											 &state, QTW_DONT_COPY_QUERY);

	free_parsestate(pstate);
	return querytree;
}
