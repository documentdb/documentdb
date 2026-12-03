/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/bson.rs
 *
 *-------------------------------------------------------------------------
 */

use std::io::Cursor;

use bson::{Decimal128, RawBsonRef, RawDocument};

use crate::error::{DocumentDBError, ErrorCode};

/// Builds the error for bytes that do not form a valid BSON document.
///
/// Malformed framing or element encoding reports `InvalidBSON`, as the wire protocol does.
#[cold]
pub(crate) fn invalid_bson(message: String) -> DocumentDBError {
    DocumentDBError::documentdb_error(ErrorCode::InvalidBSON, message)
}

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

fn document_cursor_position_exceeds_buffer(
    position: usize,
    buffer_length: usize,
) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document cursor position {position} exceeds buffer length {buffer_length}"
    ))
}

fn truncated_document_size(remaining: usize) -> DocumentDBError {
    invalid_bson(format!(
        "BSON document length field needs 4 bytes, but only {remaining} remain"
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
    let buffer = *cursor.get_ref();
    if position > buffer.len() {
        return Err(document_cursor_position_exceeds_buffer(
            position,
            buffer.len(),
        ));
    }

    let data = &buffer[position..];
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

/// Converts a BSON [`Decimal128`] to `f64` by parsing its decimal string
/// representation. Returns [`None`] only when the string form does not parse as
/// an `f64` at all.
///
/// Non-finite decimal values parse successfully: `Infinity` and `-Infinity`
/// yield the corresponding infinite `f64`, and `NaN` yields a NaN `f64`. This
/// mirrors how a `Double` value is forwarded unchanged, so the returned value
/// is not guaranteed to be finite and the caller is responsible for any
/// finiteness or range checks it requires.
#[must_use]
pub fn decimal128_to_f64(value: Decimal128) -> Option<f64> {
    value.to_string().parse::<f64>().ok()
}

/// Returns whether a BSON [`Decimal128`] represents a numeric zero.
///
/// This inspects the coefficient digits of the decimal string form rather than
/// converting through `f64`, so it neither misclassifies a tiny non-zero value
/// that underflows `f64` to `0.0` nor depends on the byte representation (a
/// `Decimal128` compares equal only byte-for-byte, so `0`, `0.0`, `-0`, and
/// `0E5` are distinct values despite all being numerically zero). Non-finite
/// values (`NaN`, `Infinity`) contain non-digit characters and are reported as
/// non-zero.
#[must_use]
pub fn decimal128_is_zero(value: Decimal128) -> bool {
    let text = value.to_string();
    let coefficient = text
        .trim_start_matches(['+', '-'])
        .split(['E', 'e'])
        .next()
        .unwrap_or_default();

    let mut saw_digit = false;
    for c in coefficient.chars() {
        if c == '.' {
            continue;
        }
        if !c.is_ascii_digit() {
            return false;
        }
        saw_digit = true;
        if c != '0' {
            return false;
        }
    }
    saw_digit
}

/// Converts a BSON value to `bool` if it is a boolean, numeric, decimal, or null
/// value. Returns [`None`] for any other type so the caller can reject it.
#[must_use]
pub fn convert_to_bool(bson: RawBsonRef) -> Option<bool> {
    match bson {
        RawBsonRef::Boolean(b) => Some(b),
        RawBsonRef::Double(d) => Some(d != 0.0),
        RawBsonRef::Int32(i) => Some(i != 0),
        RawBsonRef::Int64(i) => Some(i != 0),
        RawBsonRef::Decimal128(d) => Some(!decimal128_is_zero(d)),
        RawBsonRef::Null => Some(false),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use bson::rawdoc;

    use super::*;

    #[test]
    fn convert_to_bool_accepts_bool_numeric_decimal_and_null() {
        assert_eq!(convert_to_bool(RawBsonRef::Boolean(true)), Some(true));
        assert_eq!(convert_to_bool(RawBsonRef::Boolean(false)), Some(false));
        assert_eq!(convert_to_bool(RawBsonRef::Int32(1)), Some(true));
        assert_eq!(convert_to_bool(RawBsonRef::Int32(0)), Some(false));
        assert_eq!(convert_to_bool(RawBsonRef::Int64(5)), Some(true));
        assert_eq!(convert_to_bool(RawBsonRef::Double(2.5)), Some(true));
        assert_eq!(convert_to_bool(RawBsonRef::Double(0.0)), Some(false));

        let nonzero = "1024".parse::<Decimal128>().expect("valid decimal");
        let zero = "0".parse::<Decimal128>().expect("valid decimal");
        assert_eq!(convert_to_bool(RawBsonRef::Decimal128(nonzero)), Some(true));
        assert_eq!(convert_to_bool(RawBsonRef::Decimal128(zero)), Some(false));

        assert_eq!(convert_to_bool(RawBsonRef::Null), Some(false));
    }

    #[test]
    fn convert_to_bool_rejects_non_numeric_types() {
        assert_eq!(convert_to_bool(RawBsonRef::String("x")), None);
    }

    #[test]
    fn decimal128_zero_detection_is_numeric_not_byte_wise() {
        for form in ["0", "0.0", "-0", "0E5", "0.000", "+0"] {
            let value = form.parse::<Decimal128>().expect("valid decimal");
            assert!(
                decimal128_is_zero(value),
                "{form} should be detected as zero"
            );
            assert_eq!(convert_to_bool(RawBsonRef::Decimal128(value)), Some(false));
        }

        // A non-zero value smaller than the smallest positive f64 must not be
        // misclassified as zero through an f64 underflow.
        let subnormal = "1E-400".parse::<Decimal128>().expect("valid decimal");
        assert!(!decimal128_is_zero(subnormal));
        assert_eq!(
            convert_to_bool(RawBsonRef::Decimal128(subnormal)),
            Some(true)
        );

        for form in ["1024", "-2.5", "1E-400", "Infinity", "-Infinity", "NaN"] {
            let value = form.parse::<Decimal128>().expect("valid decimal");
            assert!(!decimal128_is_zero(value), "{form} should be non-zero");
        }
    }

    use crate::testing::build_bson_document_with_declared_length;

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
    fn read_document_bytes_reads_valid_document() {
        let document = rawdoc! { "ok": 1_i32 };
        let bytes = document.as_bytes();
        let mut cursor = Cursor::new(bytes);

        let (raw, length) = read_document_bytes(&mut cursor).expect("document should parse");

        assert_eq!(raw.get_i32("ok").unwrap(), 1);
        assert_eq!(length, bytes.len());
        assert_eq!(
            cursor.position(),
            u64::try_from(bytes.len()).expect("test length should fit")
        );
    }
}
