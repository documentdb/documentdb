// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

use documentdb_tests::{
    commands::constant,
    test_setup::{clients, initialize},
};
use mongodb::error::Error;

#[tokio::test]
async fn is_master() -> Result<(), Error> {
    let _ = initialize::initialize().await?;

    let client = clients::get_client_unauthenticated()?;

    constant::validate_is_master_unauthenticated(&client).await
}
