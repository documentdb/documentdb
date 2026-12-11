/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/commands/insert.h
 *
 * Functions for inserting documents.
 *
 *-------------------------------------------------------------------------
 */
#ifndef COMMANDS_INSERT_H
#define COMMANDS_INSERT_H

#include <io/bson_core.h>
#include "commands/commands_common.h"
#include <executor/spi.h>

MongoCollection * CreateCollectionForInsert(Datum databaseNameDatum,
											Datum collectionNameDatum);
bool InsertDocument(uint64 collectionId, const char *shardTableName, int64 shardKeyValue,
					pgbson *objectId, pgbson *document);

bool InsertOrReplaceDocument(MongoCollection *collection, const char *shardTableName,
							 int64 shardKeyValue,
							 pgbson *objectId, pgbson *document,
							 const bson_value_t *updateSpecValue);
Datum CompressBsonIfNeeded(Datum inputDatum);
bool IsDocumentCompressionEligible(const char *shardTableName);
int ExecuteSPIPlanWithCompressedDocument(SPIPlanPtr plan, Datum *argValues,
										 Oid *argTypes, int argCount,
										 int documentArgIndex, bool readOnly,
										 long maxTupleCount);
#endif
