/*-------------------------------------------------------------------------
 * Copyright (c) Michael Riexinger, Claranet GmbH.
 * Licensed under the MIT License.
 *
 * documentdb_tests/tests/write_replay_tests.rs
 *
 * A write whose commit landed but whose reply was lost must not be applied
 * a second time by the gateway (issue #767).
 *
 * The lost reply is made deterministic as in the issue: with
 * `synchronous_standby_names` naming a standby that does not exist, COMMIT
 * waits in SyncRep after the local commit; the waiting backend is then
 * terminated, so the gateway sees the session end after the write committed.
 *
 * The setting is server-wide: the tests of this file run one at a time, every
 * test starts from the setting reset, and the setting is reset again whatever
 * happens in between.
 *
 *-------------------------------------------------------------------------
 */

#![expect(
    clippy::expect_used,
    reason = "failed fixture setup or execution fails the test"
)]

use std::{fmt::Debug, future::Future, panic::AssertUnwindSafe, time::Duration};

use bson::{doc, Document};
use documentdb_tests::test_setup::{initialize, postgres};
use futures::FutureExt;
use mongodb::{
    error::{Error, ErrorKind, WriteFailure},
    Collection, Database,
};
use tokio::sync::{Mutex, MutexGuard};

const ABSENT_STANDBY: &str = "documentdb_test_absent_standby";
/// The code the gateway answers for a request whose outcome it cannot know.
const INTERNAL_ERROR: i32 = 1;

/// Serializes the tests of this file: holding commits affects every session.
static SERIAL: Mutex<()> = Mutex::const_new(());

async fn system_execute(statement: &str) {
    postgres::get_pool_manager()
        .authentication_connection()
        .await
        .expect("system connection")
        .batch_execute(statement)
        .await
        .expect("system statement");
}

/// Makes every commit wait for a standby that never confirms.
async fn hold_commits() {
    system_execute(&format!(
        "ALTER SYSTEM SET synchronous_standby_names = '{ABSENT_STANDBY}'"
    ))
    .await;
    system_execute("SELECT pg_reload_conf()").await;
}

async fn release_commits() {
    system_execute("ALTER SYSTEM RESET synchronous_standby_names").await;
    system_execute("SELECT pg_reload_conf()").await;
}

/// Takes this file's lock and starts from commits that are not held (a test
/// that failed before may have left them held).
async fn serial() -> MutexGuard<'static, ()> {
    let guard = SERIAL.lock().await;
    release_commits().await;
    guard
}

/// Terminates the backend whose commit waits in `SyncRep` for one of the
/// gateway's write calls: its write is committed locally, but the gateway
/// never receives the reply.
async fn terminate_the_waiting_backend() {
    let connection = postgres::get_pool_manager()
        .authentication_connection()
        .await
        .expect("system connection");
    for _ in 0..200 {
        let rows = connection
            .query(
                "SELECT pg_terminate_backend(pid) FROM pg_stat_activity \
                 WHERE wait_event = 'SyncRep' AND pid <> pg_backend_pid() \
                 AND query LIKE '%documentdb_api.%'",
                &[],
                &[],
            )
            .await
            .expect("terminate");
        if !rows.is_empty() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
    panic!("no write of the gateway waited in SyncRep");
}

/// Runs `write` while commits are held, loses its reply, and returns its
/// result once the gateway gave up or replayed it. Commits are released
/// again even when this fails.
async fn with_lost_reply<T, F>(write: F) -> Result<T, Error>
where
    F: Future<Output = Result<T, Error>> + Send + 'static,
    T: Send + 'static,
{
    if let Err(panic) = AssertUnwindSafe(hold_commits()).catch_unwind().await {
        release_commits().await;
        std::panic::resume_unwind(panic);
    }
    let pending = tokio::spawn(write);
    let terminated = AssertUnwindSafe(terminate_the_waiting_backend())
        .catch_unwind()
        .await;
    // Released before any replay could commit: without the fix, the replay
    // commits normally and the write is applied twice.
    release_commits().await;
    if let Err(panic) = terminated {
        std::panic::resume_unwind(panic);
    }
    pending.await.expect("write task")
}

/// The server's error code of a failed call, from a command or a write error.
fn error_code<T: Debug>(result: &Result<T, Error>) -> Option<i32> {
    let Err(error) = result else {
        return None;
    };
    match error.kind.as_ref() {
        ErrorKind::Command(command) => Some(command.code),
        ErrorKind::Write(WriteFailure::WriteError(write)) => Some(write.code),
        _ => None,
    }
}

async fn counter(db_name: &str) -> (Database, Collection<Document>) {
    let db = initialize::initialize_with_db(db_name)
        .await
        .expect("database");
    let coll = db.collection::<Document>("counter");
    coll.insert_one(doc! {"_id": 1, "n": 0})
        .await
        .expect("seed");
    (db, coll)
}

async fn stored_n(coll: &Collection<Document>) -> i32 {
    coll.find_one(doc! {"_id": 1})
        .await
        .expect("find")
        .expect("document")
        .get_i32("n")
        .expect("n")
}

#[tokio::test]
async fn an_inc_whose_reply_was_lost_is_applied_once() {
    let _serial = serial().await;
    let (_db, coll) = counter("write_replay_inc").await;
    let write_coll = coll.clone();

    let result = with_lost_reply(async move {
        write_coll
            .update_one(doc! {"_id": 1}, doc! {"$inc": {"n": 1}})
            .await
    })
    .await;

    assert_eq!(
        stored_n(&coll).await,
        1,
        "applied more than once: {result:?}"
    );
    assert_eq!(error_code(&result), Some(INTERNAL_ERROR), "{result:?}");
}

#[tokio::test]
async fn a_find_and_modify_whose_reply_was_lost_is_applied_once() {
    let _serial = serial().await;
    let (_db, coll) = counter("write_replay_find_and_modify").await;
    let write_coll = coll.clone();

    let result = with_lost_reply(async move {
        write_coll
            .find_one_and_update(doc! {"_id": 1}, doc! {"$inc": {"n": 1}})
            .await
    })
    .await;

    assert_eq!(
        stored_n(&coll).await,
        1,
        "applied more than once: {result:?}"
    );
    assert_eq!(error_code(&result), Some(INTERNAL_ERROR), "{result:?}");
}

#[tokio::test]
async fn an_insert_without_id_whose_reply_was_lost_is_stored_once() {
    let _serial = serial().await;
    let db = initialize::initialize_with_db("write_replay_insert")
        .await
        .expect("database");
    let write_db = db.clone();

    // A raw command: the driver adds no _id, so a replay would store a
    // second document under a new _id instead of failing on a duplicate key.
    let result = with_lost_reply(async move {
        write_db
            .run_command(doc! {"insert": "docs", "documents": [{"k": 1}]})
            .await
    })
    .await;

    let stored = db
        .collection::<Document>("docs")
        .count_documents(doc! {"k": 1})
        .await
        .expect("count");
    assert_eq!(stored, 1, "stored more than once: {result:?}");
    assert_eq!(error_code(&result), Some(INTERNAL_ERROR), "{result:?}");
}

#[tokio::test]
async fn a_delete_one_whose_reply_was_lost_deletes_one_document() {
    let _serial = serial().await;
    let db = initialize::initialize_with_db("write_replay_delete")
        .await
        .expect("database");
    let coll = db.collection::<Document>("docs");
    coll.insert_many([doc! {"_id": 1, "k": 1}, doc! {"_id": 2, "k": 1}])
        .await
        .expect("seed");
    let write_coll = coll.clone();

    let result = with_lost_reply(async move { write_coll.delete_one(doc! {"k": 1}).await }).await;

    let left = coll.count_documents(doc! {"k": 1}).await.expect("count");
    assert_eq!(left, 1, "deleted more than one document: {result:?}");
    assert_eq!(error_code(&result), Some(INTERNAL_ERROR), "{result:?}");
}
