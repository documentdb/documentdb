/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/protocol/reader.rs
 *
 * Stream I/O (read_header, read_request) and request dispatch
 * (parse_request). Per-opcode parsers live in sibling modules.
 *
 *-------------------------------------------------------------------------
 */

use std::{
    io::{self, Cursor, ErrorKind},
    ops::ControlFlow,
    str::FromStr,
};

use bson::{RawDocument, RawDocumentBuf};
use bytes::BytesMut;
use tokio::{
    io::{AsyncRead, AsyncReadExt},
    time::{timeout, Duration},
};

use crate::{
    error::{is_connection_closed_error_kind, DocumentDBError, Result},
    protocol::{
        bson_scanner,
        header::Header,
        message::{Message, MessageFlags, MessageSection},
        op_insert, op_query,
        opcode::OpCode,
        parse_error,
    },
    requests::{
        extract_request_type_and_info_from_document, RequestExecutionMode, RequestMessage,
        RequestPreview, RequestType, StrictRequestInfo, WireRequest, WireRequestFrame,
    },
};

pub(crate) fn is_connection_closed_error(error: &DocumentDBError) -> bool {
    error
        .as_io_error()
        .is_some_and(|io_error| is_connection_closed_error_kind(io_error.kind()))
}

pub(crate) fn is_idle_timeout_error(error: &DocumentDBError) -> bool {
    error
        .as_io_error()
        .is_some_and(|io_error| io_error.kind() == ErrorKind::TimedOut)
}

fn idle_timeout_error() -> DocumentDBError {
    io::Error::new(ErrorKind::TimedOut, "client socket idle timeout").into()
}

fn map_header_read_result(result: Result<Header>) -> Result<Option<Header>> {
    match result {
        Ok(header) => Ok(Some(header)),
        Err(error) => {
            if is_connection_closed_error(&error) {
                Ok(None)
            } else {
                Err(error)
            }
        }
    }
}

/// Read a standard message header from the client stream with an idle timeout.
///
/// # Errors
///
/// Returns an error if the operation fails.
pub async fn read_header_with_timeout<S>(
    stream: &mut S,
    idle_timeout: Duration,
) -> Result<Option<Header>>
where
    S: AsyncRead + Unpin,
{
    match timeout(idle_timeout, Header::read_from(stream)).await {
        Ok(result) => map_header_read_result(result),
        Err(_) => Ok(None),
    }
}

fn request_message_size(authenticated: bool, header: &Header) -> Result<usize> {
    #[expect(
        clippy::cast_sign_loss,
        reason = "Header length is guaranteed to fit in usize"
    )]
    let message_size: usize = header.message_length() as usize - Header::LENGTH;

    if !authenticated && header.message_length() > crate::protocol::MAX_PRE_AUTH_MESSAGE_SIZE_BYTES
    {
        return Err(DocumentDBError::pre_auth_message_size_exceeded());
    }

    Ok(message_size)
}

fn request_message_from_body(header: &Header, message: BytesMut) -> RequestMessage {
    RequestMessage::new(
        message.freeze(),
        header.op_code(),
        header.request_id(),
        header.response_to(),
    )
}

/// Given an already read header, read the remaining message bytes into a
/// `RequestMessage` with an idle timeout.
///
/// # Errors
///
/// Returns an error if the operation fails or times out.
pub async fn read_request_with_timeout<S>(
    authenticated: bool,
    header: &Header,
    stream: &mut S,
    idle_timeout: Duration,
) -> Result<RequestMessage>
where
    S: AsyncRead + Unpin,
{
    let mut message = BytesMut::zeroed(request_message_size(authenticated, header)?);

    match timeout(idle_timeout, stream.read_exact(&mut message)).await {
        Ok(result) => result?,
        Err(_) => return Err(idle_timeout_error()),
    };

    Ok(request_message_from_body(header, message))
}

/// Parse a request message into a typed `WireRequest`.
///
/// Determines the request type from the first BSON element of the command document.
/// Common field extraction happens as part of parser output construction.
///
/// # Errors
/// Returns an error if the message has an unsupported opcode or cannot be parsed.
pub fn parse_request<'a>(
    message: &'a RequestMessage,
    requires_response: &mut bool,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<WireRequest<'a>> {
    // Parse the specific message based on OpCode
    let request = match message.op_code() {
        OpCode::Msg => parse_msg(
            message,
            requires_response,
            read_concern_validation,
            write_concern_validation,
        )?,
        #[expect(
            deprecated,
            reason = "OP_QUERY is still supported for legacy clients and testing"
        )]
        OpCode::Query => op_query::parse_query(
            message.request(),
            read_concern_validation,
            write_concern_validation,
        )?,
        #[expect(
            deprecated,
            reason = "OP_INSERT is still supported for legacy clients and testing"
        )]
        OpCode::Insert => op_insert::parse_insert(message)?,
        // Any other opcode is a structurally valid frame the gateway does not implement.
        _ => Err(DocumentDBError::command_not_supported(format!(
            "Unimplemented: {:?}",
            message.op_code()
        )))?,
    };
    Ok(request.with_frame(WireRequestFrame::new(
        message.op_code(),
        message.request_id(),
        message.response_to(),
        *requires_response,
    )))
}

/// Parse only the command payload and identity from a request message.
///
/// This compatibility parser is used on parse-error paths to preserve request
/// identity for diagnostics when common metadata extraction fails.
///
/// # Errors
/// Returns an error if the message has an unsupported opcode or cannot be parsed.
pub fn parse_request_payload<'a>(
    message: &'a RequestMessage,
    requires_response: &mut bool,
) -> Result<RequestPreview<'a>> {
    let request = match message.op_code() {
        OpCode::Msg => parse_msg_payload(message, requires_response)?,
        #[expect(
            deprecated,
            reason = "OP_QUERY is still supported for legacy clients and testing"
        )]
        OpCode::Query => op_query::parse_query_payload(message.request())?,
        #[expect(
            deprecated,
            reason = "OP_INSERT is still supported for legacy clients and testing"
        )]
        OpCode::Insert => op_insert::parse_insert_payload(message)?,
        // Any other opcode is a structurally valid frame the gateway does not implement.
        _ => Err(DocumentDBError::command_not_supported(format!(
            "Unimplemented: {:?}",
            message.op_code()
        )))?,
    };
    Ok(request.with_frame(WireRequestFrame::new(
        message.op_code(),
        message.request_id(),
        message.response_to(),
        *requires_response,
    )))
}

pub fn requires_response_from_parsed_message(message: &RequestMessage) -> Option<bool> {
    if message.op_code() != OpCode::Msg {
        return Some(true);
    }

    let request = message.request_as_u8();
    let raw_flags = u32::from_le_bytes(request.get(..4)?.try_into().ok()?);
    let flags = MessageFlags::from_bits_truncate(raw_flags);
    Some(!flags.contains(MessageFlags::MORE_TO_COME))
}

/// Read from a byte array until a nul terminator, parse using utf-8
///
/// # Errors
///
/// Returns an error if the operation fails.
pub fn str_from_u8_nul_utf8(utf8_src: &[u8]) -> Result<(&str, usize)> {
    let nul_range_end = utf8_src
        .iter()
        .position(|&c| c == b'\0')
        .ok_or_else(parse_error::message_missing_string)?;

    let s = std::str::from_utf8(&utf8_src[0..nul_range_end])
        .map_err(parse_error::invalid_utf8_string)?;

    Ok((s, nul_range_end))
}

/// Parse an `OP_MSG` — the primary command frame.
fn parse_msg<'a>(
    message: &'a RequestMessage,
    requires_response: &mut bool,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<WireRequest<'a>> {
    CommandPayload::from_op_msg(message, requires_response)?
        .parse_strict(read_concern_validation, write_concern_validation)
}

fn parse_msg_payload<'a>(
    message: &'a RequestMessage,
    requires_response: &mut bool,
) -> Result<RequestPreview<'a>> {
    CommandPayload::from_op_msg(message, requires_response)?.parse_preview()
}

#[derive(Clone, Copy, Debug)]
struct CommandPayload<'a> {
    command: &'a RawDocument,
    extra: Option<&'a [u8]>,
    sequence_identifier: Option<&'a str>,
    db_hint: Option<&'a str>,
}

impl<'a> CommandPayload<'a> {
    #[must_use]
    const fn borrowed(command: &'a RawDocument, extra: Option<&'a [u8]>) -> Self {
        Self {
            command,
            extra,
            sequence_identifier: None,
            db_hint: None,
        }
    }

    fn from_op_msg(message: &'a RequestMessage, requires_response: &mut bool) -> Result<Self> {
        let reader = Cursor::new(message.request_as_u8());
        let msg = Message::read_from_op_msg(reader, message.response_to())?;

        *requires_response = msg.requires_response();
        if msg.too_many_sections() {
            return Err(DocumentDBError::bad_value(
                "Expected at most one command document and one extra section.".to_owned(),
            ));
        }

        Ok(Self {
            command: msg.command(),
            extra: msg.extra_bytes(),
            sequence_identifier: msg.extra().and_then(MessageSection::sequence_identifier),
            db_hint: None,
        })
    }

    #[must_use]
    const fn with_db_hint(mut self, db_hint: &'a str) -> Self {
        self.db_hint = Some(db_hint);
        self
    }

    fn parse_strict(
        self,
        read_concern_validation: bool,
        write_concern_validation: bool,
    ) -> Result<WireRequest<'a>> {
        let (request_type, common) = extract_request_type_and_info_from_document(
            self.command,
            read_concern_validation,
            write_concern_validation,
        )?;
        let common = StrictRequestInfo::try_from_info(common)?;
        validate_sequence_identifier(request_type, self.sequence_identifier)?;
        let execution = execution_for(request_type, self.command, &common);

        let request = WireRequest::from_borrowed_parts(
            request_type,
            execution.mode,
            None,
            self.command,
            self.extra,
            common,
        );

        Ok(match execution.explain_target {
            Some(target) => {
                request.with_borrowed_explain_target(target.document, target.collection)
            }
            None => request,
        })
    }

    fn parse_preview(self) -> Result<RequestPreview<'a>> {
        let (request_type, command_db_hint) = if self.db_hint.is_some() {
            (request_type_from_command(self.command)?, None)
        } else {
            preview_metadata_from_command(self.command)?
        };
        validate_sequence_identifier(request_type, self.sequence_identifier)?;
        let db_hint = self.db_hint.or(command_db_hint);

        Ok(RequestPreview::from_borrowed_parts(
            request_type,
            None,
            self.command,
            self.extra,
            db_hint,
        ))
    }
}

/// Parse a command document - shared by `OP_QUERY` and `OP_MSG` paths.
///
/// Uses a single BSON scanner pass to extract the command identity and common metadata.
///
/// # Errors
/// Returns an error if the command document is empty or contains an unrecognized command.
pub fn parse_cmd<'a>(
    command: &'a RawDocument,
    extra: Option<&'a [u8]>,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<WireRequest<'a>> {
    CommandPayload::borrowed(command, extra)
        .parse_strict(read_concern_validation, write_concern_validation)
}

fn validate_sequence_identifier(
    request_type: RequestType,
    sequence_identifier: Option<&str>,
) -> Result<()> {
    let Some(identifier) = sequence_identifier else {
        return Ok(());
    };

    let expected = match request_type {
        RequestType::Insert => Some("documents"),
        RequestType::Update => Some("updates"),
        RequestType::Delete => Some("deletes"),
        _ => None,
    };

    if expected.is_some_and(|expected| expected != identifier) {
        return Err(DocumentDBError::bad_value(format!(
            "Unexpected document sequence identifier '{identifier}' for {request_type}"
        )));
    }
    Ok(())
}

/// Parse a command document into a payload-only request.
///
/// # Errors
/// Returns an error if the command document is empty or contains an unrecognized command.
pub fn parse_cmd_payload<'a>(
    command: &'a RawDocument,
    extra: Option<&'a [u8]>,
) -> Result<RequestPreview<'a>> {
    CommandPayload::borrowed(command, extra).parse_preview()
}

/// Parse a command document into a payload-only request with known database metadata.
///
/// # Errors
/// Returns an error if the command document is empty or contains an unrecognized command.
pub(crate) fn parse_cmd_payload_with_db<'a>(
    command: &'a RawDocument,
    extra: Option<&'a [u8]>,
    db: &'a str,
) -> Result<RequestPreview<'a>> {
    CommandPayload::borrowed(command, extra)
        .with_db_hint(db)
        .parse_preview()
}

#[derive(Debug)]
struct OwnedCommandPayload {
    command: RawDocumentBuf,
}

impl OwnedCommandPayload {
    #[must_use]
    const fn new(command: RawDocumentBuf) -> Self {
        Self { command }
    }

    fn parse_strict(
        self,
        read_concern_validation: bool,
        write_concern_validation: bool,
    ) -> Result<WireRequest<'static>> {
        let (request_type, common) = extract_request_type_and_info_from_document(
            self.command.as_ref(),
            read_concern_validation,
            write_concern_validation,
        )?;
        let common = StrictRequestInfo::try_from_info(common)?;
        let (execution_mode, target_collection) = {
            let execution = execution_for(request_type, self.command.as_ref(), &common);
            (
                execution.mode,
                execution
                    .explain_target
                    .and_then(|target| target.collection.map(str::to_owned)),
            )
        };
        let common = common.into_owned_metadata();

        Ok(WireRequest::from_owned_command(
            request_type,
            execution_mode,
            None,
            self.command,
            None,
            common,
        )
        .with_owned_explain_target_collection(target_collection))
    }

    fn parse_preview(self) -> Result<RequestPreview<'static>> {
        let (request_type, db_hint) = preview_metadata_from_command(self.command.as_ref())?;
        let db_hint = db_hint.map(str::to_owned);

        Ok(RequestPreview::from_owned_command(
            request_type,
            None,
            self.command,
            None,
            db_hint,
        ))
    }
}

/// Parse an owned command document into a `WireRequest`.
///
/// This is used by legacy opcode adapters that construct a normalized command document before
/// handing it to the unified request boundary.
///
/// # Errors
/// Returns an error if the command document is empty, contains an unrecognized command, or has
/// invalid common metadata.
pub(crate) fn parse_cmd_buf(
    command: RawDocumentBuf,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<WireRequest<'static>> {
    OwnedCommandPayload::new(command)
        .parse_strict(read_concern_validation, write_concern_validation)
}

/// Parse an owned command document into a payload-only `WireRequest`.
///
/// # Errors
/// Returns an error if the command document is empty or contains an unrecognized command.
pub(crate) fn parse_cmd_buf_payload(command: RawDocumentBuf) -> Result<RequestPreview<'static>> {
    OwnedCommandPayload::new(command).parse_preview()
}

fn request_type_from_command(command: &RawDocument) -> Result<RequestType> {
    let (cmd_name, _element_type) = bson_scanner::first_field_name(command.as_bytes())?;
    RequestType::from_str(cmd_name)
}

fn preview_metadata_from_command(command: &RawDocument) -> Result<(RequestType, Option<&str>)> {
    let mut request_type = None;
    let mut db_hint = None;

    // Stop at the first `$db`, as a keyed lookup would: nothing after it can change the result.
    let scan_result = bson_scanner::scan_document_until(command.as_bytes(), |field| {
        if request_type.is_none() {
            let command_name = field.name_str().ok_or_else(|| {
                DocumentDBError::bad_value("BSON field name is not valid UTF-8".to_owned())
            })?;
            request_type = Some(RequestType::from_str(command_name)?);
        }

        if field.name() == b"$db" {
            db_hint = field.as_str();
            return Ok(ControlFlow::Break(()));
        }

        Ok(ControlFlow::Continue(()))
    });

    match (request_type, scan_result) {
        (Some(request_type), _) => Ok((request_type, db_hint)),
        (None, Ok(())) => Err(DocumentDBError::bad_value("Empty BSON document".to_owned())),
        // The first element itself is malformed; recover identity from its name alone.
        (None, Err(_)) => Ok((request_type_from_command(command)?, None)),
    }
}

#[derive(Clone, Copy, Debug)]
struct ParsedExecution<'a> {
    mode: RequestExecutionMode,
    explain_target: Option<ParsedExplainTarget<'a>>,
}

#[derive(Clone, Copy, Debug)]
struct ParsedExplainTarget<'a> {
    document: &'a RawDocument,
    collection: Option<&'a str>,
}

fn execution_for<'a>(
    request_type: RequestType,
    command: &'a RawDocument,
    common: &StrictRequestInfo<'_>,
) -> ParsedExecution<'a> {
    if request_type != RequestType::Explain && common.is_explain() {
        return ParsedExecution {
            mode: RequestExecutionMode::InlineExplain,
            explain_target: None,
        };
    }

    if request_type == RequestType::Explain {
        if let Some((target_type, target)) = explain_target_metadata(command) {
            return ParsedExecution {
                mode: RequestExecutionMode::ExplainWrapper { target_type },
                explain_target: Some(target),
            };
        }
    }

    ParsedExecution {
        mode: RequestExecutionMode::Normal,
        explain_target: None,
    }
}

fn explain_target_metadata(
    command: &RawDocument,
) -> Option<(RequestType, ParsedExplainTarget<'_>)> {
    let target = command.get_document("explain").ok()?;
    let (name, first_field) = target.into_iter().next()?.ok()?;
    let target_type = RequestType::from_str(name).ok()?;

    Some((
        target_type,
        ParsedExplainTarget {
            document: target,
            collection: first_field.as_str(),
        },
    ))
}

#[cfg(test)]
mod tests {
    use bson::{doc, rawdoc, Document};
    use bytes::Bytes;

    use super::*;
    use crate::{
        error::ErrorCode,
        testing::{
            build_document_section, build_document_sequence_section,
            build_op_msg_parts_with_sections, build_op_msg_parts_with_sections_and_flags,
            build_raw_document, build_raw_document_sequence_section,
            build_truncated_document_sequence_section, build_unsupported_section,
        },
    };

    /// Builds an `OP_MSG` wire-format `RequestMessage` from a BSON command document.
    fn make_op_msg(doc: &bson::RawDocumentBuf) -> RequestMessage {
        let mut buf = Vec::new();
        // flags = 0 (no MORE_TO_COME, no CHECKSUM)
        buf.extend_from_slice(&0_u32.to_le_bytes());
        // payload type 0 = single document
        buf.push(0);
        // the BSON document
        buf.extend_from_slice(doc.as_bytes());

        RequestMessage::new(Bytes::from(buf), OpCode::Msg, 1, 0)
    }

    fn make_op_msg_from_body(body: Vec<u8>, request_id: i32) -> RequestMessage {
        RequestMessage::new(Bytes::from(body), OpCode::Msg, request_id, 0)
    }

    fn raw_documents_bytes(documents: &[Document]) -> Vec<u8> {
        let mut bytes = Vec::new();
        for document in documents {
            bytes.extend_from_slice(build_raw_document(document).as_bytes());
        }
        bytes
    }

    fn string_element(field_name: &str, value: &str) -> Vec<u8> {
        let string_len = value.len() + 1;
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + 4 + string_len);
        element.push(0x02);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.extend_from_slice(
            &i32::try_from(string_len)
                .expect("test string length should fit into i32")
                .to_le_bytes(),
        );
        element.extend_from_slice(value.as_bytes());
        element.push(0);
        element
    }

    fn bool_element(field_name: &str, value: bool) -> Vec<u8> {
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + 1);
        element.push(0x08);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.push(u8::from(value));
        element
    }

    fn unsupported_element(field_name: &str) -> Vec<u8> {
        let mut element = Vec::with_capacity(1 + field_name.len() + 1);
        element.push(0x42);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element
    }

    fn raw_document_from_elements(elements: &[Vec<u8>]) -> RawDocumentBuf {
        let size = std::mem::size_of::<i32>() + elements.iter().map(Vec::len).sum::<usize>() + 1;
        let mut bytes = Vec::with_capacity(size);
        bytes.extend_from_slice(
            &i32::try_from(size)
                .expect("test document size should fit into i32")
                .to_le_bytes(),
        );
        for element in elements {
            bytes.extend_from_slice(element);
        }
        bytes.push(0);

        RawDocumentBuf::from_bytes(bytes).expect("test document should be valid raw BSON")
    }

    #[test]
    fn parse_request_find_command() {
        let doc = rawdoc! { "find": "mycoll", "$db": "testdb" };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert_eq!(request.request_type(), RequestType::Find);
        let frame = request
            .frame()
            .expect("parser should attach frame metadata");
        assert_eq!(frame.op_code(), OpCode::Msg);
        assert_eq!(frame.request_id(), 1);
        assert_eq!(frame.response_to(), 0);
        assert!(frame.requires_response());
        assert!(requires_response);
    }

    #[test]
    fn parse_request_aggregate_command() {
        let doc = rawdoc! { "aggregate": "mycoll", "$db": "testdb" };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert_eq!(request.request_type(), RequestType::Aggregate);
    }

    #[test]
    fn requires_response_uses_flags_without_parsing_sections_when_more_to_come_is_absent() {
        let msg = RequestMessage::new(Bytes::from(0_u32.to_le_bytes().to_vec()), OpCode::Msg, 1, 0);

        assert_eq!(requires_response_from_parsed_message(&msg), Some(true));
    }

    #[test]
    fn requires_response_uses_raw_more_to_come_flags_without_parsing_sections() {
        let msg = RequestMessage::new(
            Bytes::from(MessageFlags::MORE_TO_COME.bits().to_le_bytes().to_vec()),
            OpCode::Msg,
            1,
            0,
        );

        assert_eq!(requires_response_from_parsed_message(&msg), Some(false));
    }

    #[test]
    fn parse_request_accepts_document_sequence_before_command_document() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let documents = vec![doc! { "_id": 1_i32 }, doc! { "_id": 2_i32 }];
        let sequence_section = build_document_sequence_section("documents", &documents);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[sequence_section, command_section], 2);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();

        assert_eq!(request.request_type(), RequestType::Insert);
        assert_eq!(request.extra().unwrap(), raw_documents_bytes(&documents));
        assert!(requires_response);
    }

    #[test]
    fn parse_request_accepts_update_document_sequence_identifier() {
        let command = doc! { "update": "users", "$db": "myapp" };
        let updates = vec![doc! { "q": { "_id": 1_i32 }, "u": { "$set": { "a": 2_i32 } } }];
        let sequence_section = build_document_sequence_section("updates", &updates);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, sequence_section], 8);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();

        assert_eq!(request.request_type(), RequestType::Update);
        assert_eq!(request.extra().unwrap(), raw_documents_bytes(&updates));
    }

    #[test]
    fn parse_request_accepts_delete_document_sequence_identifier() {
        let command = doc! { "delete": "users", "$db": "myapp" };
        let deletes = vec![doc! { "q": { "_id": 1_i32 }, "limit": 1_i32 }];
        let sequence_section = build_document_sequence_section("deletes", &deletes);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, sequence_section], 9);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();

        assert_eq!(request.request_type(), RequestType::Delete);
        assert_eq!(request.extra().unwrap(), raw_documents_bytes(&deletes));
    }

    #[test]
    fn parse_request_rejects_wrong_document_sequence_identifier() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let documents = vec![doc! { "_id": 1_i32 }];
        let sequence_section = build_document_sequence_section("updates", &documents);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, sequence_section], 10);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        parse_request(&msg, &mut requires_response, true, true)
            .expect_err("insert must reject non-documents sequence identifier");
    }

    #[test]
    fn parse_request_payload_rejects_wrong_document_sequence_identifier() {
        let command = doc! { "delete": "users", "$db": "myapp" };
        let deletes = vec![doc! { "q": { "_id": 1_i32 }, "limit": 1_i32 }];
        let sequence_section = build_document_sequence_section("documents", &deletes);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, sequence_section], 11);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        parse_request_payload(&msg, &mut requires_response)
            .expect_err("delete must reject non-deletes sequence identifier");
    }

    #[test]
    fn parse_request_preserves_document_extra_section() {
        let command = doc! { "find": "users", "$db": "myapp" };
        let extra = doc! { "cursor": { "batchSize": 10_i32 } };
        let command_section = build_document_section(&command);
        let extra_section = build_document_section(&extra);
        let (header, body) = build_op_msg_parts_with_sections(&[command_section, extra_section], 3);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();

        assert_eq!(request.request_type(), RequestType::Find);
        assert_eq!(
            request.extra().unwrap(),
            build_raw_document(&extra).as_bytes()
        );
    }

    #[test]
    fn parse_request_rejects_too_many_sections() {
        let command = doc! { "ping": 1_i32, "$db": "admin" };
        let extra_a = doc! { "a": 1_i32 };
        let extra_b = doc! { "b": 1_i32 };
        let command_section = build_document_section(&command);
        let first_extra_section = build_document_section(&extra_a);
        let second_extra_section = build_document_section(&extra_b);
        let (header, body) = build_op_msg_parts_with_sections(
            &[command_section, first_extra_section, second_extra_section],
            12,
        );
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        parse_request(&msg, &mut requires_response, true, true)
            .expect_err("too many OP_MSG sections should be rejected");
        assert!(requires_response);
    }

    #[test]
    fn parse_request_rejects_sequence_without_command_document() {
        let documents = vec![doc! { "_id": 1_i32 }];
        let sequence_section = build_document_sequence_section("documents", &documents);
        let (header, body) = build_op_msg_parts_with_sections(&[sequence_section], 4);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Location40587);
    }

    #[test]
    fn parse_request_rejects_unsupported_section_payload_type() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let unsupported_section = build_unsupported_section(2);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, unsupported_section], 5);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Location40432);
    }

    #[test]
    fn parse_request_rejects_truncated_document_sequence() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let truncated_sequence = build_truncated_document_sequence_section("documents", 32);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, truncated_sequence], 6);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Overflow);
    }

    #[test]
    fn parse_request_rejects_sequence_identifier_past_declared_section() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let sequence = build_raw_document_sequence_section(7, b"abc\0");
        let (header, body) = build_op_msg_parts_with_sections(&[command_section, sequence], 7);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Overflow);
    }

    #[test]
    fn parse_request_rejects_body_section_with_truncated_document_length() {
        let truncated_body = vec![0, 5, 0];
        let (header, body) = build_op_msg_parts_with_sections(&[truncated_body], 8);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn parse_request_rejects_sequence_with_truncated_size() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let truncated_sequence = vec![1, 8, 0];
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, truncated_sequence], 9);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Overflow);
    }

    #[test]
    fn parse_request_rejects_sequence_identifier_without_terminator() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let sequence = build_raw_document_sequence_section(7, b"abc");
        let (header, body) = build_op_msg_parts_with_sections(&[command_section, sequence], 10);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::Overflow);
        assert!(
            error
                .to_string()
                .contains("Document sequence identifier is missing its NUL terminator"),
            "{error}"
        );
    }

    #[test]
    fn parse_request_rejects_sequence_identifier_with_invalid_utf8() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let command_section = build_document_section(&command);
        let sequence = build_raw_document_sequence_section(7, b"\xff\xfe\0");
        let (header, body) = build_op_msg_parts_with_sections(&[command_section, sequence], 11);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let error = parse_request(&msg, &mut requires_response, true, true).unwrap_err();
        assert_eq!(error.error_code(), ErrorCode::BadValue);
    }

    #[test]
    fn parse_request_more_to_come_too_many_sections_updates_requires_response() {
        let command = doc! { "find": "users", "$db": "myapp" };
        let extra_one = doc! { "cursor": { "batchSize": 10_i32 } };
        let extra_two = doc! { "extra": true };
        let command_section = build_document_section(&command);
        let extra_one_section = build_document_section(&extra_one);
        let extra_two_section = build_document_section(&extra_two);
        let (header, body) = build_op_msg_parts_with_sections_and_flags(
            &[command_section, extra_one_section, extra_two_section],
            9,
            MessageFlags::MORE_TO_COME.bits(),
        );
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        parse_request(&msg, &mut requires_response, true, true).unwrap_err();

        assert!(
            !requires_response,
            "moreToCome must be captured before section-count validation fails"
        );
    }

    #[test]
    fn parse_request_explain_as_command_name() {
        // Top-level explain command: { explain: { find: "coll" }, ... }
        let doc = rawdoc! {
            "explain": { "find": "mycoll" },
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert_eq!(request.request_type(), RequestType::Explain);
    }

    #[test]
    fn parse_request_explain_wrapper_caches_target_collection() {
        let doc = rawdoc! {
            "explain": { "find": "mycoll" },
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        let target = request.explain_target().unwrap();

        assert_eq!(target.request_type(), RequestType::Find);
        assert_eq!(target.collection(), Some("mycoll"));
    }

    #[test]
    fn parse_request_explain_wrapper_preserves_non_string_target_collection() {
        let doc = rawdoc! {
            "explain": { "aggregate": 1_i32 },
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        let target = request.explain_target().unwrap();

        assert_eq!(target.request_type(), RequestType::Aggregate);
        assert_eq!(target.collection(), None);
    }

    #[test]
    fn parse_request_explain_boolean_is_not_inline_explain() {
        let doc = rawdoc! {
            "explain": true,
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();

        assert_eq!(request.request_type(), RequestType::Explain);
        assert_eq!(request.execution_mode(), RequestExecutionMode::Normal);
        let error = request
            .explain_target()
            .expect_err("top-level explain with non-document target should fail");
        assert!(
            error
                .to_string()
                .contains("Explain command was not a document"),
            "unexpected error: {error:?}"
        );
    }

    #[test]
    fn extract_common_detects_explain_flag() {
        // explain: true as a sub-field on a find command
        let doc = rawdoc! {
            "find": "mycoll",
            "explain": true,
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        // parse_request returns Find (first element determines type)
        assert_eq!(request.request_type(), RequestType::Find);

        // The parser extracts common metadata with the request.
        assert!(request.is_explain());
        // execution_request_type routes the command to explain processing without
        // changing the parsed request identity.
        assert_eq!(request.execution_request_type(), RequestType::Explain);
    }

    #[test]
    fn extract_common_no_explain_flag() {
        let doc = rawdoc! {
            "find": "mycoll",
            "$db": "testdb",
            "maxTimeMS": 5000
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert!(!request.is_explain());
        assert_eq!(request.execution_request_type(), RequestType::Find);
        assert_eq!(request.db(), "testdb");
    }

    #[test]
    fn extract_common_explain_false_not_override() {
        let doc = rawdoc! {
            "aggregate": "mycoll",
            "explain": false,
            "$db": "testdb"
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert!(!request.is_explain());
        assert_eq!(request.execution_request_type(), RequestType::Aggregate);
    }

    #[test]
    #[expect(deprecated, reason = "testing legacy OP_INSERT path")]
    fn parse_request_op_insert_does_not_panic() {
        // Construct minimal OP_INSERT message
        let collection = b"testdb.mycoll\0";
        let flags: i32 = 0;
        let doc = rawdoc! { "_id": 1, "value": "test" };

        let mut request_bytes = Vec::new();
        request_bytes.extend_from_slice(&flags.to_le_bytes());
        request_bytes.extend_from_slice(collection);
        request_bytes.extend_from_slice(doc.as_bytes());

        let msg = RequestMessage::new(Bytes::from(request_bytes), OpCode::Insert, 1, 0);
        let mut requires_response = true;

        // This must NOT panic (previously hit unreachable!())
        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert_eq!(request.request_type(), RequestType::Insert);
        assert_eq!(request.execution_mode(), RequestExecutionMode::Normal);
        let frame = request
            .frame()
            .expect("parser should attach frame metadata");
        assert_eq!(frame.op_code(), OpCode::Insert);
    }

    #[test]
    fn extract_common_extracts_all_fields() {
        let doc = rawdoc! {
            "find": "users",
            "$db": "myapp",
            "maxTimeMS": 3000,
            "readConcern": { "level": "majority" }
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let request = parse_request(&msg, &mut requires_response, true, true).unwrap();
        assert_eq!(request.db(), "myapp");
        assert_eq!(request.max_time_ms(), Some(3000));
        assert!(!request.is_explain());
    }

    #[test]
    fn parse_cmd_empty_document_returns_error() {
        let doc = rawdoc! {};
        parse_cmd(&doc, None, true, true).unwrap_err();
    }

    #[test]
    fn parse_cmd_unknown_command_returns_error() {
        let doc = rawdoc! { "unknownCommand": 1 };
        parse_cmd(&doc, None, true, true).unwrap_err();
    }

    #[test]
    fn read_and_write_concern_validation_are_independent() {
        for read_enabled in [false, true] {
            for write_enabled in [false, true] {
                for invalid_read_concern in [false, true] {
                    let doc = if invalid_read_concern {
                        rawdoc! {
                            "find": "items", "$db": "testdb",
                            "readConcern": { "level": "invalid" }, "writeConcern": { "w": 1 },
                        }
                    } else {
                        rawdoc! {
                            "find": "items", "$db": "testdb",
                            "readConcern": { "level": "local" }, "writeConcern": { "w": 51 },
                        }
                    };
                    let msg = make_op_msg(&doc);
                    let mut requires_response = true;
                    let result =
                        parse_request(&msg, &mut requires_response, read_enabled, write_enabled);
                    let enabled = if invalid_read_concern {
                        read_enabled
                    } else {
                        write_enabled
                    };
                    if enabled {
                        let error = result
                            .expect_err("enabled concern validation must reject invalid input");
                        assert_eq!(
                            error.error_code(),
                            if invalid_read_concern {
                                ErrorCode::BadValue
                            } else {
                                ErrorCode::FailedToParse
                            },
                        );
                    } else {
                        result.expect("disabled concern validation must tolerate invalid input");
                    }
                }
            }
        }
    }

    #[test]
    fn parse_request_write_concern_validation_follows_dynamic_config() {
        use crate::{configuration::DynamicConfiguration, testing::TestDynamicConfiguration};

        // A malformed writeConcern (`w` out of range) that strict validation
        // rejects with FailedToParse.
        let doc = rawdoc! {
            "insert": "mycoll",
            "$db": "testdb",
            "writeConcern": { "w": 51_i32 },
        };
        let msg = make_op_msg(&doc);

        // Default config has the kill switch enabled, so parsing rejects it.
        let enabled = TestDynamicConfiguration::default();
        let mut requires_response = true;
        parse_request(
            &msg,
            &mut requires_response,
            enabled.enable_read_concern_validation(),
            enabled.enable_write_concern_validation(),
        )
        .expect_err("malformed writeConcern should be rejected when validation is enabled");

        // Flipping the kill switch off restores the permissive pre-validation
        // behavior and the same command parses successfully.
        let disabled = TestDynamicConfiguration::default();
        disabled.set_enable_write_concern_validation(false);
        let mut requires_response = true;
        let request = parse_request(
            &msg,
            &mut requires_response,
            disabled.enable_read_concern_validation(),
            disabled.enable_write_concern_validation(),
        )
        .expect("malformed writeConcern should be accepted when validation is disabled");
        assert_eq!(request.request_type(), RequestType::Insert);
    }

    #[test]
    fn parse_cmd_payload_keeps_database_when_other_common_fields_are_invalid() {
        let doc = rawdoc! {
            "find": "users",
            "$db": "myapp",
            "maxTimeMS": "not a number",
        };

        parse_cmd(&doc, None, true, true)
            .expect_err("strict parsing should reject invalid maxTimeMS");
        let request =
            parse_cmd_payload(&doc, None).expect("payload parsing should preserve identity");

        assert_eq!(request.db_hint(), Some("myapp"));
    }

    #[test]
    fn request_message_size_rejects_oversized_pre_auth_message() {
        let header = Header::new(
            crate::protocol::MAX_PRE_AUTH_MESSAGE_SIZE_BYTES + 1,
            1,
            0,
            OpCode::Msg,
        )
        .unwrap();

        let error = request_message_size(false, &header)
            .expect_err("oversized pre-auth message should be rejected");
        assert_eq!(error.error_code(), crate::error::ErrorCode::BadValue);
    }

    #[test]
    fn parse_cmd_payload_ignores_invalid_database_hint_type() {
        let doc = rawdoc! {
            "find": "users",
            "$db": 7_i32,
        };

        parse_cmd(&doc, None, true, true).expect_err("strict parsing should reject invalid $db");
        let preview =
            parse_cmd_payload(&doc, None).expect("preview parsing should preserve identity");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), None);
    }

    #[test]
    fn parse_request_payload_op_msg_command_only_uses_byte_preview() {
        let doc = rawdoc! {
            "find": "users",
            "$db": "myapp",
            "maxTimeMS": "not a number",
        };
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let preview = parse_request_payload(&msg, &mut requires_response)
            .expect("payload parsing should ignore invalid strict metadata");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), Some("myapp"));
        assert_eq!(preview.document().as_bytes(), doc.as_bytes());
        assert!(requires_response);
    }

    #[test]
    fn parse_request_payload_keeps_identity_when_later_field_is_malformed() {
        let doc = raw_document_from_elements(&[
            string_element("find", "users"),
            string_element("$db", "myapp"),
            unsupported_element("malformed"),
        ]);
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        parse_request(&msg, &mut requires_response, true, true)
            .expect_err("strict parsing should reject malformed trailing field");
        let preview = parse_request_payload(&msg, &mut requires_response)
            .expect("preview parsing should preserve recovered identity");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), Some("myapp"));
    }

    #[test]
    fn parse_request_payload_takes_db_hint_from_first_db_field_only() {
        let doc = raw_document_from_elements(&[
            string_element("find", "users"),
            bool_element("$db", true),
            string_element("$db", "later"),
        ]);
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        let preview = parse_request_payload(&msg, &mut requires_response)
            .expect("preview parsing should succeed");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), None);
    }

    #[test]
    fn parse_request_payload_recovers_identity_when_first_value_is_malformed() {
        let doc = raw_document_from_elements(&[
            unsupported_element("find"),
            string_element("$db", "myapp"),
        ]);
        let msg = make_op_msg(&doc);
        let mut requires_response = true;

        parse_request(&msg, &mut requires_response, true, true)
            .expect_err("strict parsing should reject malformed first field");
        let preview = parse_request_payload(&msg, &mut requires_response)
            .expect("preview parsing should recover identity from the first field name");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), None);
    }

    #[test]
    fn parse_request_payload_preserves_document_extra_section() {
        let command = doc! { "find": "users", "$db": "myapp" };
        let extra = doc! { "cursor": { "batchSize": 10_i32 } };
        let command_section = build_document_section(&command);
        let extra_section = build_document_section(&extra);
        let (header, body) =
            build_op_msg_parts_with_sections(&[command_section, extra_section], 10);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let preview = parse_request_payload(&msg, &mut requires_response).unwrap();

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(
            preview.extra().unwrap(),
            build_raw_document(&extra).as_bytes()
        );
    }

    #[test]
    fn parse_request_payload_accepts_sequence_before_command_document() {
        let command = doc! { "insert": "users", "$db": "myapp" };
        let documents = vec![doc! { "_id": 1_i32 }, doc! { "_id": 2_i32 }];
        let sequence_section = build_document_sequence_section("documents", &documents);
        let command_section = build_document_section(&command);
        let (header, body) =
            build_op_msg_parts_with_sections(&[sequence_section, command_section], 11);
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        let preview = parse_request_payload(&msg, &mut requires_response).unwrap();

        assert_eq!(preview.request_type(), RequestType::Insert);
        assert_eq!(preview.extra().unwrap(), raw_documents_bytes(&documents));
    }

    #[test]
    fn parse_request_payload_more_to_come_too_many_sections_updates_requires_response() {
        let command = doc! { "find": "users", "$db": "myapp" };
        let extra_one = doc! { "cursor": { "batchSize": 10_i32 } };
        let extra_two = doc! { "extra": true };
        let command_section = build_document_section(&command);
        let extra_one_section = build_document_section(&extra_one);
        let extra_two_section = build_document_section(&extra_two);
        let (header, body) = build_op_msg_parts_with_sections_and_flags(
            &[command_section, extra_one_section, extra_two_section],
            12,
            MessageFlags::MORE_TO_COME.bits(),
        );
        let msg = make_op_msg_from_body(body, header.request_id());
        let mut requires_response = true;

        parse_request_payload(&msg, &mut requires_response).unwrap_err();

        assert!(
            !requires_response,
            "moreToCome must be captured before preview section-count validation fails"
        );
    }

    #[test]
    fn command_payload_strict_and_preview_share_identity_but_not_metadata_strictness() {
        let doc = rawdoc! {
            "find": "users",
            "$db": "myapp",
            "maxTimeMS": "not a number",
        };
        let payload = CommandPayload::borrowed(&doc, None);

        payload
            .parse_strict(true, true)
            .expect_err("strict parsing should reject invalid common metadata");
        let preview = payload
            .parse_preview()
            .expect("preview parsing should keep command identity");

        assert_eq!(preview.request_type(), RequestType::Find);
        assert_eq!(preview.db_hint(), Some("myapp"));
        assert_eq!(preview.document().as_bytes(), doc.as_bytes());
    }
}

#[cfg(test)]
mod timeout_tests {
    use std::{
        io,
        pin::Pin,
        task::{Context, Poll},
    };

    use tokio::{
        io::{AsyncRead, ReadBuf},
        time::Duration,
    };

    use crate::protocol::reader::read_header_with_timeout;

    const NON_EXPIRING_IDLE_TIMEOUT: Duration = Duration::from_mins(1);

    struct ErrorReader {
        kind: io::ErrorKind,
    }

    impl AsyncRead for ErrorReader {
        fn poll_read(
            self: Pin<&mut Self>,
            _cx: &mut Context<'_>,
            _buf: &mut ReadBuf<'_>,
        ) -> Poll<io::Result<()>> {
            Poll::Ready(Err(io::Error::from(self.kind)))
        }
    }

    struct PendingReader;

    impl AsyncRead for PendingReader {
        fn poll_read(
            self: Pin<&mut Self>,
            _cx: &mut Context<'_>,
            _buf: &mut ReadBuf<'_>,
        ) -> Poll<io::Result<()>> {
            Poll::Pending
        }
    }

    #[tokio::test]
    async fn read_header_treats_closed_connection_errors_as_eof() {
        for kind in [
            io::ErrorKind::UnexpectedEof,
            io::ErrorKind::BrokenPipe,
            io::ErrorKind::ConnectionReset,
            io::ErrorKind::ConnectionAborted,
            io::ErrorKind::NotConnected,
            io::ErrorKind::TimedOut,
        ] {
            let mut reader = ErrorReader { kind };

            assert!(
                read_header_with_timeout(&mut reader, NON_EXPIRING_IDLE_TIMEOUT)
                    .await
                    .expect("closed connection errors should not be surfaced")
                    .is_none(),
                "{kind:?} should be treated as connection closure"
            );
        }
    }

    #[tokio::test]
    async fn read_header_with_timeout_returns_none_when_idle() {
        let mut reader = PendingReader;

        assert!(
            read_header_with_timeout(&mut reader, Duration::ZERO)
                .await
                .expect("idle header timeout should not be surfaced")
                .is_none(),
            "idle header timeout should close the connection"
        );
    }

    #[tokio::test]
    async fn read_header_preserves_non_connection_errors() {
        let mut reader = ErrorReader {
            kind: io::ErrorKind::PermissionDenied,
        };

        let error = read_header_with_timeout(&mut reader, NON_EXPIRING_IDLE_TIMEOUT)
            .await
            .expect_err("non-connection errors should be surfaced");

        assert_eq!(
            error
                .as_io_error()
                .expect("error should preserve its io source")
                .kind(),
            io::ErrorKind::PermissionDenied
        );
    }
}
