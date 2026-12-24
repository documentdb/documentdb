/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_tests/tests/connection_limit_tests.rs
 *
 *-------------------------------------------------------------------------
 */

//! Verifies that the gateway enforces the connection limit configured in
//! `PostgreSQL`.
//!
//! The test connects over a Unix domain socket because TCP loopback peers are
//! exempt from connection limits.

use std::{error::Error, future::Future, io, time::Duration};

use documentdb_tests::test_setup::{
    clients::get_client_unix_socket, config::setup_configuration_with_unix_socket_custom,
    configuration_utils::set_guc, initialize::initialize_with_config, postgres::get_pool_manager,
};
use tokio::{
    io::AsyncReadExt,
    net::UnixStream,
    time::{sleep, timeout},
};

type TestResult<T = ()> = Result<T, Box<dyn Error>>;

const MAX_CONNECTIONS_KEY: &str = "documentdb.gateway_max_client_connections";
const MAX_CONNECTIONS: usize = 4;
const SOCKET_PATH: &str = "/tmp/osddb_connection_limit.sock";
const WAIT_TIMEOUT: Duration = Duration::from_secs(10);
const RETRY_INTERVAL: Duration = Duration::from_millis(50);

/// Retries `attempt` until it succeeds or `WAIT_TIMEOUT` elapses.
async fn retry_until_ok<T, E, F>(mut attempt: impl FnMut() -> F) -> TestResult<T>
where
    E: Error + 'static,
    F: Future<Output = Result<T, E>>,
{
    let retry = async {
        loop {
            match attempt().await {
                Ok(value) => return value,
                Err(error) => tracing::debug!("Retrying after error: {error}"),
            }
            sleep(RETRY_INTERVAL).await;
        }
    };

    Ok(timeout(WAIT_TIMEOUT, retry).await?)
}

/// Waits until `PostgreSQL` has reloaded the connection limit, since
/// `pg_reload_conf` returns before the new value is visible.
async fn wait_for_max_connections(expected: usize) -> TestResult {
    let connection = get_pool_manager().system_requests_connection().await?;
    let expected = expected.to_string();

    timeout(WAIT_TIMEOUT, async {
        loop {
            let rows = connection
                .query(&format!("SHOW {MAX_CONNECTIONS_KEY}"), &[], &[])
                .await?;
            if rows[0].try_get::<_, String>(0)? == expected {
                return Ok(());
            }
            sleep(RETRY_INTERVAL).await;
        }
    })
    .await?
}

/// Starts the gateway and returns its first Unix socket connection.
async fn start_gateway() -> TestResult<UnixStream> {
    wait_for_max_connections(MAX_CONNECTIONS).await?;
    initialize_with_config(setup_configuration_with_unix_socket_custom(
        Some(SOCKET_PATH.to_owned()),
        None,
    ))
    .await?;

    // The gateway reports ready before it binds the socket.
    retry_until_ok(|| UnixStream::connect(SOCKET_PATH)).await
}

/// Returns whether the gateway has left an idle connection open.
fn is_open(stream: &UnixStream) -> bool {
    matches!(stream.try_read(&mut [0]), Err(error) if error.kind() == io::ErrorKind::WouldBlock)
}

#[tokio::test]
async fn max_client_connections_is_enforced_and_released() -> TestResult {
    let guard = set_guc(MAX_CONNECTIONS_KEY, &MAX_CONNECTIONS.to_string()).await?;
    let first_connection = start_gateway().await;
    // The gateway reads the limit once at startup, so restore the setting
    // before any assertion can fail.
    guard.restore().await?;

    let mut admitted = vec![first_connection?];
    while admitted.len() < MAX_CONNECTIONS {
        admitted.push(UnixStream::connect(SOCKET_PATH).await?);
    }

    // The gateway closes a refused connection without sending a response.
    let mut refused = UnixStream::connect(SOCKET_PATH).await?;
    let bytes_read = timeout(WAIT_TIMEOUT, refused.read(&mut [0])).await??;
    assert_eq!(bytes_read, 0, "connection over the limit should be closed");
    assert!(
        admitted.iter().all(is_open),
        "connections within the limit should stay open"
    );

    // Closing the connections frees capacity for a real client.
    drop(admitted);
    let client = get_client_unix_socket(SOCKET_PATH)?;
    retry_until_ok(|| async { client.list_database_names().await }).await?;

    Ok(())
}
