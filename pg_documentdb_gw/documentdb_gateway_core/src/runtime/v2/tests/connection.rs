/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * documentdb_gateway_core/src/runtime/v2/tests/connection.rs
 *
 *-------------------------------------------------------------------------
 */

//! Tests connection cleanup, listener supervision, and transport detection.

use std::sync::{
    atomic::{AtomicUsize, Ordering},
    Arc,
};

use nacelle::core::{
    NacelleConfigurationError, NacelleConnectionMeta, NacelleError, NacelleRequestMetrics,
    NacelleResourceLimitReason,
};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    task::JoinSet,
};
use uuid::Uuid;

use crate::{
    postgres::DocumentDBDataClient,
    runtime::v2::{
        connection::{gateway_telemetry_config, GatewayRuntime},
        listener::{
            create_unix_socket_listener, detect_tls_handshake, drain_completed_connections,
        },
        tests::support::{
            build_op_msg_request, connected_tcp_pair, read_wire_response, test_service_context,
            TestDynamicConfiguration,
        },
    },
    service::DefaultRequestRouter,
};

#[test]
fn request_metrics_follow_gateway_telemetry_setting() {
    for enabled in [false, true] {
        let config = gateway_telemetry_config(enabled);
        assert_eq!(
            config.request_metrics,
            if enabled {
                NacelleRequestMetrics::CountersAndBytes
            } else {
                NacelleRequestMetrics::Off
            }
        );
        assert_eq!(config.diagnostics.request_in_flight, enabled);
        assert!(!config.diagnostics.request_duration);
        assert!(!config.diagnostics.tcp_phase_duration);
    }
}

#[tokio::test(start_paused = true)]
async fn connection_admission_preserves_global_rate_and_setup_capacity() {
    let configuration = TestDynamicConfiguration::default();
    configuration.set_u64("gateway_max_client_connections", 1);
    configuration.set_u64("gateway_max_client_connection_per_second", 2);
    let context = test_service_context(configuration).await;
    let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
        context,
        None,
        DefaultRequestRouter {},
        tokio_util::sync::CancellationToken::new(),
    )
    .expect("runtime should configure");
    let first = runtime
        .admit_connection(NacelleConnectionMeta::tcp(
            Some("192.0.2.1:1234".parse().expect("test peer")),
            None,
        ))
        .expect("first connection should enter setup");
    assert!(matches!(
        runtime
            .clone()
            .admit_connection(NacelleConnectionMeta::unix_socket(None)),
        Err(NacelleError::ResourceLimit(
            NacelleResourceLimitReason::Connections
        ))
    ));
    drop(first);
    assert!(matches!(
        runtime.admit_connection(NacelleConnectionMeta::tcp(
            Some("[2001:db8::1]:1234".parse().expect("another test peer")),
            None,
        )),
        Err(NacelleError::ResourceLimit(
            NacelleResourceLimitReason::ConnectionRate
        ))
    ));

    tokio::time::advance(std::time::Duration::from_secs(1)).await;
    drop(
        runtime
            .admit_connection(NacelleConnectionMeta::unix_socket(None))
            .expect("a new rate window should admit"),
    );
}

#[tokio::test(start_paused = true)]
async fn connection_admission_exempts_only_loopback_peers() {
    let configuration = TestDynamicConfiguration::default();
    configuration.set_u64("gateway_max_client_connections", 1);
    configuration.set_u64("gateway_max_client_connection_per_second", 1);
    let context = test_service_context(configuration).await;

    for peer in ["127.0.0.1:1234", "127.0.0.2:1234", "[::1]:1234"] {
        let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
            context.clone(),
            None,
            DefaultRequestRouter {},
            tokio_util::sync::CancellationToken::new(),
        )
        .expect("runtime should configure");
        let loopback = NacelleConnectionMeta::tcp(Some(peer.parse().expect("loopback peer")), None);
        let remote = NacelleConnectionMeta::tcp(
            Some("192.0.2.1:1234".parse().expect("non-loopback peer")),
            None,
        );
        let first_loopback = runtime
            .admit_connection(loopback.clone())
            .expect("loopback should enter setup");
        let remote_admission = runtime
            .admit_connection(remote.clone())
            .expect("loopback should consume neither connection capacity nor rate budget");
        let second_loopback = runtime
            .admit_connection(loopback)
            .expect("loopback should bypass exhausted capacity and rate budget");

        assert!(matches!(
            runtime.admit_connection(remote.clone()),
            Err(NacelleError::ResourceLimit(
                NacelleResourceLimitReason::ConnectionRate
            ))
        ));
        tokio::time::advance(std::time::Duration::from_secs(1)).await;
        assert!(matches!(
            runtime.admit_connection(remote),
            Err(NacelleError::ResourceLimit(
                NacelleResourceLimitReason::Connections
            ))
        ));

        drop((first_loopback, remote_admission, second_loopback));
    }
}

#[tokio::test(start_paused = true)]
async fn runtime_admits_one_connection_at_the_configured_limit() {
    let configuration = TestDynamicConfiguration::default();
    configuration.set_u64("gateway_max_client_connections", 1);
    configuration.set_u64("gateway_max_client_connection_per_second", 2);
    let context = test_service_context(configuration).await;
    let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
        context,
        None,
        DefaultRequestRouter {},
        tokio_util::sync::CancellationToken::new(),
    )
    .expect("runtime should configure");
    let admission = runtime
        .admit_connection(NacelleConnectionMeta::tcp(None, None))
        .expect("connection should reserve capacity before serving");
    let (mut client, server) = tokio::io::duplex(1024);
    let serving_runtime = runtime.clone();
    let server_task = tokio::spawn(async move {
        let serving = serving_runtime.serve(server, admission, Uuid::new_v4(), None, None);
        let future_bytes = std::mem::size_of_val(&serving);
        assert!(
            future_bytes < 16 * 1024,
            "gateway serving future exceeds the inline budget: {future_bytes} bytes"
        );
        serving.await
    });
    client
        .write_all(&build_op_msg_request(1, 0))
        .await
        .expect("request should write");
    assert!(!read_wire_response(&mut client).await.is_empty());

    assert!(matches!(
        runtime.admit_connection(NacelleConnectionMeta::tcp(None, None)),
        Err(NacelleError::ResourceLimit(
            NacelleResourceLimitReason::Connections
        ))
    ));
    drop(client);
    server_task
        .await
        .expect("server should join")
        .expect("connection should close");

    let (peer, server) = tokio::io::duplex(1024);
    drop(peer);
    tokio::time::advance(std::time::Duration::from_secs(1)).await;
    let admission = runtime
        .admit_connection(NacelleConnectionMeta::tcp(None, None))
        .expect("closed connections should release capacity");
    runtime
        .serve(server, admission, Uuid::new_v4(), None, None)
        .await
        .expect("closed connections should release capacity");
}

#[tokio::test]
async fn runtime_setup_failure_and_cancellation_release_connection_capacity() {
    let configuration = TestDynamicConfiguration::default();
    configuration.set_u64("gateway_max_client_connections", 1);
    let runtime = GatewayRuntime::<DocumentDBDataClient, _>::new(
        test_service_context(configuration).await,
        None,
        DefaultRequestRouter {},
        tokio_util::sync::CancellationToken::new(),
    )
    .expect("runtime should configure");

    for fail in [false, true] {
        let admission = runtime
            .admit_connection(NacelleConnectionMeta::tcp(None, None))
            .expect("setup should reserve capacity");
        let (mut client, server) = tokio::io::duplex(1024);
        let mut setup = Box::pin(admission.setup(async move {
            let _server = server;
            if fail {
                Err(NacelleError::ConnectionClosed)
            } else {
                std::future::pending::<std::result::Result<(), NacelleError>>().await
            }
        }));
        if fail {
            assert!(matches!(setup.await, Err(NacelleError::ConnectionClosed)));
        } else {
            assert!(std::future::poll_fn(|context| {
                std::task::Poll::Ready(std::future::Future::poll(setup.as_mut(), context))
            })
            .await
            .is_pending());
            assert!(matches!(
                runtime.admit_connection(NacelleConnectionMeta::unix_socket(None)),
                Err(NacelleError::ResourceLimit(
                    NacelleResourceLimitReason::Connections
                ))
            ));
            drop(setup);
        }
        assert_eq!(
            client
                .read(&mut [0_u8])
                .await
                .expect("cancelled setup should close I/O"),
            0
        );
        drop(
            runtime
                .admit_connection(NacelleConnectionMeta::unix_socket(None))
                .expect("finished setup should release capacity"),
        );
    }
}

#[tokio::test]
async fn runtime_rejects_another_runtimes_admission_and_releases_capacity() {
    let configuration = TestDynamicConfiguration::default();
    configuration.set_u64("gateway_max_client_connections", 1);
    let context = test_service_context(configuration).await;
    let origin = GatewayRuntime::<DocumentDBDataClient, _>::new(
        context.clone(),
        None,
        DefaultRequestRouter {},
        tokio_util::sync::CancellationToken::new(),
    )
    .expect("origin should configure");
    let target = GatewayRuntime::<DocumentDBDataClient, _>::new(
        context,
        None,
        DefaultRequestRouter {},
        tokio_util::sync::CancellationToken::new(),
    )
    .expect("target should configure");
    let admission = origin
        .admit_connection(NacelleConnectionMeta::tcp(None, None))
        .expect("origin should admit");
    let (mut client, server) = tokio::io::duplex(1024);
    client
        .write_all(&build_op_msg_request(1, 0))
        .await
        .expect("request should write");
    assert!(matches!(
        target
            .serve(server, admission, Uuid::new_v4(), None, None)
            .await,
        Err(NacelleError::Configuration(
            NacelleConfigurationError::ConnectionAdmissionRuntime
        ))
    ));
    assert_eq!(
        client
            .read(&mut [0_u8])
            .await
            .expect("rejected handoff should close I/O"),
        0
    );
    drop(
        origin
            .admit_connection(NacelleConnectionMeta::tcp(None, None))
            .expect("rejected handoff should release origin capacity"),
    );
}

#[tokio::test]
async fn completed_connection_tasks_are_eagerly_drained() {
    const TASK_COUNT: usize = 64;
    let mut tasks = JoinSet::<()>::new();
    let completed = Arc::new(AtomicUsize::new(0));
    for _ in 0..TASK_COUNT {
        let completed = Arc::clone(&completed);
        tasks.spawn(async move {
            completed.fetch_add(1, Ordering::Release);
        });
    }
    while completed.load(Ordering::Acquire) != TASK_COUNT {
        tokio::task::yield_now().await;
    }
    tokio::task::yield_now().await;

    drain_completed_connections(&mut tasks);

    assert!(tasks.is_empty());
}

#[tokio::test]
async fn tls_detection_distinguishes_plaintext() {
    let (mut client, server) = connected_tcp_pair().await;
    client
        .write_all(&[0x01, 0x00, 0x00])
        .await
        .expect("plaintext prefix should write");

    assert!(!detect_tls_handshake(&server, Uuid::new_v4())
        .await
        .expect("plaintext detection should succeed"));
}

#[tokio::test]
async fn tls_detection_accepts_handshake_prefix() {
    let (mut client, server) = connected_tcp_pair().await;
    client
        .write_all(&[0x16, 0x03, 0x03])
        .await
        .expect("TLS prefix should write");

    assert!(detect_tls_handshake(&server, Uuid::new_v4())
        .await
        .expect("TLS detection should succeed"));
}

#[cfg(unix)]
#[tokio::test]
async fn unix_listener_applies_permissions() {
    use std::os::unix::fs::PermissionsExt;

    let path = std::env::temp_dir().join(format!(
        "documentdb-runtime-serial-test-{}.sock",
        std::process::id()
    ));
    let path_string = path.to_string_lossy();
    let listener =
        create_unix_socket_listener(&path_string, 0o640).expect("Unix listener should bind");

    assert_eq!(
        std::fs::metadata(&path)
            .expect("socket metadata should exist")
            .permissions()
            .mode()
            & 0o777,
        0o640
    );

    drop(listener);
    std::fs::remove_file(path).expect("test socket should be removed");
}
