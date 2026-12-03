// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

/*-------------------------------------------------------------------------
 * documentdb_gateway_core/src/service/connection_loop/mod.rs
 *
 *-------------------------------------------------------------------------
 */

//! Per-connection request loop with read-ahead and request lifecycle handling.

mod error_reply;
mod read_ahead;
mod request_execution;
mod request_pipeline;
mod response_policy;
mod routing;
mod stream_driver;
mod writer;

pub use request_pipeline::process_request_message;
pub use routing::{DefaultRequestRouter, RequestAuthenticationResult, RequestRouter};
pub use stream_driver::handle_stream;
