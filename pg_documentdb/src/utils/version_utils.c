/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/utils/version_utils.c
 *
 * Utilities that Provide extension functions to handle version upgrade
 * scenarios for the current extension.
 *
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <miscadmin.h>
#include "utils/version_utils.h"
#include "utils/version_utils_private.h"
#include "utils/query_utils.h"
#include "utils/guc_utils.h"
#include <utils/builtins.h>
#include <storage/ipc.h>
#include <storage/shmem.h>
#include <utils/memutils.h>
#include "utils/documentdb_errors.h"
#include "api_hooks.h"

extern char *ApiExtensionName;

typedef struct TrackedVersions
{
	ExtensionVersion CurrentVersion;
	ExtensionVersion InitializedVersion;
} TrackedVersions;

/*
 * Global value tracking the Current Version deployed across
 * the cluster.
 */
static TrackedVersions *TrackedExtensionVersions = NULL;

int FirstMajorVersionOffset = 0;

#define MaxVersionAllowed DocDB_V1

static char *VersionRefreshQuery = NULL;
static char * GetVersionRefreshQuery(void);


static char *InitializedVersionRefreshQuery = NULL;
static char * GetInitializedVersionRefreshQuery(void);

/* This is not exposed in the header file */
static ExtensionVersion RefreshCurrentVersion(void);
static ExtensionVersion RefreshInitializedVersion(void);

Size
VersionCacheShmemSize(void)
{
	return MAXALIGN(sizeof(TrackedVersions));
}


/*
 * Initializes the version cache in shared memory.
 */
void
InitializeVersionCache(void)
{
	bool found;

	size_t version_cache_size = VersionCacheShmemSize();
	TrackedExtensionVersions = (TrackedVersions *) ShmemInitStruct(
		"DocumentDB Version Cache",
		version_cache_size,
		&found);

	if (!found)
	{
		/*
		 * We're the first - initialize.
		 */
		memset(TrackedExtensionVersions, 0, version_cache_size);
	}
}


bool
IsVersionRefreshQueryString(const char *queryString)
{
	if (queryString == NULL)
	{
		return false;
	}

	if (GetVersionRefreshQuery() != NULL && strcmp(queryString,
												   GetVersionRefreshQuery()) == 0)
	{
		return true;
	}

	if (GetInitializedVersionRefreshQuery() != NULL && strcmp(queryString,
															  GetInitializedVersionRefreshQuery())
		== 0)
	{
		return true;
	}

	return false;
}


/*
 * Returns true if the cluster version is exactly major.minor and >= patch
 */
bool
IsClusterVersionAtLeastPatch(MajorVersion major, int minor, int patch)
{
	Assert(major <= MaxVersionAllowed);
	ExtensionVersion version = RefreshCurrentVersion();

	if (version.Major != (int) (major + FirstMajorVersionOffset))
	{
		return false;
	}
	else if (version.Minor != minor)
	{
		return false;
	}

	/* Major and Minor are the expected ones, we should compare the patch version. */
	return version.Patch >= patch;
}


/*
 * Returns true if the cluster version is >= given major.minor.patch version
 */
bool
IsClusterVersionAtleast(MajorVersion majorVersion, int minor, int patch)
{
	Assert(majorVersion <= MaxVersionAllowed);
	Assert(majorVersion > DocDB_V0 || (majorVersion == DocDB_V0 && minor > 108));
	ExtensionVersion version = RefreshCurrentVersion();

	int major = majorVersion + FirstMajorVersionOffset;
	if (version.Major < major)
	{
		return false;
	}
	else if (version.Major > major)
	{
		return true;
	}
	else if (version.Minor < minor)
	{
		return false;
	}
	else if (version.Minor > minor)
	{
		return true;
	}

	/* Major and Minor are the expected ones, we should compare the patch version. */
	return version.Patch >= patch;
}


bool
IsInitializedVersionAtLeast(MajorVersion major, int minor, int patch)
{
	Assert(major <= MaxVersionAllowed);
	Assert(major >= DocDB_V0);

	ExtensionVersion version = RefreshInitializedVersion();
	return IsExtensionVersionAtleast(version, major, minor, patch);
}


/*
 * Returns true if the given Extension Version is >= given major.minor.patch version
 */
bool
IsExtensionVersionAtleast(ExtensionVersion extVersion, MajorVersion majorVersion,
						  int minor, int patch)
{
	Assert(majorVersion <= MaxVersionAllowed);
	int major = majorVersion + FirstMajorVersionOffset;
	if (extVersion.Major < major)
	{
		return false;
	}
	else if (extVersion.Major > major)
	{
		return true;
	}
	else if (extVersion.Minor < minor)
	{
		return false;
	}
	else if (extVersion.Minor > minor)
	{
		return true;
	}

	/* Major and Minor are the expected ones, we should compare the patch version. */
	return extVersion.Patch >= patch;
}


/*
 * Returns true if the given Extension Version is >= the given target Extension Version
 */
bool
IsExtensionVersionAtLeastVersion(ExtensionVersion extVersion, ExtensionVersion
								 targetVersion)
{
	if (extVersion.Major < targetVersion.Major)
	{
		return false;
	}
	else if (extVersion.Major > targetVersion.Major)
	{
		return true;
	}
	else if (extVersion.Minor < targetVersion.Minor)
	{
		return false;
	}
	else if (extVersion.Minor > targetVersion.Minor)
	{
		return true;
	}

	/* Major and Minor are the expected ones, we should compare the patch version. */
	return extVersion.Patch >= targetVersion.Patch;
}


/*
 * Hook to invalidate the version cache.
 */
void
InvalidateVersionCache(void)
{
	if (TrackedExtensionVersions != NULL)
	{
		/*
		 * TrackedExtensionVersions lives in shared memory, so the cache cannot
		 * be cleared by mutating individual fields through the pointer. We must
		 * use fetch-mutate-store semantics: build a complete zero-valued
		 * ExtensionVersion and store it back as a single struct assignment,
		 * then publish it below with a write barrier so other backends observe
		 * the reset and re-fetch on their next access.
		 */
		TrackedExtensionVersions->CurrentVersion = (ExtensionVersion) {
			0
		};

		TrackedExtensionVersions->InitializedVersion = (ExtensionVersion) {
			0
		};
	}

	pg_write_barrier();
}


const char *
GetCurrentVersionForLogging(void)
{
	ExtensionVersion version = RefreshCurrentVersion();
	StringInfo s = makeStringInfo();
	appendStringInfo(s, "Major = %d, Minor = %d, Patch = %d",
					 version.Major, version.Minor, version.Patch);
	return s->data;
}


const char *
GetCurrentShortVersionStringForLogging(void)
{
	ExtensionVersion version = RefreshCurrentVersion();
	StringInfo s = makeStringInfo();
	appendStringInfo(s, "%d.%d-%d",
					 version.Major, version.Minor, version.Patch);
	return s->data;
}


const char *
GetInitializedShortVersionStringForLogging(void)
{
	ExtensionVersion version = RefreshInitializedVersion();
	StringInfo s = makeStringInfo();
	appendStringInfo(s, "%d.%d-%d",
					 version.Major, version.Minor, version.Patch);
	return s->data;
}


static bool
UpdateExtensionVersion(char *versionQuery, ExtensionVersion *newVersion)
{
	/*
	 * Temporarily disable unimportant logs related to version lookup
	 * so that regression test outputs don't become flaky (e.g.: due to commands
	 * being executed locally).
	 */
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("client_min_messages", "WARNING");

	bool readOnly = true;
	bool isNull = false;

	char *versionString = ExtensionExecuteQueryOnLocalhostViaLibPQ(versionQuery);

	if (strcmp(versionString, "") == 0)
	{
		RollbackGUCChange(savedGUCLevel);
		return false;
	}

	int nargs = 1;
	Oid argTypes[1] = { TEXTOID };
	Datum argValues[1] = { CStringGetTextDatum(versionString) };
	char *argNulls = NULL;

	/* LibPQ returns an array as a string in the form of {Major,Minor,Hotfix}, so instead
	 * of parsing the string directly, let's use postgres to cast it to an array as a datum
	 * and just use the deconstructed array to get the values out of it. */
	Datum versionDatum = ExtensionExecuteQueryWithArgsViaSPI("SELECT $1::int4[]",
															 nargs, argTypes, argValues,
															 argNulls, readOnly,
															 SPI_OK_SELECT, &isNull);

	ArrayType *arrayValue = DatumGetArrayTypeP(versionDatum);
	RollbackGUCChange(savedGUCLevel);

	Datum *elements = NULL;
	int numElements = 0;
	deconstruct_array(arrayValue, INT4OID, sizeof(int), true, TYPALIGN_INT,
					  &elements, NULL, &numElements);

	Assert(numElements == 3);
	newVersion->Major = DatumGetInt32(elements[0]);
	newVersion->Minor = DatumGetInt32(elements[1]);
	newVersion->Patch = DatumGetInt32(elements[2]);
	return true;
}


static ExtensionVersion
RefreshCurrentVersion(void)
{
	ExtensionVersion currentVersion = { 0 };

	if (unlikely(TrackedExtensionVersions == NULL))
	{
		/* Shared memory is not initialized */
		return currentVersion;
	}

	/* Accept invalidations */
	CHECK_FOR_INTERRUPTS();

	pg_memory_barrier();
	currentVersion = TrackedExtensionVersions->CurrentVersion;

	if (currentVersion.Major > DocDB_V0 ||
		(currentVersion.Major == DocDB_V0 && currentVersion.Minor > 0))
	{
		return currentVersion;
	}

	if (!UpdateExtensionVersion(GetVersionRefreshQuery(), &currentVersion))
	{
		return currentVersion;
	}

	/*
	 * TrackedExtensionVersions lives in shared memory, so the version cannot be
	 * updated as a regular pointer mutation of individual fields. We use
	 * fetch-mutate-store semantics: the value was fetched into the local
	 * `currentVersion` above, mutated in place by UpdateExtensionVersion, and is
	 * now stored back as a single whole-struct assignment. The write barrier
	 * publishes the store so other backends observe a fully consistent value.
	 */
	TrackedExtensionVersions->CurrentVersion = currentVersion;
	pg_write_barrier();

	return currentVersion;
}


static ExtensionVersion
RefreshInitializedVersion(void)
{
	ExtensionVersion initializedVersion = { 0 };

	if (unlikely(TrackedExtensionVersions == NULL))
	{
		/* Shared memory is not initialized */
		return initializedVersion;
	}

	/* Accept invalidations */
	CHECK_FOR_INTERRUPTS();

	pg_memory_barrier();
	initializedVersion = TrackedExtensionVersions->InitializedVersion;

	if (initializedVersion.Major > DocDB_V0 ||
		(initializedVersion.Major == DocDB_V0 && initializedVersion.Minor > 0))
	{
		return initializedVersion;
	}

	if (GetInitializedVersionRefreshQuery() == NULL)
	{
		return initializedVersion;
	}

	if (!UpdateExtensionVersion(GetInitializedVersionRefreshQuery(), &initializedVersion))
	{
		return initializedVersion;
	}

	/*
	 * TrackedExtensionVersions lives in shared memory, so the version cannot be
	 * updated as a regular pointer mutation of individual fields. We use
	 * fetch-mutate-store semantics: the value was fetched into the local
	 * `initializedVersion` above, mutated in place by UpdateExtensionVersion, and
	 * is now stored back as a single whole-struct assignment. The write barrier
	 * publishes the store so other backends observe a fully consistent value.
	 */
	TrackedExtensionVersions->InitializedVersion = initializedVersion;
	pg_write_barrier();

	return initializedVersion;
}


static char *
GetVersionRefreshQuery(void)
{
	if (VersionRefreshQuery != NULL)
	{
		return VersionRefreshQuery;
	}

	char *versionQuery = TryGetExtendedVersionRefreshQuery();
	if (versionQuery != NULL)
	{
		VersionRefreshQuery = versionQuery;
	}
	else
	{
		MemoryContext currContext = MemoryContextSwitchTo(TopMemoryContext);
		StringInfo s = makeStringInfo();
		appendStringInfo(s,
						 "SELECT regexp_split_to_array(extversion, '[-\\.]')::int4[] FROM pg_extension WHERE extname = '%s'",
						 ApiExtensionName);
		VersionRefreshQuery = s->data;
		MemoryContextSwitchTo(currContext);
	}

	return VersionRefreshQuery;
}


static char *
GetInitializedVersionRefreshQuery(void)
{
	if (InitializedVersionRefreshQuery != NULL)
	{
		return InitializedVersionRefreshQuery;
	}

	const char *initVersionStr = TryGetExtendedInitializedVersionRefreshQuery();
	if (initVersionStr == NULL)
	{
		return NULL;
	}

	MemoryContext currContext = MemoryContextSwitchTo(TopMemoryContext);
	InitializedVersionRefreshQuery = pstrdup(initVersionStr);
	MemoryContextSwitchTo(currContext);

	return InitializedVersionRefreshQuery;
}
