// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/src/protocol/raw_document.rs

use std::io::Cursor;

use bson::RawDocument;

use crate::{bson::invalid_bson, error::DocumentDBError};

fn invalid_document_cursor_position(error: impl std::fmt::Display) -> DocumentDBError {
    invalid_bson(format!("BSON document cursor position is invalid: {error}"))
}

fn negative_document_size(error: impl std::fmt::Display) -> DocumentDBError {
    invalid_bson(format!("BSON document size is negative: {error}"))
}

fn undersized_document_size(length: usize) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document size {length} is smaller than the minimum document size"
    ))
}

fn document_size_exceeds_remaining(length: usize, remaining: usize) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document size {length} exceeds remaining buffer {remaining}"
    ))
}

fn truncated_document_size(remaining: usize) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document length field needs 4 bytes, but only {remaining} remain"
    ))
}

fn document_cursor_position_exceeds_buffer(
    position: usize,
    buffer_length: usize,
) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document cursor position {position} exceeds buffer length {buffer_length}"
    ))
}

/// Read a document's raw BSON bytes from the provided reader.
///
/// This validates the outer BSON document length before slicing the message buffer. Field-level
/// validation is intentionally left to `protocol::bson_scanner` and `RawDocument` accessors.
///
/// # Errors
/// Returns error if the operation fails.
pub fn read_document_bytes<'a>(
    cursor: &mut Cursor<&'a [u8]>,
) -> Result<(&'a RawDocument, usize), DocumentDBError> {
    let position = usize::try_from(cursor.position()).map_err(invalid_document_cursor_position)?;
    let bytes = *cursor.get_ref();
    if position > bytes.len() {
        return Err(document_cursor_position_exceeds_buffer(
            position,
            bytes.len(),
        ));
    }

    let data = &bytes[position..];
    let Some(length_bytes) = data.first_chunk::<4>() else {
        return Err(truncated_document_size(data.len()));
    };
    let length =
        usize::try_from(i32::from_le_bytes(*length_bytes)).map_err(negative_document_size)?;

    if length < 5 {
        return Err(undersized_document_size(length));
    }

    if length > data.len() {
        return Err(document_size_exceeds_remaining(length, data.len()));
    }

    let doc = RawDocument::from_bytes(&data[..length])
        .map_err(|error| invalid_bson(format!("BSON document is malformed: {error}")))?;
    cursor
        .set_position(u64::try_from(position + length).map_err(invalid_document_cursor_position)?);
    Ok((doc, length))
}

#[cfg(test)]
mod tests {
    use bson::rawdoc;

    use super::*;
    use crate::{error::ErrorCode, testing::build_bson_document_with_declared_length};

    #[test]
    fn read_document_bytes_rejects_negative_length() {
        let bytes = build_bson_document_with_declared_length(-1, &[]);
        let mut cursor = Cursor::new(bytes.as_slice());

        let error =
            read_document_bytes(&mut cursor).expect_err("negative length should be rejected");
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn read_document_bytes_rejects_undersized_length() {
        let bytes = build_bson_document_with_declared_length(4, &[]);
        let mut cursor = Cursor::new(bytes.as_slice());

        let error =
            read_document_bytes(&mut cursor).expect_err("undersized length should be rejected");
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn read_document_bytes_rejects_length_beyond_buffer() {
        let bytes = build_bson_document_with_declared_length(100, &[0]);
        let mut cursor = Cursor::new(bytes.as_slice());

        let error =
            read_document_bytes(&mut cursor).expect_err("oversized document should be rejected");
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn read_document_bytes_rejects_cursor_position_beyond_buffer() {
        let bytes = 5_i32.to_le_bytes();
        let mut cursor = Cursor::new(bytes.as_slice());
        cursor.set_position(u64::try_from(usize::MAX).expect("usize max should fit in u64"));

        let error =
            read_document_bytes(&mut cursor).expect_err("cursor past buffer should be rejected");
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn read_document_bytes_rejects_malformed_in_bounds_document() {
        let mut bytes = rawdoc! { "find": "users" }.into_bytes();
        let last = bytes.len() - 1;
        bytes[last] = 1;
        let mut cursor = Cursor::new(bytes.as_slice());

        let error = read_document_bytes(&mut cursor)
            .expect_err("in-bounds document with invalid terminator should fail");
        assert_eq!(error.error_code(), ErrorCode::InvalidBSON);
    }

    #[test]
    fn read_document_bytes_reads_valid_document() {
        let doc = rawdoc! { "find": "users" };
        let mut cursor = Cursor::new(doc.as_bytes());

        let (raw, length) = read_document_bytes(&mut cursor).expect("document should parse");

        assert_eq!(length, doc.as_bytes().len());
        assert_eq!(
            raw.get_str("find").expect("find should be present"),
            "users"
        );
        assert_eq!(cursor.position(), u64::try_from(length).unwrap());
    }
}
