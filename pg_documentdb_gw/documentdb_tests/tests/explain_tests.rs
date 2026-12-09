// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

use documentdb_tests::{commands::explain, test_setup::initialize};
use mongodb::error::Error;

#[tokio::test]
async fn explain() -> Result<(), Error> {
    let db = initialize::initialize_with_db("explain").await?;

    explain::validate_explain(&db).await
}
