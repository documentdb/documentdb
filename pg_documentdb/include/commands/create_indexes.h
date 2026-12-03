/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * include/commands/create_indexes.h
 *
 * Internal implementation of ApiSchema.create_indexes.
 *
 *-------------------------------------------------------------------------
 */
#ifndef CREATE_INDEXES_H
#define CREATE_INDEXES_H

#include <postgres.h>
#include <tcop/dest.h>
#include <tcop/utility.h>

#include "metadata/index.h"
#include "io/bson_core.h"
#include "operators/bson_expression.h"
#include "vector/vector_spec.h"
#include "index_am/index_am_exports.h"


#define MAX_INDEX_OPTIONS_LENGTH 1500

/*
 * Used with the ERRCODE_DOCUMENTDB_INDEXBUILDABORTED error code.
 */
#define COLLIDX_CONCURRENTLY_DROPPED_RECREATED_ERRMSG \
	"Index build failed :: caused by :: index or " \
	"collection dropped/re-created concurrently"

extern int32 MaxIndexesPerCollection;


typedef struct IndexDefKeyPath
{
	/* The path constructed for the index (See IndexDefKey) */
	const char *path;

	/* The index kind for this path */
	MongoIndexKind indexKind;

	/* Whether or not this specific key is a wildcard index */
	bool isWildcard;

	/* The sort direction: 1 for asc, -1 for desc. */
	int sortDirection;
} IndexDefKeyPath;


typedef struct IndexDefKey
{
	/* whether or not it's the _id style index */
	bool isIdIndex;

	/* Whether or not the index path has a wildcard */
	bool isWildcard;

	/* Whether or not the index path has a hashed index */
	bool hasHashedIndexes;

	/* Whether or not the index path has a cosmosdb index */
	bool hasCosmosIndexes;

	/* Whether or not the index path has a text index */
	bool hasTextIndexes;

	/* List of text index paths (each entry will be a TextIndexWeights) */
	List *textPathList;

	/* Whether or not the index path has a 2d index */
	bool has2dIndex;

	/* Whether or not the index path has 2dsphere index */
	bool has2dsphereIndex;

	/* Whether or not index path has descending indexes */
	bool hasDescendingIndex;

	/* Whether or not the key def can support the composite term. */
	bool canSupportCompositeTerm;

	/*
	 * List of IndexDefKeyPath where each path represents a particular
	 * field/path being indexed if it's not a wildcard index. For example,
	 * {"key" : { "a.b": 1, "c.d": 1 } } would yield keyPathList to be
	 * ["a.b", "c.d"].
	 *
	 * That means, those paths wouldn't contain WILDCARD_INDEX_SUFFIX even
	 * when it is a wildcard index. Evenmore, keyPathList would be an empty
	 * list if wildcard index is on whole document, i.e., doesn't have a
	 * prefixing path. If it's a wildcard index with a prefixing path, then
	 * keyPathList would contain a single element since compound wildcard indexes are not allowed.
	 */
	List *keyPathList;

	MongoIndexKind wildcardIndexKind;
} IndexDefKey;

typedef struct AmIndexCreationOptions AmIndexCreationOptions;
typedef struct IndexOptionExtension IndexOptionExtension;

/*
 * An extension-registered option captured from an index specification.
 * Built-in options have their own fields in IndexDef; this one is kept as a
 * BSON element because core does not know its type.
 */
typedef struct IndexDefExtensionOption
{
	/* The extension that registered the option */
	const IndexOptionExtension *extension;

	/* The option's registered name and a copy of its value from the specification */
	pgbsonelement element;
} IndexDefExtensionOption;

typedef struct IndexDef
{
	/* represents value of "indexName" field */
	char *name;

	/** options **/

	/* represents value of "v" field */
	int version;

	/*
	 * Requested textIndexVersion for text indexes.
	 */
	int textIndexVersion;

	/* Indicates the version of the sphere index */
	int sphereIndexVersion;

	/* represents value of "key" field */
	IndexDefKey *key;

	/* represents value of "unique" field */
	BoolIndexOption unique;

	/* represents value of "wildcardProjection" field */
	const BsonIntermediatePathNode *wildcardProjectionTree;

	/* represents value of "partialFilterExpression" field */
	Expr *partialFilterExpr;

	/* represents value of "sparse" field */
	BoolIndexOption sparse;

	/* document expiry field for TTL index. Null is unspecified.*/
	int *expireAfterSeconds;

	/** bson objects to be stored in metadata **/

	/* raw document hold by "key" field */
	pgbson *keyDocument;

	/* raw document hold by "partialFilterExpression" field */
	pgbson *partialFilterExprDocument;

	/*
	 * Normalized document hold by "wildcardProjection" field.
	 *
	 * e.g.: if "wildcardProjection" document given in index spec is
	 * "{"a.b": 0.4, "b": 5, "a": {"x": 1}, "b": 1}",
	 * then (normalized) wildcardProjDocument would be equal to:
	 * "{"a": {"b": true, "x": true}, "b": true, "_id": false}".
	 *
	 * That means;
	 * - every key is a single-field path
	 * - redundant path specifications are ignored
	 * - inclusion of the paths are specified by booleans
	 * - inclusion of "_id" field is always provided (false by default)
	 */
	pgbson *wildcardProjectionDocument;

	/*
	 * Search options pertinent to Cosmos Search index.
	 */
	CosmosSearchOptions *cosmosSearchOptions;

	/* The default language for text indexes */
	char *defaultLanguage;

	/* The term in the document for specifying language overrides */
	char *languageOverride;

	/* Optional weights document */
	pgbson *weightsDocument;

	/* Optional bounds for 2d index, NULLs are unspecified */
	double *maxBound;
	double *minBound;
	int32_t bits;

	/* Ignorable properties for 2dsphere index */
	int32_t *finestIndexedLevel;
	int32_t *coarsestIndexedLevel;

	/* Feature flag to enable large index term. */
	BoolIndexOption enableLargeIndexKeys;

	/* Feature flag to enable the composite term index */
	CustomIndexOption enableCompositeTerm;

	/* Flag to indicate we should create the index as unique without the unique constraint being added to the table. Then we can transform it to unique iff an equivalent unique index exists. */
	BoolIndexOption buildAsUnique;

	/* Feature flag to enable the composite term index */
	BoolIndexOption enableReducedWildcardTerms;

	/* Index options parsed by the index access method */
	AmIndexCreationOptions *amIndexOptions;

	/* The index access method delegating the parsing and generating command */
	const BsonIndexAmEntry *indexDelegateAM;

	/*
	 * Whether or not this index should be created as a blocking
	 * index create. Default is off (concurrent).
	 */
	bool blocking;

	/* Collation spec to be persisted in the collection metadata */
	bson_value_t *collationSpec;

	/* Collation string from the parsed collation spec */
	const char *collationString;

	/*
	 * The extension-registered option of the index specification, for example
	 * "myOption": true, with the extension that registered it. An index can
	 * use at most one. NULL if the specification has none. The parser also
	 * sets it to NULL after validation if the value equals the extension's
	 * default value.
	 */
	IndexDefExtensionOption *extensionOption;
} IndexDef;

/*
 * For Index creation request in background
 */
typedef struct
{
	List *indexIds;
	char cmdType;
} SubmittedIndexRequests;

/*
 * Contains the data used when building the bson object that needs to be
 * sent to the client after a createIndexes() command.
 */
typedef struct
{
	bool ok;
	bool createdCollectionAutomatically;
	int numIndexesBefore;
	int numIndexesAfter;
	char *note;

	/* error reporting; valid only when "ok" is false */
	char *errmsg;
	int errcode;

	/* For Index creation in background */
	SubmittedIndexRequests *request;
} CreateIndexesResult;

typedef enum CreateIndexesPrivilegeMode
{
	CreateIndexesPrivilegeMode_Background = 1,
	CreateIndexesPrivilegeMode_NonConcurrent = 2,
} CreateIndexesPrivilegeMode;


/* Represents whole "arg" document passed to dbcommand/createIndexes */
typedef struct
{
	/* represents value of "createIndexes" field */
	char *collectionName;

	/*
	 * Represents value of "indexes" field.
	 * Contains IndexDef objects for each document in "indexes" array.
	 */
	bson_value_t indexesValue;

	/* For unknown index options, ignore or throw error */
	bool ignoreUnknownIndexOptions;

	/* CreateIndex using CREATE INDEX (NON-CONCURRENTLY) blocking the write operations*/
	bool blocking;

	/* Flag to indicate whether to skip waiting for the index to be built */
	bool skipWaitForIndex;

	/* TODO: other things such as commitQuorum, comment ... */
} CreateIndexesArg;

bool IsBuiltinIndexOptionName(const char *optionName);

bool IsCallCreateIndexesStmt(const Node *node);
bool IsCallReIndexStmt(const Node *node);
CreateIndexesArg ParseCreateIndexesArg(Datum *dbNameDatum, pgbson *arg);
List * GetIndexesDefList(const bson_value_t *indexesValue, bool ignoreUnknownIndexOptions,
						 bool buildAsUniqueForPrepareUnique, const
						 bson_value_t *collationSpec);
CreateIndexesResult create_indexes_non_concurrently(Datum dbNameDatum,
													CreateIndexesArg createIndexesArg,
													bool skipCheckCollectionCreate,
													bool uniqueIndexOnly,
													bool buildAsUniqueForPrepareUnique,
													List *optionalIndexDefList);
CreateIndexesResult create_indexes_concurrently(Datum dbNameDatum,
												CreateIndexesArg createIndexesArg,
												bool uniqueIndexOnly, bool
												buildAsUniqueForPrepareUnique);
void command_create_indexes(const CallStmt *callStmt,
							ProcessUtilityContext context,
							const ParamListInfo params,
							DestReceiver *destReceiver);
void command_reindex(const CallStmt *callStmt,
					 ProcessUtilityContext context,
					 const ParamListInfo params,
					 DestReceiver *destReceiver);
bool IndexBuildIsInProgress(int indexId);
void NotifyBackgroundIndexBuild(void);
void InitFCInfoForCallStmt(FunctionCallInfo fcinfo, const CallStmt *callStmt,
						   ProcessUtilityContext context,
						   const ParamListInfo params);
void SendTupleToClient(HeapTuple tup, TupleDesc tupDesc,
					   DestReceiver *destReceiver);
List * CheckForConflictsAndPruneExistingIndexes(uint64 collectionId,
												List *indexDefList,
												List **inBuildIndexIds);
bool CheckIndexSpecConflictWithExistingIndexes(uint64 collectionId,
											   const IndexSpec *indexSpec,
											   int *inBuildIndexId,
											   int excludedIndexId);
void CreatePostgresIndexWithMetadata(uint64 collectionId, IndexDef *indexDef,
									 const IndexSpec *indexSpec, bool isUnsharded,
									 bool updatePlannerStatistics);
char * CreatePostgresIndexCreationCmd(uint64 collectionId, IndexDef *indexDef, int
									  indexId,
									  bool concurrently, bool isTempCollection,
									  bool isBackgroundBuild,
									  bool isUpgradeOptionsCommand);
void ExecuteCreatePostgresIndexCmd(char *cmd, bool concurrently, const Oid userOid,
								   bool useSerialExecution);
void UpdateIndexStatsForPostgresIndex(uint64 collectionId, List *indexIdList);
IndexDef * MakeCollatedBuiltinIdIndexDef(const bson_value_t *collation,
										 IndexSpec *indexSpec);
void AcquireAdvisoryExclusiveLockForCreateIndexes(uint64 collectionId);
IndexSpec MakeIndexSpecFromIndexDef(IndexDef *indexDef);
pgbson * MakeCreateIndexesMsg(CreateIndexesResult *result);
bool WildcardProjDocsAreEquivalent(const pgbson *leftWPDocument,
								   const pgbson *rightWPDocument);
void ValidateIndexName(const bson_value_t *nameValue);

CreateIndexesResult SubmitCreateIndexesRequest(Datum dbNameDatum,
											   CreateIndexesArg createIndexesArg,
											   bool *volatile snapshotSet,
											   List *optionalIndexDefList);
pgbson * RunCreateIndexesWithPrivilegeChecks(Datum databaseName,
											 const char *collectionName,
											 const pgbson *indexSpec,
											 CreateIndexesPrivilegeMode mode,
											 bool skipCollectionCreateCheck);

Datum ReindexOrCreateCommandCore(PG_FUNCTION_ARGS, char *internalQuery);


IndexDef * ParseIndexDefDocumentInternal(const bson_iter_t *indexesDocIter,
										 const char *indexSpecRepr,
										 bool ignoreUnknownIndexOptions,
										 bool buildAsUniqueForPrepareUnique,
										 bool useTTLIndexInvalidOptionsError,
										 const bson_value_t *defaultCollation);

#endif
