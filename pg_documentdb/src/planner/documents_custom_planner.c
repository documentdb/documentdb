/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/planner/documents_custom_planner.c
 *
 * Implementation of the cursor based operations.
 *
 *-------------------------------------------------------------------------
 */
#include <postgres.h>
#include <fmgr.h>
#include <miscadmin.h>
#include <funcapi.h>
#include <catalog/pg_type.h>
#include <utils/portal.h>
#include <utils/varlena.h>
#include <utils/rel.h>
#include <nodes/makefuncs.h>
#include <utils/lsyscache.h>
#include <metadata/metadata_cache.h>
#include <commands/portalcmds.h>
#include "metadata/collection.h"
#include "planner/documents_custom_planner.h"
#include "utils/version_utils.h"
#include "opclass/bson_index_support.h"
#include "rbac_hooks.h"

static bool SetPointReadQualsOnIndexScan(IndexScan *indexScan, Expr *queryQuals);
static List * FormatProjections(List *targetEntries);
static Expr * CreateObjectIdIndexQual(Expr *bound);

extern bool EnableSupportFunctionIdPushdown;

/*
 * Does a best effort to create a point read plan on the primary key index.
 * If it's unable to, returns NULL - this will fall back to the default postgres planner.
 */
PlannedStmt *
TryCreatePointReadPlan(Query *query)
{
	if (query->limitOffset != NULL)
	{
		if (IsA(query->limitOffset, Const))
		{
			Const *limitValue = (Const *) query->limitOffset;
			if (!limitValue->constisnull && DatumGetInt64(limitValue->constvalue) != 0)
			{
				/* non-zero offset is not valid for this planner */
				return NULL;
			}
		}
		else
		{
			return NULL;
		}
	}

	if (query->limitCount != NULL)
	{
		if (IsA(query->limitCount, Const))
		{
			Const *limitValue = (Const *) query->limitCount;
			if (!limitValue->constisnull &&
				DatumGetInt64(limitValue->constvalue) < 1)
			{
				/* Limit 0 or less is not valid for this planner */
				return NULL;
			}
		}
		else
		{
			/* Fall back */
			return NULL;
		}
	}

	/* Multi table queries not supported */
	if (list_length(query->rtable) != 1)
	{
		return NULL;
	}

	RangeTblEntry *firstEntry = linitial(query->rtable);

	/* Querying anything but tables not supported */
	if (firstEntry->rtekind != RTE_RELATION)
	{
		return NULL;
	}

	PlannedStmt *stmt = makeNode(PlannedStmt);
	stmt->stmt_len = 0;
	stmt->stmt_location = -1;
	stmt->queryId = query->queryId;
	stmt->commandType = query->commandType;
	stmt->canSetTag = true;

#if PG_VERSION_NUM >= 180000
	Bitmapset *unprunableRelIds = NULL;
	unprunableRelIds = bms_add_member(unprunableRelIds, 1);
	stmt->unprunableRelids = unprunableRelIds;
#endif

	stmt->rtable = query->rtable;
	stmt->jitFlags = 0;

	/* Create an IndexScan plan on the BTree index */
	IndexScan *indexScan = makeNode(IndexScan);
	indexScan->scan.plan.plan_rows = 1;

	/* Use custom values that hint that it's our plan */
	indexScan->scan.plan.startup_cost = 1.23123e5;
	indexScan->scan.plan.total_cost = 1.23123e6;
	indexScan->scan.plan.lefttree = NULL;
	indexScan->scan.plan.righttree = NULL;
	indexScan->scan.scanrelid = 1;

	/* We don't need order by since it's a point read */
	indexScan->indexorderby = NIL;
	indexScan->indexorderbyorig = NIL;
	indexScan->indexorderbyops = NIL;
	indexScan->indexorderdir = ForwardScanDirection;

	/* Do not add returns before the RelationClose */
	Relation relation = RelationIdGetRelation(firstEntry->relid);
	indexScan->indexid = relation->rd_pkindex;
	if (indexScan->indexid == InvalidOid)
	{
		/* Load the index */
#if PG_VERSION_NUM >= 180000
		bool deferrableOk = false;
		indexScan->indexid = RelationGetPrimaryKeyIndex(relation, deferrableOk);
#else
		indexScan->indexid = RelationGetPrimaryKeyIndex(relation);
#endif
	}

	RelationClose(relation);

	if (indexScan->indexid == InvalidOid)
	{
		/* We can't detect a PK index - fall back */
		return NULL;
	}

	if (!SetPointReadQualsOnIndexScan(indexScan, (Expr *) query->jointree->quals))
	{
		return NULL;
	}

	/* Finally, filter and set the projections if successful */
	indexScan->scan.plan.targetlist = FormatProjections(query->targetList);
	stmt->planTree = (Plan *) indexScan;

#if (PG_VERSION_NUM >= 160000)

	/* Add the permsInfo on the planned statement */
	stmt->permInfos = query->rteperminfos;
#endif

	/*
	 * This plan is returned without running the rest of the planner, so the
	 * permission record it carries has not been evaluated.
	 */
	ApplyCollectionAccessIdentityToPlan(firstEntry, stmt);

	return stmt;
}


/*
 * Removes unnecessary projections as per the point read plan.
 */
static List *
FormatProjections(List *targetEntries)
{
	if (list_length(targetEntries) == 1)
	{
		return targetEntries;
	}

	ListCell *cell;
	foreach(cell, targetEntries)
	{
		TargetEntry *currEntry = lfirst(cell);
		if (currEntry->resjunk)
		{
			/* unused - remove */
			targetEntries = foreach_delete_current(targetEntries, cell);
		}
	}

	return targetEntries;
}


/*
 * An ID equality selects the point-read key, but it does not replace other ID
 * predicates. Retain their bounds in the index scan and keep lossy predicates
 * as runtime filters instead of discarding bounds or skipping regex rechecks.
 */
static bool
TraverseQualsAndExtract(List *quals, List **queryRuntimeClauses,
						Expr **objectIdExp, Expr **objectIdOrigExp,
						Expr **shardKeyExp, Expr **shardKeyOrigExp,
						List **additionalIndexQuals, List **additionalIndexQualsOrig)
{
	ListCell *cell;
	foreach(cell, quals)
	{
		Expr *expr = (Expr *) lfirst(cell);
		switch (expr->type)
		{
			case T_OpExpr:
			{
				OpExpr *opExpr = (OpExpr *) expr;

				if (opExpr->opfuncid == 0)
				{
					/* Set the opFuncId for runtime execution */
					opExpr->opfuncid = get_opcode(opExpr->opno);
				}
				if (list_length(opExpr->args) != 2)
				{
					/* Unable to push data into the specified index */
					*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
					continue;
				}

				Expr *firstArg = linitial(opExpr->args);
				if (!IsA(firstArg, Var))
				{
					*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
					continue;
				}

				Var *firstVar = (Var *) firstArg;
				if (firstVar->varattno == DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER &&
					opExpr->opno == BsonEqualOperatorId())
				{
					if (*objectIdExp != NULL)
					{
						return false;
					}

					OpExpr *newOpExpr = copyObject(opExpr);
					Var *indexVar = makeVar(INDEX_VAR, 2, BsonTypeId(), -1,
											InvalidOid, 0);
					newOpExpr->args = list_make2(indexVar, lsecond(opExpr->args));
					*objectIdExp = (Expr *) newOpExpr;
					*objectIdOrigExp = (Expr *) opExpr;
				}
				else if (firstVar->varattno ==
						 DOCUMENT_DATA_TABLE_SHARD_KEY_VALUE_VAR_ATTR_NUMBER &&
						 opExpr->opno == BigintEqualOperatorId())
				{
					if (*shardKeyExp != NULL)
					{
						return false;
					}

					OpExpr *newOpExpr = copyObject(opExpr);
					Var *indexVar = makeVar(INDEX_VAR, 1, BsonTypeId(), -1,
											InvalidOid, 0);
					newOpExpr->args = list_make2(indexVar, lsecond(opExpr->args));
					*shardKeyExp = (Expr *) newOpExpr;
					*shardKeyOrigExp = (Expr *) opExpr;
				}
				else
				{
					if (opExpr->opfuncid == BsonEqualMatchRuntimeFunctionId())
					{
						Expr *secondArg = lsecond(opExpr->args);
						pgbsonelement secondElement;
						if (IsA(secondArg, Const) &&
							TryGetSinglePgbsonElementFromPgbson(DatumGetPgBsonPacked(
																	((Const *)
																	 secondArg)->
																	constvalue),
																&secondElement) &&
							strcmp(secondElement.path, "_id") == 0)
						{
							/* Skip the _id runtime filter: We know we will have
							 * an _id filter by ensuring it below.
							 */
							continue;
						}
					}
					else if (opExpr->opfuncid == BsonTextFunctionId())
					{
						/* Text search does not qualify here */
						return false;
					}

					*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
				}

				continue;
			}

			case T_FuncExpr:
			{
				FuncExpr *funcExpr = (FuncExpr *) expr;
				if (funcExpr->funcid == BsonTextFunctionId())
				{
					/* Text search does not qualify here */
					return false;
				}
				else if (funcExpr->funcid == BsonIndexHintFunctionOid())
				{
					return false;
				}
				else if (funcExpr->funcid == BsonFullScanFunctionOid() ||
						 funcExpr->funcid == BsonIndexOptScanFunctionOid() ||
						 (IsClusterVersionAtleast(DocDB_V1, 4, 0) &&
						  funcExpr->funcid == ShardKeyQualFunctionOid()))
				{
					/*
					 * Point reads bypass ordinary path rewriting, so strip
					 * planner-only markers here as well.
					 */
					continue;
				}
				else if (IsClusterVersionAtleast(DocDB_V0, 112, 1))
				{
					if (funcExpr->funcid == ApiCursorTrackerFunctionId())
					{
						/* Strip the continuation function */
						continue;
					}

					if (EnableSupportFunctionIdPushdown &&
						list_length(funcExpr->args) == 3)
					{
						const ObjectIdMongoOperatorInfo *objectIdOp =
							GetObjectIdMongoIndexOperatorByPostgresFuncId(
								funcExpr->funcid);
						if (objectIdOp->queryOperator.operatorType ==
							QUERY_OPERATOR_UNKNOWN)
						{
							*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
							continue;
						}

						pgbsonelement queryElement;
						Var *objectIdVar, *documentVar;
						Datum queryValue;
						bool allowCollation = false;
						if (ExtractExprsForObjectIdFunction(funcExpr, &queryElement,
															&objectIdVar,
															&documentVar, &queryValue,
															allowCollation) &&
							objectIdVar->varno == 1 && objectIdVar->varlevelsup == 0 &&
							objectIdVar->varattno ==
							DOCUMENT_DATA_TABLE_OBJECT_ID_VAR_ATTR_NUMBER &&
							documentVar->varno == 1 && documentVar->varlevelsup == 0 &&
							documentVar->varattno ==
							DOCUMENT_DATA_TABLE_DOCUMENT_VAR_ATTR_NUMBER)
						{
							BsonIndexStrategy strategy =
								objectIdOp->indexOperator.indexStrategy;
							bool lossy;
							List *bounds = GetBtreeObjectIdBounds(strategy,
																  &queryElement.bsonValue,
																  objectIdVar->varno,
																  &lossy);
							if (bounds != NIL)
							{
								if (strategy == BSON_INDEX_STRATEGY_DOLLAR_EQUAL)
								{
									if (*objectIdExp != NULL)
									{
										return false;
									}

									*objectIdOrigExp = linitial(bounds);
									*objectIdExp = CreateObjectIdIndexQual(
										*objectIdOrigExp);
								}
								else
								{
									ListCell *boundCell;
									foreach(boundCell, bounds)
									{
										Expr *bound = lfirst(boundCell);
										*additionalIndexQuals =
											lappend(*additionalIndexQuals,
													CreateObjectIdIndexQual(bound));
									}

									*additionalIndexQualsOrig =
										list_concat(*additionalIndexQualsOrig, bounds);
								}

								if (!lossy)
								{
									continue;
								}
							}
						}
					}
				}

				*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
				continue;
			}

			case T_BoolExpr:
			{
				BoolExpr *boolExpr = (BoolExpr *) expr;
				if (boolExpr->boolop == AND_EXPR)
				{
					if (!TraverseQualsAndExtract(boolExpr->args, queryRuntimeClauses,
												 objectIdExp, objectIdOrigExp,
												 shardKeyExp, shardKeyOrigExp,
												 additionalIndexQuals,
												 additionalIndexQualsOrig))
					{
						return false;
					}
				}
				else
				{
					*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
				}

				continue;
			}

			default:
			{
				*queryRuntimeClauses = lappend(*queryRuntimeClauses, expr);
				continue;
			}
		}
	}

	return true;
}


/*
 * Copy the expression node before replacing its table Var with an index-column
 * Var; indexqualorig must keep the table reference for EXPLAIN. Share the
 * immutable bound value instead of copying its BSON or array payload.
 */
static Expr *
CreateObjectIdIndexQual(Expr *bound)
{
	Var *indexVar = makeVar(INDEX_VAR, 2, BsonTypeId(), -1, InvalidOid, 0);
	if (IsA(bound, OpExpr))
	{
		OpExpr *original = (OpExpr *) bound;
		original->opfuncid = get_opcode(original->opno);
		OpExpr *indexQual = makeNode(OpExpr);
		*indexQual = *original;
		indexQual->args = list_make2(indexVar, lsecond(original->args));
		return (Expr *) indexQual;
	}

	Assert(IsA(bound, ScalarArrayOpExpr));
	ScalarArrayOpExpr *original = (ScalarArrayOpExpr *) bound;
	ScalarArrayOpExpr *indexQual = makeNode(ScalarArrayOpExpr);
	*indexQual = *original;
	indexQual->args = list_make2(indexVar, lsecond(original->args));
	return (Expr *) indexQual;
}


/*
 * Scan quals and ensure that there's a point read in there.
 * returns false if it couldn't form a point read plan.
 */
static bool
SetPointReadQualsOnIndexScan(IndexScan *indexScan, Expr *queryQuals)
{
	List *runtimeClauses = NIL;
	List *additionalIndexQuals = NIL;
	List *additionalIndexQualsOrig = NIL;
	List *quals = make_ands_implicit(queryQuals);

	Expr *objectIdExpr = NULL;
	Expr *objectIdOriginalExpr = NULL;
	Expr *shardKeyExpr = NULL;
	Expr *shardKeyOriginalExpr = NULL;

	if (!TraverseQualsAndExtract(quals, &runtimeClauses, &objectIdExpr,
								 &objectIdOriginalExpr, &shardKeyExpr,
								 &shardKeyOriginalExpr, &additionalIndexQuals,
								 &additionalIndexQualsOrig))
	{
		return false;
	}

	/* Not a point read */
	if (objectIdExpr == NULL || shardKeyExpr == NULL)
	{
		return false;
	}

	indexScan->scan.plan.qual = runtimeClauses;
	indexScan->indexqual = list_concat(list_make2(shardKeyExpr, objectIdExpr),
									   additionalIndexQuals);
	indexScan->indexqualorig = list_concat(
		list_make2(shardKeyOriginalExpr, objectIdOriginalExpr), additionalIndexQualsOrig);
	return true;
}
