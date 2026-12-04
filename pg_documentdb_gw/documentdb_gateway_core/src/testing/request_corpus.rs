// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/src/testing/request_corpus.rs
//
// Shared request documents used to compare parser implementations.

use bson::{rawdoc, spec::BinarySubtype, Binary, RawDocumentBuf};

pub fn find_with_common_metadata() -> RawDocumentBuf {
    rawdoc! {
        "find": "users",
        "$db": "app",
        "maxTimeMS": 5000_i32,
        "lsid": { "id": Binary { subtype: BinarySubtype::Uuid, bytes: vec![7_u8; 16] } },
        "txnNumber": 42_i64,
        "autocommit": false,
        "readConcern": { "level": "majority" },
    }
}

pub fn find_with_read_preference() -> RawDocumentBuf {
    rawdoc! {
        "find": "users",
        "$db": "app",
        "$readPreference": { "mode": "primaryPreferred", "hedge": { "enabled": false } },
    }
}

pub fn get_more_with_collection() -> RawDocumentBuf {
    rawdoc! {
        "getMore": 123_i64,
        "collection": "users",
        "$db": "app",
    }
}

pub fn explain_find_wrapper() -> RawDocumentBuf {
    rawdoc! {
        "explain": { "find": "users", "filter": { "active": true } },
        "$db": "app",
    }
}

pub fn create_user_for_redaction() -> RawDocumentBuf {
    rawdoc! {
        "createUser": "alice",
        "$db": "admin",
        "pwd": "secret",
    }
}
