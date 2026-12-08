// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

/*-------------------------------------------------------------------------
 * documentdb_gateway_core/src/postgres/data_client.rs
 *
 *-------------------------------------------------------------------------
 */

use std::{future::Future, sync::Arc};

use async_trait::async_trait;
use bson::{rawdoc, RawBsonRef, RawDocument};
use tokio::time::{Duration, Instant};
use tokio_postgres::Row;

use crate::{
    auth::UserAuthState,
    configuration::DynamicConfiguration,
    context::{ConnectionContext, Cursor, RequestContext, ServiceContext},
    error::{DocumentDBError, ErrorCode, Result},
    explain::Verbosity,
    postgres::{
        conn_mgmt::{
            command_deadline_for, run_request_with_retries, Connection, ConnectionPool,
            ConnectionSource, PoolConnection, PullConnection, QueryOptions, RequestOptions,
            StatementError,
        },
        PgDocument,
    },
    requests::ExplainTarget,
    responses::{PgResponse, Response},
};

/// Reads a cluster-wide privilege without duplicating role membership rules.
fn response_grants_cluster_action(response: &RawDocument, required_action: &str) -> Result<bool> {
    let invalid_response = || {
        crate::error::DocumentDBError::internal_error(
            "Unable to resolve termination privileges.".to_owned(),
        )
    };
    let privileges = response
        .get_document("authInfo")
        .map_err(|_error| invalid_response())?
        .get_array("authenticatedUserPrivileges")
        .map_err(|_error| invalid_response())?;
    for privilege in privileges {
        let privilege = privilege.map_err(|_error| invalid_response())?;
        let privilege = privilege.as_document().ok_or_else(invalid_response)?;
        let resource = privilege
            .get_document("resource")
            .map_err(|_error| invalid_response())?;
        let is_cluster = match resource
            .get("cluster")
            .map_err(|_error| invalid_response())?
        {
            Some(RawBsonRef::Boolean(value)) => value,
            None => false,
            Some(_) => return Err(invalid_response()),
        };
        let actions = privilege
            .get_array("actions")
            .map_err(|_error| invalid_response())?;
        for action in actions {
            let action = action.map_err(|_error| invalid_response())?;
            let action = action.as_str().ok_or_else(invalid_response)?;
            if is_cluster && action == required_action {
                return Ok(true);
            }
        }
    }
    Ok(false)
}

/// Builds the privileged `connectionStatus` request used to resolve the
/// caller's privileges.
///
/// Enables `showPrivileges` and targets the `admin` authentication database so
/// the backend admin-database check is satisfied.
#[must_use]
pub fn privileged_connection_status_request() -> bson::RawDocumentBuf {
    rawdoc! {
        "connectionStatus": 1_i32,
        "showPrivileges": true,
        "$db": "admin",
    }
}

#[async_trait]
pub trait PgDataClient: Send + Sync {
    /// Creates a new client authorized with the given [`UserAuthState`].
    ///
    /// # Errors
    /// Returns an error if the client cannot be constructed (e.g. missing
    /// connection pool for the authorized user).
    fn new_authorized(
        service_context: &ServiceContext,
        authorization: &UserAuthState,
    ) -> Result<Self>
    where
        Self: Sized;

    /// Creates a new client for unauthenticated operations.
    ///
    /// # Errors
    /// Returns an error if the client cannot be constructed.
    fn new_unauthorized(service_context: &ServiceContext) -> Result<Self>
    where
        Self: Sized;

    fn service_context(&self) -> &ServiceContext;

    async fn acquire_pool_connection(&self) -> Result<PoolConnection>;

    async fn pull_connection_with_transaction(&self, in_transaction: bool) -> Result<Connection> {
        let pool_connection = self.acquire_pool_connection().await?;

        // Mirror the pool's deadline when one is available; otherwise derive it
        // from the same configuration the pool would have used, so a connection
        // built without a pool is never left without a client-side bound.
        let command_deadline = self.connection_pool().map_or_else(
            |_| command_deadline_for(self.dynamic_configuration().as_ref()),
            ConnectionPool::command_deadline,
        );

        Ok(Connection::new(
            pool_connection,
            in_transaction,
            command_deadline,
        ))
    }

    /// Returns the underlying connection pool.
    ///
    /// # Errors
    /// Returns an error if no pool is available for this client.
    fn connection_pool(&self) -> Result<&ConnectionPool>;

    /// Returns the maximum request timeout for data operations.
    fn max_request_timeout(&self) -> Duration {
        Duration::from_secs(self.dynamic_configuration().max_request_timeout_sec())
    }

    /// The configuration this client reads. Every other method here goes through
    /// it, so a client that must answer differently from the process overrides
    /// this one method rather than each of them.
    fn dynamic_configuration(&self) -> Arc<dyn DynamicConfiguration> {
        self.service_context().dynamic_configuration()
    }

    fn request_options(&self, command_timeout_ms: Option<u64>) -> RequestOptions {
        RequestOptions::new(
            self.dynamic_configuration().is_replica_cluster(),
            command_timeout_ms,
        )
    }

    async fn execute_aggregate(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_coll_stats(
        &self,
        request_context: &RequestContext<'_>,
        scale: f64,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_count_query(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_create_collection(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_create_indexes(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Vec<Row>>;

    async fn execute_wait_for_index(
        &self,
        request_context: &RequestContext<'_>,
        index_build_id: &PgDocument<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Vec<Row>>;

    async fn execute_delete(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        enable_write_procedures: bool,
    ) -> Result<Vec<Row>>;

    async fn execute_delete_when_readonly(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Vec<Row>>;

    async fn execute_distinct_query(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_drop_collection(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        collection: &str,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_drop_collection_when_readonly(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        collection: &str,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_drop_database(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_drop_database_when_readonly(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_explain(
        &self,
        request_context: &RequestContext<'_>,
        explain_target: &ExplainTarget<'_>,
        query_base: &str,
        verbosity: Verbosity,
        connection_context: &ConnectionContext,
    ) -> Result<(Option<serde_json::Value>, String)>;

    async fn execute_find(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_find_and_modify(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_cursor_get_more(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        cursor: &Cursor,
        pull_connection: PullConnection,
        connection_context: &ConnectionContext,
    ) -> Result<Vec<Row>>;

    async fn execute_insert(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        enable_write_procedures: bool,
        enable_write_procedures_with_batch_commit: bool,
    ) -> Result<Vec<Row>>;

    async fn execute_list_collections(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_list_databases(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_list_indexes(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_update(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        enable_write_procedures: bool,
        enable_write_procedures_with_batch_commit: bool,
    ) -> Result<Vec<Row>>;

    async fn execute_validate(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_drop_indexes(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<PgResponse>;

    async fn execute_shard_collection(
        &self,
        request_context: &RequestContext<'_>,
        db: &str,
        collection: &str,
        key: &RawDocument,
        reshard: bool,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_reindex(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_current_op(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_kill_op(
        &self,
        request_context: &RequestContext<'_>,
        operation_id: &str,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_coll_mod(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_get_parameter(
        &self,
        request_context: &RequestContext<'_>,
        all: bool,
        show_details: bool,
        params: Vec<String>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    /// Dispatches a custom action using its unmodified command specification.
    ///
    /// # Errors
    /// Returns an error if authorization, dispatch, or backend execution fails.
    async fn execute_custom_action(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    /// Returns `None` when the deployed schema does not expose server status.
    ///
    /// # Errors
    /// Returns an error if backend execution fails.
    async fn execute_server_status(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        additional_info: &RawDocument,
    ) -> Result<Option<Response>>;

    async fn execute_db_stats(
        &self,
        request_context: &RequestContext<'_>,
        scale: f64,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_rename_collection(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Vec<Row>>;

    async fn execute_create_user(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_drop_user(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_update_user(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_users_info(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_connection_status(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_compact(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_kill_cursors(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        cursor_ids: &[i64],
    ) -> Result<Response>;

    async fn execute_create_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_update_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_drop_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_roles_info(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_grant_roles_to_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_grant_privileges_to_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_grant_roles_to_user(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_revoke_roles_from_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_revoke_privileges_from_role(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_revoke_roles_from_user(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    // TODO: This is a temporary solution to get the index build ID from the create indexes response.
    // it's a processing logic, not a data client logic, but for sake of simplicity, we put it here.
    // It should be refactored later to a more appropriate place related to the processing
    /// # Errors
    /// Returns error if the operation fails.
    fn get_index_build_id<'a>(&self, index_response: &'a PgResponse) -> Result<PgDocument<'a>>;

    async fn execute_unshard_collection(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<()>;

    async fn execute_get_shard_map(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_list_shards(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_balancer_start(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_balancer_status(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_balancer_stop(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_move_collection(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    async fn execute_create_search_indexes(
        &self,
        _request_context: &RequestContext<'_>,
        _connection_context: &ConnectionContext,
    ) -> Result<(bool, PgResponse)> {
        Err(crate::error::DocumentDBError::documentdb_error(
            crate::error::ErrorCode::CommandNotSupported,
            "Command 'createSearchIndexes' not supported.".to_owned(),
        ))
    }

    async fn execute_wait_for_search_index(
        &self,
        _request_context: &RequestContext<'_>,
        _index_build_id: &PgDocument<'_>,
        _connection_context: &ConnectionContext,
    ) -> Result<(bool, bool, PgResponse)> {
        Err(crate::error::DocumentDBError::documentdb_error(
            crate::error::ErrorCode::CommandNotSupported,
            "Command 'createSearchIndexes' not supported.".to_owned(),
        ))
    }

    /// Unified query execution that resolves a connection and dispatches to
    /// the retry loop.
    async fn run_query<T, F, Fut>(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        pull_connection: PullConnection,
        query_options: QueryOptions,
        run_func: F,
    ) -> Result<T>
    where
        T: Send,
        F: Fn(Arc<Connection>) -> Fut + Send + Sync,
        Fut: Future<Output = std::result::Result<T, StatementError>> + Send,
    {
        run_query_with_default_source(
            self,
            request_context,
            connection_context,
            pull_connection,
            query_options,
            run_func,
        )
        .await
    }

    /// Returns whether the authenticated caller holds the cluster-wide
    /// `killAnySession` privilege, which authorizes terminating sessions the
    /// caller does not own.
    ///
    /// The privilege is resolved from the backend `connectionStatus` response
    /// so that the gateway does not maintain its own copy of the role model.
    /// The backend round-trip is delegated to
    /// [`PgDataClient::execute_privileged_connection_status`] so each data
    /// client uses its own connection-status dispatcher.
    ///
    /// # Errors
    ///
    /// Returns an error if the backend privilege lookup fails.
    async fn caller_holds_kill_any_session(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<bool> {
        let response = self
            .execute_privileged_connection_status(request_context, connection_context)
            .await?;
        response_grants_cluster_action(response.as_raw_document()?, "killAnySession")
    }

    /// Resolves the caller's cluster-wide `killAnyCursor` privilege from the backend.
    ///
    /// # Errors
    /// Returns an error if privilege lookup fails or its response is malformed.
    async fn caller_holds_kill_any_cursor(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<bool> {
        let response = self
            .execute_privileged_connection_status(request_context, connection_context)
            .await?;
        response_grants_cluster_action(response.as_raw_document()?, "killAnyCursor")
    }

    /// Runs `connectionStatus` with `showPrivileges` enabled and returns the
    /// backend response, so the caller's authenticated privileges can be
    /// inspected.
    ///
    /// Implementations must dispatch the request through their own
    /// connection-status query so the correct bind parameters and
    /// authentication database are supplied.
    ///
    /// # Errors
    ///
    /// Returns an error if the backend query fails.
    async fn execute_privileged_connection_status(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
    ) -> Result<Response>;

    /// Runs a cursor-returning query: executes the closure, wraps in
    /// `PgResponse`, and saves cursor state if a continuation is present.
    async fn run_cursor_query<F, Fut>(
        &self,
        request_context: &RequestContext<'_>,
        connection_context: &ConnectionContext,
        query_options: QueryOptions,
        run_func: F,
    ) -> Result<Response>
    where
        F: Fn(Arc<Connection>) -> Fut + Send + Sync,
        Fut: Future<Output = std::result::Result<(Vec<Row>, Arc<Connection>), StatementError>>
            + Send,
    {
        let (rows, connection) = self
            .run_query(
                request_context,
                connection_context,
                PullConnection::PoolOrTransaction,
                query_options,
                run_func,
            )
            .await?;
        let response = PgResponse::new(rows);

        // Save cursor state after a first-page query if the response contains a continuation.
        if let Some((persist, cursor)) = response.get_cursor()? {
            let connection = persist.then_some(connection);

            // Surface the backend cursor id for diagnostics: find/aggregate first pages
            // open a cursor here when the result spans multiple batches. The same request
            // tracker instance is read back at telemetry-emission time.
            request_context
                .tracker
                .set_cursor_id(cursor.cursor_id.into());

            let dynamic_config = self.dynamic_configuration();

            let cursor_timeout = Duration::from_secs(if connection.is_none() {
                dynamic_config.stateless_cursor_idle_timeout_sec()
            } else {
                dynamic_config.default_cursor_idle_timeout_sec()
            });

            let request = request_context.request();
            let lsid = request.lsid().cloned();
            let transaction_number = request
                .transaction_info()
                .map(|txn_info| txn_info.transaction_number);

            connection_context.add_cursor(
                connection,
                cursor,
                request.db(),
                request.collection()?,
                cursor_timeout,
                lsid,
                transaction_number,
                connection_context.user().principal()?,
            );
        }

        Ok(Response::Pg(response))
    }
}

/// Runs a query with default source selection and deadline handling.
///
/// Trait overrides can delegate here without recursively calling themselves.
/// This uses the client's pool, configuration and request options, and preserves
/// retained transaction/cursor ownership before invoking the normal retry path.
/// Request authentication remains the caller's responsibility.
///
/// # Errors
/// Returns source-resolution or terminal execution errors.
pub async fn run_query_with_default_source<D, T, F, Fut>(
    client: &D,
    request_context: &RequestContext<'_>,
    connection_context: &ConnectionContext,
    pull_connection: PullConnection,
    query_options: QueryOptions,
    run_func: F,
) -> Result<T>
where
    D: PgDataClient + ?Sized,
    T: Send,
    F: Fn(Arc<Connection>) -> Fut + Send + Sync,
    Fut: Future<Output = std::result::Result<T, StatementError>> + Send,
{
    let source = resolve_connection_source(client, connection_context, pull_connection)?;
    let command_timeout_ms = bounded_by_deadline(
        request_context
            .request()
            .max_time_ms()
            .map(i64::cast_unsigned),
        request_context.deadline(),
    );
    let request_options = client.request_options(command_timeout_ms);
    let configuration = client.dynamic_configuration();

    run_request_with_retries(
        source,
        query_options,
        request_options,
        client.max_request_timeout(),
        configuration.as_ref(),
        request_context,
        run_func,
    )
    .await
}

/// Resolves a retained transaction/cursor connection or the client's pool.
///
/// Transactions take precedence over the requested source. A missing transaction
/// connection must not fall back to executing outside that transaction.
///
/// # Errors
/// Returns an authorization, missing-transaction or pool-resolution error.
pub fn resolve_connection_source<'a, D>(
    client: &'a D,
    connection_context: &ConnectionContext,
    pull_connection: PullConnection,
) -> Result<ConnectionSource<'a>>
where
    D: PgDataClient + ?Sized,
{
    if let Some((lsid, _)) = connection_context.transaction.as_ref() {
        let caller = connection_context.user().principal()?;
        return if let Some(connection) = client
            .service_context()
            .transaction_store()
            .get_connection(lsid, caller)
        {
            Ok(ConnectionSource::Transaction(connection))
        } else {
            Err(DocumentDBError::documentdb_error(
                ErrorCode::NoSuchTransaction,
                "No transaction is active for this session".to_owned(),
            ))
        };
    }

    match pull_connection {
        PullConnection::Cursor(connection) => Ok(ConnectionSource::Cursor(connection)),
        PullConnection::PoolOrTransaction => Ok(ConnectionSource::Pool(client.connection_pool()?)),
    }
}

/// Bounds a requested timeout by what remains of a deadline.
///
/// A requested `None` means unbounded, so the deadline replaces it rather than
/// being ignored.
#[must_use]
pub fn bounded_by_deadline(requested_ms: Option<u64>, deadline: Option<Instant>) -> Option<u64> {
    let Some(deadline) = deadline else {
        return requested_ms;
    };

    let remaining = deadline.saturating_duration_since(Instant::now());
    let remaining_ms = u64::try_from(remaining.as_millis()).unwrap_or(u64::MAX);

    Some(requested_ms.map_or(remaining_ms, |requested| requested.min(remaining_ms)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{
        context::{LogicalSessionId, TransactionNumber},
        postgres::DocumentDBDataClient,
        requests::{
            request_tracker::RequestTracker, RequestExecutionMode, RequestType, WireRequest,
        },
        security::principal::Principal,
        testing::{test_connection_context, TestDynamicConfiguration},
    };

    #[tokio::test]
    async fn missing_transaction_connection_does_not_fall_back_to_pool() {
        let mut connection_context =
            test_connection_context(false, Arc::new(TestDynamicConfiguration::default()), None)
                .await;
        connection_context.set_user(UserAuthState::authenticated(
            "TEST",
            Principal::new("caller", 1),
            None,
            None,
        ));
        // The transaction may expire after request validation but before dispatch.
        connection_context.transaction =
            Some((LogicalSessionId::new(vec![1]), TransactionNumber::new(1)));
        let client = DocumentDBDataClient::new_unauthorized(&connection_context.service_context)
            .expect("client should initialize");
        let request = WireRequest::from_owned_command_document(
            RequestType::Ping,
            RequestExecutionMode::Normal,
            None,
            rawdoc! { "ping": 1, "$db": "admin" },
            None,
        )
        .expect("request should parse");
        let tracker = RequestTracker::new();
        let context = RequestContext::new("", &request, &tracker);

        let error = client
            .run_query::<(), _, _>(
                &context,
                &connection_context,
                PullConnection::PoolOrTransaction,
                QueryOptions::default(),
                |_| async { panic!("a lost transaction must not execute a command") },
            )
            .await
            .expect_err("a lost transaction must not acquire a pooled connection");

        assert_eq!(error.error_code(), ErrorCode::NoSuchTransaction);
    }

    #[test]
    fn cursor_privilege_requires_the_cluster_resource_and_exact_action() {
        for (resource, action, expected) in [
            (rawdoc! { "cluster": true }, "killAnyCursor", true),
            (rawdoc! { "cluster": false }, "killAnyCursor", false),
            (
                rawdoc! { "db": "", "collection": "" },
                "killAnyCursor",
                false,
            ),
            (rawdoc! { "cluster": true }, "killAnySession", false),
        ] {
            let response = rawdoc! {
                "ok": 1.0,
                "authInfo": {
                    "authenticatedUserPrivileges": [
                        { "resource": resource, "actions": [action] }
                    ]
                }
            };
            assert_eq!(
                response_grants_cluster_action(&response, "killAnyCursor").unwrap(),
                expected
            );
            assert_eq!(
                response_grants_cluster_action(&response, "killAnySession").unwrap(),
                action == "killAnySession"
            );
        }
        let response = rawdoc! { "authInfo": { "authenticatedUserPrivileges": [] } };
        assert!(!response_grants_cluster_action(&response, "killAnyCursor").unwrap());
        response_grants_cluster_action(&rawdoc! { "ok": 1.0 }, "killAnyCursor")
            .expect_err("missing privileges must fail");
        response_grants_cluster_action(
            &rawdoc! { "authInfo": { "authenticatedUserPrivileges": "invalid" } },
            "killAnyCursor",
        )
        .expect_err("invalid privilege arrays must fail");
        response_grants_cluster_action(
            &rawdoc! { "authInfo": { "authenticatedUserPrivileges": [
                { "resource": { "cluster": "true" }, "actions": ["killAnyCursor"] }
            ] } },
            "killAnyCursor",
        )
        .expect_err("invalid cluster resources must fail");
    }

    fn deadline_in(seconds: u64) -> Instant {
        Instant::now() + Duration::from_secs(seconds)
    }

    #[test]
    fn a_request_without_a_bound_inherits_the_deadline() {
        // Returning None here would let the reissued attempt run for the pool's
        // full configured statement timeout.
        let bounded =
            bounded_by_deadline(None, Some(deadline_in(10))).expect("the deadline applies");

        assert!((9_000..=10_000).contains(&bounded), "got {bounded}");
    }

    #[test]
    fn the_tighter_of_the_two_wins() {
        let widened =
            bounded_by_deadline(Some(30_000), Some(deadline_in(10))).expect("the deadline applies");
        assert!(
            (9_000..=10_000).contains(&widened),
            "an inherited deadline must not be widened by the request, got {widened}"
        );

        assert_eq!(
            bounded_by_deadline(Some(5_000), Some(deadline_in(10))),
            Some(5_000),
            "a request may ask for less than what remains"
        );
    }

    #[test]
    fn without_a_deadline_the_request_is_unchanged() {
        assert_eq!(bounded_by_deadline(None, None), None);
        assert_eq!(bounded_by_deadline(Some(30_000), None), Some(30_000));
    }

    #[test]
    fn a_spent_deadline_leaves_nothing() {
        assert_eq!(
            bounded_by_deadline(Some(30_000), Some(Instant::now())),
            Some(0)
        );
    }
}
