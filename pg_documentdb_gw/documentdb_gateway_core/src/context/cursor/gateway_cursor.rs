// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

use std::sync::Arc;

use bson::RawDocumentBuf;
use tokio::time::{Duration, Instant};

use crate::{
    context::{CursorId, LogicalSessionId, TransactionNumber},
    postgres::conn_mgmt::Connection,
};

#[derive(Debug)]
pub struct Cursor {
    pub continuation: RawDocumentBuf,
    pub cursor_id: CursorId,
}

#[derive(Debug)]
pub struct CursorStoreEntry {
    pub conn: Option<Arc<Connection>>,
    pub cursor: Cursor,
    pub db: String,
    pub collection: String,
    pub timestamp: Instant,
    pub cursor_timeout: Duration,
    pub lsid: Option<LogicalSessionId>,
    pub transaction_number: Option<TransactionNumber>,
}
