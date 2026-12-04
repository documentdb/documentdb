/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/protocol/op_query.rs
 *
 * Parser for the legacy OP_QUERY wire protocol message.
 *
 *-------------------------------------------------------------------------
 */

use bson::{RawDocument, RawDocumentBuf};
use bytes::Buf;

use crate::{
    error::{DocumentDBError, ErrorCode, Result},
    protocol::{
        self,
        bson_scanner::{self, RawField},
        bson_writer, parse_error, reader,
    },
    requests::{RequestPreview, WireRequest},
};

const QUERY_WRAPPER_FIELD: &str = "$query";
const READ_PREFERENCE_FIELD: &str = "$readPreference";

struct QueryCommand<'a> {
    document: &'a RawDocument,
    database_name: &'a str,
    collection_name: &'a str,
}

/// Legacy command wrapper: `{ "$query": <command>, "$readPreference": <preference> }`.
///
/// Some older clients place the read preference beside the wrapped command instead
/// of inside it. Other wrapper fields are ignored.
struct CommandWrapper<'a> {
    command: &'a RawDocument,
    read_preference: Option<RawField<'a>>,
}

#[derive(Clone, Copy)]
enum WrapperReadPreference {
    /// Moves the wrapper preference into the command, rejecting ambiguous input.
    Hoist,
    /// Ignores the wrapper preference; diagnostics only need the command identity.
    Omit,
}

enum CommandBody<'a> {
    Borrowed(&'a RawDocument),
    Owned(RawDocumentBuf),
}

#[derive(Clone, Copy, Debug, Default)]
struct DatabaseField<'a> {
    present: bool,
    value: Option<&'a str>,
}

/// Parse an `OP_QUERY` message using `Buf` for efficient in-memory reads.
///
/// # Errors
/// Returns an error if the message is malformed or cannot be parsed.
pub fn parse_query(
    message: &[u8],
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<WireRequest<'_>> {
    let command = parse_query_document(message)?;

    if command.collection_name == "$cmd" {
        return match normalize_command(&command, WrapperReadPreference::Hoist)? {
            CommandBody::Borrowed(document) => reader::parse_cmd(
                document,
                None,
                read_concern_validation,
                write_concern_validation,
            ),
            CommandBody::Owned(document) => {
                reader::parse_cmd_buf(document, read_concern_validation, write_concern_validation)
            }
        };
    }

    // A valid frame targeting a non-$cmd collection is a legacy query-style OP_QUERY,
    // which this gateway does not implement as a command.
    Err(DocumentDBError::command_not_supported(
        "Unable to parse OP_QUERY request".to_owned(),
    ))
}

/// Parse an `OP_QUERY` message into a payload-only request.
///
/// # Errors
/// Returns an error if the message is malformed or cannot be parsed.
pub(crate) fn parse_query_payload(message: &[u8]) -> Result<RequestPreview<'_>> {
    let command = parse_query_document(message)?;

    if command.collection_name == "$cmd" {
        return match normalize_command(&command, WrapperReadPreference::Omit)? {
            CommandBody::Borrowed(document) => {
                let database_name = database_field(document)
                    .value
                    .unwrap_or(command.database_name);
                reader::parse_cmd_payload_with_db(document, None, database_name)
            }
            CommandBody::Owned(document) => reader::parse_cmd_buf_payload(document),
        };
    }

    // A valid frame targeting a non-$cmd collection is a legacy query-style OP_QUERY,
    // which this gateway does not implement as a command.
    Err(DocumentDBError::command_not_supported(
        "Unable to parse OP_QUERY request".to_owned(),
    ))
}

fn parse_query_document(message: &[u8]) -> Result<QueryCommand<'_>> {
    let mut buf = message;

    if buf.remaining() < 4 {
        return Err(parse_error::invalid_length_message_too_short(
            "OP_QUERY", "flags",
        ));
    }
    let _flags = buf.get_u32_le();

    // Parse the collection (null-terminated string starting after flags)
    let (collection_path, endpos) = reader::str_from_u8_nul_utf8(buf)?;
    buf.advance(endpos + 1); // skip past string + null terminator

    if buf.remaining() < 8 {
        return Err(parse_error::invalid_length_message_too_short(
            "OP_QUERY",
            "skip/return counts",
        ));
    }
    let _number_to_skip = buf.get_u32_le();
    let _number_to_return = buf.get_u32_le();

    // The remaining buffer starts at the BSON query document (including its length prefix)
    if buf.remaining() < 4 {
        return Err(parse_error::invalid_length_message_too_short(
            "OP_QUERY",
            "query document",
        ));
    }

    // Peek at the BSON document size without consuming (it's part of the document bytes)
    let query_size = bson_writer::bson_doc_size(buf)?;

    if buf.remaining() < query_size {
        return Err(parse_error::invalid_length_message_extends_beyond(
            "OP_QUERY",
            "query document",
        ));
    }

    // Parse the command document — this one IS inspected by the gateway
    let query = RawDocument::from_bytes(&buf[..query_size])?;
    let (db, collection_name) = protocol::extract_database_and_collection_names(collection_path)?;

    Ok(QueryCommand {
        document: query,
        database_name: db,
        collection_name,
    })
}

fn has_field(document: &RawDocument, name: &str) -> bool {
    matches!(document.get(name), Ok(Some(_)))
}

fn database_field(query: &RawDocument) -> DatabaseField<'_> {
    let mut database_field = DatabaseField::default();

    let _ = bson_scanner::scan_document(query.as_bytes(), |field| {
        if !database_field.present && field.name() == b"$db" {
            database_field = DatabaseField {
                present: true,
                value: field.as_str(),
            };
        }

        Ok(())
    });

    database_field
}

/// Produces the command to parse, unwrapping a legacy `$query` wrapper and adding the
/// namespace database when the command does not name one.
fn normalize_command<'a>(
    query: &QueryCommand<'a>,
    wrapper_read_preference: WrapperReadPreference,
) -> Result<CommandBody<'a>> {
    let (document, read_preference) =
        match command_wrapper(query.document, wrapper_read_preference)? {
            Some(wrapper) => {
                if wrapper.read_preference.is_some()
                    && has_field(wrapper.command, READ_PREFERENCE_FIELD)
                {
                    return Err(failed_to_parse(
                        "$readPreference cannot be specified both inside and outside $query",
                    ));
                }
                (wrapper.command, wrapper.read_preference)
            }
            None => (query.document, None),
        };

    let database_name = (!database_field(document).present).then_some(query.database_name);
    if database_name.is_none() && read_preference.is_none() {
        return Ok(CommandBody::Borrowed(document));
    }

    build_command(document, database_name, read_preference.as_ref()).map(CommandBody::Owned)
}

/// Returns the wrapped command when `query` is a legacy `$query` wrapper.
///
/// A wrapper starts with `$query`; other documents are returned unchanged to the
/// regular command parser. Ignored wrapper fields still receive the field-name
/// validation applied to ordinary commands.
fn command_wrapper(
    query: &RawDocument,
    wrapper_read_preference: WrapperReadPreference,
) -> Result<Option<CommandWrapper<'_>>> {
    if !matches!(
        bson_scanner::first_field_name(query.as_bytes()),
        Ok((QUERY_WRAPPER_FIELD, _))
    ) {
        return Ok(None);
    }

    let hoist_read_preference = matches!(wrapper_read_preference, WrapperReadPreference::Hoist);
    let mut command = None;
    let mut duplicate_command = false;
    let mut read_preference = None;
    let mut duplicate_read_preference = false;
    bson_scanner::scan_document(query.as_bytes(), |field| {
        let name = field.name_str().ok_or_else(|| {
            DocumentDBError::bad_value("BSON field name is not valid UTF-8".to_owned())
        })?;
        match name {
            QUERY_WRAPPER_FIELD => {
                duplicate_command |= command.is_some();
                command = Some(field);
            }
            READ_PREFERENCE_FIELD if hoist_read_preference => {
                duplicate_read_preference |= read_preference.is_some();
                read_preference = Some(field);
            }
            _ => {}
        }
        Ok(())
    })?;

    let Some(command) = command else {
        return Ok(None);
    };
    if duplicate_command {
        return Err(failed_to_parse("$query must be specified only once"));
    }
    if duplicate_read_preference {
        return Err(failed_to_parse(
            "$readPreference must be specified only once outside $query",
        ));
    }

    let command = command
        .as_embedded_document_bytes()
        .ok_or_else(|| failed_to_parse("$query must be a document"))?;

    Ok(Some(CommandWrapper {
        command: RawDocument::from_bytes(command)?,
        read_preference,
    }))
}

fn failed_to_parse(message: &str) -> DocumentDBError {
    DocumentDBError::documentdb_error(ErrorCode::FailedToParse, message.to_owned())
}

fn build_command(
    query: &RawDocument,
    db: Option<&str>,
    read_preference: Option<&RawField<'_>>,
) -> Result<RawDocumentBuf> {
    let query_bytes = query.as_bytes();

    if query_bytes.len() < 5 {
        return Err(DocumentDBError::documentdb_error(
            ErrorCode::InvalidLength,
            "OP_QUERY command document is too short".to_owned(),
        ));
    }

    let elements = &query_bytes[4..query_bytes.len() - 1];
    let read_preference_len = read_preference.map_or(0, |field| {
        READ_PREFERENCE_FIELD.len() + field.value().len() + 2
    });
    let db_len = db.map_or(0, |db| db.len() + 16);

    let mut body = Vec::with_capacity(query_bytes.len() + read_preference_len + db_len);
    let doc_start = bson_writer::begin_document(&mut body);
    body.extend_from_slice(elements);
    if let Some(field) = read_preference {
        body.push(field.element_type());
        body.extend_from_slice(READ_PREFERENCE_FIELD.as_bytes());
        body.push(0);
        body.extend_from_slice(field.value());
    }
    if let Some(db) = db {
        bson_writer::append_bson_string(&mut body, "$db", db);
    }
    bson_writer::end_document(&mut body, doc_start)?;

    // `RawDocumentBuf` is the owned byte store for normalized commands. It validates the outer
    // document once and then dereferences to `RawDocument` without per-access validation.
    RawDocumentBuf::from_bytes(body).map_err(|e| {
        DocumentDBError::internal_error(format!(
            "Failed to construct normalized OP_QUERY command: {e}"
        ))
    })
}

#[cfg(test)]
mod tests {
    use bson::{rawdoc, RawBson};
    use bytes::BufMut;

    use super::*;
    use crate::requests::{read_preference::ReadPreferenceMode, RequestType};

    /// Build a minimal `OP_QUERY` message from a namespace and BSON command body.
    fn build_op_query_message(namespace: &str, command: &[u8]) -> Vec<u8> {
        let mut msg = Vec::new();
        msg.put_u32_le(0); // flags
        msg.extend_from_slice(namespace.as_bytes());
        msg.put_u8(0); // null terminator for namespace
        msg.put_u32_le(0); // numberToSkip
        msg.put_u32_le(1); // numberToReturn
        msg.extend_from_slice(command);
        msg
    }

    fn bool_element(field_name: &str, value: bool) -> Vec<u8> {
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + 1);
        element.push(0x08);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.push(u8::from(value));
        element
    }

    fn int32_element(field_name: &str, value: i32) -> Vec<u8> {
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + std::mem::size_of::<i32>());
        element.push(0x10);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.extend_from_slice(&value.to_le_bytes());
        element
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
    fn op_query_injects_db_when_missing() {
        let command = rawdoc! { "find": "myCollection", "filter": {} };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());

        let request = parse_query(&msg, true, true).expect("should parse OP_QUERY");
        assert_eq!(request.db(), "testdb");
        assert_eq!(request.document().get_str("$db").unwrap(), "testdb");
        assert_eq!(request.request_type(), RequestType::Find);
    }

    #[test]
    fn op_query_preserves_existing_db() {
        let command = rawdoc! { "find": "myCollection", "$db": "fromBody" };
        let msg = build_op_query_message("wiredb.$cmd", command.as_bytes());

        let request = parse_query(&msg, true, true).expect("should parse OP_QUERY");
        assert_eq!(request.db(), "fromBody");
    }

    #[test]
    fn op_query_non_cmd_collection_returns_error() {
        let command = rawdoc! { "find": "myCollection" };
        let msg = build_op_query_message("testdb.regularCollection", command.as_bytes());

        let error = parse_query(&msg, true, true).expect_err("non-$cmd OP_QUERY should fail");
        assert_eq!(
            error.error_code(),
            crate::error::ErrorCode::CommandNotSupported
        );
    }

    #[test]
    fn op_query_invalid_db_type_is_rejected() {
        let command = rawdoc! { "find": "myCollection", "$db": 42 };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());

        parse_query(&msg, true, true).expect_err("non-string $db should be rejected");
    }

    #[test]
    fn op_query_truncated_frame_returns_invalid_length() {
        // Fewer than 4 bytes: too short to even hold the flags field.
        let msg = vec![0_u8; 2];

        let error =
            parse_query(&msg, true, true).expect_err("truncated OP_QUERY frame should fail");
        assert_eq!(error.error_code(), crate::error::ErrorCode::InvalidLength);
    }

    #[test]
    fn op_query_read_and_write_concern_validation_are_independent() {
        for read_enabled in [false, true] {
            for write_enabled in [false, true] {
                for invalid_read_concern in [false, true] {
                    for include_db in [false, true] {
                        let mut command = if invalid_read_concern {
                            rawdoc! {
                                "find": "items",
                                "readConcern": { "level": "invalid" }, "writeConcern": { "w": 1 },
                            }
                        } else {
                            rawdoc! {
                                "find": "items",
                                "readConcern": { "level": "local" }, "writeConcern": { "w": 51 },
                            }
                        };
                        if include_db {
                            command.append("$db", "testdb");
                        }
                        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());
                        let result = parse_query(&msg, read_enabled, write_enabled);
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
                            result
                                .expect("disabled concern validation must tolerate invalid input");
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn op_query_write_concern_validation_follows_dynamic_config() {
        use crate::{configuration::DynamicConfiguration, testing::TestDynamicConfiguration};

        // A malformed writeConcern (`w` out of range) that strict validation
        // rejects with FailedToParse.
        let command = rawdoc! {
            "insert": "myCollection",
            "$db": "testdb",
            "writeConcern": { "w": 51_i32 },
        };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());

        // Default config has the kill switch enabled, so parsing rejects it.
        let enabled = TestDynamicConfiguration::default();
        parse_query(
            &msg,
            enabled.enable_read_concern_validation(),
            enabled.enable_write_concern_validation(),
        )
        .expect_err("malformed writeConcern should be rejected when validation is enabled");

        // Flipping the kill switch off restores the permissive pre-validation
        // behavior and the same command parses successfully.
        let disabled = TestDynamicConfiguration::default();
        disabled.set_enable_write_concern_validation(false);
        let request = parse_query(
            &msg,
            disabled.enable_read_concern_validation(),
            disabled.enable_write_concern_validation(),
        )
        .expect("malformed writeConcern should be accepted when validation is disabled");
        assert_eq!(request.request_type(), RequestType::Insert);
    }

    #[test]
    fn op_query_payload_invalid_db_type_does_not_inject_duplicate() {
        let command = rawdoc! { "ping": 1, "$db": true };
        let msg = build_op_query_message("wiredb.$cmd", command.as_bytes());

        let request = parse_query_payload(&msg).expect("should parse OP_QUERY payload");

        assert_eq!(
            request.db_hint(),
            Some("wiredb"),
            "payload metadata should still carry the namespace database"
        );

        let db_count = request
            .document()
            .iter()
            .filter_map(std::result::Result::ok)
            .filter(|(k, _)| *k == "$db")
            .count();
        assert_eq!(
            db_count, 1,
            "payload parser should not append a duplicate database field"
        );
    }

    #[test]
    fn op_query_payload_valid_body_db_uses_body_hint() {
        let command = rawdoc! { "ping": 1, "$db": "fromBody" };
        let msg = build_op_query_message("wiredb.$cmd", command.as_bytes());

        let request = parse_query_payload(&msg).expect("should parse OP_QUERY payload");

        assert_eq!(request.db_hint(), Some("fromBody"));
        assert_eq!(request.document().get_str("$db").unwrap(), "fromBody");
    }

    #[test]
    fn op_query_payload_invalid_first_db_uses_namespace_hint() {
        let command = raw_document_from_elements(&[
            int32_element("ping", 1),
            bool_element("$db", true),
            string_element("$db", "ignoredBodyDb"),
        ]);
        let msg = build_op_query_message("wiredb.$cmd", command.as_bytes());

        let request = parse_query_payload(&msg).expect("should parse OP_QUERY payload");

        assert_eq!(request.db_hint(), Some("wiredb"));
    }

    #[test]
    fn op_query_payload_injects_db_when_missing() {
        let command = rawdoc! { "ping": 1 };
        let msg = build_op_query_message("payloadDb.$cmd", command.as_bytes());

        let request = parse_query_payload(&msg).expect("should parse OP_QUERY payload");

        assert_eq!(request.db_hint(), Some("payloadDb"));
        assert_eq!(request.document().get_str("$db").unwrap(), "payloadDb");
        assert_eq!(request.request_type(), RequestType::Ping);
    }

    fn wrapped_find() -> RawDocumentBuf {
        rawdoc! {
            "$query": { "find": "items", "filter": {} },
            "$readPreference": { "mode": "secondaryPreferred" },
        }
    }

    fn field_names(document: &RawDocument) -> Vec<&str> {
        document
            .iter()
            .map(|element| element.expect("valid field").0)
            .collect()
    }

    #[test]
    fn op_query_unwraps_query_wrapper_and_keeps_read_preference() {
        let msg = build_op_query_message("testdb.$cmd", wrapped_find().as_bytes());

        let request = parse_query(&msg, true, true).expect("wrapped command should parse");

        assert_eq!(request.request_type(), RequestType::Find);
        assert_eq!(request.db(), "testdb");
        assert_eq!(request.collection().unwrap(), "items");
        assert_eq!(
            field_names(request.document()),
            ["find", "filter", "$readPreference", "$db"]
        );
        assert_eq!(
            request
                .read_preference()
                .map(|preference| preference.mode()),
            Some(ReadPreferenceMode::SecondaryPreferred)
        );
    }

    #[test]
    fn op_query_query_wrapper_must_be_first_field() {
        let command = rawdoc! {
            "$readPreference": { "mode": "nearest" },
            "$query": { "count": "items" },
        };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());

        let error = parse_query(&msg, true, true).expect_err("leading field is not a command");

        assert_eq!(error.error_code(), ErrorCode::CommandNotFound);
    }

    #[test]
    fn op_query_wrapper_rejects_invalid_utf8_field_names() {
        let command = rawdoc! { "$query": { "find": "items" }, "x": 1 };
        let mut bytes = command.as_bytes().to_vec();
        let name = bytes
            .windows(3)
            .position(|window| window == b"\x10x\x00")
            .expect("test field should be present")
            + 1;
        bytes[name] = 0xff;
        let msg = build_op_query_message("testdb.$cmd", &bytes);

        let error = parse_query(&msg, true, true).expect_err("invalid field name is malformed");
        assert_eq!(error.error_code(), ErrorCode::BadValue);
        assert_eq!(
            error.error_message_user(),
            "BSON field name is not valid UTF-8"
        );
        parse_query_payload(&msg).expect_err("diagnostics must not accept malformed BSON");
    }

    #[test]
    fn op_query_wrapper_without_read_preference_keeps_command_database() {
        let inner = rawdoc! { "find": "items", "$db": "fromBody" };
        let command = rawdoc! { "$query": inner.clone() };
        let msg = build_op_query_message("wiredb.$cmd", command.as_bytes());

        let request = parse_query(&msg, true, true).expect("wrapped command should parse");

        assert_eq!(request.request_type(), RequestType::Find);
        assert_eq!(request.db(), "fromBody");
        assert_eq!(request.read_preference(), None);
        assert_eq!(request.document().as_bytes(), inner.as_bytes());
    }

    #[test]
    fn op_query_wrapper_ignores_other_wrapper_fields() {
        let command = rawdoc! {
            "$query": { "find": "items" },
            "$orderby": { "a": 1 },
            "$comment": "outside command",
        };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());

        let request = parse_query(&msg, true, true).expect("wrapped command should parse");

        assert_eq!(request.request_type(), RequestType::Find);
        assert_eq!(field_names(request.document()), ["find", "$db"]);
        assert_eq!(request.comment(), None);
    }

    #[test]
    fn op_query_wrapper_rejects_ambiguous_or_malformed_input() {
        let mut duplicate_query = rawdoc! { "$query": { "find": "items" } };
        duplicate_query.append("$query", rawdoc! { "insert": "items" });

        let mut duplicate_read_preference = rawdoc! {
            "$query": { "find": "items" },
            "$readPreference": { "mode": "primary" },
        };
        duplicate_read_preference.append("$readPreference", rawdoc! { "mode": "secondary" });

        let cases = [
            (rawdoc! { "$query": 1 }, "$query must be a document"),
            (
                rawdoc! { "$query": [{ "find": "items" }] },
                "$query must be a document",
            ),
            (duplicate_query, "$query must be specified only once"),
            (
                duplicate_read_preference,
                "$readPreference must be specified only once outside $query",
            ),
            (
                rawdoc! {
                    "$query": { "find": "items", "$readPreference": { "mode": "primary" } },
                    "$readPreference": { "mode": "primary" },
                },
                "$readPreference cannot be specified both inside and outside $query",
            ),
        ];

        for (command, message) in cases {
            let msg = build_op_query_message("testdb.$cmd", command.as_bytes());
            let error = parse_query(&msg, true, true).expect_err("wrapper should be rejected");
            assert_eq!(error.error_code(), ErrorCode::FailedToParse, "{command:?}");
            assert_eq!(error.error_message_user(), message, "{command:?}");
        }
    }

    #[test]
    fn op_query_wrapper_read_preference_is_validated_like_command_field() {
        for preference in [
            RawBson::Int32(1),
            RawBson::Document(rawdoc! {}),
            RawBson::Document(rawdoc! { "mode": "fastest" }),
            RawBson::Document(rawdoc! { "mode": "primary", "hedge": { "enabled": true } }),
        ] {
            let mut direct = rawdoc! { "find": "items" };
            direct.append("$readPreference", preference.clone());
            let direct_msg = build_op_query_message("testdb.$cmd", direct.as_bytes());
            let direct_error =
                parse_query(&direct_msg, true, true).expect_err("direct preference is invalid");

            let mut wrapped = rawdoc! { "$query": { "find": "items" } };
            wrapped.append("$readPreference", preference);
            let wrapped_msg = build_op_query_message("testdb.$cmd", wrapped.as_bytes());
            let wrapped_error =
                parse_query(&wrapped_msg, true, true).expect_err("wrapped preference is invalid");

            assert_eq!(wrapped_error.error_code(), direct_error.error_code());
            assert_eq!(
                wrapped_error.error_message_user(),
                direct_error.error_message_user()
            );
        }
    }

    #[test]
    fn op_query_documents_without_query_wrapper_are_unchanged() {
        let command = rawdoc! { "$readPreference": { "mode": "primary" }, "find": "items" };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());
        let error = parse_query(&msg, true, true).expect_err("leading field is not a command");
        assert_eq!(error.error_code(), ErrorCode::CommandNotFound);

        let command = rawdoc! { "find": "items", "$query": { "insert": "other" } };
        let msg = build_op_query_message("testdb.$cmd", command.as_bytes());
        let request = parse_query_payload(&msg).expect("leading command should parse");
        assert_eq!(request.request_type(), RequestType::Find);
        assert_eq!(field_names(request.document()), ["find", "$query", "$db"]);

        let msg = build_op_query_message("testdb.$cmd", rawdoc! {}.as_bytes());
        parse_query(&msg, true, true).expect_err("empty command should still fail");
    }

    #[test]
    fn op_query_payload_unwraps_query_wrapper() {
        let mut duplicate_read_preference = wrapped_find();
        duplicate_read_preference.append("$readPreference", rawdoc! { "mode": "primary" });
        let cases = [
            wrapped_find(),
            duplicate_read_preference,
            rawdoc! {
                "$query": { "find": "items", "$readPreference": { "mode": "primary" } },
                "$readPreference": { "mode": "secondary" },
            },
        ];

        for command in cases {
            let msg = build_op_query_message("payloadDb.$cmd", command.as_bytes());

            let request =
                parse_query_payload(&msg).expect("diagnostics should identify the command");

            assert_eq!(request.request_type(), RequestType::Find, "{command:?}");
            assert_eq!(request.db_hint(), Some("payloadDb"), "{command:?}");
            assert_eq!(
                request.document().get_str("find").unwrap(),
                "items",
                "{command:?}"
            );
        }
    }

    #[test]
    fn op_query_payload_rejects_wrapper_without_command_document() {
        let command = rawdoc! { "$query": "find", "$readPreference": { "mode": "primary" } };
        let msg = build_op_query_message("payloadDb.$cmd", command.as_bytes());

        let error = parse_query_payload(&msg).expect_err("wrapped command must be a document");

        assert_eq!(error.error_code(), ErrorCode::FailedToParse);
    }

    #[test]
    fn op_query_wrapper_rejects_unterminated_command_document() {
        let command = rawdoc! { "$query": { "find": "items" } };
        let mut bytes = command.as_bytes().to_vec();
        let inner_terminator = bytes.len() - 2;
        bytes[inner_terminator] = 1;
        let msg = build_op_query_message("testdb.$cmd", &bytes);

        for error in [
            parse_query(&msg, true, true).expect_err("malformed command document"),
            parse_query_payload(&msg).expect_err("malformed command document"),
        ] {
            assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
        }
    }

    /// Deterministic `SplitMix64` generator so a failing mutation can be reproduced.
    struct MutationRng(u64);

    impl MutationRng {
        fn next_u64(&mut self) -> u64 {
            self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
            let mut value = self.0;
            value = (value ^ (value >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
            value = (value ^ (value >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
            value ^ (value >> 31)
        }

        fn below(&mut self, bound: usize) -> usize {
            usize::try_from(self.next_u64() % u64::try_from(bound).unwrap()).unwrap()
        }

        fn byte(&mut self) -> u8 {
            self.next_u64().to_le_bytes()[0]
        }
    }

    fn assert_parsers_are_consistent(msg: &[u8], case: &str) {
        let outcome = std::panic::catch_unwind(|| {
            let strict = parse_query(msg, true, true);
            let preview = parse_query_payload(msg);
            if let Ok(request) = strict {
                let (command_name, _) =
                    bson_scanner::first_field_name(request.document().as_bytes())
                        .expect("accepted command has a first field");
                assert_ne!(command_name, QUERY_WRAPPER_FIELD);
                bson_scanner::scan_document(request.document().as_bytes(), |_| Ok(()))
                    .expect("accepted command is structurally valid");

                let preview = preview.expect("accepted command has a diagnostic preview");
                assert_eq!(preview.request_type(), request.request_type());
                assert_eq!(preview.db_hint(), Some(request.db()));
            }
        });
        assert!(
            outcome.is_ok(),
            "{case} failed for message {}",
            hex::encode(msg)
        );
    }

    #[test]
    fn op_query_parsers_handle_mutated_messages() {
        // Every BSON element type code, plus boundary bytes, so single-byte mutations can
        // retype an element while leaving the surrounding document structurally valid.
        const INTERESTING_BYTES: [u8; 23] = [
            0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
            0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x7f, 0x80, 0xff,
        ];
        const INTERESTING_LENGTHS: [i32; 7] = [-1, 0, 4, 5, 6, 0x7fff_ffff, i32::MIN];
        const RANDOM_MUTATIONS_PER_SEED: usize = 2_000;

        let mut duplicate_query = rawdoc! { "$query": { "find": "items" } };
        duplicate_query.append("$query", rawdoc! { "count": "items" });
        let seeds = [
            wrapped_find(),
            rawdoc! { "$query": { "find": "items", "$db": "fromBody" } },
            rawdoc! {
                "$query": { "aggregate": "items", "pipeline": [{ "$match": { "a": 1 } }] },
                "$readPreference": { "mode": "nearest", "maxStalenessSeconds": 120 },
                "$orderby": { "a": 1 },
            },
            rawdoc! {
                "$query": { "find": "items", "$readPreference": { "mode": "primary" } },
                "$readPreference": { "mode": "secondary" },
            },
            duplicate_query,
            rawdoc! { "find": "items", "filter": { "a": { "$gt": 1 } } },
            rawdoc! { "$query": {} },
            rawdoc! { "$query": { "ping": 1 }, "$readPreference": {} },
            rawdoc! { "$query": [{ "find": "items" }] },
        ];

        let mut rng = MutationRng(0x0D0C_5EED);
        for (seed_index, seed) in seeds.iter().enumerate() {
            let msg = build_op_query_message("testdb.$cmd", seed.as_bytes());
            assert_parsers_are_consistent(&msg, &format!("seed {seed_index}"));

            for length in 0..msg.len() {
                assert_parsers_are_consistent(
                    &msg[..length],
                    &format!("seed {seed_index}, truncated to {length}"),
                );
            }

            for position in 0..msg.len() {
                for value in INTERESTING_BYTES {
                    let mut mutated = msg.clone();
                    mutated[position] = value;
                    assert_parsers_are_consistent(
                        &mutated,
                        &format!("seed {seed_index}, byte {position} set to {value:#04x}"),
                    );
                }
            }

            for iteration in 0..RANDOM_MUTATIONS_PER_SEED {
                let mut mutated = msg.clone();
                for _ in 0..=rng.below(4) {
                    let position = rng.below(mutated.len());
                    if rng.below(4) == 0 && position + 4 <= mutated.len() {
                        let length = INTERESTING_LENGTHS[rng.below(INTERESTING_LENGTHS.len())];
                        mutated[position..position + 4].copy_from_slice(&length.to_le_bytes());
                    } else {
                        mutated[position] = rng.byte();
                    }
                }
                if rng.below(8) == 0 {
                    mutated.truncate(rng.below(mutated.len() + 1));
                }
                assert_parsers_are_consistent(
                    &mutated,
                    &format!("seed {seed_index}, random mutation {iteration}"),
                );
            }
        }

        for iteration in 0..RANDOM_MUTATIONS_PER_SEED {
            let length = rng.below(128);
            let msg: Vec<u8> = (0..length).map(|_| rng.byte()).collect();
            assert_parsers_are_consistent(&msg, &format!("random message {iteration}"));
        }
    }
}
