/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/update/bson_update.h
 *
 * Common declarations of functions for handling bson updates.
 *
 *-------------------------------------------------------------------------
 */

#ifndef BSON_UPDATE_H
#define BSON_UPDATE_H

#include "io/bson_core.h"

typedef enum
{
	UpdateType_ReplaceDocument,
	UpdateType_Operator,
	UpdateType_AggregationPipeline
} UpdateType;

UpdateType DetermineUpdateType(const bson_value_t *updateSpec);
void ValidateUpdateDocument(const bson_value_t *updateSpec, const bson_value_t *querySpec,
							const bson_value_t *arrayFilters, const
							bson_value_t *variableSpec, const char *collationString);
pgbson * BsonUpdateDocument(pgbson *sourceDocument, const bson_value_t *updateSpec,
							const bson_value_t *querySpec, const
							bson_value_t *arrayFilters, const bson_value_t *variableSpec,
							const char *collationString);
pgbson * BsonUpdateDocumentWithSource(pgbson *sourceDocument, const
									  bson_value_t *updateSpec,
									  const bson_value_t *querySpec, const
									  bson_value_t *arrayFilters, const
									  bson_value_t *variableSpec,
									  const char *collationString,
									  ItemPointer ctid, Oid tableOid);

#endif
