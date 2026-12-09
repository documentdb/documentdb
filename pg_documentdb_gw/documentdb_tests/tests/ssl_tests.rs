// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

use documentdb_tests::{commands::constant, test_setup::initialize};
use mongodb::error::Error;

#[tokio::test]
async fn ssl_connection() -> Result<(), Error> {
    let client = initialize::initialize().await?;

    constant::validate_connectivity(&client).await
}
