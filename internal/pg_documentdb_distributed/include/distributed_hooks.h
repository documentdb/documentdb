/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/distributed_hooks.h
 *
 * The implementation for shard colocation for DocumentDB with citus.
 *
 *-------------------------------------------------------------------------
 */
#ifndef DOCUMENTDB_DISTRIBUTED_HOOKS_H
#define DOCUMENTDB_DISTRIBUTED_HOOKS_H

void InitializeDocumentDBDistributedHooks(void);
void RegisterDistributedExplainStageHook(void);

#endif
