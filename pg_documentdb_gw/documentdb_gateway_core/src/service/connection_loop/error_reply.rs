/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/service/connection_loop/error_reply.rs
 *
 *-------------------------------------------------------------------------
 */

use either::Either::Right;
use tokio::{io::AsyncWrite, time::Instant};

use crate::{
    context::ConnectionContext,
    error::{DocumentDBError, ErrorCode, Result},
    protocol::header::Header,
    requests::{request_tracker::RequestTracker, RequestIntervalKind, RequestObservation},
    responses::{self, error_to_raw_document_buf},
    service::connection_loop::response_policy::ResponsePolicy,
    telemetry::{self, client_info},
};

#[expect(
    clippy::too_many_arguments,
    reason = "Error handling function needs all these parameters"
)]
pub(super) async fn log_and_write_error<W>(
    connection_context: &ConnectionContext,
    header: &Header,
    error: &DocumentDBError,
    request: Option<RequestObservation<'_, '_>>,
    writer: &mut W,
    response_policy: ResponsePolicy,
    request_tracker: &RequestTracker,
    activity_id: &str,
    handle_message_start: Option<Instant>,
) -> Result<()>
where
    W: AsyncWrite + Unpin,
{
    let handle_response_start = Instant::now();
    let response = error_to_raw_document_buf(error, activity_id);

    if let Some(start) = handle_message_start {
        request_tracker.record_duration(RequestIntervalKind::HandleMessage, start);
    }

    let response_length = if response_policy.requires_response() {
        let response_length = response.as_bytes().len();

        let write_response_start = Instant::now();
        responses::writer::write_and_flush(header, &response, writer).await?;
        request_tracker.record_duration(RequestIntervalKind::WriteResponse, write_response_start);
        request_tracker.record_duration(RequestIntervalKind::HandleResponse, handle_response_start);

        response_length
    } else {
        0
    };

    // telemetry can block so do it after write and flush.
    telemetry::log_request_failure(error, activity_id, request);

    let collection = telemetry::utils::get_collection_name_or_empty(request).to_owned();

    if connection_context.request_metrics_enabled() {
        telemetry::record_gateway_metrics(
            header,
            request,
            Right((error, response_length)),
            request_tracker,
        );
    }

    if let Some(telemetry) = connection_context.telemetry_provider.as_ref() {
        telemetry.emit_request_event(
            connection_context,
            header,
            request,
            Right((error, response_length)),
            &collection,
            request_tracker,
            activity_id,
            &client_info::parse_client_info(connection_context.client_information.as_ref()),
        );
    }

    Ok(())
}

#[expect(
    clippy::too_many_arguments,
    reason = "Request error reply needs request, tracker, and telemetry context"
)]
pub(super) async fn reply_with_request_error<W>(
    connection_context: &ConnectionContext,
    header: &Header,
    error: &DocumentDBError,
    request: Option<RequestObservation<'_, '_>>,
    writer: &mut W,
    response_policy: ResponsePolicy,
    request_tracker: &RequestTracker,
    activity_id: &str,
    handle_message_start: Option<Instant>,
) where
    W: AsyncWrite + Unpin,
{
    if let Err(write_error) = log_and_write_error(
        connection_context,
        header,
        error,
        request,
        writer,
        response_policy,
        request_tracker,
        activity_id,
        handle_message_start,
    )
    .await
    {
        tracing::error!(
            activity_id = activity_id,
            "Couldn't reply with error {write_error:?}."
        );
    }
}

pub(super) async fn maybe_reply_shutdown<W>(
    connection_context: &ConnectionContext,
    header: &Header,
    writer: &mut W,
    response_policy: ResponsePolicy,
    request_tracker: &RequestTracker,
    activity_id: &str,
    handle_message_start: Instant,
) -> bool
where
    W: AsyncWrite + Unpin,
{
    if !connection_context
        .dynamic_configuration()
        .send_shutdown_responses()
    {
        return false;
    }

    let error = DocumentDBError::documentdb_error(
        ErrorCode::ShutdownInProgress,
        "Graceful shutdown requested".to_owned(),
    );
    reply_with_request_error(
        connection_context,
        header,
        &error,
        None,
        writer,
        response_policy,
        request_tracker,
        activity_id,
        Some(handle_message_start),
    )
    .await;
    true
}

/// Replies with `ShutdownInProgress` and flags the connection to close when the
/// server certificate has rotated. Returns `true` when such a reply was issued.
pub(super) async fn maybe_reply_cert_rotation_closure<W>(
    connection_context: &mut ConnectionContext,
    header: &Header,
    writer: &mut W,
    response_policy: ResponsePolicy,
    request_tracker: &RequestTracker,
    activity_id: &str,
    handle_message_start: Instant,
) -> bool
where
    W: AsyncWrite + Unpin,
{
    if !connection_context.cert_rotation_requires_graceful_closure() {
        return false;
    }

    tracing::warn!(
        activity_id = activity_id,
        "Closing connection gracefully due to certificate rotation."
    );

    let error = DocumentDBError::documentdb_error(
        ErrorCode::ShutdownInProgress,
        "Graceful shutdown requested due to certificate rotation".to_owned(),
    );
    reply_with_request_error(
        connection_context,
        header,
        &error,
        None,
        writer,
        response_policy,
        request_tracker,
        activity_id,
        Some(handle_message_start),
    )
    .await;
    true
}

#[cfg(test)]
mod tests {
    use std::sync::Arc;

    use tokio::io::AsyncReadExt;

    use super::*;
    use crate::{
        protocol::opcode::OpCode,
        requests::{Request, RequestType, WireRequest},
        testing::{
            assert_error_response, assert_header_matches, build_op_msg_parts, build_raw_document,
            decode_op_msg_response, logout_document, test_connection_context,
            RecordingTelemetryProvider, TestDynamicConfiguration,
        },
    };

    async fn execute_maybe_reply_shutdown(
        connection_context: &ConnectionContext,
        header: &Header,
        request_tracker: &RequestTracker,
        activity_id: &str,
        handle_message_start: Instant,
        response_policy: ResponsePolicy,
    ) -> (bool, Vec<u8>) {
        let (mut response_writer, mut response_reader) = tokio::io::duplex(4096);
        let should_stop = maybe_reply_shutdown(
            connection_context,
            header,
            &mut response_writer,
            response_policy,
            request_tracker,
            activity_id,
            handle_message_start,
        )
        .await;
        drop(response_writer);

        let mut response_bytes = Vec::new();
        response_reader
            .read_to_end(&mut response_bytes)
            .await
            .expect("response reader should drain bytes");

        (should_stop, response_bytes)
    }

    #[tokio::test]
    async fn maybe_reply_shutdown_returns_false_when_disabled() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        let connection_context = test_connection_context(false, dynamic_configuration, None).await;
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 51);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_shutdown(
            &connection_context,
            &header,
            &request_tracker,
            "activity-shutdown-disabled",
            Instant::now(),
            ResponsePolicy::respond(),
        )
        .await;

        assert!(
            !should_stop,
            "shutdown reply should be skipped when disabled"
        );
        assert!(
            response_bytes.is_empty(),
            "no response bytes should be written when shutdown replies are disabled"
        );
    }

    #[tokio::test]
    async fn maybe_reply_shutdown_writes_shutdown_error_when_enabled() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_send_shutdown_responses(true);
        let connection_context = test_connection_context(false, dynamic_configuration, None).await;
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 52);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_shutdown(
            &connection_context,
            &header,
            &request_tracker,
            "activity-shutdown-enabled",
            Instant::now(),
            ResponsePolicy::respond(),
        )
        .await;

        assert!(should_stop, "shutdown reply should stop request processing");
        let (response_header, response_document) = decode_op_msg_response(&response_bytes);
        assert_header_matches(
            &response_header,
            response_header.message_length(),
            52,
            52,
            OpCode::Msg,
        );
        assert_error_response(&response_document, ErrorCode::ShutdownInProgress);
    }

    #[tokio::test]
    async fn maybe_reply_shutdown_skips_wire_response_when_not_required() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_send_shutdown_responses(true);
        let connection_context = test_connection_context(false, dynamic_configuration, None).await;
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 53);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_shutdown(
            &connection_context,
            &header,
            &request_tracker,
            "activity-shutdown-no-response",
            Instant::now(),
            ResponsePolicy::no_response(),
        )
        .await;

        assert!(
            should_stop,
            "shutdown handling still stops request processing"
        );
        assert!(
            response_bytes.is_empty(),
            "no wire response should be written when a response is not required"
        );
    }

    #[tokio::test]
    async fn log_and_write_error_writes_error_response_and_emits_failure_event() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        let telemetry_provider = RecordingTelemetryProvider::default();
        let connection_context = test_connection_context(
            true,
            dynamic_configuration,
            Some(Box::new(telemetry_provider.clone())),
        )
        .await;
        let logout_document = logout_document();
        let request = Request::RawBuf(RequestType::Logout, build_raw_document(&logout_document));
        let request_info = request
            .extract_common(true, true)
            .expect("logout request should have valid common fields");
        let wire_request = WireRequest::from_request_and_info(&request, request_info);
        let request_tracker = RequestTracker::new();
        let (header, _) = build_op_msg_parts(&logout_document, 73);
        let error = DocumentDBError::documentdb_error(
            ErrorCode::BadValue,
            "bad request payload".to_owned(),
        );
        let (mut response_writer, mut response_reader) = tokio::io::duplex(4096);

        log_and_write_error(
            &connection_context,
            &header,
            &error,
            Some(RequestObservation::strict(&wire_request)),
            &mut response_writer,
            ResponsePolicy::respond(),
            &request_tracker,
            "activity-log-and-write-error",
            Some(Instant::now()),
        )
        .await
        .expect("error path should serialize and write the response");
        drop(response_writer);

        let mut response_bytes = Vec::new();
        response_reader
            .read_to_end(&mut response_bytes)
            .await
            .expect("response reader should drain bytes");
        let (reply_header, response_document) = decode_op_msg_response(&response_bytes);
        assert_header_matches(
            &reply_header,
            reply_header.message_length(),
            73,
            73,
            OpCode::Msg,
        );
        assert_error_response(&response_document, ErrorCode::BadValue);

        let events = telemetry_provider.events();
        assert_eq!(
            events.len(),
            1,
            "error path should emit one telemetry event"
        );
        assert_eq!(events[0].activity_id(), "activity-log-and-write-error");
        assert_eq!(events[0].collection(), "");
        assert_eq!(events[0].request_type(), Some(RequestType::Logout));
        assert!(
            events[0].is_error(),
            "error event should be marked as an error"
        );
        assert_eq!(
            events[0].error_code_name(),
            Some(ErrorCode::BadValue.to_string().as_str())
        );
        assert_eq!(
            events[0].sub_status_code(),
            0,
            "DocumentDBError variants do not carry a backend sub-status code",
        );
        assert!(
            request_tracker.get_interval_elapsed_time(RequestIntervalKind::HandleResponse) > 0,
            "failed response should record response handling time"
        );
    }

    const ROTATED_THUMBPRINT: &str = "0000000000000000000000000000000000000000";

    async fn execute_maybe_reply_cert_rotation_closure(
        connection_context: &mut ConnectionContext,
        header: &Header,
        request_tracker: &RequestTracker,
        activity_id: &str,
        response_policy: ResponsePolicy,
    ) -> (bool, Vec<u8>) {
        let (mut response_writer, mut response_reader) = tokio::io::duplex(4096);
        let should_stop = maybe_reply_cert_rotation_closure(
            connection_context,
            header,
            &mut response_writer,
            response_policy,
            request_tracker,
            activity_id,
            Instant::now(),
        )
        .await;
        drop(response_writer);

        let mut response_bytes = Vec::new();
        response_reader
            .read_to_end(&mut response_bytes)
            .await
            .expect("response reader should drain bytes");

        (should_stop, response_bytes)
    }

    #[tokio::test]
    async fn cert_rotation_closure_skipped_when_disabled() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        let mut connection_context =
            test_connection_context(false, dynamic_configuration, None).await;
        // Rotation is present, but the feature is disabled.
        connection_context
            .set_server_certificate_thumbprint_for_test(Some(ROTATED_THUMBPRINT.to_owned()));
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 61);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-disabled",
            ResponsePolicy::respond(),
        )
        .await;

        assert!(!should_stop, "closure should be skipped when disabled");
        assert!(
            response_bytes.is_empty(),
            "no response should be written when the feature is disabled"
        );
        assert!(!connection_context.close_after_response());
    }

    #[tokio::test]
    async fn cert_rotation_closure_skipped_when_certificate_unchanged() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_enable_graceful_closure_on_cert_rotation(true);
        let mut connection_context =
            test_connection_context(false, dynamic_configuration, None).await;
        // Leave the captured thumbprint matching the provider's current one.
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 62);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-unchanged",
            ResponsePolicy::respond(),
        )
        .await;

        assert!(
            !should_stop,
            "closure should be skipped when the certificate has not rotated"
        );
        assert!(response_bytes.is_empty());
        assert!(!connection_context.close_after_response());
    }

    #[tokio::test]
    async fn cert_rotation_closure_writes_shutdown_error_on_rotation() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_enable_graceful_closure_on_cert_rotation(true);
        let mut connection_context =
            test_connection_context(false, dynamic_configuration, None).await;
        connection_context
            .set_server_certificate_thumbprint_for_test(Some(ROTATED_THUMBPRINT.to_owned()));
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 63);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-triggered",
            ResponsePolicy::respond(),
        )
        .await;

        assert!(should_stop, "rotation should stop request processing");
        assert!(
            connection_context.close_after_response(),
            "connection should be flagged to close after the response"
        );
        let (response_header, response_document) = decode_op_msg_response(&response_bytes);
        assert_header_matches(
            &response_header,
            response_header.message_length(),
            63,
            63,
            OpCode::Msg,
        );
        assert_error_response(&response_document, ErrorCode::ShutdownInProgress);
    }

    #[tokio::test]
    async fn cert_rotation_closure_is_rate_limited_within_interval() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_enable_graceful_closure_on_cert_rotation(true);
        // A large interval means a second check within the same interval is skipped.
        dynamic_configuration.set_connection_graceful_closure_interval_sec(3600);
        let mut connection_context =
            test_connection_context(false, dynamic_configuration, None).await;
        connection_context
            .set_server_certificate_thumbprint_for_test(Some(ROTATED_THUMBPRINT.to_owned()));
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 64);
        let request_tracker = RequestTracker::new();

        let (first_stop, _) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-first",
            ResponsePolicy::respond(),
        )
        .await;
        assert!(first_stop, "first check should detect rotation");

        let (second_stop, second_bytes) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-second",
            ResponsePolicy::respond(),
        )
        .await;
        assert!(
            !second_stop,
            "a second check within the interval should be rate-limited"
        );
        assert!(second_bytes.is_empty());
    }

    #[tokio::test]
    async fn cert_rotation_closure_skips_wire_response_when_not_required() {
        let dynamic_configuration = Arc::new(TestDynamicConfiguration::default());
        dynamic_configuration.set_enable_graceful_closure_on_cert_rotation(true);
        let mut connection_context =
            test_connection_context(false, dynamic_configuration, None).await;
        connection_context
            .set_server_certificate_thumbprint_for_test(Some(ROTATED_THUMBPRINT.to_owned()));
        let logout_document = logout_document();
        let (header, _) = build_op_msg_parts(&logout_document, 65);
        let request_tracker = RequestTracker::new();

        let (should_stop, response_bytes) = execute_maybe_reply_cert_rotation_closure(
            &mut connection_context,
            &header,
            &request_tracker,
            "activity-cert-rotation-no-response",
            ResponsePolicy::no_response(),
        )
        .await;

        assert!(
            should_stop,
            "rotation handling still stops request processing"
        );
        assert!(
            connection_context.close_after_response(),
            "connection should still be flagged to close"
        );
        assert!(
            response_bytes.is_empty(),
            "no wire response should be written when a response is not required"
        );
    }
}
