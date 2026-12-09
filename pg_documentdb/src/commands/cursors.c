/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/commands/cursors.c
 *
 * Implementation of the cursor based operations.
 *
 *-------------------------------------------------------------------------
 */
#include <postgres.h>
#include <fmgr.h>
#include <miscadmin.h>
#include <funcapi.h>
#include <nodes/plannodes.h>
#include <nodes/params.h>
#include <utils/portal.h>
#include <utils/varlena.h>
#include <utils/builtins.h>
#include <port/pg_bswap.h>
#include <utils/typcache.h>
#include <executor/spi.h>
#include <tcop/dest.h>
#include <tcop/pquery.h>
#include <tcop/tcopprot.h>
#include <executor/tstoreReceiver.h>
#include <nodes/makefuncs.h>
#include <access/table.h>
#include <storage/lmgr.h>
#include <storage/lock.h>
#include <utils/lsyscache.h>
#include <utils/rel.h>
#include <utils/ruleutils.h>
#include <metadata/metadata_cache.h>
#include <io/bson_core.h>
#include <utils/snapmgr.h>
#include <utils/timestamp.h>
#include <common/hashfn.h>
#include <common/base64.h>
#include <commands/portalcmds.h>
#include <utils/documentdb_errors.h>
#include <commands/cursor_common.h>
#include <commands/cursor_private.h>
#include <utils/hashset_utils.h>
#include "api_hooks.h"
#include "aggregation/bson_aggregation_pipeline.h"
#include "io/bson_set_returning_functions.h"
#include "commands/commands_common.h"
#include "planner/documents_custom_planner.h"
#include "infrastructure/cursor_store.h"
#include "customscan/bson_custom_scan.h"


/*
 * Configuration controling what we send as the worker
 * page size (each worker will return around this size in bytes)
 * Used in testing.
 */
extern int32_t MaxWorkerCursorSize;
extern bool EnablePrimaryKeyCursorScan;
extern bool EnableIndexScanOnStreamingCursors;
extern bool UseFileBasedPersistedCursors;
extern bool EnableForwardOnlyPersistedCursors;
extern bool UseFileBasedPersistedDynamicCursors;
extern bool EnableDebugQueryText;
extern bool EnableDynamicCursorParallelPlans;
extern bool EnableNonDynamicCursorParallelPlans;
extern bool EnableDynamicCursorEarlyIndexLockRelease;


/*
 * Overhead of the array index per document (The string "1", "2" etc).
 * We use a simple const of 9 digits as 16 MB in bytes has 8 digits, so
 * realistically we won't have more than 16,777,216 entries with trailing 0.
 */
#define PER_DOC_OVERHEAD 9

static char LastOpenPortalName[NAMEDATALEN] = { 0 };

/*
 * The fetched cursor document for LastOpenPortalName that has not yet been
 * returned, saved for the next getMore call. Allocated in that portal's
 * portalContext; cleared on consumption or portal cleanup.
 */
static pgbson *CursorBoundaryDocumentForOpenPortal = NULL;

/*
 * Set while fetching a page from LastOpenPortalName. ERROR skips the normal
 * reset, so DrainPersistedCursor rejects later getMore calls even if a held
 * portal survives transaction abort. Keep the portal tracked until it is
 * closed or replaced, so CleanupPortalState can release its storage.
 */
static bool OpenPortalPageInProgress = false;

/*
 * Reason why the current page execution yielded.
 */
typedef enum TerminationReason
{
	/* The cursor execution completed */
	TerminationReason_CursorCompletion = 1,

	/* The cursor batchsize limit was exceeded */
	TerminationReason_BatchSizeLimit = 2,

	/* The cursor batch Item limit was exceeded */
	TerminationReason_BatchItemLimit = 3
} TerminationReason;


/*
 * The entry of a continuation for a given
 * shard.
 */
typedef struct CursorContinuationEntry
{
	/* The shard name string */
	const char *tableName;

	/* The length of the shard name */
	uint32_t tableNameLength;

	/* The TID inside the shard that is the continuation. */
	ItemPointerData continuation;

	/* The cursor entry. cursorEntry is specifically used with EnablePrimaryKeyCursorScan */
	pgbson *cursorEntry;

	/* The cursor entry. used for Secondary Index Scans. */
	pgbson *secondaryEntry;
} CursorContinuationEntry;


/*
 * The output of planning for a query cursor. Defined here (rather than in
 * cursor_private.h) so the type stays opaque to other translation units, which
 * only ever hold a pointer to it.
 */
typedef struct QueryCursorPlanResult
{
	/* queryString if applicable */
	const char *queryString;

	/* The query plan given the options */
	PlannedStmt *queryPlan;

	/* The options that were used to plan the cursor */
	int cursorOptions;

	/* The parameter list to pass to the plan */
	ParamListInfo paramList;
} QueryCursorPlanResult;

/*
 * BsonStoreTupleDestReceiverBase is the base DestReceiver for forwarding tuples
 * to a BSON output target.  It holds the fields common to both the streaming
 * and persistent execution paths.  Concrete sub-types embed this struct as
 * their first member so that a pointer to the sub-type can safely be cast to
 * (DestReceiver *) or (BsonStoreTupleDestReceiverBase *).
 */
typedef struct BsonStoreTupleDestReceiverBase
{
	DestReceiver pub;

	/* Array writer for multi-result mode; receives each row as an array element. */
	pgbson_array_writer *writer;

	MemoryContext writerContext;

	uint32_t numRowsFetched;

	uint32_t currentAccumulatedSize;

	int32_t batchSize;
} BsonStoreTupleDestReceiverBase;


/*
 * StreamingTupleDestReceiver handles the streaming (distributed) execution
 * path where rows arrive as 2-column tuples (data + continuation token) and
 * are written into the array writer while tracking per-shard continuations.
 */
typedef struct StreamingTupleDestReceiver
{
	/* Must be first for casting to BsonStoreTupleDestReceiverBase / DestReceiver. */
	BsonStoreTupleDestReceiverBase base;

	/* Cursor map for per-shard continuation tracking. */
	HTAB *cursorMap;

	/* Raw data size for the current iteration (no per-doc overhead). */
	uint64_t streamingAccumulatedSize;

	/* Reason the receiver stopped accepting rows. */
	TerminationReason terminationReason;
} StreamingTupleDestReceiver;


/*
 * DynamicStreamingTupleDestReceiver handles the dynamic streaming execution
 * path where rows arrive as destination data tuples and
 * are written into the array writer. On batch size or iteration limits being
 * reached, the receiver stops accepting rows and captures a continuation
 * document that can be used to resume the query on the next getMore.
 */
typedef struct DynamicStreamingTupleDestReceiver
{
	/* Must be first for casting to BsonStoreTupleDestReceiverBase / DestReceiver. */
	BsonStoreTupleDestReceiverBase base;

	/* Reason the receiver stopped accepting rows. */
	TerminationReason terminationReason;

	pgbson *continuationDocument;

	/* The custom scan used for the core execution of the query */
	PlanState *topLevelPlanState;

	/*
	 * True when a streaming grouping node (sorted GroupAggregate / Unique) sits
	 * above the dynamic cursor scan. Such a node reads one input row past the
	 * group it emits to detect the group boundary, so the underlying scan is
	 * already positioned at the first row of the next group when a group is
	 * handed to the receiver. In that case the continuation is snapshotted into
	 * continuationDocument right after each emitted group and left untouched at
	 * reject time, otherwise the resume position would be one group too far
	 * ahead and a whole group would be skipped on the next page.
	 */
	bool isGroupedReadAhead;

	/*
	 * Dynamic streaming custom scan state, located once in
	 * UpdateQueryDescriptionForDynamicCursor and reused so the plan tree is not
	 * re-walked on every emitted row.
	 */
	CustomScanState *streamingCustomScanState;
} DynamicStreamingTupleDestReceiver;


/*
 * PersistentTupleDestReceiver handles the persistent-cursor and single-result
 * execution paths.  Rows are single-column BSON values written into the array
 * writer (or captured as a standalone pgbson for single-result queries).
 */
typedef struct PersistentTupleDestReceiver
{
	/* Must be first for casting to BsonStoreTupleDestReceiverBase / DestReceiver. */
	BsonStoreTupleDestReceiverBase base;

	/* Captured document for single-result mode; set after the first row. */
	pgbson *singleResult;

	/* When true, use singleResult path; when false, use writer path. */
	bool isSingleResult;

	/*
	 * Name of the portal/cursor (e.g. "cursor_4294967294"). Used to create
	 * file-backed cursor state when batch overflow spills to disk.
	 */
	const char *cursorName;

	/*
	 * When true, stop enumeration once the batch/size limit is hit rather
	 * than spilling overflow rows to a file. Set for single-batch and
	 * point-read queries where no getMore is expected.
	 */
	bool closeCursor;

	/*
	 * Handle to the on-disk file that stores overflow rows beyond the first
	 * batch. Created lazily in PersistentDestReceiveCore when the batch limit
	 * is exceeded and closeCursor is false. NULL until first overflow.
	 */
	CursorFileState *cursorFileState;

	/*
	 * Serialized file position returned by CursorFileStateClose() during
	 * shutdown. The caller stores this in the cursor continuation document
	 * so that DrainPersistedFileCursor can resume reading on the next getMore.
	 */
	bytea *continuationState;

	/*
	 * When true, overflow rows beyond the first batch may be spilled to an
	 * on-disk cursor file. Captured at creation time so the receive callback
	 * does not depend on the ambient UseFileBasedPersistedCursors global.
	 */
	bool useFileBasedCursors;
} PersistentTupleDestReceiver;

typedef void (*UpdateCustomScanState)(PlanState *, DestReceiver *);

static bool CollectUsedIndexOids(Plan *plan, List **usedIndexOids);
static bool CollectUsedIndexOidsFromPlans(List *plans, List **usedIndexOids);
static int ReleaseUnusedDynamicCursorIndexLocks(PlannedStmt *queryPlan);

static void HoldPortal(Portal portal);
static uint32 CursorHashEntryHashFunc(const void *obj, size_t objsize);
static int CursorHashEntryCompareFunc(const void *obj1, const void *obj2,
									  Size objsize);

static void UpdateCursorInContinuationMap(pgbson *continuationValue, HTAB *cursorMap);
static void UpdateCursorInContinuationMapCore(bson_iter_t *iter, HTAB *cursorMap);

static Portal PlanStreamingQuery(Query *query, Datum parameter, bool trackContinuation);
static void CleanupPortalState(Portal portal);
static void SavePendingCursorDocument(Portal portal,
									  pgbson *documentValue,
									  pgbson **pendingDocument);
static TerminationReason FetchCursorAndWriteUntilPageOrSize(Portal portal,
															int32_t batchSize,
															pgbson_array_writer *writer,
															uint32_t *accumulatedSize,
															pgbson **pendingDocument,
															int32_t *numRowsFetched,
															uint64_t *
															currentAccumulatedSize,
															MemoryContext writerContext);
static pgbson * FetchTailableCursorAndWrite(Portal portal,
											pgbson_array_writer *writer,
											int32_t *numRowsFetched,
											uint64_t *currentAccumulatedSize,
											MemoryContext writerContext);

static bool ProcessCursorResultDocument(pgbson *documentValue,
										TerminationReason *reason,
										uint32_t *accumulatedSize,
										int32_t batchSize,
										int32_t *numRowsFetched,
										uint64_t *currentAccumulatedSize,
										MemoryContext writerContext,
										pgbson_array_writer *writer);

static void AppendLastContinuationTokenToCursor(pgbson_writer *writer,
												pgbson *continuationDoc);

static DynamicStreamingTupleDestReceiver * CreateDynamicStreamingTupleDestReceiver(
	pgbson_array_writer *arrayWriter,
	MemoryContext
	writerContext,
	int32_t
	batchSize,
	uint32_t
	accumulatedSize);
static StreamingTupleDestReceiver * CreateStreamingTupleDestReceiver(
	pgbson_array_writer *arrayWriter,
	MemoryContext
	writerContext,
	int32_t batchSize,
	uint32_t
	accumulatedSize,
	HTAB *cursorMap);
static PersistentTupleDestReceiver * CreatePersistentTupleDestReceiver(
	pgbson_array_writer *arrayWriter,
	MemoryContext
	writerContext,
	int32_t batchSize,
	const char *
	cursorName,
	uint32_t
	accumulatedSize,
	bool closeCursor,
	bool isSingleResult,
	bool
	useFileBasedCursors);
static void DrainStatementViaExecutor(PlannedStmt *queryPlan, ParamListInfo paramList,
									  const char *sourceText, DestReceiver *destReceiver,
									  MemoryContext currentContext,
									  UpdateCustomScanState updateFunc, bool drainQuery);

const char NodeId[] = "nodeId";
uint32_t NodeIdLength = 7;
const char ContinuationToken[] = "continuationToken";
uint32_t ContiunationTokenLength = 16;

#define PATH_AND_PATH_LEN(path) path, sizeof(path) - 1
#define TAILABLE_CURSOR_DATA_ATTRIB_NUM 1
#define TAILABLE_CURSOR_CONTINUATION_ATTRIB_NUM 2


bool
ShouldUseFileBasedPersistedCursor(QueryCursorType cursorType)
{
	switch (cursorType)
	{
		case QueryCursorType_Persistent:
		{
			/*
			 * When dynamic cursors are enabled, queries that TryAddDynamicCursorQuery
			 * could not make dynamic (sharded collections, views, collection-agnostic
			 * pipelines) still follow the dynamic file setting.
			 */
			return ShouldEnableDynamicCursors() ?
				   UseFileBasedPersistedDynamicCursors :
				   UseFileBasedPersistedCursors;
		}

		case QueryCursorType_Dynamic:
		{
			return UseFileBasedPersistedDynamicCursors;
		}

		default:
		{
			return false;
		}
	}
}


/*
 * Executes a query that returns a single row (e.g. Count/Distinct)
 * And returns the first datum.
 */
pgbson *
DrainSingleResultQuery(Query *query)
{
	int cursorOptions = CURSOR_OPT_NO_SCROLL | CURSOR_OPT_BINARY;

	if (EnableNonDynamicCursorParallelPlans)
	{
		cursorOptions |= CURSOR_OPT_PARALLEL_OK;
	}
	MemoryContext currentContext = CurrentMemoryContext;

	/* Deparse query text before planning since the planner may modify the query tree */
	char *sourceText = "";
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}

	ParamListInfo paramListInfo = NULL;
	PlannedStmt *queryPlan = PgPlanQueryCompat(query, NULL, cursorOptions,
											   paramListInfo);

	pgbson_array_writer *arrayWriter = NULL;
	int32_t batchSize = 0; /* unused in single-result mode */
	const char *cursorName = "";
	uint32_t accumulatedSize = 0;
	bool closeCursor = true;
	bool isSingleResult = true;
	bool useFileBasedPersistedCursorForSingleBatch = false;
	PersistentTupleDestReceiver *receiver = CreatePersistentTupleDestReceiver(
		arrayWriter, currentContext, batchSize, cursorName,
		accumulatedSize, closeCursor, isSingleResult,
		useFileBasedPersistedCursorForSingleBatch);

	UpdateCustomScanState stateFunc = NULL;
	bool drainQuery = true;
	DrainStatementViaExecutor(queryPlan, paramListInfo, sourceText,
							  (DestReceiver *) receiver, currentContext, stateFunc,
							  drainQuery);

	return receiver->singleResult;
}


/*
 * Drain a streaming query by planning the query and executing it directly
 * through the executor with a DestReceiver. Each iteration re-plans with
 * an updated continuation parameter. Loops until the page size/batch size
 * is reached or the cursor is fully drained.
 */
bool
DrainStreamingQuery(HTAB *cursorMap, Query *query, int batchSize,
					int32_t *numIterations, uint32_t accumulatedSize,
					pgbson_array_writer *arrayWriter)
{
	bool queryFullyDrained = false;
	int32_t accumulatedRows = 0;
	int cursorOptions = CURSOR_OPT_NO_SCROLL | CURSOR_OPT_BINARY;

	MemoryContext currentContext = CurrentMemoryContext;
	while (true)
	{
		/*
		 * Each iteration allocates a query copy, plan, params, and receiver.
		 * Use a per-iteration context so these are freed on each round.
		 * The array writer and cursor map live in currentContext and are
		 * written via writerContext switches inside the receiver callbacks.
		 */
		MemoryContext iterationContext = AllocSetContextCreate(currentContext,
															   "DrainStreamingIteration",
															   ALLOCSET_DEFAULT_SIZES);
		MemoryContext oldContext = MemoryContextSwitchTo(iterationContext);

		Datum continuationParam = (Datum) 0;
		if (cursorMap != NULL)
		{
			pgbson *continuation = SerializeContinuationForWorker(cursorMap, batchSize);
			continuationParam = PointerGetDatum(continuation);
		}

		ParamListInfo paramListInfo = makeParamList(1);
		paramListInfo->numParams = 1;
		paramListInfo->params[0].isnull = false;
		paramListInfo->params[0].ptype = BsonTypeId();
		paramListInfo->params[0].pflags = PARAM_FLAG_CONST;
		paramListInfo->params[0].value = continuationParam;

		Query *copiedQuery = copyObject(query);
		PlannedStmt *queryPlan = PgPlanQueryCompat(copiedQuery, NULL, cursorOptions,
												   paramListInfo);

		char *sourceText = "";
		if (EnableDebugQueryText)
		{
			bool pretty = false;
			sourceText = pg_get_querydef(query, pretty);
		}

		StreamingTupleDestReceiver *receiver = CreateStreamingTupleDestReceiver(
			arrayWriter, currentContext, batchSize,
			accumulatedSize, cursorMap);
		receiver->base.numRowsFetched = accumulatedRows;

		UpdateCustomScanState stateFunc = NULL;
		bool drainQuery = batchSize > 0;
		DrainStatementViaExecutor(queryPlan, paramListInfo, sourceText,
								  (DestReceiver *) receiver, currentContext, stateFunc,
								  drainQuery);

		TerminationReason reason = drainQuery ? receiver->terminationReason :
								   TerminationReason_BatchSizeLimit;

		/* Extract scalar results before freeing the iteration context. */
		uint64_t currentAccumulatedSize = receiver->streamingAccumulatedSize;
		accumulatedRows = receiver->base.numRowsFetched;
		accumulatedSize = receiver->base.currentAccumulatedSize;

		MemoryContextSwitchTo(oldContext);
		MemoryContextDelete(iterationContext);

		(*numIterations)++;

		if (cursorMap == NULL)
		{
			queryFullyDrained = reason == TerminationReason_CursorCompletion;
			break;
		}
		else if (reason == TerminationReason_CursorCompletion)
		{
			/*
			 * ValidateCursorCustomScanPlan ensures that we're the top most
			 * plan in the worker. Therefore, we can safely assume that
			 * we're correctly tracking sizes in the worker. Consequently,
			 * if we terminated with less than WorkerSize, we know it's
			 * a pure cursor termination. This way we avoid an additional
			 * round trip to find out whether it's actually drained.
			 */
			if (currentAccumulatedSize < (uint64_t) MaxWorkerCursorSize)
			{
				queryFullyDrained = true;
				break;
			}
		}
		else
		{
			/* We terminated because of size or batchSize limits */
			break;
		}
	}

	return queryFullyDrained;
}


bool
PlanResultHasParallelPlan(QueryCursorPlanResult *planResult)
{
	return planResult->queryPlan->parallelModeNeeded;
}


int
GetDynamicCursorCursorOptions(bool allowFastPlan)
{
	int cursorOptions = CURSOR_OPT_BINARY;
	if (EnableForwardOnlyPersistedCursors)
	{
		cursorOptions |= CURSOR_OPT_NO_SCROLL;
	}

	/* Turn on fast plan to consider statistics tupleFraction
	 * for startup path.
	 */
	if (allowFastPlan)
	{
		cursorOptions |= CURSOR_OPT_FAST_PLAN;
	}


	if (EnableDynamicCursorParallelPlans)
	{
		/* Allow the planner to consider parallel plans for the cursor. */
		cursorOptions |= CURSOR_OPT_PARALLEL_OK;
	}

	return cursorOptions;
}


QueryCursorPlanResult *
PlanDynamicQueryAndDetermineCursorType(Query *query,
									   bool allowOffsetLimitNode,
									   bool allowFastPlan,
									   bool *isDynamicStreamable)
{
	/* Deparse query text before planning since the planner may modify the query tree */
	char *sourceText = "";

	int cursorOptions = GetDynamicCursorCursorOptions(allowFastPlan);
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}

	/* Plan the query */
	ParamListInfo paramList = NULL;
	PlannedStmt *queryPlan = PgPlanQueryCompat(query, NULL, cursorOptions, paramList);

	Plan *outerPlan = queryPlan->planTree;
	*isDynamicStreamable = IsDynamicCustomScanPath(outerPlan, allowOffsetLimitNode);
	if (*isDynamicStreamable && EnableDynamicCursorEarlyIndexLockRelease)
	{
		int releasedIndexLockCount = ReleaseUnusedDynamicCursorIndexLocks(queryPlan);

		/*
		 * Log the number of unused planner index locks released for this
		 * planning call at DEBUG1.
		 */
		ereport(DEBUG1,
				(errmsg(
					 "dynamic cursor released %d unused planner index lock(s)",
					 releasedIndexLockCount)));
	}

	QueryCursorPlanResult *result = palloc0(sizeof(QueryCursorPlanResult));
	result->queryPlan = queryPlan;
	result->queryString = sourceText;
	result->cursorOptions = cursorOptions;
	result->paramList = paramList;
	return result;
}


static bool
CollectUsedIndexOids(Plan *plan, List **usedIndexOids)
{
	if (plan == NULL)
	{
		return true;
	}

	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	/*
	 * Only IndexScan, IndexOnlyScan and BitmapIndexScan reference an index by
	 * OID. To be certain we discover every referenced index we must visit every
	 * node in the plan tree. Every recognized node below either has no children
	 * or exposes them through lefttree/righttree or one of the dedicated child
	 * lists handled here. If we encounter a node type we do not recognize we
	 * cannot prove we visited all of its children, so we fail closed and return
	 * false; the caller then releases no locks.
	 */
	switch (nodeTag(plan))
	{
		/* Nodes that reference an index directly. */
		case T_IndexScan:
		{
			*usedIndexOids = list_append_unique_oid(*usedIndexOids,
													((IndexScan *) plan)->indexid);
			break;
		}

		case T_IndexOnlyScan:
		{
			*usedIndexOids = list_append_unique_oid(*usedIndexOids,
													((IndexOnlyScan *) plan)->indexid);
			break;
		}

		case T_BitmapIndexScan:
		{
			*usedIndexOids = list_append_unique_oid(*usedIndexOids,
													((BitmapIndexScan *) plan)->indexid);
			break;
		}

		/* Container nodes whose children live in dedicated fields. */
		case T_Append:
		{
			if (!CollectUsedIndexOidsFromPlans(((Append *) plan)->appendplans,
											   usedIndexOids))
			{
				return false;
			}
			break;
		}

		case T_MergeAppend:
		{
			if (!CollectUsedIndexOidsFromPlans(((MergeAppend *) plan)->mergeplans,
											   usedIndexOids))
			{
				return false;
			}
			break;
		}

		case T_BitmapAnd:
		{
			if (!CollectUsedIndexOidsFromPlans(((BitmapAnd *) plan)->bitmapplans,
											   usedIndexOids))
			{
				return false;
			}
			break;
		}

		case T_BitmapOr:
		{
			if (!CollectUsedIndexOidsFromPlans(((BitmapOr *) plan)->bitmapplans,
											   usedIndexOids))
			{
				return false;
			}
			break;
		}

		case T_SubqueryScan:
		{
			if (!CollectUsedIndexOids(((SubqueryScan *) plan)->subplan, usedIndexOids))
			{
				return false;
			}
			break;
		}

		case T_CustomScan:
		{
			if (!CollectUsedIndexOidsFromPlans(((CustomScan *) plan)->custom_plans,
											   usedIndexOids))
			{
				return false;
			}
			break;
		}

		/*
		 * Nodes with no index reference whose children (if any) are reached
		 * through lefttree/righttree below.
		 */
		case T_SeqScan:
		case T_SampleScan:
		case T_BitmapHeapScan:
		case T_TidScan:
		case T_TidRangeScan:
		case T_FunctionScan:
		case T_ValuesScan:
		case T_TableFuncScan:
		case T_CteScan:
		case T_NamedTuplestoreScan:
		case T_WorkTableScan:
		case T_Result:
		case T_ProjectSet:
		case T_Material:
		case T_Memoize:
		case T_Sort:
		case T_IncrementalSort:
		case T_Group:
		case T_Agg:
		case T_WindowAgg:
		case T_Unique:
		case T_Hash:
		case T_SetOp:
		case T_LockRows:
		case T_Limit:
		case T_Gather:
		case T_GatherMerge:
		case T_NestLoop:
		case T_MergeJoin:
		case T_HashJoin:
		case T_RecursiveUnion:
		{
			/*
			 * Gather and GatherMerge expose the plan executed by parallel workers
			 * through lefttree, so the generic child traversal below covers them.
			 */
			break;
		}

		default:
		{
			/* Unrecognized node type: fail closed. */
			return false;
		}
	}

	if (!CollectUsedIndexOids(plan->lefttree, usedIndexOids))
	{
		return false;
	}

	return CollectUsedIndexOids(plan->righttree, usedIndexOids);
}


static bool
CollectUsedIndexOidsFromPlans(List *plans, List **usedIndexOids)
{
	ListCell *cell;
	foreach(cell, plans)
	{
		if (!CollectUsedIndexOids((Plan *) lfirst(cell), usedIndexOids))
		{
			return false;
		}
	}

	return true;
}


static int
ReleaseUnusedDynamicCursorIndexLocks(PlannedStmt *queryPlan)
{
	List *usedIndexOids = NIL;
	int releasedIndexLockCount = 0;

	/*
	 * If the traversal encountered a plan node we could not descend into, a
	 * used index may have gone undetected. Releasing its lock would let
	 * execution touch the index without holding a lock, so release nothing in
	 * that case.
	 */
	if (!CollectUsedIndexOids(queryPlan->planTree, &usedIndexOids) ||
		!CollectUsedIndexOidsFromPlans(queryPlan->subplans, &usedIndexOids))
	{
		list_free(usedIndexOids);
		return 0;
	}

	/*
	 * The candidate indexes are exactly those the planner opened while building
	 * access paths: for every base relation in the finished plan's range table,
	 * that relation's index list. We recover them from the plan rather than
	 * capturing them during planning, so there is no planner-global state to
	 * manage. The relation's AccessShareLock is still held here, so its index
	 * list is stable and matches what get_relation_info locked. Only documentdb
	 * data relations are considered, mirroring ExtensionGetRelationInfoHookCore.
	 */
	ListCell *rteCell;
	foreach(rteCell, queryPlan->rtable)
	{
		RangeTblEntry *rte = (RangeTblEntry *) lfirst(rteCell);
		if (rte->rtekind != RTE_RELATION || rte->inh ||
			rte->rellockmode != AccessShareLock ||
			get_rel_namespace(rte->relid) != ApiDataNamespaceOid())
		{
			continue;
		}

		Relation relation = table_open(rte->relid, NoLock);
		List *indexOids = RelationGetIndexList(relation);
		table_close(relation, NoLock);

		ListCell *indexCell;
		foreach(indexCell, indexOids)
		{
			Oid indexOid = lfirst_oid(indexCell);

			/*
			 * Release this index lock only when both conditions hold:
			 *
			 * 1. !list_member_oid(usedIndexOids, indexOid): the executable plan
			 *    does not reference this index, so no scan will touch it and its
			 *    planner-acquired lock is unnecessary.
			 * 2. CheckRelationOidLockedByMe(indexOid, AccessShareLock, false):
			 *    this backend actually still holds an AccessShareLock on the
			 *    index. This keeps the release fail-safe (never unlock something
			 *    we do not hold, which would underflow the local lock) and
			 *    naturally matches lock multiplicity when a relation is
			 *    referenced by more than one range table entry.
			 *
			 * The count is incremented only when LockRelease reports that a
			 * lock was actually removed. UnlockRelationOid returns void and
			 * would let us count even if nothing was released, so we release
			 * through LockRelease directly and gate the count on its bool
			 * result. Index relations under the data schema are never shared
			 * catalogs, so the lock tag is always scoped to the current
			 * database, matching what UnlockRelationOid would build.
			 */
			if (!list_member_oid(usedIndexOids, indexOid) &&
				CheckRelationOidLockedByMe(indexOid, AccessShareLock, false))
			{
				LOCKTAG unusedIndexLockTag;

				/* MyDatabaseId is PostgreSQL's backend-local current database OID. */
				SET_LOCKTAG_RELATION(unusedIndexLockTag, MyDatabaseId, indexOid);
				if (LockRelease(&unusedIndexLockTag, AccessShareLock, false))
				{
					releasedIndexLockCount++;
				}
			}
		}
		list_free(indexOids);
	}

	list_free(usedIndexOids);
	return releasedIndexLockCount;
}


static void
UpdateQueryDescriptionForDynamicCursor(PlanState *planState, DestReceiver *destReceiver)
{
	DynamicStreamingTupleDestReceiver *receiver =
		(DynamicStreamingTupleDestReceiver *) destReceiver;

	receiver->topLevelPlanState = planState;

	/*
	 * Locate the dynamic streaming custom scan once, up front, from the
	 * freshly-initialized plan tree (this callback runs right after
	 * ExecutorStart). The same downward walk also reports whether a sorted
	 * GroupAggregate sits above the scan (group read-ahead), so both the cached
	 * scan state and the read-ahead flag are derived from a single traversal
	 * rather than re-walking the tree per emitted row.
	 */
	bool isGroupReadAhead = false;
	receiver->streamingCustomScanState =
		GetDynamicStreamingCustomScanState(planState, &isGroupReadAhead);
	if (receiver->streamingCustomScanState == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg(
							"Failed to get dynamic streaming custom scan state")));
	}
	receiver->isGroupedReadAhead = isGroupReadAhead;
}


pgbson *
DrainDynamicStreamingCursor(QueryCursorPlanResult *planResult,
							int batchSize, pgbson *inputContinuation,
							pgbson_array_writer *arrayWriter,
							uint32_t accumulatedSize, int64 *numRowsFetchedOut)
{
	Assert(numRowsFetchedOut != NULL);
	*numRowsFetchedOut = 0;

	DynamicStreamingTupleDestReceiver *receiver = CreateDynamicStreamingTupleDestReceiver(
		arrayWriter, CurrentMemoryContext, batchSize, accumulatedSize);
	UpdateCustomScanState stateFunc = UpdateQueryDescriptionForDynamicCursor;
	bool drainQuery = batchSize > 0;
	DrainStatementViaExecutor(planResult->queryPlan, NULL, planResult->queryString,
							  (DestReceiver *) receiver, CurrentMemoryContext, stateFunc,
							  drainQuery);

	*numRowsFetchedOut = (int64) receiver->base.numRowsFetched;

	if (!drainQuery)
	{
		return inputContinuation;
	}

	switch (receiver->terminationReason)
	{
		case TerminationReason_CursorCompletion:
		{
			return NULL;
		}

		case TerminationReason_BatchItemLimit:
		case TerminationReason_BatchSizeLimit:
		{
			return receiver->continuationDocument;
		}

		default:
		{
			ereport(ERROR, (errmsg("Unexpected termination reason: %d",
								   receiver->terminationReason)));
		}
	}
}


/*
 * Drain a tailable query by planning and executing the query and fetch the results
 * using a cursor and then drain the cursor until there are no more events available
 * currently or until the page size/batch size is reached. Note that the cursor is
 * never fully drained for a tailable cursor. It returns the last continuationDoc
 * received from the pipeline, which is required for the lastContinuationToken for
 * change stream cursors.
 */
pgbson *
DrainTailableQuery(pgbson *cursorSpec, Query *query, int batchSize,
				   int32_t *numIterations, uint32_t accumulatedSize,
				   pgbson_array_writer *arrayWriter)
{
	int32_t accumulatedRows = 0;
	pgbson *continuationDoc = NULL;

	pgbson *continuation = ExtendTailableContinuation(cursorSpec, batchSize);
	Datum continuationParam = PointerGetDatum(continuation);

	MemoryContext currentContext = CurrentMemoryContext;

	/* Plan the streaming query for the tailable cursor. */
	bool trackContinuation = true;
	Portal queryPortal = PlanStreamingQuery(query, continuationParam, trackContinuation);

	/* Drain the cursor and fetch the next page based on batchSize provided. */
	uint64_t currentAccumulatedSize = 0;
	continuationDoc = FetchTailableCursorAndWrite(queryPortal,
												  arrayWriter,
												  &accumulatedRows,
												  &currentAccumulatedSize,
												  currentContext);

	/* Close the portal since the current page is retrieved. */
	SPI_cursor_close(queryPortal);

	SPI_finish();

	if (accumulatedRows > 0)
	{
		(*numIterations)++;
	}

	return continuationDoc;
}


QueryCursorPlanResult *
PlanForcedPersistentQuery(Query *query, bool isHoldCursor, bool useFileBasedCursors)
{
	/* Set up cursor flags */
	int cursorOptions = CURSOR_OPT_BINARY;
	if (EnableForwardOnlyPersistedCursors)
	{
		cursorOptions |= CURSOR_OPT_NO_SCROLL;
	}

	/*
	 * A hold cursor option is set here, however it will be ignored when file-based
	 * cursors are used.
	 */
	if (isHoldCursor)
	{
		cursorOptions = cursorOptions | CURSOR_OPT_HOLD;
	}

	/*
	 * When this plan is destined for the file-based cursor path (hold cursor
	 * with file-based cursors enabled), the entire result is drained in one
	 * executor run and the continuation pages go to a file — no suspended
	 * portal. That execution shape supports parallel plans, so allow the
	 * planner to consider one for read-only queries. Blocking stages
	 * ($group, unindexed $sort) always take this path, and without it the
	 * expensive per-document work runs in a single process.
	 *
	 * If the plan somehow lands on the suspended-portal path instead, the
	 * executor detects the row-count-bounded fetch and simply runs the
	 * Gather leader-only — correct, just not parallel.
	 */
	if (EnableNonDynamicCursorParallelPlans &&
		isHoldCursor && useFileBasedCursors &&
		query->commandType == CMD_SELECT && !query->hasModifyingCTE)
	{
		cursorOptions |= CURSOR_OPT_PARALLEL_OK;
	}

	/* Deparse query text before planning since the planner may modify the query tree */
	char *sourceText = "";
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}

	/* Plan the query */
	ParamListInfo paramList = NULL;
	PlannedStmt *queryPlan = PgPlanQueryCompat(query, NULL, cursorOptions, paramList);

	if (query->commandType == CMD_MERGE)
	{
		/* In order to use a portal & SPI in Merge Command we need to set it to true */
		queryPlan->hasReturning = true;
	}

	QueryCursorPlanResult *result = palloc0(sizeof(QueryCursorPlanResult));
	result->queryPlan = queryPlan;
	result->queryString = sourceText;
	result->cursorOptions = cursorOptions;
	result->paramList = paramList;
	return result;
}


void
CreateAndDrainSingleBatchQuery(const char *cursorName, Query *query,
							   int batchSize, int32_t *numIterations, uint32_t
							   accumulatedSize, pgbson_array_writer *arrayWriter)
{
	/* Set up cursor flags */
	bool closeCursor = true;
	int cursorOptions = CURSOR_OPT_BINARY | CURSOR_OPT_HOLD;

	/*
	 * This path drains the whole result in one executor run: no portal to
	 * scroll backwards, no cursor left open across statements. That is
	 * exactly the shape a parallel plan requires, so let the planner
	 * consider one — without CURSOR_OPT_PARALLEL_OK it never will, and the
	 * query runs single-threaded no matter how many workers are configured.
	 *
	 * Read-only queries only: a parallel plan cannot contain writes.
	 */
	if (EnableNonDynamicCursorParallelPlans &&
		query->commandType == CMD_SELECT && !query->hasModifyingCTE)
	{
		cursorOptions |= CURSOR_OPT_PARALLEL_OK;
	}

	/* Save the context before doing SPI */
	MemoryContext currentContext = CurrentMemoryContext;

	/* Deparse query text before planning since the planner may modify the query tree */
	char *sourceText = "";
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}

	/* Plan the query */
	ParamListInfo paramList = NULL;
	PlannedStmt *queryPlan = PgPlanQueryCompat(query, NULL, cursorOptions, paramList);
	bool isSingleResult = false;
	bool useFileBasedPersistedCursorForSingleBatch = false;
	PersistentTupleDestReceiver *receiver = CreatePersistentTupleDestReceiver(
		arrayWriter,
		CurrentMemoryContext,
		batchSize,
		cursorName,
		accumulatedSize,
		closeCursor,
		isSingleResult,
		useFileBasedPersistedCursorForSingleBatch);
	UpdateCustomScanState stateFunc = NULL;
	bool drainQuery = true;
	DrainStatementViaExecutor(queryPlan, paramList, sourceText, (DestReceiver *) receiver,
							  currentContext, stateFunc, drainQuery);
}


/*
 * Given a query that needs a persistent cursor, creates the portal for that
 * query in-line and then drains it and gets the first page.
 * If "isHoldCursor" is set, marks the cursor as "WITH HOLD": This is true outside of
 * transactions (inside transactions, we bind the cursor lifetime to the x-act).
 * If "closeCursor" is set, the cursor is closed at the end of execution: This is
 * true for single page cursors.
 */
bool
CreateAndDrainPersistedQuery(const char *cursorName, QueryCursorPlanResult *result,
							 int batchSize, int32_t *numIterations, uint32_t
							 accumulatedSize,
							 pgbson_array_writer *arrayWriter, bool isHoldCursor,
							 bool closeCursor)
{
	/* If there's a new with-hold cursor, clean up any old state */

	/* We may be tempted to reuse the same cursorName so that CreatePortal
	 * drops the cursor for us but we also need to validate that the cursorId matches the
	 * getMore - so that a query like
	 * startQuery -> getMore(cursor1) -> getMore(cursor2) does not accidentally return
	 * cursor1's results.
	 */
	if (LastOpenPortalName[0] != '\0')
	{
		elog(NOTICE, "There are open held portals. Closing them");
		Portal lastPortal = GetPortalByName(LastOpenPortalName);
		if (lastPortal != NULL)
		{
			elog(LOG, "Dropping %s portal: Closing forcefully", lastPortal->name);
			PortalDrop(lastPortal, false);
		}
		else
		{
			elog(LOG, "Portal %s could not be located", LastOpenPortalName);
			LastOpenPortalName[0] = '\0';
			CursorBoundaryDocumentForOpenPortal = NULL;
			OpenPortalPageInProgress = false;
		}
	}

	/* Save the context before doing SPI */
	MemoryContext currentContext = CurrentMemoryContext;

	int cursorOptions = result->cursorOptions;
	if ((cursorOptions & CURSOR_OPT_NO_SCROLL) == 0)
	{
		/* Add Scroll if it's explicitly supported (nodeAgg sometimes doesn't support it).
		 * this is similar to spi's SPI_cursor_open_internal
		 */
		if (ExecSupportsBackwardScan(result->queryPlan->planTree))
		{
			cursorOptions |= CURSOR_OPT_SCROLL;
		}
		else
		{
			isHoldCursor = true;
		}
	}

	/* Create the cursor */
	Portal queryPortal = CreatePortal(cursorName, false, false);
	queryPortal->visible = true;
	queryPortal->cursorOptions = cursorOptions;

	if (!closeCursor && !isHoldCursor)
	{
		/* Since this could be holdable, copy the query plan to the portal context
		 * Note that this is cleared anyway when we call HoldPortal (portal->stmts is
		 * NULLed out) so we don't need to copy this plan. Note that in transactions
		 * we don't hold the cursor so we need to copy the plan.
		 */
		MemoryContextSwitchTo(queryPortal->portalContext);
		result->queryPlan = copyObject(result->queryPlan);
		MemoryContextSwitchTo(currentContext);
	}

	/* Set the plan into the portal  */
	PortalDefineQuery(queryPortal, NULL, result->queryString,
					  CMDTAG_SELECT,
					  list_make1(result->queryPlan),
					  NULL);

	/* Start execution */
	PortalStart(queryPortal, result->paramList, 0, GetActiveSnapshot());

	if (!closeCursor)
	{
		/* Copy the cursor name to the last opened cursor */
		strcpy(LastOpenPortalName, queryPortal->name);
		OpenPortalPageInProgress = false;

		/* Add a copy hook */
		if (queryPortal->cleanup != &PortalCleanup)
		{
			ereport(ERROR, (errmsg("cleanup is overridden. This is unsupported")));
		}

		queryPortal->cleanup = CleanupPortalState;
	}

	if (SPI_connect() != SPI_OK_CONNECT)
	{
		ereport(ERROR, (errmsg("could not connect to SPI manager")));
	}

	pgbson *pendingDocument = NULL;
	int32_t numRowsFetched = 0;
	uint64_t currentAccumulatedSize = 0;
	TerminationReason reason = FetchCursorAndWriteUntilPageOrSize(queryPortal, batchSize,
																  arrayWriter,
																  &accumulatedSize,
																  &pendingDocument,
																  &numRowsFetched,
																  &currentAccumulatedSize,
																  currentContext);

	if (!closeCursor)
	{
		CursorBoundaryDocumentForOpenPortal = pendingDocument;
	}

	if (!closeCursor && isHoldCursor &&
		reason != TerminationReason_CursorCompletion)
	{
		/* There's more to this cursor and needs continuation, hold the portal */
		HoldPortal(queryPortal);
	}

	if (closeCursor || (reason == TerminationReason_CursorCompletion))
	{
		SPI_cursor_close(queryPortal);
	}

	SPI_finish();
	return reason == TerminationReason_CursorCompletion;
}


bytea *
CreateAndDrainPersistedQueryWithFiles(const char *cursorName,
									  QueryCursorPlanResult *result,
									  int batchSize, int32_t *numIterations, uint32_t
									  accumulatedSize,
									  pgbson_array_writer *arrayWriter, bool closeCursor,
									  bool useFileBasedCursors)
{
	/* Save the context before doing SPI */
	MemoryContext currentContext = CurrentMemoryContext;

	bool isSingleResult = false;
	PersistentTupleDestReceiver *receiver = CreatePersistentTupleDestReceiver(arrayWriter,
																			  CurrentMemoryContext,
																			  batchSize,
																			  cursorName,
																			  accumulatedSize,
																			  closeCursor,
																			  isSingleResult,
																			  useFileBasedCursors);
	UpdateCustomScanState stateFunc = NULL;
	bool drainQuery = true;
	DrainStatementViaExecutor(result->queryPlan, result->paramList, result->queryString,
							  (DestReceiver *) receiver,
							  currentContext, stateFunc, drainQuery);

	/* return the continuation state */
	return receiver->continuationState;
}


/*
 * Given a query that is a point read query, creates the portal for that
 * query in-line and then drains it and gets the first page.
 * Tries to apply a fast-path planner for point reads - if it fails
 * then falls back to default planning.
 */
void
CreateAndDrainPointReadQuery(const char *cursorName, Query *query,
							 int32_t *numIterations, uint32_t
							 accumulatedSize,
							 pgbson_array_writer *arrayWriter)
{
	/* Set up cursor flags */
	int cursorOptions = CURSOR_OPT_BINARY;

	/* Save the context before doing SPI */
	MemoryContext currentContext = CurrentMemoryContext;

	/* Deparse query text before planning since the planner may modify the query tree */
	char *sourceText = "";
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}

	/* Plan the query */
	ParamListInfo paramList = NULL;
	PlannedStmt *queryPlan = TryCreatePointReadPlan(query);
	if (queryPlan == NULL)
	{
		ereport(DEBUG1, (errmsg("Falling back to default postgres planner")));
		queryPlan = PgPlanQueryCompat(query, NULL, cursorOptions, paramList);
	}

	int32_t batchSize = INT32_MAX;
	bool closeCursor = true;
	bool isSingleResult = false;
	bool useFileBasedPersistedCursorForPointRead = false;
	PersistentTupleDestReceiver *receiver = CreatePersistentTupleDestReceiver(
		arrayWriter,
		CurrentMemoryContext,
		batchSize, cursorName,
		accumulatedSize,
		closeCursor,
		isSingleResult,
		useFileBasedPersistedCursorForPointRead);
	UpdateCustomScanState stateFunc = NULL;
	bool drainQuery = true;
	DrainStatementViaExecutor(queryPlan, paramList, sourceText,
							  (DestReceiver *) receiver, currentContext, stateFunc,
							  drainQuery);
}


/*
 * ---- Streaming DestReceiver callbacks ----
 */
static void
StreamingDestReceiverStartup(DestReceiver *destReceiver, int operation,
							 TupleDesc inputTupleDesc)
{
	if (inputTupleDesc->natts != 2)
	{
		ereport(ERROR, (errmsg(
							"Cursor return more than 2 column not supported: Found %d. This is a bug",
							inputTupleDesc->natts)));
	}

	if (TupleDescAttr(inputTupleDesc, 0)->atttypid != BsonTypeId() ||
		TupleDescAttr(inputTupleDesc, 1)->atttypid != BsonTypeId())
	{
		ereport(ERROR, (errmsg(
							"Cursor return cannot be anything other than Bson. This is a bug")));
	}
}


static bool
StreamingDestReceiverReceive(TupleTableSlot *slot,
							 DestReceiver *destReceiver)
{
	StreamingTupleDestReceiver *receiver =
		(StreamingTupleDestReceiver *) destReceiver;
	BsonStoreTupleDestReceiverBase *base = &receiver->base;

	bool isNull = false;
	Datum result = slot_getattr(slot, 1, &isNull);
	if (isNull)
	{
		/*
		 * For streaming receivers: NULL data rows are skipped.
		 * Return true (continue) so the executor keeps sending rows.
		 */
		return true;
	}

	pgbson *documentValue = DatumGetPgBsonPacked(result);
	uint32_t datumSize = VARSIZE_ANY_EXHDR(documentValue);

	if (datumSize > BSON_MAX_ALLOWED_SIZE)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BSONOBJECTTOOLARGE),
						errmsg("Size %u is larger than MaxDocumentSize %u",
							   datumSize, BSON_MAX_ALLOWED_SIZE)));
	}

	receiver->streamingAccumulatedSize += datumSize;

	int64_t totalSize = base->currentAccumulatedSize + datumSize +
						PER_DOC_OVERHEAD;

	bool sizeLimitReached = (totalSize >= BSON_MAX_ALLOWED_SIZE &&
							 base->numRowsFetched > 0);
	if (sizeLimitReached ||
		base->numRowsFetched >= (uint32_t) base->batchSize)
	{
		receiver->terminationReason = sizeLimitReached ?
									  TerminationReason_BatchSizeLimit :
									  TerminationReason_BatchItemLimit;
		return false;
	}

	MemoryContext oldContext = MemoryContextSwitchTo(base->writerContext);
	PgbsonArrayWriterWriteDocument(base->writer, documentValue);
	MemoryContextSwitchTo(oldContext);

	base->numRowsFetched++;
	base->currentAccumulatedSize += (datumSize + PER_DOC_OVERHEAD);

	/* Process continuation token (column 2) and update the cursor map. */
	bool isContinuationNull = false;
	Datum continuationDatum = slot_getattr(slot, 2, &isContinuationNull);
	if (!isContinuationNull)
	{
		pgbson *continuation = DatumGetPgBsonPacked(continuationDatum);
		MemoryContext oldCtx = MemoryContextSwitchTo(base->writerContext);
		UpdateCursorInContinuationMap(continuation,
									  receiver->cursorMap);
		MemoryContextSwitchTo(oldCtx);
	}

	return true;
}


static void
StreamingDestReceiverShutdown(DestReceiver *destReceiver)
{
	/* Nothing to do for streaming receivers. */
}


static void
StreamingDestReceiverDestroy(DestReceiver *destReceiver)
{
	/* nothing to do */
}


/*
 * ---- Dynamic Streaming DestReceiver callbacks ----
 */
static void
DynamicStreamingDestReceiverStartup(DestReceiver *destReceiver, int operation,
									TupleDesc inputTupleDesc)
{
	/* Nothing to do at the moment */
}


static bool
DynamicStreamingDestReceiverReceive(TupleTableSlot *slot,
									DestReceiver *destReceiver)
{
	DynamicStreamingTupleDestReceiver *receiver =
		(DynamicStreamingTupleDestReceiver *) destReceiver;
	BsonStoreTupleDestReceiverBase *base = &receiver->base;

	bool isNull = false;
	Datum result = slot_getattr(slot, 1, &isNull);
	if (isNull)
	{
		/*
		 * For streaming receivers: NULL data rows are skipped.
		 * Return true (continue) so the executor keeps sending rows.
		 */
		return true;
	}

	pgbson *documentValue = DatumGetPgBsonPacked(result);
	uint32_t datumSize = VARSIZE_ANY_EXHDR(documentValue);

	if (datumSize > BSON_MAX_ALLOWED_SIZE)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BSONOBJECTTOOLARGE),
						errmsg("Size %u is larger than MaxDocumentSize %u",
							   datumSize, BSON_MAX_ALLOWED_SIZE)));
	}

	int64_t totalSize = base->currentAccumulatedSize + datumSize +
						PER_DOC_OVERHEAD;

	MemoryContext oldContext;
	bool sizeLimitReached = (totalSize >= BSON_MAX_ALLOWED_SIZE &&
							 base->numRowsFetched > 0);

	/*
	 * When batch limits are reached, capture the continuation BEFORE writing
	 * the current tuple. This means the continuation points to a tuple that
	 * was fetched but NOT emitted. On resume, SkipWithUserContinuation uses
	 * returnOnEquality=true so that the exact-match tuple is re-yielded
	 * instead of skipped.
	 *
	 * For plans with a streaming grouping node on top (isGroupedReadAhead), the
	 * grouping node has already read one row past the group being emitted, so
	 * at this point the underlying scan sits at the start of the group *after*
	 * the rejected one. Capturing here would skip the rejected group entirely.
	 * Instead continuationDocument was already snapshotted right after the last
	 * emitted group (below), which points at the first row of the rejected
	 * group - exactly where the next page must resume - so we leave it as-is.
	 */
	if (sizeLimitReached ||
		base->numRowsFetched >= (uint32_t) base->batchSize)
	{
		if (!receiver->isGroupedReadAhead)
		{
			oldContext = MemoryContextSwitchTo(base->writerContext);
			receiver->continuationDocument = GetContinuationFromCustomScan(
				receiver->streamingCustomScanState);
			MemoryContextSwitchTo(oldContext);
		}
		receiver->terminationReason = sizeLimitReached ?
									  TerminationReason_BatchSizeLimit :
									  TerminationReason_BatchItemLimit;
		return false;
	}

	oldContext = MemoryContextSwitchTo(base->writerContext);
	PgbsonArrayWriterWriteDocument(base->writer, documentValue);
	MemoryContextSwitchTo(oldContext);

	base->numRowsFetched++;
	base->currentAccumulatedSize += (datumSize + PER_DOC_OVERHEAD);

	/*
	 * For grouped read-ahead plans, snapshot the continuation into
	 * continuationDocument right after emitting each group. Because the grouping
	 * node has already fetched the first row of the *next* group to complete the
	 * one just written, the underlying scan is positioned exactly where the next
	 * page should resume. We keep only the latest snapshot so that whichever
	 * group turns out to be the last emitted one (whether the batch stops on an
	 * item or size limit), the retained continuation resumes at the immediately
	 * following group. On natural cursor completion this value is ignored
	 * (GetContinuation returns NULL for TerminationReason_CursorCompletion).
	 */
	if (receiver->isGroupedReadAhead)
	{
		oldContext = MemoryContextSwitchTo(base->writerContext);
		if (receiver->continuationDocument != NULL)
		{
			pfree(receiver->continuationDocument);
		}
		receiver->continuationDocument = GetContinuationFromCustomScan(
			receiver->streamingCustomScanState);
		MemoryContextSwitchTo(oldContext);
	}

	return true;
}


static void
DynamicStreamingDestReceiverShutdown(DestReceiver *destReceiver)
{
	/* Nothing to do for dynamic streaming receivers. */
}


static void
DynamicStreamingDestReceiverDestroy(DestReceiver *destReceiver)
{
	/* nothing to do */
}


/*
 * ---- Persistent DestReceiver callbacks ----
 */
static void
PersistentDestReceiverStartup(DestReceiver *destReceiver, int operation,
							  TupleDesc inputTupleDesc)
{
	/* No tuple-descriptor validation needed for persistent receivers. */
}


static bool
PersistentDestReceiveCore(pgbson *resultBson,
						  PersistentTupleDestReceiver *receiver)
{
	BsonStoreTupleDestReceiverBase *base = &receiver->base;
	uint32_t datumSize = VARSIZE_ANY_EXHDR(resultBson);

	/* if the new total size is > Max Bson Size */
	if (datumSize > BSON_MAX_ALLOWED_SIZE)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BSONOBJECTTOOLARGE),
						errmsg("Size %u is larger than MaxDocumentSize %u",
							   datumSize, BSON_MAX_ALLOWED_SIZE)));
	}

	int64_t totalSize = base->currentAccumulatedSize + datumSize +
						PER_DOC_OVERHEAD;

	/* we need to allow at least 1 tuple per response. */
	bool sizeLimitReached = (totalSize >= BSON_MAX_ALLOWED_SIZE &&
							 base->numRowsFetched > 0);

	if (sizeLimitReached ||
		(base->numRowsFetched >= (uint32_t) base->batchSize))
	{
		/* We exhausted the current batch. We need to either persist or move on */
		if (receiver->closeCursor)
		{
			/* We need to close the cursor stop - no point enumerating any further */
			return false;
		}
		else if (receiver->useFileBasedCursors)
		{
			if (receiver->cursorFileState == NULL)
			{
				MemoryContext oldContext = MemoryContextSwitchTo(
					base->writerContext);
				receiver->cursorFileState = CreateCursorFile(
					receiver->cursorName, receiver->useFileBasedCursors);
				MemoryContextSwitchTo(oldContext);
			}

			/* Dump the tuple into the cursor state */
			WriteToCursorFile(receiver->cursorFileState, resultBson);
		}
		else
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"Cursor based paging with DestReceiver is not supported yet - this codepath should not be hit")));
		}
	}
	else
	{
		/* We need to create a persistent hold store and dump the tuple there. */
		MemoryContext oldContext = MemoryContextSwitchTo(base->writerContext);
		PgbsonArrayWriterWriteDocument(base->writer, resultBson);
		MemoryContextSwitchTo(oldContext);
		base->numRowsFetched++;
		base->currentAccumulatedSize += (datumSize + PER_DOC_OVERHEAD);
	}

	return true;
}


static bool
PersistentDestReceiverReceive(TupleTableSlot *slot,
							  DestReceiver *destReceiver)
{
	PersistentTupleDestReceiver *receiver =
		(PersistentTupleDestReceiver *) destReceiver;
	BsonStoreTupleDestReceiverBase *base = &receiver->base;

	bool isNull = false;
	Datum result = slot_getattr(slot, 1, &isNull);
	if (isNull)
	{
		if (receiver->isSingleResult)
		{
			/*
			 * For single-result receivers (count/distinct): NULL means "no data".
			 * Return false (stop) — nothing to fetch; the caller reads
			 * receiver->singleResult which stays NULL.
			 */
			return false;
		}
		else
		{
			/*
			 * For multi-row persistent receivers: NULL data rows are
			 * skipped.  Return true (continue) so the executor keeps sending
			 * rows, matching the old SPI path behaviour.  The col2 continuation
			 * token is intentionally not processed here — for non-tailable
			 * cursors the old SPI path (FetchCursorAndWriteUntilPageOrSize)
			 * also skips continuation when isDataNull is true.  Tailable
			 * cursors use a separate code path (DrainTailableQuery /
			 * FetchTailableCursorAndWriteUntilPageOrSize).
			 */
			return true;
		}
	}

	if (receiver->isSingleResult)
	{
		MemoryContext oldContext = MemoryContextSwitchTo(base->writerContext);
		receiver->singleResult = (pgbson *) PG_DETOAST_DATUM_COPY(result);
		MemoryContextSwitchTo(oldContext);
		return false; /* stop after first row */
	}

	pgbson *resultBson = DatumGetPgBsonPacked(result);
	return PersistentDestReceiveCore(resultBson, receiver);
}


static void
PersistentDestReceiverShutdown(DestReceiver *destReceiver)
{
	PersistentTupleDestReceiver *receiver =
		(PersistentTupleDestReceiver *) destReceiver;
	if (receiver->cursorFileState != NULL)
	{
		receiver->continuationState = CursorFileStateClose(
			receiver->cursorFileState, receiver->base.writerContext);
	}
}


static void
PersistentDestReceiverDestroy(DestReceiver *destReceiver)
{
	/* nothing to do */
}


/*
 * ---- Constructor functions ----
 */
static StreamingTupleDestReceiver *
CreateStreamingTupleDestReceiver(pgbson_array_writer *arrayWriter,
								 MemoryContext writerContext,
								 int32_t batchSize,
								 uint32_t accumulatedSize,
								 HTAB *cursorMap)
{
	StreamingTupleDestReceiver *receiver =
		(StreamingTupleDestReceiver *) palloc0(sizeof(StreamingTupleDestReceiver));

	receiver->base.pub.rStartup = StreamingDestReceiverStartup;
	receiver->base.pub.receiveSlot = StreamingDestReceiverReceive;
	receiver->base.pub.rShutdown = StreamingDestReceiverShutdown;
	receiver->base.pub.rDestroy = StreamingDestReceiverDestroy;
	receiver->base.currentAccumulatedSize = accumulatedSize;
	receiver->base.writerContext = writerContext;
	receiver->base.batchSize = batchSize;
	receiver->base.writer = arrayWriter;

	receiver->cursorMap = cursorMap;
	receiver->terminationReason = TerminationReason_CursorCompletion;

	return receiver;
}


static DynamicStreamingTupleDestReceiver *
CreateDynamicStreamingTupleDestReceiver(pgbson_array_writer *arrayWriter,
										MemoryContext writerContext,
										int32_t batchSize,
										uint32_t accumulatedSize)
{
	DynamicStreamingTupleDestReceiver *receiver =
		(DynamicStreamingTupleDestReceiver *) palloc0(
			sizeof(DynamicStreamingTupleDestReceiver));

	receiver->base.pub.rStartup = DynamicStreamingDestReceiverStartup;
	receiver->base.pub.receiveSlot = DynamicStreamingDestReceiverReceive;
	receiver->base.pub.rShutdown = DynamicStreamingDestReceiverShutdown;
	receiver->base.pub.rDestroy = DynamicStreamingDestReceiverDestroy;
	receiver->base.currentAccumulatedSize = accumulatedSize;
	receiver->base.writerContext = writerContext;
	receiver->base.batchSize = batchSize;
	receiver->base.writer = arrayWriter;
	receiver->continuationDocument = NULL;
	receiver->terminationReason = TerminationReason_CursorCompletion;

	return receiver;
}


static PersistentTupleDestReceiver *
CreatePersistentTupleDestReceiver(pgbson_array_writer *arrayWriter,
								  MemoryContext writerContext,
								  int32_t batchSize, const char *cursorName,
								  uint32_t accumulatedSize, bool closeCursor,
								  bool isSingleResult, bool useFileBasedCursors)
{
	PersistentTupleDestReceiver *destReceiver =
		(PersistentTupleDestReceiver *) palloc0(sizeof(PersistentTupleDestReceiver));

	destReceiver->base.pub.rStartup = PersistentDestReceiverStartup;
	destReceiver->base.pub.receiveSlot = PersistentDestReceiverReceive;
	destReceiver->base.pub.rShutdown = PersistentDestReceiverShutdown;
	destReceiver->base.pub.rDestroy = PersistentDestReceiverDestroy;
	destReceiver->base.currentAccumulatedSize = accumulatedSize;
	destReceiver->base.writerContext = writerContext;
	destReceiver->base.batchSize = batchSize;
	destReceiver->cursorName = cursorName;
	destReceiver->closeCursor = closeCursor;
	destReceiver->isSingleResult = isSingleResult;
	destReceiver->useFileBasedCursors = useFileBasedCursors;

	if (isSingleResult)
	{
		destReceiver->singleResult = NULL;
	}
	else
	{
		destReceiver->base.writer = arrayWriter;
	}

	return destReceiver;
}


/*
 * For pure local execution, we know that we're parented by a
 * function call, which has set up a Portal, a Snapshot and Transaction context.
 * We can continue execution directly here. To execute this, we build a plan,
 * start the executor and run it directly. Additionally, since we know we're pulling
 * bson, we can create a custom DestReceiver that receives tuples directly into
 * the target pgbson_array_writer. This avoids any temporary stores that would
 * hold the data and instead just write it out to the target.
 *
 */
static void
DrainStatementViaExecutor(PlannedStmt *queryPlan, ParamListInfo paramList, const
						  char *sourceText,
						  DestReceiver *destReceiver, MemoryContext currentContext,
						  UpdateCustomScanState updateFunc, bool drainQuery)
{
	ScanDirection scanDirection = ForwardScanDirection;
	QueryEnvironment *queryEnv = create_queryEnv();
	int eflags = 0;

	MemoryContext localContext = AllocSetContextCreate(currentContext,
													   "DocumentDBExecutePlan",
													   ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldContext = MemoryContextSwitchTo(localContext);

	/* Create a QueryDesc for the query */
	QueryDesc *queryDesc = CreateQueryDesc(queryPlan, sourceText,
										   GetActiveSnapshot(), InvalidSnapshot,
										   (DestReceiver *) destReceiver, paramList,
										   queryEnv, 0);

	ExecutorStart(queryDesc, eflags);

	/* drainQuery=false means no documents should be returned; skip executor after startup. */
	if (drainQuery)
	{
		if (updateFunc)
		{
			updateFunc(queryDesc->planstate, destReceiver);
		}

		ExecutorRun_Compat(queryDesc, scanDirection, 0L, true);
	}

	ExecutorFinish(queryDesc);
	ExecutorEnd(queryDesc);

	FreeQueryDesc(queryDesc);
	MemoryContextSwitchTo(oldContext);
	MemoryContextDelete(localContext);
}


/*
 * Given a query that is pre-created, Creates a "Portal" for that query
 * and executes that query inline, updating the target writer with the
 * output of the query. This assumes that the query is streamable.
 * The output documents are then written to the array_writer.
 */
static Portal
PlanStreamingQuery(Query *query, Datum parameter, bool trackContinuation)
{
	int cursorOptions = CURSOR_OPT_NO_SCROLL | CURSOR_OPT_BINARY;
	ParamListInfo paramListInfo = makeParamList(1);
	paramListInfo->numParams = 1;
	paramListInfo->params[0].isnull = false;
	paramListInfo->params[0].ptype = BsonTypeId();
	paramListInfo->params[0].pflags = PARAM_FLAG_CONST;
	paramListInfo->params[0].value = parameter;

	/* Plan the query */

	/* TODO: We copy the query since the planner might modify it inline.
	 * This can be removed once the Replacement of "CURSOR" with its param
	 * requirement goes away.
	 */
	Query *copiedQuery = copyObject(query);
	PlannedStmt *queryPlan = PgPlanQueryCompat(copiedQuery, NULL, cursorOptions,
											   paramListInfo);

	Portal queryPortal = CreateNewPortal();
	queryPortal->visible = false;
	queryPortal->cursorOptions = cursorOptions;

	/* Set the plan in the cursor for this iteration */
	char *sourceText = "";
	if (EnableDebugQueryText)
	{
		bool pretty = false;
		sourceText = pg_get_querydef(query, pretty);
	}
	PortalDefineQuery(queryPortal, NULL, sourceText,
					  CMDTAG_SELECT,
					  list_make1(queryPlan),
					  NULL);

	/* Trigger execution (Start the ExecEngine etc.) */
	PortalStart(queryPortal, paramListInfo, 0, GetActiveSnapshot());

	if (SPI_connect() != SPI_OK_CONNECT)
	{
		ereport(ERROR, (errmsg("could not connect to SPI manager")));
	}


	/* Create a new portal for the streaming cursor - this will be removed
	 * At the end of this method. This is okay since on failure the TXN gets rolled back
	 * and with it, the cursor.
	 */
	if (trackContinuation)
	{
		if (queryPortal->tupDesc->natts != 2)
		{
			ereport(ERROR, (errmsg(
								"Cursor return more than 2 column not supported: Found %d. This is a bug",
								queryPortal->tupDesc->natts)));
		}

		if (TupleDescAttr(queryPortal->tupDesc, 0)->atttypid != BsonTypeId() ||
			TupleDescAttr(queryPortal->tupDesc, 1)->atttypid != BsonTypeId())
		{
			ereport(ERROR, (errmsg(
								"Cursor return cannot be anything other than Bson. This is a bug")));
		}
	}
	else
	{
		if (queryPortal->tupDesc->natts < 1)
		{
			ereport(ERROR, (errmsg(
								"Cursor returning less than 1 column not supported. This is a bug")));
		}

		if (TupleDescAttr(queryPortal->tupDesc, 0)->atttypid != BsonTypeId())
		{
			ereport(ERROR, (errmsg(
								"Cursor return cannot be anything other than Bson. This is a bug")));
		}
	}
	return queryPortal;
}


static void
CleanupPortalState(Portal portal)
{
	LastOpenPortalName[0] = '\0';
	CursorBoundaryDocumentForOpenPortal = NULL;
	OpenPortalPageInProgress = false;
	portal->cleanup = PortalCleanup;
	PortalCleanup(portal);
}


/*
 * This is a copy of HoldPortal in portalmem.c
 * Essentially we have this called in Commit at the outer end of the request
 * However, since the distribution layer doesn't have a ReScan implementation, if we have partially
 * scanned, when it rewinds, it simply keeps its position. This means we end up
 * missing rows that are part of the query. By holding the portal up-front, we
 * make sure that all the rows are in our HoldStore and then we enumerate it.
 *
 * NO_SCROLL portals do not rewind: they store only unread rows, while the fetched
 * document saved for the next getMore stays in portalContext. Without NO_SCROLL,
 * scrollable storage lets the next getMore refetch the current row.
 */
static void
HoldPortal(Portal portal)
{
	/*
	 * Note that PersistHoldablePortal() must release all resources used by
	 * the portal that are local to the creating transaction.
	 * Unless NO_SCROLL is set, we need backwards scan on the tuplestore here,
	 * so ensure we set SCROLL on the portal.
	 */
	if ((portal->cursorOptions & CURSOR_OPT_NO_SCROLL) == 0)
	{
		portal->cursorOptions |= CURSOR_OPT_SCROLL;
	}
	PortalCreateHoldStore(portal);

	PersistHoldablePortal(portal);

	/* drop cached plan reference, if any */
	if (portal->cplan)
	{
		ReleaseCachedPlan(portal->cplan, NULL);
		portal->cplan = NULL;

		/*
		 * We must also clear portal->stmts which is now a dangling reference
		 * to the cached plan's plan list.  This protects any code that might
		 * try to examine the Portal later.
		 */
		portal->stmts = NIL;
	}

	/*
	 * Any resources belonging to the portal will be released in the upcoming
	 * transaction-wide cleanup; the portal will no longer have its own
	 * resources.
	 */
	portal->resowner = NULL;

	/*
	 * Having successfully exported the holdable cursor, mark it as not
	 * belonging to this transaction.
	 */
	portal->createSubid = InvalidSubTransactionId;
	portal->activeSubid = InvalidSubTransactionId;
	portal->createLevel = 0;
}


/*
 * Given a prior cursor that was already created, drains the next page
 * of documents from the cursor.
 */
bool
DrainPersistedCursor(const char *cursorName, int batchSize,
					 int32_t *numIterations, uint32_t accumulatedSize,
					 pgbson_array_writer *arrayWriter)
{
	/* Save the context before doing SPI */
	MemoryContext currentContext = CurrentMemoryContext;
	if (SPI_connect() != SPI_OK_CONNECT)
	{
		ereport(ERROR, (errmsg("could not connect to SPI manager")));
	}

	/* Open the cursor once across multiple iterations */
	Portal portal = SPI_cursor_find(cursorName);

	/* Reject unrelated portals and continuations whose previous page failed. */
	if (portal == NULL || OpenPortalPageInProgress || strcmp(portal->name,
															 LastOpenPortalName) != 0)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_CURSORNOTFOUND),
						errmsg("Failed to locate the cursor in the specified store.")));
	}

	int32_t numRowsFetched = 0;
	uint64_t currentAccumulatedSize = 0;
	OpenPortalPageInProgress = true;
	TerminationReason reason = FetchCursorAndWriteUntilPageOrSize(portal, batchSize,
																  arrayWriter,
																  &accumulatedSize,
																  &
																  CursorBoundaryDocumentForOpenPortal,
																  &numRowsFetched,
																  &currentAccumulatedSize,
																  currentContext);
	if (reason == TerminationReason_CursorCompletion)
	{
		SPI_cursor_close(portal);
	}
	SPI_finish();
	OpenPortalPageInProgress = false;
	return reason == TerminationReason_CursorCompletion;
}


bytea *
DrainPersistedFileCursor(const char *cursorName, int batchSize,
						 int32_t *numIterations, uint32_t accumulatedSize,
						 pgbson_array_writer *arrayWriter, bytea *cursorFileState,
						 bool useFileBasedCursors)
{
	if (!useFileBasedCursors)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
						errmsg("File based cursor is not enabled")));
	}

	CursorFileState *cursorState = DeserializeFileState(cursorFileState,
														useFileBasedCursors);

	bool closeCursor = true;
	bool isSingleResult = false;
	PersistentTupleDestReceiver *destReceiver = CreatePersistentTupleDestReceiver(
		arrayWriter,
		CurrentMemoryContext,
		batchSize, cursorName,
		accumulatedSize,
		closeCursor,
		isSingleResult,
		useFileBasedCursors);
	destReceiver->cursorFileState = cursorState;

	pgbson *nextDocument = ReadFromCursorFile(cursorState);
	while (nextDocument != NULL)
	{
		if (!PersistentDestReceiveCore(nextDocument, destReceiver))
		{
			/* Batch size limit reached */
			break;
		}

		pfree(nextDocument);
		nextDocument = ReadFromCursorFile(cursorState);
	}

	PersistentDestReceiverShutdown((DestReceiver *) destReceiver);

	if (nextDocument == NULL)
	{
		return NULL;
	}

	return destReceiver->continuationState;
}


static void
SavePendingCursorDocument(Portal portal, pgbson *documentValue, pgbson **pendingDocument)
{
	if (*pendingDocument == NULL)
	{
		MemoryContext oldContext = MemoryContextSwitchTo(portal->portalContext);
		*pendingDocument = PgbsonCloneFromPgbson(documentValue);
		MemoryContextSwitchTo(oldContext);
	}
}


/*
 * Fetches the next page from the given cursor up until MaxBsonSize
 * or batchSize and writes it to the cursor bson array.
 *
 * NO_SCROLL portals save the fetched document if it cannot be returned, then
 * consume it before fetching another row on the next call. Without NO_SCROLL,
 * the next call refetches the current row.
 */
static TerminationReason
FetchCursorAndWriteUntilPageOrSize(Portal portal, int32_t batchSize,
								   pgbson_array_writer *writer,
								   uint32_t *accumulatedSize,
								   pgbson **pendingDocument,
								   int32_t *numRowsFetched,
								   uint64_t *currentAccumulatedSize,
								   MemoryContext writerContext)
{
	TerminationReason reason;

	/* Keep the portal's creation mode even if the GUC changes between pages. */
	bool isForwardOnly = (portal->cursorOptions & CURSOR_OPT_NO_SCROLL) != 0;

	/* BatchSize = 0 means we don't actually move the cursor forward */
	if (batchSize == 0)
	{
		return TerminationReason_BatchItemLimit;
	}

	/*
	 * If the cursor has never been enumerated, fetch once when we start.
	 * Otherwise, we bailed on this cursor due to size/batch limits which
	 * means it's already positioned to the current row.
	 * NO_SCROLL portals consume saved document first, then always fetch
	 * forward instead of refetching the current row.
	 */
	bool shouldFetch = isForwardOnly || portal->portalPos == 0;

	while (true)
	{
		pgbson *documentValue = *pendingDocument;
		if (documentValue == NULL)
		{
			SPI_cursor_fetch(portal, true, shouldFetch ? 1 : 0);
			if (SPI_processed == 0)
			{
				return TerminationReason_CursorCompletion;
			}

			shouldFetch = true;
			if (!SPI_tuptable || SPI_tuptable->tupdesc->natts < 1)
			{
				continue;
			}

			bool isDataNull = false;
			Datum resultDatum = SPI_getbinval(SPI_tuptable->vals[0],
											  SPI_tuptable->tupdesc, 1, &isDataNull);
			if (isDataNull)
			{
				continue;
			}

			documentValue = DatumGetPgBsonPacked(resultDatum);
		}

		/*
		 * Save an unreturned document only for normal page limits below.
		 * Validation errors propagate without resetting OpenPortalPageInProgress
		 * in DrainPersistedCursor, making subsequent getMore calls fail with
		 * CursorNotFound in both scroll modes. A held portal can survive a
		 * statement error after advancing past multiple documents, but its
		 * failed page cannot be replayed. Saving only the failing document would
		 * not restore earlier documents written to the discarded response.
		 */
		bool isCursorTerminated = ProcessCursorResultDocument(documentValue, &reason,
															  accumulatedSize, batchSize,
															  numRowsFetched,
															  currentAccumulatedSize,
															  writerContext, writer);

		if (isCursorTerminated)
		{
			if (isForwardOnly)
			{
				SavePendingCursorDocument(portal, documentValue, pendingDocument);
			}
			return reason;
		}

		if (*pendingDocument != NULL)
		{
			pfree(*pendingDocument);
			*pendingDocument = NULL;
		}
	}
}


/*
 * Fetches the next page from the given cursor and writes it to the cursor
 * bson array. Also updates the cursorMap if provided. For tailable cursors,
 * it returns the last resume token received from the pipeline. Also handling of the
 * empty batch is different for tailable cursors. If the batch is empty,
 * the resume token should still be fetched and returned to the
 * user.
 */
static pgbson *
FetchTailableCursorAndWrite(Portal portal,
							pgbson_array_writer *writer,
							int32_t *numRowsFetched,
							uint64_t *currentAccumulatedSize,
							MemoryContext writerContext)
{
	pgbson *continuationToken = NULL;

	/* NOTE: For tailable cursors, we should fetch the continuation token even if the
	 * batch size is 0. So the condition if (batchSize == 0) not needed here.
	 */

	while (true)
	{
		/* move forward 1. */
		SPI_cursor_fetch(portal, true, 1);

		bool hasMore = SPI_processed >= 1;
		if (!hasMore)
		{
			/* continuationToken already lives in writerContext. */
			return continuationToken;
		}

		/* Process the "Data" attribute from the row fetched above. */
		int tupleNumber = 0;
		bool isDataNull = false;
		bool isContinuationNull = false;
		Datum dataDatum = SPI_getbinval(SPI_tuptable->vals[tupleNumber],
										SPI_tuptable->tupdesc,
										TAILABLE_CURSOR_DATA_ATTRIB_NUM,
										&isDataNull);
		Datum continuationDatum = SPI_getbinval(SPI_tuptable->vals[tupleNumber],
												SPI_tuptable->tupdesc,
												TAILABLE_CURSOR_CONTINUATION_ATTRIB_NUM,
												&isContinuationNull);

		if (!isDataNull)
		{
			pgbson *documentValue = DatumGetPgBsonPacked(dataDatum);

			/* copy and insert the tuple */
			MemoryContext spiContext = MemoryContextSwitchTo(writerContext);
			PgbsonArrayWriterWriteDocument(writer, documentValue);
			MemoryContextSwitchTo(spiContext);

			(*numRowsFetched)++;
			*currentAccumulatedSize += PgbsonGetBsonSize(documentValue) +
									   PER_DOC_OVERHEAD;
		}

		/* We need continuation token from last row */
		if (!isContinuationNull)
		{
			/*
			 * Copy into writerContext so the token outlives the next
			 * SPI_cursor_fetch (which resets SPI_tuptable). Free the prior
			 * iteration's copy to avoid leaking in long-running batches.
			 */
			MemoryContext spiContext = MemoryContextSwitchTo(writerContext);
			if (continuationToken != NULL)
			{
				pfree(continuationToken);
			}
			continuationToken = CopyPgbsonIntoMemoryContext(
				DatumGetPgBsonPacked(continuationDatum), writerContext);
			MemoryContextSwitchTo(spiContext);
		}
	}
}


/*
 * Check a cursor document against the size limit and batch item limit and return
 * the reason for termination if any. Writes the data to the
 * pgbson_array_writer.
 */
static bool
ProcessCursorResultDocument(pgbson *documentValue, TerminationReason *reason,
							uint32_t *accumulatedSize,
							int32_t batchSize, int32_t *numRowsFetched,
							uint64_t *currentAccumulatedSize,
							MemoryContext writerContext,
							pgbson_array_writer *writer)
{
	uint32_t datumSize = VARSIZE_ANY_EXHDR(documentValue);

	/* if the new total size is > Max Bson Size */
	if (datumSize > BSON_MAX_ALLOWED_SIZE)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BSONOBJECTTOOLARGE),
						errmsg("Size %u is larger than MaxDocumentSize %u",
							   datumSize, BSON_MAX_ALLOWED_SIZE)));
	}

	*currentAccumulatedSize += datumSize;

	int64_t totalSize = *accumulatedSize + datumSize + PER_DOC_OVERHEAD;

	/*
	 * Allow at least one document to get through for the size limit - this accounts for
	 * ensuring that 1 16 MB doc can be returned per response.
	 */
	bool sizeLimitReached = (totalSize >= BSON_MAX_ALLOWED_SIZE &&
							 *numRowsFetched > 0);
	if (sizeLimitReached || *numRowsFetched >= batchSize)
	{
		/* we've exceeded the budget - bail. */
		*reason = sizeLimitReached ?
				  TerminationReason_BatchSizeLimit :
				  TerminationReason_BatchItemLimit;
		return true;
	}

	(*numRowsFetched)++;
	*accumulatedSize += datumSize + PER_DOC_OVERHEAD;

	/* copy and insert the tuple */
	MemoryContext spiContext = MemoryContextSwitchTo(writerContext);
	if (documentValue != NULL)
	{
		PgbsonArrayWriterWriteDocument(writer, documentValue);
	}
	MemoryContextSwitchTo(spiContext);

	return false;
}


/*
 * Cursor entry is hashed by the table name (Shard name).
 */
static uint32
CursorHashEntryHashFunc(const void *obj, size_t objsize)
{
	const CursorContinuationEntry *hashEntry = obj;
	return hash_bytes((const unsigned char *) hashEntry->tableName,
					  (int) hashEntry->tableNameLength);
}


/*
 * Compare 2 Cursor entries: Compare them by shard name.
 */
static int
CursorHashEntryCompareFunc(const void *obj1, const void *obj2,
						   Size objsize)
{
	const CursorContinuationEntry *hashEntry1 = obj1;
	const CursorContinuationEntry *hashEntry2 = obj2;

	if (hashEntry1->tableNameLength != hashEntry2->tableNameLength)
	{
		return hashEntry1->tableNameLength - hashEntry2->tableNameLength;
	}

	return strcmp(hashEntry1->tableName, hashEntry2->tableName);
}


/*
 * Updates a single shard's cursor document into the cursor map.
 */
static void
UpdateCursorInContinuationMapCore(bson_iter_t *singleContinuationDoc, HTAB *cursorMap)
{
	bson_value_t continuationBinaryValue = { 0 };
	CursorContinuationEntry searchEntry = { 0 };
	bson_value_t primaryKeyValue = { 0 };
	bson_value_t secondaryIndexValue = { 0 };
	while (bson_iter_next(singleContinuationDoc))
	{
		StringView keyView = bson_iter_key_string_view(singleContinuationDoc);
		if (StringViewEquals(&keyView, &ContinuationFields.TableName))
		{
			if (!BSON_ITER_HOLDS_UTF8(singleContinuationDoc))
			{
				ereport(ERROR, (errmsg("Expecting a valid string value for %s",
									   ContinuationFields.TableName.string)));
			}

			searchEntry.tableName = bson_iter_utf8(singleContinuationDoc,
												   &searchEntry.tableNameLength);
		}
		else if (StringViewEquals(&keyView,
								  &ContinuationFields.Value))
		{
			continuationBinaryValue = *bson_iter_value(
				singleContinuationDoc);
		}
		else if (EnablePrimaryKeyCursorScan &&
				 StringViewEquals(&keyView, &ContinuationFields.PrimaryKey))
		{
			primaryKeyValue = *bson_iter_value(singleContinuationDoc);
		}
		else if (EnableIndexScanOnStreamingCursors &&
				 StringViewEquals(&keyView, &ContinuationFields.SecondaryIndex))
		{
			secondaryIndexValue = *bson_iter_value(singleContinuationDoc);
		}
	}

	if (continuationBinaryValue.value_type == BSON_TYPE_EOD)
	{
		return;
	}

	if (continuationBinaryValue.value_type != BSON_TYPE_BINARY)
	{
		ereport(ERROR, (errmsg(
							"Expected a binary value for %s but instead encountered %s",
							ContinuationFields.Value.string, BsonTypeName(
								continuationBinaryValue.value_type))));
	}

	if (continuationBinaryValue.value.v_binary.data_len != sizeof(ItemPointerData))
	{
		ereport(ERROR, (errmsg(
							"Invalid length for binary value %d, expecting %d",
							continuationBinaryValue.value.v_binary.data_len,
							(int) sizeof(ItemPointerData))));
	}

	bool found = false;
	CursorContinuationEntry *hashEntry = hash_search(cursorMap, &searchEntry,
													 HASH_ENTER, &found);
	if (!found)
	{
		/* If a new entry was created, ensure the string table name
		 * is in the target memory context
		 */
		hashEntry->tableName = pnstrdup(hashEntry->tableName, hashEntry->tableNameLength);
	}

	memcpy(&hashEntry->continuation, continuationBinaryValue.value.v_binary.data,
		   sizeof(ItemPointerData));

	if (EnablePrimaryKeyCursorScan &&
		primaryKeyValue.value_type != BSON_TYPE_EOD)
	{
		if (hashEntry->cursorEntry != NULL)
		{
			pfree(hashEntry->cursorEntry);
		}

		hashEntry->cursorEntry = BsonValueToDocumentPgbson(&primaryKeyValue);
	}

	if (EnableIndexScanOnStreamingCursors &&
		secondaryIndexValue.value_type != BSON_TYPE_EOD)
	{
		if (hashEntry->secondaryEntry != NULL)
		{
			pfree(hashEntry->secondaryEntry);
		}

		hashEntry->secondaryEntry = BsonValueToDocumentPgbson(&secondaryIndexValue);
	}
}


/*
 * At the beginning of the cursor's execution, takes the serialized pgbson
 * and builds the cursor map with the per shard values.
 */
void
BuildContinuationMap(pgbson *continuationValue, HTAB *cursorMap)
{
	bson_iter_t continuationIterator;
	PgbsonInitIterator(continuationValue, &continuationIterator);
	while (bson_iter_next(&continuationIterator))
	{
		const char *currentField = bson_iter_key(&continuationIterator);

		/* Ignore all other valuesin this stage. */
		if (strcmp(currentField, ContinuationFields.Continuation.string) != 0)
		{
			continue;
		}

		bson_iter_t continuationArray;
		if (!BSON_ITER_HOLDS_ARRAY(&continuationIterator) ||
			!bson_iter_recurse(&continuationIterator, &continuationArray))
		{
			ereport(ERROR, (errmsg(
								"continuation must be an array.")));
		}

		while (bson_iter_next(&continuationArray))
		{
			bson_iter_t singleContinuationDoc;
			if (!BSON_ITER_HOLDS_DOCUMENT(&continuationArray) ||
				!bson_iter_recurse(&continuationArray, &singleContinuationDoc))
			{
				ereport(ERROR, (errmsg("continuation element must be a document.")));
			}

			/* Update each shard's value into the map */
			UpdateCursorInContinuationMapCore(&singleContinuationDoc, cursorMap);
		}
	}
}


/*
 * Creates a tuple descriptor for the cursor result. This is deliberately made a raw tuple descriptor
 * instead of a know SQL type for performance reasons and to avoid overhead of maintaining the new type.ACL_SELECT_FOR_UPDATE
 *
 * The tuple descriptor has maximim maxAttrNum of attributes.
 *
 * CODESYNC: Change this whenever we modify the OUT variables in sql/udfs/commands_crud/query_cursors_aggregate--latest.sql
 */
TupleDesc
ConstructCursorResultTupleDesc(AttrNumber maxAttrNum)
{
	Assert(maxAttrNum >= 2 && maxAttrNum <= 5);
	AttrNumber attrIndex = 0;

	TupleDesc tupleDescriptor = CreateTemplateTupleDesc(maxAttrNum);

	TupleDescInitEntry(tupleDescriptor, ++attrIndex, "cursor", DocumentDBCoreBsonTypeId(),
					   -1, 0);
	TupleDescInitEntry(tupleDescriptor, ++attrIndex, "continuation",
					   DocumentDBCoreBsonTypeId(), -1, 0);

	if (maxAttrNum > 2)
	{
		TupleDescInitEntry(tupleDescriptor, ++attrIndex, "persistConnection", BOOLOID, -1,
						   0);
		TupleDescInitEntry(tupleDescriptor, ++attrIndex, "cursorId", INT8OID, -1, 0);
	}

	if (maxAttrNum > 4)
	{
		TupleDescInitEntry(tupleDescriptor, ++attrIndex, "maxAwaitTimeMS", INT8OID, -1,
						   0);
	}

	if (tupleDescriptor->tdtypeid == RECORDOID && tupleDescriptor->tdtypmod < 0)
	{
		/* Make sure to register the specified type */
		assign_record_type_typmod(tupleDescriptor);
	}

	tupleDescriptor->natts = maxAttrNum;
	return tupleDescriptor;
}


/*
 * Update a single row's continuation into into the cursor map after draining
 * a tuple into the response page.
 */
static void
UpdateCursorInContinuationMap(pgbson *continuationValue, HTAB *cursorMap)
{
	bson_iter_t continuationIter;
	PgbsonInitIterator(continuationValue, &continuationIter);
	UpdateCursorInContinuationMapCore(&continuationIter, cursorMap);
}


void
SerializeContinuationsToWriter(pgbson_writer *writer, HTAB *cursorMap)
{
	pgbson_array_writer childWriter;
	PgbsonWriterStartArray(writer, ContinuationFields.Continuation.string,
						   ContinuationFields.Continuation.length, &childWriter);

	HASH_SEQ_STATUS hashStatus;
	CursorContinuationEntry *entry;

	hash_seq_init(&hashStatus, cursorMap);
	while ((entry = (CursorContinuationEntry *) hash_seq_search(&hashStatus)) != NULL)
	{
		pgbson_writer entryWriter;
		PgbsonArrayWriterStartDocument(&childWriter, &entryWriter);

		PgbsonWriterAppendUtf8(&entryWriter, ContinuationFields.TableName.string,
							   ContinuationFields.TableName.length, entry->tableName);

		bson_value_t continuationValue;
		continuationValue.value_type = BSON_TYPE_BINARY;
		continuationValue.value.v_binary.subtype = BSON_SUBTYPE_BINARY;
		continuationValue.value.v_binary.data = (uint8_t *) &entry->continuation;
		continuationValue.value.v_binary.data_len = sizeof(ItemPointerData);
		PgbsonWriterAppendValue(&entryWriter, ContinuationFields.Value.string,
								ContinuationFields.Value.length,
								&continuationValue);

		if (EnablePrimaryKeyCursorScan &&
			entry->cursorEntry != NULL)
		{
			pgbsonelement element = { 0 };
			PgbsonToSinglePgbsonElement(entry->cursorEntry, &element);
			PgbsonWriterAppendValue(&entryWriter, ContinuationFields.PrimaryKey.string,
									ContinuationFields.PrimaryKey.length,
									&element.bsonValue);
		}

		if (EnableIndexScanOnStreamingCursors &&
			entry->secondaryEntry != NULL)
		{
			pgbsonelement element = { 0 };
			PgbsonToSinglePgbsonElement(entry->secondaryEntry, &element);
			PgbsonWriterAppendValue(&entryWriter,
									ContinuationFields.SecondaryIndex.string,
									ContinuationFields.SecondaryIndex.length,
									&element.bsonValue);
		}

		PgbsonArrayWriterEndDocument(&childWriter, &entryWriter);
	}

	PgbsonWriterEndArray(writer, &childWriter);
}


/*
 * Serializes continuation state from the map into a bson that can be sent to the
 * workers. This includes continuation state and page size hints for round trips.
 */
pgbson *
SerializeContinuationForWorker(HTAB *cursorMap, int32_t batchSize)
{
	pgbson_writer finalWriter;

	PgbsonWriterInit(&finalWriter);

	SerializeContinuationsToWriter(&finalWriter, cursorMap);

	/* Double batch size for non-tailable cursors to detect termination. */
	batchSize <<= 1;

	/* handle overflow */
	if (batchSize < 0)
	{
		batchSize = INT_MAX;
	}

	/* Write the batchCount and batchSize */
	PgbsonWriterAppendInt32(&finalWriter, ContinuationFields.BatchCount.string,
							ContinuationFields.BatchCount.length, batchSize);
	PgbsonWriterAppendInt32(&finalWriter, ContinuationFields.BatchSizeHint.string,
							ContinuationFields.BatchSizeHint.length,
							MaxWorkerCursorSize);

	/* We only track the size of attribute 1 (the bson document attribute). */
	PgbsonWriterAppendInt32(&finalWriter, ContinuationFields.BatchSizeAttribute.string,
							ContinuationFields.BatchSizeAttribute.length, 1);
	return PgbsonWriterGetPgbson(&finalWriter);
}


/*
 * Extend continuation document from gateway to include batch size.
 */
pgbson *
ExtendTailableContinuation(pgbson *continuationValue, int32_t batchSize)
{
	pgbson_writer writer;

	PgbsonWriterInit(&writer);

	/* All existing fields are added */
	if (continuationValue != NULL)
	{
		PgbsonWriterConcat(&writer, continuationValue);
	}

	/* Write the batchCount and batchSize */
	PgbsonWriterAppendInt32(&writer, ContinuationFields.BatchCount.string,
							ContinuationFields.BatchCount.length, batchSize);
	PgbsonWriterAppendInt32(&writer, ContinuationFields.BatchSize.string,
							ContinuationFields.BatchSize.length, MaxWorkerCursorSize);

	/* We only track the size of attribute 1 (the bson document attribute). */
	PgbsonWriterAppendInt32(&writer, ContinuationFields.BatchSizeAttribute.string,
							ContinuationFields.BatchSizeAttribute.length, 1);
	return PgbsonWriterGetPgbson(&writer);
}


/*
 * Creates a hashset that tracks the continuations across tuples
 * per query page for streaming cursors.
 */
HTAB *
CreateCursorHashSet(void)
{
	HASHCTL hashInfo = CreateExtensionHashCTL(
		sizeof(CursorContinuationEntry),
		sizeof(CursorContinuationEntry),
		CursorHashEntryCompareFunc,
		CursorHashEntryHashFunc);
	HTAB *cursorElementHashSet =
		hash_create("Bson Cursor Element Hash Table", 32, &hashInfo,
					DefaultExtensionHashFlags);

	return cursorElementHashSet;
}


/*
 * Set-up the preamble for the cursor page - including the cursorId (which will be
 * overwritten later), the namespace, and sets up the documents array.
 */
void
SetupCursorPagePreamble(pgbson_writer *topLevelWriter, pgbson_writer *cursorDoc,
						pgbson_array_writer *arrayWriter,
						const char *namespaceName, bool isFirstPage,
						uint32_t *accumulatedLength)
{
	PgbsonWriterInit(topLevelWriter);

	/* Write the preface */
	PgbsonWriterStartDocument(topLevelWriter, "cursor", 6, cursorDoc);

	/* Write the cursor ID, this is overwritten later */
	PgbsonWriterAppendInt64(cursorDoc, "id", 2, 0);

	/* write the namespace */
	PgbsonWriterAppendUtf8(cursorDoc, "ns", 2, namespaceName);

	*accumulatedLength += PgbsonWriterGetSize(cursorDoc);

	/* Write the documents */
	const char *pathName = "firstBatch";
	if (!isFirstPage)
	{
		pathName = "nextBatch";
	}

	uint32_t pathLength = strlen(pathName);
	*accumulatedLength += pathLength;

	PgbsonWriterStartArray(cursorDoc, pathName, pathLength, arrayWriter);
	*accumulatedLength += 5;
}


/*
 * Writes the end of the cursor page. Write the end array, overwrite the cursorId
 * with the actual one (if it's drained, replace it with 0).
 * Also creates the result tuple that's (document, continuation) and returns it.
 */
int64_t
FinishWriteCursorPage(pgbson_writer *cursorDoc, pgbson_array_writer *arrayWriter,
					  pgbson_writer *topLevelWriter, int64_t cursorId,
					  pgbson *continuation, bool persistConnection,
					  pgbson *lastContinuationToken)
{
	/* Finish the cursor doc*/
	PgbsonWriterEndArray(cursorDoc, arrayWriter);

	/*
	 * For tailable cursors, append the last continuation token to the cursor.
	 */
	if (lastContinuationToken != NULL)
	{
		AppendLastContinuationTokenToCursor(cursorDoc, lastContinuationToken);
	}

	PgbsonWriterEndDocument(topLevelWriter, cursorDoc);
	PgbsonWriterAppendDouble(topLevelWriter, "ok", 2, 1);
	if (lastContinuationToken != NULL)
	{
		/*
		 * TODO:  Currently, the operationTime field is applicable only for change
		 * stream cursors. In future, if there is another tailable cursor type is
		 * supported, then update the condition above to check specific cursor type.
		 */
		TimestampTz currentTime = GetCurrentTimestamp();
		PgbsonWriterAppendTimestamp(topLevelWriter, "operationTime", 13, currentTime);
	}

	/* If this is a oneshot query (singlePage) mark it as drained. */
	if (continuation == NULL)
	{
		/* Write out the cursor_id given that the cursor is not drained */
		cursorId = 0;
	}

	if (cursorId != 0)
	{
		bson_iter_t cursorDocIter;
		PgbsonWriterGetIterator(topLevelWriter, &cursorDocIter);
		if (!bson_iter_find_descendant(&cursorDocIter, "cursor.id", &cursorDocIter))
		{
			ereport(ERROR, (errmsg(
								"Could not find cursor.id in cursor document. This is a bug")));
		}

		bson_iter_overwrite_int64(&cursorDocIter, cursorId);
	}

	return cursorId;
}


Datum
FormFinalCursorResultTuple(pgbson *resultDocument, pgbson *continuation, bool
						   persistConnection,
						   int64_t cursorId, int64 maxAwaitTimeMS, TupleDesc
						   cursorResultTupleDesc)
{
	/*
	 * Defensive: a 0 cursorId is a closed (non-resumable) cursor, so treat it as
	 * drained even if a continuation was built. In normal operation a non-NULL
	 * continuation always carries a non-zero cursorId, so this only guards an
	 * inconsistent (cursorId == 0, continuation != NULL) state. Mirrors the prior
	 * PostProcessCursorPage behavior.
	 */
	bool queryFullyDrained = (continuation == NULL) || (cursorId == 0);

	/* Returns (continuation bson, cursorPage bson) */
	/* Continuation is either an simple bson doc or NULL (if drained) */
	Datum values[5];
	bool nulls[5];
	memset(values, 0, sizeof(values));
	memset(nulls, 0, sizeof(nulls));

	values[0] = PointerGetDatum(resultDocument);
	values[1] = queryFullyDrained ? (Datum) 0 : PointerGetDatum(continuation);
	nulls[0] = false;
	nulls[1] = queryFullyDrained;
	values[2] = BoolGetDatum(persistConnection);
	nulls[2] = false;
	values[3] = Int64GetDatum(cursorId);
	nulls[3] = false;
	if (cursorResultTupleDesc->natts > 4)
	{
		values[4] = Int64GetDatum(maxAwaitTimeMS);
		nulls[4] = false;
	}

	HeapTuple ret = heap_form_tuple(cursorResultTupleDesc, values, nulls);
	return HeapTupleGetDatum(ret);
}


/*
 * Encodes a raw resume token, optionally embedding a cluster time ahead of the
 * base64 body. When clusterTime is non-zero the result is prefixed with
 * RESUME_TOKEN_PREFIX_HEX_LEN hex chars (a type marker + the 8 cluster-time
 * bytes, network order) so clients can read the timestamp from the leading
 * bytes; when zero it is the plain base64 body (legacy form). Returns a
 * palloc'd string.
 */
char *
EncodeResumeTokenWithClusterTime(const char *rawToken, uint64 clusterTime)
{
	Assert(rawToken != NULL);

	size_t tokenLen = strlen(rawToken);
	int base64Len = pg_b64_enc_len(tokenLen);
	bool hasPrefix = clusterTime != 0;
	int prefixLen = hasPrefix ? RESUME_TOKEN_PREFIX_HEX_LEN : 0;

	char *encoded = palloc0(prefixLen + base64Len + 1);

	if (hasPrefix)
	{
		uint64 networkClusterTime = pg_hton64(clusterTime);
		uint8 prefixBytes[RESUME_TOKEN_PREFIX_BIN_LEN];
		prefixBytes[0] = RESUME_TOKEN_TIMESTAMP_TYPE;
		memcpy(&prefixBytes[1], &networkClusterTime, sizeof(networkClusterTime));

		uint64 hexWritten PG_USED_FOR_ASSERTS_ONLY =
			hex_encode((const char *) prefixBytes,
					   RESUME_TOKEN_PREFIX_BIN_LEN, encoded);
		Assert(hexWritten == (uint64) RESUME_TOKEN_PREFIX_HEX_LEN);
	}

	int base64Written = pg_b64_encode((char_uint8_compat *) rawToken, (int) tokenLen,
									  encoded + prefixLen, base64Len);
	encoded[prefixLen + base64Written] = '\0';

	return encoded;
}


/*
 * Appends the last continuation token to the cursor document.
 */
static void
AppendLastContinuationTokenToCursor(pgbson_writer *writer, pgbson *lastContinuationDoc)
{
	uint32_t length = 0;
	bson_iter_t continuationTokenIter;

	/* Make sure the lastContinuationDoc has continuationToken field. */
	if (!PgbsonInitIteratorAtPath(lastContinuationDoc,
								  ContinuationFields.ResumeToken.string,
								  &continuationTokenIter))
	{
		ereport(ERROR, (errmsg("Field 'rt' not found in lastContinuationDoc.")));
	}

	/* Extract the continuation token and add it as the lastContinuationToken in cursorDoc. */
	if (BSON_ITER_HOLDS_UTF8(&continuationTokenIter))
	{
		const char *resumeToken = bson_iter_utf8(&continuationTokenIter, &length);

		/*
		 * Optional "ct" cluster time gets embedded in the token prefix; absent
		 * for non-change-stream cursors, where zero yields a plain token.
		 */
		uint64 clusterTime = 0;
		bson_iter_t clusterTimeIter;
		if (PgbsonInitIteratorAtPath(lastContinuationDoc,
									 ContinuationFields.ClusterTime.string,
									 &clusterTimeIter) &&
			BSON_ITER_HOLDS_INT64(&clusterTimeIter))
		{
			clusterTime = (uint64) bson_iter_int64(&clusterTimeIter);
		}

		char *encodedResumeToken = EncodeResumeTokenWithClusterTime(resumeToken,
																	clusterTime);

		/* Write resume token */
		pgbson_writer resumeTokenWriter;
		PgbsonWriterInit(&resumeTokenWriter);
		PgbsonWriterStartDocument(writer, "postBatchResumeToken", 20,
								  &resumeTokenWriter);
		PgbsonWriterAppendUtf8(&resumeTokenWriter,
							   ContinuationFields.ResumeTokenData.string,
							   ContinuationFields.ResumeTokenData.length,
							   encodedResumeToken);
		PgbsonWriterEndDocument(writer, &resumeTokenWriter);

		pfree(encodedResumeToken);
	}
}
