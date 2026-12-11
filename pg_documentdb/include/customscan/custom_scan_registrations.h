/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/customscan/custom_scan_registrations.h
 *
 *  Implementation of a custom scan plan.
 *
 *-------------------------------------------------------------------------
 */

#ifndef CUSTOM_SCAN_REGISTRATION_H
#define CUSTOM_SCAN_REGISTRATION_H

void RegisterScanNodes(void);
void RegisterQueryScanNodes(void);
void RegisterExplainScanNodes(void);
void RegisterDynamicCursorScanNodes(void);
void RegisterDistinctScanNodes(void);
void RegisterReservoirSampleScanNodes(void);
void RegisterTidDedupScanNodes(void);
void RegisterRumIndexOnlyScanNodes(void);

void ResetQueryTextData(void);

#endif
