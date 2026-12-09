/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * SPDX-License-Identifier: MIT
 *
 * documentdb_gateway_core/src/runtime/v2/protocol.rs
 *
 *-------------------------------------------------------------------------
 */

//! Decodes gateway requests and adapts them to the serial runtime protocol.

use std::{
    fmt::{Display, Formatter},
    net::IpAddr,
    sync::atomic::{AtomicBool, Ordering},
};

use bytes::{Buf, Bytes, BytesMut};
use nacelle::{
    codec::MessageDecoder,
    core::{pipeline::ConnectionInfo, NacelleBody, NacelleError, NacelleResourceLimitReason},
    tcp::{DecodedRequest, FrameBuffer, Protocol, TcpCompletion},
};
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;
use uuid::Uuid;

use crate::{
    context::{ConnectionContext, ServiceContext},
    error::{DocumentDBError, ErrorCode},
    protocol::{
        header::Header, opcode::OpCode, MAX_MESSAGE_USIZE_BYTES, MAX_PRE_AUTH_MESSAGE_USIZE_BYTES,
        MESSAGE_SIZE_EXCEEDED_ERROR,
    },
    responses::error_to_raw_document_buf,
    runtime::v2::{
        handler::GatewayConnectionState,
        wire::{append_op_msg_response, append_wire_response},
    },
    telemetry::TelemetryProvider,
};

const MORE_TO_COME_FLAG: u32 = 1 << 1;

#[derive(Debug, Clone)]
pub(super) enum GatewayDecodeError {
    BadValue(String),
    MessageSizeExceeded,
}

impl GatewayDecodeError {
    fn documentdb_error(&self) -> DocumentDBError {
        match self {
            Self::BadValue(message) => DocumentDBError::bad_value(message.clone()),
            Self::MessageSizeExceeded => DocumentDBError::message_size_exceeded(),
        }
    }
}

impl Display for GatewayDecodeError {
    fn fmt(&self, f: &mut Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::BadValue(message) => f.write_str(message),
            Self::MessageSizeExceeded => f.write_str(MESSAGE_SIZE_EXCEEDED_ERROR),
        }
    }
}

impl std::error::Error for GatewayDecodeError {}

#[derive(Debug, Clone)]
pub(super) struct GatewayWireRequest {
    header: Header,
    is_one_way: bool,
    decode_error: Option<GatewayDecodeError>,
    read_request_start: Instant,
}

impl GatewayWireRequest {
    /// Returns the decoded wire header.
    #[must_use]
    pub(super) const fn header(&self) -> Header {
        self.header
    }

    /// Returns whether processing must complete without a response.
    #[must_use]
    pub(super) const fn is_one_way(&self) -> bool {
        self.is_one_way
    }

    /// Returns a deferred decoding error, if the request head was malformed.
    #[must_use]
    pub(super) fn decode_error(&self) -> Option<GatewayDecodeError> {
        self.decode_error.clone()
    }

    /// Returns when reading this request began.
    #[must_use]
    pub(super) const fn read_request_start(&self) -> Instant {
        self.read_request_start
    }
}

#[derive(Debug, Clone, Copy)]
pub(super) struct GatewayErrorContext {
    header: Option<Header>,
    is_one_way: bool,
}

#[derive(Debug, Clone)]
pub(super) struct GatewayRequestDecoder {
    max_frame_len: usize,
    read_request_start: Option<Instant>,
}

impl GatewayRequestDecoder {
    /// Creates a request decoder bounded by the maximum wire frame length.
    #[must_use]
    pub(super) const fn new(max_frame_len: usize) -> Self {
        Self {
            max_frame_len,
            read_request_start: None,
        }
    }
}

impl MessageDecoder for GatewayRequestDecoder {
    type Message = DecodedRequest<GatewayWireRequest>;
    type Error = NacelleError;

    fn decode(
        &mut self,
        input: &mut BytesMut,
    ) -> std::result::Result<Option<Self::Message>, Self::Error> {
        if input.len() < Header::LENGTH {
            return Ok(None);
        }
        let read_request_start = *self.read_request_start.get_or_insert_with(Instant::now);

        let message_length = i32::from_le_bytes([input[0], input[1], input[2], input[3]]);
        let request_id = i32::from_le_bytes([input[4], input[5], input[6], input[7]]);
        let response_to = i32::from_le_bytes([input[8], input[9], input[10], input[11]]);
        let op_code = OpCode::from_value(i32::from_le_bytes([
            input[12], input[13], input[14], input[15],
        ]));
        let error_header = Header::new(Header::LENGTH_I32, request_id, response_to, op_code)
            .map_err(NacelleError::protocol)?;
        let header = match Header::new(message_length, request_id, response_to, op_code) {
            Ok(header) => header,
            Err(error) => {
                self.read_request_start = None;
                let decode_error = if error.error_code() == ErrorCode::InvalidLength {
                    GatewayDecodeError::MessageSizeExceeded
                } else {
                    GatewayDecodeError::BadValue(error.error_message_user().to_owned())
                };
                return Ok(Some(decode_error_request(
                    input,
                    error_header,
                    decode_error,
                    read_request_start,
                )));
            }
        };
        let message_len =
            usize::try_from(header.message_length()).map_err(NacelleError::protocol)?;

        if message_len > self.max_frame_len {
            self.read_request_start = None;
            return Ok(Some(decode_error_request(
                input,
                error_header,
                GatewayDecodeError::MessageSizeExceeded,
                read_request_start,
            )));
        }

        if header.op_code() == OpCode::Msg
            && message_len < Header::LENGTH + std::mem::size_of::<u32>()
        {
            self.read_request_start = None;
            return Ok(Some(decode_error_request(
                input,
                error_header,
                GatewayDecodeError::BadValue(
                    "OP_MSG frame is too short to contain message flags".to_owned(),
                ),
                read_request_start,
            )));
        }

        if header.op_code() == OpCode::Msg
            && input.len() < Header::LENGTH + std::mem::size_of::<u32>()
        {
            return Ok(None);
        }

        let is_one_way = match header.op_code() {
            OpCode::Msg => {
                let flags = u32::from_le_bytes([
                    input[Header::LENGTH],
                    input[Header::LENGTH + 1],
                    input[Header::LENGTH + 2],
                    input[Header::LENGTH + 3],
                ]);
                flags & MORE_TO_COME_FLAG != 0
            }
            #[expect(deprecated, reason = "OP_INSERT is a one-way legacy operation")]
            OpCode::Insert => true,
            _ => false,
        };

        self.read_request_start = None;
        input.advance(Header::LENGTH);
        Ok(Some(DecodedRequest {
            request: GatewayWireRequest {
                header,
                is_one_way,
                decode_error: None,
                read_request_start,
            },
            body_len: message_len - Header::LENGTH,
        }))
    }
}

fn decode_error_request(
    input: &mut BytesMut,
    header: Header,
    decode_error: GatewayDecodeError,
    read_request_start: Instant,
) -> DecodedRequest<GatewayWireRequest> {
    input.advance(Header::LENGTH);
    DecodedRequest {
        request: GatewayWireRequest {
            header,
            is_one_way: false,
            decode_error: Some(decode_error),
            read_request_start,
        },
        body_len: 0,
    }
}

/// Records whether the last body-size check on this connection applied the
/// pre-authentication limit.
///
/// `max_request_body_bytes` sees the connection state but `error_response` does
/// not, so this carries the decision between them. Nacelle serves each
/// connection serially, so the flag always describes the request being failed.
/// Cloning yields a cleared flag so a protocol template never shares it.
#[derive(Debug, Default)]
struct PreAuthBodyLimit(AtomicBool);

impl Clone for PreAuthBodyLimit {
    fn clone(&self) -> Self {
        Self::default()
    }
}

#[derive(Clone)]
pub(super) struct GatewayWireProtocol {
    service_context: ServiceContext,
    telemetry: Option<Box<dyn TelemetryProvider>>,
    shutdown_token: CancellationToken,
    response_chunk_size: usize,
    connection_id: Option<Uuid>,
    server_certificate_thumbprint: Option<String>,
    tls_server_name: Option<String>,
    pre_auth_body_limit: PreAuthBodyLimit,
}

impl GatewayWireProtocol {
    /// Creates the protocol adapter for a gateway runtime.
    #[must_use]
    pub(super) fn new(
        service_context: ServiceContext,
        telemetry: Option<Box<dyn TelemetryProvider>>,
        shutdown_token: CancellationToken,
        response_chunk_size: usize,
    ) -> Self {
        Self {
            service_context,
            telemetry,
            shutdown_token,
            response_chunk_size,
            connection_id: None,
            server_certificate_thumbprint: None,
            tls_server_name: None,
            pre_auth_body_limit: PreAuthBodyLimit::default(),
        }
    }

    /// Creates a protocol instance scoped to one gateway connection, carrying
    /// the certificate thumbprint and SNI server name captured on its TLS
    /// handshake.
    #[must_use]
    pub(super) fn for_connection(
        &self,
        connection_id: Uuid,
        server_certificate_thumbprint: Option<String>,
        tls_server_name: Option<String>,
    ) -> Self {
        let mut protocol = self.clone();
        protocol.connection_id = Some(connection_id);
        protocol.server_certificate_thumbprint = server_certificate_thumbprint;
        protocol.tls_server_name = tls_server_name;
        protocol
    }
}

impl Protocol for GatewayWireProtocol {
    type Request = GatewayWireRequest;
    type Response = Bytes;
    type ConnectionState = GatewayConnectionState;
    type Decoder = GatewayRequestDecoder;
    type ErrorContext = GatewayErrorContext;
    type ResponseContext = ();

    fn decoder(&self, max_frame_len: usize) -> Self::Decoder {
        GatewayRequestDecoder::new(max_frame_len)
    }

    fn connection_state(&self, connection: &ConnectionInfo) -> Self::ConnectionState {
        GatewayConnectionState::new(
            connection_context_from_info(
                self.service_context.clone(),
                self.telemetry.clone(),
                connection,
                self.connection_id.unwrap_or_else(Uuid::new_v4),
                self.server_certificate_thumbprint.clone(),
                self.tls_server_name.clone(),
            ),
            self.shutdown_token.clone(),
            self.response_chunk_size,
        )
    }

    fn request_wire_bytes(&self, _request: &Self::Request, body_len: usize) -> usize {
        Header::LENGTH + body_len
    }

    fn max_request_body_bytes(
        &self,
        _request: &Self::Request,
        _connection: &ConnectionInfo,
        state: &Self::ConnectionState,
        default_limit: usize,
    ) -> usize {
        let pre_auth = !state.is_authenticated();
        // Write only on transitions so steady-state requests do not dirty the line.
        if self.pre_auth_body_limit.0.load(Ordering::Relaxed) != pre_auth {
            self.pre_auth_body_limit
                .0
                .store(pre_auth, Ordering::Relaxed);
        }
        if pre_auth {
            gateway_pre_auth_max_body_bytes().min(default_limit)
        } else {
            default_limit
        }
    }

    fn response_context(&self, _req: &GatewayWireRequest) -> Self::ResponseContext {}

    fn error_context(&self, req: &GatewayWireRequest) -> Self::ErrorContext {
        let header = match req.header().op_code() {
            #[expect(
                deprecated,
                reason = "OP_QUERY remains supported for legacy handshake clients"
            )]
            OpCode::Msg | OpCode::Query => Some(req.header()),
            _ => None,
        };
        GatewayErrorContext {
            header,
            is_one_way: req.is_one_way(),
        }
    }

    fn apply_response(&self, _context: &mut Self::ResponseContext, _response: &Self::Response) {}

    fn max_response_frame_overhead(&self) -> usize {
        0
    }

    fn response_body(&self, response: Self::Response) -> NacelleBody {
        NacelleBody::bytes(response)
    }

    fn encode_response_chunk(
        &self,
        _context: &mut Self::ResponseContext,
        chunk: Bytes,
        dst: &mut FrameBuffer<'_>,
    ) -> std::result::Result<(), NacelleError> {
        dst.extend_from_slice(&chunk)
    }

    fn encode_response_terminal_chunk(
        &self,
        _context: &mut Self::ResponseContext,
        chunk: Bytes,
        dst: &mut FrameBuffer<'_>,
    ) -> std::result::Result<(), NacelleError> {
        dst.extend_from_slice(&chunk)
    }

    fn encode_response_end(
        &self,
        _context: &mut Self::ResponseContext,
        _dst: &mut FrameBuffer<'_>,
    ) -> std::result::Result<(), NacelleError> {
        Ok(())
    }

    fn error_response(
        &self,
        context: Option<&Self::ErrorContext>,
        error: &NacelleError,
    ) -> Option<TcpCompletion<Self::Response, Self::ResponseContext>> {
        if matches!(error, NacelleError::ConnectionClosed)
            || context.is_some_and(|context| context.is_one_way)
        {
            return None;
        }
        let error = response_error(self.pre_auth_body_limit.0.load(Ordering::Relaxed), error);
        let response = error_to_raw_document_buf(&error, "");
        let mut bytes = BytesMut::new();
        let mut dst = FrameBuffer::new(&mut bytes, gateway_max_frame_len());
        let encoded = match context.and_then(|context| context.header.as_ref()) {
            Some(header) => append_wire_response(header, response.as_bytes(), &mut dst),
            None => append_op_msg_response(0, response.as_bytes(), &mut dst),
        };
        if let Err(error) = encoded {
            tracing::warn!("Failed to encode gateway runtime error response: {error}.");
            return None;
        }
        Some(TcpCompletion::new(bytes.freeze(), ()))
    }
}

/// Maps a runtime failure to the error returned to the client, reporting a
/// body over the pre-authentication limit as `BadValue`.
pub(super) fn response_error(pre_auth_body_limit: bool, error: &NacelleError) -> DocumentDBError {
    if pre_auth_body_limit
        && matches!(
            error,
            NacelleError::ResourceLimit(NacelleResourceLimitReason::RequestBodyBytes)
        )
    {
        return DocumentDBError::pre_auth_message_size_exceeded();
    }
    documentdb_error_from_runtime_error(error)
}

pub(super) fn documentdb_error_from_runtime_error(error: &NacelleError) -> DocumentDBError {
    if let NacelleError::Protocol(source) = error {
        if let Some(decode_error) = source.downcast_ref::<GatewayDecodeError>() {
            return decode_error.documentdb_error();
        }
    }
    if matches!(
        error,
        NacelleError::ResourceLimit(NacelleResourceLimitReason::RequestBodyBytes)
    ) {
        return DocumentDBError::message_size_exceeded();
    }

    DocumentDBError::internal_error(format!("Gateway request failed: {error}."))
}

fn connection_context_from_info(
    service_context: ServiceContext,
    telemetry: Option<Box<dyn TelemetryProvider>>,
    connection: &ConnectionInfo,
    connection_id: Uuid,
    server_certificate_thumbprint: Option<String>,
    tls_server_name: Option<String>,
) -> ConnectionContext {
    let ip_address = connection_peer_ip(connection);
    let transport_protocol = if connection.local_path.is_some() {
        "UnixSocket"
    } else {
        "TCP"
    }
    .to_owned();
    let mut connection_context = ConnectionContext::new(
        service_context,
        telemetry,
        ip_address,
        None,
        connection_id,
        transport_protocol,
    );

    connection_context.set_tls_server_name(tls_server_name);

    if let Some(tls) = connection.tls.as_ref() {
        connection_context.ssl_protocol = tls.protocol.clone().unwrap_or_default();
        connection_context.cipher_type = connection_context
            .service_context
            .tls_provider()
            .ciphersuite_name_to_i32(tls.cipher_suite.as_deref());
        connection_context.set_server_certificate_thumbprint(server_certificate_thumbprint);
    }

    connection_context
}

fn connection_peer_ip(connection: &ConnectionInfo) -> String {
    match connection.peer_ip {
        Some(IpAddr::V6(ipv6)) => ipv6
            .to_ipv4_mapped()
            .map_or(IpAddr::V6(ipv6), IpAddr::V4)
            .to_string(),
        Some(ip_address) => ip_address.to_string(),
        None => "localhost".to_owned(),
    }
}

#[must_use]
const fn gateway_pre_auth_max_body_bytes() -> usize {
    MAX_PRE_AUTH_MESSAGE_USIZE_BYTES - Header::LENGTH
}

#[must_use]
/// Returns the maximum complete wire frame length accepted by the gateway.
pub(super) const fn gateway_max_frame_len() -> usize {
    MAX_MESSAGE_USIZE_BYTES
}

#[must_use]
/// Returns the maximum request body length after excluding the wire header.
pub(super) const fn gateway_max_request_body_len() -> usize {
    gateway_max_frame_len().saturating_sub(Header::LENGTH)
}

#[cfg(test)]
/// Returns the one-way `OP_MSG` flag used by decoder tests.
pub(super) const fn more_to_come_flag() -> u32 {
    MORE_TO_COME_FLAG
}
