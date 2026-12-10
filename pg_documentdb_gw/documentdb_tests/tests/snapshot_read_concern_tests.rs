/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_tests/tests/snapshot_read_concern_tests.rs
 *
 *-------------------------------------------------------------------------
 */

use documentdb_gateway_core::configuration::DocumentDBSetupConfiguration;
use documentdb_tests::{
    commands::transaction,
    test_setup::{clients, config, initialize},
};
use mongodb::error::Error;

#[tokio::test]
async fn snapshot_read_concern_reads_a_stable_snapshot() -> Result<(), Error> {
    let client = initialize::initialize_with_config(DocumentDBSetupConfiguration {
        allow_transaction_snapshot: Some(true),
        ..config::setup_configuration()
    })
    .await?;
    let db = clients::setup_db(&client, "snapshot_read_concern").await?;

    transaction::validate_snapshot_read_concern_reads_a_stable_snapshot(&client, &db).await
}
