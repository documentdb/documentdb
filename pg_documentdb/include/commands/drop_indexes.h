
/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/commands/drop_indexes.h
 *
 * Internal implementation of ApiSchema.drop_indexes.
 *
 *-------------------------------------------------------------------------
 */
#ifndef DROP_INDEXES_H
#define DROP_INDEXES_H

#include "metadata/index.h"

void DropPostgresIndex(uint64 collectionId, int indexId, bool unique,
					   bool concurrently, bool forceReadWrite, bool missingOk);
void DropPostgresIndexWithSuffix(uint64 collectionId,
								 IndexDetails *index,
								 bool concurrently,
								 bool missingOk,
								 const char *suffix);

#endif
