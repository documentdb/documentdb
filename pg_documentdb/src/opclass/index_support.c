/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/opclass/index_support.c
 *
 * Support methods for index selection and push down.
 * See also: https://www.postgresql.org/docs/current/gin-extensibility.html
 * See also: https://www.postgresql.org/docs/current/xfunc-optimization.html
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <math.h>
#include <miscadmin.h>
#include <fmgr.h>
#include <nodes/nodes.h>
#include <utils/builtins.h>
#include <catalog/pg_type.h>
#include <nodes/pathnodes.h>
#include <nodes/supportnodes.h>
#include <nodes/makefuncs.h>
#include <nodes/nodeFuncs.h>
#include <catalog/pg_am.h>
#include <optimizer/paths.h>
#include <parser/parsetree.h>
#include <optimizer/pathnode.h>
#include "nodes/pg_list.h"
#include <pg_config_manual.h>
#include <utils/lsyscache.h>
#include <optimizer/restrictinfo.h>
#include <optimizer/cost.h>
#include <access/genam.h>
#include <utils/index_selfuncs.h>
#include <utils/selfuncs.h>
#include <access/gin.h>
#include <catalog/pg_collation.h>

#include "metadata/index.h"
#include "query/query_operator.h"
#include "collation/collation.h"
#include "opclass/bson_gin_index_types_core.h"
#include "geospatial/bson_geospatial_geonear.h"
#include "planner/mongo_query_operator.h"
#include "opclass/bson_index_support.h"
#include "customscan/bson_tid_dedup_scan.h"
#include "opclass/bson_gin_composite_private.h"
#include "opclass/bson_gin_index_mgmt.h"
#include "opclass/bson_gin_composite_scan.h"
#include "opclass/bson_text_gin.h"
#include "metadata/metadata_cache.h"
#include "utils/documentdb_errors.h"
#include "utils/feature_counter.h"
#include "vector/vector_utilities.h"
#include "vector/vector_spec.h"
#include "utils/version_utils.h"
#include "query/bson_compare.h"
#include "utils/hashset_utils.h"
#include "io/bsonvalue_utils.h"
#include "io/bson_hash.h"
#include "index_am/index_am_utils.h"
#include "utils/docdb_make_funcs.h"
#include "query/bson_dollar_selectivity.h"
#include "planner/documentdb_planner.h"
#include "aggregation/bson_query_common.h"
#include "index_am/documentdb_rum.h"
#include "index_am/index_am_extend_query.h"
#include "api_hooks.h"

typedef struct
{
	pgbsonelement minElement;
	bool isMinInclusive;
	IndexClause *minClause;
	pgbsonelement maxElement;
	bool isMaxInclusive;
	IndexClause *maxClause;

	bool isInvalidCandidateForRange;
} DollarRangeElement;

typedef struct
{
	Expr *documentExpr;
	const char *documentDBIndexName;
	bool isSparse;
	int64_t indexId;
	List *matchedIndexes;
} IndexHintMatchContext;

typedef struct
{
	bson_value_t value;
	RestrictInfo *restrictInfo;
} RuntimePrimaryKeyRestrictionData;

typedef struct
{
	RestrictInfo *shardKeyQualExpr;
	struct
	{
		bson_value_t equalityBsonValue;
		RestrictInfo *restrictInfo;
		bool isPrimaryKeyEquality;
	} objectId;


	/* Found paths */
	IndexPath *primaryKeyLookupPath;

	/* Runtime expression checks for $eq
	 * List of RuntimePrimaryKeyRestrictionData
	 */
	List *runtimeEqualityRestrictionData;

	/* Runtime expression checks for $in
	 * List of RuntimePrimaryKeyRestrictionData
	 */
	List *runtimeDollarInRestrictionData;
} PrimaryKeyLookupContext;

/*
 * A single query predicate for an elemMatch call.
 */
typedef struct IndexElemMatchSingleOp
{
	/* The indexop for the request */
	BsonIndexStrategy op;

	/* The query predicate value */
	bson_value_t value;
} IndexElemMatchSingleOp;

/* the per path match operations */
typedef struct IndexElemMatchPathState
{
	/* The path that is matched */
	const char *indexPath;
	uint32_t indexPathLength;

	/* Whether or not the path is the top level index query
	 * e.g. if the query is "a": { "$elemMatch": { "b": 5 } }
	 * on index "a.b": -> isTopLevel: false
	 * if the query is "a.b": { "$elemMatch": { "$eq": 5 } }
	 * on index "a.b": -> isTopLevel: true
	 */
	bool isTopLevel;

	/* Whether or not the subpath relative to the $elemMatch root
	 * has multiple segments.
	 * e.g., if the query is "a": { "$elemMatch": { "b.c" : 5 } }
	 * then the root path is "a" and the subpath is "b.c". Since the
	 * subpath "b.c" has multiple segments, hasMultiSegmentSubpath would be true.
	 * If the query is "a.b": { "$elemMatch": { "c" : 5 } }
	 * then the root path is "a.b" and the subpath is "c". Since the
	 * subpath "c" has only one segment, hasMultiSegmentSubpath would be false.
	 */
	bool hasMultiSegmentSubpath;

	/* A list of IndexElemMatchSingleOp for this path */
	List *singleOps;
} IndexElemMatchPathState;

/* State tracking the query walking for elemMatch operators */
typedef struct IndexElemmatchState
{
	/* A list of IndexElemMatchPathState - one per index paths */
	List *pathStates;
} IndexElemmatchState;

/* State tracking the query walking for projection variables and subqueries */
typedef struct ProjectionVarQueryState
{
	bool hasNonDocumentVar;
	bool hasDocumentVar;
	bool hasQuery;
	PlannerInfo *root;
	Index scanRti;
} ProjectionVarQueryState;

/*
 * Explicit multi-key state of a composite index, threaded through the index-only
 * scan eligibility checks. Mirrors the IndexMultiKeyStatus model used by composite
 * bound generation: each layer derives a per-column IndexMultiKeyStatus from this
 * and errs towards "not index-only" unless a column is provably non-multi-key.
 */
typedef struct IndexOnlyScanMultiKeyState
{
	/* Whether any column of the index is multi-key (from the index metadata). */
	bool isMultiKeyIndex;

	/* Per-column multi-key bits (bit i set => column i is multi-key). Only
	 * meaningful when isPerPathMultiKeyTracked is true. */
	uint32 multiKeyPathBitMask;

	/* Whether the index tracks per-path multi-key state (mkp=true) and the planner
	 * is allowed to use it. When false, only isMultiKeyIndex is known. */
	bool isPerPathMultiKeyTracked;
} IndexOnlyScanMultiKeyState;

/* State tracking field coverage for index-only scans */
typedef struct FieldCoverageState
{
	PlannerInfo *root;
	Index expectedRti;
	IndexOptInfo *indexInfo;
	bool hasUncoveredField;
	bool indexHasCollation;

	/* Multi-key state of indexPath, used to gate multi-key columns out of coverage. */
	const IndexOnlyScanMultiKeyState *multiKeyState;
} FieldCoverageState;


/*
 * Per-$or-branch equality bounds captured for the BitmapOr -> MergeAppend
 * rewrite. A MergeAppend concatenates its children without deduplicating
 * tuples (unlike a BitmapOr, which unions TID bitmaps), so a document reachable
 * through more than one branch would be emitted once per matching branch. These
 * bounds let the rewrite prove pairs of branches disjoint and skip the de-dup:
 * two branches are disjoint when some scalar (non-multikey) index column is
 * bound to a different equality constant in both, since a document holds a
 * single value per scalar column and cannot satisfy both equalities at once.
 * When disjointness cannot be proven the rewrite still proceeds and a heap-TID
 * de-dup CustomScan above the MergeAppend removes any repeats.
 */
typedef struct BitmapOrBranchEqBounds
{
	/* hasEquality[c] is true when column c is bound to an equality constant. */
	bool hasEquality[INDEX_MAX_KEYS];

	/* The equality value bound to column c (valid only when hasEquality[c]). */
	bson_value_t values[INDEX_MAX_KEYS];
} BitmapOrBranchEqBounds;

/* Per-$in metadata used to expand a $in (@*=) filter on an equality-prefix column of a composite index into one point-equality (@=) clause per value */
typedef struct InPrefixOpInfo
{
	/* The index column the $in prefix maps to. */
	AttrNumber indexcol;

	/*
	 * The composite-opclass column this $in was expanded from. Distinct from
	 * indexcol, which on a composite index is the single shared document column
	 * and therefore identical for every $in. Used to build the exploded-column
	 * bitmask that decides whether the merge needs heap-TID de-duplication.
	 */
	int32_t compositeColumn;

	Expr *leftExpr;

	/* One bson Const per $in value, each of the form { "<path>": <value> }, ready to be the right-hand argument of a point-equality (@=) operator */
	List *valueConsts;

	/* The original $in RestrictInfo this prefix was expanded from. Each child carries
	 * it back as a non-lossy placeholder IndexClause to keep the planner from re-attaching
	 * it as a redundant per-child recheck Filter (see the child build loop).
	 */
	RestrictInfo *inRinfo;
} InPrefixOpInfo;


/*
 * Output of TryBuildMergeSortInPrefixPlan: the per-index metadata that both the
 * cost-estimate marking pass and the relpathlist rewrite need to drive the
 * $in-prefix merge-sort explosion. Computing it in one place keeps the two
 * passes in lockstep so they cannot disagree about whether (or how) an index
 * qualifies.
 */
typedef struct MergeSortInPrefixPlan
{
	/* Suffix order-by index clauses shared by every exploded child scan. */
	List *orderByClauses;

	/* One InPrefixOpInfo per $in prefix column that must be exploded. */
	List *inInfos;

	/* Non-exploded index clauses carried unchanged into each child scan. */
	List *otherClauses;

	/* Equality-bound composite columns (from $in prefixes and point filters).
	 * Used only as a cheap necessary pre-check by the marking pass; the rewrite
	 * relies on per-child pathkey validation as the authoritative check. */
	bool equalityPrefixes[INDEX_MAX_KEYS];

	/* Lowest/highest composite-opclass column among the servable prefix sort
	 * keys (see BuildMergeSortOrderByClauses). */
	int32_t minSortColumn;
	int32_t maxSortColumn;

	/* Number of leading query sort keys the index-servable prefix covers. The
	 * MergeAppend advertises this many leading pathkeys; any remaining sort keys
	 * are sorted above it (a plain or incremental Sort, chosen by cost). Equals
	 * the full sort length for the fully-covered case (no extra sort needed). */
	int prefixLength;

	/* Product of the exploded $in cardinalities (bounded by the cap). */
	int numChildren;
} MergeSortInPrefixPlan;

/* The state for the owning clause of a lowest column. */
typedef struct RctLowestColumnOwnerState
{
	IndexClause *ownerClause;
	bool isElemMatch;
	bool lowestColumnHasMultiSegmentSubpath;
	bool lowestColumnHasEquality;

	/* This can happen if there is a wildcard index. */
	bool hasMultipleLowestColumnQuals;
} RctLowestColumnOwnerState;

/*
 * State that tracks, for each prefix, what is the lowest column and how many clauses refer to it.
 */
typedef struct RctPrefixState
{
	/* Must be first: hash key*/
	StringView prefix;
	int32_t lowestColumn;
	List *lowestColumnOwners;
	RctLowestColumnOwnerState *selectedOwnerState;
	bool retainOnlySelectedOwner;
} RctPrefixState;


/*
 * Planner state for one derived composite-index qual.
 *
 * For items: {$elemMatch: {x: 1, y: 2}}, the derived items.x and items.y
 * quals have the same owner and may both remain.
 * For independent items.x and items.y predicates, each qual has a
 * different owner, so the secondary qual is trimmed.
 */
typedef struct RctQualInfo
{
	IndexClause *ownerClause;
	RestrictInfo *derivedRestrictInfo;
	StringView pathPrefix;
	int32_t columnNumber;
	bool isElemMatchQual;
	bool hasMultiSegmentSubpath;
	bool hasEqualityOperator;
} RctQualInfo;


extern bool EnableExtendedExplainPlans;
extern bool EnableExplainScanIndexCosts;
extern bool EnableOrderByIndexTerm;
extern bool EnableMultiKeyFilterIndexOnlyScan;
extern bool EnableExtendedIndexes;
extern bool EnableCollationWithNonUniqueOrderedIndexes;
extern bool EnableSupportFunctionIdPushdown;
extern bool EnablePrimaryKeyLookupEstimates;
extern bool EnableGroupByMultiKeySortPushdown;
extern bool EnableDistinctMultiKeySortPushdown;
extern bool EnableSkipSortPushdownForNonPointEqualities;
extern bool EnableCompositeReducedCorrelatedBoundsPlanning;
extern bool EnableCrossIndexBitmapOrSortMerge;
extern bool EnableCompositeReducedCorrelatedFirstOwnerFallback;
extern bool EnableReducedCorrelatedNonMultiKeyOrderBy;
extern bool EnableLookupJoinSelectivityFromStats;
extern bool EnableFullScanCostAndSelectivity;
extern bool EnableBtreeOrderByWithFilters;
extern bool EnableCompositeRangeSelectivity;
extern bool EnableNativePlannerIndexOnlyScan;
extern bool EnableShardedQualPlannerOptimization;
extern bool UseIndexHintsV2;
extern bool ForceUseIndexHintsV2;

/* --------------------------------------------------------- */
/* Forward declaration */
/* --------------------------------------------------------- */

static Expr * HandleSupportRequestCondition(SupportRequestIndexCondition *req);
static Expr * EvaluateIndexForIndexOnlyScan(SupportRequestIndexCondition *req);
static void AddPrimaryKeyIndexOnlyScanPaths(PlannerInfo *root, RelOptInfo *rel,
											List **paths, List **partialPaths);
static Expr * TryRewriteObjectIndexRestrictionInfoFuncExpr(FuncExpr *funcExpr);
static Path * ReplaceFunctionOperatorsInPlanPath(PlannerInfo *root, RelOptInfo *rel,
												 Path *path, PlanParentType parentType,
												 ReplaceExtensionFunctionContext *context);
static void ReplaceExtensionFunctionOperatorsInPartialPath(Path *path);
static Expr * ProcessRestrictionInfoAndRewriteFuncExpr(Expr *clause,
													   ReplaceExtensionFunctionContext *
													   context, bool trimClauses);

static void ExtractAndSetSearchParamterFromWrapFunction(IndexPath *indexPath,
														ReplaceExtensionFunctionContext *
														context);
static Path * OptimizeBitmapQualsForBitmapAnd(BitmapAndPath *path,
											  ReplaceExtensionFunctionContext *context);
static IndexPath * OptimizeIndexPathForFilters(IndexPath *indexPath,
											   ReplaceExtensionFunctionContext *context);
static void UpdatePrimaryKeyLookupEstimates(PlannerInfo *root, IndexPath *indexPath,
											bool hasRuntimeFilters);
static Expr * OpExprForAggregationStageSupportFunction(Node *supportRequest);
static const char * GetJoinFilterArgCollation(Node *matchArg);
static Path * FindIndexPathForQueryOperator(RelOptInfo *rel, List *pathList,
											ReplaceExtensionFunctionContext *context,
											MatchIndexPath matchIndexPath,
											void *matchContext);
static bool IsMatchingPathForQueryOperator(RelOptInfo *rel, Path *path,
										   ReplaceExtensionFunctionContext *context,
										   MatchIndexPath matchIndexPath,
										   void *matchContext);
static RestrictInfo * MarkReducedCorrelatedIndexQualPlanned(RestrictInfo *indexQual);
static bool HasMultipleRangeConditionsForOrderedIndexPath(IndexPath *indexPath);
static RestrictInfo * GetNativeStatsRangeQual(RestrictInfo *rinfo);
static bool PruneReducedCorrelatedIndexQuals(IndexPath *indexPath, bytea *indexOptions,
											 uint32_t multiKeyPathBitMask);
static Expr * ProcessFullScanForOrderBy(SupportRequestIndexCondition *req, List *args);
static Expr * ProcessDistinctExistsForIndex(SupportRequestIndexCondition *req,
											List *args);
static Expr * CreateKnownFullScanExpr(Datum queryValue, Expr *documentExpr, int
									  sortDirection);
static OpExpr * CreateExistsTrueOpExpr(Expr *documentExpr, const char *sourcePath,
									   uint32_t sourcePathLength);
static List * GetSortDetails(PlannerInfo *root, Index rti,
							 bool *hasGroupby, bool *isOrderById, bool *hasDistinct);
static bool IsQueryCollationCompatibleWithIndex(const char *queryCollation,
												bytea *indexOptions);
static bool IsValidIndexPathForIdOrderBy(IndexPath *indexPath, List *sortDetails);
static bool IsNativePlannerIndexOnlyScanSchemaSupported(void);

static Expr * HandleSupportRequestForBtreeObjectIdCondition(
	SupportRequestIndexCondition *req);
static Expr * HandleSupportRequestForRegularObjectIdCondition(
	SupportRequestIndexCondition *req);

/*-------------------------------*/
/* Force index support functions */
/*-------------------------------*/
static List * UpdateIndexListForGeonear(List *existingIndex,
										ReplaceExtensionFunctionContext *context);
static bool MatchIndexPathForGeonear(IndexPath *path, void *matchContext);
static bool TryUseAlternateIndexGeonear(PlannerInfo *root, RelOptInfo *rel,
										ReplaceExtensionFunctionContext *context,
										MatchIndexPath matchIndexPath);
static List * UpdateIndexListForText(List *existingIndex,
									 ReplaceExtensionFunctionContext *context);
static List * UpdateIndexListForVector(List *existingIndex,
									   ReplaceExtensionFunctionContext *context);
static bool MatchIndexPathForText(IndexPath *path, void *matchContext);
static bool MatchIndexPathForVector(IndexPath *path, void *matchContext);
static bool PushTextQueryToRuntime(PlannerInfo *root, RelOptInfo *rel,
								   ReplaceExtensionFunctionContext *context,
								   MatchIndexPath matchIndexPath);
static void ThrowNoTextIndexFound(void);
static void ThrowNoVectorIndexFound(void);

static bool MatchIndexPathEquals(IndexPath *path, void *matchContext);
static bool EnableGeoNearForceIndexPushdown(PlannerInfo *root,
											ReplaceExtensionFunctionContext *context);
static bool DefaultTrueForceIndexPushdown(PlannerInfo *root,
										  ReplaceExtensionFunctionContext *context);
static bool DefaultFalseForceIndexPushdown(PlannerInfo *root,
										   ReplaceExtensionFunctionContext *context);
static Expr * ProcessElemMatchOperator(bytea *options, Datum queryValue, const
									   MongoIndexOperatorInfo *operator, List *args);

static List * UpdateIndexListForIndexHint(List *existingIndex,
										  ReplaceExtensionFunctionContext *context);
static bool MatchIndexPathForIndexHint(IndexPath *path, void *matchContext);
static bool TryUseAlternateIndexForIndexHint(PlannerInfo *root, RelOptInfo *rel,
											 ReplaceExtensionFunctionContext *context,
											 MatchIndexPath matchIndexPath);
static void ThrowIndexHintUnableToFindIndex(void);

static List * UpdateIndexListForPrimaryKeyLookup(List *existingIndex,
												 ReplaceExtensionFunctionContext *context);
static bool MatchIndexPathForPrimaryKeyLookup(IndexPath *path, void *matchContext);
static bool TryUseAlternateIndexForPrimaryKeyLookup(PlannerInfo *root, RelOptInfo *rel,
													ReplaceExtensionFunctionContext *
													context,
													MatchIndexPath matchIndexPath);
static void PrimaryKeyLookupUnableToFindIndex(void);
static bool IndexClauseIsValidForIndexOnlyScan(const IndexClause *clause,
											   bytea *indexOptions,
											   const IndexOnlyScanMultiKeyState *
											   multiKeyState);
static OpExpr * CreateMergeSortInPrefixMarkerOpExpr(Expr *documentExpr);
static List * RemoveMergeSortInPrefixMarkerClauses(List *indexClauses,
												   bool *removedMarker);
static List * RemoveReplacedMergeSortInPrefixMarkedPaths(List *pathsList,
														 List *pathsToRemove);
static int ProcessSingleCompositeFilter(Node *predQual, bytea *opClassOptions,
										bool equalityPrefixes[INDEX_MAX_KEYS],
										bool nonEqualityPrefixes[INDEX_MAX_KEYS],
										int32_t *indexStrategy);
static bool PopulateQueryPathAndValueFromOpExpr(OpExpr *opExpr,
												const char **queryPathString,
												bson_value_t *queryValue);

static List * UpdateIndexListForExtendedIndex(List *existingIndex,
											  ReplaceExtensionFunctionContext *context);
static bool MatchIndexPathForExtendedIndex(IndexPath *path, void *matchContext);
static bool TryUseAlternateIndexForExtendedIndex(PlannerInfo *root, RelOptInfo *rel,
												 ReplaceExtensionFunctionContext *context,
												 MatchIndexPath matchIndexPath);
static void ThrowNoExtendedIndexFound(void);
static bool EnableExtendedIndexForceIndexPushdown(PlannerInfo *root,
												  ReplaceExtensionFunctionContext *context);
static Expr * HandleSupportRequestIndexConditionForShardKeyQual(
	SupportRequestIndexCondition *req);

static const ForceIndexSupportFuncs ForceIndexOperatorSupport[] =
{
	[ForceIndexOpType_None] = {
		.operator = ForceIndexOpType_None,
		.updateIndexes = NULL,
		.matchIndexPath = &MatchIndexPathEquals,
		.alternatePath = NULL,
		.noIndexHandler = NULL,
		.enableForceIndexPushdown = &DefaultFalseForceIndexPushdown
	},
	[ForceIndexOpType_Text] = {
		.operator = ForceIndexOpType_Text,
		.updateIndexes = &UpdateIndexListForText,
		.matchIndexPath = &MatchIndexPathForText,
		.noIndexHandler = &ThrowNoTextIndexFound,
		.alternatePath = &PushTextQueryToRuntime,
		.enableForceIndexPushdown = &DefaultTrueForceIndexPushdown
	},
	[ForceIndexOpType_GeoNear] = {
		.operator = ForceIndexOpType_GeoNear,
		.updateIndexes = &UpdateIndexListForGeonear,
		.matchIndexPath = &MatchIndexPathForGeonear,
		.alternatePath = &TryUseAlternateIndexGeonear,
		.noIndexHandler = &ThrowGeoNearUnableToFindIndex,
		.enableForceIndexPushdown = &EnableGeoNearForceIndexPushdown
	},
	[ForceIndexOpType_VectorSearch] = {
		.operator = ForceIndexOpType_VectorSearch,
		.updateIndexes = &UpdateIndexListForVector,
		.matchIndexPath = &MatchIndexPathForVector,
		.noIndexHandler = &ThrowNoVectorIndexFound,
		.enableForceIndexPushdown = &DefaultTrueForceIndexPushdown
	},
	[ForceIndexOpType_IndexHint] = {
		.operator = ForceIndexOpType_IndexHint,
		.updateIndexes = &UpdateIndexListForIndexHint,
		.matchIndexPath = &MatchIndexPathForIndexHint,
		.alternatePath = &TryUseAlternateIndexForIndexHint,
		.noIndexHandler = &ThrowIndexHintUnableToFindIndex,
		.enableForceIndexPushdown = &DefaultTrueForceIndexPushdown
	},
	[ForceIndexOpType_PrimaryKeyLookup] = {
		.operator = ForceIndexOpType_PrimaryKeyLookup,
		.updateIndexes = &UpdateIndexListForPrimaryKeyLookup,
		.matchIndexPath = &MatchIndexPathForPrimaryKeyLookup,
		.alternatePath = &TryUseAlternateIndexForPrimaryKeyLookup,
		.noIndexHandler = &PrimaryKeyLookupUnableToFindIndex,
		.enableForceIndexPushdown = &DefaultTrueForceIndexPushdown
	},
	[ForceIndexOpType_ExtendedIndex] = {
		.operator = ForceIndexOpType_ExtendedIndex,
		.updateIndexes = &UpdateIndexListForExtendedIndex,
		.matchIndexPath = &MatchIndexPathForExtendedIndex,
		.alternatePath = &TryUseAlternateIndexForExtendedIndex,
		.noIndexHandler = &ThrowNoExtendedIndexFound,
		.enableForceIndexPushdown = &EnableExtendedIndexForceIndexPushdown
	}
};

extern bool EnableVectorForceIndexPushdown;
extern bool EnableGeonearForceIndexPushdown;
extern bool ForceIndexOnlyScanIfAvailable;
extern int MaxMergeSortInValues;
extern bool EnablePrimaryKeyCursorScan;

/*
 * Field path written into the internal $in-prefix merge-sort marker range qual
 * ({ "<path>": { "mergeSortInPrefix": true } }). The marker is identified by
 * MergeSortInPrefixMarkerKey in its value document (see
 * IsMergeSortInPrefixMarkerExpr), not by this path, so the path is a
 * non-load-bearing placeholder and need not be reserved/collision-proof.
 */
static const char *MergeSortInPrefixMarkerPath = "mergeSort";

/*
 * Discriminator key carried in the marker's range value document. Recognized by
 * InitializeQueryDollarRange in src/aggregation/bson_query_common.c.
 */
static const char *MergeSortInPrefixMarkerKey = "mergeSortInPrefix";

inline static IndexOptInfo *
GetPrimaryKeyIndexOptInfo(RelOptInfo *rel)
{
	ListCell *index;
	foreach(index, rel->indexlist)
	{
		IndexOptInfo *indexInfo = lfirst(index);
		if (IsBtreePrimaryKeyIndex(indexInfo))
		{
			return indexInfo;
		}
	}

	return NULL;
}


/* --------------------------------------------------------- */
/* Top level exports */
/* --------------------------------------------------------- */
PG_FUNCTION_INFO_V1(dollar_support);
PG_FUNCTION_INFO_V1(dollar_support_object_id);
PG_FUNCTION_INFO_V1(bson_dollar_lookup_filter_support);
PG_FUNCTION_INFO_V1(bson_dollar_merge_filter_support);
PG_FUNCTION_INFO_V1(bson_indexopt_scan_support);
PG_FUNCTION_INFO_V1(shard_key_qual_support);


bool
IsNativePlannerIndexOnlyScanEnabled(void)
{
	return EnableNativePlannerIndexOnlyScan &&
		   IsNativePlannerIndexOnlyScanSchemaSupported() &&
		   OidIsValid(BsonIndexOptScanFunctionOid());
}


/*
 * Cost the marker at zero with selectivity 1. Its derived indexquals retain
 * the same RestrictInfo on B-tree and composite paths to avoid a redundant
 * BitmapAnd. Prune synthetic IS NOT NULL/fullScan quals in set_rel_pathlist_hook.
 */
Datum
shard_key_qual_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;
		req->selectivity = 1.0;
		PG_RETURN_POINTER(req);
	}
	else if (IsA(supportRequest, SupportRequestCost))
	{
		SupportRequestCost *req = (SupportRequestCost *) supportRequest;
		req->startup = 0;
		req->per_tuple = 0;
		PG_RETURN_POINTER(req);
	}
	else if (IsA(supportRequest, SupportRequestIndexCondition))
	{
		SupportRequestIndexCondition *req =
			(SupportRequestIndexCondition *) supportRequest;
		req->lossy = false;
		Expr *indexCondition = HandleSupportRequestIndexConditionForShardKeyQual(req);
		if (indexCondition != NULL)
		{
			PG_RETURN_POINTER(list_make1(indexCondition));
		}
	}

	PG_RETURN_POINTER(NULL);
}


Datum
bson_indexopt_scan_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	Pointer responsePointer = NULL;
	if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;
		req->selectivity = 1.0;
		responsePointer = (Pointer) req;
	}
	else if (IsA(supportRequest, SupportRequestCost))
	{
		SupportRequestCost *req = (SupportRequestCost *) supportRequest;
		req->startup = 0;
		req->per_tuple = 1e-19;
		responsePointer = (Pointer) req;
	}
	else if (IsA(supportRequest, SupportRequestIndexCondition))
	{
		SupportRequestIndexCondition *req =
			(SupportRequestIndexCondition *) supportRequest;
		if (IsNativePlannerIndexOnlyScanEnabled() &&
			req->index->opfamily != NULL &&
			IsCompositeOpFamilyOid(req->index->relam, req->index->opfamily[0]))
		{
			Expr *indexCondition = EvaluateIndexForIndexOnlyScan(req);
			if (indexCondition != NULL)
			{
				req->lossy = false;
				responsePointer = (Pointer) list_make1(indexCondition);
			}
		}
	}

	PG_RETURN_POINTER(responsePointer);
}


/*
 * Handles the Support functions for the dollar logical operators.
 * Currently, this only supports the 'SupportRequestIndexCondition'
 * This basically takes a FuncExpr input that has a bson_dollar_<op>
 * and *iff* the index pointed to by the index matches the function,
 * returns the equivalent OpExpr for that function.
 * This means that this hook allows us to match each Qual directly against
 * an index (and each index column) independently, and push down each qual
 * directly against an index column custom matching against the index.
 * For more details see: https://www.postgresql.org/docs/current/xfunc-optimization.html
 * See also: https://github.com/postgres/postgres/blob/677a1dc0ca0f33220ba1ea8067181a72b4aff536/src/backend/optimizer/path/indxpath.c#L2329
 */
Datum
dollar_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	Pointer responsePointer = NULL;
	if (IsA(supportRequest, SupportRequestIndexCondition))
	{
		/* Try to convert operator/function call to index conditions */
		SupportRequestIndexCondition *req =
			(SupportRequestIndexCondition *) supportRequest;

		/* if we matched the condition to the index, then this function is not lossy -
		 * The operator is a perfect match for the function.
		 */
		req->lossy = false;

		Expr *finalNode = HandleSupportRequestCondition(req);
		if (finalNode != NULL)
		{
			if (IsA(finalNode, BoolExpr))
			{
				BoolExpr *boolExpr = (BoolExpr *) finalNode;
				responsePointer = (Pointer) boolExpr->args;
			}
			else
			{
				responsePointer = (Pointer) list_make1(finalNode);
			}
		}
	}
	else if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;

		bool enablePlannerCostSelectivity = EnablePlannerCostSelectivity(req->root,
																		 req->args);
		if (req->funcid == BsonFullScanFunctionOid())
		{
			if (EnableFullScanCostAndSelectivity && enablePlannerCostSelectivity)
			{
				req->selectivity = 1.0;
				responsePointer = (Pointer) req;
			}
		}
		else if (enablePlannerCostSelectivity)
		{
			const MongoIndexOperatorInfo *indexOperator =
				GetMongoIndexOperatorInfoByPostgresFuncId(req->funcid);
			if (indexOperator != NULL && indexOperator->indexStrategy !=
				BSON_INDEX_STRATEGY_INVALID)
			{
				MemoryContext selectivityContext = AllocSetContextCreate(
					CurrentMemoryContext,
					"SelectivityContext",
					ALLOCSET_DEFAULT_SIZES);

				/* See plancat.c function_selectivity */
				const double defaultFuncExprSelectivity = 0.3333333;
				Oid selectivityOpExpr = GetMongoQueryOperatorOid(indexOperator);
				double selectivity = GetDollarOperatorSelectivity(
					req->root, selectivityOpExpr, req->args, req->inputcollid,
					req->varRelid, defaultFuncExprSelectivity,
					selectivityContext);
				req->selectivity = selectivity;
				responsePointer = (Pointer) req;
				MemoryContextDelete(selectivityContext);
			}
		}
		else if (req->funcid == BsonRangeMatchFunctionId())
		{
			/* For fullScan for orderby, we want to ensure we mark the
			 * selectivity as 1.0 to ensure that we say that it will select
			 * all rows for planner estimation.
			 */
			if (IsBsonRangeArgsForFullScan(req->args))
			{
				req->selectivity = 1.0;
				responsePointer = (Pointer) req;
			}
		}
	}
	else if (IsA(supportRequest, SupportRequestCost))
	{
		/* Since a fullscan qpqual is ripped out by the planner,
		 * we simply say here that its cost is super low.
		 */
		SupportRequestCost *req = (SupportRequestCost *) supportRequest;
		if (req->funcid == BsonRangeMatchFunctionId() && req->node != NULL &&
			IsA(req->node, FuncExpr))
		{
			FuncExpr *func = (FuncExpr *) req->node;
			if (IsBsonRangeArgsForFullScanOrElemMatch(func->args))
			{
				req->per_tuple = 1e-9;
				req->startup = 0;
				responsePointer = (Pointer) req;
			}
		}
		else if (EnableFullScanCostAndSelectivity &&
				 req->funcid == BsonFullScanFunctionOid() &&
				 req->node != NULL && IsA(req->node, FuncExpr) &&
				 EnablePlannerCostSelectivity(req->root,
											  ((FuncExpr *) req->node)->args))
		{
			req->per_tuple = 1e-9;
			req->startup = 0;
			responsePointer = (Pointer) req;
		}
	}

	PG_RETURN_POINTER(responsePointer);
}


Datum
dollar_support_object_id(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	Pointer responsePointer = NULL;
	if (IsA(supportRequest, SupportRequestIndexCondition))
	{
		/* Try to convert operator/function call to index conditions */
		SupportRequestIndexCondition *req =
			(SupportRequestIndexCondition *) supportRequest;

		/* if we matched the condition to the index, then this function is not lossy -
		 * The operator is a perfect match for the function.
		 */
		req->lossy = false;

		Expr *finalNode = NULL;
		if (req->index->relam == BTREE_AM_OID)
		{
			finalNode = HandleSupportRequestForBtreeObjectIdCondition(req);
		}
		else if (IsBsonRegularIndexAm(req->index->relam))
		{
			finalNode = HandleSupportRequestForRegularObjectIdCondition(req);
		}

		if (finalNode != NULL)
		{
			if (IsA(finalNode, BoolExpr))
			{
				BoolExpr *boolExpr = (BoolExpr *) finalNode;
				responsePointer = (Pointer) boolExpr->args;
			}
			else if (IsA(finalNode, List))
			{
				responsePointer = (Pointer) finalNode;
			}
			else
			{
				responsePointer = (Pointer) list_make1(finalNode);
			}
		}
	}
	else if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;

		if (!req->is_join)
		{
			if (!IsClusterVersionAtleast(DocDB_V0, 112, 1))
			{
				PG_RETURN_POINTER(responsePointer);
			}

			req->selectivity = GetObjectIdOperatorSelectivity(req->root,
															  req->funcid,
															  lsecond(req->args),
															  lthird(req->args),
															  req->varRelid,
															  req->inputcollid);
			responsePointer = (Pointer) req;
		}
	}

	PG_RETURN_POINTER(responsePointer);
}


/*
 * Support function for index pushdown for $lookup join
 * filters. This is needed and can't use the regular index filters
 * since those use a Const value and require Const values to push down
 * to extract the index paths. So we use a 3rd argument which provides
 * the index path and use that to push down to the appropriate index.
 */
Datum
bson_dollar_lookup_filter_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);

	if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;

		/*
		 * Default to a low selectivity for the lookup filter so that index
		 * estimates stay reasonable when the join shape is not recognized.
		 */
		double selectivity = LowSelectivity;
		if (req->funcid == BsonDollarLookupJoinFilterFunctionOid() &&
			list_length(req->args) >= 3)
		{
			MemoryContext selectivityContext = AllocSetContextCreate(CurrentMemoryContext,
																	 "SelectivityContext",
																	 ALLOCSET_DEFAULT_SIZES);

			/* Estimate the join from the collected statistics where possible. */
			selectivity = GetCustomStatisticsSelectivityForLookup(req->funcid,
																  req->args,
																  req->sjinfo,
																  req->root,
																  req->jointype,
																  req->varRelid,
																  selectivityContext);
			MemoryContextDelete(selectivityContext);
		}

		req->selectivity = selectivity;
		PG_RETURN_POINTER(req);
	}

	Expr *finalOpExpr = OpExprForAggregationStageSupportFunction(supportRequest);

	if (finalOpExpr)
	{
		PG_RETURN_POINTER(list_make1(finalOpExpr));
	}

	PG_RETURN_POINTER(NULL);
}


/*
 * Support function for index pushdown for $merge join
 * filters. This is needed and can't use the regular index filters
 * since those use a Const value and require Const values to push down
 * to extract the index paths. So we use a 3rd argument which provides
 * the index path and use that to push down to the appropriate index.
 */
Datum
bson_dollar_merge_filter_support(PG_FUNCTION_ARGS)
{
	Node *supportRequest = (Node *) PG_GETARG_POINTER(0);
	Expr *finalOpExpr = OpExprForAggregationStageSupportFunction(supportRequest);

	if (finalOpExpr)
	{
		PG_RETURN_POINTER(list_make1(finalOpExpr));
	}

	PG_RETURN_POINTER(NULL);
}


bool
TryGetRangeParamsForRangeArgs(List *args, DollarRangeParams *params)
{
	if (list_length(args) != 2)
	{
		return false;
	}

	Expr *queryVal = lsecond(args);
	if (!IsA(queryVal, Const))
	{
		/* If the query value is not a constant, we can't push down */
		return false;
	}

	Const *queryConst = (Const *) queryVal;
	if (queryConst->constisnull)
	{
		return false;
	}

	pgbson *queryBson = DatumGetPgBson(queryConst->constvalue);

	pgbsonelement queryElement;
	PgbsonToSinglePgbsonElement(queryBson, &queryElement);

	InitializeQueryDollarRange(&queryElement.bsonValue, params);
	return true;
}


bool
IsBsonRangeArgsForFullScanOrElemMatch(List *args)
{
	DollarRangeParams rangeParams = { 0 };
	if (!TryGetRangeParamsForRangeArgs(args, &rangeParams))
	{
		return false;
	}

	return rangeParams.isElemMatch || rangeParams.isFullScan;
}


bool
IsBsonRangeArgsForFullScan(List *args)
{
	DollarRangeParams rangeParams = { 0 };
	if (!TryGetRangeParamsForRangeArgs(args, &rangeParams))
	{
		return false;
	}

	return rangeParams.isFullScan;
}


/**
 * This function creates an operator expression for support functions used in aggregation stages. These support functions enable the
 * pushdown of operations to the index. Regular support functions cannot be used because they require constants, while some aggregation
 * stages, such as $lookup and $merge, use variable expressions. To handle these cases, we need specialized support functions.
 *
 * Return opExpression for
 * $merge stage we create opExpr for $eq `@=` operator
 * $lookup stage we create opExpr for $in `@*=` operator
 */
static Expr *
OpExprForAggregationStageSupportFunction(Node *supportRequest)
{
	if (!IsA(supportRequest, SupportRequestIndexCondition))
	{
		return NULL;
	}

	SupportRequestIndexCondition *req = (SupportRequestIndexCondition *) supportRequest;

	if (!IsA(req->node, FuncExpr))
	{
		return NULL;
	}

	Oid operatorOid = -1;
	BsonIndexStrategy strategy = BSON_INDEX_STRATEGY_INVALID;
	if (req->funcid == BsonDollarLookupJoinFilterFunctionOid())
	{
		operatorOid = BsonInMatchFunctionId();
		strategy = BSON_INDEX_STRATEGY_DOLLAR_IN;
	}
	else if (req->funcid == BsonDollarMergeJoinFunctionOid())
	{
		operatorOid = BsonEqualMatchIndexFunctionId();
		strategy = BSON_INDEX_STRATEGY_DOLLAR_EQUAL;
	}
	else
	{
		return NULL;
	}

	FuncExpr *funcExpr = (FuncExpr *) req->node;
	if (list_length(funcExpr->args) != 3)
	{
		return NULL;
	}

	/*
	 * TODO_COLLATION: never push a collated join filter to an index, nor any join
	 * filter to a collated index. $lookup embeds collation in its filter spec; $merge
	 * carries none today (HandleMerge rejects it) but its extract filter is inspected
	 * defensively in case that changes.
	 */
	const char *joinFilterCollation =
		GetJoinFilterArgCollation(lsecond(funcExpr->args));
	if (IsCollationPresentOnQueryOrIndex(joinFilterCollation,
										 req->index->opclassoptions[req->indexcol]))
	{
		return NULL;
	}

	Node *thirdNode = lthird(funcExpr->args);
	if (!IsA(thirdNode, Const))
	{
		return NULL;
	}

	/* This is the lookup/merge join function. We can't use regular support functions
	 * since they need Consts and Lookup is an expression. So we use a 3rd arg for
	 * the index path.
	 */
	Const *thirdConst = (Const *) thirdNode;
	text *path = DatumGetTextPP(thirdConst->constvalue);

	StringView pathView = CreateStringViewFromText(path);
	const MongoIndexOperatorInfo *operator = GetMongoIndexOperatorInfoByPostgresFuncId(
		operatorOid);

	bytea *options = req->index->opclassoptions[req->indexcol];
	if (options == NULL)
	{
		return NULL;
	}

	if (!ValidateIndexForQualifierPathForEquality(options, &pathView, strategy))
	{
		return NULL;
	}

	OpExpr *finalExpression = GetOpExprClauseFromIndexOperator(operator,
															   linitial(funcExpr->args),
															   lsecond(funcExpr->args),
															   options);
	return (Expr *) finalExpression;
}


/*
 * Returns the query collation embedded in a join-filter match argument -- the
 * inlined $lookup (bson_dollar_lookup_extract_filter_expression) or $merge
 * (bson_dollar_extract_merge_filter) extract-filter spec -- or NULL when the
 * argument is not a recognized filter expression or carries no collation. ($merge
 * carries no collation today since HandleMerge rejects it; recognized defensively.)
 */
static const char *
GetJoinFilterArgCollation(Node *matchArg)
{
	if (matchArg == NULL || !IsA(matchArg, FuncExpr))
	{
		return NULL;
	}

	FuncExpr *matchFunc = (FuncExpr *) matchArg;
	if (matchFunc->funcid !=
		DocumentDBApiInternalBsonLookupExtractFilterExpressionFunctionOid() &&
		matchFunc->funcid != BsonLookupExtractFilterArrayFunctionOid() &&
		matchFunc->funcid != BsonDollarMergeExtractFilterFunctionOid())
	{
		return NULL;
	}

	if (list_length(matchFunc->args) < 2)
	{
		return NULL;
	}

	Node *specNode = lsecond(matchFunc->args);
	if (!IsA(specNode, Const))
	{
		return NULL;
	}

	Const *specConst = (Const *) specNode;
	if (specConst->constisnull ||
		(specConst->consttype != BsonTypeId() &&
		 specConst->consttype != DocumentDBCoreBsonTypeId()))
	{
		return NULL;
	}

	pgbsonelement element = { 0 };
	return PgbsonToSinglePgbsonElementWithCollation(
		DatumGetPgBson(specConst->constvalue), &element);
}


/* Recognize constant shard-hash = ANY targeting, not ALL or a mixed OR tree. */
static bool
IsScalarArrayOpExprShardKeyEquality(Expr *expr)
{
	if (!IsA(expr, ScalarArrayOpExpr))
	{
		return false;
	}

	ScalarArrayOpExpr *scalarArrayOpExpr = (ScalarArrayOpExpr *) expr;
	Expr *firstArg = linitial(scalarArrayOpExpr->args);
	Expr *secondArg = lsecond(scalarArrayOpExpr->args);

	if (!scalarArrayOpExpr->useOr ||
		scalarArrayOpExpr->opno != BigintEqualOperatorId())
	{
		return false;
	}

	if (!IsA(firstArg, Var) || !IsA(secondArg, Const))
	{
		return false;
	}

	Var *firstArgVar = (Var *) firstArg;
	Const *secondArgConst = (Const *) secondArg;
	if (firstArgVar->varattno == DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER)
	{
		if (secondArgConst->constisnull)
		{
			return false;
		}

		return true;
	}

	return false;
}


/* Checks if the expr is a shard key equality expr and if so returns true and populates the shardKeyValue */
bool
IsOpExprShardKeyEquality(Expr *expr, int64 *shardKeyValue)
{
	if (!IsA(expr, OpExpr))
	{
		return false;
	}

	OpExpr *opExpr = (OpExpr *) expr;
	Expr *firstArg = linitial(opExpr->args);
	Expr *secondArg = lsecond(opExpr->args);

	if (opExpr->opno != BigintEqualOperatorId())
	{
		return false;
	}

	if (!IsA(firstArg, Var) || !IsA(secondArg, Const))
	{
		return false;
	}

	Var *firstArgVar = (Var *) firstArg;
	Const *secondArgConst = (Const *) secondArg;
	if (firstArgVar->varattno == DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER)
	{
		if (shardKeyValue != NULL && !secondArgConst->constisnull)
		{
			*shardKeyValue = DatumGetInt64(secondArgConst->constvalue);
		}

		return true;
	}

	return false;
}


/*
 * Checks if an Expr is the expression
 * WHERE shard_key_value = 'collectionId'
 * and is an unsharded equality operator.
 */
bool
IsOpExprShardKeyForUnshardedCollections(Expr *expr, uint64 collectionId)
{
	int64 extractedShardKeyValue = 0;
	return IsOpExprShardKeyEquality(expr, &extractedShardKeyValue) &&
		   extractedShardKeyValue == (int64) collectionId;
}


/*
 * This is used to ensure that incompatible force index operations are not used together in the same query.
 */
inline static void
ThrowIfIncompatibleForceIndexOp(ForceIndexOpType currentType, ForceIndexOpType newType)
{
	/* No conflict if no force-index op is active yet */
	if (currentType == ForceIndexOpType_None)
	{
		return;
	}

	/*
	 * Identify the incompatible operator for index hint
	 */
	if (currentType == ForceIndexOpType_IndexHint ||
		newType == ForceIndexOpType_IndexHint)
	{
		ForceIndexOpType opType =
			(currentType == ForceIndexOpType_IndexHint) ? newType : currentType;

		if (opType == ForceIndexOpType_Text)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("$text queries cannot specify hint")));
		}
		else if (opType == ForceIndexOpType_VectorSearch)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("Vector search queries cannot specify hint")));
		}
		else if (opType == ForceIndexOpType_GeoNear)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("GeoNear queries cannot specify hint")));
		}
		else if (EnableExtendedIndexes && opType == ForceIndexOpType_ExtendedIndex)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("Extended index queries cannot specify hint")));
		}
	}

	/*
	 * Identify the incompatible operator for extended index
	 */
	if (EnableExtendedIndexes &&
		(currentType == ForceIndexOpType_ExtendedIndex ||
		 newType == ForceIndexOpType_ExtendedIndex))
	{
		ForceIndexOpType opType =
			(currentType == ForceIndexOpType_ExtendedIndex) ? newType : currentType;

		if (opType == ForceIndexOpType_Text)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg(
								"$text is not allowed in combination with extended index queries")));
		}
		else if (opType == ForceIndexOpType_VectorSearch)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg(
								"Vector search is not allowed in combination with extended index queries")));
		}
		else if (opType == ForceIndexOpType_GeoNear)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg(
								"$geoNear is not allowed in combination with extended index queries")));
		}
	}
}


static void
CheckNullTestForGeoSpatialForcePushdown(ReplaceExtensionFunctionContext *context,
										NullTest *nullTest)
{
	if (context->forceIndexQueryOpData.type != ForceIndexOpType_GeoNear &&
		nullTest->nulltesttype == IS_NOT_NULL &&
		IsA(nullTest->arg, FuncExpr))
	{
		Oid functionOid = ((FuncExpr *) nullTest->arg)->funcid;
		if (functionOid == BsonValidateGeographyFunctionId() ||
			functionOid == BsonValidateGeometryFunctionId())
		{
			/*
			 * The query contains a geospatial operator, now assume that it is a potential
			 * geonear query as well, because today for few instances we can't uniquely identify
			 * if the query is a geonear query.
			 *
			 * e.g. Sharded collections cases where ORDER BY is not pushed to the shards so we only
			 * get the PFE of geospatial operators.
			 */
			ThrowIfIncompatibleForceIndexOp(
				context->forceIndexQueryOpData.type, ForceIndexOpType_GeoNear);
			context->forceIndexQueryOpData.type = ForceIndexOpType_GeoNear;
		}
	}
}


/*
 * Walks an specific restriction expr and collections the necessary information from it
 * and stores the relevant information in the ReplaceExtensionFunctionContext. This may be
 * information about streaming cursors, geospatial indexes, and other index-related metadata.
 * Note that currentRestrictInfo can be NULL if there's an OR/AND and this is recursing.
 */
static void
CheckRestrictionPathNodeForIndexOperation(Expr *currentExpr,
										  ReplaceExtensionFunctionContext *context,
										  PrimaryKeyLookupContext *primaryKeyContext,
										  RestrictInfo *currentRestrictInfo)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();
	if (IsA(currentExpr, FuncExpr))
	{
		FuncExpr *funcExpr = (FuncExpr *) currentExpr;
		if (funcExpr->funcid == BsonIndexHintFunctionOid())
		{
			Node *secondNode = lsecond(funcExpr->args);
			if (!IsA(secondNode, Const))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg("Index hint must be a constant value")));
			}

			Node *keyDocumentNode = lthird(funcExpr->args);
			if (!IsA(keyDocumentNode, Const))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg("Index key document must be a constant value")));
			}

			Node *sparseNode = lfourth(funcExpr->args);
			if (!IsA(sparseNode, Const))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg("Index sparse must be a constant value")));
			}

			ThrowIfIncompatibleForceIndexOp(
				context->forceIndexQueryOpData.type, ForceIndexOpType_IndexHint);
			Const *secondConst = (Const *) secondNode;
			IndexHintMatchContext *hintContext = palloc0(
				sizeof(IndexHintMatchContext));
			hintContext->documentExpr = linitial(funcExpr->args);
			hintContext->documentDBIndexName = TextDatumGetCString(
				secondConst->constvalue);
			hintContext->isSparse = DatumGetBool(((Const *) sparseNode)->constvalue);

			if (UseIndexHintsV2 || ForceUseIndexHintsV2)
			{
				pgbson *optionsDocument = DatumGetPgBson(
					((Const *) keyDocumentNode)->constvalue);
				bson_iter_t iter;
				if (PgbsonInitIteratorAtPath(optionsDocument, "$indexId", &iter) &&
					BSON_ITER_HOLDS_INT64(&iter))
				{
					int64_t indexId = bson_iter_int64(&iter);
					if (indexId > 0 && indexId <= PG_INT32_MAX)
					{
						hintContext->indexId = indexId;
					}
				}
			}

			context->forceIndexQueryOpData.type = ForceIndexOpType_IndexHint;
			context->forceIndexQueryOpData.path = NULL;
			context->forceIndexQueryOpData.opExtraState = hintContext;
		}
		else if (IsClusterVersionAtleast(DocDB_V1, 4, 0) &&
				 funcExpr->funcid == ShardKeyQualFunctionOid())
		{
			context->hasShardKeyQueryPlanQual = true;
		}
		else if (funcExpr->funcid == ApiBsonSearchParamFunctionId())
		{
			/* Just validate indexHint is incompatible with vector search but don't set
			 * the forceIndexQueryOpData.type to vector search yet to keep compatibility.
			 */
			context->hasVectorSearchQuery = true;
			ThrowIfIncompatibleForceIndexOp(
				context->forceIndexQueryOpData.type, ForceIndexOpType_VectorSearch);
		}
		else if (funcExpr->funcid == ApiCursorStateFunctionId())
		{
			context->hasStreamingContinuationScan = true;
		}
		else if (IsClusterVersionAtleast(DocDB_V0, 112, 1) &&
				 funcExpr->funcid == ApiCursorTrackerFunctionId())
		{
			context->hasDynamicStreamingContinuationScan = true;
		}
		else if (funcExpr->funcid == BsonRangeMatchFunctionId() &&
				 IsBsonRangeArgsForReservoirSample(funcExpr->args))
		{
			context->reservoirSampleExpr = funcExpr;
		}
		else if (primaryKeyContext != NULL &&
				 context->primaryKeyLookupPath == NULL &&
				 IsClusterVersionAtleast(DocDB_V0, 112, 1) &&
				 (funcExpr->funcid == BsonEqualMatchObjectIdRuntimeFunctionId() ||
				  funcExpr->funcid == BsonInObjectIdMatchFunctionId()))
		{
			/* No btree PK path was generated by the support function —
			 * synthesize the OpExpr that the point read machinery expects. */
			pgbsonelement queryElement;
			Var *objectIdVar, *documentVar;
			Datum queryValue;
			bool allowCollation = false;
			if (ExtractExprsForObjectIdFunction(funcExpr, &queryElement,
												&objectIdVar, &documentVar,
												&queryValue,
												allowCollation))
			{
				BsonIndexStrategy strategy =
					(funcExpr->funcid == BsonEqualMatchObjectIdRuntimeFunctionId())
					? BSON_INDEX_STRATEGY_DOLLAR_EQUAL
					: BSON_INDEX_STRATEGY_DOLLAR_IN;

				Expr *firstBound = NULL;
				Expr *secondBound = NULL;
				if (GetBtreeIndexBoundQuals(strategy,
											&queryElement.bsonValue,
											objectIdVar->varno,
											&firstBound, &secondBound))
				{
					RestrictInfo *syntheticRinfo = copyObject(currentRestrictInfo);
					syntheticRinfo->clause = firstBound;

					primaryKeyContext->objectId.restrictInfo = syntheticRinfo;
					primaryKeyContext->objectId.isPrimaryKeyEquality =
						(strategy == BSON_INDEX_STRATEGY_DOLLAR_EQUAL);

					/* Only populate equalityBsonValue for $eq so the
					 * downstream filter-trimming logic can distinguish
					 * $eq (uses runtimeEqualityRestrictionData) from
					 * $in (uses runtimeDollarInRestrictionData). */
					if (strategy == BSON_INDEX_STRATEGY_DOLLAR_EQUAL)
					{
						primaryKeyContext->objectId.equalityBsonValue =
							queryElement.bsonValue;
					}

					/* For $in, also track the runtime restriction so it can
					 * be removed from baserestrictinfo after the point read
					 * path is forced (avoids double evaluation). */
					if (strategy == BSON_INDEX_STRATEGY_DOLLAR_IN)
					{
						RuntimePrimaryKeyRestrictionData *runtimeDollarIn =
							palloc0(sizeof(RuntimePrimaryKeyRestrictionData));
						runtimeDollarIn->value = queryElement.bsonValue;
						runtimeDollarIn->restrictInfo = currentRestrictInfo;

						primaryKeyContext->runtimeDollarInRestrictionData =
							lappend(primaryKeyContext->runtimeDollarInRestrictionData,
									runtimeDollarIn);
					}
				}
			}
		}
		else
		{
			const MongoQueryOperator *operator =
				GetMongoQueryOperatorByQueryOperatorType(QUERY_OPERATOR_TEXT,
														 MongoQueryOperatorInputType_Bson);
			if (operator->postgresRuntimeFunctionOidLookup() == funcExpr->funcid)
			{
				ThrowIfIncompatibleForceIndexOp(
					context->forceIndexQueryOpData.type, ForceIndexOpType_Text);
				context->forceIndexQueryOpData.type = ForceIndexOpType_Text;
			}
			else if (primaryKeyContext != NULL && funcExpr->funcid ==
					 BsonInMatchFunctionId())
			{
				Expr *firstArg = linitial(funcExpr->args);
				Expr *secondArg = lsecond(funcExpr->args);
				if (IsA(firstArg, Var) && IsA(secondArg, Const))
				{
					Var *var = (Var *) firstArg;
					Const *rightConst = (Const *) secondArg;
					if (var->varattno == DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER &&
						var->varno == (int) context->inputData.rteIndex)
					{
						pgbsonelement queryElement;
						if (TryGetSinglePgbsonElementFromPgbson(
								DatumGetPgBsonPacked(rightConst->constvalue),
								&queryElement) &&
							queryElement.pathLength == 3 && strcmp(queryElement.path,
																   "_id") == 0)
						{
							RuntimePrimaryKeyRestrictionData *runtimeDollarIn =
								palloc0(sizeof(RuntimePrimaryKeyRestrictionData));
							runtimeDollarIn->value = queryElement.bsonValue;
							runtimeDollarIn->restrictInfo = currentRestrictInfo;

							primaryKeyContext->runtimeDollarInRestrictionData =
								lappend(primaryKeyContext->runtimeDollarInRestrictionData,
										runtimeDollarIn);
						}
					}
				}
			}
			else if (EnableExtendedIndexes)
			{
				/* otherwise check if this function matches an extended index AM */
				QueryExtendedIndexContext *indexAmContext =
					MatchRestrictionPathExprByExtendedIndex((Expr *) funcExpr, context);
				if (indexAmContext != NULL)
				{
					ThrowIfIncompatibleForceIndexOp(
						context->forceIndexQueryOpData.type,
						ForceIndexOpType_ExtendedIndex);

					/* Check if a different extended AM already claimed this context */
					if (context->forceIndexQueryOpData.type ==
						ForceIndexOpType_ExtendedIndex &&
						context->forceIndexQueryOpData.opExtraState != NULL)
					{
						QueryExtendedIndexContext *existingContext =
							(QueryExtendedIndexContext *) context->forceIndexQueryOpData.
							opExtraState;
						if (existingContext->indexAmEntry != indexAmContext->indexAmEntry)
						{
							ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
											errmsg(
												"Conflicting extended index: '%s' and '%s'",
												existingContext->indexAmEntry->am_name,
												indexAmContext->indexAmEntry->am_name)));
						}
					}

					context->forceIndexQueryOpData.type = ForceIndexOpType_ExtendedIndex;
					context->forceIndexQueryOpData.opExtraState = indexAmContext;
				}
			}
		}
	}
	else if (primaryKeyContext != NULL && currentRestrictInfo != NULL && IsA(currentExpr,
																			 OpExpr))
	{
		OpExpr *opExpr = (OpExpr *) currentExpr;
		if (opExpr->opno == BigintEqualOperatorId())
		{
			Expr *firstArg = linitial(opExpr->args);
			if (IsA(firstArg, Var))
			{
				Var *var = (Var *) firstArg;
				if (var->varattno ==
					DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER &&
					var->varno == (int) context->inputData.rteIndex)
				{
					primaryKeyContext->shardKeyQualExpr = currentRestrictInfo;
					context->plannerOrderByData.shardKeyEqualityExpr =
						currentRestrictInfo;
					context->plannerOrderByData.isShardKeyEqualityOnUnsharded =
						IsOpExprShardKeyForUnshardedCollections(currentExpr,
																context->inputData.
																collectionId);
				}
			}
		}
		else if (opExpr->opno == BsonEqualOperatorId())
		{
			Expr *firstArg = linitial(opExpr->args);
			Expr *secondArg = lsecond(opExpr->args);
			if (IsA(firstArg, Var) && IsA(secondArg, Const))
			{
				Var *var = (Var *) firstArg;
				Const *rightConst = (Const *) secondArg;
				if (var->varattno == DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER &&
					var->varno == (int) context->inputData.rteIndex)
				{
					pgbsonelement queryElement;
					primaryKeyContext->objectId.restrictInfo = currentRestrictInfo;
					primaryKeyContext->objectId.isPrimaryKeyEquality = true;
					if (TryGetSinglePgbsonElementFromPgbson(
							DatumGetPgBsonPacked(rightConst->constvalue), &queryElement))
					{
						primaryKeyContext->objectId.equalityBsonValue =
							queryElement.bsonValue;
					}
				}
			}
		}
		else if (opExpr->opno == BsonEqualMatchRuntimeOperatorId())
		{
			Expr *firstArg = linitial(opExpr->args);
			Expr *secondArg = lsecond(opExpr->args);
			if (IsA(firstArg, Var) && IsA(secondArg, Const))
			{
				Var *var = (Var *) firstArg;
				Const *rightConst = (Const *) secondArg;
				if (var->varattno == DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER &&
					var->varno == (int) context->inputData.rteIndex)
				{
					pgbsonelement queryElement;
					if (TryGetSinglePgbsonElementFromPgbson(
							DatumGetPgBsonPacked(rightConst->constvalue),
							&queryElement) &&
						queryElement.pathLength == 3 && strcmp(queryElement.path,
															   "_id") == 0)
					{
						RuntimePrimaryKeyRestrictionData *equalityRestrictionData =
							palloc0(sizeof(RuntimePrimaryKeyRestrictionData));
						equalityRestrictionData->value = queryElement.bsonValue;
						equalityRestrictionData->restrictInfo = currentRestrictInfo;
						primaryKeyContext->runtimeEqualityRestrictionData =
							lappend(primaryKeyContext->runtimeEqualityRestrictionData,
									equalityRestrictionData);
					}
				}
			}
		}
		else if (EnableExtendedIndexes)
		{
			/* otherwise check if this operator matches an extended index AM */
			QueryExtendedIndexContext *indexAmContext =
				MatchRestrictionPathExprByExtendedIndex((Expr *) opExpr, context);
			if (indexAmContext != NULL)
			{
				/* Check if the current force index type is already set and is not compatible */
				ThrowIfIncompatibleForceIndexOp(
					context->forceIndexQueryOpData.type,
					ForceIndexOpType_ExtendedIndex);

				/* Check if a different extended AM already claimed this context */
				if (context->forceIndexQueryOpData.type ==
					ForceIndexOpType_ExtendedIndex &&
					context->forceIndexQueryOpData.opExtraState != NULL)
				{
					QueryExtendedIndexContext *existingContext =
						(QueryExtendedIndexContext *) context->forceIndexQueryOpData.
						opExtraState;
					if (existingContext->indexAmEntry != indexAmContext->indexAmEntry)
					{
						ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
										errmsg(
											"Conflicting extended index: '%s' and '%s'",
											existingContext->indexAmEntry->am_name,
											indexAmContext->indexAmEntry->am_name)));
					}
				}

				context->forceIndexQueryOpData.type = ForceIndexOpType_ExtendedIndex;
				context->forceIndexQueryOpData.opExtraState = indexAmContext;
			}
		}
	}
	else if (primaryKeyContext != NULL && primaryKeyContext->objectId.restrictInfo ==
			 NULL &&
			 IsA(currentExpr, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *scalarArrayOpExpr = (ScalarArrayOpExpr *) currentExpr;
		if (scalarArrayOpExpr->opno == BsonEqualOperatorId() &&
			scalarArrayOpExpr->useOr)
		{
			Expr *firstArg = linitial(scalarArrayOpExpr->args);
			if (IsA(firstArg, Var))
			{
				Var *var = (Var *) firstArg;
				if (var->varattno == DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER &&
					var->varno == (int) context->inputData.rteIndex)
				{
					primaryKeyContext->objectId.restrictInfo = currentRestrictInfo;
				}
			}
		}
	}
	else if (IsA(currentExpr, NullTest))
	{
		NullTest *nullTest = (NullTest *) currentExpr;
		CheckNullTestForGeoSpatialForcePushdown(context, nullTest);
	}
	else if (IsA(currentExpr, BoolExpr))
	{
		BoolExpr *boolExpr = (BoolExpr *) currentExpr;
		ListCell *boolArgs;
		PrimaryKeyLookupContext *childContext = NULL;
		foreach(boolArgs, boolExpr->args)
		{
			CheckRestrictionPathNodeForIndexOperation(lfirst(boolArgs), context,
													  childContext, NULL);
		}
	}
}


static bool
HasTextPathOpFamily(IndexOptInfo *indexInfo)
{
	Oid textOpClass = GetTextPathOpFamilyOid(indexInfo->relam);
	if (textOpClass == InvalidOid)
	{
		return false;
	}

	for (int i = 0; i < indexInfo->ncolumns; i++)
	{
		if (indexInfo->opfamily[i] == textOpClass)
		{
			return true;
		}
	}

	return false;
}


/*
 * CheckPathForIndexOperations recursively walks a path tree and inspects each
 * IndexPath to detect operators that require a forced index pushdown.
 *
 * When it reaches an IndexPath, it checks:
 *
 *  - Primary key btree: PK btree (_id_) with >1 clause -> saves as
 *    primaryKeyLookupPath (used later by TryUseAlternateIndexForPrimaryKeyLookup).
 *  - Vector search: indexorderbys with a recognized vector AM -> sets
 *    ForceIndexOpType_VectorSearch and extracts the search parameter.
 *  - GeoNear: GIST index with a single bson_geonear_distance order-by ->
 *    sets ForceIndexOpType_GeoNear.
 *  - Text search: text-path OpFamily (RUM/GIST) -> extracts text index options
 *    and sets ForceIndexOpType_Text. Errors if multiple text expressions found.
 *
 * Called from WalkPathsForIndexOperations which iterates rel->pathlist.
 * The data collected here drives ForceIndexForQueryOperators, which replaces
 * the planner's chosen path with the mandatory index path.
 */
static void
CheckPathForIndexOperations(Path *path, ReplaceExtensionFunctionContext *context)
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	if (IsA(path, BitmapOrPath))
	{
		BitmapOrPath *orPath = (BitmapOrPath *) path;
		WalkPathsForIndexOperations(orPath->bitmapquals, context);
	}
	else if (IsA(path, BitmapAndPath))
	{
		BitmapAndPath *andPath = (BitmapAndPath *) path;
		WalkPathsForIndexOperations(andPath->bitmapquals, context);
	}
	else if (IsA(path, BitmapHeapPath))
	{
		BitmapHeapPath *heapPath = (BitmapHeapPath *) path;
		CheckPathForIndexOperations(heapPath->bitmapqual, context);
	}
	else if (IsA(path, IndexPath))
	{
		IndexPath *indexPath = (IndexPath *) path;

		/* Ignore primary key lookup paths parented in a bitmap scan:
		 * This can happen because a RUM index lookup can produce a 0 cost query as well
		 * and Postgres picks both and does a BitmapAnd - instead rely on a top level index path.
		 */
		if (IsBtreePrimaryKeyIndex(indexPath->indexinfo) &&
			list_length(indexPath->indexclauses) > 1)
		{
			context->primaryKeyLookupPath = indexPath;
		}

		const VectorIndexDefinition *vectorDefinition = NULL;
		if (indexPath->indexorderbys != NIL)
		{
			/* Only check for vector when there's an order by */
			vectorDefinition = GetVectorIndexDefinitionByIndexAmOid(
				indexPath->indexinfo->relam);
		}

		if (vectorDefinition != NULL)
		{
			context->hasVectorSearchQuery = true;
			context->queryDataForVectorSearch.VectorAccessMethodOid =
				indexPath->indexinfo->relam;

			/*
			 * For vector search, we also need to extract the search parameter from the wrap function.
			 * ApiCatalogSchemaName.bson_search_param(document, '{ "nProbes": 4 }'::ApiCatalogSchemaName.bson)
			 */
			ExtractAndSetSearchParamterFromWrapFunction(indexPath, context);

			if (EnableVectorForceIndexPushdown)
			{
				context->forceIndexQueryOpData.type = ForceIndexOpType_VectorSearch;
				context->forceIndexQueryOpData.path = indexPath;
			}
		}
		else if (indexPath->indexinfo->relam == GIST_AM_OID &&
				 list_length(indexPath->indexorderbys) == 1)
		{
			/* Specific to geonear: Check if the geonear query is pushed to index */
			Expr *orderByExpr = linitial(indexPath->indexorderbys);
			if (IsA(orderByExpr, OpExpr) && ((OpExpr *) orderByExpr)->opno ==
				BsonGeonearDistanceOperatorId())
			{
				context->forceIndexQueryOpData.type = ForceIndexOpType_GeoNear;
				context->forceIndexQueryOpData.path = indexPath;
			}
		}
		else if (HasTextPathOpFamily(indexPath->indexinfo))
		{
			/* RUM/GIST indexes */
			ListCell *indexPathCell;
			foreach(indexPathCell, indexPath->indexclauses)
			{
				IndexClause *iclause = (IndexClause *) lfirst(indexPathCell);
				bytea *options = NULL;
				if (indexPath->indexinfo->opclassoptions != NULL)
				{
					options = indexPath->indexinfo->opclassoptions[iclause->indexcol];
				}

				/* Specific to text indexes: If the OpFamily is for Text, update the context
				 * with the index options for text. This is used later to process restriction info
				 * so that we can push down the TSQuery with the appropriate default language settings.
				 */
				if (IsTextPathOpFamilyOid(
						indexPath->indexinfo->relam,
						indexPath->indexinfo->opfamily[iclause->indexcol]))
				{
					/* If there's no options, set it. Otherwise, fail with "too many paths" */
					if (context->forceIndexQueryOpData.opExtraState != NULL)
					{
						ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
										errmsg("Excessive number of text expressions")));
					}
					context->forceIndexQueryOpData.type = ForceIndexOpType_Text;
					context->forceIndexQueryOpData.path = indexPath;
					QueryTextIndexData *textIndexData = palloc0(
						sizeof(QueryTextIndexData));
					textIndexData->indexOptions = options;
					context->forceIndexQueryOpData.opExtraState = (void *) textIndexData;
				}
			}
		}
	}
}


void
WalkPathsForIndexOperations(List *pathsList,
							ReplaceExtensionFunctionContext *context)
{
	ListCell *cell;
	foreach(cell, pathsList)
	{
		Path *path = (Path *) lfirst(cell);
		CheckPathForIndexOperations(path, context);
	}
}


/*
 * WalkRestrictionPathsForIndexOperations inspects restriction and join quals
 * to detect whether a primary key force-pushdown should be activated.
 *
 * It walks each qual via CheckRestrictionPathNodeForIndexOperation which
 * populates a PrimaryKeyLookupContext by detecting:
 *
 *  Qual type                                     | Detects                          | Sets
 *  ----------------------------------------------+----------------------------------+-------------------------------------------
 *  FuncExpr: BsonInMatchFunctionId on _id        | Runtime $in on _id               | runtimeDollarInRestrictionData
 *  FuncExpr: ApiCursorStateFunctionId            | Cursor continuation              | context->hasStreamingContinuationScan
 *  FuncExpr: ApiCursorTrackerFunctionId          | Dynamic cursor continuation      | context->hasDynamicStreamingContinuationScan
 *  FuncExpr: BsonIndexHintFunctionId             | Index hint                       | context->forceIndexQueryOpData (IndexHint)
 *  OpExpr:   BigintEqualOperatorId on shard_key  | shard_key_value = X              | shardKeyQualExpr
 *  OpExpr:   BsonEqualOperatorId on object_id    | object_id = val                  | objectId.restrictInfo
 *  OpExpr:   BsonEqualMatchRuntimeOperatorId _id | Runtime _id equality             | runtimeEqualityRestrictionData
 *  ScalarArrayOpExpr: BsonEqualOp on object_id   | object_id = ANY(...) ($in)       | objectId.restrictInfo
 *
 * After walking, if no other force-index op is set and both shardKeyQualExpr
 * and objectId.restrictInfo are populated, activates ForceIndexOpType_PrimaryKeyLookup.
 *
 * Note that, actual index path creation for primary key lookup is not done here - we only set the relevant context and then
 * the index path is created in the support function when we have all the necessary information. Index path creation happens later
 * in ForceIndexForQueryOperators → TryUseAlternateIndexForPrimaryKeyLookup.
 */
void
WalkRestrictionPathsForIndexOperations(List *restrictInfo,
									   List *joinInfo,
									   ReplaceExtensionFunctionContext *
									   context)
{
	PrimaryKeyLookupContext primaryKeyContext = { 0 };

	ListCell *cell;
	foreach(cell, restrictInfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		CheckRestrictionPathNodeForIndexOperation(
			rinfo->clause, context, &primaryKeyContext, rinfo);
	}

	foreach(cell, joinInfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		CheckRestrictionPathNodeForIndexOperation(
			rinfo->clause, context, &primaryKeyContext, rinfo);
	}

	/*
	 * TODO: Keep an existing path that covers the same shard-key and ID quals
	 * plus additional predicates instead of forcing the primary-key index.
	 * Section 11 of bson_id_support_function_pushdown_tests.sql demonstrates
	 * the unnecessary heap filtering compared with a compound index.
	 */
	if (context->forceIndexQueryOpData.type == ForceIndexOpType_None &&
		primaryKeyContext.shardKeyQualExpr != NULL &&
		primaryKeyContext.objectId.restrictInfo != NULL)
	{
		PrimaryKeyLookupContext *pkContext = palloc(sizeof(PrimaryKeyLookupContext));
		primaryKeyContext.primaryKeyLookupPath = context->primaryKeyLookupPath;

		*pkContext = primaryKeyContext;
		context->forceIndexQueryOpData.type = ForceIndexOpType_PrimaryKeyLookup;
		context->forceIndexQueryOpData.path = NULL;
		context->forceIndexQueryOpData.opExtraState = pkContext;
	}
	else
	{
		list_free_deep(primaryKeyContext.runtimeDollarInRestrictionData);
		list_free_deep(primaryKeyContext.runtimeEqualityRestrictionData);
	}
}


/*
 * Given a set of restriction paths (Qualifiers) built from the query plan,
 * Replaces any unresolved bson_dollar_<op> functions with the equivalent
 * OpExpr calls across the primary path relations that are built from the logical
 * plan.
 * Note that This is done before the best path and scan plan is decided.
 * We do this here because we introduce functions like
 * "bson_dollar_eq" in the parse phase.
 * In the early plan phase, the support function maps the eq function to the index
 * as an operator if possible. However, in the case of BitMapHeap scan paths, the FuncExpr
 * rels are considered ON TOP of the OpExpr rels and Postgres today does not do an EquivalenceClass
 * between OpExpr and FuncExpr of the same type. Consequently, what ends up happening is that there's
 * an index scan with a Recheck on the function value and matched documents are revalidated.
 * To prevent this, we rewrite any unresolved functions as OpExpr values. This meets Postgres's equivalence
 * checks and therefore gets removed from the 'qpquals' (runtime post-evaluation quals) for a bitmap scan.
 * Note that this is not something we see in IndexScans since IndexScans directly use the index paths we pass
 * in via the support functions. Only BitMap scans are impacted here for the qpqualifiers.
 * This also has the benefit of having unified views on Explain wtih opexpr being the mode to view operators.
 */
List *
ReplaceExtensionFunctionOperatorsInRestrictionPaths(List *restrictInfo,
													ReplaceExtensionFunctionContext *
													context)
{
	if (list_length(restrictInfo) < 1)
	{
		return restrictInfo;
	}

	ListCell *cell;
	foreach(cell, restrictInfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		if (context->inputData.isShardQuery &&
			context->inputData.collectionId > 0 &&
			IsOpExprShardKeyForUnshardedCollections(rinfo->clause,
													context->inputData.collectionId))
		{
			/* Simplify expression:
			 * On unsharded collections, we need the shard_key_value
			 * filter to route to the appropriate shard. However
			 * inside the shard, we know that the filter is always true
			 * so in this case, replace the shard_key_value filter with
			 * "TRUE" by removing it from the baserestrictinfo.
			 * We don't remove it from all paths and generation since we
			 * may need it for BTREE lookups with object_id filters.
			 */
			if (list_length(restrictInfo) == 1)
			{
				return NIL;
			}

			restrictInfo = foreach_delete_current(restrictInfo, cell);
			continue;
		}

		/* These paths don't have an index associated with it */
		bool trimClauses = true;
		Expr *expr = ProcessRestrictionInfoAndRewriteFuncExpr(rinfo->clause,
															  context, trimClauses);
		if (expr == NULL)
		{
			if (list_length(restrictInfo) == 1)
			{
				return NIL;
			}

			restrictInfo = foreach_delete_current(restrictInfo, cell);
			continue;
		}

		rinfo->clause = expr;
	}

	return restrictInfo;
}


/*
 * Given a List of Index Paths, walks the paths and substitutes any unresolved
 * and unreplaced bson_dollar_<op> functions with the equivalent OpExpr calls
 * across the various Index Path types (BitMap, IndexScan, SeqScan). This way
 * when the EXPLAIN output is read out, we see the @= operators instead of the
 * functions. This is primarily aesthetic for EXPLAIN output - but good to be
 * consistent.
 */
void
ReplaceExtensionFunctionOperatorsInPaths(PlannerInfo *root, RelOptInfo *rel,
										 List *pathsList, PlanParentType parentType,
										 ReplaceExtensionFunctionContext *context)
{
	if (list_length(pathsList) < 1)
	{
		return;
	}

	ListCell *cell;
	foreach(cell, pathsList)
	{
		Path *path = (Path *) lfirst(cell);
		lfirst(cell) = ReplaceFunctionOperatorsInPlanPath(root, rel, path, parentType,
														  context);
	}
}


/*
 * Apply TrimShardKeyQualIndexClauses to rel->partial_pathlist as well.
 * Do not apply the serial path's lookup/custom-scan replacements here.
 */
void
ReplaceExtensionFunctionOperatorsInPartialPaths(List *pathsList)
{
	if (!EnableShardedQualPlannerOptimization)
	{
		return;
	}

	ListCell *cell;
	foreach(cell, pathsList)
	{
		ReplaceExtensionFunctionOperatorsInPartialPath((Path *) lfirst(cell));
	}
}


/*
 * Returns true if the index is the primary key index for
 * the collections.
 */
bool
IsBtreePrimaryKeyIndex(IndexOptInfo *indexInfo)
{
	return indexInfo->relam == BTREE_AM_OID &&
		   indexInfo->nkeycolumns == 2 &&
		   indexInfo->unique &&
		   indexInfo->indexkeys[0] ==
		   DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER &&
		   indexInfo->indexkeys[1] == DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER;
}


/*
 * ForceIndexForQueryOperators ensures that the index path is available for a
 * query operator which requires a mandatory index, e.g ($geoNear, $text etc).
 *
 * Today we assume that only one such operator is used in a query, because we only try to
 * prioritize one index path, if the operator is not pushed to the index.
 *
 * Note: This function doesn't do any validation to make sure only one such operator is provided
 * in the query, so this should be done during the query construction.
 */
Path *
ForceIndexForQueryOperators(PlannerInfo *root, RelOptInfo *rel,
							ReplaceExtensionFunctionContext *context)
{
	if (context->forceIndexQueryOpData.type == ForceIndexOpType_None ||
		context->forceIndexQueryOpData.type >= ForceIndexOpType_Max)
	{
		/* If no special operator requirement */
		return NULL;
	}

	const ForceIndexSupportFuncs *forceIndexFuncs =
		&ForceIndexOperatorSupport[context->forceIndexQueryOpData.type];
	if (!forceIndexFuncs->enableForceIndexPushdown(root, context))
	{
		/* No index support functions !!, or force index pushdown not required then can't do anything */
		return NULL;
	}

	/*
	 * First check if the query for special operator is pushed to index and there are multiple index paths, then
	 * discard other paths so that only the index path for the special operator is used.
	 */
	if (context->forceIndexQueryOpData.path != NULL)
	{
		if (list_length(rel->pathlist) == 1)
		{
			/* If there is only one index path, then return */
			return NULL;
		}

		Path *matchingPath = FindIndexPathForQueryOperator(rel, rel->pathlist, context,
														   MatchIndexPathEquals,
														   context->forceIndexQueryOpData.
														   path);
		rel->partial_pathlist = NIL;
		rel->pathlist = list_make1(matchingPath);
		return matchingPath;
	}

	List *oldIndexList = rel->indexlist;
	List *oldPathList = rel->pathlist;
	List *oldPartialPathList = rel->partial_pathlist;

	Path *matchingPath = NULL;

	/* Only consider the indexes that we want to push to based on the operator */
	List *newIndexList = forceIndexFuncs->updateIndexes(oldIndexList, context);
	if (list_length(newIndexList) > 0)
	{
		/* Generate interesting index paths again with filtered indexes */
		rel->indexlist = newIndexList;
		rel->pathlist = NIL;
		rel->partial_pathlist = NIL;

		create_index_paths(root, rel);

		/* Check if index path was created for the operator based on matching criteria */
		matchingPath = FindIndexPathForQueryOperator(rel, rel->pathlist,
													 context,
													 forceIndexFuncs->matchIndexPath,
													 context->forceIndexQueryOpData.
													 opExtraState);
	}

	if (matchingPath == NULL)
	{
		/* We didn't find any index path for the query operators by just updating the
		 * indexlist, if the operator supports alternate index pushdown delegate to the
		 * operator otherwise its just a failure to find the index.
		 */
		bool alternatePathCreated = false;
		if (forceIndexFuncs->alternatePath != NULL)
		{
			alternatePathCreated =
				forceIndexFuncs->alternatePath(root, rel, context,
											   forceIndexFuncs->matchIndexPath);
		}

		if (!alternatePathCreated)
		{
			forceIndexFuncs->noIndexHandler();
		}
		else if (list_length(rel->pathlist) > 0)
		{
			/* If alternate path is created, then we can use the first path as the matching path */
			matchingPath = linitial(rel->pathlist);
		}
	}


	rel->indexlist = oldIndexList;
	if (rel->pathlist == NIL)
	{
		/* Just use the old pathlist if no new paths are added and there is no error
		 * because we want to continue with the query
		 */
		rel->pathlist = oldPathList;
		rel->partial_pathlist = oldPartialPathList;
	}

	return matchingPath;
}


/* Returns true if var is the document column of the relation this scan path is for. */
static bool
IsCurrentScanDocumentVar(Var *var, PlannerInfo *root, Index scanRti)
{
	/* Requires a local BSON Var from the same query source as the scan path,
	 * then confirm that source is a real relation (not a CTE or subquery).
	 */
	if (var->varlevelsup != 0 ||
		var->varno != (int) scanRti ||
		var->varattno != DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER ||
		(var->vartype != BsonTypeId() && var->vartype != DocumentDBCoreBsonTypeId()))
	{
		return false;
	}

	return planner_rt_fetch(var->varno, root)->rtekind == RTE_RELATION;
}


static bool
ProjectionReferencesDocumentVarOrQuery(Expr *node, void *state)
{
	CHECK_FOR_INTERRUPTS();

	if (node == NULL)
	{
		return false;
	}

	if (IsA(node, Var))
	{
		Var *var = (Var *) node;
		ProjectionVarQueryState *projectionState = (ProjectionVarQueryState *) state;
		if (!IsCurrentScanDocumentVar(var, projectionState->root,
									  projectionState->scanRti))
		{
			projectionState->hasNonDocumentVar = true;
			return true;
		}
		else
		{
			projectionState->hasDocumentVar = true;

			/* If we find a document var, we want to continue walking
			 * the tree to see if there are any non-document vars or queries. */
		}
	}
	else if (IsA(node, Query))
	{
		ProjectionVarQueryState *projectionState = (ProjectionVarQueryState *) state;
		projectionState->hasQuery = true;
		return true;
	}

	return expression_tree_walker((Node *) node, ProjectionReferencesDocumentVarOrQuery,
								  state);
}


static inline bool
IndexStrategySupportsIndexOnlyScan(BsonIndexStrategy indexStrategy,
								   bool isPerPathMultiKeyTracked)
{
	switch (indexStrategy)
	{
		/* Common happy-path operators covered by index terms and eligible for
		 * index-only scan. */
		case BSON_INDEX_STRATEGY_DOLLAR_EQUAL:
		case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
		case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
		case BSON_INDEX_STRATEGY_DOLLAR_LESS:
		case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
		case BSON_INDEX_STRATEGY_DOLLAR_IN:
		case BSON_INDEX_STRATEGY_DOLLAR_EXISTS:
		{
			return true;
		}

		/* $ne is eligible only on per-path-tracked indexes, where the per-column
		 * gate rejects multi-key columns. Other negations ($nin, $not >/>=/</<=)
		 * always force a runtime (heap) recheck and are rejected by the default
		 * branch below. */
		case BSON_INDEX_STRATEGY_DOLLAR_NOT_EQUAL:
		{
			return isPerPathMultiKeyTracked;
		}

		/* Non-negation operators that aren't covered by index terms. */
		case BSON_INDEX_STRATEGY_INVALID:
		case BSON_INDEX_STRATEGY_DOLLAR_GEOINTERSECTS:
		case BSON_INDEX_STRATEGY_DOLLAR_GEOWITHIN:
		case BSON_INDEX_STRATEGY_DOLLAR_TEXT:
		case BSON_INDEX_STRATEGY_DOLLAR_ELEMMATCH:
		case BSON_INDEX_STRATEGY_DOLLAR_TYPE:
		case BSON_INDEX_STRATEGY_DOLLAR_SIZE:
		{
			return false;
		}

		default:
		{
			/* Remaining strategies are index-only eligible, except negations,
			 * which always force a runtime recheck. */
			return !IsNegationStrategy(indexStrategy);
		}
	}
}


/*
 * Per-column multi-key status for index-only-scan eligibility, using the
 * tri-state IndexMultiKeyStatus. Returns HasNoArrays only when the column is
 * full-fidelity (safe for index-only); every other case (path not in index,
 * multi-key column, or multi-key index without per-path bits) returns a
 * non-HasNoArrays value so callers err towards not-index-only.
 *
 * multiKeyState is trustworthy by construction: IsCompositeIndexOnlyScanCandidate
 * only populates it from a read (Full/Partial) metadata, where isMultiKeyIndex is
 * an exact whole-index signal (false => no column is multi-key).
 */
static inline IndexMultiKeyStatus
GetIndexColumnMultiKeyStatus(const IndexOnlyScanMultiKeyState *multiKeyState,
							 int32_t columnNumber)
{
	/* Path not covered by the index. */
	if (columnNumber < 0 || columnNumber >= INDEX_MAX_KEYS)
	{
		return IndexMultiKeyStatus_Unknown;
	}

	/* No column has arrays -> every covered column is full fidelity. */
	if (!multiKeyState->isMultiKeyIndex)
	{
		return IndexMultiKeyStatus_HasNoArrays;
	}

	/*
	 * The index has at least one multi-key column. Without per-path tracking, or
	 * without a per-path breakdown (mask == 0), we don't know which column, so
	 * every column is conservatively multi-key.
	 */
	if (!multiKeyState->isPerPathMultiKeyTracked ||
		multiKeyState->multiKeyPathBitMask == 0)
	{
		return IndexMultiKeyStatus_HasArrays;
	}

	/* Per-path tracked with a breakdown: the column's bit tells us exactly. */
	if ((multiKeyState->multiKeyPathBitMask & (UINT32_C(1) << columnNumber)) != 0)
	{
		return IndexMultiKeyStatus_HasArrays;
	}

	return IndexMultiKeyStatus_HasNoArrays;
}


static inline bool
IsScalarArrayOpExprTrimmable(const ScalarArrayOpExpr *scalarArrayOpExpr)
{
	return scalarArrayOpExpr->opno == BsonIndexBoundsEqualOperatorId();
}


/*
 * Local function availability does not establish readiness on every node.
 * Require the published cluster schema, with exact patch-line checks so
 * unpatched intermediate schemas cannot enable the marker.
 */
static bool
IsNativePlannerIndexOnlyScanSchemaSupported(void)
{
	return IsClusterVersionAtleast(DocDB_V1, 3, 0) ||
		   IsClusterVersionAtLeastPatch(DocDB_V1, 2, 2) ||
		   IsClusterVersionAtLeastPatch(DocDB_V1, 1, 3);
}


static inline bool
IsFuncExprTrimmable(const FuncExpr *funcExpr)
{
	return funcExpr->funcid == BsonIndexHintFunctionOid() ||
		   funcExpr->funcid == BsonFullScanFunctionOid() ||
		   (IsClusterVersionAtleast(DocDB_V1, 4, 0) &&
			funcExpr->funcid == ShardKeyQualFunctionOid()) ||
		   (IsNativePlannerIndexOnlyScanSchemaSupported() &&
			funcExpr->funcid == BsonIndexOptScanFunctionOid()) ||
		   (IsClusterVersionAtleast(DocDB_V0, 112, 1) &&
			funcExpr->funcid == ApiCursorTrackerFunctionId()) ||
		   (IsClusterVersionAtleast(DocDB_V0, 114, 1) &&
			funcExpr->funcid == BsonDollarDistinctExistsFunctionOid());
}


inline static bool
IsShardKeyQualExpr(Expr *expr)
{
	if (IsA(expr, FuncExpr) && IsClusterVersionAtleast(DocDB_V1, 4, 0))
	{
		FuncExpr *funcExpr = (FuncExpr *) expr;
		return funcExpr->funcid == ShardKeyQualFunctionOid();
	}

	return false;
}


static bool
IsExprTrimmable(Expr *expr)
{
	if (IsA(expr, FuncExpr))
	{
		return IsFuncExprTrimmable((FuncExpr *) expr);
	}
	if (IsA(expr, ScalarArrayOpExpr))
	{
		return IsScalarArrayOpExprTrimmable((ScalarArrayOpExpr *) expr);
	}

	return false;
}


static bool
IsBsonValueArgumentValidForIndexOnlyScan(const bson_value_t *bsonValue)
{
	/* These are special and need runtime recheck. */
	if (IsBsonValueEmptyArray(bsonValue) || bsonValue->value_type == BSON_TYPE_NULL)
	{
		return false;
	}

	return true;
}


static bool
CheckOpArgIsValidForIndexOnlyScan(Const *arg, bytea *indexOptions, BsonIndexStrategy
								  indexStrategy,
								  const IndexOnlyScanMultiKeyState *multiKeyState,
								  int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS])
{
	if (indexOptions == NULL)
	{
		return false;
	}

	Datum queryValue = arg->constvalue;
	pgbsonelement queryElement;
	const char *queryCollation = PgbsonToSinglePgbsonElementWithCollation(DatumGetPgBson(
																			  queryValue),
																		  &queryElement);

	/*
	 * The referenced column must be provably full fidelity (HasNoArrays) to be
	 * served index-only -- a multi-key column, or a filter on a path not in the
	 * index, is not. This gate is self-contained: it uses isMultiKeyIndex, so it
	 * does not rely on any earlier layer having rejected multi-key indexes.
	 */
	int8_t sortDirectionIgnored = 0;
	int32_t columnNumber = GetCompositeOpClassColumnNumber(queryElement.path,
														   indexOptions,
														   &sortDirectionIgnored);

	IndexMultiKeyStatus status = GetIndexColumnMultiKeyStatus(multiKeyState,
															  columnNumber);
	bool isMultiKeyFilter = false;
	if (EnableMultiKeyFilterIndexOnlyScan &&
		multiKeyState->isPerPathMultiKeyTracked &&
		status == IndexMultiKeyStatus_HasArrays)
	{
		/* For per path tracking, if the path is *known* to be multi-key, we still can support
		 * index only scans for specific operator types.
		 */
		isMultiKeyFilter = true;
		switch (indexStrategy)
		{
			case BSON_INDEX_STRATEGY_DOLLAR_EQUAL:
			case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
			case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
			case BSON_INDEX_STRATEGY_DOLLAR_LESS:
			case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
			{
				/* For these cases, we *can* potentially do index only scans */
				switch (queryElement.bsonValue.value_type)
				{
					case BSON_TYPE_MINKEY:
					{
						if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_GREATER)
						{
							return false;
						}

						break;
					}

					case BSON_TYPE_MAXKEY:
					{
						if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_LESS)
						{
							return false;
						}

						break;
					}

					case BSON_TYPE_BOOL:
					case BSON_TYPE_INT32:
					case BSON_TYPE_INT64:
					case BSON_TYPE_DOUBLE:
					case BSON_TYPE_TIMESTAMP:
					case BSON_TYPE_DECIMAL128:
					case BSON_TYPE_DATE_TIME:
					case BSON_TYPE_OID:
					{
						/* These types with the operators above
						 * generally do not do runtime recheck even with
						 * multi-key - it's safe to push down if the index doesn't ahve
						 * truncation.
						 */
						break;
					}

					case BSON_TYPE_UTF8:
					case BSON_TYPE_BINARY:
					{
						/* The assumption here is that this path is not truncated.
						 * Consequently, string queries don't need to recheck on the runtime
						 * Ensure that this is covered by the check for IsCompositeIndexOnlyScanCandidate
						 */
						break;
					}

					default:
					{
						return false;
					}
				}

				break;
			}

			case BSON_INDEX_STRATEGY_DOLLAR_EXISTS:
			{
				bool existsPositiveMatch = BsonValueAsBool(&queryElement.bsonValue);
				if (!existsPositiveMatch)
				{
					return false;
				}

				break;
			}

			default:
			{
				/* For all other cases, skip for now defensively */
				return false;
			}
		}
	}
	else if (status != IndexMultiKeyStatus_HasNoArrays)
	{
		return false;
	}

	if (!multiKeyState->isPerPathMultiKeyTracked)
	{
		/*
		 * Without per-path tracking, an empty-array indexed value is not recorded
		 * as multi-key, so null / empty-array arguments still need a runtime
		 * recheck. (With tracking, an empty array marks the column multi-key and is
		 * already caught by the gate above. $ne / $nin are rejected earlier by
		 * IndexStrategySupportsIndexOnlyScan when untracked.)
		 */
		if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_IN)
		{
			bson_iter_t iter;
			BsonValueInitIterator(&queryElement.bsonValue, &iter);
			while (bson_iter_next(&iter))
			{
				const bson_value_t *arrayValue = bson_iter_value(&iter);
				if (!IsBsonValueArgumentValidForIndexOnlyScan(arrayValue))
				{
					return false;
				}
			}
		}
		else if (!IsBsonValueArgumentValidForIndexOnlyScan(&queryElement.bsonValue))
		{
			return false;
		}
	}

	bool isValid = ValidateIndexForQualifierElement(indexOptions, &queryElement,
													queryCollation,
													indexStrategy);

	if (isValid && isMultiKeyFilter && perPathMultiKeyQualsCount != NULL)
	{
		perPathMultiKeyQualsCount[columnNumber]++;
	}

	return isValid;
}


/*
 * Unlike regular document fields, _id cannot contain arrays (so multi-key
 * concerns don't apply), null is stored as a concrete indexed value (no
 * existential recheck needed), and $regex on _id is fully covered by the
 * RUM index term (not lossy). Therefore we only need to verify the operator
 * is recognized and _id is present in the composite index.
 */
static bool
ConsiderObjectIdFuncForIndexOnlyScan(FuncExpr *funcExpr, bytea *indexOptions)
{
	if (indexOptions == NULL)
	{
		return false;
	}

	const ObjectIdMongoOperatorInfo *operatorInfo =
		GetObjectIdMongoIndexOperatorByPostgresFuncId(funcExpr->funcid);
	if (operatorInfo->indexOperator.indexStrategy == BSON_INDEX_STRATEGY_INVALID)
	{
		return false;
	}

	Expr *queryArg = lthird(funcExpr->args);
	if (!IsA(queryArg, Const))
	{
		return false;
	}

	Const *queryConst = (Const *) queryArg;
	if (queryConst->constisnull)
	{
		return false;
	}

	pgbson *queryBson = DatumGetPgBson(queryConst->constvalue);

	/* Collation is handled by index push down, so no need to double check for index only scan. */
	pgbsonelement queryElement;
	PgbsonToSinglePgbsonElement(queryBson, &queryElement);

	if (queryElement.path == NULL || queryElement.pathLength != 3 || strncmp(
			queryElement.path, "_id", 3) != 0)
	{
		return false;
	}

	int8_t sortDirectionIgnored = 0;
	int32_t colNum = GetCompositeOpClassColumnNumber(
		queryElement.path,
		indexOptions,
		&sortDirectionIgnored);

	return colNum >= 0;
}


static bool
ExprIsValidForIndexOnlyScan(Expr *expr, bytea *indexOptions, bool *isShardKeyExpr,
							int64 *shardKeyValue, bool *hasShardKeyQual,
							const IndexOnlyScanMultiKeyState *multiKeyState,
							int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS])
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	if (IsExprTrimmable(expr))
	{
		/* If the clause is something that we can trim off for index only scan, then it's valid for index only scan. */
		if (hasShardKeyQual != NULL)
		{
			*hasShardKeyQual = *hasShardKeyQual || IsShardKeyQualExpr(expr);
		}

		return true;
	}

	if (IsA(expr, OpExpr) || IsA(expr, FuncExpr))
	{
		List *args = NIL;
		const MongoIndexOperatorInfo *operator = NULL;

		/* Can't use the function that gets the mongo index operator info from node
		 *  because that one gets the funcId from the opExpr and there are some cases at the planner
		 *  layer where the opExpr funcId isn't populated when we transform the funcExpr into opExpr
		 *  so we get an invalid operator strategy, because of that we call each API depending on the expr kind.*/
		if (IsA(expr, OpExpr))
		{
			OpExpr *opExpr = (OpExpr *) expr;
			args = opExpr->args;
			operator = GetMongoIndexOperatorByPostgresOperatorId(opExpr->opno);
		}
		else
		{
			FuncExpr *funcExpr = (FuncExpr *) expr;
			args = funcExpr->args;

			if (EnableSupportFunctionIdPushdown &&
				list_length(funcExpr->args) == 3)
			{
				return ConsiderObjectIdFuncForIndexOnlyScan(funcExpr, indexOptions);
			}

			operator = GetMongoIndexOperatorInfoByPostgresFuncId(funcExpr->funcid);
		}

		if (operator == NULL || list_length(args) != 2)
		{
			/* We only support binary operators for index only scan. */
			return false;
		}

		if (operator->indexStrategy == BSON_INDEX_STRATEGY_INVALID)
		{
			/* @<> range match: valid for index only scans if the field path is covered by the index. */
			if (IsA(expr, OpExpr) &&
				((OpExpr *) expr)->opno == BsonRangeMatchOperatorOid())
			{
				Expr *secondArg = lsecond(args);
				if (IsA(secondArg, Const))
				{
					return CheckOpArgIsValidForIndexOnlyScan(
						(Const *) secondArg, indexOptions,
						BSON_INDEX_STRATEGY_DOLLAR_RANGE, multiKeyState,
						perPathMultiKeyQualsCount);
				}

				return false;
			}

			bool isOpExprShardKeyResult = IsOpExprShardKeyEquality(expr, shardKeyValue);
			if (isShardKeyExpr != NULL)
			{
				*isShardKeyExpr = isOpExprShardKeyResult;
			}

			return isOpExprShardKeyResult;
		}

		Expr *secondArg = lsecond(args);
		if (!IsA(secondArg, Const))
		{
			return false;
		}

		if (!IndexStrategySupportsIndexOnlyScan(operator->indexStrategy,
												multiKeyState->isPerPathMultiKeyTracked))
		{
			return false;
		}

		return CheckOpArgIsValidForIndexOnlyScan((Const *) secondArg, indexOptions,
												 operator->indexStrategy,
												 multiKeyState,
												 perPathMultiKeyQualsCount);
	}
	else if (IsA(expr, BoolExpr))
	{
		/* For BoolExpr, we recursively check if all the arguments are valid for index only scan. */
		BoolExpr *boolExpr = (BoolExpr *) expr;
		ListCell *boolArgs;
		foreach(boolArgs, boolExpr->args)
		{
			Expr *boolArg = (Expr *) lfirst(boolArgs);
			bool isShardKeyExprInner = false;
			if (!ExprIsValidForIndexOnlyScan(boolArg, indexOptions, &isShardKeyExprInner,
											 shardKeyValue, hasShardKeyQual,
											 multiKeyState,
											 perPathMultiKeyQualsCount))
			{
				return false;
			}

			if (isShardKeyExpr != NULL)
			{
				*isShardKeyExpr = *isShardKeyExpr || isShardKeyExprInner;
			}
		}

		return true;
	}

	return false;
}


static bool
IndexClauseIsValidForIndexOnlyScan(const IndexClause *clause, bytea *indexOptions,
								   const IndexOnlyScanMultiKeyState *multiKeyState)
{
	if (clause->lossy)
	{
		return false;
	}

	if (clause->indexcol != 0 ||
		list_length(clause->indexquals) != 1)
	{
		/* Only support indexonlyscan if the index clause is on the first column */
		return false;
	}

	RestrictInfo *rinfo = clause->rinfo;

	/* We ignore if it is a shard key expression or not as for rum indexes a shard key value opExpr will never be valid to be pushed down. */
	bool isShardKeyExpr = false;
	int64_t *shardKeyValue = NULL;
	bool hasShardKeyQual = false;
	int32_t *perPathMultiKeyQualsCount = NULL;
	return ExprIsValidForIndexOnlyScan(rinfo->clause, indexOptions, &isShardKeyExpr,
									   shardKeyValue, &hasShardKeyQual, multiKeyState,
									   perPathMultiKeyQualsCount);
}


static bool
IndexRestrictInfoSupportIndexOnlyScan(const RestrictInfo *rinfo,
									  bytea *indexOptions,
									  const RestrictInfo **shardKeyRestrictInfo,
									  int64 *shardKeyValue, bool *hasShardKeyQual,
									  const IndexOnlyScanMultiKeyState *multiKeyState,
									  int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS])
{
	if (indexOptions == NULL)
	{
		return false;
	}

	bool isShardKeyExpr = false;
	bool supportsIndexOnlyScan = ExprIsValidForIndexOnlyScan(rinfo->clause, indexOptions,
															 &isShardKeyExpr,
															 shardKeyValue,
															 hasShardKeyQual,
															 multiKeyState,
															 perPathMultiKeyQualsCount);
	if (isShardKeyExpr && shardKeyRestrictInfo != NULL)
	{
		*shardKeyRestrictInfo = rinfo;
	}

	/* Pruned index quals remain restrictions that can match different array elements. */
	if (supportsIndexOnlyScan && multiKeyState->isMultiKeyIndex &&
		multiKeyState->isPerPathMultiKeyTracked)
	{
		int32_t totalMultiKeyQuals = 0;
		for (int32_t i = 0; i < INDEX_MAX_KEYS; i++)
		{
			totalMultiKeyQuals += perPathMultiKeyQualsCount[i];
		}

		if (totalMultiKeyQuals > 1)
		{
			return false;
		}
	}

	return supportsIndexOnlyScan;
}


static bool
IndexRestrictInfosSupportIndexOnlyScan(IndexPath *indexPath,
									   RelOptInfo *rel,
									   ReplaceExtensionFunctionContext *replaceContext,
									   const IndexOnlyScanMultiKeyState *multiKeyState)
{
	bytea *indexOptions = indexPath->indexinfo->opclassoptions != NULL ?
						  indexPath->indexinfo->opclassoptions[0] : NULL;
	if (indexOptions == NULL)
	{
		return false;
	}

	int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS] = { 0 };
	ListCell *rinfoCell;
	foreach(rinfoCell, indexPath->indexinfo->indrestrictinfo)
	{
		RestrictInfo *baseRestrictInfo = (RestrictInfo *) lfirst(rinfoCell);

		const RestrictInfo *shardKeyRestrictInfo = NULL;

		/* at the planner layer these are trimmed out so we shouldn't see them for index only scan here. */
		bool *hasShardKeyQualIgnore = NULL;
		if (!IndexRestrictInfoSupportIndexOnlyScan(baseRestrictInfo, indexOptions,
												   &shardKeyRestrictInfo, NULL,
												   hasShardKeyQualIgnore, multiKeyState,
												   perPathMultiKeyQualsCount))
		{
			return false;
		}

		/* if we have a shard key value filter we can only do index only scan for unsharded for RUM indexes because if it is sharded the shard key value needs to be evaluated at runtime and that goes against
		 * the index only scan semantics.
		 */
		if (shardKeyRestrictInfo != NULL &&
			(!replaceContext->plannerOrderByData.isShardKeyEqualityOnUnsharded ||
			 shardKeyRestrictInfo !=
			 replaceContext->plannerOrderByData.shardKeyEqualityExpr))
		{
			return false;
		}
	}

	return true;
}


static bool
IndexClausesSupportIndexOnlyScan(IndexPath *indexPath,
								 RelOptInfo *rel,
								 ReplaceExtensionFunctionContext *replaceContext,
								 const IndexOnlyScanMultiKeyState *multiKeyState)
{
	bytea *indexOptions = indexPath->indexinfo->opclassoptions != NULL ?
						  indexPath->indexinfo->opclassoptions[0] : NULL;
	if (indexOptions == NULL)
	{
		return false;
	}

	ListCell *clauseCell;
	foreach(clauseCell, indexPath->indexclauses)
	{
		IndexClause *clause = (IndexClause *) lfirst(clauseCell);

		if (!IndexClauseIsValidForIndexOnlyScan(clause, indexOptions, multiKeyState))
		{
			return false;
		}
	}

	int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS] = { 0 };
	ListCell *rinfoCell;
	foreach(rinfoCell, indexPath->indexinfo->indrestrictinfo)
	{
		RestrictInfo *baseRestrictInfo = (RestrictInfo *) lfirst(rinfoCell);

		const RestrictInfo *shardKeyRestrictInfo = NULL;

		/* at the planner layer these are trimmed out so we shouldn't see them for index only scan here. */
		bool *hasShardKeyQualIgnore = NULL;
		if (!IndexRestrictInfoSupportIndexOnlyScan(baseRestrictInfo, indexOptions,
												   &shardKeyRestrictInfo, NULL,
												   hasShardKeyQualIgnore, multiKeyState,
												   perPathMultiKeyQualsCount))
		{
			return false;
		}

		/* if we have a shard key value filter we can only do index only scan for unsharded for RUM indexes because if it is sharded the shard key value needs to be evaluated at runtime and that goes against
		 * the index only scan semantics.
		 */
		if (shardKeyRestrictInfo != NULL &&
			(!replaceContext->plannerOrderByData.isShardKeyEqualityOnUnsharded ||
			 shardKeyRestrictInfo !=
			 replaceContext->plannerOrderByData.shardKeyEqualityExpr))
		{
			return false;
		}
	}

	/* All indexclauses are covered by the index and are not lossy operators. */
	return true;
}


static pgbson *
TryExtractPgbsonFromConst(Expr *expr)
{
	if (!IsA(expr, Const))
	{
		return NULL;
	}

	Const *constExpr = (Const *) expr;
	if (!(constExpr->consttype == BsonTypeId() || constExpr->consttype ==
		  DocumentDBCoreBsonTypeId()) || constExpr->constisnull)
	{
		return NULL;
	}

	return DatumGetPgBson(constExpr->constvalue);
}


/* Returns the field path from a constant BSON expression, or NULL if not applicable. */
static const char *
TryExtractFieldPathFromConst(Expr *expr)
{
	pgbson *pathBson = TryExtractPgbsonFromConst(expr);
	if (pathBson == NULL)
	{
		return NULL;
	}

	pgbsonelement pathElement;
	if (!TryGetSinglePgbsonElementFromPgbson(pathBson, &pathElement))
	{
		return NULL;
	}

	if (pathElement.bsonValue.value_type == BSON_TYPE_UTF8)
	{
		if (pathElement.bsonValue.value.v_utf8.len < 2 ||
			pathElement.bsonValue.value.v_utf8.str[0] != '$' ||
			pathElement.bsonValue.value.v_utf8.str[1] == '$')
		{
			/* must be "$fieldName"; reject non-field-path values and
			 * "$$" system variables like $$NOW, $$CLUSTER_TIME, etc. */
			return NULL;
		}

		/* Strip off the leading '$' to get the raw field path. */
		return pathElement.bsonValue.value.v_utf8.str + 1;
	}
	else if (pathElement.bsonValue.value_type == BSON_TYPE_DOCUMENT)
	{
		pgbsonelement docElement;
		if (TryGetSingleFieldPathFromBsonValue(&pathElement.bsonValue,
											   &docElement))
		{
			/* Strip off the leading '$' to get the raw field path. */
			return docElement.bsonValue.value.v_utf8.str + 1;
		}

		return NULL;
	}

	return NULL;
}


static inline bool
IsCollatedIndexPath(const IndexOptInfo *indexInfo)
{
	const char *indexCollation = NULL;
	uint32_t indexCollationLength = 0;
	Get_Index_Collation_Option(
		(BsonGinIndexOptionsBase *) indexInfo->opclassoptions[0],
		collation, indexCollation, indexCollationLength);

	return IsCollationValid(indexCollation);
}


static inline bool
IsFieldPathCoveredByIndex(const char *fieldPath, IndexOptInfo *indexInfo,
						  const IndexOnlyScanMultiKeyState *multiKeyState)
{
	int8_t sortDirectionIgnored = 0;
	int32_t colNum = GetCompositeOpClassColumnNumber(
		fieldPath,
		indexInfo->opclassoptions[0], /*[0] because there's only one column indexed (Document)*/
		&sortDirectionIgnored);

	/* Covered only when the column is in the index AND provably non-multi-key: a
	 * multi-key column is lossy and a target reading it cannot be index-only. */
	return GetIndexColumnMultiKeyStatus(multiKeyState, colNum) ==
		   IndexMultiKeyStatus_HasNoArrays;
}


/* Strips any RelabelType nodes from the expression, returning the underlying expression. */
static Expr *
StripRelabels(Expr *expr)
{
	while (expr != NULL && IsA(expr, RelabelType))
	{
		expr = (Expr *) ((RelabelType *) expr)->arg;
	}

	return expr;
}


/* Returns the sort path from a constant BSON expression, or NULL if not applicable. */
static const char *
TryExtractSortPathFromConst(Expr *expr)
{
	pgbson *sortBson = TryExtractPgbsonFromConst(expr);
	if (sortBson == NULL)
	{
		return NULL;
	}

	/* Unlike field paths, sort paths are not prefixed with a $.*/
	pgbsonelement sortElement;
	PgbsonToSinglePgbsonElement(sortBson, &sortElement);
	return sortElement.path;
}


static bool
IsProjectionCoveredByIndex(Expr *expr, const FieldCoverageState *state)
{
	if (state->indexHasCollation)
	{
		return false;
	}

	pgbson *projectBson = TryExtractPgbsonFromConst(expr);
	if (projectBson == NULL)
	{
		return false;
	}

	bool isIdProjectedByDefault = true;
	bool checkFixedInteger = false;
	bool hasInclusion = false;
	bson_iter_t bsonIter;
	PgbsonInitIterator(projectBson, &bsonIter);

	while (bson_iter_next(&bsonIter))
	{
		const char *fieldPath = bson_iter_key(&bsonIter);
		const bson_value_t *bsonValue = bson_iter_value(&bsonIter);

		/*
		 * Expression projections cannot be reasoned about for coverage.
		 * TODO: projections like: {a: { b: 1 }} are completely valid, we should consider those.
		 */
		if (!IsBsonValue64BitInteger(bsonValue, checkFixedInteger))
		{
			return false;
		}

		bool isIdProjection = strcmp(fieldPath, "_id") == 0;
		bool isExclusion = BsonValueAsInt64(bsonValue) == 0;

		if (isIdProjection)
		{
			/* If _id: 1, we will check as part of walking the spec. If _id: 0,
			 * it is not projected by default. */
			isIdProjectedByDefault = false;

			/* The only exclusion we can have such that an index only scan can work is _id: 0. */
			if (isExclusion)
			{
				continue;
			}
		}
		else if (isExclusion)
		{
			/* If we have a non _id exclusion we can just bail, since projection doesn't allow mixed inclusion and exclusion for non id fields. */
			return false;
		}

		hasInclusion = true;

		if (!IsFieldPathCoveredByIndex(fieldPath, state->indexInfo,
									   state->multiKeyState))
		{
			return false;
		}
	}

	/* Pure-exclusion projections (e.g { _id: 0 }) need to read every other field, which we
	 * cannot reason about - no IOS. */
	if (!hasInclusion)
	{
		return false;
	}

	if (isIdProjectedByDefault &&
		!IsFieldPathCoveredByIndex("_id", state->indexInfo, state->multiKeyState))
	{
		return false;
	}

	return true;
}


static bool
IsSortPathFunctionOid(Oid oid)
{
	if (oid == BsonOrderByFunctionOid() ||
		oid == BsonOrderByWithCollationFunctionOid() ||
		oid == BsonOrderByIndexFunctionOid() ||
		oid == BsonOrderByIndexReverseFunctionOid())
	{
		return true;
	}

	if (IsClusterVersionAtleast(DocDB_V0, 110, 0) &&
		oid == BsonOrderByIndexWithCollationFunctionOid())
	{
		return true;
	}

	if (IsClusterVersionAtleast(DocDB_V0, 111, 0) &&
		oid == BsonOrderByIndexWithCollationReverseFunctionOid())
	{
		return true;
	}

	return false;
}


inline static bool
IsExpressionPathFunctionOid(Oid oid)
{
	return oid == BsonExpressionGetFunctionOid() ||
		   oid == BsonExpressionGetWithLetFunctionOid() ||
		   oid == BsonExpressionGetWithLetAndCollationFunctionOid();
}


inline static bool
IsProjectFunctionOid(Oid oid)
{
	return oid == BsonDollarProjectFunctionOid() ||
		   oid == BsonDollarProjectWithLetFunctionOid() ||
		   oid == BsonDollarProjectWithLetAndCollationFunctionOid() ||
		   oid == BsonDollarProjectFindFunctionOid() ||
		   oid == BsonDollarProjectFindWithLetFunctionOid() ||
		   oid == BsonDollarProjectFindWithLetAndCollationFunctionOid();
}


/* tree_walker_callback that recursively checks if all field paths in the tree are covered by the index.
 * Returns true to exit early if any uncovered path is found. */
static bool
CheckFieldCoverage(Node *node, void *context)
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	FieldCoverageState *state = (FieldCoverageState *) context;

	if (node == NULL)
	{
		return false;
	}

	/* We need to check Aggrefs in addition to functions because they may have a field path directly under the Aggref, not inside a FuncExpr. */
	if (IsA(node, Aggref))
	{
		/* There are two shapes of aggregates:
		 *  1. The child node is a FuncExpr
		 *  2. The field path is directly on the Aggref args
		 *
		 *  We try to find a direct Var(document) and a BSON const.
		 *  If we can't find it, we are probably in case one, so we recurse to the FuncExpr.
		 *  If we find it, we check if the field path is covered by the index. If not, we can mark the field coverage as uncovered and abort.
		 */

		const char *fieldPath = NULL;
		bool sawDocumentVar = false;
		bool sawEmptyBsonConst = false;

		Aggref *aggref = (Aggref *) node;
		ListCell *aggArgCell;

		foreach(aggArgCell, aggref->args)
		{
			Expr *argExpr = StripRelabels(((TargetEntry *) lfirst(aggArgCell))->expr);
			if (IsA(argExpr, Var) &&
				IsCurrentScanDocumentVar((Var *) argExpr, state->root,
										 state->expectedRti))
			{
				sawDocumentVar = true;
				continue;
			}

			/* Detect placeholder empty-BSON Consts emitted by
			 * GetDocumentExprForGroupAccumulatorValue() when the accumulator
			 * expression is a constant (e.g., $sum: 1). These carry no field
			 * reference, so they don't disqualify the aggregate from IOS.
			 */
			if (IsA(argExpr, Const))
			{
				pgbson *constBson = TryExtractPgbsonFromConst(argExpr);
				if (constBson != NULL && IsPgbsonEmptyDocument(constBson))
				{
					sawEmptyBsonConst = true;
					continue;
				}
			}

			/* Currently, we only handle aggregate functions with two arguments, and one field path. */
			if (fieldPath == NULL)
			{
				fieldPath = TryExtractFieldPathFromConst(argExpr);
			}
		}

		Assert(!(sawEmptyBsonConst && fieldPath != NULL));
		Assert(!(sawDocumentVar && sawEmptyBsonConst));

		if (sawDocumentVar && fieldPath != NULL)
		{
			if (state->indexHasCollation ||
				!IsFieldPathCoveredByIndex(fieldPath, state->indexInfo,
										   state->multiKeyState))
			{
				/* Field path is not in this index so we can't do index-only. */
				state->hasUncoveredField = true;
				return true; /* abort the walk early */
			}

			return false; /* Type 2 agg handled; don't recurse */
		}

		/* Constant-valued accumulator (e.g., $sum: 1): the
		 * accumulator expression was constant-folded by
		 * GetDocumentExprForGroupAccumulatorValue() to an empty BSON Const,
		 * and the document Var is unused. There is no field reference to
		 * cover, so this aggregate is safe for index-only scan.
		 */
		if (sawEmptyBsonConst && fieldPath == NULL)
		{
			return false; /* Type 2 agg with constant operand; don't recurse */
		}

		return expression_tree_walker(node, CheckFieldCoverage, context); /* Type 1 agg; recurse to inner Func */
	}

	if (IsA(node, FuncExpr))
	{
		FuncExpr *funcExpr = (FuncExpr *) node;

		if (funcExpr->funcid == DocumentDBCoreBsonToBsonFunctionOId())
		{
			/* This is a wrapper function. */
			return expression_tree_walker(node, CheckFieldCoverage, context);
		}

		/* Check if the first argument is the document Var and the second argument is a constant path. */
		if (list_length(funcExpr->args) >= 2)
		{
			bool enableIndexOnlyScanForFindProject =
				ShouldEnableIndexOnlyScanForFindProject();
			Expr *firstArg = StripRelabels(linitial(funcExpr->args));
			Expr *secondArg = StripRelabels(lsecond(funcExpr->args));
			if (IsA(firstArg, Var) && IsCurrentScanDocumentVar((Var *) firstArg,
															   state->root,
															   state->expectedRti))
			{
				const char *fieldPath = NULL;

				if (IsSortPathFunctionOid(funcExpr->funcid))
				{
					fieldPath = TryExtractSortPathFromConst(secondArg);
				}
				else if (IsExpressionPathFunctionOid(funcExpr->funcid))
				{
					fieldPath = TryExtractFieldPathFromConst(secondArg);
				}
				else if (IsProjectFunctionOid(funcExpr->funcid))
				{
					bool isProjectionCoveredByIndex = IsProjectionCoveredByIndex(
						secondArg, state);

					if (isProjectionCoveredByIndex && !enableIndexOnlyScanForFindProject)
					{
						/* Covered but feature off: count the candidate, but leave
						 * the target uncovered so we don't do the index-only scan. */
						ReportFeatureUsage(
							FEATURE_INDEX_ONLY_SCAN_FOR_FIND_PROJECT_CANDIDATE);
						state->hasUncoveredField = true;
						return true;
					}

					state->hasUncoveredField = !isProjectionCoveredByIndex;
					return state->hasUncoveredField;
				}
				else if ((funcExpr->funcid == BsonDistinctUnwindFunctionOid() ||
						  funcExpr->funcid ==
						  BsonDistinctUnwindWithCollationFunctionOid()) &&
						 IsA(secondArg, Const))
				{
					Const *constArg = (Const *) secondArg;
					if (constArg->constisnull)
					{
						/* If the constant is null, we can't do index-only scan. */
						state->hasUncoveredField = true;
						return true;
					}

					fieldPath = TextDatumGetCString(constArg->constvalue);
				}
				else
				{
					/* To be safe, err on the side of not using index-only scan when the function is not recognized. */
					state->hasUncoveredField = true;
					return true;
				}

				if (fieldPath == NULL || state->indexHasCollation ||
					!IsFieldPathCoveredByIndex(fieldPath, state->indexInfo,
											   state->multiKeyState))
				{
					/* Path is not in this index so we can't do index-only. */
					state->hasUncoveredField = true;
					return true; /* abort the walk early */
				}

				return false;
			}
		}
	}

	if (IsA(node, Var))
	{
		/* If there's a Var node, that means there's a reference to a field that's not covered by the index. */
		state->hasUncoveredField = true;
		return true; /* abort the walk early */
	}

	return expression_tree_walker(node, CheckFieldCoverage, context);
}


/*
 * Returns true if all targets in the query are covered by the index.
 *
 * A target is considered covered by the index when every field it reference is either:
 *   1. a constant-only expression (e.g., $count), or
 *   2. a document field extraction of the form bson_expression_get(document, path) where 'path' is a
 *      constant string that matches a field path in the index.
 *
 * If any target contains a field reference outside those covered shapes, the function returns false.
 */
static bool
AreAllTargetsCoveredByIndex(PlannerInfo *root, IndexOptInfo *indexInfo,
							const IndexOnlyScanMultiKeyState *multiKeyState)
{
	FieldCoverageState state = {
		.hasUncoveredField = false,
		.indexInfo = indexInfo,
		.expectedRti = indexInfo->rel->relid,
		.root = root,
		.indexHasCollation = IsCollatedIndexPath(indexInfo),
		.multiKeyState = multiKeyState
	};

	ListCell *cell;
	foreach(cell, root->processed_tlist) /* for each target in the query... */
	{
		TargetEntry *targetEntry = (TargetEntry *) lfirst(cell);
		CheckFieldCoverage((Node *) targetEntry->expr, &state);

		if (state.hasUncoveredField)
		{
			return false;
		}
	}

	return true;
}


static bool
IsQueryEligibleForIndexOnlyScan(PlannerInfo *root, Index scanRti, bool *hasDocumentVar)
{
	if (root->hasJoinRTEs)
	{
		return false;
	}

	ProjectionVarQueryState projectionState = {
		.hasDocumentVar = false,
		.hasNonDocumentVar = false,
		.hasQuery = false,
		.root = root,
		.scanRti = scanRti
	};
	expression_tree_walker((Node *) root->processed_tlist,
						   ProjectionReferencesDocumentVarOrQuery,
						   &projectionState);

	if (projectionState.hasDocumentVar)
	{
		if (hasDocumentVar != NULL)
		{
			*hasDocumentVar = true;
		}
	}

	if (projectionState.hasQuery)
	{
		/* If there are subqueries in the projection,
		 * we can't do index only scans because we can't cover the projection. */
		return false;
	}

	if (projectionState.hasNonDocumentVar)
	{
		/* If there are non-document variables in the projection, we can't do index only scans. */
		return false;
	}

	return true;
}


/*
 * Applies the index-only-scan multi-key + truncation gate using already-read
 * composite opclass metadata, and returns whether the index is still a viable
 * index-only-scan candidate (subject to the caller's clause/coverage checks).
 *
 * Outputs the index's multi-key state for the caller's per-column gating. A
 * multi-key index is only a candidate when per-path tracked; otherwise the whole
 * index must be non-multi-key. When the metadata is tracked (Full) the truncation
 * status is taken from it; otherwise CompositeIndexSupportsIndexOnlyScan reads it.
 *
 * metadata->isMultiKey is trustworthy only when the metadata was actually read
 * (Full or Partial): in both cases a false value means no column is multi-key (the
 * global multi-key bit is set whenever any per-path bit is). A None result means
 * the multi-key status is unknown, so we cannot safely do an index-only scan and
 * the multiKeyState is left unpopulated.
 */
static bool
IsCompositeIndexOnlyScanCandidate(const IndexOptInfo *indexInfo,
								  const CompositeOpClassMetadataInfo *metadata,
								  CompositeOpClassMetadataReadResult metadataResult,
								  IndexOnlyScanMultiKeyState *multiKeyState)
{
	/* Without a metadata read the multi-key status is unknown -- err safe. */
	if (metadataResult == CompositeOpClassMetadataReadResult_None)
	{
		return false;
	}

	bool hasPerPathMetadata = metadataResult == CompositeOpClassMetadataReadResult_Full;

	multiKeyState->isMultiKeyIndex = metadata->isMultiKey;
	multiKeyState->multiKeyPathBitMask = metadata->multiKeyPathBitMask;
	multiKeyState->isPerPathMultiKeyTracked = hasPerPathMetadata;

	/* A multi-key index is only a candidate when per-path tracking gates each
	 * referenced column; otherwise the whole index must be non-multi-key. */
	if (multiKeyState->isMultiKeyIndex && !multiKeyState->isPerPathMultiKeyTracked)
	{
		return false;
	}

	/* Truncated terms are never full fidelity and block index only scan. When the
	 * metadata is tracked we already know it; otherwise let the structural check
	 * read it.
	 * If this was to change, please clean up ExprIsValidForIndexOnlyScan which assumes
	 * that truncated indexes are skipped for index only scans.
	 */
	if (hasPerPathMetadata && metadata->hasTruncation)
	{
		return false;
	}

	return CompositeIndexSupportsIndexOnlyScan(indexInfo, hasPerPathMetadata);
}


/*
 * Enables native IOS for eligible indexes and returns any extra clause for native clause matching.
 */
static Expr *
EvaluateIndexForIndexOnlyScan(SupportRequestIndexCondition *req)
{
	IndexOptInfo *indexInfo = req->index;
	if (!enable_indexonlyscan ||
		!IsQueryEligibleForIndexOnlyScan(req->root, indexInfo->rel->relid, NULL))
	{
		return NULL;
	}

	IndexOnlyScanMultiKeyState multiKeyState = { 0 };
	CompositeOpClassMetadataInfo indexMetadata = { 0 };
	CompositeOpClassMetadataReadResult metadataResult =
		TryGetCompositeOpClassMetadataInfo(indexInfo->indexoid, NoLock, &indexMetadata);

	if (!IsCompositeIndexOnlyScanCandidate(indexInfo, &indexMetadata, metadataResult,
										   &multiKeyState))
	{
		return NULL;
	}

	if (!AreAllTargetsCoveredByIndex(req->root, indexInfo, &multiKeyState))
	{
		return NULL;
	}

	ListCell *cell;
	int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS] = { 0 };
	const RestrictInfo *shardKeyRestrictInfo = NULL;
	int64 shardKeyValue = 0;
	bool hasShardKeyQual = false;
	List *newIndexRestrictInfo = NIL;
	FuncExpr *indexHint = NULL;
	foreach(cell, indexInfo->indrestrictinfo)
	{
		CHECK_FOR_INTERRUPTS();
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		if (!IndexRestrictInfoSupportIndexOnlyScan(rinfo, indexInfo->opclassoptions[0],
												   &shardKeyRestrictInfo, &shardKeyValue,
												   &hasShardKeyQual, &multiKeyState,
												   perPathMultiKeyQualsCount))
		{
			return NULL;
		}

		/* Use the document equivalent so native IOS checks do not require object_id. */
		if (IsA(rinfo->clause, FuncExpr))
		{
			FuncExpr *funcExpr = (FuncExpr *) rinfo->clause;
			if (IsShardKeyQualExpr(rinfo->clause))
			{
				/*
				 * Exclude the marker from indrestrictinfo so its shard_key_value
				 * Var does not block an otherwise covered IndexOnlyScan.
				 */
				continue;
			}
			else if (funcExpr->funcid == BsonIndexHintFunctionOid())
			{
				indexHint = funcExpr;
			}
			else
			{
				Expr *rewritten = TryRewriteObjectIndexRestrictionInfoFuncExpr(
					(FuncExpr *) rinfo->clause);
				if (rewritten != NULL)
				{
					RestrictInfo *rewrittenInfo = palloc(sizeof(RestrictInfo));
					memcpy(rewrittenInfo, rinfo, sizeof(RestrictInfo));
					rewrittenInfo->clause = rewritten;
					rinfo = rewrittenInfo;
				}
			}
		}

		newIndexRestrictInfo = lappend(newIndexRestrictInfo, rinfo);
	}

	if (hasShardKeyQual && shardKeyRestrictInfo != NULL)
	{
		/*
		 * Covered BSON quals subsume this shard_key_value RestrictInfo.
		 * Remove it from indrestrictinfo so the native IndexOnlyScan check
		 * does not require the heap's shard_key_value column.
		 */
		newIndexRestrictInfo = list_delete_ptr(newIndexRestrictInfo,
											   (void *) shardKeyRestrictInfo);
	}
	else if (shardKeyRestrictInfo != NULL)
	{
		Oid relationOid = planner_rt_fetch(indexInfo->rel->relid, req->root)->relid;
		uint64 collectionId = 0;
		bool requireShardTable = false;
		if (!TryGetCollectionIdByRelationOid(relationOid, &collectionId,
											 requireShardTable))
		{
			return NULL;
		}

		/* We can only do unsharded because when sharded the shard key value is not present on the RUM _id index. */
		if ((int64) collectionId != shardKeyValue)
		{
			return NULL;
		}

		/* Native predicate processing has finished; remove only the redundant routing qual. */
		newIndexRestrictInfo = list_delete_ptr(newIndexRestrictInfo,
											   (void *) shardKeyRestrictInfo);
	}

	/* Add $exists: true for sparse hinted indexes that might get index only scan by the native planner.
	 * TODO: expand this to add a fullscan expr for indexes that are not sparse and for fully covered IDXOS with no quals. i.e, an unfiltered covered projection.
	 */
	Expr *indexCondition = NULL;
	if (indexHint != NULL)
	{
		Node *sparseNode = lfourth(indexHint->args);
		if (!IsA(sparseNode, Const) || ((Const *) sparseNode)->constisnull)
		{
			return NULL;
		}

		if (DatumGetBool(((Const *) sparseNode)->constvalue))
		{
			/*
			 * Avoid a catalog name lookup per candidate: the relation path-list hook
			 * enforces the hint and discards nonmatching paths. Use this candidate's
			 * opclass options to build its inclusion bound.
			 */
			bool isWildCardIndex = false;
			const char *firstIndexPath = GetFirstPathFromIndexOptionsIfApplicable(
				indexInfo->opclassoptions[0], &isWildCardIndex);
			if (firstIndexPath == NULL || isWildCardIndex)
			{
				return NULL;
			}

			indexCondition = (Expr *) CreateExistsTrueOpExpr(linitial(indexHint->args),
															 firstIndexPath,
															 strlen(firstIndexPath));
		}
	}

	indexInfo->indrestrictinfo = newIndexRestrictInfo;
	indexInfo->canreturn[0] = true;
	return indexCondition;
}


/*
 * Check whether we can handle index scans as index only scans.
 * This is possible if:
 * 1) The query is against a base table
 * 2) There are no joins
 * 3) Projection is covered (Today this requires projection to be a constant but
 *    this can be extended in the future)
 * 4) Filters are covered by the index.
 * 5) The index filters are are not lossy operators.
 * 6) The index is a composite index.
 */
void
ConsiderIndexOnlyScan(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
					  Index rti, ReplaceExtensionFunctionContext *context)
{
	if (rte->rtekind != RTE_RELATION || !enable_indexonlyscan)
	{
		return;
	}

	bool hasDocumentVar = false;
	if (!IsQueryEligibleForIndexOnlyScan(root, rti, &hasDocumentVar))
	{
		return;
	}

	if (rel->pathlist == NIL)
	{
		/* No paths to consider */
		return;
	}

	List *addedPaths = NIL;
	List *addedPartialPaths = NIL;
	ListCell *cell;
	foreach(cell, rel->pathlist)
	{
		bool isBitmapPath = false;
		Path *path = (Path *) lfirst(cell);
		if (path->pathtype == T_SeqScan)
		{
			/* The bson_indexopt_scan might cause unfiltered queries to not consider an indexonlyscan on btree because it references the document var as a func arg. */
			if (!hasDocumentVar && IsNativePlannerIndexOnlyScanEnabled())
			{
				AddPrimaryKeyIndexOnlyScanPaths(root, rel, &addedPaths,
												&addedPartialPaths);
			}

			continue;
		}

		if (IsA(path, BitmapHeapPath))
		{
			BitmapHeapPath *bitmapPath = (BitmapHeapPath *) path;

			if (IsA(bitmapPath->bitmapqual, IndexPath))
			{
				/* In this case, the bitmap path is based on an index path (e.g., BitmapHeapPath->IndexPath on index),
				 * and we may be able to remove the BitmapHeapPath*/
				path = (Path *) bitmapPath->bitmapqual;
				isBitmapPath = true;
			}
		}

		if (!IsA(path, IndexPath))
		{
			continue;
		}

		bool isBtreeIndex = false;
		IndexPath *indexPath = (IndexPath *) path;

		if (indexPath->path.pathtype == T_IndexOnlyScan)
		{
			/* Already an index only scan if it is under a bitmap heap scan, we try to cost it and add it
			 * to let the planner decide whether promoting the index only scan is better or not. */
			if (isBitmapPath)
			{
				bool partialPath = false;
				double loopCount = 1.0;
				cost_index(indexPath, root, loopCount, partialPath);
				addedPaths = lappend(addedPaths, indexPath);
			}

			continue;
		}

		if (IsBtreePrimaryKeyIndex(indexPath->indexinfo))
		{
			if (hasDocumentVar || !ForceIndexOnlyScanIfAvailable)
			{
				continue;
			}

			isBtreeIndex = true;
			bool hasOtherQuals = false;
			IndexPath *modified = TrimIndexRestrictInfoForBtreePath(root, indexPath,
																	&hasOtherQuals);
			if (hasOtherQuals)
			{
				/* Not modified or has non _id quals - skip */
				continue;
			}

			if (modified == indexPath)
			{
				indexPath = palloc(sizeof(IndexPath));
				memcpy(indexPath, modified, sizeof(IndexPath));
			}
			else
			{
				indexPath = modified;
			}
		}
		else
		{
			if (!ForceIndexOnlyScanIfAvailable)
			{
				/* Only convert on the planner if we want to force it. */
				continue;
			}

			if (indexPath->indexinfo->nkeycolumns < 1 ||
				!IsOrderBySupportedOnOpClass(indexPath->indexinfo->relam,
											 indexPath->indexinfo->opfamily[0]))
			{
				continue;
			}

			IndexOnlyScanMultiKeyState multiKeyState = { 0 };
			CompositeOpClassMetadataInfo indexMetadata = { 0 };
			CompositeOpClassMetadataReadResult metadataResult =
				TryGetCompositeOpClassMetadataInfo(indexPath->indexinfo->indexoid,
												   NoLock, &indexMetadata);
			if (!IsCompositeIndexOnlyScanCandidate(indexPath->indexinfo, &indexMetadata,
												   metadataResult,
												   &multiKeyState))
			{
				continue;
			}

			if (!IndexClausesSupportIndexOnlyScan(indexPath, rel, context,
												  &multiKeyState))
			{
				continue;
			}

			if (!AreAllTargetsCoveredByIndex(root, indexPath->indexinfo, &multiKeyState))
			{
				continue;
			}
		}

		/* we need to copy the index path and set it as index only scan.
		 * Also we need to set canreturn to true so that postgres allows the index only scan path. */
		IndexPath *indexPathCopy;
		if (!isBtreeIndex)
		{
			indexPathCopy = makeNode(IndexPath);
			memcpy(indexPathCopy, indexPath, sizeof(IndexPath));

			indexPathCopy->indexinfo = palloc(sizeof(IndexOptInfo));
			memcpy(indexPathCopy->indexinfo, indexPath->indexinfo,
				   sizeof(IndexOptInfo));

			indexPathCopy->indexinfo->canreturn = palloc0(sizeof(bool) *
														  indexPathCopy->indexinfo->
														  ncolumns);
			indexPathCopy->indexinfo->canreturn[0] = true;
		}
		else
		{
			/* This is pre-copied by TrimIndexRestrictInfoForBtreePath */
			indexPathCopy = indexPath;
		}

		indexPathCopy->path.pathtype = T_IndexOnlyScan;

		bool partialPath = false;
		double loopCount = 1.0;
		cost_index(indexPathCopy, root, loopCount, partialPath);

		addedPaths = lappend(addedPaths, indexPathCopy);
	}

	if (ForceIndexOnlyScanIfAvailable &&
		(list_length(addedPaths) > 0 || list_length(addedPartialPaths) > 0))
	{
		/* reset pathlist to only have these */
		rel->pathlist = addedPaths;
		rel->partial_pathlist = addedPartialPaths;
	}
	else
	{
		ListCell *pathsToAddCell;
		foreach(pathsToAddCell, addedPaths)
		{
			/* now add the new paths */
			Path *newPath = lfirst(pathsToAddCell);
			add_path(rel, newPath);
		}

		foreach(pathsToAddCell, addedPartialPaths)
		{
			Path *newPartialPath = lfirst(pathsToAddCell);
			add_partial_path(rel, newPartialPath);
		}

		list_free(addedPaths);
		list_free(addedPartialPaths);
	}
}


static void
AddPrimaryKeyIndexOnlyScanPaths(PlannerInfo *root, RelOptInfo *rel,
								List **paths, List **partialPaths)
{
	ListCell *cell;
	foreach(cell, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		if (!IsA(rinfo->clause, FuncExpr) ||
			!IsFuncExprTrimmable((FuncExpr *) rinfo->clause))
		{
			return;
		}
	}

	IndexOptInfo *primaryKeyInfo = GetPrimaryKeyIndexOptInfo(rel);
	if (primaryKeyInfo == NULL)
	{
		return;
	}

	bool indexOnly = true;
	bool partialPath = false;
	double loopCount = 1.0;
	IndexPath *indexPath = create_index_path(root, primaryKeyInfo, NIL, NIL, NIL, NIL,
											 ForwardScanDirection, indexOnly, NULL,
											 loopCount, partialPath);
	*paths = lappend(*paths, indexPath);

	if (rel->consider_parallel && indexPath->indexinfo->amcanparallel)
	{
		partialPath = true;
		IndexPath *parallelPath = create_index_path(root, indexPath->indexinfo,
													indexPath->indexclauses,
													indexPath->indexorderbys,
													indexPath->indexorderbycols,
													indexPath->path.pathkeys,
													indexPath->indexscandir,
													indexOnly, NULL, loopCount,
													partialPath);
		if (parallelPath->path.parallel_workers > 0)
		{
			*partialPaths = lappend(*partialPaths, parallelPath);
		}
	}
}


void
ConsiderBtreeOrderByPushdown(PlannerInfo *root, IndexPath *indexPath)
{
	bool isOrderById = false;
	bool hasGroupby = false;
	bool hasDistinct = false;
	List *sortDetails = GetSortDetails(root, indexPath->path.parent->relid, &hasGroupby,
									   &isOrderById, &hasDistinct);

	if (sortDetails == NIL || !isOrderById)
	{
		list_free_deep(sortDetails);
		return;
	}

	if (!IsValidIndexPathForIdOrderBy(indexPath, sortDetails))
	{
		list_free_deep(sortDetails);
		return;
	}

	/*
	 * We have a single sort and a primary key - consider if
	 * it is an _id pushdown.
	 */
	SortIndexInputDetails *sortDetailsInput = linitial(sortDetails);

	/* The shard equality fixes the leading primary-key column. */
	indexPath->path.pathkeys = list_make1(sortDetailsInput->sortPathKey);

	/* If the sort is descending, we need to scan the index backwards */
	if (SortPathKeyStrategy(sortDetailsInput->sortPathKey) == BTGreaterStrategyNumber)
	{
		indexPath->indexscandir = BackwardScanDirection;
	}

	list_free_deep(sortDetails);
}


/* Native-stats btree operator (*<, *<=, *=, *>=, *>) for a btree strategy. */
static Oid
NativeStatsBtreeOperatorForStrategy(int strategy)
{
	switch (strategy)
	{
		case BTLessStrategyNumber:
		{
			return BsonNativeStatsBtreeLessThanOperatorId();
		}

		case BTLessEqualStrategyNumber:
		{
			return BsonNativeStatsBtreeLessThanEqualOperatorId();
		}

		case BTEqualStrategyNumber:
		{
			return BsonNativeStatsBtreeEqualOperatorId();
		}

		case BTGreaterEqualStrategyNumber:
		{
			return BsonNativeStatsBtreeGreaterThanEqualOperatorId();
		}

		case BTGreaterStrategyNumber:
		{
			return BsonNativeStatsBtreeGreaterThanOperatorId();
		}

		default:
		{
			return InvalidOid;
		}
	}
}


/* Plain bson/bson btree operator for a btree strategy; inverts the swap above. */
static Oid
BsonComparisonBtreeOperatorForStrategy(int strategy)
{
	switch (strategy)
	{
		case BTLessStrategyNumber:
		{
			return BsonLessThanOperatorId();
		}

		case BTLessEqualStrategyNumber:
		{
			return BsonLessThanEqualOperatorId();
		}

		case BTEqualStrategyNumber:
		{
			return BsonEqualOperatorId();
		}

		case BTGreaterEqualStrategyNumber:
		{
			return BsonGreaterThanEqualOperatorId();
		}

		case BTGreaterStrategyNumber:
		{
			return BsonGreaterThanOperatorId();
		}

		default:
		{
			return InvalidOid;
		}
	}
}


/*
 * Transiently rewrites the bson/bson btree range quals of an index path to their
 * native-stats bson/bsonquery equivalents (toNativeStatsOperators = true) or back
 * (false). The native-stats operators carry the builtin scalar selectivity
 * estimators as RESTRICT, so clauselist_selectivity merges matching lower/upper
 * bounds into a single range instead of multiplying them independently.
 *
 * The rewrite is reverted after costing, so the executed plan is unchanged. Only
 * bson_btree_ops index columns are touched (skipping the shard_key_value qual),
 * and the RHS Const type is flipped bson<->bsonquery (binary-identical) to keep
 * the node well-formed.
 */
static bool
RemapObjectIdBtreeQualsForStats(IndexPath *path, bool toNativeStatsOperators)
{
	IndexOptInfo *indexInfo = path->indexinfo;
	Oid bsonBtreeOpFamily = BsonBtreeOpFamilyOid();
	Oid targetRightType = toNativeStatsOperators ? BsonQueryTypeId() : BsonTypeId();
	bool remappedAnyQual = false;
	ListCell *clauseCell;

	foreach(clauseCell, path->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, clauseCell);

		/* Only remap quals on a bson_btree_ops index column. */
		if (indexInfo->opfamily[iclause->indexcol] != bsonBtreeOpFamily)
		{
			continue;
		}

		ListCell *qualCell;

		foreach(qualCell, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, qualCell);
			if (!IsA(rinfo->clause, OpExpr))
			{
				continue;
			}

			OpExpr *opExpr = (OpExpr *) rinfo->clause;
			if (list_length(opExpr->args) != 2)
			{
				continue;
			}

			/* Map the current operator's btree strategy to the target operator. */
			int strategy = get_op_opfamily_strategy(opExpr->opno,
													bsonBtreeOpFamily);
			Oid mappedOperatorId = toNativeStatsOperators ?
								   NativeStatsBtreeOperatorForStrategy(strategy) :
								   BsonComparisonBtreeOperatorForStrategy(strategy);
			if (!OidIsValid(mappedOperatorId))
			{
				continue;
			}

			opExpr->opno = mappedOperatorId;
			remappedAnyQual = true;

			Node *rhsArg = (Node *) lsecond(opExpr->args);
			if (IsA(rhsArg, Const))
			{
				((Const *) rhsArg)->consttype = targetRightType;
			}
		}
	}

	return remappedAnyQual;
}


void
documentdb_btcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
						  Cost *indexStartupCost, Cost *indexTotalCost,
						  Selectivity *indexSelectivity, double *indexCorrelation,
						  double *indexPages)
{
	bool convertedToIndexOnlyScan = false;

	if (ShouldEnableOrderByIdOnCostFunction(root, path->path.parent) &&
		list_length(root->query_pathkeys) == 1)
	{
		ConsiderBtreeOrderByPushdown(root, path);
	}

	bool hasDocumentVar = false;
	if (enable_indexonlyscan &&
		IsQueryEligibleForIndexOnlyScan(root, path->path.parent->relid,
										&hasDocumentVar) &&
		!hasDocumentVar)
	{
		bool hasOtherQuals = false;
		IndexPath *modified = TrimIndexRestrictInfoForBtreePath(root, path,
																&hasOtherQuals);
		if (!hasOtherQuals)
		{
			*path = *modified;
			convertedToIndexOnlyScan = path->path.pathtype != T_IndexOnlyScan;
			path->path.pathtype = T_IndexOnlyScan;
		}

		if (modified != path)
		{
			/* Free if copy */
			pfree(modified);
		}
	}

	/*
	 * Swap in the native-stats operators when the relation has per-collection
	 * statistics, or as a fallback when btree-stats selectivity is enabled (a
	 * collection without RUM indexes has no registered stats but still has
	 * object_id histograms).
	 */
	bool remappedForStatsSelectivity = false;
	if (IsBtreeBsonSelectivityFromStatsEnabledForRelation(
			root, path->indexinfo->rel))
	{
		bool toStatsOperators = true;
		remappedForStatsSelectivity =
			RemapObjectIdBtreeQualsForStats(path, toStatsOperators);
	}

	btcostestimate(root, path, loop_count, indexStartupCost, indexTotalCost,
				   indexSelectivity, indexCorrelation, indexPages);

	if (remappedForStatsSelectivity)
	{
		bool toStatsOperators = false;
		RemapObjectIdBtreeQualsForStats(path, toStatsOperators);
	}

	if (convertedToIndexOnlyScan)
	{
		/*
		 * We convert this path to T_IndexOnlyScan inside the AM cost callback.
		 * At that point, PostgreSQL's cost_index() has already taken the is-index-only
		 * decision for this costing pass, so cost_index() does not apply its usual allvisfrac
		 * adjustment here. We apply the same visibility-fraction adjustment in this
		 * callback to approximate index-only scan costing for this pass.
		 */
		*indexSelectivity = *indexSelectivity * (1.0 - path->indexinfo->rel->allvisfrac);
	}

	if (EnableExtendedExplainPlans && EnableExplainScanIndexCosts)
	{
		RangeTblEntry *rte = planner_rt_fetch(path->indexinfo->rel->relid, root);
		RecordCostEstimateForIndex(path->indexinfo->indexoid, rte->relid,
								   *indexStartupCost,
								   *indexTotalCost, *indexSelectivity,
								   *indexCorrelation, *indexPages,
								   path->indexinfo->pages, path->indexinfo->tuples,
								   *indexSelectivity, 0, 0);
	}
}


inline static IndexClause *
BuildPointReadIndexClause(RestrictInfo *restrictInfo, int indexCol)
{
	IndexClause *iclause = makeNode(IndexClause);
	iclause->rinfo = restrictInfo;
	iclause->indexquals = list_make1(restrictInfo);
	iclause->lossy = false;
	iclause->indexcol = indexCol;
	iclause->indexcols = NIL;
	return iclause;
}


static List *
GetSortDetails(PlannerInfo *root, Index rti, bool *hasGroupby,
			   bool *isOrderById, bool *hasDistinctScan)
{
	List *sortDetails = NIL;
	ListCell *sortCell;
	bool hasOrderBy = false;
	bool hasDistinct = false;
	foreach(sortCell, root->query_pathkeys)
	{
		PathKey *pathkey = (PathKey *) lfirst(sortCell);
		if (pathkey->pk_eclass == NULL ||
			list_length(pathkey->pk_eclass->ec_members) != 1)
		{
			return NIL;
		}

		EquivalenceMember *member = linitial(pathkey->pk_eclass->ec_members);

		if (!IsA(member->em_expr, FuncExpr))
		{
			return NIL;
		}

		FuncExpr *func = (FuncExpr *) member->em_expr;
		Const *collationConst = NULL;
		bool isGroupByEntry = false;
		if (func->funcid == BsonOrderByFunctionOid())
		{
			if (hasDistinct)
			{
				return NIL;
			}

			hasOrderBy = true;
		}
		else if (EnableOrderByIndexTerm &&
				 (func->funcid == BsonOrderByIndexFunctionOid() ||
				  func->funcid == BsonOrderByIndexReverseFunctionOid()))
		{
			if (hasDistinct)
			{
				return NIL;
			}

			hasOrderBy = true;
		}
		else if ((EnableOrderByIndexTerm || EnableCollation) &&
				 (func->funcid == BsonOrderByIndexWithCollationFunctionOid() ||
				  func->funcid == BsonOrderByIndexWithCollationReverseFunctionOid()))
		{
			if (list_length(func->args) < 3)
			{
				return NIL;
			}

			Expr *thirdArg = lthird(func->args);
			if (IsA(thirdArg, RelabelType))
			{
				thirdArg = ((RelabelType *) thirdArg)->arg;
			}

			if (!IsA(thirdArg, Const))
			{
				return NIL;
			}

			Const *thirdConst = (Const *) thirdArg;
			if (thirdConst->constisnull || thirdConst->consttype != TEXTOID)
			{
				return NIL;
			}

			collationConst = thirdConst;
			if (hasDistinct)
			{
				return NIL;
			}

			hasOrderBy = true;
		}
		else if (IsExpressionPathFunctionOid(func->funcid))
		{
			/* Reject GROUP BY pathkey appearing after ORDER BY pathkeys;
			 * GROUP BY entries must form a leading prefix of the pathkey list. */
			if (hasOrderBy)
			{
				return NIL;
			}

			*hasGroupby = true;
			isGroupByEntry = true;
		}
		else if (func->funcid == DocumentDBCoreBsonToBsonFunctionOId())
		{
			Expr *firstArg = linitial(func->args);
			if (!IsA(firstArg, FuncExpr))
			{
				return NIL;
			}

			FuncExpr *firstArgFunc = (FuncExpr *) firstArg;
			if (firstArgFunc->funcid == BsonExpressionGetWithLetFunctionOid() ||
				firstArgFunc->funcid == BsonExpressionGetWithLetAndCollationFunctionOid())
			{
				func = firstArgFunc;
			}
			else
			{
				return NIL;
			}

			/* This is a special function that we allow for group by pushdown - it is used for the case
			 * where we have a group by with an expression that can be rewritten to a path and we want
			 * to be able to push down the path extraction to the index. We only allow this for group by
			 * because for order by we want to be more strict and only allow direct paths.
			 * Reject GROUP BY pathkey appearing after ORDER BY pathkeys;
			 * GROUP BY entries must form a leading prefix of the pathkey list.
			 */
			if (hasOrderBy)
			{
				return NIL;
			}

			*hasGroupby = true;
			isGroupByEntry = true;
		}
		else if (func->funcid == BsonDistinctUnwindFunctionOid() ||
				 func->funcid == BsonDistinctUnwindWithCollationFunctionOid())
		{
			/* Similar to $group case, reject if ORDER BY has already been seen */
			if (hasOrderBy)
			{
				return NIL;
			}

			hasDistinct = true;
			*hasDistinctScan = true;
			*hasGroupby = true;

			if (func->funcid == BsonDistinctUnwindWithCollationFunctionOid())
			{
				if (list_length(func->args) != 3)
				{
					return NIL;
				}

				Expr *thirdArg = lthird(func->args);
				if (IsA(thirdArg, RelabelType))
				{
					thirdArg = ((RelabelType *) thirdArg)->arg;
				}

				if (!IsA(thirdArg, Const))
				{
					return NIL;
				}

				Const *thirdConst = (Const *) thirdArg;
				if (thirdConst->constisnull || thirdConst->consttype != TEXTOID)
				{
					return NIL;
				}

				collationConst = thirdConst;
			}
		}
		else
		{
			return NIL;
		}

		if (isGroupByEntry &&
			func->funcid == BsonExpressionGetWithLetAndCollationFunctionOid())
		{
			if (list_length(func->args) < 5)
			{
				return NIL;
			}

			Expr *fifthArg = list_nth(func->args, 4);
			if (IsA(fifthArg, RelabelType))
			{
				fifthArg = ((RelabelType *) fifthArg)->arg;
			}

			if (!IsA(fifthArg, Const))
			{
				return NIL;
			}

			Const *fifthConst = (Const *) fifthArg;
			if (fifthConst->constisnull || fifthConst->consttype != TEXTOID)
			{
				return NIL;
			}

			collationConst = fifthConst;
		}

		/* This is an order by function */
		Expr *firstArg = linitial(func->args);
		Expr *secondArg = lsecond(func->args);

		if (IsA(firstArg, RelabelType))
		{
			firstArg = ((RelabelType *) firstArg)->arg;
		}

		if (IsA(secondArg, RelabelType))
		{
			secondArg = ((RelabelType *) secondArg)->arg;
		}

		if (!IsA(firstArg, Var) || !IsA(secondArg, Const))
		{
			return NIL;
		}

		Var *firstVar = (Var *) firstArg;
		Const *secondConst = (Const *) secondArg;

		if (firstVar->varno != (int) rti ||
			firstVar->varattno != DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER ||
			(firstVar->vartype != BsonTypeId() && firstVar->vartype !=
			 DocumentDBCoreBsonTypeId()))
		{
			return NIL;
		}

		pgbsonelement sortElement;

		if (hasDistinct)
		{
			if (secondConst->consttype != TEXTOID || secondConst->constisnull)
			{
				return NIL;
			}

			sortElement.path = TextDatumGetCString(secondConst->constvalue);
			sortElement.pathLength = strlen(sortElement.path);
			sortElement.bsonValue.value_type = BSON_TYPE_INT32;
			sortElement.bsonValue.value.v_int32 = 1;

			secondConst = MakeBsonConst(PgbsonElementToPgbson(&sortElement));
		}
		else if ((secondConst->consttype != BsonTypeId() && secondConst->consttype !=
				  DocumentDBCoreBsonTypeId()) ||
				 secondConst->constisnull)
		{
			return NIL;
		}
		else
		{
			PgbsonToSinglePgbsonElement(
				DatumGetPgBson(secondConst->constvalue), &sortElement);
		}

		if (isGroupByEntry)
		{
			/* In the case of group by the expression would be { "": expr }
			 * Here we can push down to the index iff the expression is a path.
			 */
			const char *groupFieldPath = NULL;
			uint32_t groupFieldPathLen = 0;

			if (sortElement.bsonValue.value_type == BSON_TYPE_UTF8)
			{
				if (sortElement.bsonValue.value.v_utf8.len > 1 &&
					sortElement.bsonValue.value.v_utf8.str[0] == '$' &&
					sortElement.bsonValue.value.v_utf8.str[1] != '$')
				{
					groupFieldPath = sortElement.bsonValue.value.v_utf8.str + 1;
					groupFieldPathLen = sortElement.bsonValue.value.v_utf8.len - 1;
				}
			}
			else if (sortElement.bsonValue.value_type == BSON_TYPE_DOCUMENT)
			{
				pgbsonelement docElement;
				if (TryGetSingleFieldPathFromBsonValue(&sortElement.bsonValue,
													   &docElement))
				{
					groupFieldPath = docElement.bsonValue.value.v_utf8.str + 1;
					groupFieldPathLen = docElement.bsonValue.value.v_utf8.len - 1;
				}
			}

			if (groupFieldPath == NULL)
			{
				return NIL;
			}

			/* This is a valid path: Track the path in the sortElement to decide pushdown */
			sortElement.path = groupFieldPath;
			sortElement.pathLength = groupFieldPathLen;
			sortElement.bsonValue.value_type = BSON_TYPE_INT32;
			sortElement.bsonValue.value.v_int32 = SortPathKeyStrategy(pathkey) ==
												  BTGreaterStrategyNumber ? -1 : 1;
			pgbson *sortSpec = PgbsonElementToPgbson(&sortElement);

			/* Also rewrite the secondConst so that the Expr on the sort operator is correct */
			secondConst = makeConst(BsonTypeId(), -1, InvalidOid, -1, PointerGetDatum(
										sortSpec), false, false);
		}

		SortIndexInputDetails *sortDetailsInput =
			palloc0(sizeof(SortIndexInputDetails));
		sortDetailsInput->sortPath = sortElement.path;
		sortDetailsInput->sortPathKey = pathkey;
		sortDetailsInput->sortVar = (Expr *) firstVar;
		sortDetailsInput->sortDatum = (Expr *) secondConst;
		sortDetailsInput->funcOid = func->funcid;
		sortDetailsInput->collationConst = collationConst;
		sortDetailsInput->isGroupBy = isGroupByEntry;
		sortDetails = lappend(sortDetails, sortDetailsInput);

		*isOrderById = *isOrderById ||
					   (sortElement.pathLength == 3 && strcmp(sortElement.path, "_id") ==
						0);
	}

	return sortDetails;
}


static bool
IsQueryCollationCompatibleWithIndex(const char *queryCollation, bytea *indexOptions)
{
	const char *indexCollation = NULL;
	uint32_t indexCollationLength = 0;
	if (indexOptions != NULL)
	{
		Get_Index_Collation_Option((BsonGinIndexOptionsBase *) indexOptions, collation,
								   indexCollation, indexCollationLength);
	}

	bool queryHasCollation = IsCollationValid(queryCollation);
	bool indexHasCollation = IsCollationValid(indexCollation);
	if (!EnableCollationWithNonUniqueOrderedIndexes)
	{
		return !queryHasCollation && !indexHasCollation;
	}

	if (queryHasCollation != indexHasCollation)
	{
		return false;
	}

	if (!queryHasCollation)
	{
		return true;
	}

	return strcmp(queryCollation, indexCollation) == 0;
}


/*
 * Returns true when either the query (queryCollation) or the candidate index
 * (indexOptions) carries a collation. Callers use it to skip $expr/$lookup index
 * pushdown, which is not yet collation-aware.
 */
bool
IsCollationPresentOnQueryOrIndex(const char *queryCollation, bytea *indexOptions)
{
	if (IsCollationApplicable(queryCollation))
	{
		return true;
	}

	if (indexOptions != NULL)
	{
		const char *indexCollation = NULL;
		uint32_t indexCollationLength = 0;
		Get_Index_Collation_Option((BsonGinIndexOptionsBase *) indexOptions, collation,
								   indexCollation, indexCollationLength);
		if (IsCollationValid(indexCollation))
		{
			return true;
		}
	}

	return false;
}


static bool
IsValidIndexPathForIdOrderBy(IndexPath *indexPath, List *sortDetails)
{
	if (indexPath->indexinfo->relam != BTREE_AM_OID ||
		!IsBtreePrimaryKeyIndex(indexPath->indexinfo))
	{
		return false;
	}

	if (list_length(sortDetails) != 1)
	{
		return false;
	}

	/* We have a single sort and a primary key - consider if
	 * it is an _id pushdown.
	 */
	SortIndexInputDetails *sortDetailsInput = linitial(sortDetails);
	if (strcmp(sortDetailsInput->sortPath, "_id") != 0)
	{
		return false;
	}

	/* The primary key index has no collation, so we cannot honor a collation-
	 * aware sort by streaming results from this index when _id values would
	 * be compared as strings under that collation. */
	if (sortDetailsInput->collationConst != NULL)
	{
		return false;
	}

	/*
	 * We can push down the _id sort to the primary key index
	 * if and only if there's a shard_key equality.
	 * Support clauses can precede that equality during cost estimation.
	 * Index clauses are ordered by column, so only inspect the leading column.
	 */
	ListCell *cell;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *indexClause = lfirst(cell);
		if (indexClause->indexcol != 0)
		{
			return false;
		}

		if (IsOpExprShardKeyEquality(indexClause->rinfo->clause, NULL))
		{
			return true;
		}
	}

	return false;
}


void
ConsiderIndexOrderByPushdownForId(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
								  Index rti, ReplaceExtensionFunctionContext *context)
{
	/* In this path, we only consider order by pushdown for the PK index - so we only support
	 * having a single order by path key
	 */
	if (ShouldEnableOrderByIdOnCostFunction(root, rel) || list_length(
			root->query_pathkeys) != 1)
	{
		return;
	}

	if (rte->rtekind != RTE_RELATION)
	{
		return;
	}

	bool isOrderById = false;
	bool hasGroupby = false;
	bool hasDistinct = false;
	List *sortDetails = GetSortDetails(root, rti, &hasGroupby, &isOrderById,
									   &hasDistinct);

	if (sortDetails == NIL || !isOrderById)
	{
		list_free_deep(sortDetails);
		return;
	}

	List *pathsToAdd = NIL;
	ListCell *cell;
	bool hasIndexPaths = false;
	foreach(cell, rel->pathlist)
	{
		Path *path = lfirst(cell);

		if (IsA(path, BitmapHeapPath))
		{
			BitmapHeapPath *bitmapPath = (BitmapHeapPath *) path;

			if (IsA(bitmapPath->bitmapqual, IndexPath))
			{
				path = (Path *) bitmapPath->bitmapqual;
			}
		}

		if (IsA(path, CustomPath) &&
			context->hasDynamicStreamingContinuationScan)
		{
			/* In case of a custom path with streaming continuation,
			 * don't try to overwrite with order by paths.
			 */
			return;
		}

		if (!IsA(path, IndexPath))
		{
			continue;
		}

		IndexPath *indexPath = (IndexPath *) path;
		hasIndexPaths = true;
		if (!IsValidIndexPathForIdOrderBy(indexPath, sortDetails))
		{
			continue;
		}

		/* The shard equality fixes the leading primary-key column. */
		IndexPath *newPath = makeNode(IndexPath);
		memcpy(newPath, indexPath, sizeof(IndexPath));
		SortIndexInputDetails *sortDetailsInput = linitial(sortDetails);
		newPath->path.pathkeys = list_make1(sortDetailsInput->sortPathKey);

		/* If the sort is descending, we need to scan the index backwards */
		if (SortPathKeyStrategy(sortDetailsInput->sortPathKey) == BTGreaterStrategyNumber)
		{
			newPath->indexscandir = BackwardScanDirection;
		}

		/* Don't modify the list we're enumerating */
		pathsToAdd = lappend(pathsToAdd, newPath);
	}

	/* Special case: if there were no index paths and
	 * this is a single sort on the _id path, then we can
	 * add a new index path for the _id sort iff it's filtered on shard key.
	 * While we have a FullScan Expr for regular indexes, we don't for _id
	 * so instead we do that logic here.
	 */
	if (isOrderById && list_length(sortDetails) == 1 &&
		!hasIndexPaths && context->plannerOrderByData.shardKeyEqualityExpr != NULL)
	{
		SortIndexInputDetails *sortDetailsInput = linitial(sortDetails);

		/* The primary key index has no collation; skip the synthetic _id index
		 * path when the orderby is collation-aware so we don't return rows in
		 * the wrong order. */
		if (sortDetailsInput->collationConst != NULL)
		{
			list_free_deep(sortDetails);
			return;
		}

		IndexOptInfo *primaryKeyIndex = GetPrimaryKeyIndexOptInfo(rel);

		if (primaryKeyIndex != NULL)
		{
			ScanDirection scanDir =
				SortPathKeyStrategy(sortDetailsInput->sortPathKey) ==
				BTGreaterStrategyNumber ?
				BackwardScanDirection : ForwardScanDirection;
			IndexPath *primaryKeyPath = NULL;

			if (EnableBtreeOrderByWithFilters)
			{
				List *newIndexList = list_make1(primaryKeyIndex);

				List *oldRelPaths = rel->pathlist;
				List *oldIndexList = rel->indexlist;
				rel->pathlist = NIL;
				rel->indexlist = newIndexList;
				create_index_paths(root, rel);
				List *buildPaths = rel->pathlist;
				rel->pathlist = oldRelPaths;
				rel->indexlist = oldIndexList;

				if (list_length(buildPaths) > 0)
				{
					Path *bestPath = linitial(buildPaths);
					IndexPath *indexPath = NULL;
					if (IsA(bestPath, IndexPath))
					{
						indexPath = (IndexPath *) bestPath;
					}
					else if (IsA(bestPath, BitmapHeapPath))
					{
						BitmapHeapPath *bitmapPath = (BitmapHeapPath *) bestPath;
						if (IsA(bitmapPath->bitmapqual, IndexPath))
						{
							indexPath = (IndexPath *) bitmapPath->bitmapqual;
						}
					}

					if (indexPath != NULL &&
						indexPath->indexinfo == primaryKeyIndex)
					{
						if (list_length(indexPath->indexclauses) > 1)
						{
							bool hasNonIdFilters = false;
							indexPath = TrimIndexRestrictInfoForBtreePath(root, indexPath,
																		  &hasNonIdFilters);
						}

						primaryKeyPath = indexPath;
					}
				}
			}

			/* An unsharded collection's redundant shard-key qual may already
			 * be removed, leaving no indexable filters to regenerate a path. */
			if (primaryKeyPath == NULL)
			{
				IndexClause *shard_key_clause =
					BuildPointReadIndexClause(
						context->plannerOrderByData.shardKeyEqualityExpr, 0);
				List *indexClauses = list_make1(shard_key_clause);
				primaryKeyPath = create_index_path(
					root, primaryKeyIndex, indexClauses, NIL, NIL, NIL, scanDir, false,
					NULL,
					1, false);
			}

			primaryKeyPath->indexscandir = scanDir;
			primaryKeyPath->path.pathkeys = list_make1(sortDetailsInput->sortPathKey);
			pathsToAdd = lappend(pathsToAdd, primaryKeyPath);
		}
	}

	list_free_deep(sortDetails);

	foreach(cell, pathsToAdd)
	{
		/* now add the new paths */
		Path *newPath = lfirst(cell);
		add_path(rel, newPath);
	}
}


/*
 * Match callback for the $in-prefix de-duplication hash set. Two values are the
 * same iff they compare equal under CompareBsonValueAndType, which is the same
 * equality the per-child point scans recheck with. This is what determines
 * whether two children would return overlapping rows.
 */
static int
InPrefixDedupMatchFunc(const void *obj1, const void *obj2, Size objsize)
{
	bool isComparisonValidIgnore;
	return CompareBsonValueAndType((const bson_value_t *) obj1,
								   (const bson_value_t *) obj2,
								   &isComparisonValidIgnore);
}


/*
 * Hash callback for the $in-prefix de-duplication hash set.
 *
 * A hash set is only correct when match(a, b) implies hash(a) == hash(b). The
 * match callback above is CompareBsonValueAndType, which treats numeric values
 * that are equal across representations as the same (e.g. 1, 1.0 and
 * NumberLong(1), or a double and a decimal128 of the same value).
 *
 * HashBsonValueComparable already collapses integer-valued numbers across
 * representations, but for a non-integer double/decimal128 it hashes the raw
 * decimal encoding. Numerically-equal decimal128 cohorts (e.g. 1.5 vs 1.50) and
 * an equal double/decimal128 pair have different encodings, so they would hash
 * to different buckets, the match callback would never run, and the values
 * would not collapse, leaving overlapping per-child scans that emit duplicate
 * rows. Normalize such values to their double representation, which is identical
 * for equal values, before hashing. The conversion is the quiet variant so
 * decimal128 values outside the double range collapse to +/-Inf or 0 instead of
 * raising an error. The lossy projection only adds hash collisions, which the
 * match callback resolves; it never separates equal values.
 */
static uint32
InPrefixDedupHashFunc(const void *obj, Size objsize)
{
	const bson_value_t *value = (const bson_value_t *) obj;

	bool checkFixedInteger = true;
	if (BsonValueIsNumber(value) &&
		!IsBsonValue64BitInteger(value, checkFixedInteger))
	{
		bson_value_t normalizedValue = { 0 };
		normalizedValue.value_type = BSON_TYPE_DOUBLE;
		normalizedValue.value.v_double = BsonValueAsDoubleQuiet(value);
		return HashBsonValueComparable(&normalizedValue, 0);
	}

	return HashBsonValueComparable(value, 0);
}


/*
 * Creates the hash set used to de-duplicate $in values for the merge-sort
 * rewrite. It pairs CompareBsonValueAndType (the equality the children recheck
 * with) as the match callback with a numeric-value-consistent hash, so that all
 * values that would produce overlapping per-child scans collapse to one entry.
 */
static HTAB *
CreateInPrefixDedupHashSet(void)
{
	HASHCTL hashInfo = CreateExtensionHashCTL(
		sizeof(bson_value_t),
		sizeof(bson_value_t),
		InPrefixDedupMatchFunc,
		InPrefixDedupHashFunc);
	return hash_create("InPrefix Dollar In Dedup Hash Table", 32, &hashInfo,
					   DefaultExtensionHashFlags);
}


/*
 * Returns the composite-opclass column number (the logical bson-path position,
 * e.g. 0 for the leading indexed path) of a $in (@*=) index clause, or -1 if it
 * cannot be determined. clause->indexcol cannot be used for this: on a composite
 * index every clause shares the single "document" Postgres index column.
 */
static int32_t
GetInExprCompositeColumn(OpExpr *inExpr, void *opClassOptions)
{
	if (opClassOptions == NULL)
	{
		return -1;
	}

	if (list_length(inExpr->args) != 2)
	{
		return -1;
	}

	Expr *rhs = StripRelabels((Expr *) lsecond(inExpr->args));
	pgbson *inBson = TryExtractPgbsonFromConst(rhs);
	if (inBson == NULL)
	{
		return -1;
	}

	pgbsonelement inElement;
	PgbsonToSinglePgbsonElement(inBson, &inElement);
	int8_t sortDirIgnore = 0;

	/* inElement.path points at the NUL-terminated BSON key, so it can be passed
	 * straight to GetCompositeOpClassColumnNumber (which compares via strcmp)
	 * without an intermediate copy. */
	return GetCompositeOpClassColumnNumber(inElement.path, opClassOptions,
										   &sortDirIgnore);
}


/*
 * Deduplicates the right-hand bson array of a $in (@*=) composite-index OpExpr
 * (of the form { "<path>": [ v1, v2, ... ] }) and returns the number of unique
 * values, or -1 if the operand is not a usable constant array, carries a
 * non-simple collation, contains a regex/null member, or has more than
 * maxUniqueValues unique values -- the caller's remaining fan-out budget, beyond
 * which the rewrite is rejected anyway, so we abandon early. An empty array
 * returns 0.
 *
 * When valueConstsOut is non-NULL it is also filled with one bson Const per
 * unique value, each of the form { "<path>": vN } (the per-value point-equality
 * scans the rewrite builds). The cost-estimate marking pass passes NULL because
 * it needs only the unique count for the fan-out cap; skipping the Const
 * materialization there avoids building per-value nodes it never reads.
 *
 * Duplicate values are dropped because the MergeAppend has no cross-child
 * de-duplication, so a repeated entry would otherwise emit each matching
 * document once per repetition. Values that compare equal (including
 * numerically-equal values across types) collapse to one child, matching the
 * set semantics of $in; see the de-dup hash set below for how.
 */
static int
GetInPrefixPointValues(OpExpr *inExpr, int maxUniqueValues, List **valueConstsOut)
{
	if (valueConstsOut != NULL)
	{
		*valueConstsOut = NIL;
	}

	if (list_length(inExpr->args) != 2)
	{
		return -1;
	}

	Expr *rhs = StripRelabels((Expr *) lsecond(inExpr->args));
	pgbson *inBson = TryExtractPgbsonFromConst(rhs);
	if (inBson == NULL)
	{
		return -1;
	}

	pgbsonelement inElement;
	const char *collation = PgbsonToSinglePgbsonElementWithCollation(inBson,
																	 &inElement);

	/*
	 * The per-value children built from this $in use binary point equality
	 * (@=) and the duplicate check below is a binary comparison. Under a
	 * non-simple collation those semantics are wrong: documents that compare
	 * equal under the collation (e.g. "a" and "A" with a case-insensitive
	 * collation) would be split across children or dropped entirely, and
	 * distinct $in entries that fold together would fan out into overlapping
	 * children. Abandon the rewrite so planning falls back to the blocking
	 * Sort, which honors the collation correctly. When collation support is
	 * disabled the qual carries no collation and this is a no-op.
	 *
	 * TODO: support collation when the index is collation-aware -- build the
	 * per-value children and run the duplicate check using the index's
	 * collation so collation-equal values collapse to one child, instead of
	 * falling back to the blocking Sort.
	 */
	if (IsCollationApplicable(collation))
	{
		return -1;
	}

	if (inElement.bsonValue.value_type != BSON_TYPE_ARRAY)
	{
		return -1;
	}

	List *valueConsts = NIL;

	/*
	 * De-duplicate by bson value using a hash set rather than a linear scan so
	 * a large $in array is processed in O(n) instead of O(n^2). The set's match
	 * callback is CompareBsonValueAndType (the equality the children recheck
	 * with) paired with a numeric-value-consistent hash, so values that compare
	 * equal across numeric representations (e.g. 1 and 1.0, or a double and an
	 * equal-valued decimal128) collapse to a single entry; otherwise they would
	 * fan out into separate children that scan the same index term and emit
	 * duplicate rows. The collation guard above already rejected non-simple
	 * collations, so a collation-unaware set is correct here. It is allocated in
	 * the current (planner) memory context and destroyed on every exit path.
	 */
	HTAB *seenValues = CreateInPrefixDedupHashSet();
	int uniqueValueCount = 0;
	bson_iter_t arrayIter;
	BsonValueInitIterator(&inElement.bsonValue, &arrayIter);
	while (bson_iter_next(&arrayIter))
	{
		const bson_value_t *value = bson_iter_value(&arrayIter);

		/*
		 * Some $in members cannot be represented as a binary point-equality
		 * child without losing rows, because the original recheck is suppressed
		 * on the rewritten children (lossy = false):
		 *   - A regex matches by pattern, but @= tests for a document literally
		 *     equal to the regex object, so it would select none of the strings
		 *     the pattern should match.
		 *   - null matches both an explicit null and a missing field. Its
		 *     equality bound is a range (> MinKey .. null] that always requires
		 *     a runtime recheck (SetEqualityBound), which the children drop.
		 * In either case abandon the rewrite so planning falls back to the
		 * blocking Sort over the ordinary index scan, which keeps the correct
		 * bounds and recheck.
		 */
		if (value->value_type == BSON_TYPE_REGEX ||
			value->value_type == BSON_TYPE_NULL)
		{
			hash_destroy(seenValues);
			list_free_deep(valueConsts);
			return -1;
		}

		/*
		 * Skip values already seen so a repeated $in entry does not fan out
		 * into multiple identical child scans (which would duplicate rows). The
		 * hash set copies the key into its own entry; the bson_value_t may carry
		 * pointers into the source bson buffer, which lives for the duration of
		 * planning, so the shallow copy stays valid for the lookups here.
		 */
		bool foundDuplicate = false;
		hash_search(seenValues, value, HASH_ENTER, &foundDuplicate);
		if (foundDuplicate)
		{
			continue;
		}

		/*
		 * Bail once this $in's unique count exceeds the caller's remaining
		 * fan-out budget (maxUniqueValues = MaxMergeSortInValues / the product
		 * of the $in cardinalities already accumulated): the running cartesian
		 * product would exceed the cap and the rewrite be abandoned anyway, so
		 * stop instead of hashing (and materializing Consts for) the rest of a
		 * large array the cap will reject.
		 */
		if (++uniqueValueCount > maxUniqueValues)
		{
			hash_destroy(seenValues);
			list_free_deep(valueConsts);
			return -1;
		}

		/*
		 * Only materialize the per-value Const when the caller needs it (the
		 * rewrite). The cost-estimate marking pass passes valueConstsOut == NULL
		 * and uses only the unique count, so these nodes would be discarded.
		 */
		if (valueConstsOut == NULL)
		{
			continue;
		}

		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		PgbsonWriterAppendValue(&writer, inElement.path, inElement.pathLength,
								value);
		Const *valueConst = makeConst(BsonTypeId(), -1, InvalidOid, -1,
									  PointerGetDatum(PgbsonWriterGetPgbson(&writer)),
									  false, false);
		valueConsts = lappend(valueConsts, valueConst);
	}

	hash_destroy(seenValues);
	if (valueConstsOut != NULL)
	{
		*valueConstsOut = valueConsts;
	}
	return uniqueValueCount;
}


static inline int32_t
SortDirectionCombine(int32_t leftDirection, int32_t rightDirection)
{
	return leftDirection * rightDirection;
}


/*
 * Builds the per-sort-column order-by index clauses (one $range "orderByScan"
 * clause per servable sort key) that drive the ordered index scan, for the
 * longest leading prefix of the requested sort that the composite index can
 * stream: the leading sort keys that map to consecutive composite-opclass
 * columns (starting at the first sort column) with a consistent scan direction.
 * The first sort key that is not in the index, is not the next consecutive
 * column, or flips the scan direction ends the prefix; the remaining sort keys
 * are left for a sort above the MergeAppend (a plain or incremental Sort,
 * chosen by cost). Returns the order-by clauses for that prefix, or NIL when
 * even the first sort key is not servable (an empty prefix -- the caller then
 * skips the rewrite), when the opclass options are missing, or when the index
 * cannot produce any order at all.
 *
 * Reports, via *minSortColumn / *maxSortColumn, the lowest / highest
 * composite-opclass column in the servable prefix. Callers use *maxSortColumn to
 * decide which $in clauses are part of the equality prefix the ordering depends
 * on (column <= *maxSortColumn) versus a trailing $in that can be carried as an
 * in-scan filter instead of exploded. Both are only meaningful when the function
 * returns a non-NIL list.
 */
static List *
BuildMergeSortOrderByClauses(PlannerInfo *root, IndexOptInfo *indexInfo,
							 List *sortDetails,
							 int32_t *minSortColumn, int32_t *maxSortColumn)
{
	*minSortColumn = INT_MAX;
	*maxSortColumn = -1;

	bytea *opClassOptions = indexInfo->opclassoptions != NULL ?
							indexInfo->opclassoptions[0] : NULL;
	if (opClassOptions == NULL)
	{
		return NIL;
	}

	bool indexCanOrder = false;
	bool indexSupportsReverse = GetIndexSupportsBackwardsScan(indexInfo->relam,
															  &indexCanOrder);
	if (!indexCanOrder)
	{
		return NIL;
	}

	List *orderByClauses = NIL;
	ListCell *sortCell;
	int32_t determinedScanDirection = 0;

	/*
	 * Group keys do not constrain scan direction. When a sort suffix follows
	 * them, use its direction for the whole index scan; otherwise scan forward.
	 */
	foreach(sortCell, sortDetails)
	{
		SortIndexInputDetails *sortInput = (SortIndexInputDetails *) lfirst(sortCell);
		if (sortInput->isGroupBy)
		{
			continue;
		}

		int8_t indexSortDirection = 0;
		int32_t columnNumber = GetCompositeOpClassColumnNumber(
			sortInput->sortPath, opClassOptions, &indexSortDirection);
		if (columnNumber < 0)
		{
			break;
		}

		int32_t querySortDirection =
			SortPathKeyStrategy(sortInput->sortPathKey) == BTGreaterStrategyNumber ?
			-1 : 1;
		if (querySortDirection != indexSortDirection && !indexSupportsReverse)
		{
			break;
		}

		determinedScanDirection =
			querySortDirection == indexSortDirection ? 1 : -1;
		break;
	}

	if (determinedScanDirection == 0)
	{
		determinedScanDirection = 1;
	}

	int32_t expectedColumn = -1;
	foreach(sortCell, sortDetails)
	{
		SortIndexInputDetails *sortInput = (SortIndexInputDetails *) lfirst(sortCell);

		int8_t indexSortDirection = 0;
		int32_t columnNumber = GetCompositeOpClassColumnNumber(
			sortInput->sortPath, opClassOptions, &indexSortDirection);

		/*
		 * Extend the prefix only while each successive sort key maps to the next
		 * consecutive composite-opclass column. Stop (rather than fail) at the
		 * first sort key that is not in the index or is not the next column: the
		 * leading keys collected so far are the index-servable prefix, and the
		 * remaining keys are left for a sort above the MergeAppend.
		 */
		if (columnNumber < 0)
		{
			break;
		}
		if (expectedColumn < 0)
		{
			expectedColumn = columnNumber;
		}
		else if (columnNumber != expectedColumn)
		{
			break;
		}

		int32_t querySortDirection;
		if (sortInput->isGroupBy)
		{
			querySortDirection = SortDirectionCombine(indexSortDirection,
													  determinedScanDirection);
		}
		else
		{
			querySortDirection =
				SortPathKeyStrategy(sortInput->sortPathKey) == BTGreaterStrategyNumber ?
				-1 : 1;
		}

		/* A key whose direction the index cannot serve ends the prefix. */
		if (querySortDirection != indexSortDirection && !indexSupportsReverse)
		{
			break;
		}

		int32_t scanDirection = querySortDirection == indexSortDirection ? 1 : -1;
		if (scanDirection != determinedScanDirection)
		{
			/* A scan-direction flip within the prefix cannot stream; stop here. */
			break;
		}

		/* This key is part of the servable prefix: account for its column. */
		*minSortColumn = Min(*minSortColumn, columnNumber);
		*maxSortColumn = Max(*maxSortColumn, columnNumber);
		expectedColumn = columnNumber + 1;

		OpExpr *orderByExpr = CreateFullScanOpExpr(
			sortInput->sortVar, sortInput->sortPath, strlen(sortInput->sortPath),
			querySortDirection);
		RestrictInfo *orderByRinfo =
			make_simple_restrictinfo(root, (Expr *) orderByExpr);
		orderByClauses = lappend(orderByClauses,
								 BuildPointReadIndexClause(orderByRinfo,
														   columnNumber));
	}

	return orderByClauses;
}


static bool
IsMergeSortInPrefixMarkerExpr(Expr *expr)
{
	expr = StripRelabels(expr);
	if (!IsA(expr, OpExpr))
	{
		return false;
	}

	OpExpr *opExpr = (OpExpr *) expr;
	if (opExpr->opno != BsonRangeMatchOperatorOid())
	{
		return false;
	}

	/*
	 * The marker is a range operator carrying the internal
	 * MergeSortInPrefixMarkerKey. Parse it with the shared range parser (see
	 * InitializeQueryDollarRange); full-scan and order-by range quals do not set
	 * isMergeSortInPrefixMarker, so only the marker matches.
	 */
	DollarRangeParams rangeParams = { 0 };
	if (!TryGetRangeParamsForRangeArgs(opExpr->args, &rangeParams))
	{
		return false;
	}

	return rangeParams.isMergeSortInPrefixMarker;
}


static bool
IsMergeSortInPrefixMarkerClause(IndexClause *clause)
{
	return clause->rinfo != NULL &&
		   IsMergeSortInPrefixMarkerExpr(clause->rinfo->clause);
}


bool
IndexPathHasMergeSortInPrefixMarker(IndexPath *indexPath)
{
	ListCell *clauseCell;
	foreach(clauseCell, indexPath->indexclauses)
	{
		IndexClause *clause = (IndexClause *) lfirst(clauseCell);
		if (IsMergeSortInPrefixMarkerClause(clause))
		{
			return true;
		}
	}

	return false;
}


static List *
RemoveMergeSortInPrefixMarkerClauses(List *indexClauses, bool *removedMarker)
{
	List *filteredClauses = NIL;
	*removedMarker = false;

	ListCell *clauseCell;
	foreach(clauseCell, indexClauses)
	{
		IndexClause *clause = (IndexClause *) lfirst(clauseCell);
		if (IsMergeSortInPrefixMarkerClause(clause))
		{
			*removedMarker = true;
			continue;
		}

		filteredClauses = lappend(filteredClauses, clause);
	}

	return filteredClauses;
}


static void
RemoveMergeSortInPrefixMarkerFromPath(Path *path)
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	if (path == NULL)
	{
		return;
	}

	if (IsA(path, IndexPath))
	{
		IndexPath *indexPath = (IndexPath *) path;
		bool removedMarker = false;
		List *filteredClauses =
			RemoveMergeSortInPrefixMarkerClauses(indexPath->indexclauses, &removedMarker);
		if (removedMarker)
		{
			indexPath->indexclauses = filteredClauses;
			indexPath->path.pathkeys = NIL;
		}
	}
	else if (IsA(path, BitmapHeapPath))
	{
		BitmapHeapPath *heapPath = (BitmapHeapPath *) path;
		RemoveMergeSortInPrefixMarkerFromPath(heapPath->bitmapqual);
	}
	else if (IsA(path, BitmapAndPath))
	{
		BitmapAndPath *andPath = (BitmapAndPath *) path;
		RemoveMergeSortInPrefixMarkersFromPaths(andPath->bitmapquals);
	}
	else if (IsA(path, BitmapOrPath))
	{
		BitmapOrPath *orPath = (BitmapOrPath *) path;
		RemoveMergeSortInPrefixMarkersFromPaths(orPath->bitmapquals);
	}
	else if (IsA(path, CustomPath))
	{
		CustomPath *customPath = (CustomPath *) path;
		RemoveMergeSortInPrefixMarkersFromPaths(customPath->custom_paths);
	}
}


void
RemoveMergeSortInPrefixMarkersFromPaths(List *pathsList)
{
	ListCell *pathCell;
	foreach(pathCell, pathsList)
	{
		RemoveMergeSortInPrefixMarkerFromPath((Path *) lfirst(pathCell));
	}
}


static List *
RemoveReplacedMergeSortInPrefixMarkedPaths(List *pathsList, List *pathsToRemove)
{
	ListCell *pathCell;
	foreach(pathCell, pathsList)
	{
		Path *path = (Path *) lfirst(pathCell);
		if (list_member_ptr(pathsToRemove, path))
		{
			pathsList = foreach_delete_current(pathsList, pathCell);
			continue;
		}
	}

	return pathsList;
}


/*
 * Builds the internal $in-prefix merge-sort marker range qual:
 *   document @<> { "<MergeSortInPrefixMarkerPath>": { "mergeSortInPrefix": true } }
 *
 * The marker is recognized by its MergeSortInPrefixMarkerKey value-document key
 * (see IsMergeSortInPrefixMarkerExpr), which lives in the same closed internal
 * range-key namespace as "fullScan"/"orderByScan" and therefore cannot collide
 * with a user field path. Mirrors CreateFullScanOpExpr's structure but emits the
 * marker key rather than reusing "fullScan".
 */
static OpExpr *
CreateMergeSortInPrefixMarkerOpExpr(Expr *documentExpr)
{
	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	pgbson_writer markerWriter;
	PgbsonWriterStartDocument(&writer, MergeSortInPrefixMarkerPath,
							  strlen(MergeSortInPrefixMarkerPath), &markerWriter);
	PgbsonWriterAppendBool(&markerWriter, MergeSortInPrefixMarkerKey,
						   strlen(MergeSortInPrefixMarkerKey), true);
	PgbsonWriterEndDocument(&writer, &markerWriter);

	Const *bsonConst = makeConst(BsonTypeId(), -1, InvalidOid, -1,
								 PointerGetDatum(PgbsonWriterGetPgbson(&writer)),
								 false, false);
	OpExpr *opExpr = (OpExpr *) make_opclause(BsonRangeMatchOperatorOid(), BOOLOID,
											  false, documentExpr,
											  (Expr *) bsonConst, InvalidOid,
											  InvalidOid);
	opExpr->opfuncid = BsonRangeMatchFunctionId();
	return opExpr;
}


static IndexClause *
CreateMergeSortInPrefixMarkerClause(PlannerInfo *root, Expr *documentExpr)
{
	OpExpr *markerExpr = CreateMergeSortInPrefixMarkerOpExpr(documentExpr);
	RestrictInfo *markerRinfo = make_simple_restrictinfo(root, (Expr *) markerExpr);
	return BuildPointReadIndexClause(markerRinfo, 0);
}


/*
 * Structural eligibility shared by the marking pass and the rewrite: the index
 * must be an ordered composite index with more than one path.
 *
 * A multi-key index is allowed: when one of the exploded $in columns is
 * multi-key, ConsiderMergeSortForInPrefix wraps the resulting MergeAppend in a
 * heap-TID de-dup CustomScan (see MergeSortInPrefixNeedsTidDedup), so a document
 * reachable through more than one exploded $in branch (its array holds several
 * matching values) is returned once.
 */
static bool
MergeSortInPrefixIndexEligible(IndexOptInfo *indexInfo)
{
	bytea *opClassOptions = indexInfo->opclassoptions != NULL ?
							indexInfo->opclassoptions[0] : NULL;
	if (indexInfo->opfamily == NULL ||
		!IsCompositeOpFamilyOid(indexInfo->relam, indexInfo->opfamily[0]) ||
		opClassOptions == NULL ||
		GetCompositeOpClassPathCount(opClassOptions) <= 1)
	{
		return false;
	}

	return true;
}


/*
 * Single source of truth for the $in-prefix merge-sort plan, used by both the
 * cost-estimate marking pass (MaybeMarkIndexPathForMergeSortInPrefix) and the
 * relpathlist rewrite (ConsiderMergeSortForInPrefix). Computing the order-by
 * clauses, the $in split, and the fan-out here -- from the same traversal of
 * indexClauses -- keeps marking and rewriting from drifting apart.
 *
 * indexClauses must already have the internal marker clause removed. The caller
 * is responsible for the index-structural checks (MergeSortInPrefixIndexEligible)
 * and the sort-shape checks (GetSortDetails); sortDetails is the result of the
 * latter. Returns true and fills *plan when the index can host the rewrite. The
 * equality-prefix coverage of the sort key is left to the caller, since the
 * rewrite validates it authoritatively via per-child pathkeys.
 *
 * When materializeValues is false the per-$in value lists are left empty
 * (plan->inInfos[i]->valueConsts == NIL): the cost-estimate marking pass needs
 * only the fan-out count, so it skips building the value Consts it never reads.
 * The relpathlist rewrite passes true to get the value lists it explodes into
 * the per-value child scans.
 */
static bool
TryBuildMergeSortInPrefixPlan(PlannerInfo *root, IndexOptInfo *indexInfo,
							  List *indexClauses, List *sortDetails,
							  bool materializeValues, MergeSortInPrefixPlan *plan)
{
	memset(plan, 0, sizeof(*plan));
	plan->minSortColumn = INT_MAX;
	plan->maxSortColumn = -1;
	plan->numChildren = 1;

	bytea *opClassOptions = indexInfo->opclassoptions != NULL ?
							indexInfo->opclassoptions[0] : NULL;
	if (opClassOptions == NULL)
	{
		return false;
	}

	plan->orderByClauses = BuildMergeSortOrderByClauses(root, indexInfo, sortDetails,
														&plan->minSortColumn,
														&plan->maxSortColumn);
	if (plan->orderByClauses == NIL || plan->minSortColumn == INT_MAX)
	{
		return false;
	}

	/*
	 * The number of order-by clauses is the length of the index-servable sort
	 * prefix (one clause per leading sort key the index can stream). sortDetails
	 * is built one-to-one, in order, from root->query_pathkeys, so this also
	 * indexes the leading prefix of the query pathkeys.
	 */
	plan->prefixLength = list_length(plan->orderByClauses);

	ListCell *clauseCell;
	foreach(clauseCell, indexClauses)
	{
		IndexClause *clause = (IndexClause *) lfirst(clauseCell);

		/*
		 * Find the lowered $in (@*=) operator among the clause's index quals.
		 * We deliberately look at indexquals rather than clause->rinfo->clause:
		 * this helper runs both in the cost-estimate marking pass -- where the
		 * top-level clause may still be in function form -- and in the
		 * relpathlist rewrite, where it is the lowered OpExpr. indexquals carries
		 * the lowered @*= form at both stages, so detecting it here keeps the two
		 * passes in lockstep.
		 */
		OpExpr *inExpr = NULL;
		if (clause->rinfo != NULL)
		{
			ListCell *qualCell;
			foreach(qualCell, clause->indexquals)
			{
				RestrictInfo *qual = (RestrictInfo *) lfirst(qualCell);
				if (qual != NULL && IsA(qual->clause, OpExpr) &&
					((OpExpr *) qual->clause)->opno == BsonInOperatorId())
				{
					inExpr = (OpExpr *) qual->clause;
					break;
				}
			}
		}

		if (inExpr != NULL)
		{
			/*
			 * A $in strictly after every sort column does not participate in the
			 * ordering, so carry it into each child as an ordinary in-scan index
			 * condition rather than fanning it out. We compare the $in's
			 * composite-opclass column (not clause->indexcol, which is the single
			 * shared document column on a composite index) to the highest sort
			 * column.
			 */
			int32_t inColumn = GetInExprCompositeColumn(inExpr, opClassOptions);
			if (inColumn < 0)
			{
				return false;
			}

			if (inColumn > plan->maxSortColumn)
			{
				plan->otherClauses = lappend(plan->otherClauses, clause);
				continue;
			}

			/*
			 * Bound the running fan-out (product of $in cardinalities). Pass the
			 * remaining budget so the dedup bails mid-walk once this $in alone
			 * would push the product past the cap, instead of hashing the whole
			 * array and rejecting afterward. The division also keeps the product
			 * from overflowing: MaxMergeSortInValues is bounded by SHRT_MAX, and
			 * plan->numChildren starts at 1 and never exceeds the cap, so the
			 * budget is >= 1 and the resulting product fits comfortably in an int.
			 */
			int maxUniqueValues = MaxMergeSortInValues / plan->numChildren;
			List *valueConsts = NIL;
			int uniqueValueCount = GetInPrefixPointValues(
				inExpr, maxUniqueValues, materializeValues ? &valueConsts : NULL);
			if (uniqueValueCount <= 0)
			{
				return false;
			}
			plan->numChildren *= uniqueValueCount;

			InPrefixOpInfo *info = palloc0(sizeof(InPrefixOpInfo));
			info->indexcol = clause->indexcol;
			info->compositeColumn = inColumn;
			info->leftExpr = (Expr *) linitial(inExpr->args);
			info->valueConsts = valueConsts;
			info->inRinfo = clause->rinfo;
			plan->inInfos = lappend(plan->inInfos, info);
			plan->equalityPrefixes[inColumn] = true;
			continue;
		}

		plan->otherClauses = lappend(plan->otherClauses, clause);

		/*
		 * Track equality-bound non-$in prefix columns so the marking pass can
		 * confirm every column ahead of the first sort key is pinned (otherwise
		 * the per-value child scans cannot stream the sort suffix in order).
		 */
		ListCell *qualCell;
		foreach(qualCell, clause->indexquals)
		{
			RestrictInfo *qual = (RestrictInfo *) lfirst(qualCell);
			if (qual == NULL || !IsA(qual->clause, OpExpr))
			{
				continue;
			}

			bool clauseEqualityPrefixes[INDEX_MAX_KEYS] = { false };
			bool clauseNonEqualityPrefixes[INDEX_MAX_KEYS] = { false };
			int32_t indexStrategyIgnore = 0;
			int columnNumber = ProcessSingleCompositeFilter(
				(Node *) qual->clause, opClassOptions,
				clauseEqualityPrefixes, clauseNonEqualityPrefixes,
				&indexStrategyIgnore);

			/*
			 * Only a single-term equality pins the column for the per-value
			 * child scans; an equality that spans several terms (such as $eq
			 * against null or an array) would let each child stream more than
			 * one run of the sort suffix.
			 */
			if (columnNumber >= 0 && clauseEqualityPrefixes[columnNumber])
			{
				plan->equalityPrefixes[columnNumber] = true;
			}
		}
	}

	if (plan->inInfos == NIL ||
		plan->numChildren < 1 ||
		plan->numChildren > MaxMergeSortInValues)
	{
		return false;
	}

	return true;
}


/*
 * Whether a $in-prefix merge-sort needs a heap-TID de-duplication wrap above the
 * MergeAppend, i.e. whether the same document can be reached through more than
 * one child.
 *
 * Children differ only by the per-value point clause on the exploded $in
 * columns, so a document reaches two children exactly when it holds two distinct
 * $in values for one of those columns -- that is, when an *exploded* column is
 * multi-key. Every child scans a distinct index term (GetInPrefixPointValues
 * folds values that compare equal, and rejects collations that could fold two
 * terms together), so no other column can split a document across children:
 * multi-key on a sort column, on a plain-equality prefix column, or on a
 * trailing $in carried as an in-scan is harmless. Duplicates *within* one child
 * are already collapsed by the index AM's own per-scan heap-TID de-duplication.
 *
 * The per-path bitmask is only trustworthy when the index reports a per-path
 * breakdown (a zero mask means the metadata carried no breakdown). Otherwise
 * fall back to the whole-index answer, matching how GetIndexColumnMultiKeyStatus
 * gates the same bitmask.
 */
static bool
MergeSortInPrefixNeedsTidDedup(const MergeSortInPrefixPlan *plan,
							   bool indexIsMultiKey, uint32_t multiKeyBitMask)
{
	if (!indexIsMultiKey)
	{
		return false;
	}

	if (multiKeyBitMask == 0)
	{
		return true;
	}

	ListCell *infoCell;
	foreach(infoCell, plan->inInfos)
	{
		InPrefixOpInfo *info = (InPrefixOpInfo *) lfirst(infoCell);

		/*
		 * A column outside the bitmask width has no bit to consult, so it cannot
		 * be checked safely and indicates an invalid internal plan.
		 */
		if (unlikely(info->compositeColumn < 0 ||
					 info->compositeColumn >= INDEX_MAX_KEYS))
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"Invalid composite column %d for merge-sort TID de-duplication",
								info->compositeColumn)));
		}

		if ((multiKeyBitMask & (UINT32_C(1) << info->compositeColumn)) != 0)
		{
			return true;
		}
	}

	return false;
}


static bool
TryGetMergeSortInPrefixMarkingInfo(PlannerInfo *root, IndexPath *indexPath,
								   int *prefixLength, Expr **documentExpr)
{
	*prefixLength = 0;
	*documentExpr = NULL;

	/*
	 * TODO(parallel): the amcanparallel guard skips marking while the index AM
	 * can produce parallel scans. The rewrite builds serial, unparameterized
	 * per-$in-value child scans under a MergeAppend; until we design how to
	 * orchestrate that across parallel workers (partial paths / parallel-aware
	 * MergeAppend), marking would race the parallel plan.
	 *
	 * TODO: the pathkeys != NIL guard also skips a partial sort order (e.g. index
	 * (a,b,c), $in on b, sort {a,c}) that a MergeAppend could serve. Revisit once
	 * this change has stabilized.
	 */
	if (root->query_pathkeys == NIL ||
		indexPath->path.pathtype == T_IndexOnlyScan ||
		indexPath->indexinfo->amcanparallel ||
		indexPath->path.param_info != NULL ||
		indexPath->path.pathkeys != NIL ||
		IndexPathHasMergeSortInPrefixMarker(indexPath) ||
		!MergeSortInPrefixIndexEligible(indexPath->indexinfo))
	{
		return false;
	}

	/*
	 * TODO: once this feature has stabilized, consider whether this sort-column
	 * walk can be moved into the default path loop where we process the order-by
	 * and filters.
	 */
	bool hasGroupby = false;
	bool isOrderById = false;
	bool hasDistinctScan = false;
	List *sortDetails = GetSortDetails(root, indexPath->path.parent->relid, &hasGroupby,
									   &isOrderById, &hasDistinctScan);
	if (sortDetails == NIL)
	{
		return false;
	}

	MergeSortInPrefixPlan plan;
	bool materializeValues = false;
	bool hasPlan = TryBuildMergeSortInPrefixPlan(root, indexPath->indexinfo,
												 indexPath->indexclauses, sortDetails,
												 materializeValues, &plan);
	list_free_deep(sortDetails);
	if (!hasPlan)
	{
		return false;
	}

	/*
	 * Every column ahead of the first sort key must be equality-bound; otherwise
	 * an unconstrained column sits between the $in prefix and the sort key and
	 * the per-value child scans cannot stream rows in the requested order. This
	 * is a cheap necessary pre-check for marking -- the rewrite re-validates it
	 * authoritatively through per-child pathkeys.
	 */
	for (int i = 0; i < plan.minSortColumn; i++)
	{
		if (!plan.equalityPrefixes[i])
		{
			return false;
		}
	}

	/*
	 * The document Var is the left-hand side of the $in operators the plan
	 * already collected, so reuse it for the marker instead of re-walking the
	 * indexclauses. inInfos is non-empty whenever the plan is valid.
	 */
	*documentExpr = ((InPrefixOpInfo *) linitial(plan.inInfos))->leftExpr;
	*prefixLength = plan.prefixLength;
	return true;
}


void
MaybeMarkIndexPathForMergeSortInPrefix(PlannerInfo *root, IndexPath *indexPath)
{
	int prefixLength = 0;
	Expr *documentExpr = NULL;
	if (!TryGetMergeSortInPrefixMarkingInfo(root, indexPath, &prefixLength,
											&documentExpr))
	{
		return;
	}

	IndexClause *markerClause = CreateMergeSortInPrefixMarkerClause(root, documentExpr);
	if (markerClause == NULL)
	{
		return;
	}

	/*
	 * Copy the indexclauses list before appending the marker. PostgreSQL's
	 * build_index_paths passes one index_clauses list to several
	 * create_index_path calls (forward/backward/parallel siblings) and
	 * create_index_path stores the pointer without copying, so sibling
	 * IndexPaths can alias the same list. lappend mutates that shared list in
	 * place, which would leak the marker into siblings; list_copy gives this
	 * path its own list first. (Elements are shared, which is fine -- we only
	 * append.)
	 */
	indexPath->indexclauses = lappend(list_copy(indexPath->indexclauses),
									  markerClause);

	/*
	 * Advertise only the index-servable prefix of the requested sort -- the
	 * pathkeys this candidate will actually produce once rewritten (the
	 * MergeAppend streams the prefix; a sort above it handles the rest). For
	 * a fully-covered sort prefixLength == list_length(query_pathkeys), so this
	 * is the whole sort. Advertising only the honest prefix avoids the marked
	 * path falsely dominating a genuinely fully-ordered competitor.
	 */
	indexPath->path.pathkeys = list_copy_head(root->query_pathkeys, prefixLength);
}


/*
 * Whether the merge-sort child scans of this index can be served as index-only
 * scans: the query must be index-only eligible and the composite index must
 * cover every target with non-lossy, covered filters. This is a query/index
 * level decision -- identical for every child of the same index -- so callers
 * evaluate it once (on the first child) and reuse it for the rest.
 *
 * hasDocumentVar (the projection reads the whole document) is fine here: like
 * the composite branch of ConsiderIndexOnlyScan, the document is reconstructed
 * from the covering index, which AreAllTargetsCoveredByIndex verifies.
 */
static bool
MergeSortInPrefixChildrenSupportIndexOnly(PlannerInfo *root, RelOptInfo *rel,
										  IndexPath *childPath,
										  ReplaceExtensionFunctionContext *context)
{
	if (!enable_indexonlyscan)
	{
		return false;
	}

	bool hasDocumentVar = false;
	if (!IsQueryEligibleForIndexOnlyScan(root, childPath->path.parent->relid,
										 &hasDocumentVar))
	{
		return false;
	}

	IndexOptInfo *indexInfo = childPath->indexinfo;
	if (indexInfo->nkeycolumns < 1 ||
		!IsOrderBySupportedOnOpClass(indexInfo->relam, indexInfo->opfamily[0]))
	{
		return false;
	}

	IndexOnlyScanMultiKeyState multiKeyState = { 0 };
	CompositeOpClassMetadataInfo indexMetadata = { 0 };
	CompositeOpClassMetadataReadResult metadataResult =
		TryGetCompositeOpClassMetadataInfo(indexInfo->indexoid, NoLock, &indexMetadata);
	return IsCompositeIndexOnlyScanCandidate(childPath->indexinfo, &indexMetadata,
											 metadataResult, &multiKeyState) &&
		   IndexRestrictInfosSupportIndexOnlyScan(childPath, rel, context,
												  &multiKeyState) &&
		   AreAllTargetsCoveredByIndex(root, childPath->indexinfo, &multiKeyState);
}


/*
 * Convert a merge-sort child ordered index scan into an index-only scan so the
 * MergeAppend never touches the heap. Mirrors the conversion in
 * ConsiderIndexOnlyScan: copy the path and its IndexOptInfo, mark the leading
 * column returnable, flip the path to T_IndexOnlyScan, and re-cost.
 *
 * The order-capable AM may not be able to serve an index-only scan in the
 * requested direction -- the RUM AM, for instance, costs a *descending*
 * ordered index-only scan as infinite. Only adopt the index-only child when it
 * is not more expensive than the heap-fetching scan; otherwise return childPath
 * unchanged so the MergeAppend keeps a viable (regular) child. Callers must
 * first confirm MergeSortInPrefixChildrenSupportIndexOnly.
 */
static IndexPath *
MaybeMakeMergeSortInPrefixChildIndexOnly(PlannerInfo *root, IndexPath *childPath)
{
	IndexPath *indexOnlyChild = makeNode(IndexPath);
	memcpy(indexOnlyChild, childPath, sizeof(IndexPath));

	indexOnlyChild->indexinfo = palloc(sizeof(IndexOptInfo));
	memcpy(indexOnlyChild->indexinfo, childPath->indexinfo, sizeof(IndexOptInfo));

	indexOnlyChild->indexinfo->canreturn = palloc0(sizeof(bool) *
												   indexOnlyChild->indexinfo->ncolumns);
	indexOnlyChild->indexinfo->canreturn[0] = true;
	indexOnlyChild->path.pathtype = T_IndexOnlyScan;

	bool partialPath = false;
	double loopCount = 1.0;
	cost_index(indexOnlyChild, root, loopCount, partialPath);

	if (indexOnlyChild->path.total_cost > childPath->path.total_cost)
	{
		return childPath;
	}

	return indexOnlyChild;
}


/* Returnability is already established by the native planner support function. */
static IndexPath *
MakeMergeSortNativeIndexOnlyScan(PlannerInfo *root, IndexPath *childPath)
{
	bool indexOnlyScan = true;
	bool partialPath = false;
	double loopCount = 1.0;
	IndexPath *indexOnlyChild = create_index_path(
		root, childPath->indexinfo, childPath->indexclauses,
		childPath->indexorderbys, childPath->indexorderbycols,
		childPath->path.pathkeys, childPath->indexscandir,
		indexOnlyScan, PATH_REQ_OUTER(&childPath->path), loopCount, partialPath);

	if (indexOnlyChild->path.total_cost > childPath->path.total_cost)
	{
		return childPath;
	}

	return indexOnlyChild;
}


/*
 * Considers a merge-sort pushdown when a $in filter forms an equality prefix of
 * the sort key on a composite index, where the index can stream at least a
 * leading prefix of the requested sort (so that prefix cannot otherwise be
 * pushed without a blocking Sort).
 *
 * For a query like a: { $in: [1, 4] }, sort: { b: 1 } on a composite (a, b) index
 * this issues one ordered index scan per $in value (the cartesian product when
 * several $in prefixes are present) - each a point-equality scan on the prefix
 * ordered by the suffix - and combines them with a MergeAppend that preserves the
 * requested order, eliminating the blocking Sort.
 *
 * When the index can stream only a leading prefix of the sort (e.g. index
 * (a, b), filter a: $in, sort { b: 1, c: 1 }: each child can order by b but not
 * c), the MergeAppend advertises just the servable prefix (b) and
 * create_ordered_paths adds a sort above it for the remaining keys (c), chosen
 * by cost between a plain Sort and an Incremental Sort that reuses the presorted
 * prefix (cheaper than a full blocking Sort once a LIMIT or merge join consumes
 * the leading order).
 *
 * Paths are only added (via add_path); the planner still cost-selects between
 * this and the existing plan. Gated by documentdb.enable_merge_sort_for_in_prefix
 * and bounded by documentdb.max_merge_sort_in_values.
 */


/*
 * Extract the scalar equality value a single BitmapOr branch binds to an index
 * column, for the pairwise disjointness check. Two clause shapes yield a point
 * value:
 *   - a genuine point-equality operator (@=), whose Const is the scalar; and
 *   - an $elemMatch whose sole inner op is an equality, lowered onto the range
 *     operator: its Const is the elemMatch spec document, so the inner equality
 *     "value" is read out of the elemMatchIndexOp array.
 * Returns true and sets *outValue when exactly one equality value is found.
 */
static bool
TryGetBranchEqualityValue(OpExpr *clause, bson_value_t *outValue)
{
	const char *eqPath = NULL;
	bson_value_t eqValue = { 0 };
	if (!PopulateQueryPathAndValueFromOpExpr(clause, &eqPath, &eqValue) ||
		eqValue.value_type == BSON_TYPE_EOD)
	{
		return false;
	}

	if (clause->opno == BsonEqualMatchOperatorId())
	{
		*outValue = eqValue;
		return true;
	}

	if (clause->opno != BsonRangeMatchOperatorOid())
	{
		return false;
	}

	/*
	 * $elemMatch inner-equality: the Const is the range/elemMatch spec document.
	 * Read the inner equality "value" out of the elemMatchIndexOp array so the
	 * disjointness check compares the actual per-element scalars rather than the
	 * (differing) spec documents.
	 */
	DollarRangeParams params = { 0 };
	InitializeQueryDollarRange(&eqValue, &params);
	if (!params.isElemMatch ||
		params.elemMatchValue.value_type != BSON_TYPE_ARRAY)
	{
		return false;
	}

	bson_iter_t opIter;
	BsonValueInitIterator(&params.elemMatchValue, &opIter);
	bson_value_t candidate = { 0 };
	bool found = false;
	while (bson_iter_next(&opIter))
	{
		bson_iter_t innerIter;
		if (!bson_iter_recurse(&opIter, &innerIter))
		{
			return false;
		}

		int32_t op = -1;
		bson_value_t value = { 0 };
		while (bson_iter_next(&innerIter))
		{
			const char *key = bson_iter_key(&innerIter);
			if (strcmp(key, "op") == 0)
			{
				op = BsonValueAsInt32(bson_iter_value(&innerIter));
			}
			else if (strcmp(key, "value") == 0)
			{
				value = *bson_iter_value(&innerIter);
			}
		}

		/*
		 * Only a lone equality op bounds the branch to a single scalar; any other
		 * op (or an extra condition on the same column) means the column is not a
		 * clean point, so it cannot serve as a distinguishing equality.
		 */
		if (op != BSON_INDEX_STRATEGY_DOLLAR_EQUAL ||
			value.value_type == BSON_TYPE_EOD)
		{
			return false;
		}

		candidate = value;
		found = true;
	}

	if (found)
	{
		*outValue = candidate;
	}
	return found;
}


void
ConsiderMergeSortForInPrefix(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
							 Index rti, ReplaceExtensionFunctionContext *context)
{
	if (rte->rtekind != RTE_RELATION || root->query_pathkeys == NIL)
	{
		return;
	}

	bool hasGroupby = false;
	bool isOrderById = false;
	bool hasDistinctScan = false;
	List *sortDetails = GetSortDetails(root, rti, &hasGroupby, &isOrderById,
									   &hasDistinctScan);
	if (sortDetails == NIL)
	{
		return;
	}

	List *pathsToAdd = NIL;
	List *markedPathsToRemove = NIL;
	List *pathsToConsider = list_copy(rel->pathlist);
	ListCell *pathCell;
	foreach(pathCell, pathsToConsider)
	{
		Path *path = lfirst(pathCell);
		Path *sourcePath = path;

		if (IsA(path, BitmapHeapPath))
		{
			BitmapHeapPath *bitmapPath = (BitmapHeapPath *) path;
			if (IsA(bitmapPath->bitmapqual, IndexPath))
			{
				path = (Path *) bitmapPath->bitmapqual;
			}
		}

		bool hasMergeSortMarker = false;

		/* Enumerate the cartesian product of $in values into ordered scans. */
		List *childPaths = NIL;
		bool childrenValid = true;

		/*
		 * The number of leading query pathkeys every child supplies in common.
		 * All children scan the same index with the same equality prefix, so they
		 * share pathkeys; the running Min is defensive. This is the order the
		 * MergeAppend can advertise; any remaining sort keys are left to a sort
		 * above it.
		 */
		int commonPresorted = INT_MAX;
		bool indexIsMultiKey = false;

		/*
		 * Set when the merge can place the same document under more than one
		 * child, so the MergeAppend needs a heap-TID de-dup wrap. For the $in
		 * explosion this is narrower than indexIsMultiKey: only a multi-key
		 * *exploded* column duplicates across children (see
		 * MergeSortInPrefixNeedsTidDedup). The BitmapOr rewrite keeps the
		 * whole-index answer, since its children are $or branches rather than
		 * per-value point scans and the exploded-column argument does not apply.
		 */
		bool mergeNeedsTidDedup = false;

		/*
		 * Set when a BitmapOr -> MergeAppend rewrite has at least one pair of
		 * branches that cannot be proven disjoint, so the MergeAppend may emit a
		 * document once per matching branch and needs a heap-TID de-dup wrap.
		 */
		bool bitmapOrNeedsDedup = false;
		uint32_t inPrefixMultiKeyBitMask = 0;
		switch (path->pathtype)
		{
			case T_IndexScan:
			case T_IndexOnlyScan:
			{
				IndexPath *indexPath = (IndexPath *) path;
				IndexOptInfo *indexInfo = indexPath->indexinfo;

				if (!IsBsonRegularIndexAm(indexInfo->relam))
				{
					continue;
				}

				hasMergeSortMarker = IndexPathHasMergeSortInPrefixMarker(indexPath);

				/*
				 * Only base (unparameterized) scans are rewritten. The per-value child
				 * scans and the MergeAppend are built unparameterized (required_outer =
				 * NULL), so a parameterized source -- whose index clauses reference outer
				 * rels -- cannot be reproduced correctly. Parameterized paths also gain
				 * nothing here: add_path ignores their pathkeys, so there is no candidate
				 * to preserve.
				 */
				if (indexPath->path.param_info != NULL)
				{
					continue;
				}

				/*
				 * Only target paths whose order is NOT already satisfied by the index.
				 * If the existing path already carries pathkeys, the sort is pushed (e.g.
				 * the sort starts at the index prefix) and no MergeAppend is needed.
				 * Marked candidates carry placeholder pathkeys from the cost-estimate
				 * pass, so they are still considered here.
				 */
				if (indexPath->path.pathkeys != NIL && !hasMergeSortMarker)
				{
					continue;
				}

				/*
				 * Structural eligibility (ordered composite index with more than one
				 * path). A multi-key index is permitted: if one of the exploded $in
				 * columns is multi-key, the MergeAppend built below is wrapped in a
				 * heap-TID de-dup CustomScan so a document reachable through more than
				 * one exploded $in branch is still returned once.
				 */
				if (!MergeSortInPrefixIndexEligible(indexInfo))
				{
					continue;
				}

				/*
				 * Build the shared $in-prefix plan (suffix order-by clauses, the $in
				 * split, and the fan-out) from the same helper the cost-estimate marking
				 * pass uses, so marking and rewriting cannot drift apart. The internal
				 * marker clause is stripped first so it never reaches a child scan.
				 */
				bool removedMarker = false;
				List *candidateIndexClauses = RemoveMergeSortInPrefixMarkerClauses(
					indexPath->indexclauses, &removedMarker);

				MergeSortInPrefixPlan plan;
				bool materializeValues = true;
				if (!TryBuildMergeSortInPrefixPlan(root, indexInfo, candidateIndexClauses,
												   sortDetails, materializeValues, &plan))
				{
					continue;
				}

				List *orderByClauses = plan.orderByClauses;
				List *otherClauses = plan.otherClauses;

				/*
				 * Flatten the $in prefix infos into a mixed-radix counter for the
				 * cartesian-product enumeration below. inInfos is non-empty and the
				 * fan-out is within the cap (validated by TryBuildMergeSortInPrefixPlan).
				 */
				int numInOps = list_length(plan.inInfos);
				InPrefixOpInfo **infoArray = palloc(sizeof(InPrefixOpInfo *) * numInOps);
				int *radix = palloc(sizeof(int) * numInOps);
				int *counter = palloc0(sizeof(int) * numInOps);
				int numChildren = plan.numChildren;
				int infoIndex = 0;
				ListCell *infoCell;
				foreach(infoCell, plan.inInfos)
				{
					InPrefixOpInfo *info = (InPrefixOpInfo *) lfirst(infoCell);
					infoArray[infoIndex] = info;
					radix[infoIndex] = list_length(info->valueConsts);
					infoIndex++;
				}

				/*
				 * A multi-child MergeAppend that can surface the same document
				 * through more than one child is wrapped in a heap-TID de-dup
				 * CustomScan (see the wrap site further down). That de-dup reads
				 * each row's heap ctid, which an index-only scan cannot supply, so
				 * those children must be heap index scans. A single $in combination
				 * is returned unwrapped and needs no ctid.
				 *
				 * Only a multi-key *exploded* column can duplicate across children,
				 * so consult the per-path bitmask rather than the whole-index flag
				 * and skip the wrap (and keep index-only scans available) when every
				 * exploded column is proven scalar.
				 */
				indexIsMultiKey = CompositeIndexOptInfoIsMultiKey(indexInfo,
																  &inPrefixMultiKeyBitMask);
				mergeNeedsTidDedup = MergeSortInPrefixNeedsTidDedup(
					&plan, indexIsMultiKey, inPrefixMultiKeyBitMask);

				/*
				 * Whether the children can be served as index-only scans is a query/index
				 * level decision, identical for every child. Resolve it lazily on the
				 * first child (-1 undetermined, 0 no, 1 yes) and reuse it for the rest.
				 * Index-only is disallowed only when a de-dup wrap will read the heap
				 * ctid, i.e. a multi-child MergeAppend whose exploded $in columns
				 * include a multi-key one (see below).
				 */
				int childrenIndexOnly = -1;
				for (int combo = 0; combo < numChildren; combo++)
				{
					CHECK_FOR_INTERRUPTS();

					List *childClauses = list_concat(list_copy(otherClauses),
													 list_copy(orderByClauses));
					for (int i = 0; i < numInOps; i++)
					{
						Expr *valueConst = (Expr *) list_nth(infoArray[i]->valueConsts,
															 counter[i]);
						OpExpr *pointExpr = (OpExpr *) make_opclause(
							BsonEqualMatchOperatorId(), BOOLOID, false,
							infoArray[i]->leftExpr, valueConst, InvalidOid, InvalidOid);
						pointExpr->opfuncid = BsonEqualMatchIndexFunctionId();

						RestrictInfo *pointRinfo =
							make_simple_restrictinfo(root, (Expr *) pointExpr);
						IndexClause *pointClause =
							BuildPointReadIndexClause(pointRinfo, infoArray[i]->indexcol);
						childClauses = lappend(childClauses, pointClause);

						/*
						 * The original $in clause remains in rel->baserestrictinfo, so
						 * without this the planner re-attaches it as a redundant recheck
						 * Filter on every child scan. Carry it back as a non-lossy
						 * placeholder whose rinfo pointer-matches the original: PG's
						 * is_redundant_with_indexclauses() then drops it from the child's
						 * qpqual. The placeholder contributes no index qual of its own
						 * (indexquals = NIL) -- the point-equality clause appended just
						 * above is what restricts this child to a single $in value. The
						 * lossy = false claim is sound only because of that sibling point
						 * clause: every row this child returns has the column fixed to one
						 * $in value and therefore satisfies $in (the per-value union across
						 * the MergeAppend supplies completeness). When an exploded $in
						 * column is multi-key a document can still match more than one
						 * branch; the de-dup wrap on the MergeAppend (see
						 * WrapPathWithTidDedup below) removes those repeats. This must run
						 * after the point clause is appended and once per $in column, since
						 * each child fixes all $in columns.
						 */
						Assert(infoArray[i]->inRinfo != NULL);
						IndexClause *coverClause = makeNode(IndexClause);
						coverClause->rinfo = infoArray[i]->inRinfo;
						coverClause->indexquals = NIL;
						coverClause->lossy = false;
						coverClause->indexcol = infoArray[i]->indexcol;
						coverClause->indexcols = NIL;
						childClauses = lappend(childClauses, coverClause);
					}

					/*
					 * Build the ordered index scan for this one combination of $in
					 * values -- i.e. one child path per point in the cartesian product.
					 * childClauses holds everything this child scans with: the shared
					 * non-$in index clauses, the shared suffix order-by clauses, and (the
					 * loop above) one point-equality clause per $in column plus its
					 * non-lossy cover clause, so the child is pinned to exactly one value
					 * on every $in column.
					 *
					 * create_index_path runs the index's cost callback, which reads those
					 * order-by clauses and fills in childPath->path.pathkeys (and the cost)
					 * for us, which the check below relies on.
					 */
					IndexPath *childPath = create_index_path(
						root, indexInfo, childClauses, NIL, NIL, NIL,
						ForwardScanDirection, false, NULL, 1, false);

					/*
					 * Verify the cost callback was able to push at least a leading
					 * prefix of the requested order onto this child scan. It only assigns
					 * pathkeys when the equality prefix and the sort suffix line up on the
					 * index; if the scan produced no usable order (pathkeys == NIL) or one
					 * that shares no leading key with the query sort (presorted == 0 --
					 * e.g. an unconstrained column sits between the $in prefix and the
					 * first sort key, or the direction cannot be served), then this index
					 * cannot stream rows in the requested order. Abandon the rewrite for
					 * this index entirely (the MergeAppend is only valid if every child is
					 * individually ordered) and fall back to the blocking Sort.
					 *
					 * When the child supplies only a leading prefix of the sort (the index
					 * orders the first N sort keys but not the rest), the MergeAppend
					 * advertises that prefix and create_ordered_paths sorts the remaining
					 * keys above it (a plain or incremental Sort, by cost). commonPresorted
					 * tracks the prefix length shared by all children.
					 */
					int presortedKeys = 0;
					pathkeys_count_contained_in(root->query_pathkeys,
												childPath->path.pathkeys, &presortedKeys);
					if (childPath->path.pathkeys == NIL || presortedKeys == 0)
					{
						childrenValid = false;
						break;
					}
					if (presortedKeys < commonPresorted)
					{
						commonPresorted = presortedKeys;
					}

					if (childrenIndexOnly < 0)
					{
						/*
						 * Index-only eligibility is identical for every child because the
						 * children differ only in their point values. Determine it once
						 * from the first child and reuse it for the rest.
						 *
						 * When TID de-duplication is required, all children must remain
						 * heap index scans because the de-dup node reads ctid. Per-path
						 * multi-key tracking allows an index-only scan on a multi-key
						 * index, so index-only eligibility does not imply that TID
						 * de-duplication is unnecessary. Keep this condition in sync with
						 * the de-dup wrap below.
						 */
						childrenIndexOnly =
							(!(mergeNeedsTidDedup && numChildren > 1) &&
							 MergeSortInPrefixChildrenSupportIndexOnly(root, rel,
																	   childPath,
																	   context)) ? 1 : 0;
					}

					if (childrenIndexOnly == 1)
					{
						childPath = MaybeMakeMergeSortInPrefixChildIndexOnly(root,
																			 childPath);
					}

					childPaths = lappend(childPaths, childPath);

					/* Advance the mixed-radix combination counter. */
					for (int i = numInOps - 1; i >= 0; i--)
					{
						if (++counter[i] < radix[i])
						{
							break;
						}

						counter[i] = 0;
					}
				}

				break;
			}

			case T_BitmapHeapScan:
			{
				/*
				 * The BitmapOr pushdown converts a BitmapOr of ordered per-branch
				 * composite index scans into a MergeAppend that streams already sorted,
				 * removing the blocking Sort. The default path requires branches to use
				 * the same index; a separate feature flag permits different indexes that
				 * provide identical pathkeys.
				 */
				BitmapHeapPath *bitmapPath = (BitmapHeapPath *) path;
				if (!IsA(bitmapPath->bitmapqual, BitmapOrPath))
				{
					continue;
				}

				BitmapOrPath *bitmapOrPath = (BitmapOrPath *) bitmapPath->bitmapqual;
				ListCell *subPathCell;
				IndexOptInfo *indexInfo = NULL;
				List *subPathPathKeys = NIL;
				childrenValid = true;
				childPaths = NIL;

				if (list_length(bitmapOrPath->bitmapquals) == 0)
				{
					continue;
				}

				Path *firstPath = linitial(bitmapOrPath->bitmapquals);
				if (!IsA(firstPath, IndexPath))
				{
					continue;
				}
				else
				{
					IndexPath *indexSubPath = (IndexPath *) firstPath;
					indexInfo = indexSubPath->indexinfo;
					subPathPathKeys = indexSubPath->path.pathkeys;
					pathkeys_count_contained_in(root->query_pathkeys,
												subPathPathKeys, &commonPresorted);
				}

				if (!IsBsonRegularIndexAm(indexInfo->relam))
				{
					continue;
				}

				indexIsMultiKey = CompositeIndexOptInfoIsMultiKey(indexInfo,
																  &inPrefixMultiKeyBitMask);

				/*
				 * The BitmapOr children are $or branches, not per-value point scans
				 * of an exploded $in, so the exploded-column argument does not apply
				 * here: any multi-key column can put a document under more than one
				 * branch. Keep the conservative whole-index answer.
				 */
				mergeNeedsTidDedup = indexIsMultiKey;

				/*
				 * Structural eligibility (ordered composite index with more than one
				 * path). A multi-key index is permitted: the MergeAppend built below is
				 * wrapped in a heap-TID de-dup CustomScan so a document reachable through
				 * more than one exploded $in branch is still returned once.
				 */
				if (!MergeSortInPrefixIndexEligible(indexInfo))
				{
					continue;
				}

				childrenValid = true;
				int32_t minOrderByColumn = INDEX_MAX_KEYS + 1;
				foreach(subPathCell, sortDetails)
				{
					SortIndexInputDetails *sortDetail = (SortIndexInputDetails *) lfirst(
						subPathCell);
					const char *sortPath = sortDetail->sortPath;

					int8_t indexSortDirection = 0;
					int columnNumber = GetCompositeOpClassColumnNumber(sortPath,
																	   indexInfo->
																	   opclassoptions[0],
																	   &indexSortDirection);
					if (columnNumber < 0 || columnNumber >= INDEX_MAX_KEYS)
					{
						childrenValid = false;
						break;
					}

					minOrderByColumn = Min(minOrderByColumn, columnNumber);
				}

				if (!childrenValid || minOrderByColumn >= INDEX_MAX_KEYS)
				{
					continue;
				}

				/* A bitmap or path is valid if and only if the filters preceding the order by are just
				 * equalities. Given that we guarantee that the order by is identical as a suffix, we
				 * only need to validate the the prefixes are equalities. We also capture each branch's
				 * equality bounds (see BitmapOrBranchEqBounds) so we can prove pairs of branches
				 * disjoint: MergeAppend does not deduplicate tuples the way BitmapOr does, so branches
				 * that are not provably disjoint would emit duplicate rows. When disjointness cannot be
				 * proven we do not reject the rewrite; instead a heap-TID de-dup wrap is added above the
				 * MergeAppend to drop the repeats.
				 */
				List *branchEqBoundsList = NIL;
				bool usesDifferentIndexes = false;
				foreach(subPathCell, bitmapOrPath->bitmapquals)
				{
					Path *subPath = (Path *) lfirst(subPathCell);
					if (!IsA(subPath, IndexPath))
					{
						childrenValid = false;
						break;
					}

					IndexPath *indexSubPath = (IndexPath *) subPath;
					if (indexSubPath->path.pathkeys == NIL)
					{
						/* No sort to push down */
						childrenValid = false;
						break;
					}

					bool usesDifferentIndex =
						indexInfo->indexoid != indexSubPath->indexinfo->indexoid;
					if (usesDifferentIndex && !EnableCrossIndexBitmapOrSortMerge)
					{
						childrenValid = false;
						break;
					}

					if (usesDifferentIndex)
					{
						if (!IsBsonRegularIndexAm(indexSubPath->indexinfo->relam))
						{
							childrenValid = false;
							break;
						}

						if (!MergeSortInPrefixIndexEligible(indexSubPath->indexinfo))
						{
							childrenValid = false;
							break;
						}

						bitmapOrNeedsDedup = true;
						usesDifferentIndexes = true;
					}

					if (!equal(subPathPathKeys, indexSubPath->path.pathkeys))
					{
						/* If the sorts don't match they're not eligible */
						childrenValid = false;
						break;
					}

					hasMergeSortMarker = IndexPathHasMergeSortInPrefixMarker(
						indexSubPath);
					if (hasMergeSortMarker)
					{
						/* This requires deduping similar to multi-key: handle this later
						 * but skip this for now.
						 */
						childrenValid = false;
						break;
					}
					if (indexSubPath->path.param_info != NULL)
					{
						childrenValid = false;
						break;
					}

					/*
					 * Matching pathkeys already prove this branch can provide the
					 * requested order. Cross-index branches are conservatively
					 * de-duplicated, so they do not need the same-index equality-bound
					 * analysis below.
					 */
					if (usesDifferentIndexes)
					{
						childPaths = lappend(childPaths, indexSubPath);
						continue;
					}

					/* Validate indexquals */
					ListCell *qualCell;
					bool equalityPrefixes[INDEX_MAX_KEYS] = { false };
					bool nonEqualityPrefixes[INDEX_MAX_KEYS] = { false };
					BitmapOrBranchEqBounds *branchBounds =
						palloc0(sizeof(BitmapOrBranchEqBounds));
					foreach(qualCell, indexSubPath->indexclauses)
					{
						IndexClause *indexClause = lfirst_node(IndexClause, qualCell);

						/*
						 * Walk the derived index quals rather than the original
						 * restriction clause. A single restriction can lower to
						 * several per-column index quals: e.g. an $elemMatch on a
						 * multi-key sub-document (city/area/grade) lowers to one
						 * per-column bound each, and its original clause carries the
						 * elemMatch root path, which maps to no single index column.
						 * The derived quals expose exactly the per-column
						 * equality/range bounds the disjointness check needs, and
						 * they are already collation-resolved when the query carries
						 * a collation.
						 */
						ListCell *derivedCell;
						foreach(derivedCell, indexClause->indexquals)
						{
							RestrictInfo *derivedRinfo =
								lfirst_node(RestrictInfo, derivedCell);
							Expr *clause = derivedRinfo->clause;

							if (!IsA(clause, OpExpr))
							{
								childrenValid = false;
								break;
							}

							Expr *clauseArg = lsecond(((OpExpr *) clause)->args);
							if (!IsA(clauseArg, Const))
							{
								/* We only support const args for now */
								childrenValid = false;
								break;
							}

							Const *clauseConst = (Const *) clauseArg;
							if (clauseConst->constisnull)
							{
								/* We don't support null const args for now */
								childrenValid = false;
								break;
							}

							int32_t indexStrategy = 0;
							int columnNumber = ProcessSingleCompositeFilter(
								(Node *) clause,
								indexSubPath->indexinfo->opclassoptions[0],
								equalityPrefixes, nonEqualityPrefixes,
								&indexStrategy);
							if (columnNumber < 0)
							{
								childrenValid = false;
								break;
							}

							/*
							 * Capture the equality bound so the pairwise
							 * disjointness check below can prove two branches never
							 * match the same document. Both genuine point-equality
							 * (@=) and an $elemMatch whose sole inner op is an
							 * equality bound the column to a single scalar;
							 * TryGetBranchEqualityValue reads the actual scalar out
							 * of either shape (for $elemMatch it digs the inner
							 * "value" out of the elemMatchIndexOp spec rather than
							 * comparing spec documents).
							 *
							 * NOTE: for a multi-key array path an $elemMatch equality
							 * bounds a single array element, not the whole document,
							 * so two "disjoint" branches can still both match a
							 * document that has different array elements satisfying
							 * each branch. That is accepted here (duplicate rows are
							 * handled by a dedup layer above the MergeAppend); the
							 * goal of this capture is to expose the sort pushdown.
							 */
							if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_EQUAL &&
								columnNumber < INDEX_MAX_KEYS)
							{
								bson_value_t eqValue = { 0 };
								if (TryGetBranchEqualityValue((OpExpr *) clause,
															  &eqValue))
								{
									branchBounds->hasEquality[columnNumber] = true;
									branchBounds->values[columnNumber] = eqValue;
								}
							}
						}

						if (!childrenValid)
						{
							break;
						}
					}

					if (!childrenValid)
					{
						break;
					}

					branchEqBoundsList = lappend(branchEqBoundsList, branchBounds);
					childPaths = lappend(childPaths, indexSubPath);
				}

				/*
				 * MergeAppend concatenates its children without deduplicating
				 * tuples. Two branches are treated as disjoint when some index
				 * column is bound to different equality constants in both. For a
				 * scalar column this proves the branches never share a document,
				 * so no de-dup is required. When no distinguishing equality
				 * exists (or a multi-key array column is involved, where an
				 * $elemMatch equality only bounds a single array element), the
				 * branches may both match the same document, so the rewrite still
				 * proceeds but records that a heap-TID de-dup wrap is needed above
				 * the MergeAppend to remove the repeats.
				 */
				if (childrenValid && usesDifferentIndexes)
				{
					bitmapOrNeedsDedup = true;
				}
				else if (childrenValid)
				{
					/*
					 * Compare the per-branch equality scalars under the index's
					 * collation, read straight from the index options. This
					 * points into the reloptions buffer (no allocation) instead
					 * of materializing the sort detail's collation text.
					 */
					const char *collationString = NULL;
					if (indexInfo->opclassoptions != NULL &&
						indexInfo->opclassoptions[0] != NULL)
					{
						uint32_t indexCollationLength = 0;
						Get_Index_Collation_Option(
							(BsonGinIndexOptionsBase *) indexInfo->opclassoptions[0],
							collation, collationString, indexCollationLength);
					}

					int numBranches = list_length(branchEqBoundsList);
					for (int outer = 0;
						 outer < numBranches && !bitmapOrNeedsDedup;
						 outer++)
					{
						BitmapOrBranchEqBounds *outerBounds =
							(BitmapOrBranchEqBounds *) list_nth(branchEqBoundsList,
																outer);
						for (int inner = outer + 1;
							 inner < numBranches && !bitmapOrNeedsDedup;
							 inner++)
						{
							BitmapOrBranchEqBounds *innerBounds =
								(BitmapOrBranchEqBounds *) list_nth(
									branchEqBoundsList, inner);

							bool disjoint = false;
							for (int col = 0; col < INDEX_MAX_KEYS; col++)
							{
								if (outerBounds->hasEquality[col] &&
									innerBounds->hasEquality[col] &&
									!BsonValueEqualsWithCollation(
										&outerBounds->values[col],
										&innerBounds->values[col],
										collationString))
								{
									disjoint = true;
									break;
								}
							}

							if (!disjoint)
							{
								/*
								 * This pair is not provably disjoint, so the
								 * MergeAppend may return a shared document once
								 * per branch. Keep the rewrite and de-dup above
								 * the MergeAppend below. One such pair is enough
								 * to require the wrap, so stop checking.
								 */
								bitmapOrNeedsDedup = true;
							}
						}
					}
				}

				if (branchEqBoundsList != NIL)
				{
					list_free_deep(branchEqBoundsList);
				}

				if (!childrenValid)
				{
					if (list_length(childPaths) > 0)
					{
						list_free(childPaths);
					}

					continue;
				}

				/* When Native Planner IOS is enabled, we will no longer see IndexOnlyScan children paths
				 * inside a Bitmap Or, so we should check if vanilla Index Paths, can be converted to IDOS
				 * within the merge append path. */
				if (IsNativePlannerIndexOnlyScanEnabled() &&
					!mergeNeedsTidDedup && !bitmapOrNeedsDedup)
				{
					ListCell *childCell;
					foreach(childCell, childPaths)
					{
						IndexPath *childPath = lfirst_node(IndexPath, childCell);
						if (childPath->indexinfo->canreturn[0])
						{
							lfirst(childCell) = MakeMergeSortNativeIndexOnlyScan(
								root, childPath);
						}
					}
				}

				markedPathsToRemove = lappend(markedPathsToRemove, sourcePath);
				break;
			}

			default:
			{
				continue;
			}
		}

		if (!childrenValid || childPaths == NIL)
		{
			continue;
		}

		if (list_length(childPaths) == 1)
		{
			/* A single $in value just needs the ordered scan, no merge. */
			Path *singleChildPath = (Path *) linitial(childPaths);

			/*
			 * The marked source path advertised placeholder pathkeys at the cost
			 * of a plain scan; it has now served its purpose (keeping the
			 * candidate alive through add_path) and is replaced by this ordered
			 * scan. Remove it so the fake pathkeys cannot reach execution. We
			 * deliberately keep the ordered scan's own honest cost: it carries the
			 * index-ordered prefix of the requested sort, so it survives add_path
			 * on its pathkeys regardless of cost, and an accurate cost lets
			 * higher-level planning (LIMIT, joins, a sort for any uncovered
			 * suffix) choose correctly.
			 */
			if (hasMergeSortMarker)
			{
				markedPathsToRemove = lappend(markedPathsToRemove, sourcePath);
			}

			pathsToAdd = lappend(pathsToAdd, singleChildPath);
		}
		else
		{
			/*
			 * Advertise only the leading sort prefix the children share. When that
			 * is the full sort, this is root->query_pathkeys and no Sort is needed
			 * above; when it is a strict prefix, create_ordered_paths sorts the
			 * remaining keys above the MergeAppend (a plain or incremental Sort,
			 * chosen by cost).
			 */
			List *mergePathKeys = list_copy_head(root->query_pathkeys,
												 commonPresorted);
			MergeAppendPath *mergePath = create_merge_append_path(
				root, rel, childPaths,
#if PG_VERSION_NUM >= 190000
				NIL,
#endif
				mergePathKeys, NULL);

			/*
			 * As above: drop the marked source path once the MergeAppend that
			 * supersedes it is built, but keep the MergeAppend's honest cost from
			 * create_merge_append_path. Overwriting it with the source (plain
			 * scan) cost would understate the true cost of the per-value child
			 * scans and skew downstream cost comparisons.
			 */
			if (hasMergeSortMarker)
			{
				markedPathsToRemove = lappend(markedPathsToRemove, sourcePath);
			}

			/*
			 * A document can be reached through more than one branch -- when a
			 * multi-key column is one of the exploded $in columns (its array holds
			 * several matching values), or on any index whose $or branches were not
			 * proven pairwise disjoint above -- so the MergeAppend, which does not
			 * de-duplicate across children, would return it once per branch. Wrap it
			 * in a heap-TID de-dup CustomScan, which drops the repeats while
			 * preserving the merge order. When every exploded column is scalar and
			 * the branches are provably disjoint no de-dup is needed: each document
			 * matches exactly one branch.
			 */
			Path *finalMergePath = (Path *) mergePath;
			if (mergeNeedsTidDedup || bitmapOrNeedsDedup)
			{
				finalMergePath = WrapPathWithTidDedup(finalMergePath);
			}

			pathsToAdd = lappend(pathsToAdd, finalMergePath);
		}
	}

	rel->pathlist = RemoveReplacedMergeSortInPrefixMarkedPaths(rel->pathlist,
															   markedPathsToRemove);
	RemoveMergeSortInPrefixMarkersFromPaths(rel->pathlist);
	RemoveMergeSortInPrefixMarkersFromPaths(rel->partial_pathlist);

	foreach(pathCell, pathsToAdd)
	{
		add_path(rel, (Path *) lfirst(pathCell));
	}
}


/*
 * build_index_paths builds a single index_clauses list and hands the same
 * pointer to every create_index_path call (forward / backward / parallel
 * siblings); create_index_path stores it without copying, so those sibling
 * IndexPaths all alias the same list. Any code that appends to or trims
 * path->indexclauses during cost estimation must therefore give the path its
 * own copy first when the index supports a parallel scan, otherwise the
 * in-place mutation (which may repalloc the list out from under a sibling)
 * corrupts the aliased parallel path so it is discarded and the plan falls
 * back to a scan that lost the pushed-down clauses.
 *
 * The order-by trim mutates path->indexclauses within a
 * TraverseIndexPathForCompositeIndex pass, so this copy-on-write keys off the
 * original shared list pointer: it copies only while path->indexclauses still
 * aliases sharedIndexClauses, and is a no-op once the path already owns a
 * private list. That keeps the copy to at most one per path.
 */
static void
EnsureIndexClausesOwned(IndexPath *path, List *sharedIndexClauses)
{
	if (path->indexinfo->amcanparallel &&
		path->indexclauses == sharedIndexClauses)
	{
		path->indexclauses = list_copy(path->indexclauses);
	}
}


static void
ProcessOrderByStatements(PlannerInfo *root,
						 IndexPath *path,
						 int32_t minOrderByColumn,
						 int32_t maxOrderByColumn, bool isMultiKeyIndex,
						 bool hasPerPathMetadata,
						 uint32_t multiKeyBitMask,
						 bool mayHaveReducedCorrelatedTerms,
						 bool prunedCorrelatedIndexQuals,
						 const char *queryOrderPaths[INDEX_MAX_KEYS],
						 bool equalityPrefixes[INDEX_MAX_KEYS],
						 bool nonEqualityPrefixes[INDEX_MAX_KEYS],
						 int32_t pathSortOrders[INDEX_MAX_KEYS])
{
	int i = 0, sortDetailsIndex = 0;

	bool hasGroupby = false;
	bool isOrderById = false;
	bool hasDistinct = false;
	List *sortDetails = GetSortDetails(root, path->path.parent->relid, &hasGroupby,
									   &isOrderById, &hasDistinct);

	if (list_length(sortDetails) == 0)
	{
		return;
	}

	if (isMultiKeyIndex && (hasDistinct || hasGroupby))
	{
		/*
		 * A group-by can only stream off a multi-key composite ordered index
		 * when none of the grouped/ordered (sort) columns are themselves
		 * multi-key: a multi-key sort column yields one index tuple per array
		 * element with a distinct sort value, so the grouped order (and the
		 * group keys) would be unsound. A multi-key path in the equality
		 * *prefix* ahead of the sort columns is permitted -- the sort columns
		 * stay scalar-ordered -- and the scan's de-duplication preserves one row
		 * per document when the prefix emits multiple matching index tuples.
		 *
		 * This relaxation requires per-path multi-key metadata (an "mkp" index)
		 * so we can tell which individual columns are multi-key, and is gated
		 * behind a dedicated, default-off flag. Without it we conservatively
		 * refuse the whole pushdown.
		 *
		 */

		/* Distinct also sets hasGroupby, so its flag must take precedence. */
		bool pushdownEnabled = hasDistinct ? EnableDistinctMultiKeySortPushdown :
							   (hasGroupby && EnableGroupByMultiKeySortPushdown);

		bool rejectGroupByPushdown = true;
		if (pushdownEnabled && hasPerPathMetadata)
		{
			rejectGroupByPushdown = false;
			for (int col = minOrderByColumn; col <= maxOrderByColumn; col++)
			{
				/* Reject when a grouped/ordered sort column is itself multi-key. */
				if (pathSortOrders[col] != 0 &&
					(multiKeyBitMask & (UINT32_C(1) << col)) != 0)
				{
					rejectGroupByPushdown = true;
					break;
				}
			}
		}

		if (rejectGroupByPushdown)
		{
			list_free_deep(sortDetails);
			return;
		}
	}

	List *indexOrderBys = NIL;
	List *indexPathKeys = NIL;
	List *indexOrderbyCols = NIL;

	/*
	 * Group keys only need equal values to be adjacent, so either direction is
	 * valid. Let the first non-group sort key choose the physical scan direction.
	 * Without a sort suffix, prefer the index's forward direction.
	 */
	int32_t determinedSortOrder = 0;
	int32_t directionSortDetailsIndex = 0;
	for (i = minOrderByColumn; i <= maxOrderByColumn; i++)
	{
		if (pathSortOrders[i] == 0)
		{
			continue;
		}

		SortIndexInputDetails *sortDetailsInput =
			(SortIndexInputDetails *) list_nth(sortDetails,
											   directionSortDetailsIndex++);
		if (strcmp(sortDetailsInput->sortPath, queryOrderPaths[i]) != 0)
		{
			break;
		}

		if (!sortDetailsInput->isGroupBy)
		{
			determinedSortOrder = pathSortOrders[i];
			break;
		}
	}

	if (determinedSortOrder == 0)
	{
		determinedSortOrder = 1;
	}

	i = 0;
	for (; i < minOrderByColumn; i++)
	{
		/*
		 * Every column before the order-by must be pinned to a single index
		 * term, otherwise the scan makes one ordered run per distinct prefix
		 * term and the order-by column is only sorted within a run. Equality
		 * alone is not enough: $eq against null or an array is an equality that
		 * spans several terms. See IsSinglePointEqualityValue.
		 */
		if (!equalityPrefixes[i])
		{
			/* No orderby on the column */
			list_free_deep(sortDetails);
			return;
		}
	}

	for (i = minOrderByColumn; i <= maxOrderByColumn; i++)
	{
		if (isMultiKeyIndex)
		{
			/*
			 * Treat this order-by column as multi-key if its own path bit is set
			 * or the bitmask is unavailable.
			 */
			bool isMultiKeyPath = multiKeyBitMask == 0 ||
								  ((multiKeyBitMask & (UINT32_C(1) << i)) != 0);

			/* For a multi-key index, all order by related paths must have no filter specifications */
			if (isMultiKeyPath && (nonEqualityPrefixes[i] || equalityPrefixes[i]))
			{
				break;
			}

			/* Another multi-key filter can prune correlated elements that determine
			 * this array path's sort key, even though this path has no filter.
			 */
			bool hasOtherMultiKeyFilter = false;
			if (isMultiKeyPath && pathSortOrders[i] != 0)
			{
				for (int otherCol = 0; otherCol < INDEX_MAX_KEYS; otherCol++)
				{
					if (otherCol == i ||
						!(equalityPrefixes[otherCol] ||
						  nonEqualityPrefixes[otherCol]))
					{
						continue;
					}

					if (multiKeyBitMask == 0 ||
						(multiKeyBitMask & (UINT32_C(1) << otherCol)) != 0)
					{
						hasOtherMultiKeyFilter = true;
						break;
					}
				}
			}

			if (hasOtherMultiKeyFilter)
			{
				break;
			}
		}

		if (mayHaveReducedCorrelatedTerms && !prunedCorrelatedIndexQuals &&
			i > 0)
		{
			/* For reduced correlated indexes, if the order by is on a path that's not the first path,
			 * the runtime will prune the intermediate quals, and so we must disallow the orderby
			 */
			break;
		}

		if (mayHaveReducedCorrelatedTerms && i > 0 && pathSortOrders[i] != 0 &&
			strchr(queryOrderPaths[i], '.') != NULL)
		{
			/*
			 * This mirrors the rejection of order by on dotted secondary paths in
			 * GetCompositeTraverseOptionSinglePath (bson_gin_composite_entrypoint.c),
			 * which now allows them when enable_reduced_correlated_non_multikey_order_by
			 * is on because it cannot tell whether the index is multi-key. Even when
			 * the correlated quals are pruned at planning time, a multi-key index
			 * orders a document by the value of the element that matched the
			 * prefix, while the sort key of an array path is the smallest value
			 * across all its elements.
			 */
			break;
		}

		/* From this point, onwards, each path must either have an order or a valid filter
		 * for the path.
		 */
		if (pathSortOrders[i] != 0)
		{
			/* This path has an order by */
			SortIndexInputDetails *sortDetailsInput =
				(SortIndexInputDetails *) list_nth(sortDetails, sortDetailsIndex);

			if (strcmp(sortDetailsInput->sortPath, queryOrderPaths[i]) != 0)
			{
				/* The order by path does not match the index path */
				break;
			}

			int32_t effectiveSortOrder = pathSortOrders[i];
			Expr *sortDatum = sortDetailsInput->sortDatum;
			if (sortDetailsInput->isGroupBy)
			{
				/*
				 * Keep every group key on the physical direction selected above.
				 * pathSortOrders is relative to the index column direction, so use
				 * it to recover that direction and build the matching group datum.
				 */
				effectiveSortOrder = determinedSortOrder;
				int32_t querySortDirection =
					SortPathKeyStrategy(sortDetailsInput->sortPathKey) ==
					BTGreaterStrategyNumber ? -1 : 1;
				int32_t indexSortDirection =
					SortDirectionCombine(querySortDirection, pathSortOrders[i]);
				int32_t groupSortDirection =
					SortDirectionCombine(indexSortDirection, effectiveSortOrder);

				pgbsonelement groupSortElement;
				groupSortElement.path = sortDetailsInput->sortPath;
				groupSortElement.pathLength = strlen(sortDetailsInput->sortPath);
				groupSortElement.bsonValue.value_type = BSON_TYPE_INT32;
				groupSortElement.bsonValue.value.v_int32 = groupSortDirection;
				sortDatum = (Expr *) MakeBsonConst(
					PgbsonElementToPgbson(&groupSortElement));
			}
			else if (effectiveSortOrder != determinedSortOrder)
			{
				/* Can no longer push any further orderby to this index */
				break;
			}

			sortDetailsIndex++;

			/* Path sort order matches the currently determined index sort order */
			/* Now we've reached the first orderby */
			OpExpr *orderElement;
			if (sortDetailsInput->funcOid == BsonOrderByIndexFunctionOid() ||
				sortDetailsInput->funcOid == BsonOrderByIndexReverseFunctionOid() ||
				sortDetailsInput->funcOid == BsonOrderByIndexWithCollationFunctionOid() ||
				sortDetailsInput->funcOid ==
				BsonOrderByIndexWithCollationReverseFunctionOid())
			{
				Oid indexOperator = BsonOrderByBsonIndexTypeOperatorId();

				/* sortDatum in the index order case we push is the index sort datum */
				pgbsonelement sortElement;
				sortElement.path = sortDetailsInput->sortPath;
				sortElement.pathLength = strlen(sortDetailsInput->sortPath);
				sortElement.bsonValue.value_type = BSON_TYPE_INT32;
				sortElement.bsonValue.value.v_int32 =
					SortPathKeyStrategy(sortDetailsInput->sortPathKey) ==
					BTGreaterStrategyNumber ?
					-1 : 1;
				pgbson *sortDatum = PgbsonElementToPgbson(&sortElement);
				Const *sortConst = makeConst(BsonTypeId(), -1, InvalidOid, -1,
											 PointerGetDatum(sortDatum),
											 false, false);

				orderElement = (OpExpr *) make_opclause(
					indexOperator, BsonIndexTermTypeId(), false,
					(Expr *) sortDetailsInput->sortVar,
					(Expr *) sortConst,
					InvalidOid, InvalidOid);
				orderElement->opfuncid = get_opcode(indexOperator);
			}
			else
			{
				Oid indexOperator = effectiveSortOrder < 0 ?
									BsonOrderByReverseIndexOperatorId() :
									BsonOrderByIndexOperatorId();
				orderElement = (OpExpr *) make_opclause(
					indexOperator, BsonTypeId(), false,
					(Expr *) sortDetailsInput->sortVar,
					sortDatum,
					InvalidOid, InvalidOid);
				orderElement->opfuncid = get_opcode(indexOperator);
			}

			indexOrderBys = lappend(indexOrderBys, orderElement);
			indexPathKeys = lappend(indexPathKeys, sortDetailsInput->sortPathKey);
			indexOrderbyCols = lappend_int(indexOrderbyCols, 0);
		}
		else if (!equalityPrefixes[i])
		{
			/*
			 * For index (a, b, c) and sort (a, c), b must be pinned to one
			 * index term. Equality to null also scans missing-field terms;
			 * array equality can scan the array and its first element. For a
			 * fixed a, c is ordered only within each b term, not across terms,
			 * so retain only the already proven sort prefix.
			 */
			break;
		}
	}

	path->indexorderbys = indexOrderBys;
	path->indexorderbycols = indexOrderbyCols;
	path->path.pathkeys = indexPathKeys;

	list_free_deep(sortDetails);
}


static bool
PopulateQueryPathAndValueFromOpExpr(OpExpr *opExpr, const char **queryPathString,
									bson_value_t *queryValue)
{
	Expr *queryVal = lsecond(opExpr->args);
	queryValue->value_type = BSON_TYPE_EOD;
	if (IsA(queryVal, Const))
	{
		Const *queryConst = (Const *) queryVal;
		pgbson *queryBson = DatumGetPgBson(queryConst->constvalue);

		pgbsonelement queryElement;
		PgbsonToSinglePgbsonElement(queryBson, &queryElement);
		*queryPathString = queryElement.path;
		*queryValue = queryElement.bsonValue;
		return true;
	}
	else if (IsA(queryVal, FuncExpr))
	{
		FuncExpr *funcExpr = (FuncExpr *) queryVal;
		if (funcExpr->funcid ==
			DocumentDBApiInternalBsonLookupExtractFilterExpressionFunctionOid() &&
			list_length(funcExpr->args) >= 2)
		{
			Expr *secondArg = lsecond(funcExpr->args);
			if (IsA(secondArg, Const) && !castNode(Const, secondArg)->constisnull)
			{
				Const *secondConst = (Const *) secondArg;

				pgbsonelement queryElement;
				PgbsonToSinglePgbsonElementWithCollation(DatumGetPgBson(
															 secondConst->
															 constvalue),
														 &queryElement);
				*queryPathString = queryElement.path;
				return true;
			}
		}
		else if (funcExpr->funcid == BsonDollarMergeExtractFilterFunctionOid() &&
				 list_length(funcExpr->args) >= 2)
		{
			Expr *secondArg = lsecond(funcExpr->args);
			if (IsA(secondArg, Const) && !castNode(Const, secondArg)->constisnull)
			{
				Const *secondConst = (Const *) secondArg;
				*queryPathString = TextDatumGetCString(secondConst->constvalue);
				return true;
			}
		}
		else if (funcExpr->funcid == BsonExpressionGetWithLetFunctionOid() &&
				 list_length(funcExpr->args) >= 4)
		{
			Expr *secondArg = lsecond(funcExpr->args);
			if (IsA(secondArg, Const) && !castNode(Const, secondArg)->constisnull)
			{
				Const *thirdConst = (Const *) secondArg;

				pgbsonelement queryElement;
				PgbsonToSinglePgbsonElementWithCollation(DatumGetPgBson(
															 thirdConst->
															 constvalue),
														 &queryElement);
				*queryPathString = queryElement.path;
				return true;
			}
		}
	}

	*queryPathString = NULL;
	return false;
}


/*
 * IsSinglePointEqualityValue returns true when an equality against queryValue
 * is served by exactly one index term, so the column it applies to is pinned to
 * a single value for the whole scan.
 *
 * Two value shapes are equalities that do not resolve to a single term:
 *
 *  - null, which is served by the range (MinKey, null] so that undefined terms
 *    (a missing field or an empty array) match as well. See SetEqualityBound.
 *  - an array, which is served by two alternative bounds: the array as a whole
 *    and its first element. See SetArrayEqualityBound.
 *
 * A value that is not known at planning time cannot be shown to be a point
 * either, so it is treated the same way.
 */
static bool
IsMultiValueEqualityClause(const bson_value_t *optionalQueryValue)
{
	if (!EnableSkipSortPushdownForNonPointEqualities)
	{
		return false;
	}

	return optionalQueryValue != NULL &&
		   (optionalQueryValue->value_type == BSON_TYPE_EOD ||
			optionalQueryValue->value_type == BSON_TYPE_NULL ||
			optionalQueryValue->value_type == BSON_TYPE_ARRAY);
}


static void
IndexStrategyClassify(int32_t indexStrategy, bool *equalityPrefixes,
					  bool *nonEqualityPrefixes,
					  Oid opNo, bool isPartialFilterExpr, const
					  bson_value_t *optionalQueryValue,
					  int8_t *orderScanDirection, int32_t *outputIndexStrategy)
{
	*outputIndexStrategy = indexStrategy;
	switch (indexStrategy)
	{
		case BSON_INDEX_STRATEGY_DOLLAR_EQUAL:
		{
			if (IsMultiValueEqualityClause(optionalQueryValue))
			{
				*nonEqualityPrefixes = true;
			}
			else
			{
				*equalityPrefixes = true;
			}

			break;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
		{
			/* this is not a full scan (only exists: true is allowed) */
			if (optionalQueryValue->value_type != BSON_TYPE_MINKEY)
			{
				*nonEqualityPrefixes = true;
			}

			break;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
		{
			/* this is not a full scan (only <= MaxKey is allowed) */
			if (optionalQueryValue->value_type != BSON_TYPE_MAXKEY)
			{
				*nonEqualityPrefixes = true;
			}

			break;
		}

		case BSON_INDEX_STRATEGY_INVALID:
		{
			if (opNo == BsonRangeMatchOperatorOid() &&
				optionalQueryValue->value_type != BSON_TYPE_EOD)
			{
				*outputIndexStrategy = BSON_INDEX_STRATEGY_DOLLAR_RANGE;
				DollarRangeParams rangeParams = { 0 };
				InitializeQueryDollarRange(optionalQueryValue, &rangeParams);

				if (rangeParams.isElemMatch)
				{
					ElemMatchIndexOpStrategyClassify(&rangeParams, outputIndexStrategy,
													 equalityPrefixes,
													 nonEqualityPrefixes);
				}
				else if (!rangeParams.isFullScan)
				{
					*nonEqualityPrefixes = true;
				}

				*orderScanDirection = rangeParams.orderScanDirection;
			}
			else if (isPartialFilterExpr && opNo == BsonEqualMatchRuntimeOperatorId())
			{
				if (IsMultiValueEqualityClause(optionalQueryValue))
				{
					*nonEqualityPrefixes = true;
				}
				else
				{
					*equalityPrefixes = true;
				}
			}
			else
			{
				*nonEqualityPrefixes = true;
			}

			break;
		}

		default:
		{
			/* Track the filters as being a non-equality (range predicate) */
			*nonEqualityPrefixes = true;
			break;
		}
	}
}


void
ElemMatchIndexOpStrategyClassify(DollarRangeParams *params,
								 int32_t *queryStrategy,
								 bool *equalityPrefixes,
								 bool *nonEqualityPrefixes)
{
	bson_iter_t elemMatchIter;
	bool hasStrategies = false;
	BsonValueInitIterator(&params->elemMatchValue, &elemMatchIter);
	while (bson_iter_next(&elemMatchIter))
	{
		bson_iter_t innerIter;
		if (bson_iter_recurse(&elemMatchIter, &innerIter))
		{
			BsonIndexStrategy strat = BSON_INDEX_STRATEGY_INVALID;
			bson_value_t queryValue = { 0 };
			while (bson_iter_next(&innerIter))
			{
				const char *key = bson_iter_key(&innerIter);
				const bson_value_t *value = bson_iter_value(&innerIter);
				if (strcmp(key, "op") == 0)
				{
					strat = (BsonIndexStrategy) BsonValueAsInt32(value);
				}
				else if (strcmp(key, "value") == 0)
				{
					queryValue = *value;
				}
			}

			bool isPartialFilterExpr = false;
			int8_t indexSortDirection = 0;
			hasStrategies = true;
			IndexStrategyClassify(strat, equalityPrefixes, nonEqualityPrefixes,
								  InvalidOid, isPartialFilterExpr, &queryValue,
								  &indexSortDirection, queryStrategy);
		}
	}

	if (!hasStrategies)
	{
		*nonEqualityPrefixes = true;
	}
}


static bool
TryGetElemMatchHasMultiSegmentSubpath(const DollarRangeParams *params,
									  bool *hasMultiSegmentSubpath)
{
	Assert(params);
	Assert(hasMultiSegmentSubpath);
	*hasMultiSegmentSubpath = false;

	if (!params->isElemMatch || params->elemMatchValue.value_type != BSON_TYPE_ARRAY)
	{
		return false;
	}

	bson_iter_t elemMatchIter;
	BsonValueInitIterator(&params->elemMatchValue, &elemMatchIter);

	/*
	 * Path-level metadata is repeated on every operation in elemMatchIndexOp, so
	 * reading the first operation is sufficient.
	 *
	 * TODO: Store elemMatchIndexOp as a document with path-level metadata and a
	 * separate operations array, rather than repeating metadata per operation.
	 */
	bson_iter_t fieldIter;
	if (!bson_iter_find_descendant(
			&elemMatchIter,
			"0.hasMultiSegmentSubpath",
			&fieldIter
			))
	{
		return false;
	}

	*hasMultiSegmentSubpath = BsonValueAsBool(bson_iter_value(&fieldIter));
	return true;
}


static int32_t
UpdateEqualityPrefixesAndGetSortOrder(const char *queryPath, bytea *opClassOptions,
									  OpExpr *expr, bool isPartialFilterExpr,
									  const bson_value_t *optionalQueryValue,
									  bool equalityPrefixes[INDEX_MAX_KEYS],
									  bool nonEqualityPrefixes[INDEX_MAX_KEYS],
									  int32_t *outputColumnNumber,
									  int8_t *indexSortDirection,
									  int32_t *indexStrategy)
{
	int columnNumber = GetCompositeOpClassColumnNumber(queryPath,
													   opClassOptions,
													   indexSortDirection);

	*outputColumnNumber = columnNumber;

	/* Collect orderby clauses here */
	if (columnNumber < 0)
	{
		return 0;
	}

	int8_t orderScanDirection = 0;
	const MongoIndexOperatorInfo *info =
		GetMongoIndexOperatorByPostgresOperatorId(expr->opno);
	IndexStrategyClassify(info->indexStrategy, &equalityPrefixes[columnNumber],
						  &nonEqualityPrefixes[columnNumber],
						  expr->opno, isPartialFilterExpr, optionalQueryValue,
						  &orderScanDirection, indexStrategy);

	return orderScanDirection;
}


static int
ProcessSingleCompositeFilter(Node *predQual, bytea *opClassOptions,
							 bool equalityPrefixes[INDEX_MAX_KEYS],
							 bool nonEqualityPrefixes[INDEX_MAX_KEYS],
							 int32_t *indexStrategy)
{
	/* walk the index predicates and check if they match the index */
	if (!IsA(predQual, OpExpr))
	{
		return -1;
	}

	OpExpr *expr = (OpExpr *) predQual;

	const char *queryPath = NULL;
	bson_value_t optionalQueryValue = { 0 };
	if (!PopulateQueryPathAndValueFromOpExpr(expr, &queryPath, &optionalQueryValue))
	{
		return -1;
	}

	if (queryPath == NULL)
	{
		return -1;
	}

	int columnNumber = -1;
	int8_t indexSortDirection = -1;
	bool isPartialFilterExpr = true;
	UpdateEqualityPrefixesAndGetSortOrder(
		queryPath, opClassOptions, expr, isPartialFilterExpr,
		&optionalQueryValue, equalityPrefixes, nonEqualityPrefixes, &columnNumber,
		&indexSortDirection, indexStrategy);

	return columnNumber;
}


/*
 * Some of the quals for order by can come from the PFE:
 * Consider a case where you have an index (a, b, c) with a pfe b = 1
 * where you have a = 1, b = 1, order by c. b = 1 gets stripped since it
 * matches the PFE exactly, so this code only sees a = 1, fullscan(c).
 * This should be considered valid for order by since the PFE covers the
 * missing column. This is tracked by walking the PFE here.
 *
 * Similarly, consider the index (a) with pfe a = 1.
 * While this may seem like a corner case, this is still valid, and in this
 * case we can push down to the index as the first column is found from the PFE.
 * Or an index with (a) with PFE a > 1 where teh query predicate is a > 1. Similarly
 * we need to walk the PFEs to ensure we capture whether the first path is specified.
 */
static bool
ProcessCompositePartialFilter(List *indexPredicate, bytea *opClassOptions,
							  bool equalityPrefixes[INDEX_MAX_KEYS],
							  bool nonEqualityPrefixes[INDEX_MAX_KEYS],
							  bool allFilterPrefixes[INDEX_MAX_KEYS])
{
	ListCell *cell;
	bool hasFirstPathSpecified = false;
	foreach(cell, indexPredicate)
	{
		Node *predQual = (Node *) lfirst(cell);

		/* walk the index predicates and check if they match the index */
		int indexStrategyIgnore = 0;
		int columnNumber = ProcessSingleCompositeFilter(predQual, opClassOptions,
														equalityPrefixes,
														nonEqualityPrefixes,
														&indexStrategyIgnore);
		if (columnNumber < 0)
		{
			continue;
		}

		allFilterPrefixes[columnNumber] = true;

		if (columnNumber == 0)
		{
			hasFirstPathSpecified = true;
		}
	}

	return hasFirstPathSpecified;
}


/* Marks a retained $elemMatch qual so execution trusts planner-side RCT pruning. */
static RestrictInfo *
MarkReducedCorrelatedIndexQualPlanned(RestrictInfo *indexQual)
{
	OpExpr *opExpr = (OpExpr *) indexQual->clause;
	Const *queryConst = (Const *) lsecond(opExpr->args);
	pgbson *query = DatumGetPgBson(queryConst->constvalue);
	pgbsonelement queryElement;
	const char *collation =
		PgbsonToSinglePgbsonElementWithCollation(query, &queryElement);

	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	pgbson_writer valueWriter;
	PgbsonWriterStartDocument(&writer, queryElement.path, queryElement.pathLength,
							  &valueWriter);

	bson_iter_t valueIter;
	BsonValueInitIterator(&queryElement.bsonValue, &valueIter);
	while (bson_iter_next(&valueIter))
	{
		const char *key = bson_iter_key(&valueIter);
		if (strcmp(key, ReducedCorrelatedBoundsPlanAppliedKey) == 0)
		{
			continue;
		}

		const bson_value_t *value = bson_iter_value(&valueIter);
		if (strcmp(key, "elemMatchIndexOp") == 0)
		{
			if (value->value_type != BSON_TYPE_ARRAY)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
								errmsg(
									"$elemMatch index operator must contain an array")));
			}

			pgbson_array_writer arrayWriter;
			PgbsonWriterStartArray(&valueWriter, key, strlen(key), &arrayWriter);

			bson_iter_t elemMatchIter;
			BsonValueInitIterator(value, &elemMatchIter);
			while (bson_iter_next(&elemMatchIter))
			{
				const bson_value_t *operation = bson_iter_value(&elemMatchIter);
				if (operation->value_type != BSON_TYPE_DOCUMENT)
				{
					ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
									errmsg(
										"$elemMatch index operation must be a document")));
				}

				pgbson_writer operationWriter;
				PgbsonArrayWriterStartDocument(&arrayWriter, &operationWriter);

				bson_iter_t operationIter;
				BsonValueInitIterator(operation, &operationIter);
				while (bson_iter_next(&operationIter))
				{
					const char *operationKey = bson_iter_key(&operationIter);
					if (strcmp(operationKey,
							   ReducedCorrelatedBoundsPlanAppliedKey) == 0)
					{
						continue;
					}

					PgbsonWriterAppendValue(&operationWriter, operationKey,
											strlen(operationKey),
											bson_iter_value(&operationIter));
				}

				bool isPlanApplied = true;
				PgbsonWriterAppendBool(&operationWriter,
									   ReducedCorrelatedBoundsPlanAppliedKey,
									   strlen(
										   ReducedCorrelatedBoundsPlanAppliedKey),
									   isPlanApplied);
				PgbsonArrayWriterEndDocument(&arrayWriter, &operationWriter);
			}

			PgbsonWriterEndArray(&valueWriter, &arrayWriter);
			continue;
		}

		PgbsonWriterAppendValue(&valueWriter, key, strlen(key),
								value);
	}
	PgbsonWriterEndDocument(&writer, &valueWriter);
	if (collation != NULL)
	{
		PgbsonWriterAppendUtf8(&writer, "collation", 9, collation);
	}

	RestrictInfo *indexQualCopy = copyObject(indexQual);
	OpExpr *opExprCopy = castNode(OpExpr, indexQualCopy->clause);
	Const *queryConstCopy = castNode(Const, lsecond(opExprCopy->args));

	queryConstCopy->constvalue = PointerGetDatum(PgbsonWriterGetPgbson(&writer));
	return indexQualCopy;
}


/*
 * PruneReducedCorrelatedIndexQuals trims some index quals for reduced-correlated terms indexes.
 * For an index on (items.x, items.y), and items: [{x: 1, y: 2}, {x: 5, y: 3}], the
 * reduced-correlated index terms are (items.x = 1, items.y = 2) and (items.x = 5, items.y = 3),
 * not a full cross-product.
 * Plain dotted predicates can match different elements, so all bounds under one correlated
 * prefix cannot be safely applied together.
 * For example, if the query is items.x = 1 and items.y = 3, the index terms
 * (items.x = 1, items.y = 2) and (items.x = 5, items.y = 3) do not match any element in the
 * array, so they cannot be used to filter the scan. Instead, the scan must be executed with
 * only the first bound, and the second bound must be rechecked on each document.
 * On the other hand, for $elemMatch queries, the predicates are correlated and must match
 * index terms, so we don't always want to trim the bounds for $elemMatch clauses.
 */
static bool
PruneReducedCorrelatedIndexQuals(IndexPath *indexPath, bytea *indexOptions,
								 uint32_t multiKeyPathBitMask)
{
	/* This method has four steps:
	 *
	 * 1. Collect quals and find the minimum column for each prefix.
	 * 2. Classify the owning clauses of the finalized lowest column for each prefix.
	 * 3. Select an owner for each prefix.
	 * 4. Construct the new index path based on the selected owners.
	 *
	 * mapPrefixToPrefixState maps a prefix (e.g., for "a.b", the prefix is "a") to an
	 * RctPrefixState that tracks the lowest column number for that prefix and the owning clause.
	 *
	 * qualInfos is a list of every qual that is a candidate for trimming or maintaining. Not every qual is added
	 * to this list (e.g., if the qual is not an OpExpr or not multikey, it is not considered because we never trim those).
	 */
	HTAB *mapPrefixToPrefixState = CreateStringViewHashMap(sizeof(RctPrefixState));
	List *qualInfos = NIL;
	ListCell *clauseCell;
	ListCell *qualInfoCell;
	foreach(clauseCell, indexPath->indexclauses)
	{
		IndexClause *owner = (IndexClause *) lfirst(clauseCell);

		foreach(qualInfoCell, owner->indexquals)
		{
			/* The index quals are derived from the original restrict info during query planning.
			 * e.g., if the original restrict info was "a: $elemMatch {x: 1, y: 2}", then
			 * the derived restrict info represents the individual quals for "a.x = 1" and "a.y = 2".
			 */
			RestrictInfo *derivedRestrictInfo =
				(RestrictInfo *) lfirst(qualInfoCell);
			if (!IsA(derivedRestrictInfo->clause, OpExpr))
			{
				continue;
			}

			/* Query path here would be a.x, for example. */
			const char *queryPath = NULL;
			bson_value_t optionalQueryValue = { 0 };
			if (!PopulateQueryPathAndValueFromOpExpr(
					(OpExpr *) derivedRestrictInfo->clause,
					&queryPath, &optionalQueryValue) ||
				queryPath == NULL)
			{
				continue;
			}

			OpExpr *indexOpExpr = (OpExpr *) derivedRestrictInfo->clause;
			DollarRangeParams rangeParams = { 0 };
			if (indexOpExpr->opno == BsonRangeMatchOperatorOid() &&
				TryGetRangeParamsForRangeArgs(indexOpExpr->args, &rangeParams) &&
				(rangeParams.isFullScan ||
				 rangeParams.isSample ||
				 rangeParams.isMinIndexKey ||
				 rangeParams.isMaxIndexKey))
			{
				/* Ignore full-scan quals. They don't constrain the scan, so they
				 * must not become the lowest column for a reduced-correlated prefix.
				 * Otherwise, real filter bounds could be pruned. */
				continue;
			}

			int8_t sortDirectionIgnore = 0;
			int32_t columnNumber = GetCompositeOpClassColumnNumber(
				queryPath, indexOptions, &sortDirectionIgnore);
			if (columnNumber < 0)
			{
				/* If this query path isn't indexed, skip it (it'll be handled on recheck anyway). */
				continue;
			}

			uint32_t pathMultiKeyMask = UINT32_C(1) << columnNumber;
			bool pathIsMultiKey = (multiKeyPathBitMask & pathMultiKeyMask) != 0;
			if (!pathIsMultiKey)
			{
				continue;
			}

			StringView queryPathView = CreateStringViewFromString(queryPath);
			StringView pathPrefix = StringViewFindPrefix(&queryPathView, '.');
			if (pathPrefix.length == 0)
			{
				continue;
			}

			bool hasMultiSegmentSubpath = false;
			bool foundSubpathMetadata = TryGetElemMatchHasMultiSegmentSubpath(
				&rangeParams,
				&hasMultiSegmentSubpath);

			RctQualInfo *qualInfo = palloc0(sizeof(RctQualInfo));
			qualInfo->ownerClause = owner;
			qualInfo->derivedRestrictInfo = derivedRestrictInfo;
			qualInfo->pathPrefix = pathPrefix;
			qualInfo->columnNumber = columnNumber;
			qualInfo->isElemMatchQual = rangeParams.isElemMatch;
			bool hasEquality = false;

			if (rangeParams.isElemMatch)
			{
				bool hasNonEqualityIgnore = false;
				int32_t queryStrategyIgnore = BSON_INDEX_STRATEGY_INVALID;
				ElemMatchIndexOpStrategyClassify(&rangeParams, &queryStrategyIgnore,
												 &hasEquality, &hasNonEqualityIgnore);
			}

			qualInfo->hasEqualityOperator = hasEquality;

			/* The current metadata can identify multikey index paths, but not their exact array ancestor.
			 * For now, we take a conservative approach when it comes to handling deeper subpaths, even if
			 * their intermediate paths happen to be scalar.
			 *
			 * e.g.,
			 * {"a":
			 *      {"$elemMatch":
			 *          {"b.c":1, "b.d":2}
			 *      }
			 * }
			 *
			 * against
			 * {"a": [{
			 *          "b": [
			 *                  {"c": 1, "d": 0},
			 *                  {"c": 0, "d": 2}
			 *               ]
			 *       }]
			 * }
			 *
			 * In this case, we must trim the secondary bound because if we don't, then
			 * we will look for an exact element (1, 2) which is incorrect here. However, if
			 * b is not an array, then we should push the bounds. We don't do this right now because
			 * we don't have the metadata to determine whether "b" is an array or not, so we conservatively trim the secondary bound.
			 */
			qualInfo->hasMultiSegmentSubpath = !foundSubpathMetadata ||
											   hasMultiSegmentSubpath;
			qualInfos = lappend(qualInfos, qualInfo);

			bool found = false;
			RctPrefixState *state = hash_search(mapPrefixToPrefixState,
												&qualInfo->pathPrefix, HASH_ENTER,
												&found);

			if (!found)
			{
				state->prefix = qualInfo->pathPrefix;
				state->lowestColumn = qualInfo->columnNumber;
				state->lowestColumnOwners = NIL;
				state->selectedOwnerState = NULL;
				state->retainOnlySelectedOwner = false;
			}
			else if (qualInfo->columnNumber < state->lowestColumn)
			{
				state->lowestColumn = qualInfo->columnNumber;
			}
		}
	}

	if (qualInfos == NIL)
	{
		/* No prunable plans required (pruned everything we could) */
		hash_destroy(mapPrefixToPrefixState);
		return true;
	}

	/*
	 * Now that we have the lowest column for each prefix, we can classify the owning clauses for each
	 * finalized lowest column.
	 */
	foreach(qualInfoCell, qualInfos)
	{
		RctQualInfo *qualInfo = (RctQualInfo *) lfirst(qualInfoCell);
		bool found = false;
		RctPrefixState *prefixState = hash_search(mapPrefixToPrefixState,
												  &qualInfo->pathPrefix,
												  HASH_FIND,
												  &found);
		Assert(found);

		if (qualInfo->columnNumber != prefixState->lowestColumn)
		{
			continue;
		}

		RctLowestColumnOwnerState *ownerState = NULL;

		ListCell *ownerCell;
		foreach(ownerCell, prefixState->lowestColumnOwners)
		{
			RctLowestColumnOwnerState *candidateOwner =
				(RctLowestColumnOwnerState *) lfirst(ownerCell);

			if (candidateOwner->ownerClause == qualInfo->ownerClause)
			{
				ownerState = candidateOwner;
				break;
			}
		}

		/*
		 * At this point, qualInfo is for the lowest column for this prefix. The ownerState
		 * tracks the owning clause for the lowest column in this prefix.
		 * e.g., for a query like "a: {$elemMatch: {b: 1, c: 2}}", the lowest column for prefix
		 * "a" is "b", and the ownerState tracks the owning clause for "b".
		 * The qualInfo here would represent the qual for "b" since it is the lowest column.
		 */
		if (ownerState == NULL)
		{
			ownerState = palloc0(sizeof(RctLowestColumnOwnerState));
			ownerState->ownerClause = qualInfo->ownerClause;
			ownerState->isElemMatch = qualInfo->isElemMatchQual;
			ownerState->lowestColumnHasEquality = qualInfo->hasEqualityOperator;
			ownerState->lowestColumnHasMultiSegmentSubpath =
				qualInfo->hasMultiSegmentSubpath;
			prefixState->lowestColumnOwners = lappend(prefixState->lowestColumnOwners,
													  ownerState);
		}
		else
		{
			/* Wildcard index case, most likely. We will not handle this at this layer.
			 * TODO: handle this.
			 */
			ownerState->hasMultipleLowestColumnQuals = true;
		}
	}

	/*
	 * Now, we have a map from prefix to the lowest column and the clauses that reference the lowest column.
	 * We can select an owner clause for each prefix and rewrite the index path to only include the selected owners.
	 * We will loop iterate the prefix hash and handle all prefixes that have multiple owners.
	 */
	HASH_SEQ_STATUS status;
	RctPrefixState *prefixStateIterator;
	hash_seq_init(&status, mapPrefixToPrefixState);
	while ((prefixStateIterator = (RctPrefixState *) hash_seq_search(&status)) != NULL)
	{
		int ownerCount = list_length(prefixStateIterator->lowestColumnOwners);

		if (ownerCount == 1)
		{
			prefixStateIterator->selectedOwnerState =
				(RctLowestColumnOwnerState *) linitial(
					prefixStateIterator->lowestColumnOwners);
			continue;
		}

		/*
		 * Ordered execution chooses bounds independently per index column and does not preserve
		 * $elemMatch owner identity. Allowing multiple complete owners to reach execution could therefore
		 * combine a leading bound from one owner with a secondary bound from another.
		 *
		 * Select at most one complete owner here and remove every bound belonging to
		 * competing owners. If no owner is selected, retain only the leading bounds for each owner;
		 * secondary bounds remain pruned and runtime-rechecked. If an ordered scan is chosen, only
		 * one leading bound will be chosen during execution.
		 *
		 * Preserving multiple complete owner groups for regular scans requires owner-aware grouping
		 * and TID intersection in execution. TODO: handle this
		 *
		 * Therefore, if there are multiple clauses that own the lowest column for this prefix, we
		 * trim all the other bounds UNLESS all of the following are true:
		 * 1. All owners are from $elemMatch clauses.
		 * 2. None of the owners have multi-segment subpaths.
		 * 3. None of the owners have multiple lowest column quals (wildcard).
		 *
		 * If all of the above are true, prefer the first owner with an equality
		 * operator on the lowest column. When the first-owner fallback GUC is
		 * enabled, select the first eligible owner if no equality owner exists.
		 * Otherwise, preserve the conservative all-leading-bounds fallback.
		 * This is a heuristic, but it's safe because all owners are $elemMatch clauses, so one will
		 * drive the index selection and the other will be handled during runtime recheck.
		 */
		bool prefixHasUnsupportedOwner = false;
		RctLowestColumnOwnerState *firstEligibleOwner = NULL;
		RctLowestColumnOwnerState *firstEqualityCandidate = NULL;
		ListCell *ownerCell;
		foreach(ownerCell, prefixStateIterator->lowestColumnOwners)
		{
			RctLowestColumnOwnerState *ownerState = (RctLowestColumnOwnerState *) lfirst(
				ownerCell);

			if (!ownerState->isElemMatch ||
				ownerState->lowestColumnHasMultiSegmentSubpath ||
				ownerState->hasMultipleLowestColumnQuals)
			{
				prefixHasUnsupportedOwner = true;
				break;
			}

			if (firstEligibleOwner == NULL)
			{
				firstEligibleOwner = ownerState;
			}

			if (firstEqualityCandidate == NULL && ownerState->lowestColumnHasEquality)
			{
				firstEqualityCandidate = ownerState;
			}
		}

		if (prefixHasUnsupportedOwner)
		{
			continue;
		}

		RctLowestColumnOwnerState *selectedOwner = firstEqualityCandidate;
		if (selectedOwner == NULL &&
			EnableCompositeReducedCorrelatedFirstOwnerFallback)
		{
			selectedOwner = firstEligibleOwner;
		}

		if (selectedOwner == NULL)
		{
			continue;
		}

		prefixStateIterator->retainOnlySelectedOwner = true;
		prefixStateIterator->selectedOwnerState = selectedOwner;
	}

	/* Finally, construct the new index path. */
	List *newIndexClauses = NIL;
	bool indexPathChanged = false;
	ListCell *nextQualInfoCell = list_head(qualInfos);
	foreach(clauseCell, indexPath->indexclauses)
	{
		IndexClause *ownerClause = (IndexClause *) lfirst(clauseCell);
		List *retainedIndexQuals = NIL;
		bool clauseChanged = false;
		bool clausePruned = false;

		ListCell *qualCell;
		foreach(qualCell, ownerClause->indexquals)
		{
			RestrictInfo *derivedRestrictInfo =
				(RestrictInfo *) lfirst(qualCell);
			RctQualInfo *qualInfo = NULL;

			/* qualInfos contains only RCT-relevant quals in the same order as this traversal. Leave
			 * cursor unchanged for unrelated quals. */
			if (nextQualInfoCell != NULL)
			{
				RctQualInfo *qualInfoCandidate =
					(RctQualInfo *) lfirst(nextQualInfoCell);

				if (qualInfoCandidate->derivedRestrictInfo == derivedRestrictInfo)
				{
					qualInfo = qualInfoCandidate;
					nextQualInfoCell = lnext(qualInfos, nextQualInfoCell);
				}
			}

			if (qualInfo != NULL)
			{
				/* This qualInfo is for the same derivedRestrictInfo as the current qual.
				 * Look up the prefix to find the lowest column. If this qual is not for the
				 * lowest column, it may need to be trimmed. We trim it if ANY of the following are true:
				 *   - it is not from an $elemMatch clause
				 *   - it is from a different clause than the selected owner clause for the lowest column
				 *   - it has a multi-segment subpath
				 *
				 * If none of the above are true, we retain the bound.
				 * Evidently, this means we only retain secondary bounds when they are from the same
				 * $elemMatch clause as the lowest column, and neither bound has a multi-segment subpath.
				 */
				bool found = false;
				RctPrefixState *prefixState = hash_search(mapPrefixToPrefixState,
														  &qualInfo->pathPrefix,
														  HASH_FIND,
														  &found);
				Assert(found);

				bool isLowestColumn = qualInfo->columnNumber == prefixState->lowestColumn;
				bool isOwnerClauseSelected = prefixState->selectedOwnerState != NULL &&
											 prefixState->selectedOwnerState->ownerClause
											 == qualInfo->ownerClause;

				bool isBoundInSelectedElemMatchScope =
					isOwnerClauseSelected &&
					prefixState->selectedOwnerState->isElemMatch &&
					!prefixState->selectedOwnerState->
					lowestColumnHasMultiSegmentSubpath &&
					qualInfo->isElemMatchQual &&
					!qualInfo->hasMultiSegmentSubpath;
				bool isSafeSelectedSecondary =
					!isLowestColumn && isBoundInSelectedElemMatchScope;

				bool shouldTrim = false;

				if (prefixState->retainOnlySelectedOwner && !isOwnerClauseSelected)
				{
					/* Remove every bound from other owner clauses, including their lowest column. */
					shouldTrim = true;
				}
				else if (!isLowestColumn && !isSafeSelectedSecondary)
				{
					shouldTrim = true;
				}

				if (shouldTrim)
				{
					clauseChanged = true;
					clausePruned = true;
					continue;
				}

				if (isBoundInSelectedElemMatchScope)
				{
					derivedRestrictInfo = MarkReducedCorrelatedIndexQualPlanned(
						derivedRestrictInfo);

					clauseChanged = true;
				}
			}

			retainedIndexQuals = lappend(retainedIndexQuals,
										 derivedRestrictInfo);
		}

		indexPathChanged = indexPathChanged || clauseChanged;
		if (!clauseChanged)
		{
			list_free(retainedIndexQuals);
			newIndexClauses = lappend(newIndexClauses, ownerClause);
		}
		else if (retainedIndexQuals != NIL)
		{
			/*
			 * Index paths can share IndexClause nodes. Copy the node before
			 * replacing its derived quals.
			 */
			IndexClause *clauseCopy = palloc(sizeof(IndexClause));
			memcpy(clauseCopy, ownerClause, sizeof(IndexClause));
			clauseCopy->indexquals = retainedIndexQuals;
			clauseCopy->lossy = ownerClause->lossy || clausePruned;
			newIndexClauses = lappend(newIndexClauses, clauseCopy);
		}
	}

	Assert(nextQualInfoCell == NULL);

	HASH_SEQ_STATUS cleanupStatus;
	RctPrefixState *prefixStateToFree;
	hash_seq_init(&cleanupStatus, mapPrefixToPrefixState);
	while ((prefixStateToFree = (RctPrefixState *) hash_seq_search(&cleanupStatus)) !=
		   NULL)
	{
		list_free_deep(prefixStateToFree->lowestColumnOwners);
	}

	hash_destroy(mapPrefixToPrefixState);
	list_free_deep(qualInfos);

	if (indexPathChanged)
	{
		if (newIndexClauses == NIL || list_length(newIndexClauses) == 0)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg("All index clauses were pruned.")));
		}
		indexPath->indexclauses = newIndexClauses;
	}
	else
	{
		list_free(newIndexClauses);
	}

	return indexPathChanged;
}


bool
TraverseIndexPathForCompositeIndex(struct IndexPath *indexPath, struct PlannerInfo *root,
								   bool *canSupportIndexOnlyScan)
{
	ListCell *cell;
	bool firstFilterColumnFound = false;
	bool indexCanOrder = false;
	CompositeOpClassMetadataInfo indexMetadata = { 0 };
	CompositeOpClassMetadataReadResult metadataResult =
		TryGetCompositeOpClassMetadataInfo(indexPath->indexinfo->indexoid, NoLock,
										   &indexMetadata);
	bool isMultiKeyIndex =
		metadataResult != CompositeOpClassMetadataReadResult_None &&
		indexMetadata.isMultiKey;
	bool hasPerPathMetadata =
		metadataResult == CompositeOpClassMetadataReadResult_Full;
	bool indexSupportsOrderByDesc = GetIndexSupportsBackwardsScan(
		indexPath->indexinfo->relam, &indexCanOrder);

	IndexOnlyScanMultiKeyState multiKeyState = { 0 };
	bool indexOnlyScanPossible = !IsNativePlannerIndexOnlyScanEnabled() &&
								 enable_indexonlyscan &&
								 indexPath->path.pathtype != T_IndexOnlyScan &&
								 IsQueryEligibleForIndexOnlyScan(root,
																 indexPath->path.parent->
																 relid, NULL);
	if (indexOnlyScanPossible)
	{
		indexOnlyScanPossible =
			IsCompositeIndexOnlyScanCandidate(indexPath->indexinfo, &indexMetadata,
											  metadataResult,
											  &multiKeyState) &&
			AreAllTargetsCoveredByIndex(root, indexPath->indexinfo, &multiKeyState);
	}

	bytea *indexOptions = indexPath->indexinfo->opclassoptions != NULL ?
						  indexPath->indexinfo->opclassoptions[0] : NULL;

	/*
	 * Reduced correlated terms are only generated for array values, so an index
	 * that is known not to be multi-key has none. When the multi-key status is
	 * unknown, fall back to the index options.
	 *
	 * This could be strengthened to not rely on indexMetadata.hasCorrelatedReducedTerms
	 * at all: order by on the secondary paths of a multi-key reduced correlated
	 * index cannot be pushed down regardless (see ProcessOrderByStatements), so
	 * the multi-key status alone determines whether the order by is safe.
	 */
	bool mayHaveReducedCorrelatedTerms = indexMetadata.isReducedCorrelatedIndex &&
										 (isMultiKeyIndex ||
										  !EnableReducedCorrelatedNonMultiKeyOrderBy);
	if (metadataResult == CompositeOpClassMetadataReadResult_None &&
		indexOptions != NULL &&
		((BsonGinCompositePathOptions *) indexOptions)->
		enableCompositeReducedCorrelatedTerms)
	{
		mayHaveReducedCorrelatedTerms = true;
	}

	bool prunedCorrelatedIndexQuals = false;
	if (EnableCompositeReducedCorrelatedBoundsPlanning &&
		hasPerPathMetadata &&
		indexMetadata.hasCorrelatedReducedTerms)
	{
		prunedCorrelatedIndexQuals =
			PruneReducedCorrelatedIndexQuals(indexPath, indexOptions,
											 indexMetadata.multiKeyPathBitMask);
	}

	int32_t pathSortOrders[INDEX_MAX_KEYS] = { 0 };
	bool equalityPrefixes[INDEX_MAX_KEYS] = { false };
	bool nonEqualityPrefixes[INDEX_MAX_KEYS] = { false };
	bool anySpecifiedPrefixes[INDEX_MAX_KEYS] = { false };
	const char *queryOrderPaths[INDEX_MAX_KEYS] = { 0 };
	int32_t minOrderByColumn = INT_MAX;
	int32_t maxOrderByColumn = -1;
	List *orderbyIndexClauses = NIL;

	/*
	 * Snapshot the (potentially sibling-shared) index-clause list pointer up
	 * front so the copy-on-write in EnsureIndexClausesOwned can tell whether
	 * this path already owns a private copy. See EnsureIndexClausesOwned.
	 */
	List *sharedIndexClauses = indexPath->indexclauses;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *clause = (IndexClause *) lfirst(cell);

		if (indexOnlyScanPossible &&
			!IndexClauseIsValidForIndexOnlyScan(clause, indexOptions, &multiKeyState))
		{
			indexOnlyScanPossible = false;
		}

		ListCell *iclauseCell;
		foreach(iclauseCell, clause->indexquals)
		{
			RestrictInfo *qual = (RestrictInfo *) lfirst(iclauseCell);
			if (!IsA(qual->clause, OpExpr))
			{
				continue;
			}

			OpExpr *expr = (OpExpr *) qual->clause;

			const char *queryPath = NULL;
			bson_value_t optionalQueryValue = { 0 };
			if (!PopulateQueryPathAndValueFromOpExpr(expr, &queryPath,
													 &optionalQueryValue))
			{
				continue;
			}

			if (queryPath == NULL)
			{
				continue;
			}

			int columnNumber = -1;
			int8_t indexSortDirection = 0;
			bool isPartialFilterExpr = false;
			int32_t indexStrategy = BSON_INDEX_STRATEGY_INVALID;
			int8_t orderScanDirection = UpdateEqualityPrefixesAndGetSortOrder(
				queryPath, indexPath->indexinfo->opclassoptions[0],
				expr, isPartialFilterExpr, &optionalQueryValue, equalityPrefixes,
				nonEqualityPrefixes, &columnNumber, &indexSortDirection, &indexStrategy);
			if (columnNumber < 0)
			{
				continue;
			}

			if (orderScanDirection == 0)
			{
				/* Found a filter path */
				if (columnNumber == 0)
				{
					firstFilterColumnFound = true;
				}

				anySpecifiedPrefixes[columnNumber] = true;
				continue;
			}

			bool currentPathKeyIsReverseSort = orderScanDirection != indexSortDirection;
			if (currentPathKeyIsReverseSort && !indexSupportsOrderByDesc)
			{
				continue;
			}

			pathSortOrders[columnNumber] = currentPathKeyIsReverseSort ? -1 : 1;
			queryOrderPaths[columnNumber] = queryPath;
			minOrderByColumn = Min(minOrderByColumn, columnNumber);
			maxOrderByColumn = Max(maxOrderByColumn, columnNumber);
			orderbyIndexClauses = lappend(orderbyIndexClauses, clause);
		}
	}

	if (indexPath->indexinfo->indpred != NIL)
	{
		bool partialFilterEqualityPrefixes[INDEX_MAX_KEYS] = { 0 };
		if (ProcessCompositePartialFilter(
				indexPath->indexinfo->indpred,
				indexPath->indexinfo->opclassoptions[0],
				partialFilterEqualityPrefixes, nonEqualityPrefixes,
				anySpecifiedPrefixes))
		{
			firstFilterColumnFound = true;
		}

		/* Partial filter equality prefixes are special since they
		 * can only count if the path itself is not multi-key. This is because
		 * the PFE currently is applied at the index level, but the AM term generation
		 * does not obey the PFE and generates the other array terms that do not match
		 * the partial filter expression.
		 */
		uint32_t multiKeyBitMask = indexMetadata.multiKeyPathBitMask;
		for (int i = 0; i < INDEX_MAX_KEYS; i++)
		{
			if (!EnableSkipSortPushdownForNonPointEqualities)
			{
				equalityPrefixes[i] |= partialFilterEqualityPrefixes[i];
			}
			else if ((!isMultiKeyIndex) || (hasPerPathMetadata &&
											(multiKeyBitMask & (UINT32_C(1) << i)) == 0))
			{
				equalityPrefixes[i] |= partialFilterEqualityPrefixes[i];
			}
			else if (partialFilterEqualityPrefixes[i])
			{
				/* Don't count this as unspecified - technically this now counts as
				 * inequality - this is to ensure we don't now push $sort on this column.
				 */
				nonEqualityPrefixes[i] = true;
			}
		}
	}

	/* One final pass to add the appropriate order by clauses to the index path */
	if (indexCanOrder && maxOrderByColumn >= 0)
	{
		ProcessOrderByStatements(
			root, indexPath, minOrderByColumn,
			maxOrderByColumn, isMultiKeyIndex,
			hasPerPathMetadata,
			indexMetadata.multiKeyPathBitMask,
			mayHaveReducedCorrelatedTerms,
			prunedCorrelatedIndexQuals,
			queryOrderPaths, equalityPrefixes,
			nonEqualityPrefixes,
			pathSortOrders);

		/* Trim the order by clauses from the index if there's filters. */
		if (firstFilterColumnFound &&
			list_length(orderbyIndexClauses) > 0)
		{
			/* Duplicate the sibling-shared clause list before trimming so
			 * parallel scans are not corrupted.
			 */
			EnsureIndexClausesOwned(indexPath, sharedIndexClauses);

			foreach(cell, orderbyIndexClauses)
			{
				IndexClause *clause = lfirst(cell);
				if (list_length(indexPath->indexclauses) <= 1)
				{
					/* Don't delete the last clause */
					break;
				}

				indexPath->indexclauses = list_delete_ptr(indexPath->indexclauses,
														  clause);
			}
		}

		list_free(orderbyIndexClauses);
	}

	/* Check if the restrict info can be satisfied by the index. We don't have a replace context at this point since we're past the planning phase. */
	if (indexOnlyScanPossible)
	{
		const RestrictInfo *shardKeyExpr = NULL;
		int64 shardKeyValue = 0;
		bool *hasShardKeyQualIgnore = NULL;
		int32_t perPathMultiKeyQualsCount[INDEX_MAX_KEYS] = { 0 };
		ListCell *rinfoCell;
		foreach(rinfoCell, indexPath->indexinfo->indrestrictinfo)
		{
			RestrictInfo *baseRestrictInfo = (RestrictInfo *) lfirst(rinfoCell);

			if (indexOnlyScanPossible && !IndexRestrictInfoSupportIndexOnlyScan(
					baseRestrictInfo, indexOptions, &shardKeyExpr, &shardKeyValue,
					hasShardKeyQualIgnore, &multiKeyState, perPathMultiKeyQualsCount))
			{
				indexOnlyScanPossible = false;
				break;
			}
		}

		if (indexOnlyScanPossible && shardKeyExpr != NULL)
		{
			/* If we have a shard key restrict info we need to validate the relation is unsharded. Get the relation oid and try to get the collection. */
			Oid relationOid =
				root->simple_rte_array[indexPath->indexinfo->rel->relid]->relid;

			uint64_t collectionId = 0;
			bool requireShardTable = true;
			if (!TryGetCollectionIdByRelationOid(relationOid, &collectionId,
												 requireShardTable))
			{
				indexOnlyScanPossible = false;
			}
			else
			{
				indexOnlyScanPossible = (int64) collectionId == shardKeyValue;
			}
		}
	}

	if (canSupportIndexOnlyScan != NULL)
	{
		*canSupportIndexOnlyScan = indexOnlyScanPossible;
	}

	/*
	 * Valid if we pushed some order by, or a filter path was found on at least
	 * the first column.
	 */
	return firstFilterColumnFound || indexPath->indexorderbys != NIL;
}


/*
 * Extracts the boundary qualifiers for an index path. This basically includes
 * all the equality prefixes fully specified for a path and the *first* inequality prefix.
 * These will be the quals that will filter out portions of the index in a composite index.
 * e.g. given an index a, b, c, d
 * for a query that specifies a && d -> the boundary is "a"
 * for a query that has EQ(A), RANGE(B), EQ(C) -> the boundary is "A, RANGE(B)"
 * for a query that has RANGE(A), EQ(B), EQ(C) -> the boundary is "RANGE(A)"
 * for a query that has EQ(A), EQ(B), RANGE(C) -> the boundary is "EQ(A), EQ(B), RANGE(C)"
 * for a query that has EQ(A), EQ(C) -> the boundary is "EQ(A)"
 */
List *
ExtractBoundaryQualsForOrderedIndexPath(IndexPath *indexPath, int *num_sa_scans)
{
	List *validRestrictInfos[INDEX_MAX_KEYS] = { 0 };
	bool equalityPrefixesGlobal[INDEX_MAX_KEYS] = { 0 };
	int32_t numSaopScans[INDEX_MAX_KEYS] = { 0 };
	int maxGlobalColumnNumber = -1;
	*num_sa_scans = 1;
	bool rewriteRanges = EnableCompositeRangeSelectivity &&
						 HasMultipleRangeConditionsForOrderedIndexPath(indexPath);

	ListCell *cell;
	foreach(cell, indexPath->indexclauses)
	{
		bool equalityPrefixes[INDEX_MAX_KEYS] = { 0 };
		bool nonEqualityPrefixes[INDEX_MAX_KEYS] = { 0 };

		IndexClause *iclause = (IndexClause *) lfirst(cell);
		ListCell *lc2;
		foreach(lc2, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc2);
			Expr *clause = rinfo->clause;

			if (!IsA(clause, OpExpr))
			{
				continue;
			}

			OpExpr *opExpr = (OpExpr *) clause;
			Expr *clauseArg = lsecond(opExpr->args);
			if (IsA(clauseArg, Const))
			{
				/* We only support const args for now */
				Const *clauseConst = (Const *) clauseArg;
				if (clauseConst->constisnull)
				{
					/* We don't support null const args for now */
					continue;
				}
			}
			else if (IsA(clauseArg, FuncExpr) &&
					 !EnableLookupJoinSelectivityFromStats)
			{
				continue;
			}
			else if (!IsA(clauseArg, FuncExpr))
			{
				continue;
			}

			int32_t indexStrategy = 0;
			int columnNumber = ProcessSingleCompositeFilter(
				(Node *) clause, indexPath->indexinfo->opclassoptions[iclause->indexcol],
				equalityPrefixes, nonEqualityPrefixes, &indexStrategy);
			if (columnNumber < 0)
			{
				continue;
			}

			maxGlobalColumnNumber = Max(maxGlobalColumnNumber, columnNumber);

			validRestrictInfos[columnNumber] = lappend(validRestrictInfos[columnNumber],
													   rinfo);
			if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_IN)
			{
				equalityPrefixesGlobal[columnNumber] = true;
				numSaopScans[columnNumber]++;
			}
			else if (indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_NOT_IN)
			{
				numSaopScans[columnNumber]++;
			}

			if (equalityPrefixes[columnNumber])
			{
				equalityPrefixesGlobal[columnNumber] = true;
			}
		}
	}

	/* Now walk the paths from left to right, and only allow clauses until the first non-equality/range/missing */
	int i;
	List *finalBoundaryClauses = NIL;
	for (i = 0; i <= maxGlobalColumnNumber; i++)
	{
		/* This path has no valid indexes, subsequent paths cannot be considered */
		if (validRestrictInfos[i] == NIL)
		{
			break;
		}

		/* This path is valid for consideration with boundary clauses */
		foreach(cell, validRestrictInfos[i])
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
			if (rewriteRanges)
			{
				rinfo = GetNativeStatsRangeQual(rinfo);
			}

			finalBoundaryClauses = lappend(finalBoundaryClauses, rinfo);
		}

		*num_sa_scans += numSaopScans[i];

		/* If the current path does not have an equality match then subsequent paths cannot be considered */
		if (!equalityPrefixesGlobal[i])
		{
			break;
		}
	}

	return finalBoundaryClauses;
}


/*
 * Builds temporary index clauses that use the native statistics operators for
 * range bounds. The returned list aliases the original clauses unless at
 * least one qual is replaced. Temporary allocations belong to the caller's
 * costing memory context.
 */
List *
GetModifiedClauseListForOrderedIndexPath(IndexPath *indexPath)
{
	ListCell *cell;
	bool hasModifiedClauses = false;
	List *modifiedClauses = NIL;
	bool equalityPrefixes[INDEX_MAX_KEYS] = { 0 };
	bool nonEqualityPrefixes[INDEX_MAX_KEYS] = { 0 };
	if (!HasMultipleRangeConditionsForOrderedIndexPath(indexPath))
	{
		return indexPath->indexclauses;
	}

	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *iclause = (IndexClause *) lfirst(cell);

		ListCell *lc2;
		List *modifiedIndexQuals = NIL;
		bool qualsModified = false;
		foreach(lc2, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc2);
			if (!IsA(rinfo->clause, OpExpr))
			{
				modifiedIndexQuals = lappend(modifiedIndexQuals, rinfo);
				continue;
			}

			OpExpr *opExpr = (OpExpr *) rinfo->clause;
			int32_t indexStrategy = 0;
			int columnNumber = ProcessSingleCompositeFilter(
				(Node *) opExpr, indexPath->indexinfo->opclassoptions[iclause->indexcol],
				equalityPrefixes, nonEqualityPrefixes, &indexStrategy);
			if (columnNumber < 0)
			{
				modifiedIndexQuals = lappend(modifiedIndexQuals, rinfo);
				continue;
			}

			RestrictInfo *modifiedQual = GetNativeStatsRangeQual(rinfo);
			modifiedIndexQuals = lappend(modifiedIndexQuals, modifiedQual);
			qualsModified |= modifiedQual != rinfo;
		}

		if (qualsModified)
		{
			hasModifiedClauses = true;
			IndexClause *clauseCopy = palloc(sizeof(IndexClause));
			memcpy(clauseCopy, iclause, sizeof(IndexClause));
			clauseCopy->indexquals = modifiedIndexQuals;
			modifiedClauses = lappend(modifiedClauses, clauseCopy);
		}
		else
		{
			modifiedClauses = lappend(modifiedClauses, iclause);
		}
	}

	if (hasModifiedClauses)
	{
		return modifiedClauses;
	}

	return indexPath->indexclauses;
}


/* --------------------------------------------------------- */
/* Private functions */
/* --------------------------------------------------------- */

static bool
HasMultipleRangeConditionsForOrderedIndexPath(IndexPath *indexPath)
{
	bool equalityPrefixes[INDEX_MAX_KEYS] = { 0 };
	bool nonEqualityPrefixes[INDEX_MAX_KEYS] = { 0 };
	int numConds[INDEX_MAX_KEYS] = { 0 };
	ListCell *cell;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, cell);
		ListCell *qualCell;
		foreach(qualCell, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, qualCell);
			int32_t indexStrategy = 0;
			int columnNumber = ProcessSingleCompositeFilter(
				(Node *) rinfo->clause,
				indexPath->indexinfo->opclassoptions[iclause->indexcol],
				equalityPrefixes, nonEqualityPrefixes, &indexStrategy);
			if (columnNumber < 0)
			{
				continue;
			}

			switch (indexStrategy)
			{
				case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
				case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
				case BSON_INDEX_STRATEGY_DOLLAR_LESS:
				case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
				{
					numConds[columnNumber]++;
					if (numConds[columnNumber] > 1)
					{
						return true;
					}

					break;
				}

				default:
				{
					break;
				}
			}
		}
	}

	return false;
}


static RestrictInfo *
GetNativeStatsRangeQual(RestrictInfo *rinfo)
{
	if (!IsA(rinfo->clause, OpExpr))
	{
		return rinfo;
	}

	OpExpr *opExpr = (OpExpr *) rinfo->clause;
	const MongoIndexOperatorInfo *indexOperator =
		GetMongoIndexOperatorByPostgresOperatorId(opExpr->opno);
	if (indexOperator == NULL || list_length(opExpr->args) != 2)
	{
		return rinfo;
	}

	Expr *firstArg = linitial(opExpr->args);
	Expr *secondArg = lsecond(opExpr->args);
	if (!IsA(firstArg, Var) || !IsA(secondArg, Const) ||
		((Const *) secondArg)->constisnull)
	{
		return rinfo;
	}

	Const *argConst = (Const *) secondArg;
	pgbson *argBson = DatumGetPgBson(argConst->constvalue);
	pgbsonelement dollarElement = { 0 };
	PgbsonToSinglePgbsonElementWithCollation(argBson, &dollarElement);

	bool equalityPrefix = false;
	bool nonEqualityPrefix = false;
	int8_t orderScanDirection = 0;
	int32_t indexStrategy = 0;
	bool isPartialFilterExpr = true;
	IndexStrategyClassify(indexOperator->indexStrategy, &equalityPrefix,
						  &nonEqualityPrefix, opExpr->opno, isPartialFilterExpr,
						  &dollarElement.bsonValue, &orderScanDirection, &indexStrategy);

	int btreeStrategy = 0;
	switch (indexStrategy)
	{
		case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
		{
			btreeStrategy = BTGreaterStrategyNumber;
			break;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
		{
			btreeStrategy = BTGreaterEqualStrategyNumber;
			break;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_LESS:
		{
			btreeStrategy = BTLessStrategyNumber;
			break;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
		{
			btreeStrategy = BTLessEqualStrategyNumber;
			break;
		}

		default:
		{
			return rinfo;
		}
	}

	Oid opNo = NativeStatsBtreeOperatorForStrategy(btreeStrategy);
	if (!OidIsValid(opNo))
	{
		return rinfo;
	}

	/* Preserve the existence semantics of >= MinKey. */
	if (btreeStrategy == BTGreaterEqualStrategyNumber &&
		dollarElement.bsonValue.value_type == BSON_TYPE_MINKEY)
	{
		return rinfo;
	}

	Const *pathValue = MakeTextConst(dollarElement.path, dollarElement.pathLength);
	List *pathArgs = list_make2(firstArg, pathValue);
	Expr *projectedValue = (Expr *) makeFuncExpr(
		BsonStatsProjectFuncOid(), BsonTypeId(),
		pathArgs, InvalidOid,
		DEFAULT_COLLATION_OID, COERCE_EXPLICIT_CALL);
	pgbson *queryDocument = BsonValueToDocumentPgbson(&dollarElement.bsonValue);
	Const *queryValue = MakeBsonConst(queryDocument);
	queryValue->consttype = BsonQueryTypeId();
	Expr *modifiedOpExpr = make_opclause(opNo, BOOLOID, false,
										 projectedValue, (Expr *) queryValue,
										 opExpr->opcollid, opExpr->inputcollid);
	RestrictInfo *rinfoCopy = makeNode(RestrictInfo);
	memcpy(rinfoCopy, rinfo, sizeof(RestrictInfo));
	rinfoCopy->clause = modifiedOpExpr;

	/* The cached selectivity belongs to the original clause. */
	rinfoCopy->norm_selec = -1;
	rinfoCopy->outer_selec = -1;
	return rinfoCopy;
}


/*
 * Inspects an input SupportRequestIndexCondition and associated FuncExpr
 * and validates whether it is satisfied by the index specified in the request.
 * If it is, then returns a new OpExpr for the condition.
 * Else, returns NULL;
 */
static Expr *
HandleSupportRequestCondition(SupportRequestIndexCondition *req)
{
	/* Input validation */
	List *args;
	const MongoIndexOperatorInfo *operator = GetMongoIndexQueryOperatorFromNode(req->node,
																				&args);

	if (list_length(args) != 2)
	{
		return NULL;
	}

	if (operator->indexStrategy == BSON_INDEX_STRATEGY_INVALID)
	{
		if (req->funcid == BsonFullScanFunctionOid())
		{
			/* Process this separate for orderby */
			return ProcessFullScanForOrderBy(req, args);
		}

		return NULL;
	}

	/*
	 *  TODO : Push down to index if operand is not a constant
	 */
	Node *operand = lsecond(args);
	if (!IsA(operand, Const))
	{
		return NULL;
	}

	/* Try to get the index options we serialized for the index.
	 * If one doesn't exist, we can't handle push downs of this clause */
	bytea *options = req->index->opclassoptions[req->indexcol];
	if (options == NULL)
	{
		return NULL;
	}

	Oid operatorFamily = req->index->opfamily[req->indexcol];

	Datum queryValue = ((Const *) operand)->constvalue;

	/* Lookup the func in the set of operators */
	if (operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_TEXT)
	{
		/* For text, we only match the operator family with the op family
		 * For the bson text.
		 */
		if (!IsTextPathOpFamilyOid(req->index->relam, operatorFamily))
		{
			return NULL;
		}

		Expr *finalExpression =
			(Expr *) GetOpExprClauseFromIndexOperator(operator, linitial(args),
													  (Expr *) operand, options);
		return finalExpression;
	}

	if (operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_ELEMMATCH &&
		IsCompositeOpFamilyOid(req->index->relam, operatorFamily))
	{
		Expr *elemMatchExpr = ProcessElemMatchOperator(options, queryValue, operator,
													   args);
		if (elemMatchExpr != NULL)
		{
			req->lossy = true;
			return elemMatchExpr;
		}

		return NULL;
	}

	if (operator->indexStrategy != BSON_INDEX_STRATEGY_INVALID)
	{
		/* Check if the index is valid for the function */
		if (!ValidateIndexForQualifierValue(options, queryValue,
											operator->indexStrategy))
		{
			return NULL;
		}

		Expr *finalExpression =
			(Expr *) GetOpExprClauseFromIndexOperator(operator, linitial(args),
													  (Expr *) operand, options);
		return finalExpression;
	}

	return NULL;
}


/*
 * Extract search parameters from indexPath->indexinfo->indrestrictinfo, which contains a list of restriction clauses represents clause of WHERE or JOIN
 * set to context->queryDataForVectorSearch
 *
 * For vector search, it is of the following form.
 * ApiCatalogSchemaName.bson_search_param(document, '{ "nProbes": 4 }'::ApiCatalogSchemaName.bson)
 */
static void
ExtractAndSetSearchParamterFromWrapFunction(IndexPath *indexPath,
											ReplaceExtensionFunctionContext *context)
{
	List *quals = indexPath->indexinfo->indrestrictinfo;
	if (quals != NULL)
	{
		ListCell *cell;
		foreach(cell, quals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
			Expr *qual = rinfo->clause;
			if (IsA(qual, FuncExpr))
			{
				FuncExpr *expr = (FuncExpr *) qual;
				if (expr->funcid == ApiBsonSearchParamFunctionId())
				{
					Const *bsonConst = (Const *) lsecond(expr->args);
					context->queryDataForVectorSearch.SearchParamBson =
						bsonConst->constvalue;
					break;
				}
			}
		}
	}
}


static List *
OptimizeIndexExpressionsForRange(List *indexClauses)
{
	ListCell *indexPathCell;
	DollarRangeElement rangeElements[INDEX_MAX_KEYS];
	memset(&rangeElements, 0, sizeof(DollarRangeElement) * INDEX_MAX_KEYS);

	foreach(indexPathCell, indexClauses)
	{
		IndexClause *iclause = (IndexClause *) lfirst(indexPathCell);
		RestrictInfo *rinfo = iclause->rinfo;

		if (!IsA(rinfo->clause, OpExpr))
		{
			continue;
		}

		OpExpr *opExpr = (OpExpr *) rinfo->clause;
		const MongoIndexOperatorInfo *operator =
			GetMongoIndexOperatorByPostgresOperatorId(opExpr->opno);
		bool isComparisonInvalidIgnore = false;

		DollarRangeElement *element = &rangeElements[iclause->indexcol];

		if (element->isInvalidCandidateForRange)
		{
			continue;
		}

		switch (operator->indexStrategy)
		{
			case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
			case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
			{
				Const *argsConst = lsecond(opExpr->args);
				pgbson *secondArg = DatumGetPgBson(argsConst->constvalue);
				pgbsonelement argElement;
				PgbsonToSinglePgbsonElement(secondArg, &argElement);

				if (argElement.bsonValue.value_type == BSON_TYPE_NULL &&
					operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL)
				{
					/* $gte: null - skip range optimization (go through normal path)
					 * that skips ComparePartial and uses runtime recheck
					 */
					break;
				}

				if (argElement.bsonValue.value_type == BSON_TYPE_MINKEY &&
					operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL)
				{
					/* This is similar to $exists: true, skip optimization and rely on
					 * more efficient $exists: true check that doesn't need comparePartial.
					 * This is still okay since $lte/$lt starts with At least MinKey() so
					 * it doesn't change the bounds to be any better.
					 */
					break;
				}

				if (element->minElement.pathLength == 0)
				{
					element->minElement = argElement;
					element->isMinInclusive = operator->indexStrategy ==
											  BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL;
					element->minClause = iclause;
				}
				else if (element->minElement.pathLength != argElement.pathLength ||
						 strncmp(element->minElement.path, argElement.path,
								 argElement.pathLength) != 0)
				{
					element->isInvalidCandidateForRange = true;
				}
				else if (CompareBsonValueAndType(
							 &element->minElement.bsonValue, &argElement.bsonValue,
							 &isComparisonInvalidIgnore) < 0)
				{
					element->minElement = argElement;
					element->isMinInclusive = operator->indexStrategy ==
											  BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL;
					element->minClause = iclause;
				}

				break;
			}

			case BSON_INDEX_STRATEGY_DOLLAR_LESS:
			case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
			{
				Const *argsConst = lsecond(opExpr->args);
				pgbson *secondArg = DatumGetPgBson(argsConst->constvalue);
				pgbsonelement argElement;
				PgbsonToSinglePgbsonElement(secondArg, &argElement);

				if (argElement.bsonValue.value_type == BSON_TYPE_NULL &&
					operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL)
				{
					/* $lte: null - skip range optimization (go through normal path)
					 * that skips ComparePartial and uses runtime recheck
					 */
					break;
				}

				if (element->maxElement.pathLength == 0)
				{
					element->maxElement = argElement;
					element->isMaxInclusive = operator->indexStrategy ==
											  BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL;
					element->maxClause = iclause;
				}
				else if (element->maxElement.pathLength != argElement.pathLength ||
						 strncmp(element->maxElement.path, argElement.path,
								 argElement.pathLength) != 0)
				{
					element->isInvalidCandidateForRange = true;
				}
				else if (CompareBsonValueAndType(
							 &element->maxElement.bsonValue, &argElement.bsonValue,
							 &isComparisonInvalidIgnore) > 0)
				{
					element->maxElement = argElement;
					element->isMaxInclusive = operator->indexStrategy ==
											  BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL;
					element->maxClause = iclause;
				}

				break;
			}

			default:
			{
				break;
			}
		}
	}

	for (int i = 0; i < INDEX_MAX_KEYS; i++)
	{
		if (rangeElements[i].isInvalidCandidateForRange)
		{
			continue;
		}

		if (rangeElements[i].minElement.bsonValue.value_type == BSON_TYPE_EOD ||
			rangeElements[i].maxElement.bsonValue.value_type == BSON_TYPE_EOD)
		{
			continue;
		}

		if (rangeElements[i].minElement.pathLength !=
			rangeElements[i].maxElement.pathLength ||
			strncmp(rangeElements[i].minElement.path, rangeElements[i].maxElement.path,
					rangeElements[i].minElement.pathLength) != 0)
		{
			continue;
		}

		OpExpr *expr = (OpExpr *) rangeElements[i].minClause->rinfo->clause;

		pgbson_writer clauseWriter;
		pgbson_writer childWriter;
		PgbsonWriterInit(&clauseWriter);
		PgbsonWriterStartDocument(&clauseWriter, rangeElements[i].minElement.path,
								  rangeElements[i].minElement.pathLength,
								  &childWriter);

		PgbsonWriterAppendValue(&childWriter, "min", 3,
								&rangeElements[i].minElement.bsonValue);
		PgbsonWriterAppendValue(&childWriter, "max", 3,
								&rangeElements[i].maxElement.bsonValue);
		PgbsonWriterAppendBool(&childWriter, "minInclusive", 12,
							   rangeElements[i].isMinInclusive);
		PgbsonWriterAppendBool(&childWriter, "maxInclusive", 12,
							   rangeElements[i].isMaxInclusive);
		PgbsonWriterEndDocument(&clauseWriter, &childWriter);


		Const *bsonConst = makeConst(BsonTypeId(), -1, InvalidOid, -1, PointerGetDatum(
										 PgbsonWriterGetPgbson(&clauseWriter)), false,
									 false);

		OpExpr *opExpr = (OpExpr *) make_opclause(BsonRangeMatchOperatorOid(), BOOLOID,
												  false,
												  linitial(expr->args),
												  (Expr *) bsonConst, InvalidOid,
												  InvalidOid);
		opExpr->opfuncid = BsonRangeMatchFunctionId();
		rangeElements[i].minClause->rinfo->clause = (Expr *) opExpr;
		rangeElements[i].minClause->indexquals = list_make1(
			rangeElements[i].minClause->rinfo);
		rangeElements[i].maxClause->rinfo->clause = (Expr *) opExpr;
		indexClauses = list_delete_ptr(indexClauses, rangeElements[i].maxClause);
	}

	return indexClauses;
}


IndexPath *
TrimIndexRestrictInfoForBtreePath(PlannerInfo *root, IndexPath *indexPath,
								  bool *hasNonIdClauses)
{
	List *clauseRestrictInfos = NIL;
	List *objectIdClauses = NIL;
	ListCell *cell;
	bool hasOtherClauses = false;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *clause = lfirst(cell);

		/* Only append non-lossy clauses, so that we don't consider restrictinfos as covered
		 * by the index later on and we check if those can be covered by the index fully or not. */
		if (!clause->lossy)
		{
			clauseRestrictInfos = lappend(clauseRestrictInfos, clause->rinfo);
		}

		if (clause->indexcol == 1)
		{
			objectIdClauses = lappend(objectIdClauses, clause->rinfo->clause);
		}
	}

	/* Now walk the btree index restrict info for a match */
	List *restrictInfosToRemove = NIL;
	List *additionalIndexClauses = NIL;
	foreach(cell, indexPath->indexinfo->indrestrictinfo)
	{
		RestrictInfo *rinfo = lfirst(cell);
		if (list_member(clauseRestrictInfos, rinfo))
		{
			continue;
		}

		/*
		 * Strip ##= (BsonIndexBoundsEqual) ScalarArrayOpExpr entries from
		 * indrestrictinfo.  When the equivalent object_id = ANY(...) has
		 * already been pushed as an IndexClause, keeping the ##= entry
		 * causes PG to emit it as a redundant Filter in the plan.
		 */
		if (IsA(rinfo->clause, ScalarArrayOpExpr) &&
			IsScalarArrayOpExprTrimmable((ScalarArrayOpExpr *) rinfo->clause))
		{
			restrictInfosToRemove = lappend(restrictInfosToRemove, rinfo);
			continue;
		}

		/* Trim the reservoir sample marker qual if present. */
		if (IsA(rinfo->clause, FuncExpr))
		{
			FuncExpr *funcExpr = (FuncExpr *) rinfo->clause;
			if (funcExpr->funcid == BsonRangeMatchFunctionId())
			{
				if (IsBsonRangeArgsForReservoirSample(funcExpr->args))
				{
					restrictInfosToRemove = lappend(restrictInfosToRemove, rinfo);
					continue;
				}
			}
			else if (IsFuncExprTrimmable(funcExpr))
			{
				restrictInfosToRemove = lappend(restrictInfosToRemove, rinfo);
				continue;
			}
		}

		if (!IsA(rinfo->clause, OpExpr))
		{
			hasOtherClauses = true;
			continue;
		}

		OpExpr *clauseExpr = (OpExpr *) rinfo->clause;
		if (list_length(clauseExpr->args) != 2)
		{
			hasOtherClauses = true;
			continue;
		}

		if (!IsA(linitial(clauseExpr->args), Var) ||
			(castNode(Var, linitial(clauseExpr->args))->varattno !=
			 DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER) ||
			!IsA(lsecond(clauseExpr->args), Const))
		{
			hasOtherClauses = true;
			continue;
		}

		Var *firstVar = linitial(clauseExpr->args);
		Const *secondConst = lsecond(clauseExpr->args);
		pgbson *qual = DatumGetPgBson(secondConst->constvalue);

		pgbsonelement qualElement;
		const char *collation = PgbsonToSinglePgbsonElementWithCollation(qual,
																		 &qualElement);
		if (collation != NULL)
		{
			hasOtherClauses = true;
			continue;
		}

		if (qualElement.pathLength != 3 || strcmp(qualElement.path, "_id") != 0)
		{
			hasOtherClauses = true;
			continue;
		}

		const MongoIndexOperatorInfo *indexOp = GetMongoIndexOperatorByPostgresOperatorId(
			clauseExpr->opno);

		Expr *primaryKeyExpr = NULL;
		Expr *secondaryKeyExpr = NULL;
		if (!GetBtreeIndexBoundQuals(indexOp->indexStrategy, &qualElement.bsonValue,
									 firstVar->varno, &primaryKeyExpr, &secondaryKeyExpr))
		{
			hasOtherClauses = true;
			continue;
		}

		additionalIndexClauses = lappend(additionalIndexClauses, primaryKeyExpr);
		if (secondaryKeyExpr != NULL)
		{
			additionalIndexClauses = lappend(additionalIndexClauses, secondaryKeyExpr);
		}

		restrictInfosToRemove = lappend(restrictInfosToRemove, rinfo);
	}

	list_free(clauseRestrictInfos);
	if (list_length(additionalIndexClauses) == 0 &&
		list_length(restrictInfosToRemove) == 0)
	{
		*hasNonIdClauses = hasOtherClauses;
		return indexPath;
	}

	IndexPath *indexPathCopy = palloc(sizeof(IndexPath));
	memcpy(indexPathCopy, indexPath, sizeof(IndexPath));

	IndexOptInfo *indexInfoCopy = palloc(sizeof(IndexOptInfo));
	memcpy(indexInfoCopy, indexPath->indexinfo, sizeof(IndexOptInfo));
	indexInfoCopy->indrestrictinfo = list_difference_ptr(indexInfoCopy->indrestrictinfo,
														 restrictInfosToRemove);

	indexPathCopy->indexinfo = indexInfoCopy;

	List *origList = indexPathCopy->indexclauses;
	foreach(cell, additionalIndexClauses)
	{
		Expr *clause = lfirst(cell);
		if (list_member(objectIdClauses, clause))
		{
			continue;
		}

		RestrictInfo *additionalRestrictInfo =
			make_simple_restrictinfo(root, clause);
		IndexClause *singleIndexClause = makeNode(IndexClause);
		singleIndexClause->rinfo = additionalRestrictInfo;
		singleIndexClause->indexquals = list_make1(additionalRestrictInfo);
		singleIndexClause->lossy = false;
		singleIndexClause->indexcol = 1;
		singleIndexClause->indexcols = NIL;

		if (origList == indexPathCopy->indexclauses)
		{
			origList = list_copy(indexPathCopy->indexclauses);
		}

		origList = lappend(origList, singleIndexClause);
	}

	indexPathCopy->indexclauses = origList;
	*hasNonIdClauses = hasOtherClauses;
	return indexPathCopy;
}


/*
 * Favor exact primary-key lookups only after TrimIndexRestrictInfoForBtreePath
 * proves that no runtime filters remain. Zeroing costs earlier makes filtered
 * lookups look free; changing estimates without the statistics gate also
 * changes path selection for collections using legacy planner estimates.
 */
static void
UpdatePrimaryKeyLookupEstimates(PlannerInfo *root, IndexPath *indexPath,
								bool hasRuntimeFilters)
{
	if (!EnablePrimaryKeyLookupEstimates || !EnableSupportFunctionIdPushdown ||
		hasRuntimeFilters ||
		!EnablePlannerCostSelectivityFromRelOptInfo(root, indexPath->path.parent))
	{
		return;
	}

	ListCell *cell;
	if (indexPath->path.param_info != NULL)
	{
		foreach(cell, indexPath->path.param_info->ppi_clauses)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
			if (!rinfo->pseudoconstant &&
				!is_redundant_with_indexclauses(rinfo, indexPath->indexclauses))
			{
				return;
			}
		}
	}

	bool hasShardKeyEquality = false;
	bool hasObjectIdEquality = false;
	bool hasObjectIdIn = false;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *clause = lfirst_node(IndexClause, cell);
		if (clause->lossy)
		{
			continue;
		}

		ListCell *qualCell;
		foreach(qualCell, clause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, qualCell);
			if (IsA(rinfo->clause, OpExpr))
			{
				OpExpr *opExpr = (OpExpr *) rinfo->clause;
				hasShardKeyEquality |= clause->indexcol == 0 &&
									   opExpr->opno == BigintEqualOperatorId();
				hasObjectIdEquality |= clause->indexcol == 1 &&
									   opExpr->opno == BsonEqualOperatorId();
			}
			else if (clause->indexcol == 1 &&
					 IsA(rinfo->clause, ScalarArrayOpExpr))
			{
				ScalarArrayOpExpr *opExpr = (ScalarArrayOpExpr *) rinfo->clause;
				hasObjectIdIn |= opExpr->useOr &&
								 opExpr->opno == BsonEqualOperatorId();
			}
		}
	}

	if (hasShardKeyEquality && (hasObjectIdEquality || hasObjectIdIn))
	{
		indexPath->indextotalcost = 0;
		indexPath->path.startup_cost = 0;
		indexPath->path.total_cost = 0;
		if (hasObjectIdEquality)
		{
			indexPath->path.rows = 1;
			indexPath->indexselectivity = 1.0 /
										  Max(indexPath->indexinfo->rel->tuples, 1.0);
		}
	}
}


/*
 * Prune marker-derived IS NOT NULL/fullScan IndexClauses in set_rel_pathlist_hook.
 * Check IndexClause.rinfo for shard_key_qual provenance; retain real bounds
 * and fullScan clauses carrying ordering, grouping, or projection metadata.
 * IndexPath costs and pathkeys are not recomputed here.
 */
void
TrimShardKeyQualIndexClauses(IndexPath *indexPath)
{
	bool isBtreeShardKeyIndex = indexPath->indexinfo->relam == BTREE_AM_OID &&
								indexPath->indexinfo->indexkeys[0] ==
								DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER;
	bool isCompositeIndex = !isBtreeShardKeyIndex &&
							IsCompositeOpFamilyOid(indexPath->indexinfo->relam,
												   indexPath->indexinfo->opfamily[0]);
	if (!isBtreeShardKeyIndex && !isCompositeIndex)
	{
		return;
	}

	List *filteredClauses = NIL;
	bool removedClause = false;
	ListCell *cell;
	foreach(cell, indexPath->indexclauses)
	{
		IndexClause *clause = lfirst_node(IndexClause, cell);
		bool syntheticClause = false;
		if (clause->indexcol == 0 && clause->rinfo != NULL &&
			IsShardKeyQualExpr(clause->rinfo->clause) &&
			list_length(clause->indexquals) == 1)
		{
			RestrictInfo *indexQual = linitial_node(RestrictInfo, clause->indexquals);
			FuncExpr *marker = (FuncExpr *) clause->rinfo->clause;
			if (isBtreeShardKeyIndex && IsA(indexQual->clause, NullTest))
			{
				NullTest *nullTest = (NullTest *) indexQual->clause;
				syntheticClause = nullTest->nulltesttype == IS_NOT_NULL &&
								  !nullTest->argisrow &&
								  equal(nullTest->arg, lthird(marker->args));
			}
			else if (isCompositeIndex && IsA(indexQual->clause, OpExpr))
			{
				OpExpr *rangeExpr = (OpExpr *) indexQual->clause;
				DollarRangeParams params = { 0 };
				if (rangeExpr->opno == BsonRangeMatchOperatorOid() &&
					equal(linitial(rangeExpr->args), linitial(marker->args)) &&
					TryGetRangeParamsForRangeArgs(rangeExpr->args, &params))
				{
					syntheticClause = params.isFullScan &&
									  params.orderScanDirection == 0 &&
									  params.numGroupKeyPaths == 0 &&
									  !params.isMergeSortInPrefixMarker &&
									  !params.isIndexProjectionMetadata;
				}
			}
		}

		if (syntheticClause)
		{
			if (!removedClause)
			{
				/* Sibling paths can share the list; preserve their original clauses. */
				filteredClauses = list_copy_head(indexPath->indexclauses,
												 foreach_current_index(cell));
				removedClause = true;
			}
		}
		else if (removedClause)
		{
			filteredClauses = lappend(filteredClauses, clause);
		}
	}

	/*
	 * Retain the original indexclauses if pruning would leave NIL, for both
	 * index types. Ordered RUM scan initialization needs a scan key, so a
	 * marker-only composite path must keep its fullScan clause.
	 */
	if (filteredClauses != NIL)
	{
		indexPath->indexclauses = filteredClauses;
	}
}


static void
ReplaceExtensionFunctionOperatorsInPartialPath(Path *path)
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	if (IsA(path, IndexPath))
	{
		TrimShardKeyQualIndexClauses((IndexPath *) path);
	}
	else if (IsA(path, BitmapHeapPath))
	{
		ReplaceExtensionFunctionOperatorsInPartialPath(
			((BitmapHeapPath *) path)->bitmapqual);
	}
	else if (IsA(path, BitmapAndPath))
	{
		ReplaceExtensionFunctionOperatorsInPartialPaths(
			((BitmapAndPath *) path)->bitmapquals);
	}
	else if (IsA(path, BitmapOrPath))
	{
		ReplaceExtensionFunctionOperatorsInPartialPaths(
			((BitmapOrPath *) path)->bitmapquals);
	}
	else if (IsA(path, CustomPath))
	{
		ReplaceExtensionFunctionOperatorsInPartialPaths(
			((CustomPath *) path)->custom_paths);
	}
}


/*
 * This function walks all the necessary qualifiers in a query Plan "Path"
 * Note that this currently replaces all the bson_dollar_<op> function calls
 * in the bitmapquals (which are used to display Recheck Conditions in EXPLAIN).
 * This way the Recheck conditions are consistent with the operator clauses pushed
 * to the index. This ensures that recheck conditions are also treated as equivalent
 * to the main index clauses. For more details see create_bitmap_scan_plan()
 */
static Path *
ReplaceFunctionOperatorsInPlanPath(PlannerInfo *root, RelOptInfo *rel, Path *path,
								   PlanParentType parentType,
								   ReplaceExtensionFunctionContext *context)
{
	check_stack_depth();
	CHECK_FOR_INTERRUPTS();

	if (IsA(path, BitmapOrPath))
	{
		BitmapOrPath *orPath = (BitmapOrPath *) path;
		ReplaceExtensionFunctionOperatorsInPaths(root, rel, orPath->bitmapquals,
												 PARENTTYPE_INVALID, context);
	}
	else if (IsA(path, BitmapAndPath))
	{
		BitmapAndPath *andPath = (BitmapAndPath *) path;
		ReplaceExtensionFunctionOperatorsInPaths(root, rel, andPath->bitmapquals,
												 PARENTTYPE_INVALID,
												 context);
		path = OptimizeBitmapQualsForBitmapAnd(andPath, context);
	}
	else if (IsA(path, BitmapHeapPath))
	{
		BitmapHeapPath *heapPath = (BitmapHeapPath *) path;

		/*
		 * TODO: Rebuild or recost this BitmapHeapPath when a BitmapAnd child is
		 * removed. Replacing bitmapqual leaves its rows and costs based on the
		 * original intersection, which can make the broader remaining bitmap
		 * artificially cheap during path selection.
		 */
		heapPath->bitmapqual = ReplaceFunctionOperatorsInPlanPath(root, rel,
																  heapPath->bitmapqual,
																  PARENTTYPE_BITMAPHEAP,
																  context);
	}
	else if (IsA(path, CustomPath) &&
			 (EnablePrimaryKeyCursorScan ||
			  ShouldEnableDynamicCursors()))
	{
		CustomPath *customPath = (CustomPath *) path;
		ReplaceExtensionFunctionOperatorsInPaths(root, rel,
												 customPath->custom_paths,
												 PARENTTYPE_NONE, context);
	}
	else if (IsA(path, IndexPath))
	{
		IndexPath *indexPath = (IndexPath *) path;
		TrimShardKeyQualIndexClauses(indexPath);

		/* Ignore primary key lookup paths parented in a bitmap scan:
		 * This can happen because a RUM index lookup can produce a 0 cost query as well
		 * and Postgres picks both and does a BitmapAnd - instead rely on a top level index path.
		 */
		bool isPrimaryKeyIndexPath = false;
		if (IsBtreePrimaryKeyIndex(indexPath->indexinfo) &&
			list_length(indexPath->indexclauses) > 1 &&
			parentType != PARENTTYPE_INVALID)
		{
			context->primaryKeyLookupPath = indexPath;
			isPrimaryKeyIndexPath = true;
		}

		const VectorIndexDefinition *vectorDefinition = NULL;
		if (indexPath->indexorderbys != NIL)
		{
			/* Only check for vector when there's an order by */
			vectorDefinition = GetVectorIndexDefinitionByIndexAmOid(
				indexPath->indexinfo->relam);
		}

		if (indexPath->indexinfo->indrestrictinfo != NIL && rel->baserestrictinfo == NIL)
		{
			indexPath->indexinfo->indrestrictinfo = NIL;
		}

		if (vectorDefinition != NULL)
		{
			context->hasVectorSearchQuery = true;
			context->queryDataForVectorSearch.VectorAccessMethodOid =
				indexPath->indexinfo->relam;

			/*
			 * For vector search, we also need to extract the search parameter from the wrap function.
			 * ApiCatalogSchemaName.bson_search_param(document, '{ "nProbes": 4 }'::ApiCatalogSchemaName.bson)
			 */
			ExtractAndSetSearchParamterFromWrapFunction(indexPath, context);

			if (EnableVectorForceIndexPushdown)
			{
				context->forceIndexQueryOpData.type = ForceIndexOpType_VectorSearch;
				context->forceIndexQueryOpData.path = indexPath;
			}
		}
		else if (indexPath->indexinfo->relam == GIST_AM_OID &&
				 list_length(indexPath->indexorderbys) == 1)
		{
			/* Specific to geonear: Check if the geonear query is pushed to index */
			Expr *orderByExpr = linitial(indexPath->indexorderbys);
			if (IsA(orderByExpr, OpExpr) && ((OpExpr *) orderByExpr)->opno ==
				BsonGeonearDistanceOperatorId())
			{
				context->forceIndexQueryOpData.type = ForceIndexOpType_GeoNear;
				context->forceIndexQueryOpData.path = indexPath;
			}
		}
		else
		{
			/* RUM/GIST indexes */
			ListCell *indexPathCell;
			foreach(indexPathCell, indexPath->indexclauses)
			{
				IndexClause *iclause = (IndexClause *) lfirst(indexPathCell);
				RestrictInfo *rinfo = iclause->rinfo;
				ReplaceExtensionFunctionContext childContext = { 0 };
				childContext.inputData = context->inputData;
				childContext.forceIndexQueryOpData = context->forceIndexQueryOpData;
				bool trimClauses = false;
				rinfo->clause = ProcessRestrictionInfoAndRewriteFuncExpr(
					rinfo->clause,
					&childContext, trimClauses);
			}

			if (BsonIndexAmRequiresRangeOptimization(indexPath->indexinfo->relam,
													 indexPath->indexinfo->opfamily[0]))
			{
				indexPath->indexclauses = OptimizeIndexExpressionsForRange(
					indexPath->indexclauses);
			}
		}

		indexPath = OptimizeIndexPathForFilters(indexPath, context);

		/* For btree indexscans ensure that we trim alternate quals */
		if (isPrimaryKeyIndexPath && indexPath->path.pathtype != T_IndexOnlyScan)
		{
			bool hasRuntimeFilters = false;
			indexPath = TrimIndexRestrictInfoForBtreePath(root, indexPath,
														  &hasRuntimeFilters);
			UpdatePrimaryKeyLookupEstimates(root, indexPath, hasRuntimeFilters);
			path = (Path *) indexPath;
		}
	}

	return path;
}


static Expr *
TryRewriteObjectIndexRestrictionInfoFuncExpr(FuncExpr *funcExpr)
{
	if (!IsClusterVersionAtleast(DocDB_V0, 112, 1))
	{
		return NULL;
	}

	List *args = funcExpr->args;

	if (list_length(args) != 3)
	{
		return NULL;
	}

	/* The regex path is already enabled by default, so we want to keep the two paths separate for risk mitigation
	 * while we stabilize the support function id pushdown for other index strategies. We could potentially just merge
	 * these two branches in a single one, but we don't want to always execute the support function id pushdown branch and accidentally
	 * allow more index strategies than intended based on GUC values. */
	if (EnableSupportFunctionIdPushdown)
	{
		const ObjectIdMongoOperatorInfo *operatorInfo =
			GetObjectIdMongoIndexOperatorByPostgresFuncId(funcExpr->funcid);

		if (operatorInfo->indexOperator.indexStrategy != BSON_INDEX_STRATEGY_INVALID)
		{
			const MongoIndexOperatorInfo *operator =
				GetMongoIndexOperatorInfoByPostgresFuncId(
					operatorInfo->queryOperator.postgresIndexFunctionOidLookup());
			return (Expr *)
				   GetOpExprClauseFromIndexOperator(operator, linitial(args), lthird(
														args),
													NULL);
		}
	}
	else if (funcExpr->funcid == BsonRegexObjectIdMatchFunctionId())
	{
		const MongoIndexOperatorInfo *operator =
			GetMongoIndexOperatorInfoByPostgresFuncId(
				BsonRegexMatchFunctionId());
		return (Expr *)
			   GetOpExprClauseFromIndexOperator(operator, linitial(args), lthird(
													args),
												NULL);
	}

	return NULL;
}


/* Given an expression object, rewrites the function as an equivalent
 * OpExpr. If it's a Bool Expr (AND, NOT, OR) evaluates the inner FuncExpr
 * and replaces them with the OpExpr equivalents.
 *
 * With trimming enabled, the shard-key marker permits removal of derived
 * native hash checks. The original BSON shard-key predicates must still
 * enforce exact matching: a hash alone is not collision-safe.
 */
Expr *
ProcessRestrictionInfoAndRewriteFuncExpr(Expr *clause,
										 ReplaceExtensionFunctionContext *context,
										 bool trimClauses)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	/* These are unresolved functions from the index planning */
	if (IsA(clause, FuncExpr) || IsA(clause, OpExpr))
	{
		List *args;
		const MongoIndexOperatorInfo *operator = GetMongoIndexQueryOperatorFromNode(
			(Node *) clause, &args);
		if (operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_TEXT)
		{
			/*
			 * For text indexes, we inject a noop filter that does nothing, but tracks
			 * the serialization details of the index. This is then later used in $meta
			 * queries to get the rank
			 */
			if (context->forceIndexQueryOpData.type == ForceIndexOpType_None)
			{
				context->forceIndexQueryOpData.type = ForceIndexOpType_Text;
			}

			if (context->forceIndexQueryOpData.type != ForceIndexOpType_Text)
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg(
									"Text index pushdown is not supported for this query")));
			}

			QueryTextIndexData *textIndexData =
				(QueryTextIndexData *) context->forceIndexQueryOpData.opExtraState;

			if (textIndexData != NULL && textIndexData->indexOptions != NULL)
			{
				/* TODO: Make TextIndex force use the index path if available
				 * Today this isn't guaranteed if there's another path picked
				 * e.g. ORDER BY object_id.
				 */
				context->inputData.isRuntimeTextScan = true;
				OpExpr *expr = GetOpExprClauseFromIndexOperator(
					operator, linitial(args), lsecond(args),
					textIndexData->indexOptions);
				Expr *finalExpr = (Expr *) GetFuncExprForTextWithIndexOptions(
					expr->args, textIndexData->indexOptions,
					context->inputData.isRuntimeTextScan,
					textIndexData);
				if (finalExpr != NULL)
				{
					return finalExpr;
				}
			}
		}
		else if (operator->indexStrategy != BSON_INDEX_STRATEGY_INVALID)
		{
			return (Expr *)
				   GetOpExprClauseFromIndexOperator(operator, linitial(args), lsecond(
														args),
													NULL);
		}
		else if (IsA(clause, OpExpr))
		{
			OpExpr *opExpr = (OpExpr *) clause;
			if (trimClauses && context->hasShardKeyQueryPlanQual &&
				opExpr->opno == BigintEqualOperatorId())
			{
				Expr *firstArg = linitial(opExpr->args);
				if (IsA(firstArg, Var))
				{
					Var *exprVar = (Var *) firstArg;
					if (exprVar->varattno ==
						DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER)
					{
						/* Exact BSON matching makes this derived hash check redundant. */
						return NULL;
					}
				}
			}
		}
		else if (IsA(clause, FuncExpr))
		{
			FuncExpr *funcExpr = (FuncExpr *) clause;
			if (trimClauses && IsFuncExprTrimmable(funcExpr))
			{
				/* Trim these */
				return NULL;
			}

			if (trimClauses && funcExpr->funcid == BsonRangeMatchFunctionId())
			{
				/* Trim the reservoir sample marker qual if present. */
				if (IsBsonRangeArgsForReservoirSample(funcExpr->args))
				{
					return NULL;
				}
			}

			if (IsClusterVersionAtleast(DocDB_V0, 114, 1) &&
				funcExpr->funcid == BsonDollarDistinctExistsFunctionOid())
			{
				/*
				 * On an index path the distinct-exists marker is matched to the
				 * index, so lower it to the equivalent "path >= MinKey" OpExpr.
				 * This keeps the bitmap recheck expressed with the same operator
				 * as the index condition instead of the raw FuncExpr, so the
				 * planner treats it as index-handled rather than a redundant
				 * runtime recheck. On non-index (baserestrictinfo) paths the
				 * marker is trimmed above, since distinct already excludes
				 * documents missing the path.
				 */
				Expr *secondArg = lsecond(funcExpr->args);
				if (!IsA(secondArg, Const) || ((Const *) secondArg)->constisnull)
				{
					return clause;
				}

				pgbsonelement pathElement;
				PgbsonToSinglePgbsonElement(
					DatumGetPgBson(((Const *) secondArg)->constvalue),
					&pathElement);
				return (Expr *) CreateExistsTrueOpExpr(
					linitial(funcExpr->args), pathElement.path,
					pathElement.pathLength);
			}

			if (funcExpr->funcid == BsonFullScanFunctionOid())
			{
				Expr *firstArg = linitial(funcExpr->args);
				Expr *secondArg = lsecond(funcExpr->args);
				if (!IsA(secondArg, Const))
				{
					return clause;
				}

				Const *secondConst = (Const *) secondArg;

				/* Use the sort direction from the spec */
				int querySortDirection = 0;
				return CreateKnownFullScanExpr(
					secondConst->constvalue,
					firstArg, querySortDirection);
			}

			Expr *finalPrimaryKeyExpr = TryRewriteObjectIndexRestrictionInfoFuncExpr(
				funcExpr);
			if (finalPrimaryKeyExpr != NULL)
			{
				return finalPrimaryKeyExpr;
			}

			/* Delegate to extended index AM rewrite hook if available */
			if (EnableExtendedIndexes &&
				context->forceIndexQueryOpData.type == ForceIndexOpType_ExtendedIndex &&
				context->forceIndexQueryOpData.opExtraState != NULL)
			{
				QueryExtendedIndexContext *amContext =
					(QueryExtendedIndexContext *)
					context->forceIndexQueryOpData.opExtraState;
				if (amContext->indexAmEntry != NULL &&
					amContext->indexAmEntry->query_index_path_support_funcs != NULL)
				{
					QueryIndexPathSupportFuncs *support_funcs =
						amContext->indexAmEntry->query_index_path_support_funcs;
					Expr *rewritten =
						support_funcs->rewriteFuncExprFunc(funcExpr, context,
														   trimClauses);

					if (rewritten != (Expr *) funcExpr)
					{
						return rewritten;
					}
				}
			}
		}
	}
	else if (IsA(clause, NullTest))
	{
		NullTest *nullTest = (NullTest *) clause;
		CheckNullTestForGeoSpatialForcePushdown(context, nullTest);
	}
	else if (IsA(clause, ScalarArrayOpExpr))
	{
		if (context->inputData.isShardQuery && trimClauses)
		{
			ScalarArrayOpExpr *scalarArrayOpExpr = (ScalarArrayOpExpr *) clause;
			if (context->hasShardKeyQueryPlanQual &&
				IsScalarArrayOpExprShardKeyEquality(clause))
			{
				return NULL;
			}

			if (IsScalarArrayOpExprTrimmable(scalarArrayOpExpr))
			{
				return NULL;
			}
		}
	}
	else if (IsA(clause, BoolExpr))
	{
		BoolExpr *boolExpr = (BoolExpr *) clause;
		List *processedBoolArgs = NIL;
		ListCell *boolArgsCell;

		/* Evaluate args of the Boolean expression for FuncExprs */
		foreach(boolArgsCell, boolExpr->args)
		{
			Expr *innerExpr = (Expr *) lfirst(boolArgsCell);
			Expr *processedExpr = ProcessRestrictionInfoAndRewriteFuncExpr(
				innerExpr, context, trimClauses);
			if (processedExpr != NULL)
			{
				processedBoolArgs = lappend(processedBoolArgs,
											processedExpr);
			}
		}

		if (list_length(processedBoolArgs) == 0)
		{
			return NULL;
		}
		else if (list_length(processedBoolArgs) == 1 &&
				 boolExpr->boolop != NOT_EXPR)
		{
			/* If there's only one argument for $and/$or, return it */
			return (Expr *) linitial(processedBoolArgs);
		}

		boolExpr->args = processedBoolArgs;
	}

	return clause;
}


/*
 * Given a Mongo Index operator and a FuncExpr/OpExpr args that were constructed in the
 * query planner, along with the index options for an index, constructs an opExpr that is
 * appropriate for that index.
 * For regular operators this means converting to an operator that is used by that index
 * For TEXT this uses the language and weights that are in the index options to generate an
 * appropriate TSQuery.
 */
OpExpr *
GetOpExprClauseFromIndexOperator(const MongoIndexOperatorInfo *operator,
								 Expr *firstArgExpr, Expr *secondArg,
								 bytea *indexOptions)
{
	/* the index is valid for this qualifier - convert to opexpr */
	Oid operatorId = GetMongoQueryOperatorOid(operator);
	if (!OidIsValid(operatorId))
	{
		ereport(ERROR, (errmsg("<bson> %s <bson> operator not defined",
							   operator->postgresOperatorName)));
	}

	if (operator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_TEXT)
	{
		/* for $text, we convert the input query into a 'tsvector' @@ 'tsquery' */
		Node *firstArg = (Node *) firstArgExpr;
		Node *bsonOperand = (Node *) secondArg;

		if (!IsA(bsonOperand, Const))
		{
			ereport(ERROR, (errmsg("Expecting a constant value for the text query")));
		}

		Const *operand = (Const *) bsonOperand;

		Assert(operand->consttype == BsonTypeId());
		pgbson *bsonValue = DatumGetPgBson(operand->constvalue);
		pgbsonelement element;
		PgbsonToSinglePgbsonElement(bsonValue, &element);

		Datum result = BsonTextGenerateTSQuery(&element.bsonValue, indexOptions);
		operand = makeConst(TSQUERYOID, -1, InvalidOid, -1, result,
							false, false);
		return (OpExpr *) make_opclause(operatorId, BOOLOID, false,
										(Expr *) firstArg,
										(Expr *) operand, InvalidOid, InvalidOid);
	}
	else
	{
		/* construct document <operator> <value> expression */
		Node *firstArg = (Node *) firstArgExpr;
		Node *operand = (Node *) secondArg;

		Expr *operandExpr;
		if (IsA(operand, Const))
		{
			Const *constOp = (Const *) operand;
			constOp = copyObject(constOp);
			constOp->consttype = BsonTypeId();
			operandExpr = (Expr *) constOp;
		}
		else if (IsA(operand, Var))
		{
			Var *varOp = (Var *) operand;
			varOp = copyObject(varOp);
			varOp->vartype = BsonTypeId();
			operandExpr = (Expr *) varOp;
		}
		else if (IsA(operand, Param))
		{
			Param *paramOp = (Param *) operand;
			paramOp = copyObject(paramOp);
			paramOp->paramtype = BsonTypeId();
			operandExpr = (Expr *) paramOp;
		}
		else
		{
			operandExpr = (Expr *) operand;
		}

		return (OpExpr *) make_opclause(operatorId, BOOLOID, false,
										(Expr *) firstArg,
										operandExpr, InvalidOid, InvalidOid);
	}
}


/*
 * Remove bitmap branches whose sole index clause repeats a derived shard hash.
 * Unsharded collections use the collection-ID equality; sharded collections
 * require the marker recording accepted targeting. Keep branches that also
 * constrain object_id, and preserve the original BSON predicates.
 *
 * This prunes existing paths without re-costing alternatives or adding order.
 * A smaller bitmap plan can still require a Sort that an ordered index scan
 * would avoid; pruning alone does not establish the cheapest plan.
 */
Path *
OptimizeAndTrimBitmapQualsForBitmapAnd(BitmapAndPath *andPath,
									   bool hasShardedShardPathClause,
									   uint64_t collectionId)
{
	ListCell *cell;
	foreach(cell, andPath->bitmapquals)
	{
		Path *path = (Path *) lfirst(cell);
		if (IsA(path, IndexPath))
		{
			IndexPath *indexPath = (IndexPath *) path;

			if (indexPath->indexinfo->relam != BTREE_AM_OID ||
				list_length(indexPath->indexclauses) != 1)
			{
				/* Skip any non Btree and cases where there are more index
				 * clauses.
				 */
				continue;
			}

			/*
			 * Inspect the original restriction, not derived indexquals. An OR
			 * restriction stays ineligible even if its indexquals use = ANY.
			 */
			IndexClause *clause = linitial(indexPath->indexclauses);
			int64_t shardKeyValueIgnore = 0;
			if (clause->indexcol == 0 && hasShardedShardPathClause &&
				(IsOpExprShardKeyEquality(clause->rinfo->clause, &shardKeyValueIgnore) ||
				 IsScalarArrayOpExprShardKeyEquality(clause->rinfo->clause)))
			{
				andPath->bitmapquals = foreach_delete_current(andPath->bitmapquals, cell);
				continue;
			}

			if (clause->indexcol == 0 &&
				IsOpExprShardKeyForUnshardedCollections(clause->rinfo->clause,
														collectionId))
			{
				/* The index path is a single restrict info on the shard_key_value = 'collectionid'
				 * This index path can be removed.
				 */
				andPath->bitmapquals = foreach_delete_current(andPath->bitmapquals, cell);
				continue;
			}
		}
	}

	if (list_length(andPath->bitmapquals) == 1)
	{
		return (Path *) linitial(andPath->bitmapquals);
	}

	return (Path *) andPath;
}


/*
 * Restrict pruning to shard-table plans. Unsharded queries have a known
 * collection ID; targeted sharded queries carry their rewrite provenance in
 * the marker even when that ID is unavailable in this planning phase.
 */
static Path *
OptimizeBitmapQualsForBitmapAnd(BitmapAndPath *andPath,
								ReplaceExtensionFunctionContext *context)
{
	if (!context->inputData.isShardQuery ||
		(context->inputData.collectionId == 0 && !context->hasShardKeyQueryPlanQual))
	{
		return (Path *) andPath;
	}

	return OptimizeAndTrimBitmapQualsForBitmapAnd(andPath,
												  context->hasShardKeyQueryPlanQual,
												  context->inputData.collectionId);
}


static IndexPath *
OptimizeIndexPathForFilters(IndexPath *indexPath,
							ReplaceExtensionFunctionContext *context)
{
	/* Partial predicates and native index-only scans can own a separate restriction list. */
	if (indexPath->indexinfo->indpred == NIL &&
		indexPath->indexinfo->indrestrictinfo == indexPath->path.parent->baserestrictinfo)
	{
		return indexPath;
	}

	indexPath->indexinfo->indrestrictinfo =
		ReplaceExtensionFunctionOperatorsInRestrictionPaths(
			indexPath->indexinfo->indrestrictinfo, context);

	if (indexPath->indexinfo->indpred == NIL)
	{
		return indexPath;
	}

	/*
	 * If there's a consideration of a bitmap path,
	 * then the PFE can get added as a bitmap qual.
	 * In order to ensure we don't get extra runtime filters,
	 * ensure the structure of the filters on the indexOptInfo
	 * is the same as the one in the index quals.
	 * Do this on a copy of the indexoptinfo to not modify the
	 * one on the base index (in case there's other index paths etc
	 * depending on it).
	 */
	IndexOptInfo *copiedInfo = palloc(sizeof(IndexOptInfo));
	memcpy(copiedInfo, indexPath->indexinfo, sizeof(IndexOptInfo));
	List *processedPred = NIL;
	ListCell *singleCell;
	foreach(singleCell, copiedInfo->indpred)
	{
		Expr *predExpr = (Expr *) lfirst(singleCell);
		if (!IsA(predExpr, OpExpr))
		{
			predExpr = copyObject(predExpr);
		}

		bool trimClauses = true;
		Expr *expr = ProcessRestrictionInfoAndRewriteFuncExpr(predExpr,
															  context, trimClauses);
		if (expr != NULL)
		{
			processedPred = lappend(processedPred, expr);
		}
	}

	copiedInfo->indpred = processedPred;
	indexPath->indexinfo = copiedInfo;

	return indexPath;
}


/*
 * There maybe index paths created if any other applicable index is found
 * cheaper than the geospatial indexes. For geonear force index pushdown
 * we only consider all the geospatial indexes
 */
static List *
UpdateIndexListForGeonear(List *existingIndex,
						  ReplaceExtensionFunctionContext *context)
{
	List *newIndexesListForGeonear = NIL;
	ListCell *indexCell;
	foreach(indexCell, existingIndex)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, indexCell);
		if (index->relam == GIST_AM_OID && index->ncolumns > 0 &&
			(index->opfamily[0] == BsonGistGeographyOperatorFamily() ||
			 index->opfamily[0] == BsonGistGeometryOperatorFamily()))
		{
			newIndexesListForGeonear = lappend(newIndexesListForGeonear, index);
		}
	}
	return newIndexesListForGeonear;
}


/*
 * Pushed the text index query to runtime with index options if
 * no index path can be created
 */
static bool
PushTextQueryToRuntime(PlannerInfo *root, RelOptInfo *rel,
					   ReplaceExtensionFunctionContext *context,
					   MatchIndexPath matchIndexPath)
{
	QueryTextIndexData *textIndexData =
		(QueryTextIndexData *) context->forceIndexQueryOpData.opExtraState;
	if (textIndexData != NULL && textIndexData->indexOptions != NULL)
	{
		context->inputData.isRuntimeTextScan = true;
		return true;
	}
	return false;
}


/*
 * This method checks if the geonear query is eligible for using an alternate
 * index based on the type of query and then creates the index path for with
 * updated index quals again
 */
static bool
TryUseAlternateIndexGeonear(PlannerInfo *root, RelOptInfo *rel,
							ReplaceExtensionFunctionContext *context,
							MatchIndexPath matchIndexPath)
{
	OpExpr *geoNearOpExpr = (OpExpr *) context->forceIndexQueryOpData.opExtraState;
	if (geoNearOpExpr == NULL)
	{
		return false;
	}

	GeonearRequest *request;
	List *_2dIndexList = NIL;
	List *_2dsphereIndexList = NIL;
	GetAllGeoIndexesFromRelIndexList(rel->indexlist, &_2dIndexList,
									 &_2dsphereIndexList);

	if (CanGeonearQueryUseAlternateIndex(geoNearOpExpr, &request))
	{
		char *keyToUse = request->key;
		bool useSphericalIndex = true;
		bool isEmptyKey = strlen(request->key) == 0;
		if (isEmptyKey)
		{
			keyToUse =
				CheckGeonearEmptyKeyCanUseIndex(request, _2dIndexList,
												_2dsphereIndexList,
												&useSphericalIndex);
		}
		UpdateGeoNearQueryTreeToUseAlternateIndex(root, rel, geoNearOpExpr, keyToUse,
												  useSphericalIndex, isEmptyKey);
	}
	else
	{
		/* No index pushdown possible for geonear just error out */
		ThrowGeoNearUnableToFindIndex();
	}

	/* Because we have updated the quals to make use of index which could not be considered
	 * earlier as the indpred don't match and the sort_pathkeys are different, so we need
	 * to make sure that the sort_pathkey are constructed and index predicates are validated with the new quals.
	 */
	root->sort_pathkeys = make_pathkeys_for_sortclauses(root,
														root->parse->sortClause,
														root->parse->targetList);

	/*
	 * Make the query_pathkeys same as sort_pathkeys because we are only intereseted in making
	 * the index path for the geonear sort clause.
	 *
	 * create_index_paths will use the query_pathkeys to match the index with order by clause
	 * and generate the index path
	 */
	root->query_pathkeys = root->sort_pathkeys;

	/* `check_index_predicates` will set the indpred for indexes based on new quals and also
	 * sets indrestrictinfo which is all the quals less the ones that are implicitly implied by the index predicate.
	 * So for creating this we need to used the original restrictinfo list,
	 * we can safely use that because we updated the quals in place.
	 */
	check_index_predicates(root, rel);

	/* Try to create the index paths again with only the quals needed
	 * so that all the other indexes are ignored.
	 */
	rel->pathlist = NIL;
	rel->partial_pathlist = NIL;

	create_index_paths(root, rel);

	Path *matchedPath =
		FindIndexPathForQueryOperator(rel, rel->pathlist,
									  context, matchIndexPath,
									  context->forceIndexQueryOpData.opExtraState);
	if (matchedPath != NULL)
	{
		/* Discard any other path */
		rel->pathlist = list_make1(matchedPath);
		ReplaceExtensionFunctionOperatorsInPaths(root, rel, rel->pathlist,
												 PARENTTYPE_NONE, context);
		return true;
	}
	return false;
}


/*
 * We need to use all the available indexes for text queries as
 * these can be used in OR clauses. And BitmapOrPath requires
 * the indexes in all the OR arms to be present otherwise it can't
 * create a BitmapOrPath.
 * e.g. {$or [{$text: ..., a: 2}, {other: 1}]}. This needs to have
 * an index on `other` so that this text query can be pushed to the index.
 *
 * more info at generate_bitmap_or_paths
 */
static List *
UpdateIndexListForText(List *existingIndex, ReplaceExtensionFunctionContext *context)
{
	ListCell *indexCell;
	bool isValidTextIndexFound = false;
	foreach(indexCell, existingIndex)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, indexCell);
		if (IsBsonRegularIndexAm(index->relam) &&
			index->nkeycolumns > 0)
		{
			for (int i = 0; i < index->nkeycolumns; i++)
			{
				if (IsTextPathOpFamilyOid(index->relam, index->opfamily[i]))
				{
					isValidTextIndexFound = true;
					QueryTextIndexData *textIndexData =
						(QueryTextIndexData *) context->forceIndexQueryOpData.opExtraState;
					if (textIndexData == NULL)
					{
						textIndexData = palloc0(sizeof(QueryTextIndexData));
						context->forceIndexQueryOpData.opExtraState =
							(void *) textIndexData;
					}
					textIndexData->indexOptions = index->opclassoptions[i];

					break;
				}
			}
		}
	}

	if (!isValidTextIndexFound)
	{
		ThrowNoTextIndexFound();
	}

	return existingIndex;
}


/*
 * This today checks BitmapHeapPath, BitmapOrPath, BitmapAndPath and IndexPath
 * and returns true if it has an index path which matches the
 * query operator based on `matchIndexPath` function.
 */
static bool
IsMatchingPathForQueryOperator(RelOptInfo *rel, Path *path,
							   ReplaceExtensionFunctionContext *context,
							   MatchIndexPath matchIndexPath,
							   void *matchContext)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (IsA(path, BitmapHeapPath))
	{
		BitmapHeapPath *bitmapHeapPath = (BitmapHeapPath *) path;
		return IsMatchingPathForQueryOperator(rel, bitmapHeapPath->bitmapqual,
											  context, matchIndexPath, matchContext);
	}
	else if (IsA(path, BitmapOrPath))
	{
		BitmapOrPath *bitmapOrPath = (BitmapOrPath *) path;
		if (FindIndexPathForQueryOperator(rel, bitmapOrPath->bitmapquals, context,
										  matchIndexPath, matchContext) != NULL)
		{
			return true;
		}
		return false;
	}
	else if (IsA(path, BitmapAndPath))
	{
		BitmapAndPath *bitmapAndPath = (BitmapAndPath *) path;
		if (FindIndexPathForQueryOperator(rel, bitmapAndPath->bitmapquals, context,
										  matchIndexPath, matchContext) != NULL)
		{
			return true;
		}
		return false;
	}
	else if (IsA(path, MergeAppendPath))
	{
		MergeAppendPath *mergeAppendPath = (MergeAppendPath *) path;
		ListCell *cell;
		bool isAllMatchingPaths = true;
		foreach(cell, mergeAppendPath->subpaths)
		{
			Path *subpath = (Path *) lfirst(cell);
			if (!IsMatchingPathForQueryOperator(rel, subpath, context,
												matchIndexPath, matchContext))
			{
				isAllMatchingPaths = false;
				break;
			}
		}

		return isAllMatchingPaths;
	}
	else if (IsA(path, IndexPath))
	{
		IndexPath *indexPath = (IndexPath *) path;
		if (matchIndexPath(indexPath, matchContext))
		{
			return true;
		}
		return false;
	}
	return false;
}


/*
 * Checks the newly constructed pathlist to see if the query operator that needs index are
 * pushed to the right index and returns the topLevel path which includes the indexpath for
 * the operator
 *
 * Returns a NULL path in case no index path was found
 */
static Path *
FindIndexPathForQueryOperator(RelOptInfo *rel, List *pathList,
							  ReplaceExtensionFunctionContext *context,
							  MatchIndexPath matchIndexPath,
							  void *matchContext)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (list_length(pathList) == 0)
	{
		return NULL;
	}
	ListCell *cell;
	foreach(cell, pathList)
	{
		Path *path = (Path *) lfirst(cell);
		if (IsMatchingPathForQueryOperator(rel, path, context, matchIndexPath,
										   matchContext))
		{
			return path;
		}
	}
	return NULL;
}


/*
 * Matches the index path for $geoNear query and checks if the index path
 * has a predicate which equals to geonear operator left side arguments which
 * is basically the predicate qual to match to the index
 */
static bool
MatchIndexPathForGeonear(IndexPath *indexPath, void *matchContext)
{
	if (indexPath->indexinfo->relam == GIST_AM_OID &&
		indexPath->indexinfo->nkeycolumns > 0 &&
		(indexPath->indexinfo->opfamily[0] == BsonGistGeographyOperatorFamily() ||
		 indexPath->indexinfo->opfamily[0] == BsonGistGeometryOperatorFamily()))
	{
		OpExpr *geoNearOpExpr = (OpExpr *) matchContext;
		if (geoNearOpExpr == NULL)
		{
			return false;
		}

		if (equal(linitial(geoNearOpExpr->args),
				  linitial(indexPath->indexinfo->indexprs)))
		{
			return true;
		}
	}
	return false;
}


/*
 * This function just performs a pointer equality for two index
 * paths provided
 */
static bool
MatchIndexPathEquals(IndexPath *path, void *matchContext)
{
	Node *matchedIndexPath = (Node *) matchContext;

	if (!IsA(matchedIndexPath, IndexPath))
	{
		return false;
	}

	return path == (IndexPath *) matchedIndexPath;
}


/*
 * Enables/disables the force index pushdown for geonear query based on the configuruation
 * setting `enableIndexForGeonear` or checks if the geonear order by clauses are really present
 * in the query.
 */
static bool
EnableGeoNearForceIndexPushdown(PlannerInfo *root,
								ReplaceExtensionFunctionContext *context)
{
	if (EnableGeonearForceIndexPushdown)
	{
		/* Geonear with no geonear operator (other geo operators) should not force geo index */
		return TryFindGeoNearOpExpr(root, context);
	}

	return false;
}


static bool
DefaultTrueForceIndexPushdown(PlannerInfo *root, ReplaceExtensionFunctionContext *context)
{
	return true;
}


static bool
DefaultFalseForceIndexPushdown(PlannerInfo *root,
							   ReplaceExtensionFunctionContext *context)
{
	return false;
}


/*
 * Matches the indexPath for $text query. It just checks if the index used
 * is a text index, as there can only be at max one text index for a collection.
 */
static bool
MatchIndexPathForText(IndexPath *indexPath, void *matchContext)
{
	if (IsBsonRegularIndexAm(indexPath->indexinfo->relam) &&
		indexPath->indexinfo->ncolumns > 0)
	{
		for (int ind = 0; ind < indexPath->indexinfo->ncolumns; ind++)
		{
			if (IsTextPathOpFamilyOid(indexPath->indexinfo->relam,
									  indexPath->indexinfo->opfamily[ind]))
			{
				return true;
			}
		}
	}
	return false;
}


pg_attribute_noreturn()
static void
ThrowNoTextIndexFound(void)
{
	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INDEXNOTFOUND),
					errmsg("A text index is necessary to perform a $text query.")));
}


static void
ThrowNoVectorIndexFound(void)
{
	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INDEXNOTFOUND),
					errmsg("vector index required for $search query during pushdown")));
}


static bool
MatchIndexPathForVector(IndexPath *indexPath, void *matchContext)
{
	const VectorIndexDefinition *def = GetVectorIndexDefinitionByIndexAmOid(
		indexPath->indexinfo->relam);
	return def != NULL;
}


static List *
UpdateIndexListForVector(List *existingIndex,
						 ReplaceExtensionFunctionContext *context)
{
	/* Trim all indexes except vector indexes for the purposes of planning */
	List *newIndexesListForVector = NIL;
	ListCell *indexCell;
	foreach(indexCell, existingIndex)
	{
		IndexOptInfo *index = lfirst_node(IndexOptInfo, indexCell);
		const VectorIndexDefinition *def = GetVectorIndexDefinitionByIndexAmOid(
			index->relam);
		if (def != NULL)
		{
			newIndexesListForVector = lappend(newIndexesListForVector, index);
		}
	}
	return newIndexesListForVector;
}


static List *
UpdateIndexListForIndexHint(List *existingIndex,
							ReplaceExtensionFunctionContext *context)
{
	/* Trim all indexes except those that match the hint */
	IndexHintMatchContext *hintContext = (IndexHintMatchContext *)
										 context->forceIndexQueryOpData.opExtraState;
	List *newIndexesListForHint = NIL;
	ListCell *indexCell;
	if (UseIndexHintsV2 || ForceUseIndexHintsV2)
	{
		char indexName[NAMEDATALEN];
		int indexNameLen = snprintf(indexName, sizeof(indexName),
									DOCUMENT_DATA_TABLE_INDEX_NAME_FORMAT,
									(int32_t) hintContext->indexId);
		bool isPrimaryKeyHint = strcmp(hintContext->documentDBIndexName,
									   ID_INDEX_NAME) == 0;
		foreach(indexCell, existingIndex)
		{
			IndexOptInfo *index = lfirst_node(IndexOptInfo, indexCell);
			if (isPrimaryKeyHint && IsBtreePrimaryKeyIndex(index))
			{
				newIndexesListForHint = lappend(newIndexesListForHint, index);
			}
			else if (hintContext->indexId > 0)
			{
				char *relName = get_rel_name(index->indexoid);
				if (relName == NULL)
				{
					continue;
				}

				/* Accept a physical suffix, but not another index ID with this prefix. */
				if (strncmp(relName, indexName, indexNameLen) == 0 &&
					(relName[indexNameLen] == '\0' || relName[indexNameLen] == '_'))
				{
					newIndexesListForHint = lappend(newIndexesListForHint, index);
				}
				pfree(relName);
			}
		}

		if (newIndexesListForHint != NIL)
		{
			hintContext->matchedIndexes = newIndexesListForHint;
			return newIndexesListForHint;
		}
		if (ForceUseIndexHintsV2)
		{
			/* An empty list would let alternate-path generation use an unrelated index. */
			ThrowIndexHintUnableToFindIndex();
		}
	}

	foreach(indexCell, existingIndex)
	{
		bool useLibPq = false;
		IndexOptInfo *index = lfirst_node(IndexOptInfo, indexCell);
		const char *docdbIndexName = ExtensionIndexOidGetIndexName(index->indexoid,
																   useLibPq);
		if (docdbIndexName == NULL)
		{
			continue;
		}

		if (strcmp(docdbIndexName, hintContext->documentDBIndexName) == 0)
		{
			newIndexesListForHint = lappend(newIndexesListForHint, index);
		}
	}

	hintContext->matchedIndexes = newIndexesListForHint;
	return newIndexesListForHint;
}


static bool
MatchIndexPathForIndexHint(IndexPath *path, void *matchContext)
{
	const IndexHintMatchContext *context = (const IndexHintMatchContext *) matchContext;
	bool isMatch;
	if (UseIndexHintsV2 || ForceUseIndexHintsV2)
	{
		/*
		 * extension_rumcostestimate_core can copy IndexOptInfo for index-only
		 * scans. Match the indexes resolved for this relation by their local OIDs.
		 */
		isMatch = false;
		ListCell *indexCell;
		foreach(indexCell, context->matchedIndexes)
		{
			const IndexOptInfo *indexInfo = lfirst_node(IndexOptInfo, indexCell);
			if (indexInfo->indexoid == path->indexinfo->indexoid)
			{
				isMatch = true;
				break;
			}
		}
	}
	else
	{
		/* Disabling V2 must also bypass its resolved-index state. */
		bool useLibPq = false;
		const char *docdbIndexName = ExtensionIndexOidGetIndexName(
			path->indexinfo->indexoid, useLibPq);
		if (docdbIndexName == NULL)
		{
			return false;
		}

		isMatch = (strcmp(docdbIndexName, context->documentDBIndexName) == 0);
	}

	/*
	 * Given that we force this index down we update the cost for it to be 0.
	 * In theory this is not needed since this is the only path available.
	 * However, this raised an issue where for RUM, we set the cost to INFINITY.
	 * In explain this is logged as cost: Infinity (without quotes) which breaks
	 * some Json parsers. To not have that happen for selected paths, we explicitly
	 * also set the costs to 0.
	 */

	if (isMatch)
	{
		path->indextotalcost = 0;
		path->path.total_cost = 0;
		path->path.startup_cost = 0;
	}

	return isMatch;
}


static bool
TryUseAlternateIndexForIndexHint(PlannerInfo *root, RelOptInfo *rel,
								 ReplaceExtensionFunctionContext *context,
								 MatchIndexPath matchIndexPath)
{
	IndexHintMatchContext *hintContext =
		(IndexHintMatchContext *) context->forceIndexQueryOpData.opExtraState;

	IndexOptInfo *matchedInfo = NULL;
	if (list_length(rel->indexlist) < 1)
	{
		return false;
	}

	matchedInfo = linitial(rel->indexlist);

	/* Non composite op classes do not support fullscan operators */
	const char *firstIndexPath = NULL;

	if (matchedInfo->unique && matchedInfo->nkeycolumns == 2 &&
		matchedInfo->relam == BTREE_AM_OID)
	{
		/* This will be the primary key Btree create an empty scan on it */
		IndexPath *newPath = create_index_path(root, matchedInfo, NIL, NIL, NIL, NIL,
											   ForwardScanDirection, false, NULL, 1,
											   false);
		add_path(rel, (Path *) newPath);
		return true;
	}

	int indexCol = 0;
	bool isHashedIndex = false;
	bool isWildCardIndex = false;
	if (IsBsonRegularIndexAm(matchedInfo->relam))
	{
		bytea *opClassOptions = matchedInfo->opclassoptions[0];
		if (IsUniqueCheckOpFamilyOid(matchedInfo->relam, matchedInfo->opfamily[0]))
		{
			/* For unique indexes, the first column is the shard key constraint */
			opClassOptions = matchedInfo->opclassoptions[1];
			indexCol = 1;
		}

		isHashedIndex = IsHashedPathOpFamilyOid(
			matchedInfo->relam, matchedInfo->opfamily[indexCol]);

		if (opClassOptions != NULL)
		{
			firstIndexPath = GetFirstPathFromIndexOptionsIfApplicable(
				opClassOptions, &isWildCardIndex);
		}
	}

	if (firstIndexPath == NULL || isWildCardIndex)
	{
		/* For hashed indexes, we don't support pushing down a full scan
		 * TODO: Support that. But in the interim for this unsupported index thunk to
		 * SeqScan.
		 * TODO: Should we do this for all unsupported cases (e.g. geospatial)
		 */
		if (isHashedIndex)
		{
			Path *seqscan = create_seqscan_path(root, rel, NULL, 0);
			add_path(rel, seqscan);
			return true;
		}

		return false;
	}

	/* For Sparse indexes with hint, we create an { exists: true } clause */
	OpExpr *scanClause;
	if (hintContext->isSparse)
	{
		scanClause = CreateExistsTrueOpExpr(
			hintContext->documentExpr,
			firstIndexPath, strlen(firstIndexPath));
	}
	else
	{
		int32_t orderByScanDirectionNone = 0;
		scanClause = CreateFullScanOpExpr(
			hintContext->documentExpr,
			firstIndexPath, strlen(firstIndexPath), orderByScanDirectionNone);
	}

	RestrictInfo *fullScanRestrictInfo =
		make_simple_restrictinfo(root, (Expr *) scanClause);
	IndexClause *singleIndexClause = makeNode(IndexClause);
	singleIndexClause->rinfo = fullScanRestrictInfo;
	singleIndexClause->indexquals = list_make1(fullScanRestrictInfo);
	singleIndexClause->lossy = false;
	singleIndexClause->indexcol = indexCol;
	singleIndexClause->indexcols = NIL;

	List *indexClauses = list_make1(singleIndexClause);
	IndexPath *newPath = create_index_path(root, matchedInfo, indexClauses, NIL, NIL, NIL,
										   ForwardScanDirection, false, NULL, 1,
										   false);

	/* See comment as well in MatchIndexPathForIndexHint */
	newPath->indextotalcost = 0;
	newPath->path.total_cost = 0;
	newPath->path.startup_cost = 0;
	add_path(rel, (Path *) newPath);
	return true;
}


static void
ThrowIndexHintUnableToFindIndex(void)
{
	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_UNABLETOFINDINDEX),
					errmsg(
						"index specified by index hint is not found or invalid for the filters")));
}


static List *
UpdateIndexListForPrimaryKeyLookup(List *existingIndex,
								   ReplaceExtensionFunctionContext *context)
{
	/* This is done in the alternate path scenario */
	return NIL;
}


static bool
MatchIndexPathForPrimaryKeyLookup(IndexPath *path, void *matchContext)
{
	/* TODO: Can we do better here */
	return false;
}


/*
 * TryUseAlternateIndexForPrimaryKeyLookup is the "always succeeds" fallback for
 * primary key pushdown. Called when ForceIndexForQueryOperators could not find a
 * matching btree PK path via create_index_paths + MatchIndexPathForPrimaryKeyLookup.
 *
 * It manually constructs a btree IndexPath on (shard_key_value, object_id):
 *  - If an existing PK IndexPath was found during WalkPathsForIndexOperations
 *    (primaryKeyLookupPath), it reuses that path and appends the object_id clause
 *    if missing.
 *  - Otherwise, builds a fresh IndexPath with both shard_key and object_id clauses.
 *
 * With support-function pushdown and collection statistics, costs are reduced
 * after trimming only when no runtime filters remain. Otherwise retain legacy
 * zero costing.
 * For point equality on _id, cardinality is set to 1.
 *
 * After creating the path, removes redundant runtime _id filters from
 * baserestrictinfo to avoid double evaluation:
 *  - For _id equality: removes BsonEqualMatchRuntime if values match.
 *  - For _id $in: removes BsonInMatch if the ScalarArrayOpExpr array matches
 *    (via InMatchIsEquvalentTo).
 */
static bool
TryUseAlternateIndexForPrimaryKeyLookup(PlannerInfo *root, RelOptInfo *rel,
										ReplaceExtensionFunctionContext *indexContext,
										MatchIndexPath matchIndexPath)
{
	PrimaryKeyLookupContext *context =
		(PrimaryKeyLookupContext *) indexContext->forceIndexQueryOpData.opExtraState;

	IndexOptInfo *primaryKeyInfo = GetPrimaryKeyIndexOptInfo(rel);
	if (primaryKeyInfo == NULL)
	{
		return false;
	}

	IndexClause *objectIdClause =
		BuildPointReadIndexClause(context->objectId.restrictInfo, 1);

	IndexPath *path = NULL;
	if (context->primaryKeyLookupPath != NULL &&
		IsA(context->primaryKeyLookupPath, IndexPath))
	{
		path = (IndexPath *) context->primaryKeyLookupPath;

		bool indexPathHasEquality = false;
		ListCell *clauseCell;
		foreach(clauseCell, path->indexclauses)
		{
			IndexClause *clause = (IndexClause *) lfirst(clauseCell);
			if (clause->rinfo == context->objectId.restrictInfo)
			{
				indexPathHasEquality = true;
				break;
			}
		}

		if (!indexPathHasEquality)
		{
			path->indexclauses = lappend(path->indexclauses, objectIdClause);
		}
	}
	else
	{
		IndexClause *shardKeyClause =
			BuildPointReadIndexClause(context->shardKeyQualExpr, 0);
		List *clauses = list_make2(shardKeyClause, objectIdClause);
		List *orderbys = NIL;
		List *orderbyCols = NIL;
		List *pathKeys = NIL;
		bool indexOnly = false;
		Relids outerRelids = bms_copy(rel->lateral_relids);

		outerRelids = bms_add_members(outerRelids,
									  context->objectId.restrictInfo->clause_relids);
		if (context->shardKeyQualExpr->clause_relids)
		{
			outerRelids = bms_add_members(outerRelids,
										  context->shardKeyQualExpr->clause_relids);
		}

		outerRelids = bms_del_member(outerRelids, rel->relid);

#if PG_VERSION_NUM < 160000

		/* Enforce convention that outerRelids is exactly NULL if empty */
		if (bms_is_empty(outerRelids))
		{
			outerRelids = NULL;
		}
#endif

		double loopCount = 1;
		bool partialPath = false;
		path = create_index_path(root, primaryKeyInfo, clauses, orderbys,
								 orderbyCols, pathKeys,
								 ForwardScanDirection, indexOnly,
								 outerRelids,
								 loopCount, partialPath);
	}

	/* Set cardinality for primary key lookup */
	if (context->objectId.isPrimaryKeyEquality)
	{
		path->path.rows = 1;
	}

	/* Preserve legacy fallback costing unless the new estimate policy is eligible. */
	bool useSupportFunctionCosts = EnablePrimaryKeyLookupEstimates &&
								   EnableSupportFunctionIdPushdown &&
								   EnablePlannerCostSelectivityFromRelOptInfo(root, rel);
	if (!useSupportFunctionCosts)
	{
		path->indextotalcost = 0;
		path->path.startup_cost = 0;
		path->path.total_cost = 0;
		add_path(rel, (Path *) path);
	}

	/* Trim the runtime expr if available */
	ListCell *runtimeCell;
	if (context->objectId.equalityBsonValue.value_type != BSON_TYPE_EOD)
	{
		foreach(runtimeCell, context->runtimeEqualityRestrictionData)
		{
			RuntimePrimaryKeyRestrictionData *equalityRestrictionData =
				(RuntimePrimaryKeyRestrictionData *) lfirst(runtimeCell);
			if (equalityRestrictionData->restrictInfo != NULL &&
				context->objectId.equalityBsonValue.value_type != BSON_TYPE_EOD &&
				BsonValueEquals(&context->objectId.equalityBsonValue,
								&equalityRestrictionData->value))
			{
				rel->baserestrictinfo = list_delete_ptr(rel->baserestrictinfo,
														equalityRestrictionData->
														restrictInfo);
			}
		}
	}
	else if (IsA(context->objectId.restrictInfo->clause, ScalarArrayOpExpr))
	{
		foreach(runtimeCell, context->runtimeDollarInRestrictionData)
		{
			RuntimePrimaryKeyRestrictionData *equalityRestrictionData =
				(RuntimePrimaryKeyRestrictionData *) lfirst(runtimeCell);
			if (equalityRestrictionData->restrictInfo != NULL &&
				IsA(context->objectId.restrictInfo->clause, ScalarArrayOpExpr) &&
				InMatchIsEquvalentTo(
					(ScalarArrayOpExpr *) context->objectId.restrictInfo->clause,
					&equalityRestrictionData->value))
			{
				rel->baserestrictinfo = list_delete_ptr(rel->baserestrictinfo,
														equalityRestrictionData->
														restrictInfo);
			}
		}
	}

	list_free_deep(context->runtimeDollarInRestrictionData);
	list_free_deep(context->runtimeEqualityRestrictionData);

	if (useSupportFunctionCosts)
	{
		/* Keep the forced path until restriction trimming finalizes its cost. */
		rel->pathlist = list_make1(path);
		rel->partial_pathlist = NIL;
	}
	return true;
}


static void
PrimaryKeyLookupUnableToFindIndex(void)
{
	/* Do nothing and fall back to current behavior/logic */
}


static List *
UpdateIndexListForExtendedIndex(List *existingIndex,
								ReplaceExtensionFunctionContext *context)
{
	if (!EnableExtendedIndexes)
	{
		return existingIndex;
	}

	if (context->forceIndexQueryOpData.type == ForceIndexOpType_ExtendedIndex &&
		context->forceIndexQueryOpData.opExtraState != NULL)
	{
		QueryExtendedIndexContext *amContext =
			(QueryExtendedIndexContext *) context->forceIndexQueryOpData.opExtraState;
		if (amContext->indexAmEntry != NULL &&
			amContext->indexAmEntry->query_index_path_support_funcs != NULL)
		{
			ForceIndexSupportFuncs *supportFuncs =
				amContext->indexAmEntry->query_index_path_support_funcs->
				forceIndexSupportFuncs;

			return supportFuncs->updateIndexes(existingIndex, context);
		}
	}
	return existingIndex;
}


static bool
MatchIndexPathForExtendedIndex(IndexPath *path, void *matchContext)
{
	if (!EnableExtendedIndexes)
	{
		return false;
	}

	if (matchContext != NULL)
	{
		QueryExtendedIndexContext *amContext =
			(QueryExtendedIndexContext *) matchContext;
		if (amContext->indexAmEntry != NULL &&
			amContext->indexAmEntry->query_index_path_support_funcs != NULL)
		{
			ForceIndexSupportFuncs *supportFuncs =
				amContext->indexAmEntry->query_index_path_support_funcs->
				forceIndexSupportFuncs;

			return supportFuncs->matchIndexPath(path, matchContext);
		}
	}
	return false;
}


static bool
TryUseAlternateIndexForExtendedIndex(PlannerInfo *root, RelOptInfo *rel,
									 ReplaceExtensionFunctionContext *context,
									 MatchIndexPath matchIndexPath)
{
	if (!EnableExtendedIndexes)
	{
		return false;
	}

	if (context->forceIndexQueryOpData.type == ForceIndexOpType_ExtendedIndex &&
		context->forceIndexQueryOpData.opExtraState != NULL)
	{
		QueryExtendedIndexContext *amContext =
			(QueryExtendedIndexContext *) context->forceIndexQueryOpData.opExtraState;
		if (amContext->indexAmEntry != NULL &&
			amContext->indexAmEntry->query_index_path_support_funcs != NULL)
		{
			ForceIndexSupportFuncs *supportFuncs =
				amContext->indexAmEntry->query_index_path_support_funcs->
				forceIndexSupportFuncs;

			return supportFuncs->alternatePath(root, rel, context, matchIndexPath);
		}
	}
	return false;
}


static void
ThrowNoExtendedIndexFound(void)
{
	if (!EnableExtendedIndexes)
	{
		return;
	}

	ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INDEXNOTFOUND),
					errmsg(
						"Extended index required for this query but no index found.")));
}


static bool
EnableExtendedIndexForceIndexPushdown(PlannerInfo *root,
									  ReplaceExtensionFunctionContext *context)
{
	if (!EnableExtendedIndexes)
	{
		return false;
	}

	if (context->forceIndexQueryOpData.type == ForceIndexOpType_ExtendedIndex &&
		context->forceIndexQueryOpData.opExtraState != NULL)
	{
		QueryExtendedIndexContext *amContext =
			(QueryExtendedIndexContext *) context->forceIndexQueryOpData.opExtraState;
		if (amContext->indexAmEntry != NULL &&
			amContext->indexAmEntry->query_index_path_support_funcs != NULL)
		{
			ForceIndexSupportFuncs *supportFuncs =
				amContext->indexAmEntry->query_index_path_support_funcs->
				forceIndexSupportFuncs;

			return supportFuncs->enableForceIndexPushdown(root, context);
		}
	}

	return false;
}


static bool
IsSupportedElemMatchExpr(Node *elemMatchExpr, bytea *options,
						 const MongoIndexOperatorInfo **targetOperator,
						 List **innerOpArgs, pgbsonelement *innerQueryElement)
{
	List *innerArgs;
	const MongoIndexOperatorInfo *innerOperator = GetMongoIndexQueryOperatorFromNode(
		elemMatchExpr,
		&innerArgs);
	if (innerOperator == NULL ||
		innerOperator->indexStrategy == BSON_INDEX_STRATEGY_INVALID)
	{
		/* This is not a valid operator for elemMatch */
		return false;
	}

	if (innerOperator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_ELEMMATCH ||
		IsNegationStrategy(innerOperator->indexStrategy))
	{
		/* We don't support negation strategies for nested elemMatch
		 * TODO(Composite): Can we do this safely?
		 */
		return false;
	}

	Node *operand = lsecond(innerArgs);
	Datum innerQueryValue = ((Const *) operand)->constvalue;

	/* Check if the index is valid for the function. The inner Const BSON encodes
	 * any collation alongside the qualifier element, so use it as the single source
	 * of truth rather than relying on a separately-passed collation.
	 */
	pgbsonelement queryElement;
	const char *innerCollation = PgbsonToSinglePgbsonElementWithCollation(
		DatumGetPgBson(innerQueryValue), &queryElement);

	if (!ValidateIndexForQualifierElement(options, &queryElement,
										  innerCollation, innerOperator->indexStrategy))
	{
		return false;
	}

	/* Since $eq can fail to traverse array of array paths, elemMatch pushdown cannot handle
	 * this since we need to skip the recheck.
	 * TODO: If we can get the recheck skipped here, we can support this here too.
	 */
	StringView queryPath = {
		.string = queryElement.path,
		.length = queryElement.pathLength
	};
	if (PathHasArrayIndexElements(&queryPath))
	{
		/* We don't support array index elements in elemMatch */
		return false;
	}

	if (innerOperator->indexStrategy == BSON_INDEX_STRATEGY_DOLLAR_TEXT)
	{
		return false;
	}

	*targetOperator = innerOperator;
	*innerOpArgs = innerArgs;
	*innerQueryElement = queryElement;
	return true;
}


static void
WalkExprAndAddSupportedElemMatchExprs(List *clauses, bytea *options,
									  IndexElemmatchState *elemMatchState, const
									  char *topLevelPath)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	ListCell *elemMatchCell;
	foreach(elemMatchCell, clauses)
	{
		Node *elemMatchExpr = (Node *) lfirst(elemMatchCell);

		if (IsA(elemMatchExpr, BoolExpr))
		{
			BoolExpr *boolExpr = (BoolExpr *) elemMatchExpr;
			if (boolExpr->boolop != AND_EXPR)
			{
				/* We only support $elemMatch with AND expressions */
				continue;
			}

			WalkExprAndAddSupportedElemMatchExprs(
				boolExpr->args, options, elemMatchState, topLevelPath);
			continue;
		}


		List *innerArgs = NIL;
		const MongoIndexOperatorInfo *innerOperator;
		pgbsonelement queryElement;
		if (!IsSupportedElemMatchExpr(elemMatchExpr, options, &innerOperator, &innerArgs,
									  &queryElement))
		{
			continue;
		}

		/* GetOrCreate the path level state */
		ListCell *cell;
		IndexElemMatchPathState *pathState = NULL;
		foreach(cell, elemMatchState->pathStates)
		{
			IndexElemMatchPathState *currentState = lfirst(cell);
			if (currentState->indexPathLength == queryElement.pathLength &&
				strncmp(queryElement.path, currentState->indexPath,
						currentState->indexPathLength) == 0)
			{
				pathState = currentState;
				break;
			}
		}

		if (pathState == NULL)
		{
			/* Not found - build a new one and add it in */
			pathState = palloc0(sizeof(IndexElemMatchPathState));
			pathState->indexPath = queryElement.path;
			pathState->indexPathLength = queryElement.pathLength;

			/* e.g., a: $elemMatch {b.c: 1}.
			 * topLevelPath = a, queryElement.path = a.b.c, suffix = .b.c
			 */
			StringView queryPathView = CreateStringViewFromStringWithLength(
				queryElement.path, queryElement.pathLength);
			StringView topLevelPathView = CreateStringViewFromString(topLevelPath);
			Assert(StringViewStartsWithStringView(&queryPathView, &topLevelPathView));

			StringView relativePathView = StringViewSubstring(
				&queryPathView, topLevelPathView.length);

			pathState->isTopLevel = relativePathView.length == 0;
			if (!pathState->isTopLevel)
			{
				Assert(StringViewStartsWith(&relativePathView, '.'));
				relativePathView = StringViewSubstring(&relativePathView, 1);
				pathState->hasMultiSegmentSubpath = StringViewContains(&relativePathView,
																	   '.');
			}

			elemMatchState->pathStates = lappend(elemMatchState->pathStates, pathState);
		}

		IndexElemMatchSingleOp *singleOp = palloc0(sizeof(IndexElemMatchSingleOp));
		singleOp->op = innerOperator->indexStrategy;
		singleOp->value = queryElement.bsonValue;

		pathState->singleOps = lappend(pathState->singleOps, singleOp);
	}
}


static Expr *
GetElemMatchIndexPushdownOperator(Expr *documentExpr, pgbsonelement *queryElement)
{
	/* In this path, we write the elemMatch as a simple $elemMatch opExpr
	 * with a opExpr format:
	 * "path": { "elemMatchIndexOp": [ { "op": INDEX_STRATEGY, "value": BSON } ] }
	 */
	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	pgbson_writer elemMatchWriter;
	PgbsonWriterStartDocument(&writer, queryElement->path, queryElement->pathLength,
							  &elemMatchWriter);
	PgbsonWriterAppendValue(&elemMatchWriter, "elemMatchIndexOp", 16,
							&queryElement->bsonValue);
	PgbsonWriterEndDocument(&writer, &elemMatchWriter);

	Const *bsonConst = makeConst(BsonTypeId(), -1, InvalidOid, -1, PointerGetDatum(
									 PgbsonWriterGetPgbson(&writer)), false,
								 false);
	return (Expr *) make_opclause(BsonRangeMatchOperatorOid(), BOOLOID, false,
								  documentExpr, (Expr *) bsonConst, InvalidOid,
								  InvalidOid);
}


static Expr *
ProcessElemMatchOperator(bytea *options, Datum queryValue, const
						 MongoIndexOperatorInfo *operator, List *args)
{
	pgbson *queryBson = DatumGetPgBson(queryValue);
	pgbsonelement argElement = { 0 };
	const char *queryCollation = PgbsonToSinglePgbsonElementWithCollation(queryBson,
																		  &argElement);


	BsonQueryOperatorContext context = { 0 };
	BsonQueryOperatorContextCommonBuilder(&context);
	context.documentExpr = linitial(args);
	context.collationString = queryCollation;

	/* Convert the pgbson query into a query AST that processes bson */
	Expr *expr = CreateQualForBsonExpression(&argElement.bsonValue,
											 argElement.path, &context);

	/* Get the underlying list of expressions that are AND-ed */
	List *clauses = make_ands_implicit(expr);

	IndexElemmatchState elemMatchState = { 0 };

	WalkExprAndAddSupportedElemMatchExprs(clauses, options, &elemMatchState,
										  argElement.path);

	if (elemMatchState.pathStates == NIL)
	{
		return NULL;
	}

	ListCell *cell;

	List *overallQuals = NIL;
	foreach(cell, elemMatchState.pathStates)
	{
		IndexElemMatchPathState *pathState = lfirst(cell);
		ListCell *innerCell;

		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		pgbson_array_writer arrayWriter;
		PgbsonWriterStartArray(&writer, "", 0, &arrayWriter);

		foreach(innerCell, pathState->singleOps)
		{
			IndexElemMatchSingleOp *singleOp = lfirst(innerCell);

			pgbson_writer qualWriter;
			PgbsonArrayWriterStartDocument(&arrayWriter, &qualWriter);
			PgbsonWriterAppendInt32(&qualWriter, "op", 2, singleOp->op);
			PgbsonWriterAppendValue(&qualWriter, "value", 5, &singleOp->value);
			PgbsonWriterAppendBool(&qualWriter, "isTopLevel", 10, pathState->isTopLevel);
			if (EnableCompositeReducedCorrelatedBoundsPlanning)
			{
				PgbsonWriterAppendBool(&qualWriter, "hasMultiSegmentSubpath", 22,
									   pathState->hasMultiSegmentSubpath);
			}
			PgbsonArrayWriterEndDocument(&arrayWriter, &qualWriter);
		}

		pgbsonelement queryElement;
		queryElement.path = pathState->indexPath;
		queryElement.pathLength = pathState->indexPathLength;
		queryElement.bsonValue = PgbsonArrayWriterGetValue(&arrayWriter);
		Expr *result = GetElemMatchIndexPushdownOperator(context.documentExpr,
														 &queryElement);
		PgbsonWriterFree(&writer);
		list_free_deep(pathState->singleOps);
		pathState->singleOps = NIL;
		overallQuals = lappend(overallQuals, result);
	}

	list_free_deep(elemMatchState.pathStates);
	return make_ands_explicit(overallQuals);
}


static OpExpr *
CreateExistsTrueOpExpr(Expr *documentExpr, const char *sourcePath,
					   uint32_t sourcePathLength)
{
	/* If the index is valid for the function, convert it to an OpExpr for a
	 * $exists true.
	 */
	pgbson_writer writer;
	PgbsonWriterInit(&writer);

	bson_value_t minKey = { 0 };
	minKey.value_type = BSON_TYPE_MINKEY;
	PgbsonWriterAppendValue(&writer, sourcePath, sourcePathLength, &minKey);
	Const *bsonConst = makeConst(BsonTypeId(), -1, InvalidOid, -1, PointerGetDatum(
									 PgbsonWriterGetPgbson(&writer)), false,
								 false);

	const MongoIndexOperatorInfo *info = GetMongoIndexOperatorInfoByPostgresFuncId(
		BsonGreaterThanEqualMatchIndexFunctionId());
	OpExpr *opExpr = (OpExpr *) make_opclause(GetMongoQueryOperatorOid(info), BOOLOID,
											  false,
											  documentExpr,
											  (Expr *) bsonConst, InvalidOid,
											  InvalidOid);
	opExpr->opfuncid = BsonGreaterThanEqualMatchIndexFunctionId();
	return opExpr;
}


static OpExpr *
CreateFullScanOpExprCore(Expr *documentExpr, const char *sourcePath,
						 uint32_t sourcePathLength, int32_t orderByDirection,
						 int32_t numGroupKeyPaths)
{
	/* If the index is valid for the function, convert it to an OpExpr for a
	 * $range full scan.
	 */
	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	pgbson_writer rangeWriter;
	PgbsonWriterStartDocument(&writer, sourcePath, sourcePathLength,
							  &rangeWriter);
	if (orderByDirection == 0)
	{
		PgbsonWriterAppendBool(&rangeWriter, "fullScan", 8, true);
	}
	else
	{
		PgbsonWriterAppendInt32(&rangeWriter, "orderByScan", 11, orderByDirection);
	}

	if (numGroupKeyPaths > 0)
	{
		PgbsonWriterAppendInt32(&rangeWriter, "numGroupKeyPaths", 16,
								numGroupKeyPaths);
	}

	PgbsonWriterEndDocument(&writer, &rangeWriter);

	Const *bsonConst = makeConst(BsonTypeId(), -1, InvalidOid, -1, PointerGetDatum(
									 PgbsonWriterGetPgbson(&writer)), false,
								 false);
	OpExpr *opExpr = (OpExpr *) make_opclause(BsonRangeMatchOperatorOid(), BOOLOID,
											  false,
											  documentExpr,
											  (Expr *) bsonConst, InvalidOid,
											  InvalidOid);
	opExpr->opfuncid = BsonRangeMatchFunctionId();
	return opExpr;
}


OpExpr *
CreateFullScanOpExpr(Expr *documentExpr, const char *sourcePath, uint32_t
					 sourcePathLength, int32_t orderByDirection)
{
	int32_t numGroupKeyPaths = 0;
	return CreateFullScanOpExprCore(documentExpr, sourcePath, sourcePathLength,
									orderByDirection, numGroupKeyPaths);
}


OpExpr *
CreateGroupKeyPathCountOpExpr(Expr *documentExpr, const char *sourcePath,
							  uint32_t sourcePathLength,
							  int32_t numGroupKeyPaths)
{
	int32_t orderByDirection = 0;
	return CreateFullScanOpExprCore(documentExpr, sourcePath, sourcePathLength,
									orderByDirection, numGroupKeyPaths);
}


bool
GetBtreeIndexBoundQuals(BsonIndexStrategy strategy, const bson_value_t *queryValue, Index
						varno, Expr **firstBound, Expr **secondBound)
{
	switch (strategy)
	{
		case BSON_INDEX_STRATEGY_DOLLAR_EQUAL:
		{
			*firstBound = MakeSimpleIdExpr(queryValue, varno, BsonEqualOperatorId());
			*secondBound = NULL;
			return true;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_GREATER:
		{
			*firstBound = MakeSimpleIdExpr(queryValue, varno,
										   BsonGreaterThanOperatorId());
			*secondBound = MakeUpperBoundIdExpr(queryValue, varno);
			return true;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL:
		{
			*firstBound = MakeSimpleIdExpr(queryValue, varno,
										   BsonGreaterThanEqualOperatorId());
			*secondBound = MakeUpperBoundIdExpr(queryValue, varno);
			return true;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_LESS:
		{
			*firstBound = MakeSimpleIdExpr(queryValue, varno, BsonLessThanOperatorId());
			*secondBound = MakeLowerBoundIdExpr(queryValue, varno);
			return true;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_LESS_EQUAL:
		{
			*firstBound = MakeSimpleIdExpr(queryValue, varno,
										   BsonLessThanEqualOperatorId());
			*secondBound = MakeLowerBoundIdExpr(queryValue, varno);
			return true;
		}

		case BSON_INDEX_STRATEGY_DOLLAR_IN:
		{
			if (queryValue->value_type != BSON_TYPE_ARRAY)
			{
				return false;
			}

			List *inArgs = NIL;
			bson_iter_t inQualsIter;
			BsonValueInitIterator(queryValue, &inQualsIter);


			/* Get the $in values */
			while (bson_iter_next(&inQualsIter))
			{
				const bson_value_t *inValue = bson_iter_value(&inQualsIter);
				if (inValue->value_type == BSON_TYPE_REGEX)
				{
					/*
					 * Equality to a regex value does not match the strings that
					 * satisfy that regex. Keep the whole $in as a runtime match.
					 */
					return false;
				}

				inArgs = lappend(inArgs, MakeBsonConst(BsonValueToDocumentPgbson(
														   inValue)));
			}

			if (inArgs != NIL)
			{
				/* Create an IN clause, in SQL this is
				 * a "ANY ( bson[] )" expression.
				 */
				ScalarArrayOpExpr *inOperator = makeNode(ScalarArrayOpExpr);
				inOperator->useOr = true;
				inOperator->opno = BsonEqualOperatorId();
				inOperator->opfuncid = BsonEqualFunctionOid();

				/* First arg is the object_id var */
				AttrNumber documentIdAttnum = 2;
				Var *documentIdVar = makeVar(varno,
											 documentIdAttnum,
											 BsonTypeId(), -1,
											 InvalidOid, 0);

				/* Second arg is an ArrayExpr containing the documents */
				ArrayExpr *arrayExpr = makeNode(ArrayExpr);
				arrayExpr->array_typeid = GetBsonArrayTypeOid();
				arrayExpr->element_typeid = BsonTypeId();
				arrayExpr->multidims = false;
				arrayExpr->elements = inArgs;
				inOperator->args = list_make2(documentIdVar, arrayExpr);

				*firstBound = (Expr *) inOperator;
				*secondBound = NULL;
				return true;
			}
		}

		default:
			return false;
	}

	return false;
}


/*
 * When querying a table with no filters and an orderby, there is a full scan
 * filter applied that allows for index pushdowns. If this is the first key
 * of a composite index, allow the pushdown to support cases like
 * SELECT document from table order by a asc
 */
static Expr *
ProcessFullScanForOrderBy(SupportRequestIndexCondition *req, List *args)
{
	Node *operand = lsecond(args);
	if (!IsA(operand, Const))
	{
		return NULL;
	}

	/* Try to get the index options we serialized for the index.
	 * If one doesn't exist, we can't handle push downs of this clause */
	bytea *options = req->index->opclassoptions[req->indexcol];
	if (options == NULL)
	{
		return NULL;
	}

	Oid operatorFamily = req->index->opfamily[req->indexcol];
	Datum queryValue = ((Const *) operand)->constvalue;

	if (!IsCompositeOpFamilyOid(req->index->relam, operatorFamily))
	{
		return NULL;
	}

	pgbsonelement sortElement;
	const char *queryCollation = PgbsonToSinglePgbsonElementWithCollation(
		DatumGetPgBson(queryValue), &sortElement);
	if (!IsQueryCollationCompatibleWithIndex(queryCollation, options))
	{
		return NULL;
	}

	if (!ValidateIndexForQualifierValue(options, queryValue,
										BSON_INDEX_STRATEGY_DOLLAR_ORDERBY))
	{
		return NULL;
	}

	int8_t sortDirection;
	GetCompositeOpClassColumnNumber(sortElement.path, options,
									&sortDirection);

	int32_t querySortDirection = BsonValueAsInt32(&sortElement.bsonValue);
	bool indexCanOrder = false;
	bool indexSupportsReverseSort = GetIndexSupportsBackwardsScan(req->index->relam,
																  &indexCanOrder);
	if (querySortDirection != sortDirection && !indexSupportsReverseSort)
	{
		return NULL;
	}

	if (!indexCanOrder)
	{
		return NULL;
	}

	return CreateKnownFullScanExpr(queryValue, linitial(args), querySortDirection);
}


/*
 * Planner support handler for the distinct-exists filter
 * (bson_dollar_distinct_exists). It is dispatched from the distinct planner
 * support function and lowers the filter to a "path >= MinKey" comparison for
 * index pushdown, together with matching selectivity and cost estimates.
 * Requests for any other function, or on clusters below the introducing
 * version, are declined by returning NULL so the planner falls back to its
 * defaults.
 */
Pointer
HandleDistinctExistsSupportRequest(Node *supportRequest)
{
	if (!IsClusterVersionAtleast(DocDB_V0, 114, 1))
	{
		return NULL;
	}

	if (IsA(supportRequest, SupportRequestIndexCondition))
	{
		SupportRequestIndexCondition *req =
			(SupportRequestIndexCondition *) supportRequest;
		if (req->funcid != BsonDollarDistinctExistsFunctionOid() ||
			!IsA(req->node, FuncExpr))
		{
			return NULL;
		}

		List *args = ((FuncExpr *) req->node)->args;
		if (list_length(args) != 2)
		{
			return NULL;
		}

		/* A perfect match for the function, so the index condition is not lossy. */
		req->lossy = false;

		Expr *finalNode = ProcessDistinctExistsForIndex(req, args);
		if (finalNode != NULL)
		{
			return (Pointer) list_make1(finalNode);
		}
	}
	else if (IsA(supportRequest, SupportRequestSelectivity))
	{
		SupportRequestSelectivity *req = (SupportRequestSelectivity *) supportRequest;
		if (req->funcid == BsonDollarDistinctExistsFunctionOid() &&
			EnablePlannerCostSelectivity(req->root, req->args) &&
			list_length(req->args) == 2 &&
			IsA(lsecond(req->args), Const) &&
			!((Const *) lsecond(req->args))->constisnull)
		{
			/*
			 * A distinct-exists filter estimates as a $exists on the path,
			 * i.e. a "path >= MinKey" comparison. This mirrors the lowering
			 * done by the index-condition support (CreateExistsTrueOpExpr).
			 */
			const double defaultFuncExprSelectivity = 0.3333333;
			pgbsonelement pathElement;
			PgbsonToSinglePgbsonElement(
				DatumGetPgBson(((Const *) lsecond(req->args))->constvalue),
				&pathElement);

			pgbson_writer minKeyWriter;
			PgbsonWriterInit(&minKeyWriter);
			bson_value_t minKey = { 0 };
			minKey.value_type = BSON_TYPE_MINKEY;
			PgbsonWriterAppendValue(&minKeyWriter, pathElement.path,
									pathElement.pathLength, &minKey);
			Const *minKeyConst = makeConst(
				BsonTypeId(), -1, InvalidOid, -1,
				PointerGetDatum(PgbsonWriterGetPgbson(&minKeyWriter)),
				false, false);

			const MongoIndexOperatorInfo *gteOperator =
				GetMongoIndexOperatorInfoByPostgresFuncId(
					BsonGreaterThanEqualMatchIndexFunctionId());
			List *selectivityArgs = list_make2(linitial(req->args), minKeyConst);

			MemoryContext selectivityContext = AllocSetContextCreate(CurrentMemoryContext,
																	 "Distinct Exists SelectivityContext",
																	 ALLOCSET_DEFAULT_SIZES);
			req->selectivity = GetDollarOperatorSelectivity(
				req->root, GetMongoQueryOperatorOid(gteOperator),
				selectivityArgs, req->inputcollid, req->varRelid,
				defaultFuncExprSelectivity,
				selectivityContext);

			MemoryContextDelete(selectivityContext);
			return (Pointer) req;
		}
	}
	else if (IsA(supportRequest, SupportRequestCost))
	{
		SupportRequestCost *req = (SupportRequestCost *) supportRequest;
		if (req->funcid == BsonDollarDistinctExistsFunctionOid())
		{
			/* A distinct-exists filter is trimmed once pushed to the index, so
			 * model it with a negligible cost like the full scan qpqual. */
			req->per_tuple = 1e-9;
			req->startup = 0;
			return (Pointer) req;
		}
	}

	return NULL;
}


/*
 * Converts a distinct-exists filter (bson_dollar_distinct_exists) into a
 * "path >= MinKey" index condition so an ordered index on the distinct path can
 * be used to skip documents that do not hold the path. The runtime filter
 * carries a { "<path>": true } spec; only the path is used here. Returns NULL
 * when the index column does not serialize opclass options (e.g. a btree id
 * index) or the distinct path is not covered by this index column, in which
 * case the filter is left to run at execution time.
 */
static Expr *
ProcessDistinctExistsForIndex(SupportRequestIndexCondition *req, List *args)
{
	Node *operand = lsecond(args);
	if (!IsA(operand, Const))
	{
		return NULL;
	}

	/* Only ordered index access methods that serialize opclass options (the
	 * indexed path) can satisfy a path >= MinKey condition. A NULL options
	 * value (e.g. a btree object id index) naturally excludes non-matching
	 * index types.
	 */
	bytea *options = req->index->opclassoptions[req->indexcol];
	if (options == NULL)
	{
		return NULL;
	}

	pgbsonelement pathElement;
	PgbsonToSinglePgbsonElement(DatumGetPgBson(((Const *) operand)->constvalue),
								&pathElement);

	/* Validate this index column covers the distinct path by checking a
	 * path >= MinKey qualifier against the serialized options. This reuses the
	 * existing $gte index handling, so no index-side changes are required.
	 */
	pgbson_writer minKeyWriter;
	PgbsonWriterInit(&minKeyWriter);
	bson_value_t minKey = { 0 };
	minKey.value_type = BSON_TYPE_MINKEY;
	PgbsonWriterAppendValue(&minKeyWriter, pathElement.path, pathElement.pathLength,
							&minKey);
	Datum minKeyQueryValue = PointerGetDatum(PgbsonWriterGetPgbson(&minKeyWriter));

	if (!ValidateIndexForQualifierValue(options, minKeyQueryValue,
										BSON_INDEX_STRATEGY_DOLLAR_GREATER_EQUAL))
	{
		return NULL;
	}

	req->lossy = false;
	return (Expr *) CreateExistsTrueOpExpr(linitial(args), pathElement.path,
										   pathElement.pathLength);
}


static Expr *
CreateKnownFullScanExpr(Datum queryValue, Expr *documentExpr, int sortDirection)
{
	/* If the index is valid for the function, convert it to an OpExpr for a
	 * $range full scan.
	 */
	pgbsonelement sourceElement;
	PgbsonToSinglePgbsonElementWithCollation(DatumGetPgBson(queryValue),
											 &sourceElement);

	if (sortDirection == 0)
	{
		sortDirection = BsonValueAsInt32(&sourceElement.bsonValue);
	}

	return (Expr *) CreateFullScanOpExpr(documentExpr, sourceElement.path,
										 sourceElement.pathLength, sortDirection);
}


bool
ExtractExprsForObjectIdFunction(FuncExpr *expr, pgbsonelement *queryElement,
								Var **objectIdVar,
								Var **documentVar, Datum *queryValue,
								bool allowCollation)
{
	if (list_length(expr->args) != 3)
	{
		return false;
	}

	Expr *documentExpr = linitial(expr->args);
	Expr *objectIdExpr = lsecond(expr->args);
	Expr *filterExpr = lthird(expr->args);
	if (IsA(documentExpr, RelabelType))
	{
		documentExpr = ((RelabelType *) documentExpr)->arg;
	}

	if (IsA(objectIdExpr, RelabelType))
	{
		objectIdExpr = ((RelabelType *) objectIdExpr)->arg;
	}

	if (IsA(filterExpr, RelabelType))
	{
		filterExpr = ((RelabelType *) filterExpr)->arg;
	}

	if (!IsA(filterExpr, Const) || !IsA(objectIdExpr, Var) || !IsA(documentExpr, Var))
	{
		return false;
	}

	Const *exprConst = (Const *) filterExpr;
	*objectIdVar = (Var *) objectIdExpr;
	*documentVar = (Var *) documentExpr;
	if (exprConst->constisnull)
	{
		return false;
	}

	pgbson *queryBson = DatumGetPgBson(exprConst->constvalue);

	/*
	 * A worker's collation GUC can differ from the session that serialized this
	 * predicate. Read its metadata unconditionally so collated strings cannot
	 * acquire binary ID bounds, while non-collatable scalar IDs remain indexable.
	 */
	const char *collation = NULL;
	if (!TryGetSinglePgbsonElementFromPgbsonWithCollation(queryBson, queryElement,
														  &collation))
	{
		return false;
	}

	if (!allowCollation && IsCollationValid(collation) &&
		IsBsonTypeCollationAware(queryElement->bsonValue.value_type))
	{
		return false;
	}

	if (queryElement->pathLength != 3 || strncmp(queryElement->path, "_id", 3) != 0)
	{
		return false;
	}

	*queryValue = exprConst->constvalue;
	return true;
}


static List *
HandleRegexBtreeIdPushdown(const bson_value_t *filter, int varno)
{
	/* A regex match on _id: regex bounds as needed */
	const char *regex, *options;
	if (filter->value_type == BSON_TYPE_REGEX)
	{
		regex = filter->value.v_regex.regex;
		options = filter->value.v_regex.options;
	}
	else if (filter->value_type == BSON_TYPE_UTF8)
	{
		regex = filter->value.v_utf8.str;
		options = "";
	}
	else
	{
		return NULL;
	}

	/* Per commands_common.c _id cannot be a $regex type. consequently,
	 * We can simply have the bounds be string values and not worry about equality
	 * on regex.
	 */
	bson_value_t lowerBound = { 0 }, upperBound = { 0 };
	bool lowerBoundInclusive = false, upperBoundInclusive = false;
	GetBoundsForRegex(regex, options, &lowerBound, &lowerBoundInclusive, &upperBound,
					  &upperBoundInclusive);

	Expr *lowerBoundExpr = MakeSimpleIdExpr(&lowerBound, varno,
											lowerBoundInclusive ?
											BsonGreaterThanEqualOperatorId() :
											BsonGreaterThanOperatorId());
	Expr *upperBoundExpr = MakeSimpleIdExpr(&upperBound, varno,
											upperBoundInclusive ?
											BsonLessThanEqualOperatorId() :
											BsonLessThanOperatorId());

	/* Now inject clauses for the regex operator based on the bounds formed */
	return list_make2(lowerBoundExpr, upperBoundExpr);
}


/*
 * Share bound generation between support requests and fast point reads so both
 * retain type-bracketing bounds and mark regex prefix bounds for runtime recheck.
 */
List *
GetBtreeObjectIdBounds(BsonIndexStrategy strategy, const bson_value_t *queryValue,
					   Index varno, bool *lossy)
{
	*lossy = false;
	Expr *firstBound = NULL;
	Expr *secondBound = NULL;
	if (GetBtreeIndexBoundQuals(strategy, queryValue, varno, &firstBound, &secondBound))
	{
		return secondBound != NULL ? list_make2(firstBound, secondBound) :
			   list_make1(firstBound);
	}

	if (strategy == BSON_INDEX_STRATEGY_DOLLAR_REGEX)
	{
		*lossy = true;
		return HandleRegexBtreeIdPushdown(queryValue, varno);
	}

	return NIL;
}


static Expr *
HandleSupportRequestForBtreeObjectIdCondition(SupportRequestIndexCondition *req)
{
	if (!IsClusterVersionAtleast(DocDB_V0, 112, 1))
	{
		return NULL;
	}

	FuncExpr *funcExpr = (FuncExpr *) req->node;

	pgbsonelement queryElement;
	Var *objectIdVar, *documentVar;
	Datum queryValue;
	bool allowCollation = false;
	if (!ExtractExprsForObjectIdFunction(funcExpr, &queryElement, &objectIdVar,
										 &documentVar, &queryValue, allowCollation))
	{
		return NULL;
	}

	const ObjectIdMongoOperatorInfo *objectIdOp =
		GetObjectIdMongoIndexOperatorByPostgresFuncId(req->funcid);
	return (Expr *) GetBtreeObjectIdBounds(objectIdOp->indexOperator.indexStrategy,
										   &queryElement.bsonValue, objectIdVar->varno,
										   &req->lossy);
}


static Expr *
HandleSupportRequestForRegularObjectIdCondition(SupportRequestIndexCondition *req)
{
	if (!IsClusterVersionAtleast(DocDB_V0, 112, 1))
	{
		return NULL;
	}

	bytea *options = req->index->opclassoptions[req->indexcol];
	if (options == NULL)
	{
		return NULL;
	}

	if (!IsA(req->node, FuncExpr))
	{
		return NULL;
	}

	pgbsonelement queryElement;
	Var *objectIdVar, *documentVar;
	Datum queryValue;
	FuncExpr *funcExpr = (FuncExpr *) req->node;
	bool allowCollation = true;
	if (!ExtractExprsForObjectIdFunction(funcExpr,
										 &queryElement, &objectIdVar, &documentVar,
										 &queryValue, allowCollation))
	{
		return NULL;
	}

	/* Check if the index is valid for the function */
	const ObjectIdMongoOperatorInfo *objectIdOp =
		GetObjectIdMongoIndexOperatorByPostgresFuncId(req->funcid);

	if (objectIdOp->indexOperator.indexStrategy == BSON_INDEX_STRATEGY_INVALID)
	{
		return NULL;
	}

	if (!ValidateIndexForQualifierValue(options, queryValue,
										objectIdOp->indexOperator.indexStrategy))
	{
		return NULL;
	}

	Expr *filterConst = lthird(funcExpr->args);
	Expr *finalExpression =
		(Expr *) GetOpExprClauseFromIndexOperator(&objectIdOp->indexOperator,
												  (Expr *) documentVar,
												  (Expr *) filterConst, options);
	return finalExpression;
}


/* Derive the marker's IS NOT NULL condition for the shard-hash B-tree key. */
static Expr *
HandleShardKeyQualSupportRequestForBtreeIndex(SupportRequestIndexCondition *req)
{
	FuncExpr *inputExpr = (FuncExpr *) req->node;
	Expr *arg = list_nth(inputExpr->args, req->indexarg);
	NullTest *nullTest = makeNode(NullTest);
	nullTest->nulltesttype = IS_NOT_NULL;
	nullTest->arg = arg;
	nullTest->argisrow = false;
	return (Expr *) nullTest;
}


/*
 * Derive a fullScan condition only when the index covers every shard-key path
 * and starts with one of them. NULL declines the marker's index condition when
 * that coverage cannot be established; ordinary BSON-path bounds remain usable.
 */
static Expr *
HandleShardKeyQualSupportRequestForCompositeIndex(SupportRequestIndexCondition *req)
{
	FuncExpr *funcExpr = (FuncExpr *) req->node;
	Expr *firstArg = linitial(funcExpr->args);
	Expr *secondArg = lsecond(funcExpr->args);
	if (!IsA(secondArg, Const))
	{
		return NULL;
	}

	Const *secondConst = (Const *) secondArg;
	if (secondConst->constisnull)
	{
		return NULL;
	}

	pgbson *shardKeyBson = DatumGetPgBson(secondConst->constvalue);
	bson_iter_t shardKeyIter;
	PgbsonInitIterator(shardKeyBson, &shardKeyIter);
	bool pathMatchesShardKey = true;
	bool hasKey = false;
	const char *firstPath = NULL;
	while (bson_iter_next(&shardKeyIter))
	{
		/* Process each element in the shard key BSON */
		const char *key = bson_iter_key(&shardKeyIter);

		int8_t sortDirectionIgnore = 0;
		int32_t columnNumber =
			GetCompositeOpClassColumnNumber(key, req->index->opclassoptions[0],
											&sortDirectionIgnore);
		if (columnNumber < 0)
		{
			/* found a path that does not match the shard key */
			pathMatchesShardKey = false;
			break;
		}

		if (columnNumber == 0)
		{
			firstPath = key;
		}

		hasKey = true;
	}

	if (!hasKey || !pathMatchesShardKey || firstPath == NULL)
	{
		return NULL;
	}

	/* We have at least 1 key, and all paths match the shard key */
	int32_t sortDirectionIgnore = 0;
	return (Expr *) CreateFullScanOpExpr(firstArg, firstPath, strlen(firstPath),
										 sortDirectionIgnore);
}


static Expr *
HandleSupportRequestIndexConditionForShardKeyQual(SupportRequestIndexCondition *req)
{
	if (!IsClusterVersionAtleast(DocDB_V1, 4, 0) ||
		req->funcid != ShardKeyQualFunctionOid() ||
		!IsA(req->node, FuncExpr))
	{
		return NULL;
	}

	/*
	 * B-tree quals use shard_key_value = <hash> or IN (<hashes>); composite RUM
	 * quals use shardOriginalPath: <value> or { "$in": [ <values> ] }.
	 * PostgreSQL cannot infer this correlation and may build a redundant
	 * BitmapAnd combining the native shard-hash and original shard-path scans.
	 *
	 * Return IS NOT NULL/fullScan indexquals with the same shard_key_qual
	 * RestrictInfo so bitmap planning recognizes that overlap. Marker emission
	 * requires accepted shard-hash quals for ALL shard-key paths. Composite
	 * support also requires every shard-key path in the index, with a shard-key
	 * path as the leading key; partial shard-key coverage is not supported.
	 * NULL propagates through shard_key_qual_support as no derived indexqual,
	 * not rejection of the index or its ordinary shard-key bounds.
	 */
	if (req->index->relam == BTREE_AM_OID &&
		req->index->nkeycolumns == 2 &&
		req->indexcol == 0 && req->indexarg == 2)
	{
		/* We matched the shard_key_value qual */
		return HandleShardKeyQualSupportRequestForBtreeIndex(req);
	}
	else if (IsCompositeOpFamilyOid(req->index->relam, req->index->opfamily[0]))
	{
		/* We matched the document on a composite index */
		return HandleShardKeyQualSupportRequestForCompositeIndex(req);
	}

	return NULL;
}
