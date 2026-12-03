// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/src/protocol/parse_error.rs

use std::fmt;

use crate::error::{DocumentDBError, ErrorCode};

pub fn bad_value_message_too_short(op_name: &str, part_name: &str) -> DocumentDBError {
    DocumentDBError::bad_value(format!("{op_name} message too short for {part_name}"))
}

pub fn invalid_length_message_too_short(op_name: &str, part_name: &str) -> DocumentDBError {
    DocumentDBError::documentdb_error(
        ErrorCode::InvalidLength,
        format!("{op_name} message too short for {part_name}"),
    )
}

pub fn invalid_length_message_extends_beyond(op_name: &str, part_name: &str) -> DocumentDBError {
    DocumentDBError::documentdb_error(
        ErrorCode::InvalidLength,
        format!("{op_name} {part_name} extends beyond message"),
    )
}

pub fn unsupported_op_msg_section(payload_type: u8) -> DocumentDBError {
    DocumentDBError::documentdb_error(
        ErrorCode::Location40432,
        format!("Unsupported OP_MSG section payload type {payload_type}"),
    )
}

pub fn document_sequence_size_negative(error: impl fmt::Display) -> DocumentDBError {
    sequence_overflow(format!("Document sequence size is negative: {error}"))
}

pub fn document_sequence_size_too_small(size: usize) -> DocumentDBError {
    sequence_overflow(format!(
        "Document sequence size {size} is smaller than the size field"
    ))
}

pub fn document_sequence_size_overflows() -> DocumentDBError {
    sequence_overflow("Document sequence size overflows message".to_owned())
}

pub fn document_sequence_extends_beyond(end: usize, len: usize) -> DocumentDBError {
    sequence_overflow(format!(
        "Document sequence extends beyond message: end {end}, len {len}"
    ))
}

pub fn document_sequence_offset_invalid(error: impl fmt::Display) -> DocumentDBError {
    sequence_overflow(format!("Document sequence offset is invalid: {error}"))
}

pub fn document_sequence_end_offset_invalid(error: impl fmt::Display) -> DocumentDBError {
    sequence_overflow(format!("Document sequence end offset is invalid: {error}"))
}

pub fn document_sequence_identifier_starts_beyond(position: usize, end: usize) -> DocumentDBError {
    sequence_overflow(format!(
        "Document sequence identifier starts beyond section: position {position}, end {end}"
    ))
}

pub fn document_sequence_identifier_extends_beyond(position: usize, end: usize) -> DocumentDBError {
    sequence_overflow(format!(
        "Document sequence identifier extends beyond section: position {position}, end {end}"
    ))
}

pub fn document_sequence_size_too_large(error: impl fmt::Display) -> DocumentDBError {
    sequence_overflow(format!("Document sequence size is too large: {error}"))
}

pub fn document_sequence_size_truncated(remaining: usize) -> DocumentDBError {
    sequence_overflow(format!(
        "Document sequence size field needs 4 bytes, but only {remaining} remain"
    ))
}

pub fn document_sequence_identifier_unterminated() -> DocumentDBError {
    sequence_overflow("Document sequence identifier is missing its NUL terminator".to_owned())
}

pub fn document_sequence_identifier_not_utf8(error: impl fmt::Display) -> DocumentDBError {
    DocumentDBError::bad_value(format!(
        "Document sequence identifier is not valid UTF-8: {error}"
    ))
}

pub fn op_msg_missing_body() -> DocumentDBError {
    DocumentDBError::documentdb_error(
        ErrorCode::Location40587,
        "OP_MSG message has no body section".to_owned(),
    )
}

// A document sequence header whose size or identifier does not fit the message reports Overflow,
// as the wire protocol does for a section that reads past its bounds.
fn sequence_overflow(message: String) -> DocumentDBError {
    DocumentDBError::documentdb_error(ErrorCode::Overflow, message)
}

pub fn message_missing_string() -> DocumentDBError {
    DocumentDBError::bad_value("Message did not contain a string".to_owned())
}

pub fn invalid_utf8_string(error: impl fmt::Display) -> DocumentDBError {
    tracing::error!("String was not a utf-8 string: {error}");
    DocumentDBError::bad_value("String was not a utf-8 string".to_owned())
}
