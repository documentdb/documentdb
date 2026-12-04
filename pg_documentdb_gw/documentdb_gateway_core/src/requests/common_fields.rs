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
    let mut request_info = RequestInfo::builder();
    let collection_field = collection_fields_for(request_type);

    bson_scanner::scan_document(document.as_bytes(), |field| {
        let key = field.name_str().ok_or_else(|| {
            DocumentDBError::bad_value("BSON field name is not valid UTF-8".to_owned())
        })?;
        extract_common_field(
            &mut request_info,
            key,
            &field,
            collection_field,
            request_type,
            read_concern_validation,
            write_concern_validation,
        )
    })?;

    request_info.build()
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
    let mut request_info = RequestInfo::builder();
    let mut request_type = None;

    bson_scanner::scan_document(document.as_bytes(), |field| {
        let key = field.name_str().ok_or_else(|| {
            DocumentDBError::bad_value("BSON field name is not valid UTF-8".to_owned())
        })?;

        let current_request_type = if let Some(request_type) = request_type {
            request_type
        } else {
            let parsed_type = RequestType::from_str(key)?;
            request_type = Some(parsed_type);
            parsed_type
        };

        extract_common_field(
            &mut request_info,
            key,
            &field,
            collection_fields_for(current_request_type),
            current_request_type,
            read_concern_validation,
            write_concern_validation,
        )
    })?;

    let request_type =
        request_type.ok_or_else(|| DocumentDBError::bad_value("Empty BSON document".to_owned()))?;

    Ok((request_type, request_info.build()?))
}

#[expect(clippy::too_many_lines, reason = "complex field extraction logic")]
fn extract_common_field<'a>(
    request_info: &mut RequestInfoBuilder<'a>,
    key: &'a str,
    field: &RawField<'a>,
    collection_field: &[&str],
    request_type: RequestType,
    read_concern_validation: bool,
    write_concern_validation: bool,
) -> Result<()> {
    match key {
        "$db" => {
            let db = field.as_str().ok_or_else(|| {
                DocumentDBError::bad_value(format!(
                    "Expected $db to be a string but got element type 0x{:02X}",
                    field.element_type()
                ))
            })?;

            request_info.db(db);
        }
        "maxTimeMS" => {
            let max_time_ms = field.to_i64().ok_or_else(|| {
                DocumentDBError::documentdb_error(
                    ErrorCode::TypeMismatch,
                    "maxTimeMS must be a numeric type".to_owned(),
                )
            })?;

            request_info.max_time_ms(max_time_ms);
        }
        "lsid" => {
            // Nested document — use scanner recursively for binary extraction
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

                    request_info.lsid(data.into());
                }
                Ok(())
            })?;

            if !seen_id {
                return Err(DocumentDBError::bad_value(
                    "lsid document missing 'id' binary field".to_owned(),
                ));
            }
        }
        "txnNumber" => {
            let txn_number = field.as_i64().ok_or_else(|| {
                DocumentDBError::bad_value(format!(
                    "Expected txnNumber to be an i64 but got element type 0x{:02X}",
                    field.element_type()
                ))
            })?;

            request_info.transaction_number(txn_number);
        }
        "autocommit" => {
            let auto_commit = field.as_bool().ok_or_else(|| {
                DocumentDBError::bad_value(format!(
                    "Expected autocommit to be a bool but got element type 0x{:02X}",
                    field.element_type()
                ))
            })?;

            request_info.auto_commit(auto_commit);
        }
        "startTransaction" => {
            let start_transaction = field.as_bool().ok_or_else(|| {
                DocumentDBError::bad_value(format!(
                    "Expected startTransaction to be a bool but got element type 0x{:02X}",
                    field.element_type()
                ))
            })?;

            request_info.start_transaction(start_transaction);
        }
        "readConcern" => {
            let read_concern = extract_read_concern(field, read_concern_validation, request_type)?;
            request_info.read_concern(read_concern);
        }
        "writeConcern" => {
            if write_concern_validation {
                write_concern::validate(field)?;
            }
        }
        "$readPreference" => {
            request_info
                .read_preference(ReadPreference::parse(field.as_embedded_document_bytes())?);
        }
        "comment" => {
            if let Some(comment) = field.as_str() {
                request_info.comment(comment);
            }
        }
        "explain" => {
            request_info.explain(field.as_bool().unwrap_or(false));
        }
        key if collection_field.contains(&key) => {
            // Collection field extraction
            let collection = if collection_field[0] == "aggregate" {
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

            request_info.collection(collection);
        }
        _ => {
            // Unknown fields are not part of the common request metadata.
        }
    }
    Ok(())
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
    use bson::{doc, rawdoc, RawDocumentBuf};
    use tokio_postgres::IsolationLevel;

    use super::*;
    use crate::requests::{info::StrictRequestInfo, Request};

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
    fn get_more_collection_field_is_mapped() {
        let request = Request::RawBuf(RequestType::GetMore, build_raw(&doc! {}));
        assert_eq!(
            collection_fields_for(request.request_type()),
            &["collection"]
        );
    }
}
