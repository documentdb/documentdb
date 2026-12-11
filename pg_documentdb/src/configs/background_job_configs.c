/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/configs/background_job_configs.c
 *
 * Initialization of GUCs that control the configuration behavior of background
 * jobs in the system.
 *-------------------------------------------------------------------------
 */

#include <postgres.h>
#include <miscadmin.h>
#include <utils/guc.h>
#include <limits.h>
#include "configs/config_initialization.h"
#include "metadata/metadata_cache.h"


/*
 * SECTION: Background worker infrastructure
 */

/* SystemConfig */
#define DEFAULT_ENABLE_BG_WORKER true
bool EnableBackgroundWorker = DEFAULT_ENABLE_BG_WORKER;

/* SystemConfig */
#define DEFAULT_ENABLE_BG_WORKER_JOBS true
bool EnableBackgroundWorkerJobs = DEFAULT_ENABLE_BG_WORKER_JOBS;

/* FeatureFlag */
/* Added on v1.1, pending stabilization, enable on v1.5 */
#define DEFAULT_ENABLE_BG_WORKER_JOBS_IN_RECOVERY false
bool EnableBackgroundWorkerJobsInRecovery =
	DEFAULT_ENABLE_BG_WORKER_JOBS_IN_RECOVERY;

/* FeatureFlag */
/* Added on v1.1, pending stabilization, enable on v1.5 */
#define DEFAULT_START_BG_WORKER_IN_RECOVERY false
bool StartBackgroundWorkerInRecovery = DEFAULT_START_BG_WORKER_IN_RECOVERY;

/* FeatureFlag */
/* Added in v1.2, pending stabilization, enable in v1.4 */
#define DEFAULT_ENABLE_BG_WORKER_PROMOTION_BARRIER false
bool EnableBgWorkerPromotionBarrier =
	DEFAULT_ENABLE_BG_WORKER_PROMOTION_BARRIER;

/* FeatureFlag */
/* Added in v0.111, pending stabilization, enable in v1.10 */
#define DEFAULT_ENABLE_BG_WORKER_INIT_JOBS false
bool EnableBackgroundWorkerInitJobs = DEFAULT_ENABLE_BG_WORKER_INIT_JOBS;

/* SystemConfig */
#define DEFAULT_ENABLE_LEGACY_JOBS_TIMEOUT true
bool EnableLegacyJobsTimeout = DEFAULT_ENABLE_LEGACY_JOBS_TIMEOUT;

/* SystemConfig */
#define DEFAULT_BG_DATABASE_NAME "postgres"
char *BackgroundWorkerDatabaseName = DEFAULT_BG_DATABASE_NAME;

/* SystemConfig */
#define DEFAULT_BG_LATCH_TIMEOUT_SEC 1
int LatchTimeOutSec = DEFAULT_BG_LATCH_TIMEOUT_SEC;

/* TestingConfig */
#define DEFAULT_BG_WORKER_ENABLE_DIAGNOSTICS_LOG false
bool BgWorkerEnableDiagnosticsLog = DEFAULT_BG_WORKER_ENABLE_DIAGNOSTICS_LOG;

/* TestingConfig */
#define DEFAULT_LOG_TTL_PROGRESS_ACTIVITY false
bool LogTTLProgressActivity = DEFAULT_LOG_TTL_PROGRESS_ACTIVITY;

/* SystemConfig */
#define DEFAULT_ENABLE_TTL_BATCH_OBSERVABILITY true
bool EnableTTLBatchObservability = DEFAULT_ENABLE_TTL_BATCH_OBSERVABILITY;


/*
 * SECTION: TTL indexes
 */

/* SystemConfig */
#define DEFAULT_MAX_TTL_DELETE_BATCH_SIZE 1000
int MaxTTLDeleteBatchSize = DEFAULT_MAX_TTL_DELETE_BATCH_SIZE;

/* SystemConfig */
#define DEFAULT_TTL_PURGER_STATEMENT_TIMEOUT 60000
int TTLPurgerStatementTimeout = DEFAULT_TTL_PURGER_STATEMENT_TIMEOUT;

/* SystemConfig */
#define DEFAULT_TTL_PURGER_LOCK_TIMEOUT 10000
int TTLPurgerLockTimeout = DEFAULT_TTL_PURGER_LOCK_TIMEOUT;

/* SystemConfig */
#define DEFAULT_SINGLE_TTL_TASK_TIME_BUDGET 20000
int SingleTTLTaskTimeBudget = DEFAULT_SINGLE_TTL_TASK_TIME_BUDGET;

/* SystemConfig */
#define DEFAULT_TTL_TASK_MAX_RUNTIME_IN_MS 60000
int TTLTaskMaxRunTimeInMS = DEFAULT_TTL_TASK_MAX_RUNTIME_IN_MS;

/* SystemConfig */
#define DEFAULT_MAX_TTL_BATCH_SIZE_UNORDERED_INDEX 10000
int MaxTTLBatchSizeUnorderedIndex = DEFAULT_MAX_TTL_BATCH_SIZE_UNORDERED_INDEX;

/* FeatureFlag */
/* Added in v0.111, enabled in v0.111, remove after v1.10 */
#define DEFAULT_SKIP_REPEAT_DELETE_FOR_UNORDERED_INDEX true
bool SkipRepeatDeleteForUnOrderedIndex = DEFAULT_SKIP_REPEAT_DELETE_FOR_UNORDERED_INDEX;

/* FeatureFlag */
/* Added in v0.108, pending stabilization, enable in v1.10 */
#define DEFAULT_ENABLE_TTL_DESC_SORT false
bool EnableTTLDescSort = DEFAULT_ENABLE_TTL_DESC_SORT;

/* FeatureFlag */
/* Added in v0.107, enabled in v0.110, remove after v1.10 */
#define DEFAULT_REPEAT_PURGE_INDEXES_FOR_TTL_TASK true
bool RepeatPurgeIndexesForTTLTask = DEFAULT_REPEAT_PURGE_INDEXES_FOR_TTL_TASK;

/* FeatureFlag */
/* Added in v0.107, enabled in v0.107, remove after v1.10 */
#define DEFAULT_USE_INDEX_HINTS_TTL_TASK true
bool UseIndexHintsForTTLTask = DEFAULT_USE_INDEX_HINTS_TTL_TASK;


/*
 * SECTION: Index build
 */

/* SystemConfig */
#define DEFAULT_MAX_INDEX_BUILD_ATTEMPTS 3
int MaxIndexBuildAttempts = DEFAULT_MAX_INDEX_BUILD_ATTEMPTS;

/* SystemConfig */
#define DEFAULT_INDEX_BUILD_SCHEDULE_IN_SEC 2
int IndexBuildScheduleInSec = DEFAULT_INDEX_BUILD_SCHEDULE_IN_SEC;

/* SystemConfig */
#define DEFAULT_INDEX_BUILD_EVICTION_INTERVAL_IN_SEC 1200
int IndexQueueEvictionIntervalInSec = DEFAULT_INDEX_BUILD_EVICTION_INTERVAL_IN_SEC;

/* SystemConfig */
#define DEFAULT_MAX_NUM_ACTIVE_USERS_INDEX_BUILDS 2
int MaxNumActiveUsersIndexBuilds = DEFAULT_MAX_NUM_ACTIVE_USERS_INDEX_BUILDS;

/* SystemConfig */
#define DEFAULT_BG_WORKER_JOB_TIMEOUT_THRESHOLD_SEC 300
int BackgroundWorkerJobTimeoutThresholdSec = DEFAULT_BG_WORKER_JOB_TIMEOUT_THRESHOLD_SEC;

/* TestingConfig */
#define DEFAULT_FORCE_INDEX_BUILDS_BLOCKING false
bool ForceIndexBuildsBlocking = DEFAULT_FORCE_INDEX_BUILDS_BLOCKING;

/* SystemConfig */
#define DEFAULT_ENABLE_DROP_INDEXES_ON_READ_ONLY true
bool EnableDropInvalidIndexesOnReadOnly = DEFAULT_ENABLE_DROP_INDEXES_ON_READ_ONLY;


void
InitializeBackgroundJobConfigurations(const char *prefix, const char *newGucPrefix)
{
	DefineCustomIntVariable(
		psprintf("%s.maxTTLDeleteBatchSize", prefix),
		gettext_noop(
			"The max number of delete operations permitted while deleting a batch of expired documents."),
		NULL,
		&MaxTTLDeleteBatchSize,
		DEFAULT_MAX_TTL_DELETE_BATCH_SIZE, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.logTTLProgressActivity", prefix),
		gettext_noop(
			"Whether to log activity done by a ttl purger. It's turned off by default to reduce noise."),
		NULL, &LogTTLProgressActivity, DEFAULT_LOG_TTL_PROGRESS_ACTIVITY,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enableTTLBatchObservability", prefix),
		gettext_noop(
			"Whether to calculate and emit TTL batch observability metrics."),
		NULL, &EnableTTLBatchObservability, DEFAULT_ENABLE_TTL_BATCH_OBSERVABILITY,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.useIndexHintsForTTLTask", prefix),
		gettext_noop(
			"Whether to force ordered Index Scan via Index Hints for TTL task"),
		NULL, &UseIndexHintsForTTLTask, DEFAULT_USE_INDEX_HINTS_TTL_TASK,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enable_drop_invalid_indexes_on_read_only", newGucPrefix),
		gettext_noop(
			"Whether to enable dropping invalid indexes on read only database state."),
		NULL, &EnableDropInvalidIndexesOnReadOnly,
		DEFAULT_ENABLE_DROP_INDEXES_ON_READ_ONLY,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.TTLPurgerStatementTimeout", prefix),
		gettext_noop(
			"Statement timeout in milliseconds of the TTL purger delete query."),
		NULL,
		&TTLPurgerStatementTimeout,
		DEFAULT_TTL_PURGER_STATEMENT_TIMEOUT, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.TTLTaskMaxRunTimeInMS", newGucPrefix),
		gettext_noop(
			"Time budget assigned in milliseconds for single invocation of ttl task."),
		NULL,
		&TTLTaskMaxRunTimeInMS,
		DEFAULT_TTL_TASK_MAX_RUNTIME_IN_MS, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);


	DefineCustomBoolVariable(
		psprintf("%s.repeatPurgeIndexesForTTLTask", newGucPrefix),
		gettext_noop(
			"Whether to keep deleting documents in batches until `TTLTaskMaxRunTimeInMS` is reach per TTL task invocation."),
		NULL,
		&RepeatPurgeIndexesForTTLTask,
		DEFAULT_REPEAT_PURGE_INDEXES_FOR_TTL_TASK,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);


	DefineCustomBoolVariable(
		psprintf("%s.skipRepeatDeleteForUnOrderedIndex", newGucPrefix),
		gettext_noop(
			"Whether to skip repeat delete and use a larger batch size for non-ordered TTL indexes."),
		NULL,
		&SkipRepeatDeleteForUnOrderedIndex,
		DEFAULT_SKIP_REPEAT_DELETE_FOR_UNORDERED_INDEX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.maxTTLBatchSizeUnorderedIndex", newGucPrefix),
		gettext_noop(
			"The max batch size for TTL deletes on non-ordered indexes."),
		NULL,
		&MaxTTLBatchSizeUnorderedIndex,
		DEFAULT_MAX_TTL_BATCH_SIZE_UNORDERED_INDEX, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.SingleTTLTaskTimeBudget", prefix),
		gettext_noop(
			"Time budget assigned in milliseconds for TTL task to purge one batch of documents from each eligible TTL indexes once."),
		NULL,
		&SingleTTLTaskTimeBudget,
		DEFAULT_SINGLE_TTL_TASK_TIME_BUDGET, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.TTLPurgerLockTimeout", prefix),
		gettext_noop(
			"Lock timeout in milliseconds of the TTL purger delete query."),
		NULL,
		&TTLPurgerLockTimeout,
		DEFAULT_TTL_PURGER_LOCK_TIMEOUT, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enableTTLDescSort", newGucPrefix),
		gettext_noop(
			"Whether or not to enable TTL descending sort on field."),
		NULL,
		&EnableTTLDescSort,
		DEFAULT_ENABLE_TTL_DESC_SORT,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);


	DefineCustomIntVariable(
		psprintf("%s.maxNumActiveUsersIndexBuilds", prefix),
		gettext_noop("Max number of active users Index Builds that can run."),
		NULL, &MaxNumActiveUsersIndexBuilds,
		DEFAULT_MAX_NUM_ACTIVE_USERS_INDEX_BUILDS, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.force_index_builds_blocking", prefix),
		gettext_noop(
			"Forces createIndexes to request a blocking (non-concurrent) build "
			"instead of a CREATE INDEX CONCURRENTLY background build. Intended for "
			"parallel test stacks where the concurrent build path waits out "
			"unrelated long-running transactions cluster-wide and head-of-line "
			"blocks other index builds."),
		NULL, &ForceIndexBuildsBlocking,
		DEFAULT_FORCE_INDEX_BUILDS_BLOCKING,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.maxIndexBuildAttempts", prefix),
		gettext_noop(
			"The maximum number of attempts to build an index for a failed requests."),
		NULL, &MaxIndexBuildAttempts,
		DEFAULT_MAX_INDEX_BUILD_ATTEMPTS, 1, SHRT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.indexBuildScheduleInSec", prefix),
		gettext_noop("The index build cron-job schedule in seconds."),
		NULL, &IndexBuildScheduleInSec,
		DEFAULT_INDEX_BUILD_SCHEDULE_IN_SEC, 1, 60,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.indexQueueEvictionIntervalInSec", prefix),
		gettext_noop(
			"Interval in seconds for skippable build index requests to be evicted from the queue."),
		NULL, &IndexQueueEvictionIntervalInSec,
		DEFAULT_INDEX_BUILD_EVICTION_INTERVAL_IN_SEC, 1, INT_MAX,
		PGC_USERSET,
		GUC_NO_SHOW_ALL | GUC_NOT_IN_SAMPLE,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enableBackgroundWorker", newGucPrefix),
		gettext_noop("Enable the extension Background worker."),
		NULL, &EnableBackgroundWorker, DEFAULT_ENABLE_BG_WORKER,
		PGC_POSTMASTER, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enableBackgroundWorkerJobs", newGucPrefix),
		gettext_noop("Enable the execution of the pre-defined background worker jobs."),
		NULL, &EnableBackgroundWorkerJobs, DEFAULT_ENABLE_BG_WORKER_JOBS,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enable_background_worker_jobs_in_recovery", newGucPrefix),
		gettext_noop(
			"Enable recovery-eligible background worker jobs while the server is in recovery."),
		NULL, &EnableBackgroundWorkerJobsInRecovery,
		DEFAULT_ENABLE_BG_WORKER_JOBS_IN_RECOVERY,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.start_background_worker_in_recovery", newGucPrefix),
		gettext_noop(
			"Start the background worker when the server reaches consistent recovery state."),
		NULL, &StartBackgroundWorkerInRecovery,
		DEFAULT_START_BG_WORKER_IN_RECOVERY,
		PGC_POSTMASTER, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enable_bgworker_promotion_barrier", newGucPrefix),
		gettext_noop(
			"Whether to drain recovery-dispatched background worker jobs before writable initialization and primary dispatch."),
		NULL, &EnableBgWorkerPromotionBarrier,
		DEFAULT_ENABLE_BG_WORKER_PROMOTION_BARRIER,
		PGC_USERSET, 0, NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enableBackgroundWorkerInitJobs", newGucPrefix),
		gettext_noop("Enable the execution of init background jobs."),
		NULL, &EnableBackgroundWorkerInitJobs, DEFAULT_ENABLE_BG_WORKER_INIT_JOBS,
		PGC_POSTMASTER, 0, NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.backgroundWorkerJobTimeoutThresholdSec", newGucPrefix),
		gettext_noop(
			"Maximum allowed value in seconds for a background worker job timeout."),
		NULL, &BackgroundWorkerJobTimeoutThresholdSec,
		DEFAULT_BG_WORKER_JOB_TIMEOUT_THRESHOLD_SEC, 1, INT_MAX,
		PGC_USERSET,
		0,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.enable_legacy_jobs_timeout", newGucPrefix),
		gettext_noop("Enable timeout cancellation for background worker jobs."),
		NULL, &EnableLegacyJobsTimeout, DEFAULT_ENABLE_LEGACY_JOBS_TIMEOUT,
		PGC_USERSET, 0, NULL, NULL, NULL);
}


void
InitDocumentDBBackgroundWorkerConfigurations(const char *prefix)
{
	DefineCustomStringVariable(
		psprintf("%s.bg_worker_database_name", prefix),
		gettext_noop("Database to which background worker will connect."),
		NULL,
		&BackgroundWorkerDatabaseName,
		DEFAULT_BG_DATABASE_NAME,
		PGC_POSTMASTER,
		GUC_SUPERUSER_ONLY,
		NULL, NULL, NULL);

	DefineCustomIntVariable(
		psprintf("%s.bg_worker_latch_timeout", prefix),
		gettext_noop("Latch timeout inside main thread of bg worker leader."),
		NULL,
		&LatchTimeOutSec,
		DEFAULT_BG_LATCH_TIMEOUT_SEC,
		0,
		200,
		PGC_POSTMASTER,
		GUC_SUPERUSER_ONLY,
		NULL, NULL, NULL);

	DefineCustomBoolVariable(
		psprintf("%s.bg_worker_enable_diagnostics_log", prefix),
		gettext_noop("Enables diagnostic LOG messages from the background worker "
					 "for testing purposes."),
		NULL,
		&BgWorkerEnableDiagnosticsLog,
		DEFAULT_BG_WORKER_ENABLE_DIAGNOSTICS_LOG,
		PGC_SIGHUP,
		GUC_SUPERUSER_ONLY,
		NULL, NULL, NULL);
}
