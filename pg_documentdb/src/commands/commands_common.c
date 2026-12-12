/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/commands/commands_common.c
 *
 * Implementation of a set of common methods for commands in general.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"
#include "fmgr.h"
#include "miscadmin.h"

#include "access/xact.h"
#include "catalog/pg_class_d.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "storage/lmgr.h"
#include "utils/snapmgr.h"

#include "io/bson_core.h"
#include "io/bsonvalue_utils.h"
#include "collation/collation.h"
#include "commands/commands_common.h"
#include "commands/parse_error.h"
#include "configs/config_initialization.h"
#include "opclass/bson_text_gin.h"
#include "query/query_operator.h"
#include "utils/error_utils.h"
#include "utils/documentdb_conversion_codes.h"
#include "utils/documentdb_errors.h"
#include "utils/hsearch.h"
#include "aggregation/bson_query.h"
#include "metadata/index.h"
#include "metadata/metadata_cache.h"
#include "planner/documentdb_planner.h"
#include "utils/hashset_utils.h"
#include "utils/timeout.h"
#include "utils/version_utils.h"

extern bool ThrowDeadlockOnCrud;
extern bool EnableBackendStatementTimeout;
extern int MaxCustomCommandTimeout;
extern bool RumFailOnLostPath;
extern bool EnableNullCollectionValidation;
extern bool EnableRequestIndexNameCache;
extern bool EnableCollectionOwnerAclCheck;
extern bool EnableSupportFunctionIdPushdown;

/*
 *  This is a list of command options that are not currently supported.
 *  At runtime, we ignore these optional fields.
 *
 *  Note: Please keep this array sorted.
 */
static const char *const IgnoredCommonSpecFields[] = {
	"$clusterTime",
	"$db",
	"$readPreference",
	"$sort",
	"allowDiskUse",
	"allowPartialResults",
	"apiDeprecationErrors",
	"apiStrict",
	"apiVersion",
	"autocommit",
	"awaitData",
	"batch_size",
	"bypassDocumentValidation", /* insert command */
	"bypassEmptyTsReplacement", /* insert, update, findAndModify and bulkWrite command */
	"collation",
	"collstats",
	"comment", /* insert, createIndex, dropIndex command */
	"commitQuorum", /* createIndex command */
	"db",
	"dbstats",
	"flags",
	"indexDetails",
	"let", /* update, delete command */
	"lsid",
	"maxTimeMS",
	"noCursorTimeout",
	"oplogReplay",
	"options",
	"p5date",
	"pipeline",
	"projection",
	"readConcern", /* findAndModify */
	"readPreference",
	"returnKey",
	"showRecordId",
	"snapshot",
	"startTransaction",
	"stmtId", /* transactions */
	"storageEngine",
	"symbol",
	"tailable",
	"timeseries",
	"txnNumber",
	"validationAction",
	"validationLevel",
	"validator",
	"viewOn",
	"writeConcern"  /* insert, update, delete, createIndex, dropIndex command */
};

static int NumberOfIgnoredFields = sizeof(IgnoredCommonSpecFields) /
								   sizeof(IgnoredCommonSpecFields[0]);

/* Forward declartion */
static int CompareStringsCaseInsensitive(const void *a, const void *b);
static pgbson * RewriteDocumentAddObjectIdCore(const bson_value_t *docValue,
											   bson_value_t *objectIdToWrite);
static HTAB * CreateIndexNameCache(MemoryContext requestContext);

/*
 * Rejects an embedded null in a namespace when validation is enabled.
 * length is the BSON string length in bytes; a null anywhere within those
 * bytes is illegal, including when additional bytes follow it.
 */
void
ValidateNamespaceStringForEmbeddedNull(const char *value, uint32_t length)
{
	if (!EnableNullCollectionValidation || length == 0)
	{
		return;
	}

	if (memchr(value, '\0', length) != NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_INVALIDNAMESPACE),
						errmsg("namespaces cannot have embedded null characters")));
	}
}


void
EnsureCollectionOwner(MongoCollection *collection)
{
	if (!EnableCollectionOwnerAclCheck)
	{
		return;
	}

	if (!OidIsValid(collection->relationId))
	{
		return;
	}

#if PG_VERSION_NUM >= 160000
	bool isOwner = object_ownercheck(RelationRelationId, collection->relationId,
									 GetUserId());
#else
	bool isOwner = pg_class_ownercheck(collection->relationId, GetUserId());
#endif

	if (!isOwner)
	{
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE,
					   collection->name.collectionName);
	}
}


/*
 * Returns the index term sort specification for a regular sort field, or
 * NULL for a metadata sort that must be evaluated at runtime.
 */
pgbson *
GetIndexTermOrderbySpec(pgbson *sortDoc)
{
	pgbsonelement sortElement;
	if (!TryGetSinglePgbsonElementFromPgbson(sortDoc, &sortElement) ||
		TryCheckMetaScoreOrderBy(&sortElement.bsonValue))
	{
		return NULL;
	}

	sortElement.bsonValue.value_type = BSON_TYPE_INT32;
	sortElement.bsonValue.value.v_int32 = 1;
	return PgbsonElementToPgbson(&sortElement);
}


/*
 * Returns the full scan specification matching a collated sort field.
 */
pgbson *
GetFullScanSortSpec(pgbson *sortDoc, const char *collationString)
{
	pgbsonelement sortElement;
	PgbsonToSinglePgbsonElement(sortDoc, &sortElement);

	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	PgbsonWriterAppendValue(&writer, sortElement.path, sortElement.pathLength,
							&sortElement.bsonValue);
	PgbsonWriterAppendUtf8(&writer, "collation", 9, collationString);
	return PgbsonWriterGetPgbson(&writer);
}


/*
 * Builds the cross-shard query used to locate the shard key for a document ID.
 */
void
BuildShardKeyValueForDocumentIdQuery(MongoCollection *collection,
									 const bson_value_t *queryDoc,
									 const bson_value_t *objectId,
									 bool isIdValueCollationAware,
									 bool queryHasNonIdFilters,
									 const bson_value_t *sort,
									 const bson_value_t *variableSpec,
									 const char *collationString,
									 ShardKeyLookupQueryState *state)
{
	StringInfoData selectQuery;
	int argCount = 0;

	initStringInfo(&selectQuery);

	appendStringInfo(&selectQuery,
					 "SELECT shard_key_value FROM %s.documents_" UINT64_FORMAT,
					 ApiDataSchemaName, collection->collectionId);

	pgbson *variableSpecBson = NULL;
	if (queryHasNonIdFilters)
	{
		variableSpecBson = variableSpec != NULL &&
						   variableSpec->value_type == BSON_TYPE_DOCUMENT ?
						   PgbsonInitFromDocumentBsonValue(variableSpec) : NULL;
	}

	bool applyVariableSpec = variableSpecBson != NULL;
	bool applyCollation = IsCollationApplicable(collationString);
	if (applyCollation || applyVariableSpec)
	{
		/* utilize the collation and/or variables in matching the document */
		appendStringInfo(&selectQuery,
						 " WHERE %s.bson_query_match(document, $1::%s.bson, $2::%s.bson, $3::text)",
						 DocumentDBApiInternalSchemaName, CoreSchemaName,
						 CoreSchemaName);

		argCount += 3;
	}
	else
	{
		appendStringInfo(&selectQuery,
						 " WHERE document OPERATOR(%s.@@) $1::%s",
						 ApiCatalogSchemaName, FullBsonTypeName);

		argCount++;
	}

	/* filter directly by _id if _id is not collation-sensitive */
	bool applyCollationToIdValue = applyCollation && isIdValueCollationAware;
	bool useObjectIdSupportFunctions = EnableSupportFunctionIdPushdown &&
									   IsClusterVersionAtleast(DocDB_V0, 112, 1);

	/*
	 * Support calls derive object_id equality from the query predicate. Adding
	 * it here duplicates that bound; retain the explicit predicate and its
	 * parameter only for the legacy path.
	 */
	bool applyObjectIdFilter = !applyCollationToIdValue && !useObjectIdSupportFunctions;
	int idArgIndex = -1;
	if (applyObjectIdFilter)
	{
		idArgIndex = argCount;
		appendStringInfo(&selectQuery,
						 " AND object_id OPERATOR(%s.=) $%d::%s",
						 CoreSchemaName, idArgIndex + 1, FullBsonTypeName);

		argCount++;
	}

	/*
	 * Exact _id values can repeat on different shards, so an explicit sort
	 * must be applied before choosing the shard.
	 */
	List *sortDocuments = sort != NULL ?
						  BsonValueDocumentDecomposeFields(sort) : NIL;
	List *indexTermSortDocuments = NIL;
	List *fullScanSortDocuments = NIL;
	List *sortArgumentDocuments = NIL;
	int fullScanArgBaseIndex = argCount;
	if (sortDocuments != NIL && applyCollation)
	{
		ListCell *sortCell;
		foreach(sortCell, sortDocuments)
		{
			pgbson *sortDocument = lfirst(sortCell);
			pgbson *indexTermSortDocument = GetIndexTermOrderbySpec(sortDocument);
			indexTermSortDocuments = lappend(indexTermSortDocuments,
											 indexTermSortDocument);

			if (indexTermSortDocument == NULL)
			{
				continue;
			}

			appendStringInfo(
				&selectQuery,
				" AND %s.bson_dollar_fullscan(document, $%d::%s.bson)",
				DocumentDBApiInternalSchemaName, argCount + 1, CoreSchemaName);
			fullScanSortDocuments = lappend(fullScanSortDocuments,
											GetFullScanSortSpec(sortDocument,
																collationString));
			argCount++;
		}
	}

	int sortArgBaseIndex = argCount;
	if (sortDocuments != NIL)
	{
		appendStringInfoString(&selectQuery, " ORDER BY");

		ListCell *sortCell;
		int sortIndex = 0;
		foreach(sortCell, sortDocuments)
		{
			pgbson *sortDocument = lfirst(sortCell);
			bool isAscending =
				ValidateOrderbyExpressionAndGetIsAscending(sortDocument);
			int sortArgNumber = sortArgBaseIndex + sortIndex + 1;

			if (!applyCollation)
			{
				appendStringInfo(
					&selectQuery,
					"%s %s.bson_orderby(document, $%d::%s) %s",
					sortIndex > 0 ? "," : "", ApiCatalogSchemaName,
					sortArgNumber, FullBsonTypeName,
					isAscending ? "ASC" : "DESC");
				sortArgumentDocuments = lappend(sortArgumentDocuments, sortDocument);
			}
			else
			{
				pgbson *indexTermSortDocument =
					list_nth(indexTermSortDocuments, sortIndex);

				if (indexTermSortDocument == NULL)
				{
					appendStringInfo(
						&selectQuery,
						"%s %s.bson_orderby(document, $%d::%s, $3::text) USING OPERATOR(%s.%s)",
						sortIndex > 0 ? "," : "", ApiInternalSchemaNameV2,
						sortArgNumber, FullBsonTypeName, ApiInternalSchemaNameV2,
						isAscending ? "<<<" : ">>>");
					sortArgumentDocuments = lappend(sortArgumentDocuments, sortDocument);
				}
				else
				{
					appendStringInfo(
						&selectQuery,
						"%s %s.bson_orderby_index%s(document, $%d::%s, $3::text) %s",
						sortIndex > 0 ? "," : "", ApiInternalSchemaNameV2,
						isAscending ? "" : "_reverse",
						sortArgNumber, FullBsonTypeName,
						isAscending ? "ASC" : "DESC");
					sortArgumentDocuments = lappend(sortArgumentDocuments,
													indexTermSortDocument);
				}
			}

			argCount++;
			sortIndex++;
		}

		appendStringInfoString(&selectQuery, " LIMIT 1");
	}
	else if (sortDocuments == NIL)
	{
		/* fall back to the smallest document ID when no sort is requested */
		appendStringInfoString(&selectQuery, " ORDER BY object_id LIMIT 1");
	}

	Oid *argTypes = palloc0(argCount * sizeof(Oid));
	Datum *argValues = palloc0(argCount * sizeof(Datum));

	char *argNulls = palloc0(argCount * sizeof(char));
	memset(argNulls, ' ', argCount);

	Oid bsonTypeId = BsonTypeId();

	/* set the query spec */
	argTypes[0] = bsonTypeId;
	argValues[0] = PointerGetDatum(PgbsonInitFromDocumentBsonValue(queryDoc));

	if (applyVariableSpec || applyCollation)
	{
		/* set the variableSpec */
		argTypes[1] = bsonTypeId;
		argValues[1] = applyVariableSpec ? PointerGetDatum(variableSpecBson) :
					   PointerGetDatum(PgbsonInitEmpty());

		/* set the collation string */
		argTypes[2] = TEXTOID;
		argValues[2] = applyCollation ? CStringGetTextDatum(collationString) :
					   CStringGetTextDatum("");
	}

	/* set _id filter */
	if (applyObjectIdFilter)
	{
		/* object_id column uses the projected value format */
		pgbson_writer writer;
		PgbsonWriterInit(&writer);
		PgbsonWriterAppendValue(&writer, "", 0, objectId);

		argTypes[idArgIndex] = BYTEAOID;
		argValues[idArgIndex] = PointerGetDatum(CastPgbsonToBytea(PgbsonWriterGetPgbson(
																	  &writer)));
	}

	for (int fullScanIndex = 0;
		 fullScanIndex < list_length(fullScanSortDocuments);
		 fullScanIndex++)
	{
		int argIndex = fullScanArgBaseIndex + fullScanIndex;
		argTypes[argIndex] = BYTEAOID;
		argValues[argIndex] = PointerGetDatum(CastPgbsonToBytea(
												  list_nth(fullScanSortDocuments,
														   fullScanIndex)));
	}

	for (int sortIndex = 0; sortIndex < list_length(sortArgumentDocuments);
		 sortIndex++)
	{
		int argIndex = sortArgBaseIndex + sortIndex;
		if (applyCollation)
		{
			argTypes[argIndex] = bsonTypeId;
			argValues[argIndex] = PointerGetDatum(
				list_nth(sortArgumentDocuments, sortIndex));
		}
		else
		{
			argTypes[argIndex] = BYTEAOID;
			argValues[argIndex] = PointerGetDatum(CastPgbsonToBytea(
													  list_nth(sortArgumentDocuments,
															   sortIndex)));
		}
	}

	state->query = selectQuery;
	state->argCount = argCount;
	state->argTypes = argTypes;
	state->argValues = argValues;
	state->argNulls = argNulls;
}


/*
 * FindShardKeyValueForDocumentId queries the collection for the shard key value that
 * corresponds to document ID and matches the query. If there are multiple
 * matching documents, it applies the requested sort before choosing one, and
 * falls back to the smallest document ID when no sort is requested.
 */
bool
FindShardKeyValueForDocumentId(MongoCollection *collection, const bson_value_t *queryDoc,
							   bson_value_t *objectId, bool isIdValueCollationAware,
							   bool queryHasNonIdFilters, const bson_value_t *sort,
							   int64_t *shardKeyValue,
							   const bson_value_t *variableSpec,
							   const char *collationString)
{
	bool foundDocument = false;

	SPI_connect();

	ShardKeyLookupQueryState state = { 0 };
	BuildShardKeyValueForDocumentIdQuery(collection, queryDoc, objectId,
										 isIdValueCollationAware,
										 queryHasNonIdFilters, sort,
										 variableSpec, collationString,
										 &state);

	bool readOnly = false;
	long maxTupleCount = 0;

	SPI_execute_with_args(state.query.data, state.argCount, state.argTypes,
						  state.argValues, state.argNulls,
						  readOnly, maxTupleCount);

	if (SPI_processed > 0)
	{
		bool isNull = false;
		int columnNumber = 1;

		*shardKeyValue = DatumGetUInt64(SPI_getbinval(SPI_tuptable->vals[0],
													  SPI_tuptable->tupdesc,
													  columnNumber, &isNull));

		foundDocument = true;
	}

	SPI_finish();

	return foundDocument;
}


/*
 * These are common fields that are in command spec documents
 * If the command doesn't handle them, these fields are currently
 * ignored. As the API surface improves, some of these can be made
 * required (e.g. startTransactionId).
 */
bool
IsCommonSpecIgnoredField(const char *fieldName)
{
	const char *const *pItem = bsearch(&fieldName, IgnoredCommonSpecFields,
									   NumberOfIgnoredFields,
									   sizeof(IgnoredCommonSpecFields[0]),
									   CompareStringsCaseInsensitive);
	return (pItem != NULL);
}


/*
 * When a BSON parsing loop encounters a "$db" field, this function extracts
 * the database name and stores it in *databaseNameText if not already set.
 * If already set, validates that the $db value matches the existing database name.
 * The iterator must be positioned at the "$db" field.
 */
void
ValidateOrExtractDatabaseNameTextFromSpec(bson_iter_t *iter, text **databaseNameText)
{
	uint32_t len = 0;
	const char *dbName;

	if (*databaseNameText != NULL)
	{
		/* Validate that $db matches the database name from the function argument */
		if (EnableDbNameValidation)
		{
			EnsureTopLevelFieldType("$db", iter, BSON_TYPE_UTF8);
			dbName = bson_iter_utf8(iter, &len);
			StringView existingDbView = CreateStringViewFromText(*databaseNameText);
			StringView dbView = CreateStringViewFromStringWithLength(dbName, len);
			if (!StringViewEquals(&existingDbView, &dbView))
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
								errmsg(
									"$db in body does not match the database in the request: \"%.*s\" vs \"%.*s\"",
									(int) len, dbName,
									(int) existingDbView.length,
									existingDbView.string)));
			}
		}

		return;
	}

	EnsureTopLevelFieldType("$db", iter, BSON_TYPE_UTF8);
	dbName = bson_iter_utf8(iter, &len);
	*databaseNameText = cstring_to_text_with_len(dbName, len);
}


/*
 * Datum-based wrapper around ValidateOrExtractDatabaseNameTextFromSpec for callers
 * that pass the database name as a Datum (where 0 means unset).
 */
void
ValidateOrExtractDatabaseNameFromSpec(bson_iter_t *iter, Datum *databaseNameDatum)
{
	text *dbText = (*databaseNameDatum != (Datum) 0) ?
				   DatumGetTextP(*databaseNameDatum) : NULL;
	ValidateOrExtractDatabaseNameTextFromSpec(iter, &dbText);
	if (*databaseNameDatum == (Datum) 0 && dbText != NULL)
	{
		*databaseNameDatum = PointerGetDatum(dbText);
	}
}


void
SetExplicitStatementTimeout(int timeoutMilliseconds)
{
	if (!EnableBackendStatementTimeout || timeoutMilliseconds <= 0)
	{
		return;
	}

	if (MaxCustomCommandTimeout > 0)
	{
		timeoutMilliseconds = Min(MaxCustomCommandTimeout, timeoutMilliseconds);
	}

	enable_timeout_after(STATEMENT_TIMEOUT, timeoutMilliseconds);
}


pgbson *
GetObjectIdFilterFromQueryDocumentValue(const bson_value_t *queryDoc,
										bool *queryHasNonIdFilters,
										bool *isIdValueCollationAware)
{
	bson_iter_t queryIterator;
	bson_value_t queryIdValue;
	bool errorOnConflict = false;
	BsonValueInitIterator(queryDoc, &queryIterator);
	if (TraverseQueryDocumentAndGetId(&queryIterator, &queryIdValue, errorOnConflict,
									  queryHasNonIdFilters, isIdValueCollationAware))
	{
		return BsonValueToDocumentPgbson(&queryIdValue);
	}

	return NULL;
}


/*
 * Extracts the object_id if applicable from a query doc and returns a serialized pgbson
 * containing the object_id (top level column) value if one was extracted.
 * Returns NULL otherwise.
 */
pgbson *
GetObjectIdFilterFromQueryDocument(pgbson *queryDoc, bool *queryHasNonIdFilters,
								   bool *isIdValueCollationAware)
{
	bson_value_t queryIdValue = ConvertPgbsonToBsonValue(queryDoc);
	return GetObjectIdFilterFromQueryDocumentValue(&queryIdValue, queryHasNonIdFilters,
												   isIdValueCollationAware);
}


static int
CompareStringsCaseInsensitive(const void *a, const void *b)
{
	return strcasecmp(*(const char *const *) a, *(const char *const *) b);
}


/*
 * CreateIndexNameCache creates a lazily populated cache in a command's stable
 * memory context. This context survives transaction retries within the request
 * and releases the cache when request processing finishes.
 */
static HTAB *
CreateIndexNameCache(MemoryContext requestContext)
{
	MemoryContext priorMemoryContext = MemoryContextSwitchTo(requestContext);
	HTAB *indexNameCache = CreatePgbsonElementHashSet();
	MemoryContextSwitchTo(priorMemoryContext);
	return indexNameCache;
}


/*
 * GetWriteErrorFromErrorData checks if the error is an error we should rethrow
 * and if not, returns a WriteError with the details of the error data.
 */
WriteError *
GetWriteErrorFromErrorData(ErrorData *errorData, int writeErrorIdx,
						   MemoryContext requestContext,
						   HTAB **indexNameCache)
{
	/*
	 * If the write error is because we're in a readonly state, which means we are in recovery mode
	 * when the primary node failover and we are waiting for the standby to be promoted as primary,
	 * we need to rethrow the error so that the gateway actually retries the write after some time,
	 * to see if the standby promotion is finished.
	 */
	if (errorData->sqlerrcode == ERRCODE_READ_ONLY_SQL_TRANSACTION)
	{
		ThrowErrorData(errorData);
	}

	if (errorData->sqlerrcode == ERRCODE_INTERNAL_ERROR && errorData->message != NULL)
	{
		if (RumFailOnLostPath && strcmp(errorData->message, "Lost path") == 0)
		{
			/*
			 * We need to throw this updated error and retry at the gateway
			 */
			errorData->sqlerrcode = ERRCODE_INDEX_LOSTPATH;
			errorData->message =
				"An invalid/lost index path for the write operation was detected."
				" Please retry the operation.";
			ereport(LOG, (errmsg("%s", errorData->message)));
			ThrowErrorData(errorData);
		}
		else if (strcmp(errorData->message, "invalid offset on rumpage") == 0)
		{
			/*
			 * We need to throw this updated error and retry at the gateway
			 */
			errorData->sqlerrcode = ERRCODE_INDEX_LOSTPATH;
			errorData->message =
				"The index page was split while a query was in progress";
			ereport(LOG, (errmsg("%s", errorData->message)));
			ThrowErrorData(errorData);
		}
	}

	if (ThrowDeadlockOnCrud && errorData->sqlerrcode == ERRCODE_T_R_DEADLOCK_DETECTED)
	{
		ThrowErrorData(errorData);
	}

	WriteError *writeError = palloc0(sizeof(WriteError));
	writeError->index = writeErrorIdx;
	if (!TryGetErrorMessageAndCode(errorData, &writeError->code, &writeError->errmsg,
								   requestContext, indexNameCache))
	{
		writeError->code = errorData->sqlerrcode;
		writeError->errmsg = pstrdup(errorData->message);
	}

	return writeError;
}


bool
TryGetWireErrorCode(int errorCode, int *wireErrorCode)
{
	if (!EnableWriteErrorCodeConversion)
	{
		return false;
	}

	switch (errorCode)
	{
		case ERRCODE_EXCLUSION_VIOLATION:
		case ERRCODE_UNIQUE_VIOLATION:
		{
			errorCode = ERRCODE_DOCUMENTDB_DUPLICATEKEY;
			break;
		}

		case ERRCODE_DOCUMENTDB_DUPLICATEKEY:
		case ERRCODE_DOCUMENTDB_NOTWRITABLEPRIMARY:
		{
			break;
		}

		default:
		{
			return false;
		}
	}

	*wireErrorCode = ConvertDocumentDBErrorToWireError(errorCode);
	return true;
}


bool
TryGetErrorMessageAndCode(ErrorData *errorData, int *code, char **errmessage,
						  MemoryContext requestContext,
						  HTAB **indexNameCache)
{
	if (errorData->sqlerrcode == ERRCODE_CHECK_VIOLATION)
	{
		ereport(LOG, (errmsg("Check constraint violation %s", errorData->message)));
		*code = ERRCODE_DOCUMENTDB_DUPLICATEKEY;
		*errmessage =
			"Invalid write detected. Please validate the collection and/or shard key being written to";
		return true;
	}
	else if (errorData->sqlerrcode == ERRCODE_EXCLUSION_VIOLATION ||
			 errorData->sqlerrcode == ERRCODE_UNIQUE_VIOLATION)
	{
		const char *mongoIndexName = NULL;
		if (errorData->constraint_name == NULL)
		{
			/* If the collection is on a remote node, this ends up being null. */
			StringView constraintError = CreateStringViewFromString(
				"conflicting key value violates exclusion constraint \"");
			StringView uniqueIndexError = CreateStringViewFromString(
				"duplicate key value violates unique constraint \"");
			StringView constraintCreateError = CreateStringViewFromString(
				"could not create exclusion constraint \"");
			StringView errorView = CreateStringViewFromString(errorData->message);
			if (StringViewStartsWithStringView(&errorView, &constraintError))
			{
				StringView indexNameView = StringViewSubstring(&errorView,
															   constraintError.length);
				StringView actualNameView = StringViewFindPrefix(&indexNameView, '\"');
				mongoIndexName = GetIndexNameWithCache(
					CreateStringFromStringView(&actualNameView), requestContext,
					indexNameCache);
			}
			else if (StringViewStartsWithStringView(&errorView, &uniqueIndexError))
			{
				StringView indexNameView = StringViewSubstring(&errorView,
															   uniqueIndexError.length);
				StringView actualNameView = StringViewFindPrefix(&indexNameView, '\"');
				mongoIndexName = GetIndexNameWithCache(
					CreateStringFromStringView(&actualNameView), requestContext,
					indexNameCache);
			}
			else if (StringViewStartsWithStringView(&errorView, &constraintCreateError))
			{
				StringView indexNameView = StringViewSubstring(&errorView,
															   constraintCreateError.
															   length);
				StringView actualNameView = StringViewFindPrefix(&indexNameView, '\"');
				mongoIndexName = GetIndexNameWithCache(
					CreateStringFromStringView(&actualNameView), requestContext,
					indexNameCache);
			}
		}
		else
		{
			mongoIndexName = GetIndexNameWithCache(errorData->constraint_name,
												   requestContext, indexNameCache);
		}

		if (mongoIndexName == NULL)
		{
			mongoIndexName = "<unknown>";
		}

		char *errorMessage = psprintf(
			"Duplicate key violation on the requested collection: Index '%s'",
			mongoIndexName);
		*code = ERRCODE_DOCUMENTDB_DUPLICATEKEY;
		*errmessage = errorMessage;
		return true;
	}

	return false;
}


/*
 * GetIndexNameWithCache resolves a physical index name and caches successful
 * secondary-index lookups for the current request. The request context keeps
 * the cache alive across transaction retries and releases it with the command.
 */
const char *
GetIndexNameWithCache(const char *pgIndexName, MemoryContext requestContext,
					  HTAB **indexNameCache)
{
	bool useLibPq = true;
	int prefixLength = strlen(DOCUMENT_DATA_TABLE_INDEX_NAME_FORMAT_PREFIX);
	if (!EnableRequestIndexNameCache || indexNameCache == NULL ||
		strncmp(pgIndexName, DOCUMENT_DATA_TABLE_INDEX_NAME_FORMAT_PREFIX,
				prefixLength) != 0)
	{
		return GetDocumentDBIndexNameFromPostgresIndex(pgIndexName, useLibPq);
	}

	if (*indexNameCache == NULL)
	{
		*indexNameCache = CreateIndexNameCache(requestContext);
	}

	uint32 pgIndexNameLength = strlen(pgIndexName);
	PgbsonElementHashEntry searchEntry = {
		.element = {
			.path = pgIndexName,
			.pathLength = pgIndexNameLength,
		}
	};
	bool found = false;
	PgbsonElementHashEntry *cacheEntry = hash_search(*indexNameCache, &searchEntry,
													 HASH_FIND, &found);
	if (found)
	{
		return cacheEntry->element.bsonValue.value.v_utf8.str;
	}

	const char *indexName = GetDocumentDBIndexNameFromPostgresIndex(pgIndexName,
																	useLibPq);
	if (indexName == NULL)
	{
		return NULL;
	}

	ereport(DEBUG1, (errmsg("Inserting index name into cache: %s", indexName)));
	searchEntry.element.path = MemoryContextStrdup(requestContext, pgIndexName);
	searchEntry.element.bsonValue.value_type = BSON_TYPE_UTF8;
	searchEntry.element.bsonValue.value.v_utf8.str =
		MemoryContextStrdup(requestContext, indexName);
	searchEntry.element.bsonValue.value.v_utf8.len = strlen(indexName);
	cacheEntry = hash_search(*indexNameCache, &searchEntry, HASH_ENTER, &found);
	return cacheEntry->element.bsonValue.value.v_utf8.str;
}


/*
 * Ensures that the _id field in a write document conforms to the protocol requirements
 * Right now this ensures that the _id is not undefined or an array or a regex pattern
 *
 * NOTE: If this contract ever changes to allow regex _id values, the btree and RUM
 * index pushdown logic for $regex on _id must be updated accordingly, since it
 * currently assumes _id values are never regex types when computing index bounds.
 * See HandleRegexBtreeIdPushdown and HandleSupportRequestForRegularObjectIdCondition
 * in index_support.c.
 */
void
ValidateIdField(const bson_value_t *idValue)
{
	if ((idValue->value_type == BSON_TYPE_ARRAY) ||
		(idValue->value_type == BSON_TYPE_UNDEFINED) ||
		(idValue->value_type == BSON_TYPE_REGEX))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE), errmsg(
							"The '_id' field value must not be a type of %s",
							BsonTypeName(idValue->value_type))));
	}

	if (idValue->value_type == BSON_TYPE_DOCUMENT)
	{
		bson_iter_t docIterator;
		BsonValueInitIterator(idValue, &docIterator);
		while (bson_iter_next(&docIterator))
		{
			const char *key = bson_iter_key(&docIterator);
			if (key[0] == '$')
			{
				ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_DOLLARPREFIXEDFIELDNAME),
								errmsg("_id fields may not contain '$'-prefixed fields:"
									   " %s is not valid for storage.", key)));
			}
		}
	}
}


/*
 * RewriteDocumentValueAddObjectId ensures that the document has an _id field
 * and it is the first field in the document.
 *
 * If no _id was generated (Since it was there and the first field),
 * returns the original document as a pgbson.
 */
pgbson *
RewriteDocumentValueAddObjectId(const bson_value_t *value)
{
	bson_value_t *objectIdToWrite = NULL;
	pgbson *result = RewriteDocumentAddObjectIdCore(value, objectIdToWrite);
	if (result == NULL)
	{
		return PgbsonInitFromDocumentBsonValue(value);
	}

	return result;
}


/*
 * RewriteDocumentAddObjectId ensures that the document has an _id field
 * and it is the first field in the document.
 *
 * If no _id was generated (Since it was there and the first field),
 * returns the original document.
 */
pgbson *
RewriteDocumentAddObjectId(pgbson *document)
{
	bson_value_t *objectIdToWrite = NULL;
	bson_value_t value = ConvertPgbsonToBsonValue(document);
	pgbson *result = RewriteDocumentAddObjectIdCore(&value, objectIdToWrite);
	if (result == NULL)
	{
		return document;
	}

	return result;
}


/*
 * This function closely resembles `RewriteDocumentValueAddObjectId`
 * Additionally accepts an object ID as input, allowing it to insert the same object ID into the document if it is absent.
 */
pgbson *
RewriteDocumentWithCustomObjectId(pgbson *document,
								  pgbson *objectIdToWrite)
{
	pgbsonelement objectIdElement;
	TryGetSinglePgbsonElementFromPgbson(objectIdToWrite, &objectIdElement);

	Assert(objectIdElement.bsonValue.value_type == BSON_TYPE_OID);

	bson_value_t value = ConvertPgbsonToBsonValue(document);
	pgbson *result = RewriteDocumentAddObjectIdCore(&value, &objectIdElement.bsonValue);
	if (result == NULL)
	{
		return document;
	}

	return result;
}


/*
 * For write procedures, commits and re-acquires the collection lock.
 */
void
CommitWriteProcedureAndReacquireCollectionLock(MongoCollection *collection,
											   Oid shardTableOid,
											   bool setSnapshot)
{
	ereport(DEBUG1, (errmsg("Commiting intermediate state and "
							"reacquiring collection lock")));

	if (ActiveSnapshotSet())
	{
		PopActiveSnapshot();
	}

	/* Commit the old transaction */
	CommitTransactionCommand();

	/* Initiate a new transaction */
	StartTransactionCommand();

	/* Push the active snapshot if commands need it (Portals do) */
	if (setSnapshot)
	{
		PushActiveSnapshot(GetTransactionSnapshot());
	}

	/* Acquire the collection lock */
	LockRelationOid(collection->relationId, RowExclusiveLock);

	/* If the shard table OID is valid, lock it as well */
	if (shardTableOid != InvalidOid)
	{
		LockRelationOid(shardTableOid, RowExclusiveLock);
	}
}


/*
 * Core logic for RewriteDocumentAddObjectId.
 * Traverses the document pointed by the docValue,
 * if the _id is the first field, then returns NULL.
 * If the _id is found, rewrites it to be the first field.
 * If the _id is not found, and objectIdToWrite is not null, then use objectIdToWrite as the _id field and concatenate the remaining doc.
 * If the _id is not found, and objectIdToWrite is null, then generate one and concatenate the remaining doc.
 */
static pgbson *
RewriteDocumentAddObjectIdCore(const bson_value_t *docValue,
							   bson_value_t *objectIdToWrite)
{
	bson_iter_t it;
	BsonValueInitIterator(docValue, &it);
	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	bool isFirstField = true;
	bool documentHasIdField = false;
	while (bson_iter_next(&it))
	{
		StringView pathView = bson_iter_key_string_view(&it);
		if (StringViewEquals(&pathView, &IdFieldStringView))
		{
			/* Found an _id already */
			if (isFirstField)
			{
				/* If the _id is the first field, we're done */
				ValidateIdField(bson_iter_value(&it));
				return NULL;
			}

			documentHasIdField = true;
			break;
		}

		isFirstField = false;
	}

	if (documentHasIdField)
	{
		/* object_id found. extract. */
		bson_iter_t documentIterator;
		const bson_value_t *value;
		value = bson_iter_value(&it);
		ValidateIdField(value);

		/* copy to the modified document but add in _id first. */
		PgbsonWriterAppendValue(&writer, "_id", 3, value);
		BsonValueInitIterator(docValue, &documentIterator);
		while (bson_iter_next(&documentIterator))
		{
			const char *bsonKey = bson_iter_key(&documentIterator);
			int bsonKeyLen = bson_iter_key_len(&documentIterator);
			if (strcmp(bsonKey, "_id") == 0)
			{
				continue;
			}

			value = bson_iter_value(&documentIterator);
			PgbsonWriterAppendValue(&writer, bsonKey, bsonKeyLen, value);
		}
	}
	else
	{
		bson_value_t objectidValue;
		objectidValue.value_type = BSON_TYPE_OID;
		if (objectIdToWrite)
		{
			/* if objectId is passed by caller then we should write that */
			objectidValue = *objectIdToWrite;
		}
		else
		{
			/* generate new object_id and set objectid. */
			bson_oid_init(&(objectidValue.value.v_oid), NULL);
		}

		/* set the content now and add the object_id. */
		PgbsonWriterAppendValue(&writer, "_id", 3, &objectidValue);
		PgbsonWriterConcatBytes(&writer, docValue->value.v_doc.data,
								docValue->value.v_doc.data_len);
	}

	return PgbsonWriterGetPgbson(&writer);
}
