/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/node_distributed_operations.h
 *
 * The implementation for node level distributed operations.
 *
 *-------------------------------------------------------------------------
 */
#ifndef DOCUMENTDB_NODE_DISTRIBUTED_OPS_H
#define DOCUMENTDB_NODE_DISTRIBUTED_OPS_H

bool IsSingleNodeCluster(void);
pgbson * ExecuteTransactionalCommandOnMetadataCoordinatorCore(Oid nodeFunction,
															  pgbson *argument,
															  bool readOnly);
void ExecuteAdminWriteCommandOnAllNodesCore(Oid nodeFunction, pgbson *argument);
List * ExecutePerNodeCommand(Oid nodeFunction, pgbson *nodeFunctionArg, bool readOnly,
							 const char *distributedTableName,
							 bool backFillCoordinator);

#endif
