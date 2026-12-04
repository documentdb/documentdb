/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/protocol/message.rs
 *
 *-------------------------------------------------------------------------
 */

use std::io::Cursor;

use ::bson::RawDocument;
use bitflags::bitflags;

use crate::{
    error::DocumentDBError,
    protocol::{parse_error, raw_document, util::SyncLittleEndianRead},
};

#[derive(Debug)]
pub struct Message<'a> {
    _response_to: i32,
    flags: MessageFlags,
    command: &'a RawDocument,
    extra: Option<MessageSection<'a>>,
    too_many_sections: bool,
    _checksum: Option<u32>,
    _request_id: Option<i32>,
}

impl<'a> Message<'a> {
    /// # Errors
    /// Returns error if the operation fails.
    pub fn read_from_op_msg(
        mut reader: Cursor<&'a [u8]>,
        response_to: i32,
    ) -> Result<Self, DocumentDBError> {
        let message_bytes = *reader.get_ref();

        let raw_flags = reader.read_u32_sync()?;
        validate_required_flag_bits(raw_flags)?;
        let flags = MessageFlags::from_bits_truncate(raw_flags);
        let checksum_present = flags.contains(MessageFlags::CHECKSUM_PRESENT);
        let section_start = usize::try_from(reader.position()).map_err(|error| {
            DocumentDBError::bad_value(format!("OP_MSG section offset is invalid: {error}"))
        })?;

        let section_end = if checksum_present {
            message_bytes
                .len()
                .checked_sub(std::mem::size_of::<u32>())
                .ok_or_else(|| {
                    DocumentDBError::bad_value(
                        "OP_MSG checksumPresent requires four trailing checksum bytes".to_owned(),
                    )
                })
                .and_then(|end| {
                    if end < section_start {
                        Err(DocumentDBError::bad_value(
                            "OP_MSG checksumPresent requires four trailing checksum bytes"
                                .to_owned(),
                        ))
                    } else {
                        Ok(end)
                    }
                })?
        } else {
            message_bytes.len()
        };

        let mut section_reader = Cursor::new(&message_bytes[..section_end]);
        section_reader.set_position(reader.position());
        let mut command = None;
        let mut extra = None;
        let mut too_many_sections = false;

        while usize::try_from(section_reader.position()).unwrap_or(usize::MAX) < section_end {
            let section = MessageSection::read(&mut section_reader)?;

            match section {
                MessageSection::Document(document) if command.is_none() => {
                    command = Some(document);
                }
                MessageSection::Document(document) if extra.is_none() => {
                    extra = Some(MessageSection::Document(document));
                }
                MessageSection::Sequence { .. } if extra.is_none() => {
                    extra = Some(section);
                }
                MessageSection::Document(_) | MessageSection::Sequence { .. } => {
                    too_many_sections = true;
                }
            }
        }

        let checksum = if checksum_present {
            reader.set_position(u64::try_from(section_end).map_err(|error| {
                DocumentDBError::bad_value(format!("OP_MSG checksum offset is invalid: {error}"))
            })?);

            Some(reader.read_u32_sync()?)
        } else {
            let position = usize::try_from(section_reader.position()).map_err(|error| {
                DocumentDBError::bad_value(format!("OP_MSG section offset is invalid: {error}"))
            })?;

            let length_remaining = message_bytes.len().saturating_sub(position);
            if length_remaining != 0 {
                return Err(DocumentDBError::bad_value(format!(
                    "Malformed message. Expecting {length_remaining} more bytes of data"
                )));
            }

            None
        };

        let command = command.ok_or_else(parse_error::op_msg_missing_body)?;

        Ok(Message {
            _response_to: response_to,
            flags,
            command,
            extra,
            too_many_sections,
            _checksum: checksum,
            _request_id: None,
        })
    }

    #[must_use]
    pub(crate) const fn requires_response(&self) -> bool {
        !self.flags.contains(MessageFlags::MORE_TO_COME)
    }

    #[must_use]
    pub(crate) const fn command(&self) -> &'a RawDocument {
        self.command
    }

    #[must_use]
    pub(crate) const fn extra(&self) -> Option<&MessageSection<'a>> {
        self.extra.as_ref()
    }

    #[must_use]
    pub(crate) fn extra_bytes(&self) -> Option<&'a [u8]> {
        self.extra.as_ref().map(MessageSection::as_bytes)
    }

    #[must_use]
    pub(crate) const fn too_many_sections(&self) -> bool {
        self.too_many_sections
    }
}

#[cfg(test)]
mod tests {
    use ::bson::{rawdoc, RawDocumentBuf};

    use super::*;

    fn op_msg_body(flags: MessageFlags, sections: &[Vec<u8>]) -> Vec<u8> {
        raw_op_msg_body(flags.bits(), sections)
    }

    fn raw_op_msg_body(flags: u32, sections: &[Vec<u8>]) -> Vec<u8> {
        let mut bytes = flags.to_le_bytes().to_vec();
        for section in sections {
            bytes.extend_from_slice(section);
        }
        bytes
    }

    fn document_section(document: &RawDocumentBuf) -> Vec<u8> {
        let mut bytes = vec![0];
        bytes.extend_from_slice(document.as_bytes());
        bytes
    }

    fn sequence_section(
        identifier: &str,
        documents: &[&RawDocumentBuf],
        extra_size: i32,
    ) -> Vec<u8> {
        let mut payload = Vec::new();
        payload.extend_from_slice(identifier.as_bytes());
        payload.push(0);
        for document in documents {
            payload.extend_from_slice(document.as_bytes());
        }
        let size = i32::try_from(std::mem::size_of::<i32>() + payload.len())
            .expect("sequence payload fits in i32")
            + extra_size;
        let mut bytes = vec![1];
        bytes.extend_from_slice(&size.to_le_bytes());
        bytes.extend_from_slice(&payload);
        bytes
    }

    #[test]
    fn checksum_present_reads_trailing_checksum() {
        let command = rawdoc! { "find": "users", "$db": "db" };
        let mut body = op_msg_body(
            MessageFlags::CHECKSUM_PRESENT,
            &[document_section(&command)],
        );
        body.extend_from_slice(&0x1234_5678_u32.to_le_bytes());

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect("message with checksum should parse");
    }

    #[test]
    fn checksum_present_rejects_missing_checksum() {
        let command = rawdoc! { "find": "users", "$db": "db" };
        let body = op_msg_body(
            MessageFlags::CHECKSUM_PRESENT,
            &[document_section(&command)],
        );

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect_err("checksumPresent without checksum should fail");
    }

    #[test]
    fn checksum_present_rejects_truncated_checksum() {
        let command = rawdoc! { "find": "users", "$db": "db" };
        let mut body = op_msg_body(
            MessageFlags::CHECKSUM_PRESENT,
            &[document_section(&command)],
        );
        body.extend_from_slice(&[1, 2]);

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect_err("truncated checksum should fail");
    }

    #[test]
    fn checksum_present_rejects_sequence_that_consumes_checksum() {
        let command = rawdoc! { "insert": "users", "$db": "db" };
        let document = rawdoc! { "_id": 1_i32 };
        let mut body = op_msg_body(
            MessageFlags::CHECKSUM_PRESENT,
            &[
                document_section(&command),
                sequence_section("documents", &[&document], 4),
            ],
        );
        body.extend_from_slice(&0x1234_5678_u32.to_le_bytes());

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect_err("document sequence cannot include checksum bytes");
    }

    #[test]
    fn rejects_unknown_required_flag_bits() {
        let command = rawdoc! { "find": "users", "$db": "db" };
        let unknown_required_flag = 0x0000_0004_u32;
        let body = raw_op_msg_body(unknown_required_flag, &[document_section(&command)]);

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect_err("unknown required OP_MSG flags must be rejected");
    }

    #[test]
    fn ignores_unknown_optional_flag_bits() {
        let command = rawdoc! { "find": "users", "$db": "db" };
        let unknown_optional_flag = 0x0002_0000_u32;
        let body = raw_op_msg_body(unknown_optional_flag, &[document_section(&command)]);

        Message::read_from_op_msg(Cursor::new(body.as_slice()), 0)
            .expect("unknown optional OP_MSG flags should be ignored");
    }
}

/// Represents a section as defined by the `OP_MSG` definition in the driver.
#[derive(Debug)]
pub(crate) enum MessageSection<'a> {
    Document(&'a RawDocument),
    Sequence {
        _size: i32,
        identifier: &'a str,
        documents: &'a [u8],
    },
}

impl<'a> MessageSection<'a> {
    /// Reads bytes from `reader` and deserializes them into a `MessageSection`.
    ///
    /// # Errors
    /// Returns error if the operation fails.
    #[expect(
        clippy::cast_possible_truncation,
        reason = "protocol sizes fit in i32/usize"
    )]
    fn read<'b>(reader: &mut Cursor<&'b [u8]>) -> Result<MessageSection<'b>, DocumentDBError> {
        let payload_type = reader.read_u8_sync()?;

        if payload_type == 0 {
            let (doc, _) = raw_document::read_document_bytes(reader)?;

            return Ok(MessageSection::Document(doc));
        }
        if payload_type != 1 {
            return Err(parse_error::unsupported_op_msg_section(payload_type));
        }

        let remaining = reader
            .get_ref()
            .get(usize::try_from(reader.position()).unwrap_or(usize::MAX)..)
            .unwrap_or_default();
        let Some(size_bytes) = remaining.first_chunk::<4>() else {
            return Err(parse_error::document_sequence_size_truncated(
                remaining.len(),
            ));
        };
        reader.set_position(reader.position() + 4);
        let size = usize::try_from(i32::from_le_bytes(*size_bytes))
            .map_err(parse_error::document_sequence_size_negative)?;

        if size < std::mem::size_of::<i32>() {
            return Err(parse_error::document_sequence_size_too_small(size));
        }

        let payload_len = size - std::mem::size_of::<i32>();
        let payload_start = usize::try_from(reader.position())
            .map_err(parse_error::document_sequence_offset_invalid)?;

        let end = payload_start
            .checked_add(payload_len)
            .ok_or_else(parse_error::document_sequence_size_overflows)?;

        if reader.get_ref().len() < end {
            return Err(parse_error::document_sequence_extends_beyond(
                end,
                reader.get_ref().len(),
            ));
        }

        let identifier_start = usize::try_from(reader.position())
            .map_err(parse_error::document_sequence_offset_invalid)?;

        if identifier_start > end {
            return Err(parse_error::document_sequence_identifier_starts_beyond(
                identifier_start,
                end,
            ));
        }
        let identifier_bytes = &reader.get_ref()[identifier_start..end];
        let id_size = identifier_bytes
            .iter()
            .position(|&byte| byte == 0)
            .ok_or_else(parse_error::document_sequence_identifier_unterminated)?;
        let identifier = std::str::from_utf8(&identifier_bytes[..id_size])
            .map_err(parse_error::document_sequence_identifier_not_utf8)?;
        reader.set_position(reader.position() + id_size as u64 + 1);

        let pos = reader.position() as usize;
        if pos > end {
            return Err(parse_error::document_sequence_identifier_extends_beyond(
                pos, end,
            ));
        }

        let documents = &reader.get_ref()[pos..end];
        reader.set_position(
            u64::try_from(end).map_err(parse_error::document_sequence_end_offset_invalid)?,
        );

        Ok(MessageSection::Sequence {
            _size: i32::try_from(size).map_err(parse_error::document_sequence_size_too_large)?,
            identifier,
            documents,
        })
    }

    pub(crate) fn as_bytes(&self) -> &'a [u8] {
        match self {
            Self::Document(document) => document.as_bytes(),
            Self::Sequence { documents, .. } => documents,
        }
    }

    pub(crate) const fn sequence_identifier(&self) -> Option<&'a str> {
        match self {
            Self::Document(_) => None,
            Self::Sequence { identifier, .. } => Some(identifier),
        }
    }
}

fn validate_required_flag_bits(raw_flags: u32) -> Result<(), DocumentDBError> {
    const REQUIRED_FLAG_MASK: u32 = 0x0000_FFFF;
    const KNOWN_REQUIRED_FLAGS: u32 =
        MessageFlags::CHECKSUM_PRESENT.bits() | MessageFlags::MORE_TO_COME.bits();

    let unknown_required_flags = raw_flags & REQUIRED_FLAG_MASK & !KNOWN_REQUIRED_FLAGS;
    if unknown_required_flags != 0 {
        return Err(DocumentDBError::bad_value(format!(
            "OP_MSG contains unknown required flag bits: 0x{unknown_required_flags:04X}"
        )));
    }

    Ok(())
}

bitflags! {
    /// Represents the bitwise flags for an `OP_MSG` as defined in the c driver.
    pub(crate) struct MessageFlags: u32 {
        const NONE             = 0b_0000_0000_0000_0000_0000_0000_0000_0000;
        const CHECKSUM_PRESENT = 0b_0000_0000_0000_0000_0000_0000_0000_0001;
        const MORE_TO_COME     = 0b_0000_0000_0000_0000_0000_0000_0000_0010;
        const EXHAUST_ALLOWED  = 0b_0000_0000_0000_0001_0000_0000_0000_0000;
    }
}
