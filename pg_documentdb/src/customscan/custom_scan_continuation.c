/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/customscan/custom_scan_continuation.c
 *
 * Implementation and Definitions for a custom scan for extension that handles cursors.
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <fmgr.h>
#include <utils/lsyscache.h>
#include <nodes/extensible.h>
#include <nodes/makefuncs.h>
#include <nodes/nodeFuncs.h>
#include <nodes/supportnodes.h>
#include <nodes/tidbitmap.h>
#include <access/htup_details.h>
#include <access/heapam.h>
#include <optimizer/pathnode.h>
#include <optimizer/optimizer.h>
#include <parser/parse_relation.h>
#include <utils/rel.h>
#include <utils/relcache.h>
#include <access/detoast.h>
#include <miscadmin.h>
#include <catalog/pg_operator.h>
#include <optimizer/restrictinfo.h>
#include <optimizer/paths.h>
#include <optimizer/tlist.h>

#if PG_VERSION_NUM >= 180000
#include <commands/explain_format.h>
#include <executor/executor.h>
#endif

#include "io/bson_core.h"
#include "customscan/bson_custom_scan.h"
#include "customscan/custom_scan_registrations.h"
#include "metadata/metadata_cache.h"
#include "query/query_operator.h"
#include "query/bson_dollar_selectivity.h"
#include "catalog/pg_am.h"
#include "commands/cursor_common.h"
#include "customscan/bson_custom_scan_private.h"
#include "api_hooks.h"
#include "opclass/bson_index_support.h"
#include "opclass/bson_gin_index_term.h"
#include "opclass/bson_gin_index_mgmt.h"
#include "index_am/index_am_utils.h"
#include "index_am/documentdb_rum.h"
#include "utils/documentdb_errors.h"

#if (PG_VERSION_NUM >= 150000)

/* require_col_privs = true by default */
#define expandNSItemAttrs_compat(pstate, nsitem, sublevels_up, location) \
	expandNSItemAttrs(pstate, nsitem, sublevels_up, true, location)
#else
#define expandNSItemAttrs_compat(pstate, nsitem, sublevels_up, location) \
	expandNSItemAttrs(pstate, nsitem, sublevels_up, location)
#endif


/* --------------------------------------------------------- */
/* Data-types */
/* --------------------------------------------------------- */

typedef enum ContinuationIndexScanType
{
	/* Bitmap, TidRange or other non index scans */
	ContinuationIndexScanType_None = 0,

	ContinuationIndexScanType_PrimaryKey = 1,

	ContinuationIndexScanType_SecondaryIndex = 2,
} ContinuationIndexScanType;

/*
 * The input continuation data parsed out during query planning.
 */
typedef struct InputContinuation
{
	/* Must be the first field */
	ExtensibleNode extensible;

	/* The user provided continuation in bson format */
	pgbson *continuation;

	/* The query specified table ID determined at plan time */
	Oid queryTableId;

	/* The query specified table Name that the OID above points to */
	const char *queryTableName;

	/* Whether or not this is a primary key scan */
	ContinuationIndexScanType indexScanType;

	const char *indexCollation;
} InputContinuation;

/*
 * The current query's continuation state. This is mutable
 * and is modified as the current query progresses and
 * enumerates.
 */
typedef struct ContinuationState
{
	/* How many tuples have been enumerated so far */
	uint64_t currentTupleCount;

	/* The enumerated tuples' size */
	uint64_t currentEnumeratedSize;

	/* The current table ID (Copied from input continuation) */
	Oid currentTableId;

	/* The current table Name (Copied from input continuation) */
	const char *currentTableName;

	/* The current tuple that was just enumerated */
	ItemPointerData currentTuple;

	/* Whether or not the current Tuple is usable and valid */
	bool currentTupleValid;

	/* whether or not it's an index key based continuation */
	ContinuationIndexScanType indexScanType;

	char indexScanName[NAMEDATALEN];
	const char *indexScanCollation;

	/* Continuation data */
	Datum continuationDatums[INDEX_MAX_KEYS];
} ContinuationState;

/*
 * The custom Scan State for the DocumentDBApiScan.
 */
typedef struct ExtensionScanState
{
	/* must be first field */
	CustomScanState custom_scanstate;

	/* The execution state of the inner path */
	ScanState *innerScanState;

	/* The planning state of the inner path */
	Plan *innerPlan;

	/* Extension scan custom fields */

	/* The user requested page size for this query (default 0) */
	uint64_t batchCount;

	/* The total size of the page to fetch (this is not a guarantee but a hint) */
	uint64_t batchSizeHintBytes;

	/* The attribute number of the document column */
	AttrNumber contentTrackAttributeNumber;

	bool contentTrackIsBson;

	/* The continuation state passed in by the user */
	ItemPointerData userContinuationState;

	/* The continuation from the primary key */
	Datum cursorKeyDatums[2];

	/* whether or not it has user primary key state */
	bool hasPrimaryKeyState;

	char secondaryIndexName[NAMEDATALEN];

	/* whether or not it has secondary index state */
	bool hasSecondaryIndexState;

	/* Whether or not to consume the user continuation state */
	bool hasUserContinuationState;

	/* The raw user continuation for explain */
	bson_value_t rawUsercontinuation;

	/* The continuation state tracked for
	 * the current query */
	ContinuationState queryState;
} ExtensionScanState;

/* Continuation state of the currently active query */
static ContinuationState *CurrentQueryState = NULL;

/*
 * Constants used in serialization of cursor state.
 * Keep entries in alphabetical order by member name, matching ContinuationFieldNames.
 */
const ContinuationFieldNames ContinuationFields =
{
	.BatchCount = {
		.string = "getpage_batchCount", .length = sizeof("getpage_batchCount") - 1
	},
	.BatchSize = {
		.string = "getpage_batchSize", .length = sizeof("getpage_batchSize") - 1
	},
	.BatchSizeAttribute = {
		.string = "getpage_batchSizeAttr", .length = sizeof("getpage_batchSizeAttr") - 1
	},
	.BatchSizeHint = {
		.string = "getpage_batchSizeHint", .length = sizeof("getpage_batchSizeHint") - 1
	},
	.ClusterTime = { .string = "ct", .length = sizeof("ct") - 1 },
	.Collation = { .string = "cl", .length = sizeof("cl") - 1 },
	.Continuation = {
		.string = "continuation", .length = sizeof("continuation") - 1
	},
	.CursorId = { .string = "qi", .length = sizeof("qi") - 1 },
	.CursorName = { .string = "qn", .length = sizeof("qn") - 1 },
	.DistributedTableOid = { .string = "dr", .length = sizeof("dr") - 1 },
	.DynamicCursorState = { .string = "dc", .length = sizeof("dc") - 1 },
	.DynamicQuery = { .string = "qd", .length = sizeof("qd") - 1 },
	.FileState = { .string = "qf", .length = sizeof("qf") - 1 },
	.HasFetchedRows = {
		.string = "hasFetchedRows", .length = sizeof("hasFetchedRows") - 1
	},
	.HasParallelPlan = { .string = "pp", .length = sizeof("pp") - 1 },
	.NowValue = { .string = "sn", .length = sizeof("sn") - 1 },
	.NumIterations = { .string = "numIters", .length = sizeof("numIters") - 1 },
	.Persisted = { .string = "qp", .length = sizeof("qp") - 1 },
	.PrimaryKey = { .string = "pk", .length = sizeof("pk") - 1 },
	.QueryKind = { .string = "qk", .length = sizeof("qk") - 1 },
	.RemainingLimit = { .string = "lim", .length = sizeof("lim") - 1 },
	.RemoteQuery = { .string = "qr", .length = sizeof("qr") - 1 },
	.ResumeToken = { .string = "rt", .length = sizeof("rt") - 1 },
	.ResumeTokenData = { .string = "_data", .length = sizeof("_data") - 1 },
	.SecondaryIndex = { .string = "six", .length = sizeof("six") - 1 },
	.ShardKeyValue = { .string = "sh", .length = sizeof("sh") - 1 },
	.StreamingQuery = { .string = "qc", .length = sizeof("qc") - 1 },
	.TableName = { .string = "table_name", .length = sizeof("table_name") - 1 },
	.TailableQuery = { .string = "qt", .length = sizeof("qt") - 1 },
	.Value = { .string = "value", .length = sizeof("value") - 1 },
	.WorkerContinuation = { .string = "wc", .length = sizeof("wc") - 1 }
};

extern bool EnablePrimaryKeyCursorScan;
extern bool EnableContinuationFastBitmapLookup;
extern bool EnableIndexScanOnStreamingCursors;

#define InputContinuationNodeName "ExtensionScanInputContinuation"

/* --------------------------------------------------------- */
/* Forward declaration */
/* --------------------------------------------------------- */
static Plan * ExtensionScanPlanCustomPath(PlannerInfo *root,
										  RelOptInfo *rel,
										  struct CustomPath *best_path,
										  List *tlist,
										  List *clauses,
										  List *custom_plans);
static Node * ExtensionScanCreateCustomScanState(CustomScan *cscan);
static void ExtensionScanBeginCustomScan(CustomScanState *node, EState *estate,
										 int eflags);
static TupleTableSlot * ExtensionScanExecCustomScan(CustomScanState *node);
static void ExtensionScanEndCustomScan(CustomScanState *node);
static void ExtensionScanReScanCustomScan(CustomScanState *node);
static void ExtensionScanExplainCustomScan(CustomScanState *node, List *ancestors,
										   ExplainState *es);

static RestrictInfo * BuildPrimaryKeyRestrictInfo(PlannerInfo *root, RelOptInfo *rel,
												  IndexOptInfo *indexInfo,
												  Datum *primaryKeyDatums, bool
												  rowCompareIsInclusive,
												  ScanDirection scandir,
												  bool *isObjectIdContinuation);
static void ParseContinuationState(ExtensionScanState *scanState,
								   InputContinuation *continuation);
static TupleTableSlot * ExtensionScanNext(CustomScanState *node);
static bool ExtensionScanNextRecheck(ScanState *state, TupleTableSlot *slot);
static void PostProcessSlot(ExtensionScanState *extensionScanState, TupleTableSlot *slot);

static void CopyNodeInputContinuation(ExtensibleNode *target_node, const
									  ExtensibleNode *source_node);
static void OutInputContinuation(StringInfo str, const struct ExtensibleNode *raw_node);
static void ReadCustomScanContinuationExtensionScanNode(struct ExtensibleNode *node);
static bool EqualUnsupportedExtensionScanNode(const struct ExtensibleNode *a,
											  const struct ExtensibleNode *b);
static Node * ReplaceCursorParamValuesMutator(Node *node, ParamListInfo boundParams);
static IndexOptInfo * GetPrimaryKeyIndexOpt(RelOptInfo *rel);
static TupleTableSlot * SkipIndexScanWithContinuation(ScanState *innerScanState,
													  Datum indexKey,
													  const char *collation,
													  ItemPointer
													  userContinuation,
													  bool *shouldContinue,
													  double *numSkipped);

/* --------------------------------------------------------- */
/* Top level exports */
/* --------------------------------------------------------- */

/* Declaration of extensibility paths for query processing (See extensible.h) */
static const struct CustomPathMethods ExtensionScanPathMethods = {
	.CustomName = "DocumentDBApiScan",
	.PlanCustomPath = ExtensionScanPlanCustomPath,
};

static const struct CustomScanMethods ExtensionScanMethods = {
	.CustomName = "DocumentDBApiScan",
	.CreateCustomScanState = ExtensionScanCreateCustomScanState
};

static const struct CustomExecMethods ExtensionScanExecuteMethods = {
	.CustomName = "DocumentDBApiScan",
	.BeginCustomScan = ExtensionScanBeginCustomScan,
	.ExecCustomScan = ExtensionScanExecCustomScan,
	.EndCustomScan = ExtensionScanEndCustomScan,
	.ReScanCustomScan = ExtensionScanReScanCustomScan,
	.ExplainCustomScan = ExtensionScanExplainCustomScan,
};

static const ExtensibleNodeMethods InputContinuationMethods =
{
	InputContinuationNodeName,
	sizeof(InputContinuation),
	CopyNodeInputContinuation,
	EqualUnsupportedExtensionScanNode,
	OutInputContinuation,
	ReadCustomScanContinuationExtensionScanNode
};

PG_FUNCTION_INFO_V1(command_cursor_state);
PG_FUNCTION_INFO_V1(command_current_cursor_state);
PG_FUNCTION_INFO_V1(command_cursor_state_support);


/*
 * Cursor markers do not filter documents and should not affect scan costing.
 */
Datum
command_cursor_state_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	Pointer responsePointer = NULL;
	if (!EnableIndexScanOnStreamingCursors)
	{
		PG_RETURN_POINTER(responsePointer);
	}

	if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;
		if (req->root != NULL &&
			EnablePlannerCostSelectivity(req->root, req->args))
		{
			req->selectivity = 1.0;
			responsePointer = (Pointer) req;
		}
	}
	else if (IsA(supportRequest, SupportRequestCost))
	{
		SupportRequestCost *req = (SupportRequestCost *) supportRequest;
		if (req->root != NULL && req->node != NULL && IsA(req->node, FuncExpr) &&
			EnablePlannerCostSelectivity(req->root, ((FuncExpr *) req->node)->args))
		{
			req->startup = 0;
			req->per_tuple = 1e-19;
			responsePointer = (Pointer) req;
		}
	}

	PG_RETURN_POINTER(responsePointer);
}


/*
 * Dummy function used to send cursor state to the planner.
 */
Datum
command_cursor_state(PG_FUNCTION_ARGS)
{
	if (CurrentQueryState == NULL)
	{
		ereport(ERROR, (errmsg("command_cursor_state() must never be invoked directly")));
	}
	else
	{
		PG_RETURN_BOOL(true);
	}
}


/* Serializes the current query's continuation state as
 * a Projection. This can be passed back to resume a
 * query.
 */
Datum
command_current_cursor_state(PG_FUNCTION_ARGS)
{
	if (CurrentQueryState == NULL)
	{
		PG_RETURN_NULL();
	}

	if (!CurrentQueryState->currentTupleValid)
	{
		PG_RETURN_NULL();
	}

	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	PgbsonWriterAppendUtf8(&writer, ContinuationFields.TableName.string,
						   ContinuationFields.TableName.length,
						   CurrentQueryState->currentTableName);

	bson_value_t binaryValue;
	binaryValue.value_type = BSON_TYPE_BINARY;
	binaryValue.value.v_binary.subtype = BSON_SUBTYPE_BINARY;
	binaryValue.value.v_binary.data = (uint8_t *) &CurrentQueryState->currentTuple;
	binaryValue.value.v_binary.data_len = sizeof(ItemPointerData);
	PgbsonWriterAppendValue(&writer, ContinuationFields.Value.string,
							ContinuationFields.Value.length,
							&binaryValue);

	if (CurrentQueryState->indexScanType == ContinuationIndexScanType_PrimaryKey)
	{
		pgbson_array_writer arrayWriter;
		PgbsonWriterStartArray(&writer, ContinuationFields.PrimaryKey.string,
							   ContinuationFields.PrimaryKey.length, &arrayWriter);

		bson_value_t shard_key_value = { 0 };
		shard_key_value.value_type = BSON_TYPE_INT64;
		shard_key_value.value.v_int64 = DatumGetInt64(
			CurrentQueryState->continuationDatums[0]);
		PgbsonArrayWriterWriteValue(&arrayWriter, &shard_key_value);
		PgbsonArrayWriterWriteDocument(&arrayWriter, DatumGetPgBsonPacked(
										   CurrentQueryState->continuationDatums[1]));
		PgbsonWriterEndArray(&writer, &arrayWriter);
	}
	else if (CurrentQueryState->indexScanType == ContinuationIndexScanType_SecondaryIndex)
	{
		pgbson_writer innerWriter;
		PgbsonWriterStartDocument(&writer, ContinuationFields.SecondaryIndex.string,
								  ContinuationFields.SecondaryIndex.length, &innerWriter);
		PgbsonWriterAppendUtf8(&innerWriter, "idx", 3, CurrentQueryState->indexScanName);

		bson_value_t index_key_value = { 0 };
		bytea *indexScanKeyBytea = DatumGetByteaP(
			CurrentQueryState->continuationDatums[0]);
		index_key_value.value_type = BSON_TYPE_BINARY;
		index_key_value.value.v_binary.subtype = BSON_SUBTYPE_BINARY;
		index_key_value.value.v_binary.data = (uint8_t *) VARDATA_ANY(indexScanKeyBytea);
		index_key_value.value.v_binary.data_len = VARSIZE_ANY_EXHDR(indexScanKeyBytea);
		PgbsonWriterAppendValue(&innerWriter, "key", 3, &index_key_value);
		PgbsonWriterEndDocument(&writer, &innerWriter);
	}

	PG_RETURN_POINTER(PgbsonWriterGetPgbson(&writer));
}


void
UpdatePathsToForceRumIndexScanToBitmapHeapScan(PlannerInfo *root, RelOptInfo *rel)
{
	ListCell *cell;
	bool hasIndexPaths = false;
	foreach(cell, rel->pathlist)
	{
		Path *inputPath = lfirst(cell);


		if (inputPath->pathtype == T_BitmapHeapScan ||
			inputPath->pathtype == T_IndexScan)
		{
			hasIndexPaths = true;
		}

		if (inputPath->pathtype != T_IndexScan)
		{
			continue;
		}

		IndexPath *indexPath = (IndexPath *) inputPath;
		if (!IsBsonRegularIndexAm(indexPath->indexinfo->relam))
		{
			continue;
		}

		bool allowIndexScans = false;
		if (root->limit_tuples > 0)
		{
			/*
			 * Check if we can allow base index scans these can be allowed with
			 * scenarios that have skip/limit:
			 * Let postgres deal with whether a Bitmap path or index path is better
			 * for high limits.
			 */
			allowIndexScans = true;
		}

		if (!allowIndexScans)
		{
			/*
			 *  Convert any IndexScan on Rum index to BitmapHeapScan,
			 *  unless BitmapHeapScan is turned off. Rum Index is optimized
			 *  for text search, hence Rum IndexScan always does a sorting of
			 *  the tuples after getting the tuples from the index. This is slow
			 *  if the query needs to fetch a lot of rows. On the contrary, Bitmap
			 *  Heap Scan performs a BitmapIndexScan on the index to create a
			 *  bitmap of the index pages it needs to visit and then hits them
			 *  sequentially. This is faster for large number of rows as the
			 *  index pages are expected to contain multiple matching rows.
			 *
			 *  Once, we have selectivity estimates we can improve on this by
			 *  taking the BitmapHeapScan path only when the selectivity is low
			 *  (more rows), and using IndexScan when selectivity is high (few rows).
			 */
			Path *origPath = inputPath;
			inputPath = (Path *) create_bitmap_heap_path(root, rel,
														 inputPath,
														 rel->lateral_relids, 1.0,
														 0);

			if (origPath->param_info)
			{
				/* The original path had parameterization info which gets lost here,
				 * if its lookup scenario (its estimate sensitive) and above overrides the
				 * expected rows of the index path which was already calculated and set based
				 * on the index qual selectivity.
				 */
				inputPath->param_info = origPath->param_info;

				/* Set the expected rows from parametrized plans again */
				inputPath->rows = origPath->param_info->ppi_rows;
			}
			cell->ptr_value = inputPath;
		}
	}

	if (hasIndexPaths)
	{
		/* If we have index paths, then trim any parallel seqscans:
		 * Since there's LIMIT and our selectivity today returns low values for
		 * say $eq that match lots of documents, a parallel seqscan can easily
		 * win over index paths. Consequently trim seqscan in the case of index winning.
		 * TODO: Revisit this with selectivity/analyze
		 */
		foreach(cell, rel->partial_pathlist)
		{
			Path *inputPath = lfirst(cell);
			if (inputPath->pathtype == T_SeqScan)
			{
				rel->partial_pathlist = foreach_delete_current(rel->partial_pathlist,
															   cell);
			}
		}
	}
}


/*
 * Builds a PathTarget that is valid for a base table Relation.
 */
PathTarget *
BuildBaseRelPathTarget(Relation tableRel, Index relIdIndex)
{
	PathTarget *pathTarget = makeNode(PathTarget);
	pathTarget->cost.per_tuple = 0;
	pathTarget->cost.startup = 0;
	pathTarget->has_volatile_expr = VOLATILITY_UNKNOWN;
	pathTarget->sortgrouprefs = 0;

	/* make the inner path project the base projection */
	ParseState *pstate = make_parsestate(NULL);

	/*
	 * Follow the logic for SELECT * - see parse_target.c
	 * We construct a ParseNameItem, and expand the rels into
	 * vars. This is passed to the inner path so we don't apply
	 * projections in the inner path.
	 * From it we construct a pathTarget as if we're applying a
	 * SELECT * and
	 */
	ParseNamespaceItem *item = addRangeTableEntryForRelation(pstate,
															 tableRel,
															 AccessShareLock,
															 NULL,
															 false,
															 false);
	List *tlist = expandNSItemAttrs_compat(pstate, item, 0, 0);

	/* Now set the actual vars into the PathTarget */
	List *exprs = NIL;
	ListCell *targetEntryCell;
	foreach(targetEntryCell, tlist)
	{
		TargetEntry *entry = (TargetEntry *) lfirst(targetEntryCell);
		if (IsA(entry->expr, Var))
		{
			Var *var = (Var *) entry->expr;
			var->varno = relIdIndex;
		}

		exprs = lappend(exprs, entry->expr);
	}

	pathTarget->exprs = exprs;
	pathTarget->width = get_rel_data_width(tableRel, NULL);
	return pathTarget;
}


static bool
IsValidScanPath(Path *path)
{
	if (!IsA(path, CustomPath))
	{
		return false;
	}

	CustomPath *customPath = (CustomPath *) path;
	return strncmp(
		customPath->methods->CustomName,
		"DocumentDB",
		10) == 0;
}


static CustomPath *
CreateCustomScanPathForContinuation(PlannerInfo *root, RelOptInfo *rel, Path *inputPath,
									InputContinuation *inputContinuation,
									PathTarget *baseRelPathTarget)
{
	/* wrap the path in a custom path */
	CustomPath *customPath = makeNode(CustomPath);
	customPath->methods = &ExtensionScanPathMethods;

	Path *path = &customPath->path;
	path->pathtype = T_CustomScan;

	/* copy the parameters from the inner path */
	Assert(inputPath->parent == rel);
	path->parent = rel;

	/* we don't support lateral joins here so required outer is 0 */
	Relids requiredOuter = 0;
	path->param_info = get_baserel_parampathinfo(root, rel, requiredOuter);

	/* Copy scalar values in from the inner path */
	path->rows = rel->rows;
	path->startup_cost = inputPath->startup_cost;
	path->total_cost = inputPath->total_cost;

#if PG_VERSION_NUM >= 180000
	path->disabled_nodes = inputPath->disabled_nodes;
#endif

	/* For now the custom path is not parallel safe */
	path->parallel_safe = false;

	/* move the 'projection' from the path to the custom path. */

	/* Point the nested scan's projection to the base table's projection.
	 *
	 * Copy the outer pathtarget instead of aliasing inputPath->pathtarget. A
	 * single baseRelPathTarget is shared as the inner (nested-scan) projection
	 * across every custom path built for this relation; if an earlier path
	 * already repointed its inputPath->pathtarget at that shared
	 * baseRelPathTarget, aliasing it here would make the (wide) baseRelPathTarget
	 * the top-level pathtarget of a rel->pathlist custom path. The core planner
	 * (apply_scanjoin_target_to_paths) then injects the narrower final-target
	 * sortgrouprefs into that pathtarget in place, leaving the shared inner
	 * projection with a sortgrouprefs array shorter than its exprs list. That
	 * causes build_path_tlist() to read past the array end. An independent copy
	 * keeps baseRelPathTarget off rel->pathlist so it is never relabeled. */
	path->pathtarget = copy_pathtarget(inputPath->pathtarget);
	inputPath->pathtarget = baseRelPathTarget;


	customPath->custom_paths = list_make1(inputPath);

#if (PG_VERSION_NUM >= 150000)

	/* necessary to avoid extra Result node in PG15 */
	customPath->flags = CUSTOMPATH_SUPPORT_PROJECTION;
#endif

	/* Store the input continuation to be used later, as well as the inner projection
	 * target List
	 * NOTE: Anything added here must be of type ExtensibleNode and must be registered
	 * with the RegisterNodes method below.
	 */
	InputContinuation *inputContinuationCopy = palloc(sizeof(InputContinuation));
	memcpy(inputContinuationCopy, inputContinuation, sizeof(InputContinuation));
	customPath->custom_private = list_make1(inputContinuationCopy);

	return customPath;
}


IndexPath *
GetPrimaryKeyContinuationIndexPath(PlannerInfo *root, RelOptInfo *rel,
								   Datum *primaryKeyDatums,
								   ScanDirection scandir,
								   bool rowCompareIsInclusive)
{
	/*
	 * Resume must honor the scan type the continuation already committed to.
	 * Use the GUC-independent core lookup here: once a cursor's first page was
	 * planned as a primary-key scan (chosen via GetPrimaryKeyIndexOptCore), a
	 * subsequent getMore must be able to resume it even if the runtime
	 * enablePrimaryKeyCursorScan GUC has since been toggled off (e.g. a config
	 * flight, or a worker that did not inherit the coordinator's SET). The GUC
	 * gates selection of the primary-key scan for new cursors, not resumption of
	 * existing ones. A NULL here now means the primary key index is genuinely
	 * absent on the relation.
	 */
	IndexOptInfo *info = GetPrimaryKeyIndexOptCore(rel);
	if (info == NULL)
	{
		ereport(ERROR, (errmsg(
							"Expecting a primary key to resume the query but found none")));
	}

	bool isIdContinuation = false;
	RestrictInfo *rowCompareRestrictInfo = BuildPrimaryKeyRestrictInfo(
		root, rel, info,
		primaryKeyDatums,
		rowCompareIsInclusive,
		scandir,
		&isIdContinuation);

	List *oldIndexList = rel->indexlist;
	List *oldPathList = rel->pathlist;
	List *oldPartialPathList = rel->partial_pathlist;

	rel->pathlist = NIL;
	rel->partial_pathlist = NIL;

	/* include only the primary key index. */
	IndexOptInfo *indexInfoCopy = palloc(sizeof(IndexOptInfo));
	memcpy(indexInfoCopy, info, sizeof(IndexOptInfo));
	indexInfoCopy->indrestrictinfo = list_copy(info->indrestrictinfo);
	indexInfoCopy->indrestrictinfo = lappend(indexInfoCopy->indrestrictinfo,
											 rowCompareRestrictInfo);
	List *newIndexList = list_make1(indexInfoCopy);


	Assert(list_length(newIndexList) == 1);

	rel->indexlist = newIndexList;

	create_index_paths(root, rel);

	Assert(rel->pathlist != NIL);

	/* Now find the matching index scan. */
	IndexPath *inputPath = NULL;
	ListCell *cell;
	foreach(cell, rel->pathlist)
	{
		Path *currentPath = lfirst(cell);
		if (currentPath->pathtype == T_IndexScan)
		{
			inputPath = (IndexPath *) currentPath;

			/* for cursors we prefer indexScan. */
			break;
		}

		if (currentPath->pathtype == T_BitmapHeapScan)
		{
			BitmapHeapPath *bitmapHeapPath = (BitmapHeapPath *) currentPath;
			if (bitmapHeapPath->bitmapqual->pathtype == T_IndexScan)
			{
				inputPath = (IndexPath *) bitmapHeapPath->bitmapqual;
			}
		}
	}

	Assert(inputPath != NULL);
	Assert(list_length(inputPath->indexclauses) > 0);

	/*
	 * create_index_paths invokes shard_key_qual support again for the temporary
	 * IndexOptInfo. Remove its marker-derived scan key before validating the
	 * real shard equality and continuation clauses.
	 */
	TrimShardKeyQualIndexClauses(inputPath);

	/* Assert we have at least one index clause and it is the row compare clause */
	IndexClause *firstClause = linitial_node(IndexClause,
											 inputPath->indexclauses);
	if (firstClause->rinfo != rowCompareRestrictInfo)
	{
		/* The first one can be shard_key_value = <value> */
		IndexClause *secondClause = lsecond_node(IndexClause, inputPath->indexclauses);
		if (secondClause->rinfo != rowCompareRestrictInfo && !isIdContinuation)
		{
			ereport(ERROR, (errmsg(
								"Unexpected index clause found when resuming primary key scan")));
		}

		/* Validate the first one is on the shard key explicitly: It must be a non rowCompareExpr
		 * on the shard_key.
		 */
		if (firstClause->indexcol != 0 || firstClause->indexcols != NIL)
		{
			ereport(ERROR, (errmsg(
								"Unexpected index clause on the first clause found when resuming primary key scan")));
		}

		if (IsA(firstClause->rinfo->clause, OpExpr))
		{
			/* Assert that we want an equality here */
			OpExpr *clauseExpr = (OpExpr *) firstClause->rinfo->clause;
			if (clauseExpr->opno != BigintEqualOperatorId())
			{
				ereport(ERROR, (errmsg(
									"Unexpected index clause on the first clause Expecting an equality on shard key")));
			}
		}
		else if (IsA(firstClause->rinfo->clause, ScalarArrayOpExpr))
		{
			/* Assert that we want an equality here */
			ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) firstClause->rinfo->clause;
			if (saop->opno != BigintEqualOperatorId())
			{
				ereport(ERROR, (errmsg(
									"Unexpected index clause on the first clause Expecting an equality on shard key")));
			}
		}
		else
		{
			ereport(ERROR, (errmsg(
								"Unexpected index clause on the first clause Expecting an equality on shard key")));
		}
	}

	/* Restore old lists */
	rel->indexlist = oldIndexList;
	rel->pathlist = oldPathList;
	rel->partial_pathlist = oldPartialPathList;
	list_free(newIndexList);

	return inputPath;
}


/*
 * AddRowCompareToExistingPrimaryKeyPath adds a RowCompareExpr continuation
 * clause to an existing PK btree IndexPath. This preserves any index conditions
 * (e.g., $in pushdown) already present on the path, rather than rebuilding
 * the path from scratch.
 */
IndexPath *
AddRowCompareToExistingPrimaryKeyPath(PlannerInfo *root, RelOptInfo *rel,
									  IndexPath *existingPath,
									  Datum *primaryKeyDatums, bool rowCompareIsInclusive)
{
	bool isObjectIdContinuation = false;
	RestrictInfo *rowCompareRestrictInfo =
		BuildPrimaryKeyRestrictInfo(root, rel, existingPath->indexinfo,
									primaryKeyDatums,
									rowCompareIsInclusive,
									existingPath->indexscandir,
									&isObjectIdContinuation);

	/* Copy the IndexPath and its IndexOptInfo so we don't modify the original */
	IndexPath *pathCopy = palloc(sizeof(IndexPath));
	memcpy(pathCopy, existingPath, sizeof(IndexPath));
	TrimShardKeyQualIndexClauses(pathCopy);

	IndexOptInfo *indexInfoCopy = palloc(sizeof(IndexOptInfo));
	memcpy(indexInfoCopy, existingPath->indexinfo, sizeof(IndexOptInfo));
	indexInfoCopy->indrestrictinfo =
		lappend(list_copy(existingPath->indexinfo->indrestrictinfo),
				rowCompareRestrictInfo);
	pathCopy->indexinfo = indexInfoCopy;

	/*
	 * Build an IndexClause for the RowCompareExpr.
	 * The PK btree has shard_key_value at col 0 and object_id at col 1,
	 * so the RowCompare spans both columns.
	 */
	IndexClause *rowCompareClause = makeNode(IndexClause);
	rowCompareClause->rinfo = rowCompareRestrictInfo;
	rowCompareClause->indexquals = list_make1(rowCompareRestrictInfo);
	rowCompareClause->lossy = false;

	if (isObjectIdContinuation)
	{
		rowCompareClause->indexcol = 1;
	}
	else
	{
		rowCompareClause->indexcol = 0;
		rowCompareClause->indexcols = list_make2_int(0, 1);
	}

	/*
	 * Insert the RowCompareExpr clause in sorted position by indexcol.
	 * Btree index clauses must be ordered by attribute number; blindly
	 * appending a col-0 clause after a col-1 clause would trigger
	 * "btree index keys must be ordered by attribute".
	 */
	List *newClauses = NIL;
	bool insertedRowCompare = false;
	ListCell *clauseCell;
	foreach(clauseCell, pathCopy->indexclauses)
	{
		IndexClause *existing = lfirst(clauseCell);
		if (!insertedRowCompare && existing->indexcol > rowCompareClause->indexcol)
		{
			newClauses = lappend(newClauses, rowCompareClause);
			insertedRowCompare = true;
		}
		newClauses = lappend(newClauses, existing);
	}

	if (!insertedRowCompare)
	{
		newClauses = lappend(newClauses, rowCompareClause);
	}
	pathCopy->indexclauses = newClauses;

	return pathCopy;
}


inline static bool
IsValidSecondaryIndexScanPath(IndexPath *indexPath)
{
	if (GetIndexKeyCurrentKeyFunc(indexPath->indexinfo->relam,
								  indexPath->indexinfo->opfamily[0]) == NULL)
	{
		return false;
	}

	CompositeOpClassMetadataInfo metadataInfo = { 0 };
	CompositeOpClassMetadataReadResult readResult =
		TryGetCompositeOpClassMetadataInfo(indexPath->indexinfo->indexoid,
										   AccessShareLock,
										   &metadataInfo);

	/* We don't support index scans for multi-key currently. This is because
	 * we're not serializing the dedup state across continuations.
	 * TODO: Consider enabling this and allowing multi-key.
	 */
	bool orderedScanIsSafe =
		readResult != CompositeOpClassMetadataReadResult_None &&
		!metadataInfo.isMultiKey;
	return orderedScanIsSafe;
}


/*
 * UpdatePathsWithExtensionStreamingCursorPlans wraps planner paths in
 * DocumentDBApiScan CustomPath nodes that carry cursor continuation state.
 *
 * 1. Validation — Rejects unsupported query shapes (joins, recursion, lateral,
 *    GROUP BY, non-volatile ORDER BY, table samples, aggregates). Only simple
 *    base-relation scans are allowed.
 *
 * 2. Find continuation — Scans baserestrictinfo for a cursor_state() FuncExpr
 *    qual. If there's no continuation (first page of a cursor, or not a cursor
 *    query at all), returns false and does nothing.
 *
 * 3. Parse continuation — Deserializes the BSON continuation into
 *    ExtensionScanState: table name, TID position, primary key datums
 *    (shard_key_value, object_id), batch size hints.
 *
 * 4. Build wrapped paths — Two branches:
 *
 *    a) Has PK continuation (hasPrimaryKeyState = true): Builds a fresh PK
 *       index path with a RowCompareExpr ((shard_key, object_id) >
 *       (last_shard_key, last_object_id)) via GetPrimaryKeyContinuationIndexPath,
 *       then wraps it in a single CustomPath.
 *
 *    b) No PK continuation (TID-based): Walks each existing path in
 *       rel->pathlist and transforms it:
 *         - IndexScan on PK btree -> kept as IndexScan (if EnablePrimaryKeyCursorScan)
 *         - IndexScan on RUM/other -> converted to BitmapHeapPath
 *         - BitmapHeapScan with PK inner -> unwrapped to bare IndexScan
 *         - SeqScan -> converted to PK IndexScan (if available) or TidRangeScan
 *       Each transformed path is wrapped in a CustomPath via
 *       CreateCustomScanPathForContinuation.
 *
 * 5. Replace pathlist — Sets rel->pathlist = customPlanPaths and clears
 *    partial_pathlist (no parallel scan with cursors). Also trims the unsharded
 *    shard_key_value expression from baserestrictinfo if applicable.
 *
 * At execution time, the DocumentDBApiScan custom scan node:
 *   - Skips forward to the continuation point (TID comparison or PK RowCompare)
 *   - Enforces page size limits (batchCount, batchSizeHintBytes)
 *   - Tracks the last-seen tuple's TID and PK datums for the next continuation
 *   - Projects current_cursor_state(document) which serializes the continuation
 *     token back to the client
 */
bool
UpdatePathsWithExtensionStreamingCursorPlans(PlannerInfo *root, RelOptInfo *rel,
											 RangeTblEntry *rte,
											 ReplaceExtensionFunctionContext *context)
{
	/*
	 *  Check if we have a non volatile sort key (aka order by random()).
	 *  Cursor is not supported for non-volatile sort key.
	 *  Currently streaming cursor is also not supported for Table sample.
	 */
	bool hasNonVolatileSortKey = root->sort_pathkeys != NIL;
	bool isTableSample = false;
	if (root->sort_pathkeys != NIL && rte->tablesample != NULL)
	{
		ListCell *lc;
		foreach(lc, root->sort_pathkeys)
		{
			PathKey *pathKey = (PathKey *) lfirst(lc);
			EquivalenceClass *cls = pathKey->pk_eclass;
			if (!cls->ec_has_volatile)
			{
				/* Blocking table sample to be used with sort key other than random() for extension */
				ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								errmsg(
									"Table Sample can't have any other sort key than random()")));
			}
			else
			{
				hasNonVolatileSortKey = false;
			}
		}

		isTableSample = true;
	}

	if (list_length(rel->baserestrictinfo) < 1)
	{
		return false;
	}

	/* first look for a continuation function in the base quals */
	pgbson *continuation = NULL;
	bool hasContinuation = false;
	bool hasShardKeyEqualityFilter = false;
	ListCell *cell;

	foreach(cell, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);

		/* Track the unsharded shard_key_value expr */
		if (EnablePrimaryKeyCursorScan &&
			context->inputData.isShardQuery)
		{
			int64_t shardKeyValueIgnore = 0;
			if (context->inputData.collectionId > 0 &&
				IsOpExprShardKeyForUnshardedCollections(rinfo->clause,
														context->inputData.collectionId))
			{
				hasShardKeyEqualityFilter = true;
			}
			else if (IsOpExprShardKeyEquality(rinfo->clause, &shardKeyValueIgnore))
			{
				hasShardKeyEqualityFilter = true;
			}
		}

		if (IsA(rinfo->clause, FuncExpr))
		{
			FuncExpr *expr = (FuncExpr *) rinfo->clause;
			if (expr->funcid == ApiCursorStateFunctionId())
			{
				if (hasContinuation)
				{
					ereport(ERROR, (errmsg(
										"More than one continuation provided. this is unsupported")));
				}

				if (list_length(expr->args) != 2)
				{
					ereport(ERROR, (errmsg(
										"Invalid cursor state provided - must have 2 arguments.")));
				}

				Node *secondArg = lsecond(expr->args);
				if (IsA(secondArg, Param))
				{
					/*
					 * The only reason why parameters would not be resolved at this stage
					 * is if we are dealing with a generic plan.
					 *
					 * Instead of throwing an error, stop and give the planner another
					 * chance to generate a plan with bound parameters.
					 */
					return false;
				}

				if (!IsA(secondArg, Const))
				{
					secondArg = eval_const_expressions(NULL, secondArg);

					if (!IsA(secondArg, Const) && IsA(secondArg, CoerceViaIO))
					{
						Node *resolved = ResolveCoerceViaIOToConst(secondArg,
																   BsonTypeId());
						if (resolved != NULL)
						{
							secondArg = resolved;
						}
					}

					if (!IsA(secondArg, Const))
					{
						ereport(ERROR, (errmsg(
											"Invalid cursor state provided - must be a const value. found: %d",
											secondArg->type)));
					}
				}

				Const *constValue = (Const *) secondArg;
				continuation = (pgbson *) constValue->constvalue;
				hasContinuation = true;
			}
		}
	}

	/* No continuation found. We can skip. */
	if (!hasContinuation)
	{
		return false;
	}

	bool isEmptyTableScan = false;
	if (rte->rtekind == RTE_FUNCTION)
	{
		/* validate if it's the empty table scenario. */
		RangeTblFunction *rangeTblFunc = (RangeTblFunction *) linitial(rte->functions);
		if (IsA(rangeTblFunc->funcexpr, FuncExpr))
		{
			FuncExpr *expr = (FuncExpr *) rangeTblFunc->funcexpr;
			isEmptyTableScan = expr->funcid == BsonEmptyDataTableFunctionId();
		}
	}

	bool validTableFunction = rte->rtekind == RTE_RELATION ||
							  isEmptyTableScan;

	/*
	 *  If a continuation is provided, ensure that the plan paths are valid.
	 */
	if (root->hasJoinRTEs || root->hasRecursion || root->hasLateralRTEs ||
		root->group_pathkeys != NIL ||
		hasNonVolatileSortKey ||
		isTableSample ||
		root->agginfos != NIL || root->hasAlternativeSubPlans ||
		rel->reloptkind != RELOPT_BASEREL || !validTableFunction)
	{
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg(
							"Having continuations not supported for this type of query")));
	}

	if (isEmptyTableScan)
	{
		/* Special case, if it's an empty table scan, just strip the continuation and return */
		foreach(cell, rel->baserestrictinfo)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
			if (IsA(rinfo->clause, FuncExpr))
			{
				FuncExpr *expr = (FuncExpr *) rinfo->clause;
				if (expr->funcid == ApiCursorStateFunctionId())
				{
					expr->funcid = BsonTrueFunctionId();
					expr->args = list_make1(linitial(expr->args));
				}
			}
		}

		return false;
	}

	/* Parse the continuation state */
	InputContinuation inputContinuation = { 0 };
	inputContinuation.extensible.type = T_ExtensibleNode;
	inputContinuation.extensible.extnodename = InputContinuationNodeName;
	inputContinuation.continuation = continuation;
	inputContinuation.queryTableId = rte->relid;

	/* Extract the base rel for the query */
	Relation tableRel = RelationIdGetRelation(rte->relid);

	/* Extract the table name (used to recognize continuation) */
	const char *tableName = pstrdup(NameStr(tableRel->rd_rel->relname));
	inputContinuation.queryTableName = tableName;

	/* Point the nested scan's projection to the base table's projection */
	PathTarget *baseRelPathTarget = BuildBaseRelPathTarget(tableRel, rel->relid);

	/* Ensure you close the rel */
	RelationClose(tableRel);

	ExtensionScanState scanState;
	memset(&scanState, 0, sizeof(ExtensionScanState));
	ParseContinuationState(&scanState, &inputContinuation);

	List *customPlanPaths = NIL;
	if (scanState.hasPrimaryKeyState)
	{
		/* It's a continuation of the primary key index - force resume from PK */
		inputContinuation.indexScanType = ContinuationIndexScanType_PrimaryKey;

		IndexPath *inputPath = NULL;
		bool rowCompareInclusive = false;

		/*
		 * Check if there's already a PK btree IndexPath in rel->pathlist.
		 * If so, reuse it and add the RowCompareExpr continuation clause,
		 * preserving any existing index conditions on the path.
		 * Otherwise, build a fresh PK path from scratch.
		 */
		IndexPath *existingPkPath = NULL;
		foreach(cell, rel->pathlist)
		{
			Path *currentPath = lfirst(cell);
			if (currentPath->pathtype == T_IndexScan)
			{
				IndexPath *indexPath = (IndexPath *) currentPath;
				if (IsBtreePrimaryKeyIndex(indexPath->indexinfo))
				{
					existingPkPath = indexPath;
					break;
				}
			}
		}


		if (existingPkPath != NULL)
		{
			inputPath = AddRowCompareToExistingPrimaryKeyPath(root, rel,
															  existingPkPath,
															  scanState.
															  cursorKeyDatums,
															  rowCompareInclusive);
		}

		if (inputPath == NULL)
		{
			ScanDirection scandir = ForwardScanDirection;
			inputPath = GetPrimaryKeyContinuationIndexPath(root, rel,
														   scanState.cursorKeyDatums,
														   scandir,
														   rowCompareInclusive);
		}

		/* Trim restrict info clauses already satisfied by the index path */
		bool hasOtherClausesIgnore = false;
		inputPath = TrimIndexRestrictInfoForBtreePath(root, inputPath,
													  &hasOtherClausesIgnore);

		CustomPath *customPath = CreateCustomScanPathForContinuation(
			root, rel, (Path *) inputPath, &inputContinuation,
			baseRelPathTarget);
		customPlanPaths = lappend(customPlanPaths, customPath);
	}
	else if (scanState.hasSecondaryIndexState)
	{
		/* It's a continuation of the secondary index - force resume from the same index */
		inputContinuation.indexScanType = ContinuationIndexScanType_SecondaryIndex;

		IndexPath *inputPath = NULL;

		Oid indexOid = get_relname_relid(scanState.secondaryIndexName,
										 ApiDataNamespaceOid());

		if (!OidIsValid(indexOid))
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_QUERYPLANKILLED),
							errmsg("Secondary index not found to resume query: %s",
								   scanState.secondaryIndexName)));
		}

		/* Costing can prune the saved index's path even while the index is valid. */
		IndexPath *existingIndexPath = NULL;
		foreach(cell, rel->pathlist)
		{
			Path *currentPath = lfirst(cell);
			if (currentPath->pathtype == T_IndexScan ||
				currentPath->pathtype == T_IndexOnlyScan)
			{
				/* Streaming cursors don't support indexonlyscan */
				IndexPath *indexPath = (IndexPath *) currentPath;
				indexPath->path.pathtype = T_IndexScan;
				if (indexPath->indexinfo->indexoid == indexOid)
				{
					existingIndexPath = indexPath;
					break;
				}
			}
			else if (currentPath->pathtype == T_BitmapHeapScan)
			{
				BitmapHeapPath *bitmapHeapPath = (BitmapHeapPath *) currentPath;
				if (IsA(bitmapHeapPath->bitmapqual, IndexPath))
				{
					IndexPath *indexPath = (IndexPath *) bitmapHeapPath->bitmapqual;
					if (indexPath->indexinfo->indexoid == indexOid)
					{
						existingIndexPath = indexPath;
						break;
					}
				}
			}
		}

		if (existingIndexPath == NULL)
		{
			Path *resumePath = PlanWithIndexAndGetPath(root, rel,
													   list_make1_oid(indexOid));
			if (IsA(resumePath, BitmapHeapPath))
			{
				BitmapHeapPath *bitmapPath = (BitmapHeapPath *) resumePath;
				if (IsA(bitmapPath->bitmapqual, IndexPath))
				{
					existingIndexPath = (IndexPath *) bitmapPath->bitmapqual;
				}
			}
			else if (IsA(resumePath, IndexPath))
			{
				existingIndexPath = (IndexPath *) resumePath;
			}
		}

		if (existingIndexPath != NULL)
		{
			bytea *dedupState = NULL;
			AddContinuationQualsToIndexPath(root, rel, existingIndexPath,
											scanState.cursorKeyDatums[0],
											dedupState);
			inputPath = existingIndexPath;
		}

		if (inputPath == NULL)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_QUERYPLANKILLED),
							errmsg(
								"Failed to find existing index path to resume query: %s",
								scanState.secondaryIndexName)));
		}

		if (!IsValidSecondaryIndexScanPath(inputPath))
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_QUERYPLANKILLED),
							errmsg(
								"Invalid secondary index scan path - index is no longer valid for streaming scan.")));
		}

		inputPath->path.pathtype = T_IndexScan;
		AddOrderByRequiredClausesIfNecessary(inputPath, root, rel);

		CustomPath *customPath = CreateCustomScanPathForContinuation(
			root, rel, (Path *) inputPath, &inputContinuation,
			baseRelPathTarget);
		customPlanPaths = lappend(customPlanPaths, customPath);
	}
	else
	{
		/* Walk the existing paths and wrap them in a custom scan */
		foreach(cell, rel->pathlist)
		{
			Path *inputPath = lfirst(cell);

			ContinuationIndexScanType indexScanType = ContinuationIndexScanType_None;
			if (inputPath->pathtype == T_IndexScan ||
				inputPath->pathtype == T_IndexOnlyScan)
			{
				IndexPath *indexPath = (IndexPath *) inputPath;

				bool isPrimaryKeyIndex = IsBtreePrimaryKeyIndex(
					indexPath->indexinfo);

				/* Only support PK Cursor scan with _id clauses for unsharded collections
				 * at the moment
				 */
				bool isPrimaryKeyPath = EnablePrimaryKeyCursorScan && isPrimaryKeyIndex &&
										hasShardKeyEqualityFilter;

				if (isPrimaryKeyIndex && !isPrimaryKeyPath)
				{
					ReportFeatureUsage(FEATURE_CURSOR_CAN_USE_PRIMARY_KEY_SCAN);
				}

				bool isIndexPathCostZero = inputPath->total_cost == 0;
				if (!isPrimaryKeyPath)
				{
					if (EnableIndexScanOnStreamingCursors &&
						IsValidSecondaryIndexScanPath(indexPath) &&
						!scanState.hasUserContinuationState)
					{
						/* Streaming cursors don't support indexonlyscan */
						indexPath->path.pathtype = T_IndexScan;
						AddOrderByRequiredClausesIfNecessary(indexPath, root, rel);
						indexScanType = ContinuationIndexScanType_SecondaryIndex;
					}
					else if (indexPath->indexinfo->amhasgetbitmap)
					{
						inputPath = (Path *) create_bitmap_heap_path(root, rel,
																	 inputPath,
																	 rel->lateral_relids,
																	 1.0,
																	 0);
						if (isIndexPathCostZero)
						{
							/* Force the output path to also be cost 0
							 * Since the base was cost 0 (see documentdb api's planner.c)
							 */
							inputPath->total_cost = 0;
							inputPath->startup_cost = 0;
						}
					}
				}
				else
				{
					indexPath->path.pathtype = T_IndexScan;
					indexScanType = ContinuationIndexScanType_PrimaryKey;
				}
			}
			else if (inputPath->pathtype == T_BitmapHeapScan)
			{
				BitmapHeapPath *bitmapHeapPath = (BitmapHeapPath *) inputPath;
				Path *bitmapQualPath = bitmapHeapPath->bitmapqual;

				if (bitmapQualPath->pathtype == T_IndexScan)
				{
					IndexPath *indexPath = (IndexPath *) bitmapQualPath;

					bool isPrimaryKeyPath = IsBtreePrimaryKeyIndex(
						indexPath->indexinfo) &&
											hasShardKeyEqualityFilter;
					if (isPrimaryKeyPath && EnablePrimaryKeyCursorScan)
					{
						indexScanType = ContinuationIndexScanType_PrimaryKey;
						inputPath = (Path *) indexPath;
						indexPath->path.pathtype = T_IndexScan;
					}
					else if (EnableIndexScanOnStreamingCursors &&
							 IsValidSecondaryIndexScanPath(indexPath) &&
							 !scanState.hasUserContinuationState)
					{
						indexScanType = ContinuationIndexScanType_SecondaryIndex;
						inputPath = (Path *) indexPath;
						indexPath->path.pathtype = T_IndexScan;
						AddOrderByRequiredClausesIfNecessary(indexPath, root, rel);
					}
					else if (isPrimaryKeyPath)
					{
						ReportFeatureUsage(
							FEATURE_CURSOR_CAN_USE_PRIMARY_KEY_SCAN);
					}
				}
			}

			if (inputPath->pathtype == T_SeqScan)
			{
				/* See if we can convert to primary key scan */
				IndexOptInfo *info = GetPrimaryKeyIndexOpt(rel);

				if (info != NULL && !EnablePrimaryKeyCursorScan)
				{
					ReportFeatureUsage(FEATURE_CURSOR_CAN_USE_PRIMARY_KEY_SCAN);
				}

				if (EnablePrimaryKeyCursorScan && info != NULL)
				{
					indexScanType = ContinuationIndexScanType_PrimaryKey;
					inputPath = (Path *) create_index_path(
						root, info, NIL, NIL, NIL, NIL, ForwardScanDirection, false,
						rel->lateral_relids,
						1, false);
				}
				else if ((rel->amflags & AMFLAG_HAS_TID_RANGE) != 0)
				{
					/* Convert a seqscan to a TidScan */
					ItemPointer tidLowerPointPointer = palloc0(sizeof(ItemPointerData));
					Const *tidLowerBoundConst = makeConst(TIDOID, -1, InvalidOid,
														  sizeof(ItemPointerData),
														  PointerGetDatum(
															  tidLowerPointPointer),
														  false,
														  false);
					if (scanState.hasUserContinuationState)
					{
						*tidLowerPointPointer = scanState.userContinuationState;
						tidLowerBoundConst->constvalue = PointerGetDatum(
							tidLowerPointPointer);
					}
					OpExpr *tidLowerBoundScan = (OpExpr *) make_opclause(
						TIDGreaterEqOperator, BOOLOID, false,
						(Expr *) makeVar(rel->relid, SelfItemPointerAttributeNumber,
										 TIDOID,
										 -1, InvalidOid, 0),
						(Expr *) tidLowerBoundConst, InvalidOid, InvalidOid);
					RestrictInfo *rinfo = make_simple_restrictinfo(root,
																   (Expr *)
																   tidLowerBoundScan);
					inputPath = (Path *) create_tidrangescan_path(root, rel, list_make1(
																	  rinfo),
																  rel->lateral_relids
#if PG_VERSION_NUM >= 190000
																  , 0
#endif
																  );
				}
			}

			inputContinuation.indexScanType = indexScanType;

			bool isValidIndexScan = (inputPath->pathtype == T_IndexScan &&
									 indexScanType != ContinuationIndexScanType_None);
			if (inputPath->pathtype != T_BitmapHeapScan &&
				inputPath->pathtype != T_TidScan &&
				inputPath->pathtype != T_TidRangeScan &&
				!isValidIndexScan &&
				!IsValidScanPath(inputPath))
			{
				/* For now just break if it's not a seq scan or bitmap scan */
				elog(INFO, "Path type %d is unsupported in this flow. Skipping it.",
					 inputPath->pathtype);
				continue;
			}

			CustomPath *customPath = CreateCustomScanPathForContinuation(
				root, rel, inputPath, &inputContinuation,
				baseRelPathTarget);
			customPlanPaths = lappend(customPlanPaths, customPath);
		}
	}

	if (customPlanPaths == NIL)
	{
		Path *firstPath = (Path *) linitial(rel->pathlist);

		ereport(ERROR,
				(errmsg(
					 "Unsupported scan paths detected. Cursors cannot be run with these paths. First Type %d",
					 firstPath->pathtype)));
	}

	/* Don't need to handle parallel paths since custom_scan function is not parallel safe */
	rel->pathlist = customPlanPaths;

	/* If we got here, we need ordering on CTID, disable parallel scan
	 * This is because streaming cursors need monotonically increasing order for
	 * tuples and we can't allow parallel scan to reorder tuples.
	 */
	rel->partial_pathlist = NIL;

	return true;
}


static IndexOptInfo *
GetPrimaryKeyIndexOpt(RelOptInfo *rel)
{
	if (!EnablePrimaryKeyCursorScan)
	{
		return NULL;
	}

	return GetPrimaryKeyIndexOptCore(rel);
}


IndexOptInfo *
GetPrimaryKeyIndexOptCore(RelOptInfo *rel)
{
	ListCell *cell;
	foreach(cell, rel->indexlist)
	{
		IndexOptInfo *indexOptInfo = lfirst(cell);

		/* Primary key index is a unique btree index
		 * with 2 key columns: shard_key_value & object_id
		 */
		if (IsBtreePrimaryKeyIndex(indexOptInfo))
		{
			return indexOptInfo;
		}
	}

	return NULL;
}


/*
 * Registers any custom nodes that the Extension Scan produces.
 * This is for any items present in the custom_private field.
 */
void
RegisterScanNodes(void)
{
	RegisterExtensibleNodeMethods(&InputContinuationMethods);
}


/*
 * When streaming cursors are enabled, we only expect the root rel
 * based plan, or a limit plan with the inner statement being a cursor.
 * This is because a streaming cursor only allows immutable statements
 * currently, and that should be inlined into 1 baserel query.
 */
void
ValidateCursorCustomScanPlan(Plan *plan)
{
	CHECK_FOR_INTERRUPTS();
	switch (plan->type)
	{
		case T_CustomScan:
		{
			CustomScan *scan = castNode(CustomScan, plan);

			/* Custom scans today are Citus and DocumentDBApi - if it's not DocumentDBApi - just check the subtree */
			if (scan->methods != &ExtensionScanMethods)
			{
				if (scan->scan.plan.lefttree != NULL)
				{
					ValidateCursorCustomScanPlan(scan->scan.plan.lefttree);
				}

				if (scan->scan.plan.righttree != NULL)
				{
					ValidateCursorCustomScanPlan(scan->scan.plan.righttree);
				}
			}

			return;
		}

		case T_Limit:
		{
			Limit *limit = castNode(Limit, plan);
			if (limit->limitOffset != NULL)
			{
				ereport(ERROR,
						(errmsg(
							 "Found unsupported limit for stream cursors with offset")));
			}

			ValidateCursorCustomScanPlan(limit->plan.lefttree);
			return;
		}

		case T_FunctionScan:
		{
			FunctionScan *scan = castNode(FunctionScan, plan);
			if (list_length(scan->functions) != 1)
			{
				ereport(ERROR,
						(errmsg(
							 "Found unsupported function scan path for cursors with %d functions",
							 list_length(scan->functions))));
			}

			RangeTblFunction *rtfunc = (RangeTblFunction *) linitial(scan->functions);
			if (IsA(rtfunc->funcexpr, FuncExpr))
			{
				FuncExpr *funcexpr = (FuncExpr *) rtfunc->funcexpr;
				Oid funcid = funcexpr->funcid;

				if (funcid != BsonEmptyDataTableFunctionId())
				{
					char *objectname = get_func_name(funcid);
					ereport(ERROR,
							(errmsg("Found unsupported cursor function scan: %s",
									objectname)));
				}
			}
			else
			{
				elog(NOTICE, "Unexpected entry for cursor functional scan: %d",
					 plan->type);
				ereport(ERROR, (errmsg("Unexpected entry for cursor functional scan")));
			}

			return;
		}

		case T_Result:
		{
			/* Queries that can evaluate to a const (e.g. a filter of $alwaysFalse) can be made into a Result. */
			Result *result = castNode(Result, plan);
			if (result->plan.lefttree != NULL || result->plan.righttree != NULL ||
				result->resconstantqual == NULL)
			{
				elog(LOG,
					 "Unsupported combination of query with streaming cursors, found result with leftPlan %d, rightPlan %d, const %d",
					 result->plan.lefttree != NULL ?
					 result->plan.lefttree->type : 0,
					 result->plan.righttree != NULL ?
					 result->plan.righttree->type : 0,
					 result->resconstantqual != NULL);

				/* Raise the error without the enum (to avoid cross PG version values). */
				ereport(ERROR, (errmsg(
									"Unsupported combination of query with streaming cursors")));
			}

			return;
		}

		default:
		{
			/* Log the notice in server/client logs */
			elog(LOG,
				 "Unsupported combination of query with streaming cursors, found %d",
				 plan->type);

			/* Raise the error without the enum (to avoid cross PG version values). */
			ereport(ERROR, (errmsg(
								"Unsupported combination of query with streaming cursors")));
		}
	}
}


/*
 * When doing Explain Analyze, the parameter values aren't available in the worker.
 * To avoid this issue, we apply the same hack that is in the documentdb planner to
 * replace the param value with the replaced const, and use the bson_true_function
 * on the param to ensure it gets sent to the worker.
 * One of the tracking bugs: https://github.com/citusdata/citus/issues/5787
 */
Query *
ReplaceCursorParamValues(Query *query, ParamListInfo boundParams)
{
	if (boundParams == NULL)
	{
		return query;
	}

	return (Query *) ReplaceCursorParamValuesMutator((Node *) query, boundParams);
}


/* --------------------------------------------------------- */
/* Helper methods exports */
/* --------------------------------------------------------- */

/*
 * ReplaceCursorParamValuesMutator is a mutator that replaces all occurrences
 * of parameter values for the cursor state function
 * with the actual value for the cursor state function.
 */
static Node *
ReplaceCursorParamValuesMutator(Node *node, ParamListInfo boundParams)
{
	if (node == NULL)
	{
		return NULL;
	}

	if (IsA(node, FuncExpr))
	{
		FuncExpr *funcExpr = (FuncExpr *) node;

		if (funcExpr->funcid == ApiCursorStateFunctionId())
		{
			/* operator always has 2 arguments */
			Assert(list_length(funcExpr->args) == 2);

			Node *queryNode = lsecond(funcExpr->args);
			if (IsA(queryNode, Param))
			{
				Node *modifiedNode = EvaluateBoundParameters(queryNode, boundParams);
				funcExpr->args = list_make2(linitial(funcExpr->args), modifiedNode);

				FuncExpr *trueFunction = makeFuncExpr(
					BsonTrueFunctionId(), BOOLOID, list_make1(queryNode), InvalidOid,
					InvalidOid, COERCE_EXPLICIT_CALL);

				List *andQuals = list_make2(funcExpr, trueFunction);
				return (Node *) make_ands_explicit(andQuals);
			}
		}

		return node;
	}
	else if (IsA(node, Query))
	{
		Query *currentQuery = (Query *) node;

		/* also descend into subqueries */
		Query *result = query_tree_mutator(currentQuery, ReplaceCursorParamValuesMutator,
										   boundParams, 0);
		return (Node *) result;
	}

	return expression_tree_mutator(node, ReplaceCursorParamValuesMutator, boundParams);
}


/*
 * Given a scan path for the extension path, generates a
 * Custom Plan for the path. Note that the inner path
 * is already planned since it is listed as an inner_path
 * in the custom path above.
 */
static Plan *
ExtensionScanPlanCustomPath(PlannerInfo *root,
							RelOptInfo *rel,
							struct CustomPath *best_path,
							List *tlist,
							List *clauses,
							List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);

	/* Initialize and copy necessary data */
	cscan->methods = &ExtensionScanMethods;

	/* The first item is the continuation - we propagate it forward */
	cscan->custom_private = best_path->custom_private;
	cscan->custom_plans = custom_plans;

	Plan *nestedPlan = linitial(custom_plans);

	/* TODO: clear the filters in the nested plan (so we don't load the document in the nested plan) */
	/* Scan output */
	if (tlist != NIL)
	{
		cscan->scan.plan.targetlist = tlist;
	}
	else
	{
		cscan->scan.plan.targetlist = root->processed_tlist;
	}

	/* This is the input to the custom scan */
	cscan->custom_scan_tlist = nestedPlan->targetlist;

#if (PG_VERSION_NUM >= 150000)

	/* necessary to avoid extra Result node in PG15 */
	cscan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
#endif

	return (Plan *) cscan;
}


/*
 * Given a custom scan generated during the plan phase
 * Creates a Custom ScanState that is used during the
 * execution of the plan.
 * This is called at the beginning of query execution
 * by the executor.
 */
static Node *
ExtensionScanCreateCustomScanState(CustomScan *cscan)
{
	ExtensionScanState *extensionScanState = (ExtensionScanState *) newNode(
		sizeof(ExtensionScanState), T_CustomScanState);

	CustomScanState *cscanstate = &extensionScanState->custom_scanstate;
	cscanstate->methods = &ExtensionScanExecuteMethods;

	/* Here we don't store the custom plan inside the custom_ps of the custom scan state yet
	 * This is done as part of BeginCustomScan */
	Plan *innerPlan = (Plan *) linitial(cscan->custom_plans);
	extensionScanState->innerPlan = innerPlan;
	extensionScanState->contentTrackAttributeNumber = InvalidAttrNumber;

	/* Parse and store continuation state */
	InputContinuation *continuation = (InputContinuation *) linitial(
		cscan->custom_private);
	if (continuation != NULL)
	{
		ParseContinuationState(extensionScanState, continuation);
	}

	if ((extensionScanState->batchSizeHintBytes > 0) ^
		(extensionScanState->contentTrackAttributeNumber > 0))
	{
		ereport(ERROR, (errmsg(
							"both batchSizeHint and batchSizeAttr must be set - or neither")));
	}

	/* The attrnumber must be in the tlist */
	if (extensionScanState->contentTrackAttributeNumber > list_length(
			cscan->scan.plan.targetlist))
	{
		ereport(ERROR, (errmsg(
							"content track attribute must be within the projected targetlist")));
	}

	return (Node *) cscanstate;
}


static void
ExtensionScanBeginCustomScan(CustomScanState *node, EState *estate,
							 int eflags)
{
	/* Initialize the current state of the plan */
	ExtensionScanState *extensionScanState = (ExtensionScanState *) node;
	extensionScanState->innerScanState = (ScanState *) ExecInitNode(
		extensionScanState->innerPlan, estate, eflags);

	if (extensionScanState->contentTrackAttributeNumber > InvalidAttrNumber)
	{
		TupleDesc resultDescriptor = ExecGetResultType(&node->ss.ps);

		/*
		 * ExecInitResultTypeTL uses the target list already validated in
		 * ExtensionScanCreateCustomScanState. Resolve both possible BSON types
		 * once because projections can change the stored document's type.
		 */
		int index = AttrNumberGetAttrOffset(
			extensionScanState->contentTrackAttributeNumber);
		Oid currentTypeId = TupleDescAttr(resultDescriptor, index)->atttypid;
		extensionScanState->contentTrackIsBson = currentTypeId == BsonTypeId() ||
												 currentTypeId ==
												 DocumentDBCoreBsonTypeId();
		if (!extensionScanState->contentTrackIsBson)
		{
			ereport(LOG, (errmsg(
							  "Cannot track cursor output size for attribute %d with type OID %u",
							  extensionScanState->contentTrackAttributeNumber,
							  currentTypeId)));
		}
	}

	if (extensionScanState->queryState.indexScanType ==
		ContinuationIndexScanType_SecondaryIndex)
	{
		Assert(IsA(extensionScanState->innerScanState, IndexScanState));
		IndexScanState *indexScanState = (IndexScanState *)
										 extensionScanState->innerScanState;
		Relation indexRelation = indexScanState->iss_RelationDesc;
		if (indexRelation != NULL)
		{
			strlcpy(extensionScanState->queryState.indexScanName,
					RelationGetRelationName(indexRelation), NAMEDATALEN);
			const bool copyIndexOptions = false;
			bytea **indexOptions = RelationGetIndexAttOptions(indexRelation,
															  copyIndexOptions);
			if (indexOptions != NULL && indexOptions[0] != NULL)
			{
				const char *indexCollation = NULL;
				uint32_t indexCollationLength = 0;
				Get_Index_Collation_Option(
					(BsonGinIndexOptionsBase *) indexOptions[0],
					collation, indexCollation, indexCollationLength);
				if (indexCollationLength > 0)
				{
					extensionScanState->queryState.indexScanCollation =
						MemoryContextStrdup(estate->es_query_cxt, indexCollation);
				}
			}
		}
	}

	/* Store the inner state here so that EXPLAIN works */
	extensionScanState->custom_scanstate.custom_ps = list_make1(
		extensionScanState->innerScanState);

	/* Set the currently tracked state for projections */
	CurrentQueryState = &extensionScanState->queryState;
}


static void
ExtensionScanEndCustomScan(CustomScanState *node)
{
	ExtensionScanState *extensionScanState = (ExtensionScanState *) node;

	/* reset any scanstate state here */
	CurrentQueryState = NULL;

	ExecEndNode((PlanState *) extensionScanState->innerScanState);
}


static void
ExtensionScanReScanCustomScan(CustomScanState *node)
{
	ExtensionScanState *extensionScanState = (ExtensionScanState *) node;

	/* reset any scanstate state here */
	extensionScanState->queryState.currentTupleCount = 0;
	extensionScanState->queryState.currentTupleValid = false;
	memset(&extensionScanState->queryState.continuationDatums, 0,
		   sizeof(Datum) * INDEX_MAX_KEYS);

	ExecReScan((PlanState *) extensionScanState->innerScanState);
}


static void
ExtensionScanExplainCustomScan(CustomScanState *node, List *ancestors,
							   ExplainState *es)
{
	ExtensionScanState *extensionScanState = (ExtensionScanState *) node;

	/*
	 * Report the cursor scan strategy. This field is consumed by the gateway
	 * explain layer and emitted in the queryPlanner stage of the wire-protocol
	 * explain response as "cursorScanType".
	 */
	if (extensionScanState->queryState.indexScanType ==
		ContinuationIndexScanType_PrimaryKey)
	{
		ExplainPropertyText("cursorScanType", "streamingPrimaryKey", es);
	}
	else if (extensionScanState->queryState.indexScanType ==
			 ContinuationIndexScanType_SecondaryIndex)
	{
		ExplainPropertyText("cursorScanType", "streamingSecondaryIndex", es);
	}
	else
	{
		ExplainPropertyText("cursorScanType", "streaming", es);
	}

	/* Explain any extension specific state */
	if (extensionScanState->batchCount > 0)
	{
		ExplainPropertyInteger("Page Row Count", "rows", extensionScanState->batchCount,
							   es);
	}

	if (extensionScanState->batchSizeHintBytes > 0)
	{
		ExplainPropertyInteger("Page Size Hint", "bytes",
							   extensionScanState->batchSizeHintBytes, es);
	}

	if (extensionScanState->rawUsercontinuation.value_type != BSON_TYPE_EOD)
	{
		ExplainPropertyText("Continuation", BsonValueToJsonForLogging(
								&extensionScanState->rawUsercontinuation), es);
	}
}


static TupleTableSlot *
ExtensionScanExecCustomScan(CustomScanState *pstate)
{
	ExtensionScanState *node = (ExtensionScanState *) pstate;

	/*
	 * Call ExecScan with the next/recheck methods. This handles
	 * Post-processing for projections, custom filters etc.
	 */
	TupleTableSlot *returnSlot = ExecScan(&node->custom_scanstate.ss,
										  (ExecScanAccessMtd) ExtensionScanNext,
										  (ExecScanRecheckMtd) ExtensionScanNextRecheck);

	if (!TupIsNull(returnSlot) && node->contentTrackIsBson)
	{
		bool isNull;
		Datum document = slot_getattr(returnSlot, node->contentTrackAttributeNumber,
									  &isNull);
		if (!isNull)
		{
			/*
			 * Count the projected BSON bytes, not the continuation. The row that
			 * crosses the hint is returned; the coordinator enforces its page size.
			 */
			Size bsonSize = toast_raw_datum_size(document) - VARHDRSZ;
			CurrentQueryState->currentEnumeratedSize += bsonSize;
		}
	}

	return returnSlot;
}


/*
 * Gets the actual underlying tuple stable slot for the scan.
 * This points to the actual CTID executed (For SeqScans the heap slot,
 * and for bitmap scans, the slot from the index).
 */
inline static TupleTableSlot *
GetOriginalSlot(ScanState *state, TupleTableSlot *slot)
{
	if (state->ps.ps_ExprContext->ecxt_scantuple != NULL)
	{
		return state->ps.ps_ExprContext->ecxt_scantuple;
	}

	return slot;
}


/* Post process the slot that we get from the inner scan and ensure that
 * we set any continuation state data.
 */
static void
PostProcessSlot(ExtensionScanState *extensionScanState, TupleTableSlot *slot)
{
	/* Increment the tuples we've seen and return the slot we just got */
	extensionScanState->queryState.currentTupleCount++;

	/* Store the actual slot visited */
	TupleTableSlot *originalSlot = GetOriginalSlot(extensionScanState->innerScanState,
												   slot);
	if (originalSlot->tts_tableOid == extensionScanState->queryState.currentTableId)
	{
		if (extensionScanState->queryState.indexScanType ==
			ContinuationIndexScanType_PrimaryKey)
		{
			if (originalSlot->tts_nvalid <
				(int) DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER)
			{
				/* Ensure we've got some valid attributes */
				originalSlot->tts_ops->getsomeattrs(originalSlot,
													DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER);
			}

			/* This is the shard key (it's int8) - copy by value */
			extensionScanState->queryState.continuationDatums[0] =
				originalSlot->tts_values[0];

			/* Copy it in the outer slot */
			pgbson *objectId = DatumGetPgBsonPacked(originalSlot->tts_values[1]);
			MemoryContext originalContext = MemoryContextSwitchTo(slot->tts_mcxt);
			extensionScanState->queryState.continuationDatums[1] = PointerGetDatum(
				PgbsonCloneFromPgbson(objectId));
			MemoryContextSwitchTo(originalContext);
		}
		else if (extensionScanState->queryState.indexScanType ==
				 ContinuationIndexScanType_SecondaryIndex)
		{
			/* For secondary indexes, we have the continuation as the TID below, but we also copy the
			 * current index key.
			 */
			IndexScanState *iss = (IndexScanState *) extensionScanState->innerScanState;

			bytea *dedupStateUnused = NULL;
			Datum currentKey = DocumentDBRumGetCurrentIndexKey(iss->iss_ScanDesc,
															   &dedupStateUnused);
			MemoryContext originalContext = MemoryContextSwitchTo(slot->tts_mcxt);
			bytea *buffer = DatumGetByteaPCopy(currentKey);
			extensionScanState->queryState.continuationDatums[0] = PointerGetDatum(
				buffer);
			MemoryContextSwitchTo(originalContext);
		}

		extensionScanState->queryState.currentTuple = originalSlot->tts_tid;
		extensionScanState->queryState.currentTupleValid = true;
	}
	else
	{
		extensionScanState->queryState.currentTupleValid = false;
	}
}


/*
 * Executes the inner scan and gets the next available Tuple for the query.
 */
static TupleTableSlot *
ExtensionScanNext(CustomScanState *node)
{
	ExtensionScanState *extensionScanState = (ExtensionScanState *) node;

	TupleTableSlot *slot;
	if (extensionScanState->hasUserContinuationState &&
		!extensionScanState->hasPrimaryKeyState)
	{
		bool shouldContinue = false;
		bool returnOnEquality = false;
		double numSkipped = 0;
		if (extensionScanState->hasSecondaryIndexState)
		{
			slot = SkipIndexScanWithContinuation(extensionScanState->innerScanState,
												 extensionScanState->cursorKeyDatums[0],
												 extensionScanState->queryState.
												 indexScanCollation,
												 &extensionScanState->
												 userContinuationState,
												 &shouldContinue,
												 &numSkipped);
		}
		else
		{
			slot = SkipWithUserContinuation(extensionScanState->innerScanState,
											&extensionScanState->userContinuationState,
											returnOnEquality,
											&shouldContinue,
											&numSkipped);
		}

		extensionScanState->hasUserContinuationState = false;
		if (slot != NULL)
		{
			PostProcessSlot(extensionScanState, slot);
			return slot;
		}
		else if (!shouldContinue)
		{
			return slot;
		}
	}

	/* Fetch a tuple from the underlying scan */
	slot = extensionScanState->innerScanState->ps.ExecProcNode(
		(PlanState *) extensionScanState->innerScanState);

	/* We're done scanning, so return NULL */

	if (TupIsNull(slot))
	{
		extensionScanState->queryState.currentTupleValid = false;
		return slot;
	}

	/* Check that we're under the page size. If we already exhausted the page size, return NULL */
	if (extensionScanState->batchCount > 0 &&
		extensionScanState->queryState.currentTupleCount >=
		extensionScanState->batchCount)
	{
		extensionScanState->queryState.currentTupleValid = false;
		return NULL;
	}

	if (extensionScanState->batchSizeHintBytes > 0 &&
		extensionScanState->queryState.currentEnumeratedSize >=
		extensionScanState->batchSizeHintBytes)
	{
		extensionScanState->queryState.currentTupleValid = false;
		return NULL;
	}

	/* Copy the slot onto our own query state for projection */
	PostProcessSlot(extensionScanState, slot);
	TupleTableSlot *ourSlot = node->ss.ss_ScanTupleSlot;
	return ExecCopySlot(ourSlot, slot);
}


/*
 * Runs the "recheck" flow for any tuples marked for recheck.
 * This is noop for the extension scan since the recheck is done by the inner scan
 * at this point.
 */
static bool
ExtensionScanNextRecheck(ScanState *state, TupleTableSlot *slot)
{
	/* The underlying scan takes care of recheck since we call ExecProcNode directly. We shouldn't need recheck */
	ereport(ERROR, (errmsg("Recheck is unexpected on Custom Scan")));
}


/*
 * Parses the incoming continuation to build the continuation state
 * For the current query.
 */
static void
ParseContinuationState(ExtensionScanState *extensionScanState,
					   InputContinuation *continuation)
{
	extensionScanState->queryState.currentTableId = continuation->queryTableId;
	extensionScanState->queryState.currentTableName = continuation->queryTableName;
	extensionScanState->queryState.indexScanType = continuation->indexScanType;

	bson_iter_t continuationIterator;
	PgbsonInitIterator(continuation->continuation, &continuationIterator);
	while (bson_iter_next(&continuationIterator))
	{
		const char *currentField = bson_iter_key(&continuationIterator);
		if (strcmp(currentField, ContinuationFields.BatchCount.string) == 0)
		{
			if (!BSON_ITER_HOLDS_NUMBER(&continuationIterator))
			{
				ereport(ERROR, (errmsg(
									"The value for batchCount must be provided as a numeric type.")));
			}
			else if (extensionScanState->batchCount > 0)
			{
				ereport(ERROR, (errmsg("batchCount cannot be specified twice.")));
			}

			extensionScanState->batchCount = BsonValueAsInt64(bson_iter_value(
																  &continuationIterator));
		}
		else if (strcmp(currentField, ContinuationFields.BatchSizeAttribute.string) == 0)
		{
			if (!BSON_ITER_HOLDS_NUMBER(&continuationIterator))
			{
				ereport(ERROR, (errmsg(
									"batchSizeAttr must be a number.")));
			}
			else if (extensionScanState->contentTrackAttributeNumber > 0)
			{
				ereport(ERROR, (errmsg("batchSizeAttr cannot be specified twice.")));
			}

			int32_t batchSizeAttribute = BsonValueAsInt32(bson_iter_value(
															  &continuationIterator));
			extensionScanState->contentTrackAttributeNumber =
				(AttrNumber) batchSizeAttribute;
		}
		else if (strcmp(currentField, ContinuationFields.BatchSizeHint.string) == 0)
		{
			if (!BSON_ITER_HOLDS_NUMBER(&continuationIterator))
			{
				ereport(ERROR, (errmsg("batchSizeHint value must be numeric.")));
			}
			else if (extensionScanState->batchSizeHintBytes > 0)
			{
				ereport(ERROR, (errmsg("batchSizeHint cannot be specified twice.")));
			}

			int32_t batchSizeHint = BsonValueAsInt32(bson_iter_value(
														 &continuationIterator));
			extensionScanState->batchSizeHintBytes = (uint64_t) batchSizeHint;
		}
		else if (strcmp(currentField, ContinuationFields.Continuation.string) == 0)
		{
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
				const bson_value_t *currentValue = bson_iter_value(&continuationArray);
				const char *tableName = NULL;
				bson_value_t continuationBinaryValue = { 0 };
				bson_value_t primaryKeyBsonValue = { 0 };
				bson_value_t secondaryIndexBsonValue = { 0 };
				while (bson_iter_next(&singleContinuationDoc))
				{
					StringView keyView = bson_iter_key_string_view(
						&singleContinuationDoc);
					if (StringViewEquals(&keyView, &ContinuationFields.TableName))
					{
						if (!BSON_ITER_HOLDS_UTF8(&singleContinuationDoc))
						{
							ereport(ERROR, (errmsg(
												"Expecting a valid string value for %s",
												ContinuationFields.TableName.string)));
						}

						tableName = bson_iter_utf8(&singleContinuationDoc, NULL);
					}
					else if (StringViewEquals(&keyView,
											  &ContinuationFields.Value))
					{
						continuationBinaryValue = *bson_iter_value(
							&singleContinuationDoc);
					}
					else if (StringViewEquals(&keyView,
											  &ContinuationFields.PrimaryKey))
					{
						primaryKeyBsonValue = *bson_iter_value(&singleContinuationDoc);
					}
					else if (StringViewEquals(&keyView,
											  &ContinuationFields.SecondaryIndex))
					{
						secondaryIndexBsonValue = *bson_iter_value(
							&singleContinuationDoc);
					}
				}

				if (tableName == NULL || strcmp(tableName,
												continuation->queryTableName) != 0)
				{
					continue;
				}

				if (continuationBinaryValue.value_type != BSON_TYPE_BINARY)
				{
					ereport(ERROR, (errmsg("Expecting binary value for %s",
										   ContinuationFields.Value.string)));
				}

				if (continuationBinaryValue.value.v_binary.data_len !=
					sizeof(ItemPointerData))
				{
					ereport(ERROR, (errmsg(
										"Invalid length for binary value %d, expecting %d",
										continuationBinaryValue.value.v_binary.data_len,
										(int) sizeof(ItemPointerData))));
				}

				if (EnablePrimaryKeyCursorScan &&
					primaryKeyBsonValue.value_type == BSON_TYPE_ARRAY)
				{
					bson_iter_t primaryKeyIterator;
					BsonValueInitIterator(&primaryKeyBsonValue, &primaryKeyIterator);
					int index = 0;
					while (bson_iter_next(&primaryKeyIterator))
					{
						if (index == 0)
						{
							extensionScanState->cursorKeyDatums[0] = Int64GetDatum(
								bson_iter_as_int64(&primaryKeyIterator));
						}
						else if (index == 1)
						{
							extensionScanState->cursorKeyDatums[1] = PointerGetDatum(
								PgbsonInitFromDocumentBsonValue(bson_iter_value(
																	&primaryKeyIterator)));
						}
						else
						{
							ereport(ERROR, (errmsg(
												"Invalid number of primary key fields")));
						}

						index++;
					}

					if (index != 2)
					{
						ereport(ERROR, (errmsg("Expecting 2 keys for the primary key ")));
					}

					extensionScanState->hasPrimaryKeyState = true;
				}

				if (secondaryIndexBsonValue.value_type == BSON_TYPE_DOCUMENT)
				{
					bson_iter_t secondaryIndexIterator;
					BsonValueInitIterator(&secondaryIndexBsonValue,
										  &secondaryIndexIterator);

					bool hasIndexName = false;
					bool hasIndexKey = false;
					while (bson_iter_next(&secondaryIndexIterator))
					{
						const char *key = bson_iter_key(&secondaryIndexIterator);
						if (strcmp(key, "idx") == 0)
						{
							if (bson_iter_type(&secondaryIndexIterator) != BSON_TYPE_UTF8)
							{
								ereport(ERROR, (errmsg(
													"Expected UTF-8 value for secondary index name")));
							}

							uint32_t indexNameLength = 0;
							const char *indexName = bson_iter_utf8(
								&secondaryIndexIterator, &indexNameLength);
							if (indexNameLength >= NAMEDATALEN)
							{
								ereport(ERROR, (errmsg("Secondary index name too long")));
							}

							strncpy(extensionScanState->secondaryIndexName, indexName,
									NAMEDATALEN);
							hasIndexName = true;
						}
						else if (strcmp(key, "key") == 0)
						{
							if (bson_iter_type(&secondaryIndexIterator) !=
								BSON_TYPE_BINARY)
							{
								ereport(ERROR, (errmsg(
													"Expected binary value for secondary index key")));
							}

							bson_subtype_t subType;
							uint32_t binaryLen;
							const uint8_t *bytes;
							bson_iter_binary(&secondaryIndexIterator, &subType,
											 &binaryLen, &bytes);

							bytea *buffer = palloc(binaryLen + VARHDRSZ);
							SET_VARSIZE(buffer, binaryLen + VARHDRSZ);
							memcpy(VARDATA(buffer), bytes, binaryLen);
							extensionScanState->cursorKeyDatums[0] = PointerGetDatum(
								buffer);
							hasIndexKey = true;
						}
						else
						{
							ereport(ERROR, (errmsg(
												"Unexpected field in secondary index document: %s",
												key)));
						}
					}

					if (!hasIndexName)
					{
						ereport(ERROR, (errmsg("Secondary index name is missing")));
					}
					if (!hasIndexKey)
					{
						ereport(ERROR, (errmsg("Secondary index key is missing")));
					}

					extensionScanState->hasSecondaryIndexState = true;
				}

				memcpy(&extensionScanState->userContinuationState,
					   continuationBinaryValue.value.v_binary.data,
					   sizeof(ItemPointerData));
				extensionScanState->rawUsercontinuation = *currentValue;
				extensionScanState->hasUserContinuationState = true;

				if (extensionScanState->hasSecondaryIndexState &&
					extensionScanState->hasPrimaryKeyState)
				{
					ereport(ERROR, (errmsg(
										"Both secondary index state and primary key state are set")));
				}
			}
		}
		else
		{
			ereport(ERROR, (errmsg("Unrecognized continuation field value %s",
								   currentField)));
		}
	}
}


#if PG_VERSION_NUM >= 180000

/*
 * Skips the bitmap scan to the user continuation point.
 * Returns true if the continuation point was found, false otherwise.
 *
 * We advance the underlying iterator to one block before the target block,
 * so that the next fetch will land on the correct block. This optimizes to avoid loading heap pages unnecessarily because every time next is called, the heap scan state
 * will load the next block and fetch the tuple, then we would compare against the continuation and discard if it was smaller, all that is wasted work.
 */
static bool
SkipBitmapToUserContinuation(BitmapHeapScanState *bitmapScanState,
							 ItemPointerData *userContinuation,
							 double *numSkipped)
{
	TBMIterator tbmiterator = { 0 };

	/* The bitmap scan state should never be initialized, however we add defensive check to not fail and also, this will be helpful for when we support paginated bitmaps. */
	if (!bitmapScanState->initialized)
	{
		if (bitmapScanState->pstate)
		{
			ereport(ERROR, (errmsg(
								"Parallel scan not supported for cursor continuation.")));
		}

		bitmapScanState->tbm = (TIDBitmap *) MultiExecProcNode(outerPlanState(
																   bitmapScanState));

		if (!bitmapScanState->tbm || !IsA(bitmapScanState->tbm, TIDBitmap))
		{
			elog(ERROR, "unrecognized result from subplan");
		}

		/* We don't support parallel scans in continuations so we just pass an InvalidDsaPointer. */
		tbmiterator = tbm_begin_iterate(bitmapScanState->tbm,
										bitmapScanState->ss.ps.state->es_query_dsa,
										InvalidDsaPointer);

		if (!bitmapScanState->ss.ss_currentScanDesc)
		{
			bitmapScanState->ss.ss_currentScanDesc =
				table_beginscan_bm(bitmapScanState->ss.ss_currentRelation,
								   bitmapScanState->ss.ps.state->es_snapshot,
								   0,
								   NULL
#if PG_VERSION_NUM >= 190000
								   , SO_NONE
#endif
								   );
		}

		bitmapScanState->ss.ss_currentScanDesc->st.rs_tbmiterator = tbmiterator;
		bitmapScanState->initialized = true;
	}
	else
	{
		tbm_end_iterate(&bitmapScanState->ss.ss_currentScanDesc->st.rs_tbmiterator);
		tbmiterator = tbm_begin_iterate(bitmapScanState->tbm,
										bitmapScanState->ss.ps.state->es_query_dsa,
										InvalidDsaPointer);
		bitmapScanState->ss.ss_currentScanDesc->st.rs_tbmiterator = tbmiterator;
	}

	/* move forward to the current continuation block number. */
	bool foundTargetTid = false;
	BlockNumber target_blockno = ItemPointerGetBlockNumber(userContinuation);

	Assert(target_blockno != InvalidBlockNumber);

	/* ahead iterator to stop the real iterator one block behind, we need this approach in case there were deletion of blocks in between continuations. */
	TBMIterator tmp_tbmiterator = { 0 };

	if (target_blockno <= 1)
	{
		foundTargetTid = true;
	}
	else
	{
		tmp_tbmiterator = tbm_begin_iterate(bitmapScanState->tbm,
											bitmapScanState->ss.ps.state->es_query_dsa,
											InvalidDsaPointer);
	}

	TBMIterateResult tbmres = {
		.blockno = InvalidBlockNumber,
		.internal_page = NULL,
	};


	TBMIterateResult tbmres_tmp = {
		.blockno = InvalidBlockNumber,
		.internal_page = NULL,
	};

	while (!foundTargetTid && tbm_iterate(&tmp_tbmiterator, &tbmres_tmp))
	{
		CHECK_FOR_INTERRUPTS();

		BlockNumber blockno = tbmres_tmp.blockno;
		if (blockno < target_blockno)
		{
			(*numSkipped)++;
			tbm_iterate(&tbmiterator, &tbmres);
			continue; /* Skip blocks before target */
		}
		else
		{
			/* We are either on the target block at the ahead iterator or we got to a larger block, we stop here. */
			foundTargetTid = true;
			tbm_end_iterate(&tmp_tbmiterator);
		}
	}

	if (!foundTargetTid)
	{
		tbm_end_iterate(&tmp_tbmiterator);
		tbm_end_iterate(&tbmiterator);
		return false;
	}
	Assert(target_blockno <= 1 ||
		   tbmres.blockno < target_blockno);

	/* Since we are stopping one block earlier, we set the heap scan descriptor values to invalid so that fetch next skips this block and fetches the right tuple. */
	HeapScanDesc hscan = (HeapScanDesc) bitmapScanState->ss.ss_currentScanDesc;
	hscan->rs_cindex = MaxOffsetNumber + 1;
	hscan->rs_ntuples = 0;

	return true;
}


#else

/*
 * Skips the bitmap scan to the user continuation point.
 * Returns true if the continuation point was found, false otherwise.
 *
 * We advance the underlying iterator to one block before the target block,
 * so that the next fetch will land on the correct block. This optimizes to avoid loading heap pages unnecessarily because every time next is called, the heap scan state
 * will load the next block and fetch the tuple, then we would compare against the continuation and discard if it was smaller, all that is wasted work.
 */
static bool
SkipBitmapToUserContinuation(BitmapHeapScanState *bitmapScanState,
							 ItemPointerData *userContinuation,
							 double *numSkipped)
{
	TBMIterator *tbmiterator = NULL;

	/* The bitmap scan state should never be initialized, however we add defensive check to not fail and also, this will be helpful for when we support paginated bitmaps. */
	if (!bitmapScanState->initialized)
	{
		if (bitmapScanState->pstate)
		{
			ereport(ERROR, (errmsg(
								"Parallel scan not supported for cursor continuation.")));
		}

		bitmapScanState->tbm = (TIDBitmap *) MultiExecProcNode(outerPlanState(
																   bitmapScanState));

		if (!bitmapScanState->tbm || !IsA(bitmapScanState->tbm, TIDBitmap))
		{
			elog(ERROR, "unrecognized result from subplan");
		}

		tbmiterator = tbm_begin_iterate(bitmapScanState->tbm);
		bitmapScanState->tbmres = NULL;

		if (!bitmapScanState->ss.ss_currentScanDesc)
		{
			bitmapScanState->ss.ss_currentScanDesc =
				table_beginscan_bm(bitmapScanState->ss.ss_currentRelation,
								   bitmapScanState->ss.ps.state->es_snapshot,
								   0,
	#if PG_VERSION_NUM >= 170000
								   NULL,
								   true);
	#else
								   NULL);
	#endif
		}

		bitmapScanState->tbmiterator = tbmiterator;
		bitmapScanState->initialized = true;
	}
	else
	{
		tbm_end_iterate(bitmapScanState->tbmiterator);
		tbmiterator = tbm_begin_iterate(bitmapScanState->tbm);
		bitmapScanState->tbmiterator = tbmiterator;
	}

	/* move forward to the current continuation block number. */
	bool foundTargetTid = false;
	BlockNumber target_blockno = ItemPointerGetBlockNumber(userContinuation);
	Assert(target_blockno != InvalidBlockNumber);

	/* We use an ahead iterator to stop the real iterator one block behind, we need this approach for fetch next to initialize the heap scan state properly and for that it needs to iterate again
	 * that way we're guaranteed we always stop at the correct block, also this protects us from the case of a block being deleted in between continuations. */
	TBMIterator *tmp_tbmiterator = NULL;
	if (target_blockno <= 1)
	{
		foundTargetTid = true;
	}
	else
	{
		tmp_tbmiterator = tbm_begin_iterate(bitmapScanState->tbm);
	}

	TBMIterateResult *tbmres = NULL;
	TBMIterateResult *tbmres_tmp = NULL;
	while (!foundTargetTid)
	{
		CHECK_FOR_INTERRUPTS();

		tbmres_tmp = tbm_iterate(tmp_tbmiterator);
		if (!tbmres_tmp)
		{
			break;
		}

		BlockNumber blockno = tbmres_tmp->blockno;
		(*numSkipped) += tbmres_tmp->ntuples;
		if (blockno < target_blockno)
		{
			tbmres = tbm_iterate(tbmiterator);
			continue;
		}
		else
		{
			/* We are either on the target block at the ahead iterator or we got to a larger block, we stop here. */
			foundTargetTid = true;
			tbm_end_iterate(tmp_tbmiterator);
		}
	}

	if (!foundTargetTid)
	{
		tbm_end_iterate(tbmiterator);
		tbm_end_iterate(tmp_tbmiterator);
		return false;
	}

	/* if tbmres is NULL, we are on the first block number. */
	Assert(tbmres == NULL || tbmres->blockno < target_blockno);

	bitmapScanState->tbmres = tbmres;

	/* Since we are stopping one block earlier, we set the heap scan descriptor values to invalid so that fetch next skips this block and fetches the right tuple. */
	HeapScanDesc hscan = (HeapScanDesc) bitmapScanState->ss.ss_currentScanDesc;
	hscan->rs_cindex = MaxOffsetNumber + 1;
	hscan->rs_ntuples = 0;

	return true;
}


#endif


static TupleTableSlot *
SkipIndexScanWithContinuation(ScanState *innerScanState, Datum indexKey,
							  const char *collation, ItemPointer
							  userContinuation,
							  bool *shouldContinue, double *numSkipped)
{
	*shouldContinue = false;
	*numSkipped = 0;

	bytea *storedContinuation = DatumGetByteaP(indexKey);
	Assert(ScanDirectionIsForward(innerScanState->ps.state->es_direction));
	while (true)
	{
		CHECK_FOR_INTERRUPTS();

		TupleTableSlot *slot = innerScanState->ps.ExecProcNode(
			(PlanState *) innerScanState);
		if (TupIsNull(slot))
		{
			return slot;
		}

		IndexScanState *indexScanState = (IndexScanState *) innerScanState;
		bytea *dedupState = NULL;
		Datum indexKeyValue = DocumentDBRumGetCurrentIndexKey(
			indexScanState->iss_ScanDesc, &dedupState);
		if (dedupState != NULL)
		{
			pfree(dedupState);
			dedupState = NULL;
		}

		bytea *indexKeyBuffer = DatumGetByteaP(indexKeyValue);

		bool isComparisonValidIgnore = false;
		int cmp = CompareSerializedBsonIndexTerms(indexKeyBuffer, storedContinuation,
												  collation, &isComparisonValidIgnore);
		if ((Pointer) indexKeyBuffer != DatumGetPointer(indexKeyValue))
		{
			pfree(indexKeyBuffer);
		}

		if (cmp > 0)
		{
			/* Passed the index key - keep the slot. */
			return slot;
		}
		else if (cmp < 0)
		{
			/* The ordered scan can start below the continuation's lower bound. */
			(*numSkipped)++;
			continue;
		}

		/* On the same index key - compare the tuple's TID with the user continuation. */

		(*numSkipped)++;
		TupleTableSlot *originalSlot = GetOriginalSlot(innerScanState, slot);
		if (ItemPointerCompare(&originalSlot->tts_tid, userContinuation) == 0)
		{
			*shouldContinue = true;

			/* Return the matching tuple. This is used when the continuation
			 * points to a tuple that was fetched but not emitted to the client
			 * (e.g., dynamic cursor bitmap scans where the batch limit was
			 * reached before writing the tuple). */
			return NULL;
		}

		if (ItemPointerCompare(&originalSlot->tts_tid, userContinuation) > 0)
		{
			/* already found a slot after the continuation. return. */
			return slot;
		}
	}
}


/*
 * Skips enumerating rows until the specified continuation is hit.
 * If the enumeration lands *after* the given continuation, returns the tuple
 * If the enumeration ends before the continuation is hit, returns NULL and shouldContinue = false.
 * If the enumeration ends at the continuation point, returns NULL and sets shouldContinue = true.
 */
TupleTableSlot *
SkipWithUserContinuation(ScanState *innerScanState, ItemPointer userContinuation,
						 bool returnOnEquality, bool *shouldContinue, double *numSkipped)
{
	*shouldContinue = false;
	*numSkipped = 0;

	if ((EnableContinuationFastBitmapLookup || EnableIndexScanOnStreamingCursors) &&
		innerScanState->ps.type == T_BitmapHeapScanState)
	{
		BitmapHeapScanState *bitmapScanState =
			(BitmapHeapScanState *) &innerScanState->ps;
		bool found = SkipBitmapToUserContinuation(bitmapScanState,
												  userContinuation,
												  numSkipped);
		if (!found)
		{
			return NULL;
		}
	}
	else if (innerScanState->ps.type == T_BitmapHeapScanState)
	{
		ReportFeatureUsage(FEATURE_CURSOR_CAN_USE_FAST_BITMAP);
	}

	while (true)
	{
		TupleTableSlot *slot = innerScanState->ps.ExecProcNode(
			(PlanState *) innerScanState);
		if (TupIsNull(slot))
		{
			return slot;
		}

		/* With SeqScans, the slots are stored in the exct. So we retrieve it from there
		 * For bitmap heap scans, that field is null and so we retrieve the slot directly
		 * Note that there is an implicit dependency that the slot is returned in ascending
		 * slot order. This does present a small problem with vacuum and autovacuum. These
		 * would need to be reconciled as we build more scans on top of this.
		 * TODO: Consider impact of VACUUM on the cursor state execution and skip
		 */
		(*numSkipped)++;
		TupleTableSlot *originalSlot = GetOriginalSlot(innerScanState, slot);
		if (ItemPointerCompare(&originalSlot->tts_tid, userContinuation) == 0)
		{
			*shouldContinue = true;

			/* Return the matching tuple. This is used when the continuation
			 * points to a tuple that was fetched but not emitted to the client
			 * (e.g., dynamic cursor bitmap scans where the batch limit was
			 * reached before writing the tuple). */
			return returnOnEquality ? slot : NULL;
		}

		if (ItemPointerCompare(&originalSlot->tts_tid, userContinuation) > 0)
		{
			/* already found a slot after the continuation. return. */
			return slot;
		}
	}
}


/*
 * Support for comparing two Scan extensible nodes
 * Currently insupported.
 */
static bool
EqualUnsupportedExtensionScanNode(const struct ExtensibleNode *a,
								  const struct ExtensibleNode *b)
{
	ereport(ERROR, (errmsg("Equal for node type not implemented")));
}


/*
 * Support for Copying the InputContinuation node
 */
static void
CopyNodeInputContinuation(struct ExtensibleNode *target_node, const struct
						  ExtensibleNode *source_node)
{
	InputContinuation *from = (InputContinuation *) source_node;

	InputContinuation *newNode = (InputContinuation *) target_node;
	newNode->extensible.type = T_ExtensibleNode;
	newNode->extensible.extnodename = InputContinuationNodeName;
	newNode->continuation = PgbsonCloneFromPgbson(from->continuation);
	newNode->queryTableId = from->queryTableId;
	newNode->queryTableName = pstrdup(from->queryTableName);
	newNode->indexScanType = from->indexScanType;
}


/*
 * Support for Outputing the InputContinuation node
 */
static void
OutInputContinuation(StringInfo str, const struct ExtensibleNode *raw_node)
{
	InputContinuation *node = (InputContinuation *) raw_node;

	const char *string = PgbsonToHexadecimalString(node->continuation);
	WRITE_STRING_FIELD_VALUE(continuation, string);
	WRITE_OID_FIELD(queryTableId);
	WRITE_STRING_FIELD(queryTableName);
	WRITE_INT32_FIELD(indexScanType);
}


/*
 * Function for reading DocumentDBApiScan node inverse of Out
 */
static void
ReadCustomScanContinuationExtensionScanNode(struct ExtensibleNode *node)
{
	const char *token;
	char *continuationStr;
	int length;
	InputContinuation *local_node = (InputContinuation *) node;
	local_node->extensible.type = T_ExtensibleNode;
	local_node->extensible.extnodename = InputContinuationNodeName;

	READ_STRING_FIELD_VALUE(continuationStr);
	READ_OID_FIELD(queryTableId);
	READ_STRING_FIELD(queryTableName);
	READ_INT32_FIELD(indexScanType);
	if (continuationStr != NULL)
	{
		local_node->continuation = PgbsonInitFromHexadecimalString(continuationStr);
	}
}


static RestrictInfo *
BuildPrimaryKeyRestrictInfo(PlannerInfo *root, RelOptInfo *rel,
							IndexOptInfo *indexInfo,
							Datum *primaryKeyDatums, bool rowCompareIsInclusive,
							ScanDirection scandir,
							bool *isObjectIdContinuation)
{
	ListCell *cell;
	bool hasShardKeyEquality = false;
	foreach(cell, indexInfo->indrestrictinfo)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(cell);
		int64 shardKeyValueIgnore;
		if (IsOpExprShardKeyEquality(rinfo->clause, &shardKeyValueIgnore))
		{
			hasShardKeyEquality = true;
			break;
		}
	}

	Var *objectIdVar = makeVar(rel->relid, DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER,
							   BsonTypeId(), -1, InvalidOid, 0);

	Const *objectIdConst = makeConst(BsonTypeId(), -1, InvalidOid, -1,
									 primaryKeyDatums[1], false, false);
	Expr *skipExpr;
	*isObjectIdContinuation = false;

	Oid bsonCompareOp;
	Oid shardKeyCompareOp;
#if PG_VERSION_NUM >= 180000
	CompareType cmptype;
#else
	RowCompareType rcType;
#endif

	if (ScanDirectionIsBackward(scandir))
	{
		bsonCompareOp = rowCompareIsInclusive ? BsonLessThanEqualOperatorId() :
						BsonLessThanOperatorId();
		shardKeyCompareOp = rowCompareIsInclusive ? BigIntLessEqualOperatorId() :
							BigIntLessOperatorId();
#if PG_VERSION_NUM >= 180000
		cmptype = rowCompareIsInclusive ? COMPARE_LE : COMPARE_LT;
#else
		rcType = rowCompareIsInclusive ? ROWCOMPARE_LE : ROWCOMPARE_LT;
#endif
	}
	else
	{
		bsonCompareOp = rowCompareIsInclusive ? BsonGreaterThanEqualOperatorId() :
						BsonGreaterThanOperatorId();
		shardKeyCompareOp = rowCompareIsInclusive ? BigIntGreaterEqualOperatorId() :
							BigIntGreaterOperatorId();
#if PG_VERSION_NUM >= 180000
		cmptype = rowCompareIsInclusive ? COMPARE_GE : COMPARE_GT;
#else
		rcType = rowCompareIsInclusive ? ROWCOMPARE_GE : ROWCOMPARE_GT;
#endif
	}

	if (hasShardKeyEquality)
	{
		/* Construct object_id > in this path */
		skipExpr = make_opclause(bsonCompareOp, BOOLOID, false, (Expr *) objectIdVar,
								 (Expr *) objectIdConst, InvalidOid, InvalidOid);
		*isObjectIdContinuation = true;
	}
	else
	{
		Var *shardKeyVar = makeVar(rel->relid,
								   DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER,
								   INT8OID, -1, InvalidOid, 0);


		Const *shardKeyConst = makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
										 primaryKeyDatums[0], false, true);
		RowCompareExpr *rcexpr = makeNode(RowCompareExpr);
#if PG_VERSION_NUM >= 180000
		rcexpr->cmptype = cmptype;
#else
		rcexpr->rctype = rcType;
#endif


		rcexpr->opnos = list_make2_oid(shardKeyCompareOp, bsonCompareOp);
		rcexpr->opfamilies = list_make2_oid(IntegerOpsOpFamilyOid(),
											BsonBtreeOpFamilyOid());
		rcexpr->inputcollids = list_make2_oid(InvalidOid, InvalidOid);
		rcexpr->largs = list_make2(shardKeyVar, objectIdVar);
		rcexpr->rargs = list_make2(shardKeyConst, objectIdConst);
		skipExpr = (Expr *) rcexpr;
	}


	RestrictInfo *shardKeyRestrict = make_simple_restrictinfo(root, skipExpr);

	return shardKeyRestrict;
}


/*
 * ResolveCoerceViaIOToConst
 *
 * When a query is dispatched via remote execution (e.g. through Citus),
 * constant parameters may arrive wrapped in a CoerceViaIO node containing
 * the text representation of the value. This function unwraps such nodes
 * by evaluating the inner expression to a Const, validating that the inner
 * Const type is bytea or bson (the expected binary types for cursor state),
 * and converting through the proper IO functions to produce the target type.
 *
 * If the node is already a Const or is not a CoerceViaIO, returns NULL
 * indicating no transformation was performed.
 *
 * expectedTypeOid: the expected result type of the coercion (typically bson).
 */
Node *
ResolveCoerceViaIOToConst(Node *arg, Oid expectedTypeOid)
{
	if (!IsA(arg, CoerceViaIO))
	{
		return NULL;
	}

	CoerceViaIO *coerce = (CoerceViaIO *) arg;
	Node *innerArg = (Node *) coerce->arg;
	innerArg = eval_const_expressions(NULL, innerArg);

	if (!IsA(innerArg, Const))
	{
		ereport(ERROR, (errmsg(
							"Invalid cursor state provided - CoerceViaIO inner arg must be a const value. found: %d",
							innerArg->type)));
	}

	Const *innerConst = (Const *) innerArg;
	if (innerConst->constisnull)
	{
		return (Node *) innerConst;
	}

	/* Validate that the inner const is a binary type (bytea or bson) */
	Oid innerType = innerConst->consttype;
	bool isValidType = (innerType == BYTEAOID ||
						innerType == BsonTypeId());
	if (!isValidType)
	{
		ereport(ERROR, (errmsg(
							"Invalid cursor state type in CoerceViaIO - expected bytea or bson, found type OID: %u",
							innerType)));
	}

	/* Validate coercion target matches expected type */
	if (expectedTypeOid != InvalidOid && coerce->resulttype != expectedTypeOid)
	{
		ereport(ERROR, (errmsg(
							"Invalid CoerceViaIO result type - expected OID %u, found OID %u",
							expectedTypeOid, coerce->resulttype)));
	}

	/* Convert through IO: source output func -> text -> target input func */
	Oid outputFuncId;
	bool typIsVarlena;
	getTypeOutputInfo(innerConst->consttype, &outputFuncId, &typIsVarlena);
	char *textValue = OidOutputFunctionCall(outputFuncId,
											innerConst->constvalue);

	Oid inputFuncId;
	Oid typIOParam;
	getTypeInputInfo(coerce->resulttype, &inputFuncId, &typIOParam);
	Datum result = OidInputFunctionCall(inputFuncId, textValue, typIOParam, -1);

	return (Node *) makeConst(coerce->resulttype, -1,
							  coerce->resultcollid, -1,
							  result, false, false);
}
