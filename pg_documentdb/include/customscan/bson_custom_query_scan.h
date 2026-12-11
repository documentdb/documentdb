/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/customscan/bson_custom_query_scan.h
 *
 *  Implementation of a custom scan plan.
 *
 *-------------------------------------------------------------------------
 */

#ifndef BSON_CUSTOM_QUERY_SCAN_H
#define BSON_CUSTOM_QUERY_SCAN_H

#include <optimizer/plancat.h>
#include <utils/builtins.h>
#include <utils/varlena.h>
#include <opclass/bson_index_support.h>

/*
 * Feature flag gating whether to skip using per-statement text query state that
 * a prior aborted statement may have left published on this backend.
 */
extern bool EnableSkipUseQueryTextData;

void AddExtensionQueryScanForTextQuery(PlannerInfo *root, RelOptInfo *rel,
									   RangeTblEntry *rte,
									   QueryTextIndexData *textIndexOptions);

void AddExtensionQueryScanForVectorQuery(PlannerInfo *root, RelOptInfo *rel,
										 RangeTblEntry *rte,
										 const SearchQueryEvalData *searchQueryData);


void AddExplainCustomScanWrapper(PlannerInfo *root, RelOptInfo *rel,
								 RangeTblEntry *rte, uint64 collectionId);

void AddDistinctCustomScanWrapper(PlannerInfo *root, RelOptInfo *rel, RangeTblEntry *rte);

void AddRumIndexOnlyScanCustomScanWrapper(PlannerInfo *root, RelOptInfo *rel,
										  RangeTblEntry *rte);

void AddReservoirSampleCustomPath(PlannerInfo *root, RelOptInfo *rel,
								  FuncExpr *sampleExpr);

int64 GetMaxReservoirSampleSize(void);

#endif
