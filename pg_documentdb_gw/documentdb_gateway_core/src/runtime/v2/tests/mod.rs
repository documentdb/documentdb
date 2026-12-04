/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * documentdb_gateway_core/src/runtime/v2/tests/mod.rs
 *
 *-------------------------------------------------------------------------
 */

//! Tests the runtime protocol, buffering, connections, and transports.

mod body;
mod connection;
mod protocol;
pub(super) mod support;
mod transport;
