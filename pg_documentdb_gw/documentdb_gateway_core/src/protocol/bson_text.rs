// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/src/protocol/bson_text.rs
//
// Bounded text rendering of raw BSON documents.
//
// Produces the same text as the `bson` crate's `Document` display, directly
// from raw bytes and without building a document tree. Nested documents and
// arrays are walked with an explicit stack of `bson_scanner::FieldIter`s
// instead of recursion, and output stops once a byte budget is reached. The
// text, allocations, and nesting depth are bounded by the budget, and string
// values are validated only as far as they are rendered.

use std::fmt::{self, Write as _};

use base64::{engine::general_purpose::STANDARD as BASE64_STANDARD, Engine as _};
use bson::{oid::ObjectId, DateTime, Decimal128, Timestamp};

use crate::{
    bson::invalid_bson,
    error::{DocumentDBError, Result},
    protocol::bson_scanner::{FieldIter, RawField},
};

const DOUBLE: u8 = 0x01;
const STRING: u8 = 0x02;
const DOCUMENT: u8 = 0x03;
const ARRAY: u8 = 0x04;
const BINARY: u8 = 0x05;
const UNDEFINED: u8 = 0x06;
const OBJECT_ID: u8 = 0x07;
const BOOLEAN: u8 = 0x08;
const DATE_TIME: u8 = 0x09;
const NULL: u8 = 0x0A;
const REGULAR_EXPRESSION: u8 = 0x0B;
const DB_POINTER: u8 = 0x0C;
const JAVASCRIPT_CODE: u8 = 0x0D;
const SYMBOL: u8 = 0x0E;
const JAVASCRIPT_CODE_WITH_SCOPE: u8 = 0x0F;
const INT32: u8 = 0x10;
const TIMESTAMP: u8 = 0x11;
const INT64: u8 = 0x12;
const DECIMAL128: u8 = 0x13;
const MIN_KEY: u8 = 0xFF;
const MAX_KEY: u8 = 0x7F;

/// Binary subtype whose payload starts with an inner `int32` length that the
/// display text omits.
const BINARY_OLD_SUBTYPE: u8 = 0x02;

/// Non-ASCII regex options longer than this are written in wire order instead
/// of sorted. Valid options are a few ASCII letters, which are always sorted.
const MAX_SORTED_NON_ASCII_REGEX_OPTIONS: usize = 64;

/// How the renderer writes one field of a document the policy is consulted for.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum FieldAction {
    /// Render the field and its value.
    Keep,
    /// Leave the field out.
    Omit,
    /// Render the field with a `null` value.
    Null,
    /// Render the field and, when its value is a document, consult the policy
    /// for that document's fields too. Same as [`FieldAction::Keep`] for other
    /// values.
    Descend,
}

/// Identifies the document a policy decision is made for.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct FieldScope<'a> {
    /// Nesting depth of the document: `0` for the rendered document itself.
    pub depth: usize,
    /// Name of the document's first field, such as a command name.
    pub first_field: &'a str,
}

/// Rendered text, cut short when it reached the budget.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct RenderedText {
    text: String,
    truncated: bool,
}

impl RenderedText {
    /// Returns the rendered text.
    #[must_use]
    pub fn as_str(&self) -> &str {
        &self.text
    }

    /// Returns whether rendering stopped at the budget before the end of the document.
    #[must_use]
    pub const fn is_truncated(&self) -> bool {
        self.truncated
    }

    /// Returns the rendered text and whether it was truncated.
    #[must_use]
    pub fn into_parts(self) -> (String, bool) {
        (self.text, self.truncated)
    }
}

/// Renders `document` as `bson::Document` display text, keeping at most
/// `budget` bytes.
///
/// `policy` decides how each field of the rendered document is written, and of
/// every nested document it returned [`FieldAction::Descend`] for. Fields of
/// other nested documents and of arrays are always kept. Duplicate field names
/// are rendered as sent.
///
/// Rendering stops at the budget without reading the rest of the document and
/// cuts the text on a UTF-8 character boundary. String values are validated as
/// UTF-8 only as far as they are rendered; the field scanner still steps over
/// each rendered field once, and regex options are read in full to sort them.
/// Every nesting level writes at least one byte, so the explicit stack never
/// holds more than `budget` levels.
///
/// # Errors
///
/// Returns an error if the rendered part of `document` is malformed.
pub fn render_bounded<P>(document: &[u8], budget: usize, mut policy: P) -> Result<RenderedText>
where
    P: FnMut(FieldScope<'_>, &str) -> FieldAction,
{
    let mut out = BoundedWriter::new(budget);
    match render(&mut out, document, &mut policy) {
        Ok(()) | Err(RenderStop::Full) => Ok(out.finish()),
        Err(RenderStop::Malformed(error)) => Err(error),
    }
}

/// Renders `document` like [`render_bounded`], keeping every field.
///
/// # Errors
///
/// Returns an error if the rendered part of `document` is malformed.
pub fn render_bounded_document(document: &[u8], budget: usize) -> Result<RenderedText> {
    render_bounded(document, budget, |_, _| FieldAction::Keep)
}

/// Why rendering stopped before the end of the document.
enum RenderStop {
    /// The budget was reached; the text so far is kept.
    Full,
    /// The document is malformed; no text is returned.
    Malformed(DocumentDBError),
}

impl From<fmt::Error> for RenderStop {
    // `BoundedWriter` is the only writer and fails only once its budget is spent.
    fn from(_: fmt::Error) -> Self {
        Self::Full
    }
}

impl From<DocumentDBError> for RenderStop {
    fn from(error: DocumentDBError) -> Self {
        Self::Malformed(error)
    }
}

/// A `String` writer that keeps at most `budget` bytes, never splitting a UTF-8
/// character, and fails once the budget is reached so rendering stops early.
struct BoundedWriter {
    text: String,
    budget: usize,
    truncated: bool,
}

impl BoundedWriter {
    const fn new(budget: usize) -> Self {
        Self {
            text: String::new(),
            budget,
            truncated: false,
        }
    }

    const fn remaining(&self) -> usize {
        self.budget.saturating_sub(self.text.len())
    }

    fn finish(self) -> RenderedText {
        RenderedText {
            text: self.text,
            truncated: self.truncated,
        }
    }
}

impl fmt::Write for BoundedWriter {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let remaining = self.remaining();
        if s.len() <= remaining {
            self.text.push_str(s);
            return Ok(());
        }

        let mut cut = remaining;
        while !s.is_char_boundary(cut) {
            cut -= 1;
        }
        self.text.push_str(&s[..cut]);
        self.truncated = true;
        Err(fmt::Error)
    }
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum Container {
    Document,
    Array,
}

/// One document or array being rendered.
struct Frame<'a> {
    fields: FieldIter<'a>,
    container: Container,
    consult_policy: bool,
    first_field: Option<&'a str>,
    wrote_field: bool,
}

impl<'a> Frame<'a> {
    fn new(bytes: &'a [u8], container: Container, consult_policy: bool) -> Result<Self> {
        Ok(Self {
            fields: FieldIter::new(bytes)?,
            container,
            consult_policy,
            first_field: None,
            wrote_field: false,
        })
    }
}

fn render<P>(
    out: &mut BoundedWriter,
    document: &[u8],
    policy: &mut P,
) -> std::result::Result<(), RenderStop>
where
    P: FnMut(FieldScope<'_>, &str) -> FieldAction,
{
    let mut stack = vec![Frame::new(document, Container::Document, true)?];
    out.write_str("{")?;

    while !stack.is_empty() {
        let depth = stack.len() - 1;
        let frame = &mut stack[depth];
        let Some(field) = frame.fields.next_field()? else {
            let close = match frame.container {
                Container::Document if frame.wrote_field => " }",
                Container::Document => "}",
                Container::Array => "]",
            };
            stack.pop();
            out.write_str(close)?;
            continue;
        };

        let name = field
            .name_str()
            .ok_or_else(|| malformed("field name is not valid UTF-8"))?;
        let action = if frame.consult_policy {
            let first_field = *frame.first_field.get_or_insert(name);
            policy(FieldScope { depth, first_field }, name)
        } else {
            FieldAction::Keep
        };
        if action == FieldAction::Omit {
            continue;
        }

        match frame.container {
            Container::Document => {
                out.write_str(if frame.wrote_field { ", " } else { " " })?;
                write!(out, "\"{name}\": ")?;
            }
            Container::Array if frame.wrote_field => out.write_str(", ")?,
            Container::Array => {}
        }
        frame.wrote_field = true;

        let nested = match (action, field.element_type()) {
            (FieldAction::Null, _) => {
                out.write_str("null")?;
                None
            }
            (_, DOCUMENT) => Some(Frame::new(
                field.value(),
                Container::Document,
                action == FieldAction::Descend,
            )?),
            (_, ARRAY) => Some(Frame::new(field.value(), Container::Array, false)?),
            _ => {
                write_scalar(out, &field)?;
                None
            }
        };

        if let Some(nested) = nested {
            out.write_str(match nested.container {
                Container::Document => "{",
                Container::Array => "[",
            })?;
            stack.push(nested);
        }
    }

    Ok(())
}

/// Writes a non-container value the way `bson::Bson` display does.
fn write_scalar(
    out: &mut BoundedWriter,
    field: &RawField<'_>,
) -> std::result::Result<(), RenderStop> {
    let value = field.value();
    match field.element_type() {
        DOUBLE => write!(out, "{}", f64::from_le_bytes(fixed(value)?))?,
        STRING => {
            out.write_str("\"")?;
            write_text(out, string_bytes(value)?.0)?;
            out.write_str("\"")?;
        }
        BINARY => write_binary(out, value)?,
        UNDEFINED => out.write_str("undefined")?,
        OBJECT_ID => write!(out, "ObjectId(\"{}\")", ObjectId::from_bytes(fixed(value)?))?,
        BOOLEAN => match value {
            [0] => out.write_str("false")?,
            [1] => out.write_str("true")?,
            _ => return Err(malformed("invalid boolean value").into()),
        },
        DATE_TIME => write!(
            out,
            "DateTime(\"{}\")",
            DateTime::from_millis(i64::from_le_bytes(fixed(value)?))
        )?,
        NULL => out.write_str("null")?,
        REGULAR_EXPRESSION => write_regex(out, value)?,
        DB_POINTER => {
            let (namespace, consumed) = string_bytes(value)?;
            let id = ObjectId::from_bytes(fixed(&value[consumed..])?);
            out.write_str("DbPointer(")?;
            write_text(out, namespace)?;
            write!(out, ", {id})")?;
        }
        JAVASCRIPT_CODE => write_text(out, string_bytes(value)?.0)?,
        SYMBOL => {
            out.write_str("Symbol(\"")?;
            write_text(out, string_bytes(value)?.0)?;
            out.write_str("\")")?;
        }
        JAVASCRIPT_CODE_WITH_SCOPE => {
            // `int32` total length, the code string, then the scope document,
            // which the display text omits.
            let code = value
                .get(4..)
                .ok_or_else(|| malformed("truncated code with scope"))?;
            write_text(out, string_bytes(code)?.0)?;
        }
        INT32 => write!(out, "{}", i32::from_le_bytes(fixed(value)?))?,
        TIMESTAMP => {
            let bytes: [u8; 8] = fixed(value)?;
            let timestamp = Timestamp {
                increment: u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]),
                time: u32::from_le_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]),
            };
            write!(out, "{timestamp}")?;
        }
        INT64 => write!(out, "{}", i64::from_le_bytes(fixed(value)?))?,
        DECIMAL128 => write!(out, "{}", Decimal128::from_bytes(fixed(value)?))?,
        MIN_KEY => out.write_str("MinKey")?,
        MAX_KEY => out.write_str("MaxKey")?,
        element_type => {
            return Err(invalid_bson(format!(
                "Malformed BSON: unsupported element type 0x{element_type:02X}"
            ))
            .into())
        }
    }
    Ok(())
}

/// Writes `Binary(subtype, base64)`, encoding only the bytes that can fit.
fn write_binary(out: &mut BoundedWriter, value: &[u8]) -> std::result::Result<(), RenderStop> {
    let length = usize::try_from(i32::from_le_bytes(fixed(value)?))
        .map_err(|error| malformed(&format!("invalid binary length: {error}")))?;
    let subtype = *value.get(4).ok_or_else(|| malformed("truncated binary"))?;
    let mut data = value
        .get(5..5 + length)
        .ok_or_else(|| malformed("truncated binary"))?;
    if subtype == BINARY_OLD_SUBTYPE {
        data = data
            .get(4..)
            .ok_or_else(|| malformed("old binary subtype has no inner length"))?;
    }

    write!(out, "Binary({subtype:#x}, ")?;
    // Base64 of a prefix made of whole 3-byte groups is a prefix of the full
    // encoding, so only the bytes that fit in the remaining budget are encoded.
    let encodable = (out.remaining() / 4 + 1) * 3;
    out.write_str(&BASE64_STANDARD.encode(&data[..data.len().min(encodable)]))?;
    out.write_str(")")?;
    Ok(())
}

/// Writes `/pattern/options` with the options sorted, as the `bson` crate
/// stores them when it builds an owned regex.
fn write_regex(out: &mut BoundedWriter, value: &[u8]) -> std::result::Result<(), RenderStop> {
    let pattern_length = value
        .iter()
        .position(|&byte| byte == 0)
        .ok_or_else(|| malformed("unterminated regex pattern"))?;
    let (options, _) = read_cstring(&value[pattern_length + 1..])?;
    out.write_str("/")?;
    write_text(out, &value[..pattern_length])?;
    out.write_str("/")?;

    if options.is_ascii() {
        // A counting sort keeps the work linear for any options length.
        let mut counts = [0_usize; 128];
        for byte in options.bytes() {
            counts[usize::from(byte)] += 1;
        }
        for (byte, &count) in (0_u8..).zip(counts.iter()) {
            for _ in 0..count {
                out.write_char(char::from(byte))?;
            }
        }
    } else if options.chars().count() <= MAX_SORTED_NON_ASCII_REGEX_OPTIONS {
        let mut sorted: Vec<char> = options.chars().collect();
        sorted.sort_unstable();
        sorted
            .into_iter()
            .try_for_each(|option| out.write_char(option))?;
    } else {
        out.write_str(options)?;
    }
    Ok(())
}

/// Splits a length-prefixed string into its content bytes and the bytes
/// consumed. The content is validated when it is written.
fn string_bytes(bytes: &[u8]) -> Result<(&[u8], usize)> {
    let length = usize::try_from(i32::from_le_bytes(fixed(bytes)?))
        .map_err(|error| malformed(&format!("invalid string length: {error}")))?;
    if length == 0 {
        return Err(malformed("zero string length"));
    }
    let end = 4 + length;
    let content = bytes
        .get(4..end - 1)
        .filter(|_| bytes.get(end - 1) == Some(&0))
        .ok_or_else(|| malformed("truncated string"))?;
    Ok((content, end))
}

/// Writes `content` as UTF-8 text, validating only the bytes that can still
/// fit in the budget. Invalid UTF-8 in that part is an error.
fn write_text(out: &mut BoundedWriter, content: &[u8]) -> std::result::Result<(), RenderStop> {
    // A UTF-8 character is at most four bytes, so three bytes past the
    // remaining budget always complete the last character that can fit.
    let visible_length = content.len().min(out.remaining().saturating_add(3));
    let visible = &content[..visible_length];
    let text = match std::str::from_utf8(visible) {
        Ok(text) => text,
        // The budget cut the last character; keep the complete ones before it.
        Err(error) if error.error_len().is_none() && visible_length < content.len() => {
            std::str::from_utf8(&visible[..error.valid_up_to()])
                .map_err(|error| malformed(&format!("string is not valid UTF-8: {error}")))?
        }
        Err(error) => {
            return Err(malformed(&format!("string is not valid UTF-8: {error}")).into());
        }
    };
    out.write_str(text)?;
    if visible_length < content.len() {
        // The rest of the string does not fit, even if `text` filled the budget exactly.
        out.truncated = true;
        return Err(RenderStop::Full);
    }
    Ok(())
}

/// Reads a null-terminated string, returning it and the bytes consumed.
fn read_cstring(bytes: &[u8]) -> Result<(&str, usize)> {
    let end = bytes
        .iter()
        .position(|&byte| byte == 0)
        .ok_or_else(|| malformed("unterminated cstring"))?;
    let text = std::str::from_utf8(&bytes[..end])
        .map_err(|error| malformed(&format!("cstring is not valid UTF-8: {error}")))?;
    Ok((text, end + 1))
}

fn fixed<const N: usize>(bytes: &[u8]) -> Result<[u8; N]> {
    bytes
        .get(..N)
        .and_then(|prefix| prefix.try_into().ok())
        .ok_or_else(|| malformed("truncated value"))
}

fn malformed(detail: &str) -> DocumentDBError {
    invalid_bson(format!("Malformed BSON: {detail}"))
}

#[cfg(test)]
mod tests {
    use bson::{doc, rawdoc, spec::BinarySubtype, Binary, Bson, Document, RawDocumentBuf, Regex};

    use super::*;

    fn bytes(document: &Document) -> Vec<u8> {
        let mut bytes = Vec::new();
        document
            .to_writer(&mut bytes)
            .expect("document should serialize");
        bytes
    }

    /// Display text of the owned document the previous telemetry path built.
    fn display_of(bytes: &[u8]) -> String {
        Document::try_from(bson::RawDocument::from_bytes(bytes).expect("valid document"))
            .expect("document should convert")
            .to_string()
    }

    /// Builds `depth` levels of single-field nesting by hand; the `bson`
    /// builders recurse and cannot construct inputs this deep.
    fn nested_bytes(depth: usize, element_type: u8, key: u8) -> Vec<u8> {
        let mut bytes = Vec::with_capacity(depth * 8 + 5);
        for level in 0..depth {
            let length = i32::try_from(5 + 8 * (depth - level)).expect("length fits");
            bytes.extend_from_slice(&length.to_le_bytes());
            bytes.extend_from_slice(&[element_type, key, 0]);
        }
        bytes.extend_from_slice(&[5, 0, 0, 0, 0]);
        bytes.extend(std::iter::repeat_n(0_u8, depth));
        bytes
    }

    #[test]
    fn renders_every_type_like_document_display() {
        let document = doc! {
            "find": "users",
            "double": 1.5,
            "whole": 2.0,
            "int32": 7_i32,
            "int64": 9_000_000_000_i64,
            "bool": true,
            "null": Bson::Null,
            "string": "quote \" and \\ backslash",
            "nested": { "a": [1_i32, "two", { "b": [] }], "empty": {} },
            "regex": Regex { pattern: "^a".to_owned(), options: "mi".to_owned() },
            "code": Bson::JavaScriptCode("x".to_owned()),
            "codeWithScope": bson::JavaScriptCodeWithScope {
                code: "y".to_owned(),
                scope: doc! { "s": 1_i32 },
            },
            "timestamp": bson::Timestamp { time: 1, increment: 2 },
            "binary": Binary { subtype: BinarySubtype::Generic, bytes: vec![1, 2, 3, 4] },
            "oldBinary": Binary { subtype: BinarySubtype::BinaryOld, bytes: vec![5, 6] },
            "oid": ObjectId::parse_str("0123456789abcdef01234567").expect("valid id"),
            "date": DateTime::from_millis(1_700_000_000_000),
            "symbol": Bson::Symbol("sym".to_owned()),
            "decimal": "1.25".parse::<Decimal128>().expect("valid decimal"),
            "undefined": Bson::Undefined,
            "min": Bson::MinKey,
            "max": Bson::MaxKey,
        };
        let bytes = bytes(&document);

        let rendered = render_bounded_document(&bytes, usize::MAX).expect("should render");

        assert_eq!(rendered.as_str(), display_of(&bytes));
        assert!(!rendered.is_truncated());
    }

    #[test]
    fn renders_regex_options_sorted_from_wire_order() {
        let mut command = RawDocumentBuf::new();
        command.append_ref(
            "regex",
            bson::RawBsonRef::RegularExpression(bson::RawRegexRef {
                pattern: "^a",
                options: "xmi",
            }),
        );

        let rendered = render_bounded_document(command.as_bytes(), usize::MAX).expect("render");

        assert_eq!(rendered.as_str(), display_of(command.as_bytes()));
        assert_eq!(rendered.as_str(), "{ \"regex\": /^a/imx }");
    }

    #[test]
    fn renders_empty_document_and_array() {
        let bytes = bytes(&doc! { "a": {}, "b": [] });

        let rendered = render_bounded_document(&bytes, usize::MAX).expect("render");

        assert_eq!(rendered.as_str(), "{ \"a\": {}, \"b\": [] }");
        assert_eq!(
            render_bounded_document(&self::bytes(&doc! {}), 16)
                .expect("render")
                .as_str(),
            "{}"
        );
    }

    #[test]
    fn deep_nesting_renders_without_recursion() {
        // Converting these to an owned document recursed once per level and
        // overflowed the thread stack at about ten thousand levels.
        for (element_type, key) in [(DOCUMENT, b'a'), (ARRAY, b'0')] {
            let bytes = nested_bytes(1_000_000, element_type, key);

            let rendered = render_bounded_document(&bytes, 2048).expect("render");

            assert!(rendered.is_truncated());
            assert_eq!(rendered.as_str().len(), 2048);
        }
    }

    #[test]
    fn large_values_render_a_bounded_prefix() {
        let size = 16 * 1024 * 1024;
        for document in [
            doc! { "big": "\u{e9}".repeat(size / 2) },
            doc! { "big": Binary { subtype: BinarySubtype::Generic, bytes: vec![0xAB; size] } },
        ] {
            let bytes = bytes(&document);

            let rendered = render_bounded_document(&bytes, 2047).expect("render");

            assert!(rendered.is_truncated());
            assert!(rendered.as_str().len() <= 2047);
            assert!(display_of(&bytes).starts_with(rendered.as_str()));
        }
    }

    #[test]
    fn truncation_keeps_whole_characters() {
        let bytes = bytes(&doc! { "s": "\u{1F600}".repeat(10) });
        for budget in 0..40 {
            let rendered = render_bounded_document(&bytes, budget).expect("render");

            assert!(rendered.as_str().len() <= budget);
            assert!(display_of(&bytes).starts_with(rendered.as_str()));
        }
    }

    #[test]
    fn exact_budget_is_not_truncated() {
        let bytes = bytes(&doc! { "a": 1_i32 });
        let full = display_of(&bytes);

        let rendered = render_bounded_document(&bytes, full.len()).expect("render");

        assert_eq!(rendered.as_str(), full);
        assert!(!rendered.is_truncated());
    }

    #[test]
    fn malformed_documents_are_rejected() {
        // A string whose declared length runs past the document end.
        let mut overrun = vec![14, 0, 0, 0, STRING, b'a', 0];
        overrun.extend_from_slice(&100_i32.to_le_bytes());
        overrun.extend_from_slice(&[b'x', 0, 0]);
        // A string that is not valid UTF-8.
        let mut invalid_utf8 = vec![14, 0, 0, 0, STRING, b'a', 0];
        invalid_utf8.extend_from_slice(&2_i32.to_le_bytes());
        invalid_utf8.extend_from_slice(&[0xFF, 0, 0]);

        for bytes in [overrun, invalid_utf8, vec![5, 0, 0, 0, 1]] {
            let error = render_bounded_document(&bytes, 2048).expect_err("malformed input");

            assert_eq!(error.error_code(), crate::error::ErrorCode::InvalidBSON);
        }
    }

    #[test]
    fn strings_are_validated_only_as_far_as_they_are_rendered() {
        let string_document = |content: &[u8]| {
            let mut bytes = vec![0, 0, 0, 0, STRING, b's', 0];
            let length = i32::try_from(content.len() + 1).expect("length fits");
            bytes.extend_from_slice(&length.to_le_bytes());
            bytes.extend_from_slice(content);
            bytes.extend_from_slice(&[0, 0]);
            let total = i32::try_from(bytes.len()).expect("length fits");
            bytes[..4].copy_from_slice(&total.to_le_bytes());
            bytes
        };
        let mut tail_invalid = vec![b'x'; 64];
        tail_invalid.push(0xFF);
        let mut head_invalid = vec![0xFF];
        head_invalid.extend_from_slice(&[b'x'; 64]);

        let rendered =
            render_bounded_document(&string_document(&tail_invalid), 32).expect("prefix is valid");
        let error = render_bounded_document(&string_document(&head_invalid), 32)
            .expect_err("rendered part is invalid");

        assert!(rendered.is_truncated());
        assert_eq!(rendered.as_str(), format!("{{ \"s\": \"{}", "x".repeat(24)));
        assert_eq!(error.error_code(), crate::error::ErrorCode::InvalidBSON);
    }

    #[test]
    fn policy_applies_to_top_level_and_descended_documents_only() {
        let bytes = bytes(&doc! {
            "createUser": "admin",
            "pwd": "secret",
            "extra": { "pwd": "nested-is-kept" },
            "explain": { "updateUser": "admin", "pwd": "secret", "roles": [] },
            "token": "secret",
        });
        let mut scopes = Vec::new();

        let rendered = render_bounded(&bytes, usize::MAX, |scope, key| {
            scopes.push((scope.depth, scope.first_field.to_owned(), key.to_owned()));
            match key {
                "pwd" => FieldAction::Omit,
                "token" => FieldAction::Null,
                "explain" => FieldAction::Descend,
                _ => FieldAction::Keep,
            }
        })
        .expect("render");

        assert_eq!(
            rendered.as_str(),
            "{ \"createUser\": \"admin\", \"extra\": { \"pwd\": \"nested-is-kept\" }, \
             \"explain\": { \"updateUser\": \"admin\", \"roles\": [] }, \"token\": null }"
        );
        assert!(scopes.contains(&(1, "updateUser".to_owned(), "pwd".to_owned())));
        assert!(!scopes
            .iter()
            .any(|(depth, first, _)| *depth == 1 && first == "pwd"));
    }

    #[test]
    fn omitting_the_only_field_renders_an_empty_document() {
        let bytes = rawdoc! { "pwd": "secret" }.into_bytes();

        let rendered =
            render_bounded(&bytes, usize::MAX, |_, _| FieldAction::Omit).expect("render");

        assert_eq!(rendered.as_str(), "{}");
    }
}
