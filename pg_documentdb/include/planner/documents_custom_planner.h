/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/planner/documents_custom_planner.h
 *
 * Custom planning for Document APIs
 *
 *-------------------------------------------------------------------------
 */

#ifndef DOCUMENTS_CUSTOM_PLANNER_H
#define DOCUMENTS_CUSTOM_PLANNER_H

PlannedStmt * TryCreatePointReadPlan(Query *query);

int GetDynamicCursorCursorOptions(bool allowFastPlan);
#endif
