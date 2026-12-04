/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * documentdb_gateway_core/src/runtime/v2/listener.rs
 *
 *-------------------------------------------------------------------------
 */

//! Owns gateway listener startup, transport metadata, TLS, and task supervision.

use std::{net::IpAddr, pin::Pin, time::Duration};

use nacelle::{
    core::{NacelleConnectionMeta, NacelleConnectionTlsMeta, NacelleError},
    tcp::TcpConnectionAdmission,
};
use openssl::ssl::{NameType, Ssl};
use tokio::{
    net::{TcpStream, UnixListener, UnixStream},
    task::JoinSet,
};
use tokio_openssl::SslStream;
use tokio_util::sync::CancellationToken;
use uuid::Uuid;

use crate::{
    context::ServiceContext,
    error::{DocumentDBError, Result},
    postgres::PgDataClient,
    runtime::{
        connection_log::ConnectionLog,
        v2::{connection::GatewayRuntime, wire},
    },
    service::{create_tcp_listeners, ListenerConfig, RequestRouter, TlsProvider},
    telemetry::{record_startup_metrics, TelemetryProvider},
    time::STARTUP_INSTANT,
};

const TCP_KEEPALIVE_TIME_SECS: u64 = 180;
const TCP_KEEPALIVE_INTERVAL_SECS: u64 = 60;
const TLS_PEEK_TIMEOUT_SECS: u64 = 5;
const TLS_HANDSHAKE_TIMEOUT_SECS: u64 = 10;
const SHUTDOWN_DRAIN_TIMEOUT: Duration = Duration::from_secs(30);

fn apply_tcp_options(tcp_stream: &TcpStream) -> std::io::Result<()> {
    tcp_stream.set_nodelay(true)?;
    let keepalive = socket2::TcpKeepalive::new()
        .with_time(Duration::from_secs(TCP_KEEPALIVE_TIME_SECS))
        .with_interval(Duration::from_secs(TCP_KEEPALIVE_INTERVAL_SECS));
    socket2::SockRef::from(tcp_stream).set_tcp_keepalive(&keepalive)
}

/// Detects whether a TCP stream begins with a TLS handshake record.
///
/// # Errors
///
/// Returns an error if peeking at the stream fails, times out, or reaches EOF.
pub(super) async fn detect_tls_handshake(
    tcp_stream: &TcpStream,
    connection_id: Uuid,
) -> Result<bool> {
    let mut peek_buffer = [0_u8; 3];
    let deadline = tokio::time::Instant::now() + Duration::from_secs(TLS_PEEK_TIMEOUT_SECS);
    loop {
        let remaining = deadline.saturating_duration_since(tokio::time::Instant::now());
        match tokio::time::timeout(remaining, tcp_stream.peek(&mut peek_buffer)).await {
            Ok(Ok(0)) => {
                return Err(DocumentDBError::internal_error(
                    "Connection closed".to_owned(),
                ));
            }
            Ok(Ok(len)) => {
                if peek_buffer[0] != 0x16
                    || (len >= 2 && peek_buffer[1] != 0x03)
                    || (len >= 3 && !(0x01..=0x04).contains(&peek_buffer[2]))
                {
                    return Ok(false);
                }
                if len >= 3 {
                    return Ok(true);
                }
            }
            Ok(Err(error)) => {
                tracing::warn!(
                    activity_id = connection_id.to_string().as_str(),
                    "Error during TLS detection: {error:?}"
                );
                return Err(error.into());
            }
            Err(_) => {
                tracing::warn!(
                    activity_id = connection_id.to_string().as_str(),
                    "TLS detection peek operation timed out after {TLS_PEEK_TIMEOUT_SECS} seconds."
                );
                return Err(DocumentDBError::internal_error(
                    "Timeout reading from stream".to_owned(),
                ));
            }
        }
        tokio::time::sleep(Duration::from_millis(100)).await;
    }
}

fn openssl_tls_meta(ssl: &openssl::ssl::SslRef) -> NacelleConnectionTlsMeta {
    let mut metadata = NacelleConnectionTlsMeta::new("openssl").with_protocol(ssl.version_str());
    if let Some(cipher) = ssl.current_cipher() {
        metadata = metadata.with_cipher_suite(cipher.name());
    }
    metadata
}

async fn accept_tls_stream(
    tcp_stream: TcpStream,
    service_context: &ServiceContext,
    connection_id: Uuid,
    ip_address: IpAddr,
    connection_log: &mut ConnectionLog,
) -> Result<SslStream<TcpStream>> {
    let acceptor = service_context.tls_provider().tls_acceptor();
    let ssl = Ssl::new(acceptor.context())?;
    let mut tls_stream = SslStream::new(ssl, tcp_stream)?;
    let handshake_result = tokio::time::timeout(
        Duration::from_secs(TLS_HANDSHAKE_TIMEOUT_SECS),
        SslStream::accept(Pin::new(&mut tls_stream)),
    )
    .await;
    connection_log.record_tls(tls_stream.ssl());
    let connection_activity_id = connection_id.to_string();
    handshake_result.map_err(|_elapsed| {
        tracing::error!(
            activity_id = connection_activity_id.as_str(),
            "Failed to create TLS connection: SSL handshake timed out. - Connection Id {connection_id}, client IP {ip_address}"
        );
        DocumentDBError::internal_error("SSL handshake timed out.".to_owned())
    })?
    .map_err(|error| {
        tracing::error!(
            activity_id = connection_activity_id.as_str(),
            "Failed to create TLS connection: {error:?}. - Connection Id {connection_id}, client IP {ip_address}"
        );
        DocumentDBError::internal_error(format!("SSL handshake failed: {error:?}."))
    })?;
    Ok(tls_stream)
}

async fn serve_tcp_connection<T, R>(
    runtime: GatewayRuntime<T, R>,
    tcp_stream: TcpStream,
    peer_address: std::net::SocketAddr,
    admission: TcpConnectionAdmission,
) where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    let connection_id = Uuid::new_v4();
    let ip_address = match peer_address.ip() {
        IpAddr::V6(ipv6) => ipv6.to_ipv4_mapped().map_or(IpAddr::V6(ipv6), IpAddr::V4),
        ip_address @ IpAddr::V4(_) => ip_address,
    };
    let mut connection_log = ConnectionLog::new(connection_id, ip_address.to_string(), "TCP");
    let result = serve_tcp_stream(
        runtime,
        tcp_stream,
        peer_address,
        admission,
        connection_id,
        &mut connection_log,
    )
    .await;
    connection_log.finish(&result);
}

async fn serve_tcp_stream<T, R>(
    runtime: GatewayRuntime<T, R>,
    tcp_stream: TcpStream,
    peer_address: std::net::SocketAddr,
    admission: TcpConnectionAdmission,
    connection_id: Uuid,
    connection_log: &mut ConnectionLog,
) -> Result<()>
where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    let connection_activity_id = connection_id.to_string();
    let ip_address = match peer_address.ip() {
        IpAddr::V6(ipv6) => ipv6.to_ipv4_mapped().map_or(IpAddr::V6(ipv6), IpAddr::V4),
        ip_address @ IpAddr::V4(_) => ip_address,
    };
    let service_context = runtime.service_context();
    let ((tcp_stream, use_tls), admission) = admission
        .setup(async move {
            apply_tcp_options(&tcp_stream)?;
            let use_tls = service_context.setup_configuration().enforce_tls()
                || detect_tls_handshake(&tcp_stream, connection_id)
                    .await
                    .map_err(NacelleError::handler)?;
            Ok((tcp_stream, use_tls))
        })
        .await
        .map_err(|error| wire::error_to_documentdb(&error))?;
    tracing::debug!(
        activity_id = connection_activity_id.as_str(),
        "Accepted new TCP connection - Connection Id {connection_id}, client IP {}",
        ip_address
    );

    if use_tls {
        let (tls_stream, admission) = admission
            .setup(async move {
                accept_tls_stream(
                    tcp_stream,
                    service_context,
                    connection_id,
                    ip_address,
                    connection_log,
                )
                .await
                .map_err(NacelleError::handler)
            })
            .await
            .map_err(|error| wire::error_to_documentdb(&error))?;
        let admission = admission.with_tls(openssl_tls_meta(tls_stream.ssl()));
        let server_certificate_thumbprint = tls_stream
            .ssl()
            .certificate()
            .and_then(TlsProvider::certificate_thumbprint);
        let tls_server_name = tls_stream
            .ssl()
            .servername(NameType::HOST_NAME)
            .map(str::to_owned);
        tracing::info!(
            activity_id = connection_activity_id.as_str(),
            "TLS TCP connection established - Connection Id {connection_id}, client IP {}, HostNameFromSni {}",
            ip_address,
            TlsProvider::sni_host_name_for_logging(tls_stream.ssl())
        );
        runtime
            .serve(
                tls_stream,
                admission,
                connection_id,
                server_certificate_thumbprint,
                tls_server_name,
            )
            .await
            .map_err(|error| wire::error_to_documentdb(&error))?;
    } else {
        tracing::info!(
            activity_id = connection_activity_id.as_str(),
            "Non-TLS TCP connection established - Connection Id {connection_id}, client IP {}",
            ip_address
        );
        runtime
            .serve(tcp_stream, admission, connection_id, None, None)
            .await
            .map_err(|error| wire::error_to_documentdb(&error))?;
    }

    Ok(())
}

/// Creates a Unix socket listener with the requested filesystem permissions.
///
/// # Errors
///
/// Returns an error if the listener cannot bind or its permissions cannot be set.
pub(super) fn create_unix_socket_listener(path: &str, permissions: u32) -> Result<UnixListener> {
    use std::os::unix::fs::PermissionsExt;

    if let Err(error) = std::fs::remove_file(path) {
        if error.kind() != std::io::ErrorKind::NotFound {
            tracing::warn!("Could not remove existing socket file {path}: {error}.");
        }
    }
    let listener = UnixListener::bind(path)?;
    std::fs::set_permissions(path, std::fs::Permissions::from_mode(permissions))?;
    tracing::info!("Unix socket listener bound to {path} with permissions {permissions:o}");
    Ok(listener)
}

async fn serve_unix_connection<T, R>(
    runtime: GatewayRuntime<T, R>,
    unix_stream: UnixStream,
    admission: TcpConnectionAdmission,
) where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    let connection_id = Uuid::new_v4();
    let connection_activity_id = connection_id.to_string();
    let mut connection_log =
        ConnectionLog::new(connection_id, "localhost".to_owned(), "UnixSocket");
    tracing::debug!(
        activity_id = connection_activity_id.as_str(),
        "New Unix socket connection established"
    );
    tracing::info!(
        activity_id = connection_activity_id.as_str(),
        "Unix socket connection established - Connection Id {connection_id}"
    );
    let result = runtime
        .serve(unix_stream, admission, connection_id, None, None)
        .await
        .map_err(|error| wire::error_to_documentdb(&error));
    connection_log.finish(&result);
}

fn spawn_tcp_connection<T, R>(
    tasks: &mut JoinSet<()>,
    runtime: &GatewayRuntime<T, R>,
    stream: TcpStream,
    peer: std::net::SocketAddr,
    listener: &'static str,
) where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    let connection =
        NacelleConnectionMeta::tcp(Some(peer), stream.local_addr().ok()).with_listener(listener);
    match runtime.admit_connection(connection) {
        Ok(admission) => {
            tasks.spawn(serve_tcp_connection(
                runtime.clone(),
                stream,
                peer,
                admission,
            ));
        }
        Err(error) => runtime.record_connection_rejection("tcp", &error),
    }
}

fn log_connection_result(result: std::result::Result<(), tokio::task::JoinError>) {
    if let Err(error) = result {
        tracing::error!("Gateway runtime connection task failed: {error:?}.");
    }
}

/// Reaps every connection task that has already completed.
pub(super) fn drain_completed_connections(tasks: &mut JoinSet<()>) {
    while let Some(result) = tasks.try_join_next() {
        log_connection_result(result);
    }
}

async fn drain_connections(tasks: &mut JoinSet<()>) {
    let deadline = tokio::time::Instant::now() + SHUTDOWN_DRAIN_TIMEOUT;
    while !tasks.is_empty() {
        tokio::select! {
            result = tasks.join_next() => {
                if let Some(result) = result {
                    log_connection_result(result);
                }
            }
            () = tokio::time::sleep_until(deadline) => {
                tasks.abort_all();
                while let Some(result) = tasks.join_next().await {
                    log_connection_result(result);
                }
                break;
            }
        }
    }
}

fn record_startup(elapsed: Duration, telemetry: Option<&dyn TelemetryProvider>) {
    tracing::info!(
        startup_duration_ms = elapsed.as_millis(),
        "Gateway ready to accept connections."
    );

    match telemetry {
        Some(provider) => provider.record_startup_duration(elapsed),
        None => record_startup_metrics(elapsed),
    }
}

/// Runs the gateway runtime.
///
/// # Errors
///
/// Returns an error if the runtime fails to bind, serve, or shut down its configured
/// listeners.
pub async fn run_gateway<T, R>(
    service_context: ServiceContext,
    telemetry: Option<Box<dyn TelemetryProvider>>,
    request_router: R,
    token: CancellationToken,
) -> Result<()>
where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    let listener_config = ListenerConfig::from(service_context.setup_configuration());
    let (ipv4_listener, ipv6_listener) = create_tcp_listeners(&listener_config).await?;
    tracing::info!("TCP listener(s) bound to port {}", listener_config.port());
    let unix_socket_path = listener_config.unix_socket_path().map(ToOwned::to_owned);
    let unix_listener = if let Some(path) = unix_socket_path.as_deref() {
        Some(create_unix_socket_listener(
            path,
            listener_config.unix_socket_permissions(),
        )?)
    } else {
        tracing::info!("Unix socket disabled (not configured)");
        None
    };
    record_startup(
        STARTUP_INSTANT
            .get_or_init(tokio::time::Instant::now)
            .elapsed(),
        telemetry.as_deref(),
    );
    let runtime =
        GatewayRuntime::<T, R>::new(service_context, telemetry, request_router, token.clone())
            .map_err(|error| wire::error_to_documentdb(&error))?;
    let mut connections = JoinSet::new();

    loop {
        drain_completed_connections(&mut connections);
        tokio::select! {
            result = async {
                match &ipv4_listener {
                    Some(listener) => listener.accept().await,
                    None => std::future::pending().await,
                }
            }, if ipv4_listener.is_some() => {
                match result {
                    Ok((stream, peer)) => {
                        spawn_tcp_connection(
                            &mut connections, &runtime, stream, peer, "gateway-ipv4",
                        );
                    }
                    Err(error) => tracing::error!("Failed to accept a TCP connection (IPv4): {error:?}."),
                }
            }
            result = async {
                match &ipv6_listener {
                    Some(listener) => listener.accept().await,
                    None => std::future::pending().await,
                }
            }, if ipv6_listener.is_some() => {
                match result {
                    Ok((stream, peer)) => {
                        spawn_tcp_connection(
                            &mut connections, &runtime, stream, peer, "gateway-ipv6",
                        );
                    }
                    Err(error) => tracing::error!("Failed to accept a TCP connection (IPv6): {error:?}."),
                }
            }
            result = async {
                match &unix_listener {
                    Some(listener) => listener.accept().await,
                    None => std::future::pending().await,
                }
            }, if unix_listener.is_some() => {
                match result {
                    Ok((stream, _)) => {
                        let connection = NacelleConnectionMeta::unix_socket(
                            unix_socket_path.as_ref().map(Into::into),
                        ).with_listener("gateway-unix");
                        match runtime.admit_connection(connection) {
                            Ok(admission) => {
                                connections.spawn(serve_unix_connection(
                                    runtime.clone(), stream, admission,
                                ));
                            }
                            Err(error) => {
                                runtime.record_connection_rejection("unix_socket", &error);
                            }
                        }
                    }
                    Err(error) => tracing::error!("Failed to accept a Unix socket connection: {error:?}."),
                }
            }
            result = connections.join_next(), if !connections.is_empty() => {
                if let Some(result) = result {
                    log_connection_result(result);
                }
            }
            () = token.cancelled() => break,
        }
    }

    drop(ipv4_listener);
    drop(ipv6_listener);
    drop(unix_listener);
    drain_connections(&mut connections).await;
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use openssl::ssl::{SslConnector, SslMethod, SslVerifyMode};
    use tokio::{io::AsyncWriteExt, net::TcpListener};
    use tracing::instrument::WithSubscriber;
    use tracing_subscriber::prelude::*;

    use super::*;
    use crate::{
        postgres::DocumentDBDataClient,
        runtime::v2::tests::support::{build_op_msg_request, read_wire_response},
        service::DefaultRequestRouter,
        testing::{logs::LogCapture, test_connection_context, TestDynamicConfiguration},
    };

    #[tokio::test]
    async fn tls_setup_transfers_one_admission_into_serving() {
        let configuration = TestDynamicConfiguration::default();
        configuration.set_u64("gateway_max_client_connections", 1);
        configuration.set_u64("gateway_max_client_connection_per_second", 1);
        let context = test_connection_context(false, Arc::new(configuration), None).await;
        let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
            context.service_context.as_ref().clone(),
            None,
            DefaultRequestRouter {},
            CancellationToken::new(),
        )
        .expect("runtime configuration");
        let listener = TcpListener::bind("127.0.0.1:0").await.expect("bind");
        let client = TcpStream::connect(listener.local_addr().expect("local address"))
            .await
            .expect("connect");
        let (stream, peer) = listener.accept().await.expect("accept");
        let admission = runtime
            .admit_connection(
                NacelleConnectionMeta::tcp(Some(peer), stream.local_addr().ok())
                    .with_listener("gateway-ipv4"),
            )
            .expect("admit before TLS setup");
        let capture = LogCapture::new("documentdb_gateway_core::runtime::connection_log");
        let server = tokio::spawn(
            serve_tcp_connection(runtime, stream, peer, admission)
                .with_subscriber(tracing_subscriber::registry().with(capture.clone())),
        );

        let mut connector =
            SslConnector::builder(SslMethod::tls_client()).expect("client TLS builder");
        connector.set_verify(SslVerifyMode::NONE);
        let ssl = connector
            .build()
            .configure()
            .expect("client TLS configuration")
            .into_ssl("handoff.example.com")
            .expect("client SSL");
        let mut client = SslStream::new(ssl, client).expect("TLS client");
        tokio::time::timeout(Duration::from_secs(5), async {
            Pin::new(&mut client)
                .connect()
                .await
                .expect("TLS handshake");
            client
                .write_all(&build_op_msg_request(1, 0))
                .await
                .expect("write request");
            assert!(!read_wire_response(&mut client).await.is_empty());
            client.shutdown().await.expect("TLS shutdown");
        })
        .await
        .expect("TLS setup and serving should complete");
        drop(client);
        tokio::time::timeout(Duration::from_secs(5), server)
            .await
            .expect("server should close")
            .expect("server should join");
        let events = capture.events();
        assert_eq!(events.len(), 1, "{events:?}");
        assert_eq!(events[0].fields["close_reason"], "completed");
        assert_eq!(
            events[0].fields["host_name_from_sni"],
            "handoff.example.com"
        );
    }

    #[tokio::test]
    async fn connection_logs_cover_tcp_setup_failure_and_unix_eof() {
        let configuration = TestDynamicConfiguration::default();
        configuration.set_u64("gateway_max_client_connections", 1);
        let context = test_connection_context(false, Arc::new(configuration), None).await;
        let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
            context.service_context.as_ref().clone(),
            None,
            DefaultRequestRouter {},
            CancellationToken::new(),
        )
        .expect("runtime configuration");
        let capture = LogCapture::new("documentdb_gateway_core::runtime::connection_log");
        let _guard =
            tracing::subscriber::set_default(tracing_subscriber::registry().with(capture.clone()));
        tracing::callsite::rebuild_interest_cache();

        let listener = TcpListener::bind("127.0.0.1:0").await.expect("bind");
        let client = TcpStream::connect(listener.local_addr().expect("local address"))
            .await
            .expect("connect");
        let (stream, peer) = listener.accept().await.expect("accept");
        let client_ssl = SslConnector::builder(SslMethod::tls_client())
            .expect("client TLS builder")
            .build()
            .configure()
            .expect("client TLS configuration")
            .into_ssl("diagnostic.example.com")
            .expect("client SSL");
        let mut client = SslStream::new(client_ssl, client).expect("TLS client");
        let (server_result, client_result) = tokio::join!(
            tokio::time::timeout(
                Duration::from_secs(5),
                serve_tcp_connection(
                    runtime.clone(),
                    stream,
                    peer,
                    runtime
                        .admit_connection(
                            NacelleConnectionMeta::tcp(Some(peer), None)
                                .with_listener("gateway-ipv4"),
                        )
                        .expect("TCP admission"),
                ),
            ),
            tokio::time::timeout(Duration::from_secs(5), Pin::new(&mut client).connect())
        );
        server_result.expect("failed TLS setup should terminate");
        assert!(
            client_result
                .expect("client handshake should finish")
                .is_err(),
            "the client must reject the untrusted server certificate"
        );

        let (client, server) = UnixStream::pair().expect("socket pair");
        drop(client);
        tokio::time::timeout(
            Duration::from_secs(5),
            serve_unix_connection(
                runtime.clone(),
                server,
                runtime
                    .admit_connection(
                        NacelleConnectionMeta::unix_socket(Some("test.sock".into()))
                            .with_listener("gateway-unix"),
                    )
                    .expect("Unix admission"),
            ),
        )
        .await
        .expect("Unix EOF should terminate");

        let events = capture.events();
        assert_eq!(events.len(), 3, "{events:?}");
        assert_eq!(events[0].level, tracing::Level::ERROR);
        assert_eq!(events[1].level, tracing::Level::INFO);
        assert_eq!(events[1].fields["close_reason"], "error");
        assert_eq!(events[1].fields["transport"], "TCP");
        assert_eq!(events[1].fields["client_ip"], "127.0.0.1");
        assert_eq!(
            events[1].fields["host_name_from_sni"],
            "diagnostic.example.com"
        );
        assert_eq!(
            events[0].fields["connection_id"],
            events[1].fields["connection_id"]
        );
        assert_eq!(events[2].level, tracing::Level::INFO);
        assert_eq!(events[2].fields["close_reason"], "completed");
        assert_eq!(events[2].fields["transport"], "UnixSocket");
        assert_ne!(
            events[1].fields["connection_id"],
            events[2].fields["connection_id"]
        );
    }
}
