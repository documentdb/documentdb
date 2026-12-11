/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/documentdb_api_init.h
 *
 * Exports related to shared library initialization for the API.
 *
 *-------------------------------------------------------------------------
 */
#ifndef DOCUMENTDB_API_INIT_H
#define DOCUMENTDB_API_INIT_H

void InitApiConfigurations(char *prefix, char *newGucPrefix);
void InstallDocumentDBApiPostgresHooks(void);
void UninstallDocumentDBApiPostgresHooks(void);
void InitializeDocumentDBBackgroundWorker(char *libraryName, char *gucPrefix,
										  char *extensionObjectPrefix);
void InitializeSharedMemoryHooks(void);
void InitializeBackgroundWorkerJobAllowedCommands(void);
void RegisterDocumentDBBackgroundWorkerJobs(void);
void DocumentDB_InstallBsonMemVTablesLocal(void);
#endif
