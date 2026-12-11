/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * include/commands/diagnostic_commands.h
 *
 * Exports for the diagnostic commands.
 *
 *-------------------------------------------------------------------------
 */

#ifndef DIAGNOSTIC_COMMANDS_H
#define DIAGNOSTIC_COMMANDS_H

extern Datum current_op(pgbson *commandSpec);
extern Datum command_server_status(PG_FUNCTION_ARGS);

#endif
