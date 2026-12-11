/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/opclass/bson_gin_composite_private.h
 *
 * Common declarations of the bson index management methods.
 *
 *-------------------------------------------------------------------------
 */

 #ifndef BSON_GIN_COMPOSITE_PRIVATE_H
 #define BSON_GIN_COMPOSITE_PRIVATE_H

 #include "io/bson_core.h"
 #include "opclass/bson_gin_index_term.h"

/*
 * Metadata blob reservation for the composite index.
 * bit0 - isMultiKey
 * bit1-32 - pathWiseMultiKey
 * bit33 - Unused
 * bit34 - reduced correlated
 * bit35 - truncated
 * bit36-41 - perPathTruncated
 * 42-63 -> Unused
 */
typedef uint64_t RumCompositeIndexMetadataBitMask;

/* The multikey bit is the LSB which just globally says if the index is multikey. */
#define CompositeIndexMetadata_MultiKeyBitMask 0x1

/* The next 32 bits store the path-wise multikey information. */
#define CompositeIndexMetadata_PathWiseMultiKeyBitPosition 1

/* The next bit (34) indicates if the index is reduced and correlated. */
#define CompositeIndexMetadata_ReducedCorrelatedBitPosition 34
#define CompositeIndexMetadata_ReducedCorrelatedBitMask (1ULL << \
														 CompositeIndexMetadata_ReducedCorrelatedBitPosition)

/* The next bit (35) indicates if the index is truncated. */
#define CompositeIndexMetadata_TruncatedBitPosition 35
#define CompositeIndexMetadata_TruncationBitMask (1ULL << \
												  CompositeIndexMetadata_TruncatedBitPosition)

/* The next 6 bits (36-41) store the path-wise truncated information. Only the
 * first 6 paths are tracked per-path; truncation on any later path is lossy and
 * is reflected only in the global truncated bit (35) above. */
#define CompositeIndexMetadata_PerPathTruncatedBitPosition 36
#define CompositeIndexMetadata_PerPathTruncatedBitCount 6
#define CompositeIndexMetadata_PerPathTruncatedBitMask 0x3F

/* Internal marker shared by the planner and composite $elemMatch bounds parser. */
#define ReducedCorrelatedBoundsPlanAppliedKey "rctBoundsPlanApplied"

typedef struct CompositeSingleBound
{
	bson_value_t bound;
	bool isBoundInclusive;

	/* The processed bound (post truncation if any) */
	bytea *serializedTerm;
	BsonIndexTerm indexTermValue;
} CompositeSingleBound;

typedef struct IndexRecheckArgs
{
	Pointer queryDatum;

	BsonIndexStrategy queryStrategy;

	/*
	 * Multi-key status of the queried path. On a HasNoArrays path the $ne/$nin null
	 * recheck is exact (an undefined term can only be missing/literal null);
	 * otherwise it defers to the heap recheck (empty array matches $ne null).
	 */
	IndexMultiKeyStatus pathMultiKeyState;
} IndexRecheckArgs;

typedef struct CompositeIndexBounds
{
	CompositeSingleBound lowerBound;
	CompositeSingleBound upperBound;

	bool isEqualityBound;

	bool requiresRuntimeRecheck;
	bool requiresRecheckOnTruncatedIndex;

	/* A list of IndexRecheckArgs that need recheck */
	List *indexRecheckFunctions;
} CompositeIndexBounds;

typedef struct PathScanKeyMap
{
	/* integer list of term indexes - one for each scanKey */
	List *scanIndices;
} PathScanKeyMap;

typedef struct PathScanTermMap
{
	/* Integer list of key indexes - one for each index path */
	List *scanKeyIndexList;
	int32_t numTermsPerPath;
} PathScanTermMap;

/* A set of index bounds specified by a query key for a given index attribute */
typedef struct CompositeIndexBoundsSet
{
	/* The index path attribute (0 based) */
	int32_t indexAttribute;
	int32_t numBounds;

	/* The index path (if it is a wildcard match) */
	const char *wildcardPath;
	CompositeIndexBounds bounds[FLEXIBLE_ARRAY_MEMBER];
} CompositeIndexBoundsSet;

typedef struct CompositeRowBounds
{
	/* Cached only when the complete non-wildcard row term can be reused. */
	bytea *serializedTerm;
	CompositeSingleBound bounds[INDEX_MAX_KEYS];
} CompositeRowBounds;

typedef struct VariableIndexBounds
{
	/* List of CompositeIndexBoundsSet */
	List *variableBoundsList;

	/* OPTIONAL: row level bounds that are applied to the query */
	CompositeRowBounds *minBounds;

	/* OPTIONAL: serialized deduplication state (row-pointer bitmap) carried
	 * across dynamic cursor pages, as a BSON binary value. Present when
	 * dedupState.value_type is BSON_TYPE_BINARY. */
	bson_value_t dedupState;

	/* Number of leading index paths that form the distinct group prefix. */
	int32_t numGroupKeyPaths;

	/* Whether planning already handled reduced-correlated bound pruning. */
	bool isReducedCorrelatedBoundsPlanApplied;
} VariableIndexBounds;

/* A processed set of index bounds for a given path
 * used in ordered scans to track the current bounds for a given path
 * as we iterate through the scan keys.
 */
typedef struct CompositeProcessedPerPathEntry
{
	CompositeIndexBoundsSet *boundsSet;
	int32_t currentOperatorIndex;
	bool isBoundsAllEquality;
} CompositeProcessedPerPathEntry;

/* A list of CompositeProcessedPerPathEntry associated for a given index path */
typedef struct CompositePerPathEntries
{
	List *entries;
	bool hasUnsatisfiableBounds;

	/* Range bounds case */
	bytea *currentPathEqualityTerm;
	BsonIndexTerm currentPathEqualityTermValue;
	CompositeIndexBounds baseRangeBounds;

	/* The bounds used when the path is out of range */
	CompositeIndexBounds maxRangeBounds;

	/* whether or not the current entry is scanned backwards
	 * true if
	 * - sort is asc and scan is backwards or
	 * - sort is desc and scan is forwards.
	 */
	bool isEntryScanBackwards;
} CompositePerPathEntries;


/* Metadata used to track ordered index scans managed by the opclass
 * (as opposed to externally) during ordered per path scans.
 */
typedef struct CompositeOrderedScanEntryData
{
	/* The index term metadata used to generate per path terms. */
	IndexTermCreateMetadata basePathMetadata;

	/* The key generation context */
	MemoryContext scanKeyMemoryContext;

	/* The index paths for the index being scanned. */
	const char *indexPaths[INDEX_MAX_KEYS];

	/* The index path lengths for the index being scanned. */
	uint32_t indexPathLengths[INDEX_MAX_KEYS];

	/* The sort order for each index path for the index being scanned. */
	int8_t sortOrders[INDEX_MAX_KEYS];

	/* The pre-processed index bounds for each index path.
	 * These are the bounds generated by the query keys that can be inlined
	 * and used across all keys. These include keys that are single valued
	 * in a conjunction clause.
	 */
	CompositeIndexBounds baseIndexBounds[INDEX_MAX_KEYS];

	/* The per-path entries for the index being scanned. */
	CompositePerPathEntries perPathEntries[INDEX_MAX_KEYS];
} CompositeOrderedScanEntryData;

typedef enum CompositeQueryTruncationFlags
{
	CompositeQueryTruncation_None = 0,
	CompositeQueryTruncation_RequiresCompleteValue = 1 << 0,
	CompositeQueryTruncation_BoundTruncated = 1 << 1
} CompositeQueryTruncationFlags;

typedef struct CompositeQueryMetaInfo
{
	int32_t numIndexPaths;
	CompositeQueryTruncationFlags queryTruncationFlags;
	int32_t truncationTermIndex;
	bool requiresRuntimeRecheck;

	/* Truncation fallback required by path metadata or legacy marker terms. */
	bool requiresRecheckOnTruncatedIndex;

	int32_t numScanKeys;
	bool hasMultipleScanKeysPerPath;
	bool isBackwardScan;
	bool hasMinMaxBounds;
	PathScanKeyMap *scanKeyMap;
	int32_t wildcardPathIndex;
	CompositeOrderedScanEntryData *orderedScanEntryData;
	bool isOrderedScan;
	bool hasArrayPaths;

	/* Whether the runtime requested the index to project out the raw index tuple */
	bool projectRawIndexTuple;
	const char *collation;

	/* OPTIONAL: serialized deduplication state (row-pointer bitmap) supplied by
	 * the continuation to restore an ordered scan's dedup tracker, as a BSON
	 * binary value. Present when dedupState.value_type is BSON_TYPE_BINARY. */
	bson_value_t dedupState;

	/* Number of leading index paths that form the distinct group prefix. */
	int32_t numGroupKeyPaths;
} CompositeQueryMetaInfo;

typedef struct CompositeQueryRunData
{
	CompositeQueryMetaInfo *metaInfo;
	const char *wildcardPath;
	CompositeIndexBounds indexBounds[FLEXIBLE_ARRAY_MEMBER];
} CompositeQueryRunData;

static inline CompositeIndexBoundsSet *
CreateCompositeIndexBoundsSet(int32_t numTerms, int32_t indexAttribute,
							  const char *wildcardPath)
{
	CompositeIndexBoundsSet *set = palloc0(sizeof(CompositeIndexBoundsSet) +
										   (sizeof(CompositeIndexBounds) * numTerms));
	set->numBounds = numTerms;
	set->wildcardPath = wildcardPath;
	set->indexAttribute = indexAttribute;
	return set;
}


bool IsValidRecheckForIndexValue(SerializedCompositeTermPair *compareTerm,
								 IndexRecheckArgs *recheckArgs,
								 const char *indexCollation);

bytea * BuildLowerBoundTermFromIndexBounds(CompositeQueryRunData *runData,
										   IndexTermCreateMetadata *metadata,
										   CompositeRowBounds *minBounds,
										   bool *hasInequalityMatch, const
										   char **indexPaths,
										   uint32_t *indexPathLengths,
										   int8_t *sortOrders);

CompositeQueryTruncationFlags UpdateBoundsForTruncation(CompositeQueryRunData *runData,
														IndexTermCreateMetadata *metadata,
														const char **indexPaths,
														uint32_t *indexPathLengths,
														int8_t *sortOrders, bool
														hasTruncatedIndexTerms,
														uint32_t truncatedPathBitMask,
														bool enableMetadataBasedTracking);

void ParseOperatorStrategy(const char **indexPaths, uint32_t *indexPathLengths,
						   int8_t *sortOrders, int32_t numPaths, int32_t wildcardIndex,
						   pgbsonelement *queryElement,
						   BsonIndexStrategy queryStrategy,
						   ScanDirection *scanDirection,
						   bool *requiresOrderedScan,
						   VariableIndexBounds *indexBounds,
						   const char *indexCollation,
						   bool hasArrayPaths, uint32_t multiKeyBitMask,
						   bool isGlobalIndexMetadataTracked);

void UpdateRunDataForVariableBounds(CompositeQueryRunData *runData,
									PathScanTermMap *termMap,
									VariableIndexBounds *variableBounds,
									int32_t permutation);

void UpdateRunDataForOrderedBounds(CompositeQueryRunData *runData,
								   CompositeOrderedScanEntryData *orderedScanEntryData,
								   int32_t *unsatisfiablePathIndex);
void UpdateRunDataForMinMaxBounds(CompositeQueryRunData *runData,
								  CompositeRowBounds *minBounds,
								  CompositeRowBounds *maxBounds);

bool TryUpdateBoundsForTruncation(CompositeQueryRunData *runData,
								  IndexTermCreateMetadata *basePathMetadata,
								  const char **indexPaths, uint32_t *indexPathLengths,
								  int8_t *sortOrders);

List * MergeSingleVariableBounds(List *variableBounds, const char **wildcardPath,
								 CompositeIndexBounds *mergedBounds,
								 const char *indexCollation,
								 bool hasArrayPaths, uint32_t multiKeyBitMask);
List * MergeWildCardSingleVariableBounds(List *variableBounds,
										 const char *indexCollation);

void TrimSecondaryVariableBounds(VariableIndexBounds *variableBounds,
								 CompositeQueryRunData *runData,
								 const char *indexPaths[INDEX_MAX_KEYS],
								 bool hasArrayPaths,
								 uint32_t multiKeyBitMask,
								 bool enableMetadataBasedTracking);
void PickVariableBoundsForOrderedScan(VariableIndexBounds *variableBounds,
									  CompositeQueryRunData *runData);
void PickVariableBoundsForWildcardOrderedScan(VariableIndexBounds *variableBounds,
											  CompositeQueryRunData *runData);
void PopulateTermMetadataForTruncation(IndexTermCreateMetadata *metadata, const
									   IndexTermCreateMetadata *baseMetadata,
									   CompositeQueryRunData *runData,
									   const char *indexPath, uint32_t indexPathLength,
									   int8_t sortOrder);
bool UpdateSingleBoundForTruncation(CompositeQueryRunData *runData, int i,
									CompositeIndexBounds *bound,
									IndexTermCreateMetadata *metadata);

void PopulateTermMetadataForTruncation(IndexTermCreateMetadata *metadata, const
									   IndexTermCreateMetadata *baseMetadata,
									   CompositeQueryRunData *runData,
									   const char *indexPath, uint32_t indexPathLength,
									   int8_t sortOrder);
bool UpdateSingleBoundForTruncation(CompositeQueryRunData *runData, int i,
									CompositeIndexBounds *bound,
									IndexTermCreateMetadata *metadata);

/*
 * Simplified version of IsCompositePathWildcardMatch that doesn't do the array index
 * path validation. To be used for pre-validated paths.
 * CODESYNC: IsCompositePathWildcardMatch
 */
inline static bool
IsCompositePathWildcardMatchNoArrayCheck(const char *currentPath, const char *indexPath,
										 uint32_t indexPathLength)
{
	if (strncmp(currentPath, indexPath, indexPathLength) != 0)
	{
		/* not a match */
		return false;
	}

	if (indexPathLength == 0)
	{
		return true;
	}

	if (currentPath[indexPathLength] == '\0' ||
		currentPath[indexPathLength] == '.')
	{
		/* Exact match. */
		return true;
	}

	return false;
}


/* CODESYNC with IsCompositePathWildcardMatchNoArrayCheck */
inline static bool
IsCompositePathWildcardMatch(const char *currentPath, const char *indexPath,
							 uint32_t indexPathLength)
{
	if (strncmp(currentPath, indexPath, indexPathLength) != 0)
	{
		/* not a match */
		return false;
	}

	if (indexPathLength == 0)
	{
		/* Root wildcard */
		StringView parentPath = CreateStringViewFromString(currentPath);
		StringView subPath = StringViewFindPrefix(&parentPath, '.');
		return !SubPathHasArrayIndexElements(&parentPath, subPath);
	}

	if (currentPath[indexPathLength] == '\0')
	{
		/* Exact match. */
		return true;
	}
	else if (currentPath[indexPathLength] == '.')
	{
		/* or dotted suffix */
		StringView parentPath = CreateStringViewFromString(currentPath);
		StringView remainingPath = StringViewSubstring(&parentPath, indexPathLength + 1);
		return !SubPathHasArrayIndexElements(&parentPath, remainingPath);
	}

	return false;
}


#endif
