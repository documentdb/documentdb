/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/query/bson_dollar_selectivity.h
 *
 * Exports for Query Selectivity for DocumentDB boolean index operators/functions.
 *
 *-------------------------------------------------------------------------
 */

#ifndef BSON_DOLLAR_SELECTIVITY_H
#define BSON_DOLLAR_SELECTIVITY_H

#include <postgres.h>
#include <optimizer/optimizer.h>

/* The low selectivity - based on prior guess. */
static const double LowSelectivity = 0.01;

/* Selectivity when most of the table is accessed (Selectivity max is 1) */
static const double HighSelectivity = 0.9;

double GetDollarOperatorSelectivity(PlannerInfo *planner, Oid selectivityOpExpr,
									List *args, Oid collation, int varRelId, double
									defaultExprSelectivity, MemoryContext
									selectivityContext);

double GetObjectIdOperatorSelectivity(PlannerInfo *planner, Oid funcId,
									  Expr *objectIdExpr, Expr *querySpecExpr,
									  int varRelId, Oid collation);

bool EnablePlannerCostSelectivityFromRelOptInfo(PlannerInfo *planner, RelOptInfo *rel);
bool EnablePlannerCostSelectivity(PlannerInfo *planner, List *args);
void RegisterBsonStatisticsHooks(void);
bool IsBtreeBsonSelectivityFromStatsEnabledForRelation(PlannerInfo *planner,
													   RelOptInfo *rel);
bool ShouldEnableOrderByIdOnCostFunction(PlannerInfo *root, RelOptInfo *rel);

void GetCorrelationFromStatistics(PlannerInfo *root, IndexPath *path,
								  double *indexCorrelation);

double GetCustomStatisticsSelectivityForLookup(Oid funcExpr, List *funcArgs,
											   SpecialJoinInfo *sjinfo,
											   PlannerInfo *planner, JoinType joinType,
											   int varRelid, MemoryContext
											   selectivityContext);
#endif
