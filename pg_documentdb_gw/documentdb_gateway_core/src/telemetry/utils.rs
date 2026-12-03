/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/telemetry/utils.rs
 *
 *-------------------------------------------------------------------------
 */

use crate::{error::DocumentDBError, requests::RequestObservation};

pub const NANOS_PER_MILLISECOND: u64 = 1_000_000;
pub const UNKNOWN: &str = "unknown";
const EMPTY_SAFE_OPERATION_NAME: &str = "<empty>";

/// Converts nanoseconds to milliseconds.
#[must_use]
#[inline]
pub const fn ns_to_ms(ns: u64) -> u64 {
    ns / NANOS_PER_MILLISECOND
}

/// Returns the [`DocumentDBError`] error code as an `i32`, or `0` on success.
#[must_use]
pub const fn get_error_code_i32(error: Option<&DocumentDBError>) -> i32 {
    match error {
        None => 0,
        Some(e) => e.error_code() as i32,
    }
}

/// Returns the HTTP status code for telemetry: `200` on success, or the
/// error's [`DocumentDBError::http_status_code`] on failure.
#[must_use]
pub const fn get_status_code_u16(error: Option<&DocumentDBError>) -> u16 {
    match error {
        None => 200,
        Some(e) => e.http_status_code(),
    }
}

/// Returns a safe operation name for telemetry dimensions.
///
/// If request context is missing, this returns `"unknown"`.
/// If the operation name resolves to an empty string, this returns `"<empty>"`.
#[must_use]
pub fn get_safe_operation_name(request: Option<RequestObservation<'_, '_>>) -> String {
    let operation_name =
        request.map_or_else(|| UNKNOWN.to_owned(), RequestObservation::operation_name);

    if operation_name.is_empty() {
        EMPTY_SAFE_OPERATION_NAME.to_owned()
    } else {
        operation_name
    }
}

/// Returns the database dimension or `"unknown"` when no request database is available.
#[must_use]
pub fn get_database_name_or_unknown<'request>(
    request: Option<RequestObservation<'request, '_>>,
) -> &'request str {
    request
        .and_then(RequestObservation::database)
        .unwrap_or(UNKNOWN)
}

/// Returns the collection dimension or an empty string when no collection is available.
#[must_use]
pub fn get_collection_name_or_empty<'request>(
    request: Option<RequestObservation<'request, '_>>,
) -> &'request str {
    request
        .and_then(RequestObservation::collection)
        .unwrap_or("")
}

#[cfg(test)]
mod tests {
    use crate::{
        error::{DocumentDBError, ErrorCode},
        telemetry::utils::get_status_code_u16,
    };

    #[test]
    fn telemetry_status_uses_error_code_http_status_mapping() {
        let auth_failed =
            DocumentDBError::documentdb_error(ErrorCode::AuthenticationFailed, String::new());
        let unauthorized =
            DocumentDBError::documentdb_error(ErrorCode::Unauthorized, String::new());

        assert_eq!(get_status_code_u16(Some(&auth_failed)), 401);
        assert_eq!(get_status_code_u16(Some(&unauthorized)), 403);
    }
}
