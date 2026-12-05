/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * documentdb_gateway_core/src/runtime/v2/connection.rs
 *
 *-------------------------------------------------------------------------
 */

//! Owns connection admission, serial serving, and bounded writer shutdown.

use std::{sync::Arc, time::Duration};

use nacelle::{
    core::{
        NacelleConnectionAccounting, NacelleConnectionLimits, NacelleConnectionMeta, NacelleError,
        NacelleLimits, NacelleRequestMetrics, NacelleRuntimeState, NacelleTelemetry,
        NacelleTelemetryConfig, NacelleTelemetryDiagnostics, NacelleTransport,
    },
    tcp::{
        connection::serve_serial_stream_with_admission, NacelleTcpConfig, NacelleTcpLimits,
        ResponseWritePolicy, SerialHandlerAdapter, TcpConnectionAdmission, TcpRequestBodyMode,
    },
};
use tokio::io::{AsyncRead, AsyncWrite};
use tokio_util::sync::CancellationToken;
use uuid::Uuid;

use crate::{
    context::ServiceContext,
    postgres::PgDataClient,
    runtime::v2::{
        handler::GatewayRuntimeHandler,
        protocol::{gateway_max_frame_len, GatewayWireProtocol},
    },
    service::RequestRouter,
    telemetry::TelemetryProvider,
};

const CONNECTION_WRITER_SHUTDOWN_TIMEOUT: Duration = Duration::from_secs(15);

pub(super) struct GatewayRuntime<T, R> {
    protocol: Arc<GatewayWireProtocol>,
    handler: Arc<SerialHandlerAdapter<GatewayRuntimeHandler<T, R>>>,
    config: NacelleTcpConfig,
    telemetry: NacelleTelemetry,
    runtime_state: NacelleRuntimeState,
    service_context: ServiceContext,
}

impl<T, R> Clone for GatewayRuntime<T, R> {
    fn clone(&self) -> Self {
        Self {
            protocol: Arc::clone(&self.protocol),
            handler: Arc::clone(&self.handler),
            config: self.config.clone(),
            telemetry: self.telemetry.clone(),
            runtime_state: self.runtime_state.clone(),
            service_context: self.service_context.clone(),
        }
    }
}

impl<T, R> GatewayRuntime<T, R>
where
    T: PgDataClient + 'static,
    R: RequestRouter<T> + Send + 'static,
{
    /// Creates the shared runtime used by all gateway listeners.
    ///
    /// # Errors
    ///
    /// Returns an error if the configured connection limits cannot be installed.
    pub(super) fn new(
        service_context: ServiceContext,
        telemetry_provider: Option<Box<dyn TelemetryProvider>>,
        request_router: R,
        shutdown_token: CancellationToken,
    ) -> std::result::Result<Self, NacelleError> {
        let configuration = service_context.dynamic_configuration();
        let max_connections = configuration.gateway_max_client_connections().max(1);
        let max_connections_per_second = configuration
            .gateway_max_client_connection_per_second()
            .max(1);
        let runtime_state = NacelleRuntimeState::new_with_connection_limits(
            gateway_limits(&service_context),
            NacelleConnectionLimits {
                max_connections: (max_connections != usize::MAX).then_some(max_connections),
                max_connections_per_second: (max_connections_per_second != usize::MAX)
                    .then_some(max_connections_per_second),
            },
        )?;
        let telemetry = gateway_tcp_telemetry(&service_context);
        telemetry.register_runtime_state(runtime_state.clone());
        let config = gateway_tcp_config(&service_context);
        Ok(Self {
            protocol: Arc::new(GatewayWireProtocol::new(
                service_context.clone(),
                telemetry_provider,
                shutdown_token,
                config.response_buffer_capacity,
            )),
            handler: Arc::new(SerialHandlerAdapter(GatewayRuntimeHandler::new(
                request_router,
            ))),
            config,
            telemetry,
            runtime_state,
            service_context,
        })
    }

    /// Reserves connection capacity and rate budget before transport setup.
    ///
    /// # Errors
    ///
    /// Returns a resource-limit error when connection admission is denied.
    pub(super) fn admit_connection(
        &self,
        connection: NacelleConnectionMeta,
    ) -> std::result::Result<TcpConnectionAdmission, NacelleError> {
        // Exempt loopback connections from connection limits.
        let connection = if connection.peer_ip.is_some_and(|ip| ip.is_loopback()) {
            connection.with_accounting(NacelleConnectionAccounting::Exempt)
        } else {
            connection
        };

        TcpConnectionAdmission::new(&self.runtime_state, &self.telemetry, connection)
    }

    /// Serves one admitted connection and shuts down its writer after serving ends.
    ///
    /// # Errors
    ///
    /// Returns the terminal runtime error produced while serving the connection.
    pub(super) async fn serve<IO>(
        &self,
        mut io: IO,
        admission: TcpConnectionAdmission,
        connection_id: Uuid,
        server_certificate_thumbprint: Option<String>,
        tls_server_name: Option<String>,
    ) -> std::result::Result<(), NacelleError>
    where
        IO: AsyncRead + AsyncWrite + Unpin + Send + 'static,
    {
        serve_serial_stream_with_admission(
            &mut io,
            Arc::new(self.protocol.for_connection(
                connection_id,
                server_certificate_thumbprint,
                tls_server_name,
            )),
            Arc::clone(&self.handler),
            self.config.clone(),
            self.telemetry.clone(),
            self.runtime_state.clone(),
            gateway_tcp_limits(&self.service_context),
            admission,
        )
        .await
    }

    /// Records that connection admission rejected a peer.
    pub(super) fn record_connection_rejection(
        &self,
        transport: &'static str,
        error: &NacelleError,
    ) {
        let reason = match error {
            NacelleError::ResourceLimit(reason) => reason.as_str(),
            _ => "admission",
        };
        self.telemetry
            .connection_rejected(NacelleTransport::new(transport), reason);
    }

    /// Returns the gateway service context used by this runtime.
    #[must_use]
    pub(super) const fn service_context(&self) -> &ServiceContext {
        &self.service_context
    }
}

fn gateway_tcp_config(service_context: &ServiceContext) -> NacelleTcpConfig {
    let setup_configuration = service_context.setup_configuration();
    NacelleTcpConfig::default()
        .with_read_buffer_capacity(setup_configuration.stream_read_buffer_size())
        .with_response_buffer_capacity(setup_configuration.stream_write_buffer_size())
        .with_max_frame_len(gateway_max_frame_len())
        .with_request_body_mode(TcpRequestBodyMode::Streaming)
        .with_response_write_policy(ResponseWritePolicy::Immediate)
}

fn gateway_limits(service_context: &ServiceContext) -> NacelleLimits {
    let max_frame_len = gateway_max_frame_len();

    let max_client_connections = service_context
        .dynamic_configuration()
        .gateway_max_client_connections();

    NacelleLimits::default()
        .with_max_in_flight_requests(max_client_connections)
        .with_max_streaming_tasks(max_client_connections)
        .with_max_request_body_bytes(max_frame_len)
        .with_max_response_body_bytes(max_frame_len)
        .without_handler_timeout()
}

fn gateway_tcp_limits(service_context: &ServiceContext) -> NacelleTcpLimits {
    NacelleTcpLimits::default()
        .with_shutdown_timeout(CONNECTION_WRITER_SHUTDOWN_TIMEOUT)
        .with_idle_timeout(Duration::from_secs(
            service_context
                .dynamic_configuration()
                .socket_connection_idle_timeout_sec(),
        ))
        .without_read_timeout()
        .without_write_timeout()
}

fn gateway_tcp_telemetry(service_context: &ServiceContext) -> NacelleTelemetry {
    NacelleTelemetry::new().with_config(gateway_telemetry_config(
        service_context.request_metrics_enabled(),
    ))
}

/// Returns the request metrics controlled by gateway telemetry configuration.
pub(super) fn gateway_telemetry_config(enabled: bool) -> NacelleTelemetryConfig {
    NacelleTelemetryConfig {
        request_metrics: if enabled {
            NacelleRequestMetrics::CountersAndBytes
        } else {
            NacelleRequestMetrics::Off
        },
        diagnostics: NacelleTelemetryDiagnostics {
            request_in_flight: enabled,
            ..NacelleTelemetryDiagnostics::default()
        },
        ..NacelleTelemetryConfig::default()
    }
}
