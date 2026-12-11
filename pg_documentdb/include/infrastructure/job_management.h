/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/infrastructure/job_management.h
 *
 * Common declarations for the pg_documentdb job management.
 *
 *-------------------------------------------------------------------------
 */

#ifndef DOCUMENTDB_JOB_MANAGEMENT_H
#define DOCUMENTDB_JOB_MANAGEMENT_H

#define DOCUMENTDB_INDEX_BUILD_JOB1_JOBID 90
#define DOCUMENTDB_INDEX_BUILD_JOB2_JOBID 91
#define DOCUMENTDB_CURSOR_CLEANUP_JOBID 92

extern bool EnableBackgroundWorker;
extern bool EnableBackgroundWorkerJobs;
extern bool EnableBgWorkerPromotionBarrier;
extern bool StartBackgroundWorkerInRecovery;
extern bool EnableBackgroundWorkerJobsInRecovery;
extern bool EnableBackgroundWorkerInitJobs;
extern bool IndexBuildsScheduledOnBgWorker;

/* index build tasks */
void UnscheduleIndexBuildTasks(char *extensionPrefix);
void ScheduleIndexBuildTasks(char *extensionPrefix);
void RegisterIndexBuildBackgroundWorkerJobs(void);

#endif
