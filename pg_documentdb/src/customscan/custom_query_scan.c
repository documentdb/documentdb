/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/customscan/custom_query_scan.c
 *
 * Base Implementation and Definitions for a custom query scan for the extension.
 * This is a scan node that holds query level data needed for its processing
 * (e.g. for text indexes, vector indexes, $let etc. )
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <commands/vacuum.h>
#include <math.h>
#include <fmgr.h>
#include <utils/lsyscache.h>
#include <nodes/extensible.h>
#include <nodes/makefuncs.h>
#include <nodes/nodeFuncs.h>
#include <optimizer/pathnode.h>
#include <optimizer/optimizer.h>
#include <parser/parse_relation.h>
#include <utils/rel.h>
#include <access/detoast.h>
#include <miscadmin.h>
#include <optimizer/paths.h>
#include <access/ginblock.h>

#if PG_VERSION_NUM >= 180000
#include <commands/explain_format.h>
#include <executor/executor.h>
#endif

#include "io/bson_core.h"
#include "customscan/bson_custom_query_scan.h"
#include "customscan/custom_scan_registrations.h"
#include "metadata/metadata_cache.h"
#include "query/query_operator.h"
#include "catalog/pg_am.h"
#include "commands/cursor_common.h"
#include "vector/vector_planner.h"
#include "vector/vector_common.h"
#include "vector/vector_spec.h"
#include "utils/documentdb_errors.h"
#include "utils/feature_counter.h"
#include "customscan/bson_custom_scan_private.h"


/* --------------------------------------------------------- */
/* Data-types */
/* --------------------------------------------------------- */


/*
 * Global that tracks a given query's
 * text index state. This is only Not null
 * during the duration of a query that has a text
 * index.
 */
QueryTextIndexData *QueryTextData = NULL;

/*
 * This is the input state that is per query.
 * Any pertinent information that is associated with
 * this query goes here.
 * Note Any changes to this data structure also need to
 * be replicated in CopyNodeInputQueryState.
 */
typedef struct InputQueryState
{
	/* Must be the first field */
	ExtensibleNode extensible;

	/* Text/Vector index options */
	union
	{
		QueryTextIndexData queryTextData;
		SearchQueryEvalData querySearchData;
	};

	bool hasQueryTextData;
	bool hasVectorSearchData;
} InputQueryState;


/*
 * The custom Scan State for the DocumentDBApiQueryScan.
 */
typedef struct ExtensionQueryScanState
{
	/* must be first field */
	CustomScanState custom_scanstate;

	/* The execution state of the inner path */
	ScanState *innerScanState;

	/* The planning state of the inner path */
	Plan *innerPlan;

	/* The immutable state for this query */
	InputQueryState *inputState;
} ExtensionQueryScanState;

/* Name needed for Postgres to register a custom scan */
#define InputContinuationNodeName "ExtensionQueryScanInput"

/* --------------------------------------------------------- */
/* Forward declaration */
/* --------------------------------------------------------- */
static Plan * ExtensionQueryScanPlanCustomPath(PlannerInfo *root,
											   RelOptInfo *rel,
											   struct CustomPath *best_path,
											   List *tlist,
											   List *clauses,
											   List *custom_plans);
static Node * ExtensionQueryScanCreateCustomScanState(CustomScan *cscan);
static void ExtensionQueryScanBeginCustomScan(CustomScanState *node, EState *estate,
											  int eflags);
static TupleTableSlot * ExtensionQueryScanExecCustomScan(CustomScanState *node);
static void ExtensionQueryScanEndCustomScan(CustomScanState *node);
static void ExtensionQueryScanReScanCustomScan(CustomScanState *node);
static void ExtensionQueryScanExplainCustomScan(CustomScanState *node, List *ancestors,
												ExplainState *es);

static void CopyNodeInputQueryState(ExtensibleNode *target_node, const
									ExtensibleNode *source_node);
static void OutInputQueryScanNode(StringInfo str, const struct ExtensibleNode *raw_node);
static void ReadUnsupportedExtensionQueryScanNode(struct ExtensibleNode *node);
static bool EqualUnsupportedExtensionQueryScanNode(const struct ExtensibleNode *a,
												   const struct ExtensibleNode *b);
static List * AddCustomPathCore(List *pathList, InputQueryState *queryState);
static TupleTableSlot * ExtensionQueryScanNext(CustomScanState *node);
static bool ExtensionQueryScanNextRecheck(ScanState *state, TupleTableSlot *slot);


static List * AddCustomPathForVectorCore(PlannerInfo *info, List *pathList,
										 RelOptInfo *rel,
										 InputQueryState *queryState, bool
										 failIfNotFound);

static VectorSearchFilterMode GetSearchParamFilterMode(pgbson *searchParamBson);
static bool IsBsonSearchParamRestrictInfo(RestrictInfo *rinfo);
static List * FilterOutBsonSearchParamRestrictInfo(List *restrictInfoList);
static List * GetBaseRestrictInfoExcludingSearchParam(RelOptInfo *rel);
static void StripSearchParamFromRestrictInfoSources(RelOptInfo *rel, List *
													survivingPaths);
static double GetVectorPreFilterSelectivity(PlannerInfo *root, RelOptInfo *rel);
static VectorSearchFilterMode ResolveAutoSelectFilterMode(double filterSelectivity);

/* --------------------------------------------------------- */
/* Top level exports */
/* --------------------------------------------------------- */

/* Declaration of extensibility paths for query processing (See extensible.h) */
static const struct CustomPathMethods ExtensionQueryScanPathMethods = {
	.CustomName = "DocumentDBApiQueryScan",
	.PlanCustomPath = ExtensionQueryScanPlanCustomPath,
};

static const struct CustomScanMethods ExtensionQueryScanMethods = {
	.CustomName = "DocumentDBApiQueryScan",
	.CreateCustomScanState = ExtensionQueryScanCreateCustomScanState
};

static const struct CustomExecMethods ExtensionQueryScanExecuteMethods = {
	.CustomName = "DocumentDBApiQueryScan",
	.BeginCustomScan = ExtensionQueryScanBeginCustomScan,
	.ExecCustomScan = ExtensionQueryScanExecCustomScan,
	.EndCustomScan = ExtensionQueryScanEndCustomScan,
	.ReScanCustomScan = ExtensionQueryScanReScanCustomScan,
	.ExplainCustomScan = ExtensionQueryScanExplainCustomScan,
};


static const ExtensibleNodeMethods InputQueryStateMethods =
{
	InputContinuationNodeName,
	sizeof(InputQueryState),
	CopyNodeInputQueryState,
	EqualUnsupportedExtensionQueryScanNode,
	OutInputQueryScanNode,
	ReadUnsupportedExtensionQueryScanNode
};


/*
 * Registers any custom nodes that the extension Scan produces.
 * This is for any items present in the custom_private field.
 */
void
RegisterQueryScanNodes(void)
{
	RegisterExtensibleNodeMethods(&InputQueryStateMethods);
}


/*
 * Clears the backend-global text query state pointer.
 *
 * The pointer is normally set for the duration of a text-index scan and cleared
 * when that scan ends. If a statement aborts mid-execution the scan's EndCustomScan
 * never runs, leaving the pointer referencing the aborted statement's per-query
 * memory (which is then freed). Call this on transaction abort so a later
 * statement that reads text-score metadata does not dereference freed memory.
 *
 * HACK: This is a stopgap. The real fix is to remove the backend-global text
 * query state entirely and thread the text-score metadata through the query
 * plan as explicit arguments (see bson_orderby_meta). Once every text-score
 * read path is migrated off the global, this defensive reset (and the global
 * itself) should be deleted.
 */
void
ResetQueryTextData(void)
{
	QueryTextData = NULL;
}


/*
 * Registers a Custom Path Scan for a Vector search query.
 * TODO: Add any Vector search information here.
 */
void
AddExtensionQueryScanForVectorQuery(PlannerInfo *root, RelOptInfo *rel,
									RangeTblEntry *rte,
									const SearchQueryEvalData *searchQueryData)
{
	InputQueryState *inputState = palloc0(sizeof(InputQueryState));
	inputState->querySearchData = *searchQueryData;
	inputState->hasVectorSearchData = true;

	bool failIfNotFound = true;
	rel->pathlist = AddCustomPathForVectorCore(root, rel->pathlist, rel, inputState,
											   failIfNotFound);

	/*
	 * The CustomQueryScan wrapper cannot run in a parallel worker, so a vector
	 * search query cannot use a parallel plan. Drop any partial paths to prevent
	 * the planner from building a gather/gather-merge over this scan (which would
	 * either be costed with zero workers or fail to deserialize in a worker).
	 */
	rel->partial_pathlist = NIL;
}


/*
 * Registers a Custom Path Scan for a Text search query.
 * This tracks the Query runtime data so that it can be pushed to
 * each worker executing.
 */
void
AddExtensionQueryScanForTextQuery(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte,
								  QueryTextIndexData *queryTextIndexData)
{
	Assert(queryTextIndexData != NULL);
	InputQueryState *inputState = palloc0(sizeof(InputQueryState));
	inputState->queryTextData = *queryTextIndexData;
	inputState->hasQueryTextData = true;
	rel->pathlist = AddCustomPathCore(rel->pathlist, inputState);

	/*
	 * The CustomQueryScan wrapper cannot run in a parallel worker, so a text
	 * search query cannot use a parallel plan. Drop any partial paths to prevent
	 * the planner from building a gather/gather-merge over this scan (which would
	 * either be costed with zero workers or fail to deserialize in a worker).
	 */
	rel->partial_pathlist = NIL;
}


/* --------------------------------------------------------- */
/* Helper methods exports */
/* --------------------------------------------------------- */


/*
 * Helper method that walks all paths in the rel's pathlist
 * and adds a custom path wrapper that contains the queryState.
 */
static List *
AddCustomPathCore(List *pathList, InputQueryState *queryState)
{
	List *customPlanPaths = NIL;
	ListCell *cell;

	foreach(cell, pathList)
	{
		Path *inputPath = lfirst(cell);

		/* wrap the path in a custom path */
		CustomPath *customPath = makeNode(CustomPath);
		customPath->methods = &ExtensionQueryScanPathMethods;

		Path *path = &customPath->path;
		path->pathtype = T_CustomScan;

		/* copy the parameters from the inner path */
		path->parent = inputPath->parent;

		/* we don't support lateral joins here so required outer is 0 */
		path->param_info = NULL;

		/* Copy scalar values in from the inner path */
		path->rows = inputPath->rows;
		path->startup_cost = inputPath->startup_cost;
		path->total_cost = inputPath->total_cost;
#if PG_VERSION_NUM >= 180000
		path->disabled_nodes = inputPath->disabled_nodes;
#endif

		/*
		 * The CustomQueryScan ExtensibleNode cannot be serialized to a parallel
		 * worker (its node read handler is intentionally unimplemented), so this
		 * wrapper can never execute in a parallel plan. Mark it parallel-unsafe
		 * regardless of the inner path.
		 */
		path->parallel_safe = false;

		/* move the 'projection' from the path to the custom path. */
		path->pathtarget = inputPath->pathtarget;
		customPath->custom_paths = list_make1(inputPath);
		customPath->path.pathkeys = inputPath->pathkeys;

#if (PG_VERSION_NUM >= 150000)

		/* necessary to avoid extra Result node in PG15 */
		customPath->flags = CUSTOMPATH_SUPPORT_PROJECTION;
#endif

		/* Save the continuation data into storage */
		queryState->extensible.type = T_ExtensibleNode;
		queryState->extensible.extnodename = InputContinuationNodeName;

		/* Store the input state to be used later.
		 * NOTE: Anything added here must be of type ExtensibleNode and must be registered
		 * with the RegisterNodes method below.
		 */
		customPath->custom_private = list_make1(queryState);
		customPlanPaths = lappend(customPlanPaths, customPath);
	}

	return customPlanPaths;
}


/*
 * Helper method that walks all paths in the rel's pathlist for vector search with pre-filter
 * and checks if the given user specified filter path is matching with any of the index paths.
 */
static List *
AddCustomPathForVectorCore(PlannerInfo *planner, List *pathList, RelOptInfo *rel,
						   InputQueryState *queryState,
						   bool failIfNotFound)
{
	ListCell *cell;

	Path *vectorSearchPath = NULL;
	List *nonVectorPaths = NIL;

	/* Find the vector search path */
	foreach(cell, pathList)
	{
		Path *inputPath = lfirst(cell);

		if (IsA(inputPath, IndexPath))
		{
			IndexPath *indexPath = (IndexPath *) inputPath;

			const VectorIndexDefinition *indexDef = GetVectorIndexDefinitionByIndexAmOid(
				indexPath->indexinfo->relam);
			if (indexDef != NULL)
			{
				/* Choose the first vector search path */
				if (vectorSearchPath == NULL)
				{
					vectorSearchPath = inputPath;
				}
			}
			else
			{
				nonVectorPaths = lappend(nonVectorPaths, inputPath);
			}
		}
		else
		{
			nonVectorPaths = lappend(nonVectorPaths, inputPath);
		}
	}

	if (vectorSearchPath == NULL)
	{
		if (!failIfNotFound)
		{
			return NIL;
		}

		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
						errmsg(
							"Similarity index was not found for a vector similarity search query during planning.")));
	}

	/* Need to figure out default params */
	pgbson *searchBson = NULL;
	if (queryState->querySearchData.SearchParamBson != (Datum) 0)
	{
		searchBson = DatumGetPgBson(queryState->querySearchData.SearchParamBson);
	}

	/*
	 * The resolved filterMode for this query, the 'filterMode' key in the
	 * searchParamBson is set in the parsing stage.
	 * Defaults to Approximate (the legacy, always-force-the-vector-index behavior) whenever the user did not
	 * explicitly request a planning-relevant mode - i.e. searchBson has no
	 * 'filterMode' key.
	 */
	VectorSearchFilterMode filterMode = GetSearchParamFilterMode(searchBson);

	if (filterMode == VectorSearchFilterMode_AutoSelect)
	{
		/*
		 * Compare the filter selectivity directly with the configured threshold.
		 */
		double filterSelectivity = GetVectorPreFilterSelectivity(planner, rel);
		filterMode = ResolveAutoSelectFilterMode(filterSelectivity);
	}

	if (filterMode == VectorSearchFilterMode_Exact)
	{
		/*
		 * Exclude the vector index candidate entirely. The ORDER BY vector
		 * distance expression is still evaluated (via the plain similarity
		 * operator, outside of the vector opclass), so the upper planner
		 * adds an explicit Sort + Limit over whichever remaining candidate
		 * path (a regular filter index scan, or a plain SeqScan) it picks.
		 */
		if (nonVectorPaths == NIL)
		{
			if (!failIfNotFound)
			{
				return NIL;
			}

			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg(
								"filterMode 'exact' requires an alternative index or scan path for the filter, but none was found.")));
		}

		/*
		 * bson_search_param() only exists to carry index search parameters
		 * (e.g. efSearch/nProbes) to the vector custom scan's executor hook
		 * (see ExtensionQueryScanBeginCustomScan), which we're not building
		 * in this mode.
		 * The vector-null-check clause (bson_extract_vector(...) IS NOT NULL) is intentionally left in
		 * place
		 */
		StripSearchParamFromRestrictInfoSources(rel, nonVectorPaths);

		return nonVectorPaths;
	}

	/* For normal vector search, always-force-the-vector-index
	 * Or for filterMode == VectorSearchFilterMode_Approximate
	 * if the search param is not specified, searchBson will be NULL
	 * For filtering vector search, if the search param is not specified, searchBson contains the iterative param
	 * We let index specific handler to decide if the default search param is needed or not
	 */
	IndexPath *indexPath = (IndexPath *) vectorSearchPath;
	pgbson *defaultSearchParam = CalculateSearchParamBsonForIndexPath(indexPath,
																	  searchBson);
	queryState->querySearchData.SearchParamBson = PointerGetDatum(defaultSearchParam);

	/* wrap the path in a custom path */
	CustomPath *customPath = makeNode(CustomPath);
	customPath->methods = &ExtensionQueryScanPathMethods;

	Path *path = &customPath->path;
	path->pathtype = T_CustomScan;

	/* copy the parameters from the inner path */
	path->parent = vectorSearchPath->parent;

	/* we don't support lateral joins here so required outer is 0 */
	path->param_info = NULL;

	/* Copy scalar values in from the inner path */
	path->rows = vectorSearchPath->rows;
	path->startup_cost = vectorSearchPath->startup_cost;
	path->total_cost = vectorSearchPath->total_cost;
#if PG_VERSION_NUM >= 180000
	path->disabled_nodes = vectorSearchPath->disabled_nodes;
#endif

	/*
	 * The CustomQueryScan ExtensibleNode cannot be serialized to a parallel
	 * worker (its node read handler is intentionally unimplemented), so this
	 * wrapper can never execute in a parallel plan. Mark it parallel-unsafe
	 * regardless of the inner path.
	 */
	path->parallel_safe = false;

	/* move the 'projection' from the path to the custom path. */
	path->pathtarget = vectorSearchPath->pathtarget;

	/* custom scan inner paths */
	customPath->custom_paths = list_make1(vectorSearchPath);

	customPath->path.pathkeys = vectorSearchPath->pathkeys;

#if (PG_VERSION_NUM >= 150000)

	/* necessary to avoid extra Result node in PG15 */
	customPath->flags = CUSTOMPATH_SUPPORT_PROJECTION;
#endif

	/* Save the continuation data into storage */
	queryState->extensible.type = T_ExtensibleNode;
	queryState->extensible.extnodename = InputContinuationNodeName;

	/* Store the input state to be used later.
	 * NOTE: Anything added here must be of type ExtensibleNode and must be registered
	 * with the RegisterNodes method below.
	 */
	customPath->custom_private = list_make1(queryState);

	return list_make1(customPath);
}


/*
 * Returns the resolved VectorSearchFilterMode stamped onto the given search
 * param bson (see SetPreFilterSearchParams in bson_aggregation_search.c).
 * Returns VectorSearchFilterMode_Approximate (the legacy, always-force-the-
 * vector-index default) if searchParamBson is NULL, or doesn't carry a
 * recognized 'filterMode' key - the key is stamped whenever the user
 * explicitly requested any mode ('approximate', 'exact', or
 * 'autoSelect'); it is absent only when 'filterMode' was omitted.
 */
static VectorSearchFilterMode
GetSearchParamFilterMode(pgbson *searchParamBson)
{
	if (searchParamBson == NULL)
	{
		return VectorSearchFilterMode_Approximate;
	}

	bson_iter_t iter;
	PgbsonInitIterator(searchParamBson, &iter);
	if (!bson_iter_find(&iter, VECTOR_PARAMETER_NAME_FILTER_MODE) ||
		!BSON_ITER_HOLDS_INT32(&iter))
	{
		return VectorSearchFilterMode_Approximate;
	}

	switch (bson_iter_int32(&iter))
	{
		case VectorSearchFilterMode_Exact:
		{
			return VectorSearchFilterMode_Exact;
		}

		case VectorSearchFilterMode_AutoSelect:
		{
			return VectorSearchFilterMode_AutoSelect;
		}

		case VectorSearchFilterMode_Approximate:
		default:
		{
			return VectorSearchFilterMode_Approximate;
		}
	}
}


/*
 * Returns true if the given RestrictInfo's clause is the synthetic
 * bson_search_param() marker added by the query builder (see
 * AddSearchParamFunctionToQuery in bson_aggregation_search.c). It always
 * evaluates to true at runtime - it exists only to carry index search
 * parameters (e.g. efSearch/nProbes) across the query-build/plan boundary,
 * not to filter anything.
 */
static bool
IsBsonSearchParamRestrictInfo(RestrictInfo *rinfo)
{
	/* bson_search_param() marker */
	if (IsA(rinfo->clause, FuncExpr))
	{
		if (((FuncExpr *) rinfo->clause)->funcid == ApiBsonSearchParamFunctionId())
		{
			return true;
		}
	}

	return false;
}


static bool
IsBsonExtractVectorRestrictInfo(RestrictInfo *rinfo)
{
	/* bson_extract_vector(document, 'path') IS NOT NULL */
	if (IsA(rinfo->clause, NullTest))
	{
		Expr *testFunc = ((NullTest *) rinfo->clause)->arg;
		if (IsA(testFunc, FuncExpr) &&
			((FuncExpr *) testFunc)->funcid == ApiCatalogBsonExtractVectorFunctionId())
		{
			return true;
		}
	}

	return false;
}


/*
 * Returns a copy of the given RestrictInfo list with the synthetic
 * bson_search_param() marker clause (see IsBsonSearchParamRestrictInfo)
 * excluded.
 */
static List *
FilterOutBsonSearchParamRestrictInfo(List *restrictInfoList)
{
	List *filteredQuals = NIL;
	ListCell *cell;
	foreach(cell, restrictInfoList)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		if (!IsBsonSearchParamRestrictInfo(rinfo))
		{
			filteredQuals = lappend(filteredQuals, rinfo);
		}
	}

	return filteredQuals;
}


/*
 * Returns a copy of rel->baserestrictinfo excluding the
 * bson_search_param() marker clause and the bson_extract_vector() NULL-test clause
 */
static List *
GetBaseRestrictInfoExcludingSearchParam(RelOptInfo *rel)
{
	List *restrictInfoList = rel->baserestrictinfo;
	List *filteredQuals = NIL;
	ListCell *cell;
	foreach(cell, restrictInfoList)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, cell);
		if (!IsBsonSearchParamRestrictInfo(rinfo) &&
			!IsBsonExtractVectorRestrictInfo(rinfo))
		{
			filteredQuals = lappend(filteredQuals, rinfo);
		}
	}

	return filteredQuals;
}


/*
 * Strips the synthetic bson_search_param() marker clause (see
 * IsBsonSearchParamRestrictInfo) from both rel->baserestrictinfo and, for
 * every surviving IndexPath, IndexOptInfo->indrestrictinfo.
 *
 * indrestrictinfo is a separate, earlier-computed cache of the relation's
 * restriction clauses (populated once per index at get_relation_info /
 * check_index_predicates time, well before this pathlist hook runs) that
 * create_indexscan_plan() actually consults to derive an IndexScan's
 * residual Filter list - it is not re-derived from rel->baserestrictinfo at
 * plan-creation time. Mutating only rel->baserestrictinfo is therefore not
 * enough to keep bson_search_param() out of the final plan's Filter; both
 * copies need to be kept in sync once the vector custom scan that would
 * have consumed the marker is no longer being built.
 */
static void
StripSearchParamFromRestrictInfoSources(RelOptInfo *rel, List *survivingPaths)
{
	rel->baserestrictinfo = FilterOutBsonSearchParamRestrictInfo(
		rel->baserestrictinfo);

	ListCell *pathCell;
	foreach(pathCell, survivingPaths)
	{
		Path *survivingPath = lfirst(pathCell);
		if (IsA(survivingPath, IndexPath))
		{
			IndexOptInfo *indexInfo = ((IndexPath *) survivingPath)->indexinfo;
			indexInfo->indrestrictinfo = FilterOutBsonSearchParamRestrictInfo(
				indexInfo->indrestrictinfo);
		}
	}
}


/*
 * Computes the selectivity of the relation's filter quals to decide between
 * the vector-index and filter-index paths for filterMode 'autoSelect'.
 * Excludes the synthetic bson_search_param()
 * marker clause, whose generic default selectivity guess would distort the
 * estimate.
 *
 * Without per-collection statistics the estimate falls back to Postgres's
 * default selectivity guesses, so the 'autoSelect' path choice can vary by
 * environment.
 */
static double
GetVectorPreFilterSelectivity(PlannerInfo *root, RelOptInfo *rel)
{
	List *filterQuals = GetBaseRestrictInfoExcludingSearchParam(rel);

	if (filterQuals == NIL)
	{
		return 1.0;
	}

	return clauselist_selectivity(root, filterQuals, 0, JOIN_INNER, NULL);
}


/*
 * Resolves filterMode 'autoSelect' using only the estimated filter selectivity.
 * Equality stays on the exact filter path.
 */
static VectorSearchFilterMode
ResolveAutoSelectFilterMode(double filterSelectivity)
{
	/* Below one estimated histogram bucket, highly selective filters cannot be
	 * reliably distinguished. Allowing a lower GUC to bypass this floor would
	 * route unresolved estimates to the vector path. This is a resolution proxy,
	 * not the actual histogram size or a guarantee for every predicate.
	 */
	double estimatedSelectivityFloor = 1.0 / Max(default_statistics_target, 1);
	double effectiveSelectivityThreshold = Max(estimatedSelectivityFloor,
											   VectorAutoFilterSelectivityThreshold);
	bool useApproximate = filterSelectivity > effectiveSelectivityThreshold;

	/* Log the decision for the autoSelect mode */
	ereport(LOG, (errmsg(
					  "filterMode 'autoSelect' chose %s: filterSelectivity=%g "
					  "filterSelectivityThreshold=%g estimatedSelectivityFloor=%g",
					  useApproximate ? "approximate" : "exact",
					  filterSelectivity, VectorAutoFilterSelectivityThreshold,
					  estimatedSelectivityFloor)));

	if (useApproximate)
	{
		ReportFeatureUsage(FEATURE_STAGE_SEARCH_VECTOR_PRE_FILTER_AUTOSELECT_VECTOR);
		return VectorSearchFilterMode_Approximate;
	}
	else
	{
		ReportFeatureUsage(FEATURE_STAGE_SEARCH_VECTOR_PRE_FILTER_AUTOSELECT_FILTER);
		return VectorSearchFilterMode_Exact;
	}
}


/*
 * Given a scan path for the extension path, generates a
 * Custom Plan for the path. Note that the inner path
 * is already planned since it is listed as an inner_path
 * in the custom path above.
 */
static Plan *
ExtensionQueryScanPlanCustomPath(PlannerInfo *root,
								 RelOptInfo *rel,
								 struct CustomPath *best_path,
								 List *tlist,
								 List *clauses,
								 List *custom_plans)
{
	CustomScan *cscan = makeNode(CustomScan);

	/* Initialize and copy necessary data */
	cscan->methods = &ExtensionQueryScanMethods;

	/* The first item is the continuation - we propagate it forward */
	cscan->custom_private = best_path->custom_private;
	cscan->custom_plans = custom_plans;

	/* Only one plan is allowed here */
	Assert(list_length(custom_plans) == 1);

	/* The main plan comes in first */
	Plan *nestedPlan = linitial(custom_plans);

	/* Push the projection down to the inner plan */
	if (tlist != NIL)
	{
		cscan->scan.plan.targetlist = tlist;
	}
	else
	{
		/* Just project stuff from the inner scan */
		List *outerList = NIL;
		ListCell *cell;
		foreach(cell, nestedPlan->targetlist)
		{
			TargetEntry *entry = lfirst(cell);
			Var *var = makeVarFromTargetEntry(1, entry);
			outerList = lappend(outerList, makeTargetEntry((Expr *) var, entry->resno,
														   entry->resname,
														   entry->resjunk));
		}

		cscan->scan.plan.targetlist = outerList;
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
ExtensionQueryScanCreateCustomScanState(CustomScan *cscan)
{
	ExtensionQueryScanState *queryScanState = (ExtensionQueryScanState *) newNode(
		sizeof(ExtensionQueryScanState), T_CustomScanState);

	CustomScanState *cscanstate = &queryScanState->custom_scanstate;
	cscanstate->methods = &ExtensionQueryScanExecuteMethods;
	cscanstate->custom_ps = NIL;

	/* Here we don't store the custom plan inside the custom_ps of the custom scan state yet
	 * This is done as part of BeginCustomScan */
	Plan *innerPlan = (Plan *) linitial(cscan->custom_plans);
	queryScanState->innerPlan = innerPlan;

	queryScanState->inputState = (InputQueryState *) linitial(cscan->custom_private);
	return (Node *) cscanstate;
}


static void
ExtensionQueryScanBeginCustomScan(CustomScanState *node, EState *estate,
								  int eflags)
{
	/* Initialize the current state of the plan */
	ExtensionQueryScanState *queryScanState = (ExtensionQueryScanState *) node;

	/* Add any custom per query level stuff here (Setting probes, details for $project)
	 * Remember to clean this up in EndCustomScan.
	 */
	if (queryScanState->inputState->hasQueryTextData)
	{
		QueryTextData = &queryScanState->inputState->queryTextData;
	}

	if (queryScanState->inputState->hasVectorSearchData)
	{
		pgbson *searchParamBson = DatumGetPgBson_MAYBE_NULL(
			queryScanState->inputState->querySearchData.SearchParamBson);

		if (searchParamBson != NULL)
		{
			SetSearchParametersToGUC(
				queryScanState->inputState->querySearchData.VectorAccessMethodOid,
				searchParamBson);
		}
	}

	queryScanState->innerScanState = (ScanState *) ExecInitNode(
		queryScanState->innerPlan, estate, eflags);

	/* Store the inner state here so that EXPLAIN works */
	queryScanState->custom_scanstate.custom_ps = list_make1(
		queryScanState->innerScanState);
}


static TupleTableSlot *
ExtensionQueryScanExecCustomScan(CustomScanState *pstate)
{
	ExtensionQueryScanState *node = (ExtensionQueryScanState *) pstate;

	/*
	 * Call ExecScan with the next/recheck methods. This handles
	 * Post-processing for projections, custom filters etc.
	 */
	TupleTableSlot *returnSlot = ExecScan(&node->custom_scanstate.ss,
										  (ExecScanAccessMtd) ExtensionQueryScanNext,
										  (ExecScanRecheckMtd)
										  ExtensionQueryScanNextRecheck);

	return returnSlot;
}


static TupleTableSlot *
ExtensionQueryScanNext(CustomScanState *node)
{
	ExtensionQueryScanState *extensionScanState = (ExtensionQueryScanState *) node;

	/* Fetch a tuple from the underlying scan */
	TupleTableSlot *slot = extensionScanState->innerScanState->ps.ExecProcNode(
		(PlanState *) extensionScanState->innerScanState);

	/* We're done scanning, so return NULL */
	if (TupIsNull(slot))
	{
		return slot;
	}

	/* Copy the slot onto our own query state for projection */
	TupleTableSlot *ourSlot = node->ss.ss_ScanTupleSlot;
	return ExecCopySlot(ourSlot, slot);
}


static bool
ExtensionQueryScanNextRecheck(ScanState *state, TupleTableSlot *slot)
{
	ereport(ERROR, (errmsg("Recheck is unexpected on Custom Scan")));
}


static void
ExtensionQueryScanEndCustomScan(CustomScanState *node)
{
	ExtensionQueryScanState *queryScanState = (ExtensionQueryScanState *) node;

	/* reset any scanstate state here */
	QueryTextData = NULL;
	ExecEndNode((PlanState *) queryScanState->innerScanState);
}


static void
ExtensionQueryScanReScanCustomScan(CustomScanState *node)
{
	ExtensionQueryScanState *queryScanState = (ExtensionQueryScanState *) node;

	/* reset any scanstate state here */
	ExecReScan((PlanState *) queryScanState->innerScanState);
}


static void
ExtensionQueryScanExplainCustomScan(CustomScanState *node, List *ancestors,
									ExplainState *es)
{
	/* Add any scan related information here */
	/* show the ivfflat probes that were used. */
	ExtensionQueryScanState *queryScanState = (ExtensionQueryScanState *) node;
	if (queryScanState->inputState->hasVectorSearchData &&
		(pgbson *) queryScanState->inputState->querySearchData.SearchParamBson != NULL)
	{
		ExplainPropertyText("CosmosSearch Custom Params", PgbsonToLegacyJson(
								(pgbson *) queryScanState->inputState->querySearchData.
								SearchParamBson), es);
	}
}


/*
 * Support for comparing two Scan extensible nodes
 * Currently insupported.
 */
static bool
EqualUnsupportedExtensionQueryScanNode(const struct ExtensibleNode *a,
									   const struct ExtensibleNode *b)
{
	ereport(ERROR, (errmsg("Equal for node type CustomQueryScan not implemented")));
}


/*
 * Support for Copying the InputQueryState node
 */
static void
CopyNodeInputQueryState(struct ExtensibleNode *target_node, const struct
						ExtensibleNode *source_node)
{
	InputQueryState *from = (InputQueryState *) source_node;

	InputQueryState *newNode = (InputQueryState *) target_node;
	newNode->extensible.type = T_ExtensibleNode;
	newNode->extensible.extnodename = InputContinuationNodeName;
	newNode->hasQueryTextData = from->hasQueryTextData;
	newNode->hasVectorSearchData = from->hasVectorSearchData;
	if (from->hasQueryTextData)
	{
		newNode->queryTextData.indexOptions = pg_detoast_datum_copy(
			from->queryTextData.indexOptions);
		newNode->queryTextData.query = PointerGetDatum(DatumGetTSQueryCopy(
														   from->queryTextData.query));
	}

	if (from->hasVectorSearchData)
	{
		newNode->querySearchData.VectorAccessMethodOid =
			from->querySearchData.VectorAccessMethodOid;

		if (from->querySearchData.SearchParamBson != 0)
		{
			newNode->querySearchData.SearchParamBson = PointerGetDatum(
				PG_DETOAST_DATUM_COPY(from->querySearchData.SearchParamBson));
		}
	}
}


/*
 * Support for Outputing the InputContinuation node
 */
static void
OutInputQueryScanNode(StringInfo str, const struct ExtensibleNode *raw_node)
{
	/* TODO: This doesn't seem needed */
}


/*
 * Function for reading DocumentDBApiQueryScan node (unsupported)
 */
static void
ReadUnsupportedExtensionQueryScanNode(struct ExtensibleNode *node)
{
	ereport(ERROR, (errmsg("Read for node type CustomQueryScan not implemented")));
}
