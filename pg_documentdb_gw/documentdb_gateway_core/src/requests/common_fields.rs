// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

use std::str::FromStr;

use bson::RawDocument;

use crate::{
    error::{DocumentDBError, ErrorCode, Result},
    protocol::bson_scanner::{self, RawField},
    requests::{
        info::{RequestInfo, RequestInfoBuilder},
        read_concern::{self, ReadConcern},
        read_preference::ReadPreference,
        request_type::RequestType,
        write_concern,
    },
};

/// Returns the BSON field names that hold the collection name for a given request type.
#[cfg(test)]
const fn collection_fields_for(request_type: RequestType) -> &'static [&'static str] {
    match request_type {
        RequestType::Aggregate => &["aggregate"],
        RequestType::CollMod => &["collMod"],
        RequestType::CollStats => &["collStats"],
        RequestType::Compact => &["compact"],
        RequestType::Count => &["count"],
        RequestType::Create => &["create"],
        RequestType::CreateIndex => &["createIndex"],
        RequestType::CreateIndexes => &["createIndexes"],
        RequestType::CreateSearchIndexes => &["createSearchIndexes"],
        RequestType::Delete => &["delete"],
        RequestType::Distinct => &["distinct"],
        RequestType::Drop => &["drop"],
        RequestType::DropIndexes => &[
            "dropIndexes",
            "dropindexes",
            "deleteIndexes",
            "deleteindexes",
        ],
        RequestType::Find => &["find"],
        RequestType::FindAndModify => &["findAndModify"],
        RequestType::GetMore => &["collection"],
        RequestType::Insert => &["insert"],
        RequestType::ListIndexes => &["listIndexes", "listindexes"],
        RequestType::ReIndex => &["reIndex", "reindex"],
        RequestType::RenameCollection => &["renameCollection"],
        RequestType::ReshardCollection => &["reshardCollection", "reshardcollection"],
        RequestType::ShardCollection => &["shardCollection", "shardcollection"],
        RequestType::UnshardCollection => &["unshardCollection", "unshardcollection"],
        RequestType::Update => &["update"],
        _ => &[],
    }
}

/// Byte-level equivalent of [`collection_fields_for`] used on the request hot path.
#[inline]
fn collection_field_matches(request_type: RequestType, field_name: &[u8]) -> bool {
    match request_type {
        RequestType::Aggregate => field_name == b"aggregate",
        RequestType::CollMod => field_name == b"collMod",
        RequestType::CollStats => field_name == b"collStats",
        RequestType::Compact => field_name == b"compact",
        RequestType::Count => field_name == b"count",
        RequestType::Create => field_name == b"create",
        RequestType::CreateIndex => field_name == b"createIndex",
        RequestType::CreateIndexes => field_name == b"createIndexes",
        RequestType::CreateSearchIndexes => field_name == b"createSearchIndexes",
        RequestType::Delete => field_name == b"delete",
        RequestType::Distinct => field_name == b"distinct",
        RequestType::Drop => field_name == b"drop",
        RequestType::DropIndexes => matches!(
            field_name,
            b"dropIndexes" | b"dropindexes" | b"deleteIndexes" | b"deleteindexes"
        ),
        RequestType::Find => field_name == b"find",
        RequestType::FindAndModify => field_name == b"findAndModify",
        RequestType::GetMore => field_name == b"collection",
        RequestType::Insert => field_name == b"insert",
        RequestType::ListIndexes => matches!(field_name, b"listIndexes" | b"listindexes"),
        RequestType::ReIndex => matches!(field_name, b"reIndex" | b"reindex"),
        RequestType::RenameCollection => field_name == b"renameCollection",
        RequestType::ReshardCollection => {
            matches!(field_name, b"reshardCollection" | b"reshardcollection")
        }
        RequestType::ShardCollection => {
            matches!(field_name, b"shardCollection" | b"shardcollection")
        }
        RequestType::UnshardCollection => {
            matches!(field_name, b"unshardCollection" | b"unshardcollection")
        }
        RequestType::Update => field_name == b"update",
        _ => false,
    }
}

#[inline]
fn field_name_str<'a>(field: &RawField<'a>) -> Result<&'a str> {
    field
        .name_str()
        .ok_or_else(|| DocumentDBError::bad_value("BSON field name is not valid UTF-8".to_owned()))
}

/// Legacy permissive mapping of a readConcern `level` string, used when readConcern
/// validation is disabled. The match is case-insensitive and an unknown or empty value
/// leaves the read concern unspecified, restoring the behavior that preceded strict
/// readConcern validation.
fn read_concern_from_level_legacy(level: &str) -> ReadConcern {
    match level.to_lowercase().as_str() {
        "local" => ReadConcern::Local,
        "available" => ReadConcern::Available,
        "majority" => ReadConcern::Majority,
        "linearizable" => ReadConcern::Linearizable,
        "snapshot" => ReadConcern::Snapshot,
        _ => ReadConcern::Unspecified,
    }
}

/// Extracts common metadata from a command document.
///
/// # Errors
///
/// Returns an error if a recognized common field has an invalid BSON type.
pub fn extract_info_from_document(
    document: &RawDocument,
    request_type: RequestType,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<RequestInfo<'_>> {
    let mut extractor = CommonFieldExtractor::new(
        request_type,
        read_concern_validation,
        write_concern_validation,
    );
    bson_scanner::scan_document(document.as_bytes(), |field| extractor.extract_field(&field))?;
    extractor.finish()
}

/// Extracts the command type and common metadata from a command document in one scan.
///
/// # Errors
///
/// Returns an error if the document is empty, has an unrecognized command, or recognized common
/// metadata has an invalid BSON type.
pub fn extract_request_type_and_info_from_document(
    document: &RawDocument,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<(RequestType, RequestInfo<'_>)> {
    let mut extractor = None;

    bson_scanner::scan_document(document.as_bytes(), |field| {
        let extractor = if let Some(extractor) = extractor.as_mut() {
            extractor
        } else {
            let parsed_type = RequestType::from_str(field_name_str(&field)?)?;
            extractor.insert(CommonFieldExtractor::new(
                parsed_type,
                read_concern_validation,
                write_concern_validation,
            ))
        };

        extractor.extract_field(&field)
    })?;

    let extractor =
        extractor.ok_or_else(|| DocumentDBError::bad_value("Empty BSON document".to_owned()))?;
    let request_type = extractor.request_type;

    Ok((request_type, extractor.finish()?))
}

/// Dispatches recognized top-level fields on their raw name bytes while scanning a command.
#[derive(Debug)]
struct CommonFieldExtractor<'a> {
    request_type: RequestType,
    read_concern_validation: bool,
    write_concern_validation: bool,
    request_info: RequestInfoBuilder<'a>,
}

impl<'a> CommonFieldExtractor<'a> {
    fn new(
        request_type: RequestType,
        read_concern_validation: bool,
        write_concern_validation: bool,
    ) -> Self {
        Self {
            request_type,
            read_concern_validation,
            write_concern_validation,
            request_info: RequestInfo::builder(),
        }
    }

    fn finish(self) -> Result<RequestInfo<'a>> {
        self.request_info.build()
    }

    #[inline]
    fn extract_field(&mut self, field: &RawField<'a>) -> Result<()> {
        match field.name() {
            b"$db" => self.extract_database(field)?,
            b"maxTimeMS" => self.extract_max_time_ms(field)?,
            b"lsid" => self.extract_lsid(field)?,
            b"txnNumber" => self.extract_transaction_number(field)?,
            b"autocommit" => self.extract_auto_commit(field)?,
            b"startTransaction" => self.extract_start_transaction(field)?,
            b"readConcern" => {
                let read_concern =
                    extract_read_concern(field, self.read_concern_validation, self.request_type)?;
                self.request_info.read_concern(read_concern);
            }
            b"writeConcern" => {
                if self.write_concern_validation {
                    write_concern::validate(field)?;
                }
            }
            b"$readPreference" => {
                self.request_info
                    .read_preference(ReadPreference::parse(field.as_embedded_document_bytes())?);
            }
            b"comment" => {
                if let Some(comment) = field.as_str() {
                    self.request_info.comment(comment);
                }
            }
            b"explain" => {
                self.request_info.explain(field.as_bool().unwrap_or(false));
            }
            name if collection_field_matches(self.request_type, name) => {
                self.extract_collection(field)?;
            }
            _ => {
                // Unknown fields are not common metadata, but their names must still be UTF-8.
                field_name_str(field)?;
            }
        }
        Ok(())
    }

    #[inline]
    fn extract_database(&mut self, field: &RawField<'a>) -> Result<()> {
        let db = field.as_str().ok_or_else(|| {
            DocumentDBError::bad_value(format!(
                "Expected $db to be a string but got element type 0x{:02X}",
                field.element_type()
            ))
        })?;

        self.request_info.db(db);
        Ok(())
    }

    #[inline]
    fn extract_max_time_ms(&mut self, field: &RawField<'_>) -> Result<()> {
        let max_time_ms = field.to_i64().ok_or_else(|| {
            DocumentDBError::documentdb_error(
                ErrorCode::TypeMismatch,
                "maxTimeMS must be a numeric type".to_owned(),
            )
        })?;

        self.request_info.max_time_ms(max_time_ms);
        Ok(())
    }

    #[inline]
    fn extract_lsid(&mut self, field: &RawField<'a>) -> Result<()> {
        let doc_bytes = field.as_embedded_document_bytes().ok_or_else(|| {
            DocumentDBError::bad_value(format!(
                "Expected lsid to be a document but got element type 0x{:02X}",
                field.element_type()
            ))
        })?;

        let mut seen_id = false;
        bson_scanner::scan_document(doc_bytes, |inner_field| {
            if inner_field.name() == b"id" {
                if seen_id {
                    return Ok(());
                }
                seen_id = true;

                let Some((_subtype, data)) = inner_field.as_binary_data() else {
                    return Err(DocumentDBError::bad_value(format!(
                        "Expected lsid.id to be binary but got element type 0x{:02X}",
                        inner_field.element_type()
                    )));
                };

                self.request_info.lsid(data.into());
            }
            Ok(())
        })?;

        if !seen_id {
            return Err(DocumentDBError::bad_value(
                "lsid document missing 'id' binary field".to_owned(),
            ));
        }

        Ok(())
    }

    #[inline]
    fn extract_transaction_number(&mut self, field: &RawField<'_>) -> Result<()> {
        let txn_number = field.as_i64().ok_or_else(|| {
            DocumentDBError::bad_value(format!(
                "Expected txnNumber to be an i64 but got element type 0x{:02X}",
                field.element_type()
            ))
        })?;

        self.request_info.transaction_number(txn_number);
        Ok(())
    }

    #[inline]
    fn extract_auto_commit(&mut self, field: &RawField<'_>) -> Result<()> {
        let auto_commit = field.as_bool().ok_or_else(|| {
            DocumentDBError::bad_value(format!(
                "Expected autocommit to be a bool but got element type 0x{:02X}",
                field.element_type()
            ))
        })?;

        self.request_info.auto_commit(auto_commit);
        Ok(())
    }

    #[inline]
    fn extract_start_transaction(&mut self, field: &RawField<'_>) -> Result<()> {
        let start_transaction = field.as_bool().ok_or_else(|| {
            DocumentDBError::bad_value(format!(
                "Expected startTransaction to be a bool but got element type 0x{:02X}",
                field.element_type()
            ))
        })?;

        self.request_info.start_transaction(start_transaction);
        Ok(())
    }

    #[inline]
    fn extract_collection(&mut self, field: &RawField<'a>) -> Result<()> {
        let collection = if self.request_type == RequestType::Aggregate {
            Some(if field.is_numeric() {
                ""
            } else {
                field.as_str().ok_or_else(|| {
                    DocumentDBError::bad_value(format!(
                        "Failed to parse aggregate key; expected string or numeric but got element type 0x{:02X}",
                        field.element_type()
                    ))
                })?
            })
        } else {
            field.as_str()
        };

        self.request_info.collection(collection);
        Ok(())
    }
}

fn extract_read_concern(
    field: &RawField<'_>,
    read_concern_validation: bool,
    request_type: RequestType,
) -> Result<ReadConcern> {
    // A null readConcern is accepted and treated as unspecified (default).
    const BSON_NULL: u8 = 0x0A;
    if field.element_type() == BSON_NULL {
        return Ok(ReadConcern::Unspecified);
    }

    let doc_bytes = field.as_embedded_document_bytes().ok_or_else(|| {
        // Preserve the legacy error code when validation is disabled.
        let error_code = if read_concern_validation {
            ErrorCode::TypeMismatch
        } else {
            ErrorCode::BadValue
        };
        DocumentDBError::documentdb_error(
            error_code,
            format!(
                "Expected readConcern to be a document but got element type 0x{:02X}",
                field.element_type()
            ),
        )
    })?;

    if read_concern_validation {
        let allow_after_cluster_time = !matches!(
            request_type,
            RequestType::KillCursors
                | RequestType::KillSessions
                | RequestType::KillAllSessions
                | RequestType::RenameCollection
        );
        return read_concern::validate_and_extract_level(doc_bytes, allow_after_cluster_time);
    }

    // Legacy permissive parse, used when readConcern validation is disabled.
    let mut level_str = "";
    bson_scanner::scan_document(doc_bytes, |inner_field| {
        if inner_field.name() == b"level" {
            level_str = inner_field.as_str().unwrap_or("");
        }
        Ok(())
    })?;

    Ok(read_concern_from_level_legacy(level_str))
}

#[cfg(test)]
mod tests {
    use bson::{doc, rawdoc, spec::BinarySubtype, Binary, RawDocumentBuf};
    use tokio_postgres::IsolationLevel;

    use super::*;
    use crate::{
        requests::{info::StrictRequestInfo, Request},
        testing::{
            create_user_for_redaction, explain_find_wrapper, find_with_common_metadata,
            find_with_read_preference, get_more_with_collection,
        },
    };

    #[test]
    fn null_read_concern_is_unspecified_with_validation_on_or_off() {
        let command = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "readConcern": null,
        };
        let malformed = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "readConcern": 42_i32,
        };

        for enabled in [true, false] {
            let (_, info) = extract_request_type_and_info_from_document(&command, enabled, true)
                .expect("null readConcern should be treated as omitted");
            let info = StrictRequestInfo::try_from_info(info).expect("request metadata");
            assert_eq!(info.read_concern(), &ReadConcern::Unspecified);
            let error = extract_request_type_and_info_from_document(&malformed, enabled, true)
                .expect_err("non-document readConcern should still fail");
            assert_eq!(
                error.error_code(),
                if enabled {
                    ErrorCode::TypeMismatch
                } else {
                    ErrorCode::BadValue
                }
            );
        }
    }

    #[test]
    fn extract_common_ignores_unknown_fields_without_callback() {
        let request = Request::RawBuf(
            RequestType::Ping,
            rawdoc! {
                "ping": 1_i32,
                "$db": "admin",
                "ignored": "value",
            },
        );

        let info = request
            .extract_common(true, true)
            .expect("common fields should extract from document with ignored fields");

        assert_eq!(info.db().expect("$db should be present"), "admin");
    }

    #[test]
    fn extract_common_rejects_non_binary_lsid_id() {
        let request = Request::RawBuf(
            RequestType::Find,
            rawdoc! {
                "find": "orders",
                "$db": "testdb",
                "lsid": { "id": "not-binary" },
            },
        );

        request
            .extract_common(true, true)
            .expect_err("non-binary lsid.id should be rejected");
    }

    #[test]
    fn extract_common_rejects_duplicate_lsid_when_first_id_has_wrong_type() {
        let request = Request::RawBuf(
            RequestType::Find,
            rawdoc! {
                "find": "orders",
                "$db": "testdb",
                "lsid": {
                    "id": "not-binary",
                    "id": bson::Binary {
                        subtype: bson::spec::BinarySubtype::Uuid,
                        bytes: vec![1; 16],
                    },
                },
            },
        );

        request
            .extract_common(true, true)
            .expect_err("first lsid.id field controls type validation");
    }

    #[test]
    fn extract_common_rejects_transaction_number_without_session_id() {
        let request = Request::RawBuf(
            RequestType::Find,
            rawdoc! {
                "find": "orders",
                "$db": "testdb",
                "txnNumber": 1_i64,
                "autocommit": false,
            },
        );

        let error = request
            .extract_common(true, true)
            .expect_err("txnNumber without lsid should be rejected");

        assert_eq!(error.error_code(), ErrorCode::InvalidOptions);
        assert_eq!(
            error.error_message_user(),
            "Transaction number requires a session ID to also be specified."
        );
    }

    fn build_raw(doc: &bson::Document) -> RawDocumentBuf {
        RawDocumentBuf::from_document(doc)
            .expect("test document should serialize to RawDocumentBuf")
    }

    fn string_element(field_name: &[u8], value: &str) -> Vec<u8> {
        let string_len = value.len() + 1;
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + 4 + string_len);
        element.push(0x02);
        element.extend_from_slice(field_name);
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
    fn get_more_extracts_collection_name() {
        let doc = doc! {
            "getMore": 12345_i64,
            "collection": "myCollection",
            "$db": "testdb"
        };
        let request = Request::RawBuf(RequestType::GetMore, build_raw(&doc));
        let info = request
            .extract_common(true, true)
            .expect("extract_common should succeed");

        assert_eq!(
            info.collection().expect("collection should be present"),
            "myCollection"
        );
        assert_eq!(info.db().expect("db should be present"), "testdb");
    }

    #[test]
    fn get_more_without_collection_field_returns_error() {
        let doc = doc! {
            "getMore": 12345_i64,
            "$db": "testdb"
        };
        let request = Request::RawBuf(RequestType::GetMore, build_raw(&doc));
        let info = request
            .extract_common(true, true)
            .expect("extract_common should succeed");

        assert!(
            info.collection().is_err(),
            "collection should not be present when 'collection' field is missing"
        );
    }

    #[test]
    fn find_extracts_collection_from_command_key() {
        let doc = doc! {
            "find": "orders",
            "filter": {},
            "$db": "testdb"
        };
        let request = Request::RawBuf(RequestType::Find, build_raw(&doc));
        let info = request
            .extract_common(true, true)
            .expect("extract_common should succeed");

        assert_eq!(
            info.collection().expect("collection should be present"),
            "orders"
        );
    }

    #[test]
    fn lowercase_command_keys_identify_the_collection() {
        for command_name in [
            "listindexes",
            "dropindexes",
            "deleteIndexes",
            "deleteindexes",
            "shardcollection",
            "reshardcollection",
            "unshardcollection",
        ] {
            let mut doc = RawDocumentBuf::new();
            doc.append(command_name, "orders");
            doc.append("$db", "testdb");

            let (_, info) = extract_request_type_and_info_from_document(&doc, true, true)
                .expect("request metadata should parse");

            assert_eq!(info.collection().unwrap(), "orders", "{command_name}");
        }

        // Only the canonical key names the collection for these commands.
        let doc = rawdoc! { "collstats": "orders", "$db": "testdb" };
        let (_, info) = extract_request_type_and_info_from_document(&doc, true, true)
            .expect("request metadata should parse");
        info.collection()
            .expect_err("collstats does not name the collection");
    }

    #[test]
    fn extract_request_type_and_info_extracts_identity_and_common_fields() {
        let doc = rawdoc! {
            "find": "orders",
            "filter": {},
            "$db": "testdb",
            "maxTimeMS": 500_i32,
        };

        let (request_type, info) = extract_request_type_and_info_from_document(&doc, true, true)
            .expect("request metadata should parse");

        assert_eq!(request_type, RequestType::Find);
        assert_eq!(
            info.collection().expect("collection should be present"),
            "orders"
        );
        assert_eq!(info.db().expect("db should be present"), "testdb");
        assert_eq!(info.max_time_ms, Some(500));
    }

    #[test]
    fn max_time_ms_accepts_double_with_truncation() {
        let doc = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "maxTimeMS": 500.9_f64,
        };

        let (_request_type, info) = extract_request_type_and_info_from_document(&doc, true, true)
            .expect("numeric maxTimeMS should parse");

        assert_eq!(info.max_time_ms, Some(500));
    }

    #[test]
    fn transaction_number_rejects_int32() {
        let doc = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "lsid": { "id": Binary { subtype: BinarySubtype::Uuid, bytes: vec![7_u8; 16] } },
            "txnNumber": 42_i32,
        };

        let error = extract_request_type_and_info_from_document(&doc, true, true)
            .expect_err("txnNumber should require an i64");

        assert_eq!(error.error_code(), ErrorCode::BadValue);
    }

    #[test]
    fn non_bool_explain_does_not_enable_explain_mode() {
        let doc = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "explain": "yes",
        };

        let (_request_type, info) = extract_request_type_and_info_from_document(&doc, true, true)
            .expect("non-bool explain should not reject the request");
        let strict_info = crate::requests::info::StrictRequestInfo::try_from_info(info)
            .expect("test request has database metadata");

        assert!(!strict_info.is_explain());
    }

    #[test]
    fn invalid_read_preference_still_rejects_request() {
        let doc = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "$readPreference": { "hedge": { "enabled": false } },
        };

        let error = extract_request_type_and_info_from_document(&doc, true, true)
            .expect_err("invalid read preference should reject the request");

        assert_eq!(error.error_code(), ErrorCode::FailedToParse);
    }

    #[test]
    fn unknown_non_utf8_top_level_field_still_rejects_request() {
        let doc = raw_document_from_elements(&[
            string_element(b"find", "orders"),
            string_element(b"$db", "testdb"),
            string_element(&[0xFF], "ignored"),
        ]);

        let error = extract_request_type_and_info_from_document(&doc, true, true)
            .expect_err("non-UTF-8 top-level field names should remain invalid");

        assert_eq!(error.error_code(), ErrorCode::BadValue);
    }

    #[test]
    fn corpus_find_common_metadata_matches_expected_fields() {
        let doc = find_with_common_metadata();

        let (request_type, info) =
            extract_request_type_and_info_from_document(doc.as_ref(), true, true).unwrap();

        assert_eq!(request_type, RequestType::Find);
        assert_eq!(info.db().unwrap(), "app");
        assert_eq!(info.collection().unwrap(), "users");
        assert_eq!(info.max_time_ms, Some(5000));
        assert!(info.transaction_info.is_some());
        assert!(info.lsid.is_some());
    }

    #[test]
    fn corpus_read_preference_metadata_parses() {
        let doc = find_with_read_preference();

        let (request_type, info) =
            extract_request_type_and_info_from_document(doc.as_ref(), true, true).unwrap();

        assert_eq!(request_type, RequestType::Find);
        assert_eq!(info.db().unwrap(), "app");
        assert_eq!(info.collection().unwrap(), "users");
    }

    #[test]
    fn corpus_get_more_uses_collection_field() {
        let doc = get_more_with_collection();

        let (request_type, info) =
            extract_request_type_and_info_from_document(doc.as_ref(), true, true).unwrap();

        assert_eq!(request_type, RequestType::GetMore);
        assert_eq!(info.collection().unwrap(), "users");
    }

    #[test]
    fn corpus_explain_wrapper_keeps_strict_database_metadata() {
        let doc = explain_find_wrapper();

        let (request_type, info) =
            extract_request_type_and_info_from_document(doc.as_ref(), true, true).unwrap();

        assert_eq!(request_type, RequestType::Explain);
        assert_eq!(info.db().unwrap(), "app");
    }

    #[test]
    fn corpus_create_user_preserves_identity_for_redaction() {
        let doc = create_user_for_redaction();

        let (request_type, info) =
            extract_request_type_and_info_from_document(doc.as_ref(), true, true).unwrap();

        assert_eq!(request_type, RequestType::CreateUser);
        assert_eq!(info.db().unwrap(), "admin");
    }

    #[test]
    fn extract_request_type_and_info_rejects_empty_document() {
        let doc = rawdoc! {};

        extract_request_type_and_info_from_document(&doc, true, true)
            .expect_err("empty command document should be rejected");
    }

    #[test]
    fn read_concern_null_is_unspecified_but_other_scalars_are_rejected() {
        let null_concern = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "readConcern": null,
        };
        let scalar_concern = rawdoc! {
            "find": "orders",
            "$db": "testdb",
            "readConcern": 1,
        };

        for enabled in [true, false] {
            let (_, info) =
                extract_request_type_and_info_from_document(&null_concern, enabled, true)
                    .expect("null readConcern should parse");
            let info = StrictRequestInfo::try_from_info(info).expect("database should be present");
            assert_eq!(info.read_concern(), &ReadConcern::Unspecified);

            let error = extract_request_type_and_info_from_document(&scalar_concern, enabled, true)
                .expect_err("non-null scalar readConcern should be rejected");
            assert_eq!(
                error.error_code(),
                if enabled {
                    ErrorCode::TypeMismatch
                } else {
                    ErrorCode::BadValue
                }
            );
        }
    }

    #[test]
    fn after_cluster_time_respects_command_support_and_validation_flag() {
        for (request_type, command, supported) in [
            (
                RequestType::KillCursors,
                rawdoc! { "killCursors": "c" },
                false,
            ),
            (
                RequestType::KillSessions,
                rawdoc! { "killSessions": [] },
                false,
            ),
            (
                RequestType::KillAllSessions,
                rawdoc! { "killAllSessions": [] },
                false,
            ),
            (
                RequestType::RenameCollection,
                rawdoc! { "renameCollection": "app.c", "to": "app.d" },
                false,
            ),
            (RequestType::Find, rawdoc! { "find": "c" }, true),
            (RequestType::Aggregate, rawdoc! { "aggregate": "c" }, true),
        ] {
            for duplicate_first in [None, Some(true), Some(false)] {
                let mut document = command.clone();
                document.append("$db", "admin");
                if duplicate_first == Some(true) {
                    document.append("readConcern", rawdoc! {});
                }
                document.append(
                    "readConcern",
                    rawdoc! { "afterClusterTime": bson::Timestamp { time: 1, increment: 1 } },
                );
                if duplicate_first == Some(false) {
                    document.append("readConcern", rawdoc! {});
                }

                for enabled in [true, false] {
                    let scanned =
                        extract_request_type_and_info_from_document(&document, enabled, true)
                            .map(|(_, info)| info);
                    let typed = extract_info_from_document(&document, request_type, enabled, true);
                    for result in [scanned, typed] {
                        if enabled && !supported {
                            assert_eq!(
                                result.expect_err("unsupported timestamp").error_code(),
                                ErrorCode::IllegalOperation,
                                "command={request_type:?}, duplicate={duplicate_first:?}"
                            );
                        } else {
                            result.expect("supported or disabled timestamp validation");
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn duplicate_read_concern_keeps_transaction_isolation_in_sync() {
        for enabled in [false, true] {
            for (first, second, expected_concern, expected_snapshot) in [
                (Some("snapshot"), None, ReadConcern::Unspecified, false),
                (Some("snapshot"), Some("local"), ReadConcern::Local, false),
                (None, Some("snapshot"), ReadConcern::Snapshot, true),
            ] {
                let mut command = rawdoc! {
                    "find": "orders",
                    "$db": "testdb",
                    "lsid": {
                        "id": bson::Binary {
                            subtype: bson::spec::BinarySubtype::Uuid,
                            bytes: vec![1; 16],
                        },
                    },
                    "txnNumber": 1_i64,
                    "autocommit": false,
                    "startTransaction": true,
                };
                for level in [first, second] {
                    if let Some(level) = level {
                        command.append("readConcern", rawdoc! { "level": level });
                    } else {
                        command.append("readConcern", bson::RawBson::Null);
                    }
                }

                let (_, info) =
                    extract_request_type_and_info_from_document(&command, enabled, true)
                        .expect("duplicate readConcern fields should parse");
                let info =
                    StrictRequestInfo::try_from_info(info).expect("database should be present");
                assert_eq!(info.read_concern(), &expected_concern);
                let transaction = info
                    .transaction_info()
                    .expect("transaction metadata should be present");
                assert!(
                    matches!(
                        (transaction.isolation_level.as_ref(), expected_snapshot),
                        (None, false) | (Some(IsolationLevel::RepeatableRead), true)
                    ),
                    "validation={enabled}, fields={first:?}/{second:?}"
                );
            }
        }
    }

    #[test]
    fn byte_collection_field_matching_agrees_with_field_table() {
        for request_type in [
            RequestType::Aggregate,
            RequestType::CollMod,
            RequestType::CollStats,
            RequestType::Compact,
            RequestType::Count,
            RequestType::Create,
            RequestType::CreateIndex,
            RequestType::CreateIndexes,
            RequestType::CreateSearchIndexes,
            RequestType::Delete,
            RequestType::Distinct,
            RequestType::Drop,
            RequestType::DropIndexes,
            RequestType::Find,
            RequestType::FindAndModify,
            RequestType::GetMore,
            RequestType::Insert,
            RequestType::ListIndexes,
            RequestType::ReIndex,
            RequestType::RenameCollection,
            RequestType::ReshardCollection,
            RequestType::ShardCollection,
            RequestType::UnshardCollection,
            RequestType::Update,
            RequestType::Ping,
        ] {
            let fields = collection_fields_for(request_type);
            for field in fields {
                assert!(
                    collection_field_matches(request_type, field.as_bytes()),
                    "{request_type:?} should match {field}"
                );
            }
            for candidate in ["find", "collection", "dropindexes", "listindexes", "ping"] {
                assert_eq!(
                    collection_field_matches(request_type, candidate.as_bytes()),
                    fields.contains(&candidate),
                    "{request_type:?} / {candidate}"
                );
            }
        }
    }

    #[test]
    fn get_more_collection_field_is_mapped() {
        let request = Request::RawBuf(RequestType::GetMore, build_raw(&doc! {}));
        assert_eq!(
            collection_fields_for(request.request_type()),
            &["collection"]
        );
    }
}
