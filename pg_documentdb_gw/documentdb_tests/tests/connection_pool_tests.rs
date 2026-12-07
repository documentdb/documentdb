// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
/*-------------------------------------------------------------------------
 * documentdb_tests/tests/connection_pool_tests.rs
 *
 * Integration tests for `ConnectionPool` and `PoolManager` metric recording
 * paths that require a reachable local PostgreSQL instance.
 *
 *-------------------------------------------------------------------------
 */
#![allow(clippy::expect_used, reason = "test utility code")]
#![allow(clippy::unwrap_used, reason = "test utility code")]

use std::{
    io::{self, Write},
    sync::{
        atomic::{AtomicUsize, Ordering},
        Arc, Mutex,
    },
    time::Duration,
};

use bson::rawdoc;
use deadpool_postgres::PoolError;
use documentdb_gateway_core::{
    configuration::DocumentDBSetupConfiguration,
    context::{RequestContext, TransactionError},
    error::{DocumentDBError, ErrorCode, ErrorKind},
    postgres::{
        conn_mgmt::{
            run_request_with_retries, Connection, ConnectionPool, ConnectionSource, QueryOptions,
            RequestOptions, StatementError,
        },
        ScopedTransaction, Transaction,
    },
    requests::{request_tracker::RequestTracker, RequestExecutionMode, RequestType, WireRequest},
};
use documentdb_tests::test_setup::{
    config::{failing_setup_configuration, setup_configuration},
    pools::{
        build_connection_pool, build_connection_pool_with_command_timeout,
        build_pool_manager_with_command_timeout, TestConfiguration,
    },
};
use tokio::{
    net::TcpListener,
    time::{sleep, Instant},
};
use tokio_postgres::IsolationLevel;
use tracing::instrument::WithSubscriber;

#[derive(Clone, Debug, Default)]
struct RetryLogCapture(Arc<Mutex<Vec<u8>>>);

impl RetryLogCapture {
    fn subscriber(&self) -> impl tracing::Subscriber + Send + Sync + 'static {
        let output = self.clone();
        tracing_subscriber::fmt()
            .without_time()
            .with_ansi(false)
            .with_writer(move || output.clone())
            .finish()
    }

    fn output(&self) -> String {
        String::from_utf8(self.0.lock().unwrap().clone()).unwrap()
    }
}

impl Write for RetryLogCapture {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        self.0
            .lock()
            .map_err(|error| io::Error::other(error.to_string()))?
            .extend_from_slice(buf);
        Ok(buf.len())
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

fn ping_request() -> WireRequest<'static> {
    WireRequest::from_owned_command_document(
        RequestType::Ping,
        RequestExecutionMode::Normal,
        None,
        rawdoc! { "ping": 1, "$db": "admin" },
        None,
    )
    .expect("ping request should parse")
}

async fn run_dropped_connection_request(command_timeout_ms: Option<u64>) -> DocumentDBError {
    let listener = TcpListener::bind(("127.0.0.1", 0)).await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let accept_task = tokio::spawn(async move {
        let (socket, _) = listener.accept().await.unwrap();
        drop(socket);
    });

    let setup_config = DocumentDBSetupConfiguration {
        postgres_host_name: Some("127.0.0.1".to_owned()),
        postgres_port: Some(port),
        ..setup_configuration()
    };
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let request_context = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();
    dynamic_configuration.set_send_shutdown_responses(true);
    let logs = RetryLogCapture::default();

    let error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(true)
            .is_write_command(true)
            .supports_backend_timeout(true)
            .build(),
        RequestOptions::new(false, command_timeout_ms),
        Duration::from_secs(5),
        &dynamic_configuration,
        &request_context,
        |_| async { Ok::<(), StatementError>(()) },
    )
    .with_subscriber(logs.subscriber())
    .await
    .expect_err("connection to a listener that closes during startup should fail");

    accept_task.await.unwrap();
    assert!(logs.output().lines().any(|line| {
        line.contains("Write command failed before execution started")
            && line.contains("core_command_execution_started=false")
            && line.contains("error code: unknown")
    }));
    error
}

async fn wait_until_transaction_flag_clears(connection: &Connection) {
    for _ in 0..100 {
        if !connection.in_transaction() {
            return;
        }
        sleep(Duration::from_millis(10)).await;
    }

    assert!(
        !connection.in_transaction(),
        "transaction flag should clear after rollback"
    );
}

#[tokio::test]
async fn acquire_connection_records_connection_creation_metrics() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let _connection = pool.acquire_connection().await.unwrap();
    let report = pool.report_status();

    assert_eq!(report.connections_created(), 1);
    assert!(report.connection_create_time_us() > 0);
    assert_eq!(report.connection_timeouts(), 0);
}

#[tokio::test]
async fn failed_connection_creation_does_not_record_creation_metrics() {
    let setup_config = failing_setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let _error = pool
        .acquire_connection()
        .await
        .expect_err("connection creation should fail");

    let report = pool.report_status();

    assert_eq!(report.connections_created(), 0);
    assert_eq!(report.connection_create_time_us(), 0);
}

async fn assert_preparation_retry_phase(retry_after_execution: bool, is_write_command: bool) {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let control_pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let pid: i32 = pool
        .acquire_connection()
        .await
        .unwrap()
        .query_one("SELECT pg_backend_pid()", &[])
        .await
        .unwrap()
        .get(0);
    let attempts = AtomicUsize::new(0);
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("preparation-retry-phase", &request, &tracker);
    let configuration = TestConfiguration::default();
    let logs = RetryLogCapture::default();

    run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(retry_after_execution)
            .is_write_command(is_write_command)
            .build(),
        RequestOptions::new(false, Some(10_000)),
        Duration::from_secs(10),
        &configuration,
        &context,
        |connection| {
            let attempts = &attempts;
            let control_pool = &control_pool;
            async move {
                if attempts.fetch_add(1, Ordering::Relaxed) == 0 {
                    // This pool has one connection, so the first attempt owns the PID sampled above.
                    let terminated: bool = control_pool
                        .acquire_connection()
                        .await
                        .unwrap()
                        .query_one(
                            "SELECT pg_catalog.pg_terminate_backend($1::int4, 5000::int8)",
                            &[&pid],
                        )
                        .await
                        .unwrap()
                        .get(0);
                    assert!(terminated, "the preparation must use a terminated backend");
                }
                connection.query("SELECT 1", &[], &[]).await.map(|_| ())
            }
        },
    )
    .with_subscriber(logs.subscriber())
    .await
    .expect("a failed preparation must allow a fresh connection and a successful retry");

    assert_eq!(attempts.load(Ordering::Relaxed), 2);
    let output = logs.output();
    assert_eq!(
        output.matches("core_command_execution_started=").count(),
        usize::from(is_write_command)
    );
    if is_write_command {
        assert!(output.lines().any(|line| {
            line.contains("Write command failed before execution started")
                && line.contains("core_command_execution_started=false")
                && line.contains("error code:")
                && line.contains("activity_id=")
                && line.contains("preparation-retry-phase")
        }));
    }
}

#[tokio::test]
async fn callbacks_retain_connection_only_for_execution_tracking() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("", &request, &tracker);
    let configuration = TestConfiguration::default();

    for (retry_after_execution, is_write_command, expected_handles) in [
        (true, false, 1),
        (true, true, 2),
        (false, true, 2),
        (false, false, 2),
    ] {
        let (rows, connection) = run_request_with_retries(
            ConnectionSource::Pool(&pool),
            QueryOptions::builder()
                .retry_after_execution(retry_after_execution)
                .is_write_command(is_write_command)
                .build(),
            RequestOptions::new(false, None),
            Duration::from_secs(5),
            &configuration,
            &context,
            |connection| async move {
                assert_eq!(Arc::strong_count(&connection), expected_handles);
                let rows = connection.query("SELECT 1", &[], &[]).await?;
                Ok((rows, connection))
            },
        )
        .await
        .unwrap();

        assert_eq!(rows[0].get::<_, i32>(0), 1);
        assert_eq!(Arc::strong_count(&connection), 1);
        assert_eq!(
            connection.query("SELECT 2", &[], &[]).await.unwrap()[0].get::<_, i32>(0),
            2
        );
    }
}

#[tokio::test]
async fn bulk_retry_recovers_from_connection_loss_during_preparation_after_setup() {
    assert_preparation_retry_phase(false, true).await;
}

#[tokio::test]
async fn ordinary_preparation_retry_does_not_count_setup_as_core_execution() {
    assert_preparation_retry_phase(true, true).await;
}

#[tokio::test]
async fn non_write_preparation_retry_does_not_log_write_diagnostics() {
    assert_preparation_retry_phase(true, false).await;
}

#[tokio::test]
async fn transaction_failure_logs_execution_state_without_claiming_a_retry() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        true,
        pool.command_deadline(),
    ));
    connection.batch_execute("BEGIN").await.unwrap();
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("", &request, &tracker);
    let configuration = TestConfiguration::default();
    let logs = RetryLogCapture::default();
    let attempts = AtomicUsize::new(0);

    let error = run_request_with_retries(
        ConnectionSource::Transaction(Arc::clone(&connection)),
        QueryOptions::builder().is_write_command(true).build(),
        RequestOptions::new(false, Some(10_000)),
        Duration::from_secs(10),
        &configuration,
        &context,
        |connection| {
            attempts.fetch_add(1, Ordering::Relaxed);
            async move {
                connection
                    .batch_execute("DO $$ BEGIN RAISE EXCEPTION USING ERRCODE = '57P03'; END $$")
                    .await
            }
        },
    )
    .with_subscriber(logs.subscriber())
    .await
    .unwrap_err();

    assert_eq!(attempts.load(Ordering::Relaxed), 1);
    assert!(error.as_postgres_error().is_some());
    let output = logs.output();
    assert!(output.contains("due to the request being in a transaction"));
    assert!(output.contains("Write command failed after execution may have started"));
    assert!(!output.contains("Retrying write command "));
    connection.batch_execute("ROLLBACK").await.unwrap();
    connection.set_in_transaction(false);
}

#[tokio::test]
async fn retry_telemetry_resets_execution_progress_between_attempts() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let attempts = AtomicUsize::new(0);
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("", &request, &tracker);
    let configuration = TestConfiguration::default();
    let logs = RetryLogCapture::default();

    let error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder().is_write_command(true).build(),
        RequestOptions::new(false, Some(10_000)),
        Duration::from_secs(10),
        &configuration,
        &context,
        |connection| {
            let attempt = attempts.fetch_add(1, Ordering::Relaxed);
            async move {
                if attempt == 0 {
                    connection
                        .batch_execute(
                            "DO $$ BEGIN RAISE EXCEPTION USING ERRCODE = '57P03'; END $$",
                        )
                        .await
                } else {
                    connection.query("SELECT FROM", &[], &[]).await.map(|_| ())
                }
            }
        },
    )
    .with_subscriber(logs.subscriber())
    .await
    .expect_err("the second attempt must fail during preparation");

    assert_eq!(attempts.load(Ordering::Relaxed), 2);
    assert!(!error.is_replay_prohibited());
    let output = logs.output();
    assert!(!output.contains("Retrying write command "));
    assert_eq!(output.matches("Retrying request (attempt ").count(), 1);
    assert_eq!(output.matches("core_command_execution_started=").count(), 2);
    let failures: Vec<_> = output
        .lines()
        .filter(|line| line.contains("Write command failed "))
        .collect();
    assert_eq!(failures.len(), 2);
    assert!(failures[0].contains("Write command failed after execution may have started"));
    assert!(failures[0].contains("core_command_execution_started=true"));
    assert!(failures[0].contains("error code: 57P03"));
    assert!(output.contains("Error executing postgres request:"));
    assert!(failures[1].contains("Write command failed before execution started"));
    assert!(failures[1].contains("core_command_execution_started=false"));
    assert!(failures[1].contains("error code: 42601"));
    assert_eq!(
        error.as_postgres_error().and_then(|error| error.code()),
        Some(&tokio_postgres::error::SqlState::SYNTAX_ERROR)
    );
}

async fn assert_retry_after_committed_batch(
    retry_after_execution: bool,
    is_write_command: bool,
    expected_attempts: usize,
) {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    ));
    connection
        .batch_execute(
            "CREATE TEMP TABLE retry_committed_batches(id int); \
             CREATE PROCEDURE pg_temp.retry_committed_batch() LANGUAGE plpgsql AS $$ \
             BEGIN \
               INSERT INTO retry_committed_batches VALUES (1); \
               COMMIT; \
               IF (SELECT count(*) FROM retry_committed_batches) = 1 THEN \
                 RAISE EXCEPTION USING ERRCODE = '57P03', MESSAGE = 'shutdown after a committed batch'; \
               END IF; \
             END $$",
        )
        .await
        .unwrap();
    let attempts = AtomicUsize::new(0);
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("", &request, &tracker);
    let configuration = TestConfiguration::default();
    let logs = RetryLogCapture::default();

    let result = run_request_with_retries(
        ConnectionSource::Cursor(Arc::clone(&connection)),
        QueryOptions::builder()
            .retry_after_execution(retry_after_execution)
            .is_write_command(is_write_command)
            .supports_backend_timeout(true)
            .build(),
        RequestOptions::new(false, Some(10_000)),
        Duration::from_secs(10),
        &configuration,
        &context,
        |connection| {
            attempts.fetch_add(1, Ordering::Relaxed);
            async move {
                connection
                    .query("CALL pg_temp.retry_committed_batch()", &[], &[])
                    .await
                    .map(|_| ())
            }
        },
    )
    .with_subscriber(logs.subscriber())
    .await;

    assert_eq!(attempts.load(Ordering::Relaxed), expected_attempts);
    assert_eq!(result.is_ok(), retry_after_execution);
    if let Err(error) = &result {
        assert_eq!(error.error_code(), ErrorCode::ShutdownInProgress);
        assert!(
            error.is_replay_prohibited(),
            "the shutdown error must not let an outer router replay committed batches"
        );
    }
    let output = logs.output();
    let blocked_message =
        "Write command failed after execution but can not retry as it was non-atomic write.";
    assert_eq!(
        output.matches(blocked_message).count(),
        usize::from(!retry_after_execution)
    );
    if !retry_after_execution {
        assert!(output.lines().any(|line| {
            line.contains(blocked_message)
                && line.contains("Error code: 57P03")
                && line.contains("error_code=\"57P03\"")
        }));
    }
    let expected_logs = usize::from(retry_after_execution && is_write_command);
    assert_eq!(
        output.matches("core_command_execution_started=").count(),
        expected_logs
    );
    if expected_logs != 0 {
        assert!(output.lines().any(|line| {
            line.contains("Write command failed after execution may have started")
                && line.contains("core_command_execution_started=true")
                && line.contains("error code: 57P03")
        }));
    }
    let committed: i64 = connection
        .query("SELECT count(*) FROM retry_committed_batches", &[], &[])
        .await
        .unwrap()[0]
        .get(0);
    assert_eq!(usize::try_from(committed).unwrap(), expected_attempts);
}

#[tokio::test]
async fn bulk_retry_does_not_replay_a_partially_committed_procedure() {
    assert_retry_after_committed_batch(false, true, 1).await;
}

#[tokio::test]
async fn ordinary_retry_behavior_is_unchanged_after_execution_starts() {
    assert_retry_after_committed_batch(true, true, 2).await;
}

#[tokio::test]
async fn write_diagnostics_classification_does_not_change_retry_permission() {
    assert_retry_after_committed_batch(false, false, 1).await;
    assert_retry_after_committed_batch(true, false, 2).await;
}

#[tokio::test]
async fn executed_non_atomic_write_timeout_logs_terminal_retry_decision() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let tracker = RequestTracker::new();
    let request = ping_request();
    let context = RequestContext::new("", &request, &tracker);
    let configuration = TestConfiguration::default();
    let logs = RetryLogCapture::default();
    let attempts = AtomicUsize::new(0);

    let error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(false)
            .is_write_command(true)
            .supports_backend_timeout(true)
            .build(),
        RequestOptions::new(false, Some(1000)),
        Duration::from_secs(5),
        &configuration,
        &context,
        |connection| {
            attempts.fetch_add(1, Ordering::Relaxed);
            async move { connection.batch_execute("SELECT pg_sleep(2)").await }
        },
    )
    .with_subscriber(logs.subscriber())
    .await
    .expect_err("an executed non-atomic write must remain terminal on timeout");

    assert_eq!(attempts.load(Ordering::Relaxed), 1);
    assert_eq!(error.error_code(), ErrorCode::ExceededTimeLimit);
    assert!(error.is_replay_prohibited());
    let output = logs.output();
    let decisions: Vec<_> = output
        .lines()
        .filter(|line| {
            line.contains(
                "Write command failed after execution but can not retry as it was non-atomic write.",
            )
        })
        .collect();
    assert_eq!(decisions.len(), 1);
    assert!(decisions[0].contains("Error code: unknown"));
    assert!(decisions[0].contains("error_code=\"unknown\""));
    assert!(!output.contains("Write command failed before execution started"));
    assert!(!output.contains("Write command failed after execution may have started"));
}

#[tokio::test]
async fn pool_backend_error_converts_to_pool_kind_documentdb_error() {
    let setup_config = failing_setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let pool_error = pool
        .acquire_connection()
        .await
        .expect_err("connection to unreachable host should fail");

    // An unreachable backend surfaces as a PoolError::Backend wrapping the
    // underlying tokio_postgres connection error, exercising the pg-error arm
    // of the `From<PoolError>` conversion.
    assert!(
        matches!(pool_error, PoolError::Backend(_)),
        "expected PoolError::Backend, got {pool_error:?}"
    );

    let error = DocumentDBError::from(pool_error);

    assert_eq!(error.error_code(), ErrorCode::HostUnreachable);
    assert_eq!(error.kind(), &ErrorKind::Pool);
    assert_eq!(
        error.error_message_user(),
        "Could not establish a connection to the server."
    );
    // The Backend arm stores the inner tokio_postgres error as the source, so it
    // downcasts to a postgres error rather than back to a PoolError.
    let pg_error = error
        .as_postgres_error()
        .expect("Backend arm should preserve the tokio_postgres error as source");
    assert!(error.as_pool_error().is_none());
    // The Backend arm has no DbError for a connection failure, so the internal
    // message identifies the generic postgres-error path and includes the
    // underlying postgres error's string.
    assert_eq!(pg_error.to_string(), "error connecting to server");
    assert_eq!(
        error.error_message_internal(),
        Some("Pool error due to generic postgres error: error connecting to server")
    );
}

#[tokio::test]
async fn acquire_connection_records_timeout_metric_on_pool_timeout() {
    let setup_config = setup_configuration();
    let pool = build_connection_pool_with_command_timeout(
        &setup_config,
        &setup_config.postgres_system_user.clone(),
        1,
        0,
    )
    .await;

    let _held = pool.acquire_connection().await.unwrap();
    let error = pool
        .acquire_connection()
        .await
        .expect_err("expected pool acquisition timeout");

    assert!(matches!(error, PoolError::Timeout(_)));

    let report = pool.report_status();
    assert_eq!(report.connection_timeouts(), 1);
}

#[tokio::test]
async fn run_request_with_retries_counts_deadpool_timeouts_once() {
    let setup_config = setup_configuration();
    let pool = build_connection_pool_with_command_timeout(
        &setup_config,
        &setup_config.postgres_system_user.clone(),
        1,
        0,
    )
    .await;
    let _held = pool.acquire_connection().await.unwrap();
    let _ = pool.report_status();
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();

    let error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder().retry_after_execution(false).build(),
        RequestOptions::new(false, Some(30000)),
        Duration::from_secs(30),
        &dynamic_configuration,
        &ctx,
        |_| async { Ok::<(), StatementError>(()) },
    )
    .await
    .unwrap_err();

    assert_eq!(error.kind(), &ErrorKind::Pool);

    let report = pool.report_status();
    assert_eq!(report.connections_created(), 0);
    assert_eq!(report.connection_create_time_us(), 0);
    assert_eq!(report.connection_timeouts(), 1);
}

#[tokio::test]
async fn pool_manager_system_requests_connection_counts_deadpool_timeouts_once() {
    let setup_config = setup_configuration();
    let pool_manager = build_pool_manager_with_command_timeout(&setup_config, 0);

    // Saturate the system requests pool (max = SYSTEM_REQUESTS_MAX_CONNECTIONS = 2).
    let _first = pool_manager.system_requests_connection().await.unwrap();
    let _second = pool_manager.system_requests_connection().await.unwrap();

    // Flush the establishment metrics so the timeout is the only recorded event.
    let _ = pool_manager.report_pool_stats();

    let error = pool_manager.system_requests_connection().await.unwrap_err();
    assert_eq!(error.kind(), &ErrorKind::Pool);

    let reports = pool_manager.report_pool_stats();
    let system_report = reports
        .iter()
        .find(|report| report.identifier().contains("SystemRequests"))
        .expect("system requests pool report");

    assert_eq!(system_report.connections_created(), 0);
    assert_eq!(system_report.connection_create_time_us(), 0);
    assert_eq!(system_report.connection_timeouts(), 1);
}

#[tokio::test]
async fn run_request_with_retries_returns_exceeded_time_limit_when_command_timeout_exceeded() {
    let setup_config = setup_configuration();
    let pool = build_connection_pool_with_command_timeout(
        &setup_config,
        &setup_config.postgres_system_user.clone(),
        1,
        1,
    )
    .await;
    // Hold the only connection so the next acquire will time out.
    let _held = pool.acquire_connection().await.unwrap();
    let _ = pool.report_status();

    let error = {
        let tracker = RequestTracker::new();
        let ping = ping_request();
        let ctx = RequestContext::new("", &ping, &tracker);
        let dynamic_configuration = TestConfiguration::default();
        run_request_with_retries(
            ConnectionSource::Pool(&pool),
            QueryOptions::builder().build(),
            // command_timeout_ms of 1 means elapsed time will exceed the limit almost instantly.
            RequestOptions::new(false, Some(1)),
            Duration::from_secs(1),
            &dynamic_configuration,
            &ctx,
            |_| async { Ok::<(), StatementError>(()) },
        )
        .await
        .unwrap_err()
    };

    assert_eq!(error.error_code(), ErrorCode::ExceededTimeLimit);
    // Pool acquisition timeouts now share this code, so the kind is what proves
    // the command-timeout check is the branch that fired.
    assert_ne!(error.kind(), &ErrorKind::Pool);
}

#[tokio::test]
async fn run_request_with_retries_returns_pool_timeout_when_no_command_timeout() {
    let setup_config = setup_configuration();
    let pool = build_connection_pool_with_command_timeout(
        &setup_config,
        &setup_config.postgres_system_user.clone(),
        1,
        1,
    )
    .await;
    // Hold the only connection so the next acquire will time out.
    let _held = pool.acquire_connection().await.unwrap();
    let _ = pool.report_status();

    // command_timeout_ms is None for auth-related flows, but the pool's own
    // acquisition timeout must still surface as ExceededTimeLimit.
    let error = {
        let tracker = RequestTracker::new();
        let ping = ping_request();
        let ctx = RequestContext::new("", &ping, &tracker);
        let dynamic_configuration = TestConfiguration::default();
        run_request_with_retries(
            ConnectionSource::Pool(&pool),
            QueryOptions::builder().build(),
            RequestOptions::new(false, None),
            Duration::from_secs(1),
            &dynamic_configuration,
            &ctx,
            |_| async { Ok::<(), StatementError>(()) },
        )
        .await
        .unwrap_err()
    };

    assert_eq!(error.kind(), &ErrorKind::Pool);
    assert_eq!(error.error_code(), ErrorCode::ExceededTimeLimit);
}

#[tokio::test]
async fn gateway_timeout_commit_clears_transaction_flag() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();
    let observed_connection = Arc::new(Mutex::new(None));
    let observed_for_request = Arc::clone(&observed_connection);

    run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(true)
            .build(),
        RequestOptions::new(false, Some(30000)),
        Duration::from_secs(30),
        &dynamic_configuration,
        &ctx,
        move |connection| {
            let observed_for_request = Arc::clone(&observed_for_request);
            async move {
                assert!(connection.in_transaction());
                *observed_for_request
                    .lock()
                    .expect("observed connection mutex should not be poisoned") =
                    Some(Arc::clone(&connection));
                connection.batch_execute("SELECT 1").await
            }
        },
    )
    .await
    .unwrap();

    let connection = observed_connection
        .lock()
        .expect("observed connection mutex should not be poisoned")
        .take()
        .expect("request closure should capture its connection");

    assert!(!connection.in_transaction());
}

#[tokio::test]
async fn transaction_commit_clears_transaction_flag() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    ));

    let mut transaction =
        Transaction::start(Arc::clone(&connection), IsolationLevel::ReadCommitted)
            .await
            .unwrap();
    assert!(connection.in_transaction());

    transaction.commit().await.unwrap();

    assert!(!connection.in_transaction());
}

#[tokio::test]
async fn transaction_abort_clears_transaction_flag() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    ));

    let mut transaction =
        Transaction::start(Arc::clone(&connection), IsolationLevel::ReadCommitted)
            .await
            .unwrap();
    assert!(connection.in_transaction());

    transaction.abort().await.unwrap();

    assert!(!connection.in_transaction());
}

#[tokio::test]
async fn scoped_transaction_drop_clears_flag_after_rollback() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    ));

    {
        let _transaction = ScopedTransaction::start_if_necessary(&connection)
            .await
            .unwrap();
        assert!(connection.in_transaction());
    }

    wait_until_transaction_flag_clears(&connection).await;
    connection
        .batch_execute("DISCARD ALL")
        .await
        .expect("rollback should finish before the flag clears");
}

/// A connection released while a transaction is still open must never be handed
/// to a later caller from inside that transaction.
///
/// The pool recycles with `RecyclingMethod::Fast`, and the session reset on
/// checkout does not end a transaction, so the abandoned transaction's
/// snapshot would silently serve stale reads to unrelated requests.
#[tokio::test]
async fn dropping_connection_in_transaction_rolls_back_before_pool_reuse() {
    let setup_config = setup_configuration();
    // A single connection guarantees the second acquire reuses the same backend.
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    {
        let connection = Connection::new(
            pool.acquire_connection().await.unwrap(),
            false,
            pool.command_deadline(),
        );
        connection
            .batch_execute("START TRANSACTION ISOLATION LEVEL REPEATABLE READ")
            .await
            .unwrap();
        connection.set_in_transaction(true);
        // Dropped without COMMIT or ROLLBACK, the way task cancellation leaves it.
    }

    let reused = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    );

    // `DISCARD ALL` is rejected inside a transaction block, so it succeeds only
    // if the abandoned transaction was rolled back before the connection was
    // released back to the pool.
    reused
        .batch_execute("DISCARD ALL")
        .await
        .expect("connection was released to the pool inside an open transaction");
}

/// A statement that runs past the connection's client-side deadline must be
/// abandoned and surfaced as [`StatementError::Timeout`], never as success.
/// The negative control keeps the assertion honest.
#[tokio::test]
async fn batch_execute_enforces_command_deadline() {
    let setup_config = setup_configuration();
    // Two backends so the negative control does not have to wait for a
    // replacement to be opened for the connection the first half closes.
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 2).await;

    let short_deadline = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_millis(50),
    );
    let timed_out = short_deadline.batch_execute("SELECT pg_sleep(1)").await;
    assert!(
        matches!(timed_out, Err(StatementError::Timeout(_))),
        "statement exceeding the deadline should time out, got {timed_out:?}"
    );

    let generous_deadline = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_secs(5),
    );
    generous_deadline
        .batch_execute("SELECT pg_sleep(1)")
        .await
        .expect("statement within the deadline should complete");
}

/// A backend SQL error remains visible while shutdown responses are enabled.
/// Only connectivity failures are eligible for graceful-shutdown remapping.
#[tokio::test]
async fn non_connectivity_error_is_preserved_when_shutdown_responses_are_enabled() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let request_context = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();
    dynamic_configuration.set_send_shutdown_responses(true);

    let error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder().retry_after_execution(false).build(),
        RequestOptions::new(false, None),
        Duration::from_secs(30),
        &dynamic_configuration,
        &request_context,
        |connection| async move { connection.batch_execute("SELECT 1 / 0").await },
    )
    .await
    .expect_err("division by zero should fail the request");

    assert_ne!(error.error_code(), ErrorCode::ShutdownInProgress);
    assert_eq!(
        error.as_postgres_error().and_then(|error| error.code()),
        Some(&tokio_postgres::error::SqlState::DIVISION_BY_ZERO)
    );
}

/// A request deadline takes precedence over shutdown mapping.
/// This keeps expired requests from being reported as graceful shutdowns.
#[tokio::test]
async fn command_timeout_takes_precedence_when_shutdown_responses_are_enabled() {
    let error = run_dropped_connection_request(Some(0)).await;

    assert_eq!(error.error_code(), ErrorCode::ExceededTimeLimit);
}

/// A startup connectivity failure maps to the graceful-shutdown response after
/// retry attempts stop.
#[tokio::test]
async fn shutdown_connectivity_error_is_returned_after_retries_stop() {
    let error = run_dropped_connection_request(None).await;

    assert_eq!(error.error_code(), ErrorCode::ShutdownInProgress);
    assert_eq!(error.error_message_user(), "Graceful shutdown requested");
}

/// A gateway ROLLBACK that fails after a request error must leave the connection
/// marked in-transaction, so the backstop in `Connection::drop` still fires.
///
/// The request closure terminates its own backend, guaranteeing the ROLLBACK
/// that `run_request_with_retries` issues next cannot succeed.
#[tokio::test]
async fn failed_rollback_after_request_error_keeps_transaction_flag_set() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();
    let observed_connection = Arc::new(Mutex::new(None));
    let observed_for_request = Arc::clone(&observed_connection);

    let _error = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(true)
            .build(),
        RequestOptions::new(false, Some(30000)),
        Duration::from_secs(30),
        &dynamic_configuration,
        &ctx,
        move |connection| {
            let observed_for_request = Arc::clone(&observed_for_request);
            async move {
                assert!(connection.in_transaction());
                *observed_for_request
                    .lock()
                    .expect("observed connection mutex should not be poisoned") =
                    Some(Arc::clone(&connection));
                // Terminate this backend so the gateway ROLLBACK that follows
                // the request error cannot succeed.
                let _ = connection
                    .batch_execute("SELECT pg_terminate_backend(pg_backend_pid())")
                    .await;
                // Resolve to an error regardless of how the termination raced:
                // the backend is gone, so this statement cannot succeed.
                connection.batch_execute("SELECT 1").await
            }
        },
    )
    .await
    .expect_err("request should fail once its backend is terminated");

    let connection = observed_connection
        .lock()
        .expect("observed connection mutex should not be poisoned")
        .take()
        .expect("request closure should capture its connection");

    assert!(
        connection.in_transaction(),
        "a failed ROLLBACK must leave the connection marked in-transaction so the drop backstop still fires"
    );
}

/// The `Postgres` arm of `StatementError` must convert into a
/// `TransactionError::PostgresError` that still carries the raw backend error,
/// so the caller can apply its own error-mapping context later.
#[tokio::test]
async fn postgres_statement_error_maps_to_unmapped_transaction_postgres_error() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    );

    // A genuine backend error is the only way to obtain a real
    // `tokio_postgres::Error`; a missing relation reliably produces one.
    let statement_error = connection
        .query(
            "SELECT * FROM a_relation_that_does_not_exist_for_tests",
            &[],
            &[],
        )
        .await
        .expect_err("querying a missing relation should fail");
    let StatementError::Postgres(pg_error) = statement_error else {
        panic!("a missing relation must surface as a Postgres statement error");
    };
    let expected_code = pg_error.code().cloned();
    assert!(
        expected_code.is_some(),
        "a missing-relation error should carry a SQLSTATE"
    );

    match TransactionError::from(StatementError::Postgres(pg_error)) {
        TransactionError::PostgresError(inner) => {
            assert_eq!(
                inner.code().cloned(),
                expected_code,
                "the raw Postgres error must be carried through unmapped"
            );
        }
        TransactionError::SimpleError(code, message) => panic!(
            "a Postgres statement error must map to PostgresError, got SimpleError({code:?}, {message:?})"
        ),
    }
}

/// The `Postgres` arm of `StatementError` must expose the wrapped backend error
/// through `Error::source`, so error chains report the underlying cause.
#[tokio::test]
async fn postgres_statement_error_exposes_the_backend_error_as_its_source() {
    use std::error::Error as _;

    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    );

    let error = connection
        .query(
            "SELECT * FROM a_relation_that_does_not_exist_for_tests",
            &[],
            &[],
        )
        .await
        .expect_err("querying a missing relation should fail");
    assert!(
        matches!(error, StatementError::Postgres(_)),
        "a missing relation must surface as a Postgres statement error"
    );
    assert!(
        error.source().is_some(),
        "the Postgres arm must expose the underlying backend error as its source"
    );
}

/// When the in-transaction `SET LOCAL statement_timeout` itself fails, the
/// gateway must roll the just-opened transaction back and clear the
/// in-transaction flag before returning the error.
///
/// A command timeout above `PostgreSQL`'s 32-bit millisecond ceiling makes the
/// `SET LOCAL` fail after `BEGIN` has already flagged the transaction. Only the
/// successful-ROLLBACK half is reachable from a black-box test.
#[tokio::test]
async fn failed_set_statement_timeout_rolls_back_gateway_transaction_and_clears_flag() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    ));

    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();

    // 3_000_000_000 ms exceeds PostgreSQL's 32-bit statement_timeout range, so
    // `SET LOCAL statement_timeout` is rejected while the gateway transaction is
    // open. The closure never runs — the failure happens in the SET step.
    let error = run_request_with_retries(
        ConnectionSource::Cursor(Arc::clone(&connection)),
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(true)
            .build(),
        RequestOptions::new(false, Some(3_000_000_000)),
        Duration::from_secs(30),
        &dynamic_configuration,
        &ctx,
        |_connection| async { Ok::<(), StatementError>(()) },
    )
    .await
    .expect_err("an out-of-range statement_timeout must fail the request");

    assert_eq!(
        error.kind(),
        &ErrorKind::Postgres,
        "the failure must originate from the rejected SET statement, got {error:?}"
    );
    assert!(
        !connection.in_transaction(),
        "a successful ROLLBACK after the failed SET must clear the in-transaction flag"
    );
    // The connection is reusable only if the aborted transaction was actually
    // rolled back rather than left open.
    connection
        .batch_execute("SELECT 1")
        .await
        .expect("the connection must be reusable once the gateway transaction is rolled back");
}

/// A COMMIT that outlives the connection's client-side deadline surfaces as
/// `StatementError::Timeout`, and the gateway must still clear the
/// in-transaction flag so the next borrower does not inherit it.
///
/// The request installs a deferred constraint trigger whose `pg_sleep` runs
/// only at COMMIT. `statement_timeout` does not cover commit processing, so the
/// client-side deadline is the only bound on this path.
#[tokio::test]
async fn gateway_commit_timeout_clears_transaction_flag() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;
    // Replaced by the request's own 1.5s timeout once dispatch starts: past
    // BEGIN, SET and the setup statements, short of the 3s the deferred trigger
    // spends inside COMMIT.
    let connection = Arc::new(Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_secs(1),
    ));

    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let dynamic_configuration = TestConfiguration::default();

    let error = run_request_with_retries(
        ConnectionSource::Cursor(Arc::clone(&connection)),
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(true)
            .build(),
        RequestOptions::new(false, Some(1500)),
        Duration::from_secs(30),
        &dynamic_configuration,
        &ctx,
        |connection| async move {
            connection
                .batch_execute(
                    "CREATE OR REPLACE FUNCTION pg_temp.commit_deadline_sleep() \
                         RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_sleep(3); RETURN NULL; END $$; \
                     CREATE TEMP TABLE commit_deadline_defer(id int); \
                     CREATE CONSTRAINT TRIGGER commit_deadline_trigger \
                         AFTER INSERT ON commit_deadline_defer \
                         DEFERRABLE INITIALLY DEFERRED \
                         FOR EACH ROW EXECUTE FUNCTION pg_temp.commit_deadline_sleep(); \
                     INSERT INTO commit_deadline_defer VALUES (1)",
                )
                .await
        },
    )
    .await
    .expect_err("a COMMIT that outlives the client deadline must surface as an error");

    assert_eq!(
        error.error_code(),
        ErrorCode::ExceededTimeLimit,
        "a COMMIT past the client deadline must map to ExceededTimeLimit, got {error:?}"
    );
    assert!(
        !connection.in_transaction(),
        "a timed-out COMMIT must clear the in-transaction flag so the connection is not reused dirty"
    );
}

/// Row-returning statements must be bounded by the same client-side deadline as
/// [`Connection::batch_execute`]. These carry the actual request payload, so a
/// backend that stops responding during one is the case the deadline exists for.
#[tokio::test]
async fn query_enforces_command_deadline() {
    let setup_config = setup_configuration();
    // Two backends so the negative control does not have to wait for a
    // replacement to be opened for the connection the first half closes.
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 2).await;

    let short_deadline = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_millis(50),
    );
    let timed_out = short_deadline.query("SELECT pg_sleep(1)", &[], &[]).await;
    assert!(
        matches!(timed_out, Err(StatementError::Timeout(_))),
        "query exceeding the deadline should time out, got {timed_out:?}"
    );

    let generous_deadline = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_secs(5),
    );
    generous_deadline
        .query("SELECT pg_sleep(1)", &[], &[])
        .await
        .expect("query within the deadline should complete");
}

/// The client-side deadline must follow the timeout of the request being run,
/// not the pool default and not a neighbouring request's — a cursor or
/// transaction connection outlives the request that opened it.
#[tokio::test]
async fn command_deadline_follows_the_current_request() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let connection = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_secs(90),
    );

    connection.set_command_deadline(Some(Duration::from_secs(5)));
    assert_eq!(connection.command_deadline(), Duration::from_secs(5));

    // A request asking for less than its predecessor gets less, or a client
    // setting a short timeout would wait for the longest one this connection
    // has ever served.
    connection.set_command_deadline(Some(Duration::from_secs(2)));
    assert_eq!(connection.command_deadline(), Duration::from_secs(2));

    // Sub-second timeouts are floored so the deadline does not reliably beat
    // the backend's own timeout for the same request.
    connection.set_command_deadline(Some(Duration::from_millis(10)));
    assert_eq!(connection.command_deadline(), Duration::from_secs(1));

    // A request with no timeout of its own falls back to the pool default.
    connection.set_command_deadline(None);
    assert_eq!(connection.command_deadline(), Duration::from_secs(90));

    connection
        .query("SELECT pg_sleep(1)", &[], &[])
        .await
        .expect("a statement within the deadline should complete");
}

/// A drop-time rollback that cannot complete must discard the connection rather
/// than hold it checked out forever: `clean_unused_pools` refuses to dispose a
/// pool with connections checked out, so the pool would leak for the process
/// lifetime.
#[tokio::test]
async fn rollback_that_cannot_complete_on_drop_discards_the_connection() {
    let setup_config = setup_configuration();
    // A single connection makes the pool's checked-out count unambiguous.
    let pool = Arc::new(
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await,
    );

    {
        let connection = Connection::new(
            pool.acquire_connection().await.unwrap(),
            false,
            Duration::from_millis(500),
        );
        connection.batch_execute("START TRANSACTION").await.unwrap();
        connection.set_in_transaction(true);

        // Abandon a long statement the way task cancellation does. The backend
        // keeps executing it, so the rollback issued on drop queues behind it
        // and cannot finish within the connection's deadline.
        let abandoned = tokio::time::timeout(
            Duration::from_millis(100),
            connection.batch_execute("SELECT pg_sleep(30)"),
        )
        .await;
        assert!(
            abandoned.is_err(),
            "the statement should still be running when the connection is dropped"
        );
    }

    // Long enough for the rollback to hit its deadline, far short of the
    // statement blocking it.
    sleep(Duration::from_secs(2)).await;

    let status = pool.status().status();
    assert_eq!(
        status.size.saturating_sub(status.available),
        0,
        "a connection whose rollback timed out must be taken out of the pool, \
         leaving it idle enough to be disposed"
    );
}

/// A connection whose statement was abandoned at the client-side deadline must
/// be closed, not released back to the pool: the backend is still working on it
/// and the driver queues anything sent afterwards behind it.
#[tokio::test]
async fn statement_abandoned_at_the_deadline_closes_the_connection() {
    let setup_config = setup_configuration();
    // A single connection makes the handover unambiguous: whatever the next
    // borrower gets is either the abandoned connection or its replacement.
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    {
        let connection = Connection::new(
            pool.acquire_connection().await.unwrap(),
            false,
            Duration::from_millis(50),
        );
        let timed_out = connection.query("SELECT pg_sleep(30)", &[], &[]).await;
        assert!(
            matches!(timed_out, Err(StatementError::Timeout(_))),
            "the statement should be abandoned at the deadline, got {timed_out:?}"
        );
    }

    let next = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_millis(500),
    );
    next.query("SELECT 1", &[], &[])
        .await
        .expect("the next borrower must get a connection that is not still busy");
}

/// The cleanup a caller runs after a timeout travels the same connection as the
/// abandoned statement. Waiting out a second deadline there would double the
/// time a timed-out request takes to report.
#[tokio::test]
async fn statements_after_an_abandoned_one_fail_without_waiting() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let connection = Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        Duration::from_millis(200),
    );

    let timed_out = connection.query("SELECT pg_sleep(30)", &[], &[]).await;
    assert!(
        matches!(timed_out, Err(StatementError::Timeout(_))),
        "the statement should be abandoned at the deadline, got {timed_out:?}"
    );

    // Raised well above the deadline that was blown, so waiting rather than
    // short-circuiting is unmistakable in the elapsed time below.
    connection.set_command_deadline(Some(Duration::from_secs(10)));

    let started = Instant::now();
    let after = connection.batch_execute("ROLLBACK").await;
    let elapsed = started.elapsed();

    assert!(
        matches!(after, Err(StatementError::Timeout(deadline)) if deadline == Duration::from_millis(200)),
        "a statement on an abandoned connection must report the deadline that was blown, got {after:?}"
    );
    assert!(
        elapsed < Duration::from_secs(1),
        "it must fail immediately rather than waiting out the new deadline, took {elapsed:?}"
    );
}

/// Checks a connection out of `pool` outside any request.
async fn checkout(pool: &ConnectionPool) -> Connection {
    Connection::new(
        pool.acquire_connection().await.unwrap(),
        false,
        pool.command_deadline(),
    )
}

async fn backend_pid(connection: &Connection) -> i32 {
    connection
        .query("SELECT pg_backend_pid()", &[], &[])
        .await
        .unwrap()[0]
        .get(0)
}

async fn statement_timeout(connection: &Connection) -> String {
    connection
        .query("SELECT current_setting('statement_timeout')", &[], &[])
        .await
        .unwrap()[0]
        .get(0)
}

/// A temporary table survives for the life of the session unless the session
/// is reset, so its presence shows whether a reset ran between two checkouts.
async fn create_session_marker(connection: &Connection) {
    connection
        .batch_execute("CREATE TEMP TABLE session_marker ()")
        .await
        .unwrap();
}

async fn has_session_marker(connection: &Connection) -> bool {
    connection
        .query(
            "SELECT to_regclass('pg_temp.session_marker') IS NOT NULL",
            &[],
            &[],
        )
        .await
        .unwrap()[0]
        .get(0)
}

/// Issues a session-level `SET statement_timeout` the way requests that cannot
/// run inside a transaction do, and reports what the request observed.
async fn run_session_timeout_request(
    source: ConnectionSource<'_>,
    timeout_ms: u64,
) -> (i32, String, bool) {
    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);

    run_request_with_retries(
        source,
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(false)
            .build(),
        RequestOptions::new(false, Some(timeout_ms)),
        Duration::from_secs(30),
        &TestConfiguration::default(),
        &ctx,
        |connection| async move {
            assert!(!connection.in_transaction());
            Ok::<_, StatementError>((
                backend_pid(&connection).await,
                statement_timeout(&connection).await,
                connection.session_state_modified(),
            ))
        },
    )
    .await
    .unwrap()
}

/// A session-level `statement_timeout` must not reach the next borrower, and
/// removing it must reset the existing backend rather than replace it.
#[tokio::test]
async fn session_level_statement_timeout_is_reset_before_reuse() {
    let setup_config = setup_configuration();
    // A single connection guarantees every checkout reuses the same backend
    // unless the pool discards it.
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let (pid, default_timeout) = {
        let connection = checkout(&pool).await;
        create_session_marker(&connection).await;
        (
            backend_pid(&connection).await,
            statement_timeout(&connection).await,
        )
    };
    assert_ne!(default_timeout, "4321ms");

    let (request_pid, request_timeout, modified) =
        run_session_timeout_request(ConnectionSource::Pool(&pool), 4321).await;
    assert_eq!(request_pid, pid);
    assert_eq!(request_timeout, "4321ms");
    assert!(modified, "a session-level SET must request a session reset");

    let reused = checkout(&pool).await;
    assert_eq!(
        backend_pid(&reused).await,
        pid,
        "the reset must reuse the backend rather than reconnect"
    );
    assert_eq!(statement_timeout(&reused).await, default_timeout);
    assert!(
        !has_session_marker(&reused).await,
        "the session reset must run before the connection is reused"
    );
    assert!(!reused.session_state_modified());
    assert_eq!(pool.status().connections_created(), 1);

    // The reset runs once per modification, not on every later checkout.
    create_session_marker(&reused).await;
    drop(reused);
    let unmodified = checkout(&pool).await;
    assert_eq!(backend_pid(&unmodified).await, pid);
    assert!(
        has_session_marker(&unmodified).await,
        "a connection whose session state was not modified must not be reset"
    );
}

/// `SET LOCAL` reverts at COMMIT, so a transaction-scoped timeout leaves the
/// connection on the no-reset fast path.
#[tokio::test]
async fn transaction_scoped_statement_timeout_does_not_reset_the_session() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let default_timeout = {
        let connection = checkout(&pool).await;
        create_session_marker(&connection).await;
        statement_timeout(&connection).await
    };

    let request_tracker = RequestTracker::new();
    let ping = ping_request();
    let ctx = RequestContext::new("", &ping, &request_tracker);
    let (request_timeout, modified) = run_request_with_retries(
        ConnectionSource::Pool(&pool),
        QueryOptions::builder()
            .retry_after_execution(false)
            .supports_backend_timeout(false)
            .supports_transaction_timeout(true)
            .build(),
        RequestOptions::new(false, Some(4321)),
        Duration::from_secs(30),
        &TestConfiguration::default(),
        &ctx,
        |connection| async move {
            assert!(connection.in_transaction());
            Ok::<_, StatementError>((
                statement_timeout(&connection).await,
                connection.session_state_modified(),
            ))
        },
    )
    .await
    .unwrap();
    assert_eq!(request_timeout, "4321ms");
    assert!(
        !modified,
        "a transaction-scoped SET must not request a reset"
    );

    let reused = checkout(&pool).await;
    assert_eq!(statement_timeout(&reused).await, default_timeout);
    assert!(
        has_session_marker(&reused).await,
        "a transaction-scoped timeout must not trigger a session reset"
    );
}

/// A cursor holds its connection across requests, so the reset has to follow
/// the connection back into the pool rather than the request that set it.
#[tokio::test]
async fn session_level_statement_timeout_on_a_held_connection_is_reset_after_release() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let held = Arc::new(checkout(&pool).await);
    let pid = backend_pid(&held).await;
    let default_timeout = statement_timeout(&held).await;

    let (_, request_timeout, modified) =
        run_session_timeout_request(ConnectionSource::Cursor(Arc::clone(&held)), 4321).await;
    assert_eq!(request_timeout, "4321ms");
    assert!(modified);
    drop(held);

    let reused = checkout(&pool).await;
    assert_eq!(backend_pid(&reused).await, pid);
    assert_eq!(statement_timeout(&reused).await, default_timeout);
}

/// A connection that cannot be reset must be replaced, never handed to the
/// next borrower in an unknown state.
#[tokio::test]
async fn connection_whose_session_reset_fails_is_replaced() {
    let setup_config = setup_configuration();
    let pool =
        build_connection_pool(&setup_config, &setup_config.postgres_system_user.clone(), 1).await;

    let pid = {
        let connection = checkout(&pool).await;
        let pid = backend_pid(&connection).await;
        // An aborted transaction the gateway did not track rejects every
        // statement of the reset until it is rolled back.
        connection.batch_execute("BEGIN").await.unwrap();
        connection
            .batch_execute("SELECT 1 / 0")
            .await
            .expect_err("division by zero must abort the transaction");
        connection.mark_session_state_modified();
        pid
    };

    let replacement = checkout(&pool).await;
    assert_ne!(
        backend_pid(&replacement).await,
        pid,
        "a connection whose reset failed must be discarded"
    );
    assert!(!replacement.session_state_modified());
    assert_eq!(pool.status().connections_created(), 2);
}
