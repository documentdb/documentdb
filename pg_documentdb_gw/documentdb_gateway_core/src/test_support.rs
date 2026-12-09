// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

//! Fixtures and conversion helpers for downstream test suites; not enabled by default.

use bson::RawDocumentBuf;

pub use crate::testing::{
    test_connection_context, test_connection_context_with_authentication_manager, test_postgres_row,
};
use crate::{error::Result, explain::Verbosity, postgres::QueryCatalog, requests::RequestType};

/// Converts a saved backend plan into the explain response's planner and execution fields.
///
/// # Errors
///
/// Returns an error if the plan cannot be deserialized.
///
/// # Panics
///
/// Panics if the supplied plan array is empty.
pub fn explain_from_plan(
    explain_content: serde_json::Value,
    database: &str,
    collection: &str,
    request_type: RequestType,
    query_base: &str,
    verbosity: Verbosity,
    query_catalog: &QueryCatalog,
) -> Result<RawDocumentBuf> {
    crate::explain::transform_explain(
        explain_content,
        database,
        collection,
        request_type,
        query_base,
        verbosity,
        query_catalog,
    )
    .map(|(document, _, _, _)| document)
}
