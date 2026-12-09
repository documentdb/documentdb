// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
/*-------------------------------------------------------------------------
 * documentdb_gateway_core/src/error.rs
 *
 *-------------------------------------------------------------------------
 */

use std::{backtrace::Backtrace, fmt::Display, io};

use bson::raw::ValueAccessError;
use deadpool_postgres::{BuildError, CreatePoolError, PoolError};
use openssl::error::ErrorStack;
use tokio_postgres::error::SqlState;

use crate::{
    postgres::conn_mgmt::StatementError,
    responses::{
        constant::{generic_internal_error_message, pg_returned_invalid_response_message},
        map_connection_level_sqlstate, postgres_sqlstate_to_i32, CustomPgDbError,
    },
};

include!(concat!(env!("OUT_DIR"), "/error_code_enum.rs"));
include!(concat!(
    env!("OUT_DIR"),
    "/postgres_error_logging_mapping.rs"
));

impl ErrorCode {
    /// Returns the HTTP status code for this error code.
    #[must_use]
    pub const fn http_status_code(self) -> u16 {
        match self {
            Self::AuthenticationFailed => 401,
            Self::Unauthorized => 403,
            Self::InternalError => 500,
            Self::ExceededTimeLimit => 408,
            Self::DuplicateKey => 409,
            _ => 400,
        }
    }
}

#[derive(Debug, PartialEq, Eq, strum_macros::AsRefStr, strum_macros::Display)]
pub enum ErrorKind {
    Io,
    Gateway,
    Postgres,
    Pool,
    RawBson,
    Ssl,
}

struct ErrorInner {
    kind: ErrorKind,
    error_code: ErrorCode,
    error_message_user: String,
    error_message_internal: Option<String>,
    source: Option<Box<dyn std::error::Error + Send + Sync>>,
    backtrace: Backtrace,
    replay_prohibited: bool,
}

pub struct DocumentDBError(Box<ErrorInner>);

impl DocumentDBError {
    #[must_use]
    pub fn kind(&self) -> &ErrorKind {
        &self.0.kind
    }

    #[must_use]
    pub const fn error_code(&self) -> ErrorCode {
        self.0.error_code
    }

    /// Prevents callers from replaying a request whose effects may already be committed.
    ///
    /// Retry policies must honor this even when the underlying error is transient.
    /// This does not change the error code or its source.
    #[must_use]
    pub fn prohibit_replay(mut self) -> Self {
        self.0.replay_prohibited = true;
        self
    }

    /// Whether the failed request must not be retried, regardless of its error code.
    #[must_use]
    pub const fn is_replay_prohibited(&self) -> bool {
        self.0.replay_prohibited
    }

    /// Returns the HTTP status code corresponding to this error's error code.
    #[must_use]
    pub const fn http_status_code(&self) -> u16 {
        self.0.error_code.http_status_code()
    }

    /// Returns the sub-status code derived from the underlying `PostgreSQL`
    /// `SqlState`, if one is available.
    #[must_use]
    pub fn sub_status_code(&self) -> Option<i32> {
        if let Some(db_error) = self.as_db_error() {
            return Some(postgres_sqlstate_to_i32(db_error.code()));
        }

        if let Some(custom) = self
            .0
            .source
            .as_ref()
            .and_then(|s| s.downcast_ref::<CustomPgDbError>())
        {
            return Some(postgres_sqlstate_to_i32(custom.status_code()));
        }

        None
    }

    #[must_use]
    pub fn error_message_user(&self) -> &str {
        &self.0.error_message_user
    }

    #[must_use]
    pub fn error_message_internal(&self) -> Option<&str> {
        self.0.error_message_internal.as_deref()
    }

    #[must_use]
    pub fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        self.0
            .source
            .as_deref()
            .map(|source| source as &(dyn std::error::Error + 'static))
    }

    #[must_use = "backtrace is captured for diagnostic purposes"]
    pub const fn backtrace(&self) -> &Backtrace {
        &self.0.backtrace
    }

    #[must_use]
    pub fn as_postgres_error(&self) -> Option<&tokio_postgres::Error> {
        self.0
            .source
            .as_ref()
            .and_then(|source| source.downcast_ref::<tokio_postgres::Error>())
    }

    #[must_use]
    pub fn as_db_error(&self) -> Option<&tokio_postgres::error::DbError> {
        self.as_postgres_error()
            .and_then(tokio_postgres::Error::as_db_error)
    }

    #[must_use]
    pub fn as_io_error(&self) -> Option<&std::io::Error> {
        self.0
            .source
            .as_ref()
            .and_then(|source| source.downcast_ref::<std::io::Error>())
    }

    #[must_use]
    pub fn postgres_io_error_kind(&self) -> Option<io::ErrorKind> {
        self.as_postgres_error().and_then(backend_io_error_kind)
    }

    #[must_use]
    pub fn as_pool_error(&self) -> Option<&PoolError> {
        self.0
            .source
            .as_ref()
            .and_then(|source| source.downcast_ref::<PoolError>())
    }

    pub(crate) fn new_documentdb_error(
        error_code: ErrorCode,
        error_message_user: String,
        error_message_internal: Option<String>,
        source: Option<Box<dyn std::error::Error + Send + Sync>>,
        kind: ErrorKind,
    ) -> Self {
        Self(Box::new(ErrorInner {
            error_code,
            error_message_user,
            error_message_internal,
            backtrace: Backtrace::capture(),
            source,
            kind,
            replay_prohibited: false,
        }))
    }

    #[must_use]
    pub fn from_mapped_postgres_error(
        code: ErrorCode,
        message: &str,
        error_message_internal: Option<&str>,
        pg_error: tokio_postgres::Error,
    ) -> Self {
        Self::new_documentdb_error(
            code,
            message.to_owned(),
            error_message_internal.map(std::borrow::ToOwned::to_owned),
            Some(Box::new(pg_error)),
            ErrorKind::Postgres,
        )
    }

    #[must_use]
    pub fn from_mapped_custom_postgres_error(
        code: ErrorCode,
        error_message_user: &str,
        error_message_internal: Option<&str>,
        custom_pg_db_error: CustomPgDbError,
    ) -> Self {
        Self::new_documentdb_error(
            code,
            error_message_user.to_owned(),
            error_message_internal.map(std::borrow::ToOwned::to_owned),
            Some(Box::new(custom_pg_db_error)),
            ErrorKind::Postgres,
        )
    }
    pub fn parse_failure<'a, E: std::fmt::Display>() -> impl Fn(E) -> Self + 'a {
        move |e| Self::bad_value(format!("Failed to parse: {e}"))
    }

    #[must_use]
    pub fn pg_response_empty() -> Self {
        Self::internal_error("PG returned no rows in response".to_owned())
    }

    #[must_use]
    pub fn pg_response_invalid(e: ValueAccessError) -> Self {
        Self::internal_error(pg_returned_invalid_response_message(e))
    }

    #[must_use]
    pub fn sasl_payload_invalid() -> Self {
        Self::authentication_failed("Sasl payload invalid.".to_owned())
    }

    /// Authentication and Authorization are two different mechansisms this method is provided
    /// to ensure a clear separation of these concerns and informs what kind of error message
    /// to return to the client.
    #[must_use]
    pub fn not_authenticated(error_message_user: String) -> Self {
        Self::unauthorized(error_message_user)
    }

    #[must_use]
    pub fn unauthorized(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::Unauthorized,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn authentication_failed(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::AuthenticationFailed,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn authentication_failed_internal_error(
        error_message_user: String,
        error_message_internal: &str,
    ) -> Self {
        Self::new_documentdb_error(
            ErrorCode::AuthenticationFailed,
            error_message_user,
            Some(format!(
                "[Authentication][InternalServerError] {error_message_internal}"
            )),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn bad_value(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::BadValue,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    /// A wire message that is larger than the protocol allows, in either
    /// direction. The message carries no request content, so it is safe to
    /// return to the client rather than hiding it behind an internal error.
    #[must_use]
    pub fn message_size_exceeded() -> Self {
        Self::documentdb_error(
            ErrorCode::InvalidLength,
            crate::protocol::MESSAGE_SIZE_EXCEEDED_ERROR.to_owned(),
        )
    }

    /// Reports a message over the pre-authentication size limit.
    ///
    /// Uses `BadValue`, the code for other invalid header lengths, rather than
    /// the `InvalidLength` of [`Self::message_size_exceeded`]: the length is
    /// rejected for the connection's authentication state, not for exceeding
    /// the maximum message size.
    #[must_use]
    pub fn pre_auth_message_size_exceeded() -> Self {
        Self::bad_value(crate::protocol::MESSAGE_SIZE_EXCEEDED_ERROR.to_owned())
    }

    #[must_use]
    pub fn internal_error(error_message_internal: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error_message_internal),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn type_mismatch(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::TypeMismatch,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn user_not_found(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::UserNotFound,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn role_not_found(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::RoleNotFound,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn duplicate_user(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::Location51003,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn duplicate_role(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::Location51002,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn reauthentication_required(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::ReauthenticationRequired,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[expect(
        clippy::self_named_constructors,
        reason = "need to refactor as a separate change"
    )]
    #[must_use]
    pub fn documentdb_error(error_code: ErrorCode, error_message_user: String) -> Self {
        Self::new_documentdb_error(
            error_code,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn error_with_loggable_message(
        code: ErrorCode,
        error_message_user: &str,
        error_message_internal: &str,
    ) -> Self {
        Self::new_documentdb_error(
            code,
            error_message_user.to_owned(),
            Some(error_message_internal.to_owned()),
            None,
            ErrorKind::Gateway,
        )
    }

    #[must_use]
    pub fn command_not_supported(error_message_user: String) -> Self {
        Self::new_documentdb_error(
            ErrorCode::CommandNotSupported,
            error_message_user.clone(),
            Some(error_message_user),
            None,
            ErrorKind::Gateway,
        )
    }
}

/// The result type for all methods that can return an error
pub type Result<T> = std::result::Result<T, DocumentDBError>;

impl From<io::Error> for DocumentDBError {
    fn from(error: io::Error) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            Some(Box::new(error)),
            ErrorKind::Io,
        )
    }
}

pub(crate) const fn is_connection_closed_error_kind(kind: io::ErrorKind) -> bool {
    matches!(
        kind,
        io::ErrorKind::UnexpectedEof
            | io::ErrorKind::BrokenPipe
            | io::ErrorKind::ConnectionReset
            | io::ErrorKind::ConnectionAborted
            | io::ErrorKind::NotConnected
            | io::ErrorKind::TimedOut
    )
}

pub(crate) const fn is_transient_backend_io_error(kind: io::ErrorKind) -> bool {
    is_connection_closed_error_kind(kind)
        || matches!(
            kind,
            io::ErrorKind::ConnectionRefused | io::ErrorKind::HostUnreachable
        )
}

pub(crate) fn backend_io_error_kind(error: &tokio_postgres::Error) -> Option<io::ErrorKind> {
    use std::error::Error;

    let mut source = error.source();
    while let Some(error) = source {
        if let Some(io_error) = error.downcast_ref::<io::Error>() {
            return Some(io_error.kind());
        }
        source = error.source();
    }

    None
}

impl From<tokio_postgres::Error> for DocumentDBError {
    fn from(error: tokio_postgres::Error) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            Some(Box::new(error)),
            ErrorKind::Postgres,
        )
    }
}

impl From<StatementError> for DocumentDBError {
    fn from(error: StatementError) -> Self {
        match error {
            StatementError::Postgres(e) => Self::from(e),
            StatementError::Timeout(duration) => Self::documentdb_error(
                ErrorCode::ExceededTimeLimit,
                format!("Statement timed out after {duration:?}"),
            ),
        }
    }
}

impl From<bson::raw::Error> for DocumentDBError {
    fn from(error: bson::raw::Error) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            None,
            ErrorKind::RawBson,
        )
    }
}

/// Maps a backend `SqlState` from a `PoolError` to the client-facing
/// `ErrorCode` and builds the corresponding error. `DISK_FULL` and
/// `INVALID_PASSWORD` are handled here directly because `pg.rs` intercepts
/// those two earlier via `from_known_external_error_code` and doesn't apply a
/// fixed message. The remaining recognized states defer to
/// `map_connection_level_sqlstate` so they can't drift from query-time
/// mapping; every other state keeps the generic `InternalError` code and the
/// provided `error_message`.
fn map_pool_db_error_code(
    state: &SqlState,
    error_message: String,
    source: Box<dyn std::error::Error + Send + Sync>,
) -> DocumentDBError {
    let (error_code, internal_message) = match *state {
        SqlState::DISK_FULL => (
            ErrorCode::OutOfDiskSpace,
            "The database disk is full".to_owned(),
        ),
        SqlState::TOO_MANY_CONNECTIONS => (
            ErrorCode::TooManyLogicalSessions,
            "There are too many open connections.".to_owned(),
        ),
        SqlState::CANNOT_CONNECT_NOW
        | SqlState::ADMIN_SHUTDOWN
        | SqlState::CRASH_SHUTDOWN
        | SqlState::DATABASE_DROPPED => (
            ErrorCode::ShutdownInProgress,
            "Request terminated due to shutdown on the server.".to_owned(),
        ),
        SqlState::CONNECTION_EXCEPTION
        | SqlState::CONNECTION_DOES_NOT_EXIST
        | SqlState::CONNECTION_FAILURE
        | SqlState::SQLCLIENT_UNABLE_TO_ESTABLISH_SQLCONNECTION
        | SqlState::SQLSERVER_REJECTED_ESTABLISHMENT_OF_SQLCONNECTION => (
            ErrorCode::HostUnreachable,
            "Could not establish a connection to the server.".to_owned(),
        ),
        SqlState::INVALID_PASSWORD => (ErrorCode::InvalidPassword, "Invalid password.".to_owned()),
        _ => match map_connection_level_sqlstate(state) {
            Some((code, message)) => (code, message.to_owned()),
            None => (ErrorCode::InternalError, error_message),
        },
    };

    DocumentDBError::new_documentdb_error(
        error_code,
        generic_internal_error_message().to_owned(),
        Some(internal_message),
        Some(source),
        ErrorKind::Pool,
    )
}

impl From<PoolError> for DocumentDBError {
    fn from(error: PoolError) -> Self {
        // Backend errors carrying a recognized SqlState (e.g. connection
        // exhaustion) and pool acquisition timeouts are remapped to more
        // specific ErrorCodes; all other pool errors keep InternalError.
        match error {
            PoolError::Backend(pg_error)
            | PoolError::PostCreateHook(deadpool_postgres::HookError::Backend(pg_error)) => {
                if let Some(db_error) = pg_error.as_db_error() {
                    let state = db_error.code().clone();
                    let error_message = format!("Pool error due to database error: {db_error}");
                    map_pool_db_error_code(&state, error_message, Box::new(pg_error))
                } else {
                    let is_connectivity_error = pg_error.is_closed()
                        || backend_io_error_kind(&pg_error)
                            .is_some_and(is_transient_backend_io_error);
                    let (error_code, error_message_user) = if is_connectivity_error {
                        (
                            ErrorCode::HostUnreachable,
                            "Could not establish a connection to the server.".to_owned(),
                        )
                    } else {
                        (
                            ErrorCode::InternalError,
                            generic_internal_error_message().to_owned(),
                        )
                    };

                    Self::new_documentdb_error(
                        error_code,
                        error_message_user,
                        Some(format!(
                            "Pool error due to generic postgres error: {pg_error}"
                        )),
                        Some(Box::new(pg_error)),
                        ErrorKind::Pool,
                    )
                }
            }
            timeout @ PoolError::Timeout(_) => {
                let internal_message = format!("Pool error: {timeout}");
                Self::new_documentdb_error(
                    ErrorCode::ExceededTimeLimit,
                    "Timed out while acquiring a database connection.".to_owned(),
                    Some(internal_message),
                    Some(Box::new(timeout)),
                    ErrorKind::Pool,
                )
            }
            other => Self::new_documentdb_error(
                ErrorCode::InternalError,
                generic_internal_error_message().to_owned(),
                Some(format!("Pool error: {other}")),
                Some(Box::new(other)),
                ErrorKind::Pool,
            ),
        }
    }
}

impl From<CreatePoolError> for DocumentDBError {
    fn from(error: CreatePoolError) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            None,
            ErrorKind::Pool,
        )
    }
}

impl From<BuildError> for DocumentDBError {
    fn from(error: BuildError) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            None,
            ErrorKind::Pool,
        )
    }
}

impl From<ErrorStack> for DocumentDBError {
    fn from(error: ErrorStack) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            None,
            ErrorKind::Ssl,
        )
    }
}

impl From<openssl::ssl::Error> for DocumentDBError {
    fn from(error: openssl::ssl::Error) -> Self {
        Self::new_documentdb_error(
            ErrorCode::InternalError,
            generic_internal_error_message().to_owned(),
            Some(error.to_string()),
            None,
            ErrorKind::Ssl,
        )
    }
}

// Please keep this output PII free.
impl Display for DocumentDBError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        fmt_error_kind_pii_safe(self, f)
    }
}

// Debug delegates to Display intentionally: we must not derive Debug because some variants
// contain PII. Display is already PII-safe,
// so reusing it here satisfies Debug bounds.
impl std::fmt::Debug for DocumentDBError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        Display::fmt(self, f)
    }
}

fn fmt_error_kind_pii_safe(
    error: &DocumentDBError,
    f: &mut std::fmt::Formatter<'_>,
) -> std::fmt::Result {
    let kind = error.kind();
    let error_code = error.error_code();
    let error_message_internal = error
        .error_message_internal()
        .unwrap_or("no_internal_message");
    if let Some(db_error) = error.as_db_error() {
        write!(
            f,
            "Request failed with kind {kind}, code {error_code}, error_message_internal: {error_message_internal}, db_error_code: {}, db_error_hint: {}, db_error_file: {}, db_error_line: {}",
            db_error.code().code(),
            db_error.hint().unwrap_or_default(),
            db_error.file().unwrap_or("not_found"),
            db_error.line().unwrap_or_default()
        )
    } else {
        write!(
            f,
            "Request failed with kind {kind}, code {error_code}, error_message_internal: {error_message_internal}"
        )
    }
}

impl std::error::Error for DocumentDBError {}

#[cfg(test)]
mod tests {
    use deadpool::managed::TimeoutType;

    use super::*;

    /// Non-backend `PoolError` variants other than timeouts take the "other"
    /// branch, which must produce a PII-safe generic user message, a diagnostic
    /// internal message, and preserve the original `PoolError` as the source so
    /// retry logic can downcast via `as_pool_error`.
    fn assert_other_branch(pool_error: PoolError) {
        let expected_internal = format!("Pool error: {pool_error}");
        let error = DocumentDBError::from(pool_error);

        assert_eq!(error.error_code(), ErrorCode::InternalError);
        assert_eq!(*error.kind(), ErrorKind::Pool);
        assert_eq!(error.error_message_user(), generic_internal_error_message());
        assert_eq!(
            error.error_message_internal(),
            Some(expected_internal.as_str())
        );
        assert!(
            error.as_pool_error().is_some(),
            "source should downcast back to PoolError"
        );
    }

    /// Pool acquisition timeouts must surface as `ExceededTimeLimit` while
    /// preserving the diagnostic and source used by retry classification.
    fn assert_timeout_branch(pool_error: PoolError) {
        let expected_internal = format!("Pool error: {pool_error}");
        let error = DocumentDBError::from(pool_error);

        assert_eq!(error.error_code(), ErrorCode::ExceededTimeLimit);
        assert_eq!(*error.kind(), ErrorKind::Pool);
        assert_eq!(
            error.error_message_user(),
            "Timed out while acquiring a database connection."
        );
        assert_eq!(
            error.error_message_internal(),
            Some(expected_internal.as_str())
        );
        assert!(
            error.as_pool_error().is_some(),
            "source should downcast back to PoolError"
        );
    }

    #[test]
    fn from_pool_error_closed_uses_other_branch() {
        assert_other_branch(PoolError::Closed);
    }

    #[test]
    fn from_pool_error_no_runtime_uses_other_branch() {
        assert_other_branch(PoolError::NoRuntimeSpecified);
    }

    #[test]
    fn from_pool_error_wait_timeout_maps_to_exceeded_time_limit() {
        assert_timeout_branch(PoolError::Timeout(TimeoutType::Wait));
    }

    #[test]
    fn from_pool_error_create_timeout_maps_to_exceeded_time_limit() {
        assert_timeout_branch(PoolError::Timeout(TimeoutType::Create));
    }

    #[test]
    fn from_pool_error_recycle_timeout_maps_to_exceeded_time_limit() {
        assert_timeout_branch(PoolError::Timeout(TimeoutType::Recycle));
    }

    /// A recognized connection-exhaustion `SqlState` is remapped to
    /// `TooManyLogicalSessions` with a fixed override message, while the
    /// provided source is preserved and the user message stays PII-safe.
    #[test]
    fn map_pool_db_error_code_maps_too_many_connections() {
        let source = Box::new(std::io::Error::other("backend detail"));
        let error = map_pool_db_error_code(
            &SqlState::TOO_MANY_CONNECTIONS,
            "backend detail".to_owned(),
            source,
        );

        assert_eq!(error.error_code(), ErrorCode::TooManyLogicalSessions);
        assert_eq!(*error.kind(), ErrorKind::Pool);
        assert_eq!(error.error_message_user(), generic_internal_error_message());
        assert_eq!(
            error.error_message_internal(),
            Some("There are too many open connections.")
        );
    }

    #[test]
    fn map_pool_db_error_code_maps_known_states() {
        for (state, expected_code, expected_message) in [
            (
                &SqlState::DISK_FULL,
                ErrorCode::OutOfDiskSpace,
                "The database disk is full",
            ),
            (
                &SqlState::OUT_OF_MEMORY,
                ErrorCode::ExceededMemoryLimit,
                "Exceeded available memory on the server.",
            ),
            (
                &SqlState::INSUFFICIENT_RESOURCES,
                ErrorCode::ExceededMemoryLimit,
                "Exceeded available resources on the server.",
            ),
            (
                &SqlState::CANNOT_CONNECT_NOW,
                ErrorCode::ShutdownInProgress,
                "Request terminated due to shutdown on the server.",
            ),
            (
                &SqlState::ADMIN_SHUTDOWN,
                ErrorCode::ShutdownInProgress,
                "Request terminated due to shutdown on the server.",
            ),
            (
                &SqlState::CRASH_SHUTDOWN,
                ErrorCode::ShutdownInProgress,
                "Request terminated due to shutdown on the server.",
            ),
            (
                &SqlState::DATABASE_DROPPED,
                ErrorCode::ShutdownInProgress,
                "Request terminated due to shutdown on the server.",
            ),
            (
                &SqlState::CONNECTION_EXCEPTION,
                ErrorCode::HostUnreachable,
                "Could not establish a connection to the server.",
            ),
            (
                &SqlState::CONNECTION_DOES_NOT_EXIST,
                ErrorCode::HostUnreachable,
                "Could not establish a connection to the server.",
            ),
            (
                &SqlState::CONNECTION_FAILURE,
                ErrorCode::HostUnreachable,
                "Could not establish a connection to the server.",
            ),
            (
                &SqlState::SQLCLIENT_UNABLE_TO_ESTABLISH_SQLCONNECTION,
                ErrorCode::HostUnreachable,
                "Could not establish a connection to the server.",
            ),
            (
                &SqlState::SQLSERVER_REJECTED_ESTABLISHMENT_OF_SQLCONNECTION,
                ErrorCode::HostUnreachable,
                "Could not establish a connection to the server.",
            ),
            (
                &SqlState::INVALID_PASSWORD,
                ErrorCode::InvalidPassword,
                "Invalid password.",
            ),
            (
                &SqlState::INSUFFICIENT_PRIVILEGE,
                ErrorCode::Unauthorized,
                "User is not authorized to perform this action",
            ),
        ] {
            let source = Box::new(std::io::Error::other("backend detail"));
            let error = map_pool_db_error_code(state, "backend detail".to_owned(), source);

            assert_eq!(error.error_code(), expected_code);
            assert_eq!(*error.kind(), ErrorKind::Pool);
            assert_eq!(error.error_message_user(), generic_internal_error_message());
            assert_eq!(error.error_message_internal(), Some(expected_message));
        }
    }

    /// Any other `SqlState` keeps the generic `InternalError` code and passes
    /// the supplied diagnostic message through unchanged.
    #[test]
    fn map_pool_db_error_code_maps_other_states_to_internal_error() {
        let source = Box::new(std::io::Error::other("backend detail"));
        let error =
            map_pool_db_error_code(&SqlState::SYNTAX_ERROR, "backend detail".to_owned(), source);

        assert_eq!(error.error_code(), ErrorCode::InternalError);
        assert_eq!(*error.kind(), ErrorKind::Pool);
        assert_eq!(error.error_message_user(), generic_internal_error_message());
        assert_eq!(error.error_message_internal(), Some("backend detail"));
    }
}
