/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/commands/drop_collection.c
 *
 * Implementation of view and collection creation functions.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/resowner.h"
#include "utils/uuid.h"
#include "lib/stringinfo.h"
#include "access/xact.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
#include "nodes/makefuncs.h"
#include "catalog/namespace.h"

#include "utils/documentdb_errors.h"
#include "metadata/collection.h"
#include "metadata/writable_contrib_collection.h"
#include "metadata/metadata_cache.h"
#include "metadata/index.h"
#include "utils/query_utils.h"
#include "utils/index_utils.h"
#include "utils/guc_utils.h"
#include "utils/version_utils.h"
#include "commands/commands_common.h"

#include "api_hooks.h"

static char * ConstructDropCommandCstr(char *databaseName, char *collectionName,
									   pgbson *writeConcern, char *uuid, bool
									   trackChanges);

PG_FUNCTION_INFO_V1(command_drop_collection);

/*
 * command_drop_collection implements the logic
 * of dropping a collection from a database with
 * an optional write concern
 */
Datum
command_drop_collection(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
	{
		PG_RETURN_BOOL(false);
	}

	ThrowIfServerOrTransactionReadOnly();
	Datum databaseNameDatum = PG_GETARG_DATUM(0);
	Datum collectionNameDatum = PG_GETARG_DATUM(1);

	char *databaseName = TextDatumGetCString(databaseNameDatum);
	char *collectionName = TextDatumGetCString(collectionNameDatum);


	MongoCollection *collection =
		GetMongoCollectionOrViewByNameDatum(databaseNameDatum,
											collectionNameDatum,
											NoLock);

	if (collection == NULL)
	{
		/* collection doesn't exist */
		PG_RETURN_BOOL(false);
	}

	if (strncmp(collectionName, "system.", 7) == 0 &&
		strcmp(collectionName, "system.dbSentinel") != 0)
	{
		StringView databaseView = CreateStringViewFromString(databaseName);
		StringView collectionView = CreateStringViewFromString(collectionName);
		if (!EnableWritableContribCollections ||
			!IsRegisteredWritableContribCollection(&databaseView, &collectionView))
		{
			/* Unregistered contrib system collections cannot be dropped. */
			PG_RETURN_BOOL(false);
		}
	}

	EnsureCollectionOwner(collection);

	bool trackChanges = PG_GETARG_BOOL(4);

	if (!IsMetadataCoordinator())
	{
		pgbson *writeConcern = PG_ARGISNULL(2) ? NULL : PG_GETARG_PGBSON(2);
		char *uuid = PG_ARGISNULL(3) ? NULL : DatumGetCString(
			DirectFunctionCall1(
				uuid_out, PG_GETARG_DATUM(3)));

		char *dropCommand = ConstructDropCommandCstr(databaseName, collectionName,
													 writeConcern, uuid, trackChanges);
		DistributedRunCommandResult result = RunCommandOnMetadataCoordinator(dropCommand);

		if (!result.success)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INTERNALERROR),
							errmsg(
								"Internal error dropping collection in metadata coordinator"),
							errdetail_log(
								"Internal error dropping collection in metadata coordinator %s",
								text_to_cstring(result.response))));
		}

		PG_RETURN_BOOL(strcasecmp(text_to_cstring(result.response), "t") == 0);
	}

	Datum collectionIdArgValue[1] = { UInt64GetDatum(collection->collectionId) };
	Oid collectionIdArgType[1] = { INT8OID };
	char collectionIdArgNull[1] = { ' ' };

	if (!PG_ARGISNULL(3))
	{
		Datum targetUuid = PG_GETARG_DATUM(3);

		StringInfo findUuidByRelIdQuery = makeStringInfo();
		appendStringInfo(findUuidByRelIdQuery,
						 "SELECT collection_uuid FROM %s.collections "
						 "WHERE collection_id = $1",
						 ApiCatalogSchemaName);

		bool readOnly = true;
		bool isNull = false;

		Datum collectionUuid = ExtensionExecuteQueryWithArgsViaSPI(
			findUuidByRelIdQuery->data,
			1, collectionIdArgType, collectionIdArgValue,
			collectionIdArgNull, readOnly,
			SPI_OK_SELECT,
			&isNull);

		if (isNull || memcmp(DatumGetPointer(collectionUuid), DatumGetPointer(targetUuid),
							 sizeof(pg_uuid_t)) != 0)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_COLLECTIONUUIDMISMATCH),
							errmsg("drop collection %s.%s UUID mismatch", databaseName,
								   collectionName)));
		}
	}

	StringInfo deleteCommand = makeStringInfo();
	bool readOnly;
	bool isNull;

	appendStringInfo(deleteCommand,
					 "DROP TABLE IF EXISTS %s.documents_"
					 INT64_FORMAT,
					 ApiDataSchemaName,
					 collection->collectionId);
	readOnly = false;
	isNull = false;

	ExtensionExecuteQueryViaSPI(deleteCommand->data, readOnly, SPI_OK_UTILITY, &isNull);

	resetStringInfo(deleteCommand);

	/* Check if the retry table exists before dropping it - this prevents unnecessary
	 * "retry table does not exist warning spew"
	 */
	char retryTableName[NAMEDATALEN] = { 0 };
	pg_snprintf(retryTableName, NAMEDATALEN, "retry_" INT64_FORMAT,
				collection->collectionId);
	Oid retryTableOid = get_relname_relid(retryTableName, ApiDataNamespaceOid());
	if (retryTableOid != InvalidOid)
	{
		/*
		 * TODO: We don't clean the retry table records today. with local retry tables
		 * as well we don't attempt to clean these as soon as the collection is dropped
		 * because concurrently there can be retry request still coming for the collection
		 * which will be considered a new write and will create the collection again.
		 * We need to implement TTL for orphaned retried rows for dropped collections.
		 */
		appendStringInfo(deleteCommand,
						 "DROP TABLE IF EXISTS %s.retry_" INT64_FORMAT,
						 ApiDataSchemaName, collection->collectionId);
		readOnly = false;
		isNull = false;

		ExtensionExecuteQueryViaSPI(deleteCommand->data, readOnly, SPI_OK_UTILITY,
									&isNull);
	}

	StringInfo deleteFromCollectionsCommand = makeStringInfo();
	appendStringInfo(deleteFromCollectionsCommand,
					 "DELETE FROM %s.collections WHERE collection_id = $1",
					 ApiCatalogSchemaName);
	isNull = false;

	RunQueryWithCommutativeWrites(deleteFromCollectionsCommand->data, 1,
								  collectionIdArgType, collectionIdArgValue,
								  collectionIdArgNull, SPI_OK_DELETE,
								  &isNull);

	DeleteAllCollectionIndexRecords(collection->collectionId);

	bool tableExists = false;
	const char *tableName = GetIndexQueueTableName();

	bool missingOk = true;
	Oid namespaceOid = get_namespace_oid(ApiCatalogSchemaNameV2, missingOk);
	if (namespaceOid != InvalidOid)
	{
		Oid tableOid = get_relname_relid(tableName, namespaceOid);
		if (tableOid != InvalidOid)
		{
			tableExists = true;
		}
	}

	if (tableExists)
	{
		StringInfo deleteFromIndexQueueCommand = makeStringInfo();
		appendStringInfo(deleteFromIndexQueueCommand,
						 "DELETE FROM %s WHERE collection_id = $1", GetIndexQueueName());
		isNull = false;

		RunQueryWithCommutativeWrites(deleteFromIndexQueueCommand->data, 1,
									  collectionIdArgType, collectionIdArgValue,
									  collectionIdArgNull, SPI_OK_DELETE,
									  &isNull);
	}

	DeleteAllCollectionIndexRecords(collection->collectionId);

	PG_RETURN_BOOL(true);
}


/*
 * Reconstructs the drop command from the parameter values
 */
static char *
ConstructDropCommandCstr(char *databaseName, char *collectionName, pgbson *writeConcern,
						 char *uuid, bool trackChanges)
{
	StringInfo dropCollectionQuery = makeStringInfo();
	appendStringInfo(dropCollectionQuery,
					 "SELECT %s.drop_collection(%s, %s",
					 ApiSchemaName,
					 quote_literal_cstr(databaseName),
					 quote_literal_cstr(collectionName));

	if (writeConcern != NULL)
	{
		appendStringInfo(dropCollectionQuery,
						 ", p_write_concern => %s::%s",
						 quote_literal_cstr(PgbsonToHexadecimalString(writeConcern)),
						 FullBsonTypeName
						 );
	}

	if (uuid != NULL)
	{
		appendStringInfo(dropCollectionQuery,
						 ", p_collection_uuid => %s",
						 quote_literal_cstr(uuid));
	}

	if (trackChanges == false)
	{
		appendStringInfo(dropCollectionQuery, ", p_track_changes => false");
	}

	appendStringInfoChar(dropCollectionQuery, ')');

	return dropCollectionQuery->data;
}
