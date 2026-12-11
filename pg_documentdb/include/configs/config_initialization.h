/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/configs/config_initialization.h
 *
 * Common initialization of configs.
 *
 *-------------------------------------------------------------------------
 */

#ifndef DOCUMENTS_CONFIG_INITIALIZATION_H
#define DOCUMENTS_CONFIG_INITIALIZATION_H

extern bool EnableWriteErrorCodeConversion;
extern bool EnableDollarMergeOnAgnosticSources;

void InitializeTestConfigurations(const char *prefix, const char *newGucPrefix);
void InitializeFeatureFlagConfigurations(const char *prefix, const char *newGucPrefix);
void InitializeBackgroundJobConfigurations(const char *prefix, const char *newGucPrefix);
void InitializeSystemConfigurations(const char *prefix, const char *newGucPrefix);

void InitDocumentDBBackgroundWorkerConfigurations(const char *prefix);
#endif
