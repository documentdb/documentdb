// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

/*-------------------------------------------------------------------------
 * documentdb_gateway_core/src/context/cursor/cursor_store.rs
 *
 *-------------------------------------------------------------------------
 */

use std::{collections::HashSet, sync::Arc};

use dashmap::DashMap;
use tokio::{task::JoinHandle, time::Duration};

use crate::{
    configuration::DynamicConfiguration,
    context::{
        session::SessionKey, CursorId, CursorKey, CursorRef, CursorStoreEntry, LogicalSessionId,
        SessionResourceMetrics, TransactionNumber,
    },
    security::principal::Principal,
};

/// Cursors keyed by id and owning principal.
///
/// Owner-scoped add, getMore and kill are single map operations. Matching by
/// id across owners, which only an authorized `killCursors` needs, scans the
/// map instead of maintaining a secondary index.
#[derive(Debug)]
pub struct CursorStore {
    cursors: Arc<DashMap<CursorKey, CursorStoreEntry>>,
    metrics: SessionResourceMetrics,
    _reaper: Option<JoinHandle<()>>,
}

impl Default for CursorStore {
    // This must not be used in the current production pass.
    fn default() -> Self {
        Self::new()
    }
}

impl CursorStore {
    // This must not be used in the current production pass.
    #[must_use]
    pub fn new() -> Self {
        Self {
            cursors: Arc::new(DashMap::new()),
            metrics: SessionResourceMetrics::new(false),
            _reaper: None,
        }
    }

    #[must_use]
    pub fn len(&self) -> usize {
        self.cursors.len()
    }

    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.cursors.is_empty()
    }

    pub fn with_reaper(
        config: Arc<dyn DynamicConfiguration>,
        metrics: SessionResourceMetrics,
        use_reaper: bool,
    ) -> Self {
        let cursors: Arc<DashMap<CursorKey, CursorStoreEntry>> = Arc::new(DashMap::new());
        let cursors_clone = Arc::clone(&cursors);
        let reaper_metrics = metrics.clone();
        let reaper = use_reaper.then(|| {
            tokio::spawn(async move {
                let mut cursor_timeout_resolution =
                    Duration::from_secs(config.cursor_resolution_interval());
                let mut interval = tokio::time::interval(cursor_timeout_resolution);
                loop {
                    interval.tick().await;
                    let mut expired_cursors = 0;
                    cursors_clone.retain(|_, v| {
                        let is_expired = v.timestamp.elapsed() >= v.cursor_timeout;
                        if is_expired {
                            expired_cursors += 1;
                        }
                        !is_expired
                    });

                    reaper_metrics.cursors_expired(expired_cursors);

                    let new_timeout_interval =
                        Duration::from_secs(config.cursor_resolution_interval());
                    if new_timeout_interval != cursor_timeout_resolution {
                        cursor_timeout_resolution = new_timeout_interval;
                        interval = tokio::time::interval(cursor_timeout_resolution);
                    }
                }
            })
        });

        Self {
            cursors,
            metrics,
            _reaper: reaper,
        }
    }

    pub fn add_cursor(&self, k: CursorKey, v: CursorStoreEntry) {
        self.cursors.insert(k, v);
    }

    #[must_use]
    pub fn get_cursor(&self, k: &CursorKey) -> Option<CursorStoreEntry> {
        self.cursors.remove(k).map(|(_, v)| v)
    }

    #[must_use]
    pub fn get_cursor_ref(&self, k: &CursorKey) -> Option<CursorRef> {
        self.cursors.get(k).map(|v| {
            let entry = v.value();
            CursorRef::new(
                entry.cursor.cursor_id,
                entry.lsid.clone(),
                entry.transaction_number,
            )
        })
    }

    pub fn invalidate_cursors_by_collection(&self, db: &str, collection: &str) {
        let mut invalidated_cursors = 0;
        self.cursors.retain(|_, v| {
            let should_remove = v.collection == collection && v.db == db;
            if should_remove {
                invalidated_cursors += 1;
            }
            !should_remove
        });

        self.metrics.cursors_invalidated(invalidated_cursors);
    }

    pub fn invalidate_cursors_by_database(&self, db: &str) {
        let mut invalidated_cursors = 0;
        self.cursors.retain(|_, v| {
            let should_remove = v.db == db;
            if should_remove {
                invalidated_cursors += 1;
            }
            !should_remove
        });

        self.metrics.cursors_invalidated(invalidated_cursors);
    }

    /// Removes cursors matching both the session id and its owner.
    ///
    /// Used by caller-scoped `endSessions` and `killSessions`. Privileged
    /// cross-owner termination uses [`Self::invalidate_cursors_by_owner_names`]
    /// or [`Self::invalidate_all_cursors`] after authorization.
    #[must_use]
    pub fn invalidate_cursors_by_session_owner(
        &self,
        lsid: &LogicalSessionId,
        owner: &Principal,
    ) -> Vec<i64> {
        let mut invalidated_cursor_ids = Vec::new();
        self.cursors.retain(|key, v| {
            let should_remove = key.owner() == owner && v.lsid.as_ref() == Some(lsid);
            if should_remove {
                invalidated_cursor_ids.push(key.id().into());
            }
            !should_remove
        });

        self.metrics
            .cursors_invalidated(invalidated_cursor_ids.len());

        invalidated_cursor_ids
    }

    /// Removes every cursor owned by `owner` and returns their ids.
    ///
    /// Matching is by owner identity, so this never invalidates another
    /// principal's cursors. It backs the caller-scoped form of
    /// `killAllSessions`.
    #[must_use]
    pub fn invalidate_cursors_by_owner(&self, owner: &Principal) -> Vec<i64> {
        self.invalidate_cursors_where(|cursor_owner| cursor_owner == owner)
    }

    /// Removes every cursor owned by a principal whose name is in `user_names`
    /// and returns their ids.
    ///
    /// This backs the privileged, user-scoped form of `killAllSessions`.
    #[must_use]
    pub fn invalidate_cursors_by_owner_names(&self, user_names: &HashSet<String>) -> Vec<i64> {
        self.invalidate_cursors_where(|cursor_owner| user_names.contains(cursor_owner.name()))
    }

    /// Removes every cursor, regardless of owner, and returns their ids.
    ///
    /// This backs the privileged, unrestricted form of `killAllSessions`.
    #[must_use]
    pub fn invalidate_all_cursors(&self) -> Vec<i64> {
        self.invalidate_cursors_where(|_| true)
    }

    /// Removes every cursor whose owner satisfies `should_remove_owner` and
    /// returns their ids.
    fn invalidate_cursors_where(
        &self,
        should_remove_owner: impl Fn(&Principal) -> bool,
    ) -> Vec<i64> {
        let mut invalidated_cursor_ids = Vec::new();
        self.cursors.retain(|key, _| {
            let should_remove = should_remove_owner(key.owner());
            if should_remove {
                invalidated_cursor_ids.push(key.id().into());
            }
            !should_remove
        });

        self.metrics
            .cursors_invalidated(invalidated_cursor_ids.len());

        invalidated_cursor_ids
    }

    #[must_use]
    pub fn invalidate_cursors_by_transaction(
        &self,
        session: &SessionKey,
        transaction_number: TransactionNumber,
    ) -> Vec<i64> {
        let mut invalidated_cursor_ids = Vec::new();
        self.cursors.retain(|key, v| {
            let should_remove = key.owner() == session.owner()
                && v.lsid.as_ref() == Some(session.id())
                && v.transaction_number == Some(transaction_number);
            if should_remove {
                invalidated_cursor_ids.push(key.id().into());
            }
            !should_remove
        });

        self.metrics
            .cursors_invalidated(invalidated_cursor_ids.len());

        invalidated_cursor_ids
    }

    /// Removes the caller's cursors, or any owner's cursors after authorization.
    ///
    /// Cursors match by id alone; the namespace a request names is not checked
    /// against the cursor's origin. Ids the caller does not own are matched
    /// across owners with one scan of the store, which runs only when
    /// `can_kill_any_cursor` is set.
    #[must_use]
    pub fn kill_cursors(
        &self,
        cursors: &[i64],
        caller: &Principal,
        can_kill_any_cursor: bool,
    ) -> (Vec<i64>, Vec<i64>) {
        let mut removed_cursors = Vec::new();
        let mut missing_cursors = Vec::new();
        // Several owners may hold the same id, so ended cursors can outnumber reported ids.
        let mut ended_cursors = 0;

        for cursor in cursors {
            let key = CursorKey::new(CursorId::from(*cursor), caller.clone());
            if self.cursors.remove(&key).is_some() {
                removed_cursors.push(*cursor);
                ended_cursors += 1;
            } else {
                missing_cursors.push(*cursor);
            }
        }

        if can_kill_any_cursor && !missing_cursors.is_empty() {
            let requested: HashSet<CursorId> = missing_cursors
                .iter()
                .map(|id| CursorId::from(*id))
                .collect();
            let mut removed = HashSet::new();
            self.cursors.retain(|key, _| {
                let should_remove = requested.contains(key.id());
                if should_remove {
                    ended_cursors += 1;
                    removed.insert(i64::from(key.id()));
                }
                !should_remove
            });
            removed.extend(removed_cursors.iter().copied());
            removed_cursors.clear();
            missing_cursors.clear();
            for cursor in cursors {
                if removed.remove(cursor) {
                    removed_cursors.push(*cursor);
                } else {
                    missing_cursors.push(*cursor);
                }
            }
        }
        self.metrics.cursors_killed(ended_cursors);

        (removed_cursors, missing_cursors)
    }
}

#[cfg(test)]
mod tests {
    use bson::RawDocumentBuf;
    use tokio::time::Instant;

    use super::*;
    use crate::{
        context::Cursor,
        principal,
        telemetry::consts::{labels, metric_names},
        testing::RecordingMetricsRecorder,
    };

    fn make_store() -> CursorStore {
        CursorStore {
            cursors: Arc::new(DashMap::new()),
            metrics: SessionResourceMetrics::new(false),
            _reaper: None,
        }
    }

    fn make_entry(lsid: Option<LogicalSessionId>) -> CursorStoreEntry {
        CursorStoreEntry {
            conn: None,
            cursor: Cursor {
                continuation: RawDocumentBuf::new(),
                cursor_id: CursorId::new(0),
            },
            db: "testdb".to_owned(),
            collection: "testcol".to_owned(),
            timestamp: Instant::now(),
            cursor_timeout: Duration::from_mins(10),
            lsid,
            transaction_number: Some(TransactionNumber::new(1)),
        }
    }

    fn key(cursor_id: i64, caller: &Principal) -> CursorKey {
        CursorKey::new(cursor_id.into(), caller.clone())
    }

    #[test]
    fn store_add_and_get() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        let entry = store.get_cursor(&key(1, &principal!("alice", 1)));
        assert!(entry.is_some());
    }

    #[test]
    fn store_get_removes_entry() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        let _ = store.get_cursor(&key(1, &principal!("alice", 1)));
        // second get should return None
        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_none());
    }

    #[test]
    fn store_different_user_cannot_get_cursor() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        assert!(
            store.get_cursor(&key(1, &principal!("bob", 2))).is_none(),
            "bob must not access alice's cursor"
        );
        // alice's cursor should still be there
        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_some());
    }

    #[test]
    fn store_invalidate_by_collection() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));

        let mut other = make_entry(None);
        other.collection = "other".to_owned();
        store.add_cursor(key(2, &principal!("alice", 1)), other);

        store.invalidate_cursors_by_collection("testdb", "testcol");

        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_none());
        assert!(store.get_cursor(&key(2, &principal!("alice", 1))).is_some());
    }

    #[test]
    fn store_invalidate_by_database() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));

        let mut other = make_entry(None);
        other.db = "otherdb".to_owned();
        store.add_cursor(key(2, &principal!("alice", 1)), other);

        store.invalidate_cursors_by_database("testdb");

        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_none());
        assert!(store.get_cursor(&key(2, &principal!("alice", 1))).is_some());
    }

    #[test]
    fn store_invalidate_by_session_owner() {
        let store = make_store();
        let lsid = LogicalSessionId::new(vec![1, 2, 3]);
        store.add_cursor(
            key(1, &principal!("alice", 1)),
            make_entry(Some(lsid.clone())),
        );
        store.add_cursor(key(2, &principal!("alice", 1)), make_entry(None));

        store.add_cursor(
            key(3, &principal!("bob", 2)),
            make_entry(Some(lsid.clone())),
        );
        store.add_cursor(
            key(4, &principal!("alice", 1)),
            make_entry(Some(LogicalSessionId::new(vec![4, 5, 6]))),
        );

        let invalidated = store.invalidate_cursors_by_session_owner(&lsid, &principal!("alice", 1));
        assert_eq!(invalidated, vec![1_i64]);
        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_none());
        assert!(store.get_cursor(&key(2, &principal!("alice", 1))).is_some());
        assert!(store.get_cursor(&key(3, &principal!("bob", 2))).is_some());
        assert!(store.get_cursor(&key(4, &principal!("alice", 1))).is_some());
    }

    #[test]
    fn store_invalidate_by_transaction_preserves_other_sessions_and_owners() {
        let store = make_store();
        let alice = principal!("alice", 1);
        let bob = principal!("bob", 2);
        let lsid = LogicalSessionId::new(vec![1, 2, 3]);
        let other_lsid = LogicalSessionId::new(vec![4, 5, 6]);
        store.add_cursor(key(1, &alice), make_entry(Some(lsid.clone())));
        store.add_cursor(key(2, &bob), make_entry(Some(lsid.clone())));
        store.add_cursor(key(3, &alice), make_entry(Some(other_lsid)));
        store.add_cursor(key(4, &alice), make_entry(None));
        let mut later_transaction = make_entry(Some(lsid.clone()));
        later_transaction.transaction_number = Some(TransactionNumber::new(2));
        store.add_cursor(key(5, &alice), later_transaction);

        let invalidated = store.invalidate_cursors_by_transaction(
            &SessionKey::new(lsid, alice.clone()),
            TransactionNumber::new(1),
        );

        assert_eq!(invalidated, vec![1_i64]);
        assert!(store.get_cursor(&key(1, &alice)).is_none());
        assert!(store.get_cursor(&key(2, &bob)).is_some());
        for id in [3, 4, 5] {
            assert!(store.get_cursor(&key(id, &alice)).is_some());
        }
    }

    #[test]
    fn store_invalidate_by_owner_filters() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        store.add_cursor(key(2, &principal!("bob", 2)), make_entry(None));

        let invalidated = store.invalidate_cursors_by_owner(&principal!("alice", 1));

        assert_eq!(invalidated, vec![1_i64]);
        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_none());
        assert!(store.get_cursor(&key(2, &principal!("bob", 2))).is_some());
    }

    #[test]
    fn store_invalidate_by_owner_ignores_other_principals() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        store.add_cursor(key(2, &principal!("bob", 2)), make_entry(None));

        let invalidated = store.invalidate_cursors_by_owner(&principal!("carol", 3));

        assert!(invalidated.is_empty());
        assert!(store.get_cursor(&key(1, &principal!("alice", 1))).is_some());
        assert!(store.get_cursor(&key(2, &principal!("bob", 2))).is_some());
    }

    #[test]
    fn store_kill_cursors_respects_user() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));
        store.add_cursor(key(2, &principal!("alice", 1)), make_entry(None));

        // bob tries to kill alice's cursors
        let (removed, missing) = store.kill_cursors(&[1_i64, 2], &principal!("bob", 2), false);
        assert!(removed.is_empty(), "bob must not kill alice's cursors");
        assert_eq!(missing, vec![1_i64, 2]);

        // alice kills her own
        let (removed, missing) = store.kill_cursors(&[1_i64, 2], &principal!("alice", 1), false);
        assert_eq!(removed, vec![1_i64, 2]);
        assert!(missing.is_empty());
    }

    #[test]
    fn store_kill_cursors_partial() {
        let store = make_store();
        store.add_cursor(key(1, &principal!("alice", 1)), make_entry(None));

        let (removed, missing) = store.kill_cursors(&[1_i64, 99], &principal!("alice", 1), false);
        assert_eq!(removed, vec![1_i64]);
        assert_eq!(missing, vec![99_i64]);
    }

    #[test]
    fn owner_kill_ignores_cursor_namespace() {
        let store = make_store();
        let alice = principal!("alice", 1);
        let mut other_namespace = make_entry(None);
        other_namespace.db = "otherdb".to_owned();
        other_namespace.collection = "othercol".to_owned();
        store.add_cursor(key(1, &alice), other_namespace);

        let (removed, missing) = store.kill_cursors(&[1], &alice, false);
        assert_eq!(removed, vec![1]);
        assert!(missing.is_empty());
        assert!(store.is_empty());
    }

    #[test]
    fn privileged_kill_ignores_namespace_and_reports_missing_ids() {
        let store = make_store();
        let alice = principal!("alice", 1);
        let admin = principal!("admin", 3);
        store.add_cursor(
            key(1, &alice),
            make_entry(Some(LogicalSessionId::new(vec![1]))),
        );
        store.add_cursor(key(2, &principal!("bob", 2)), make_entry(None));
        let mut other_db = make_entry(None);
        other_db.db = "otherdb".to_owned();
        store.add_cursor(key(3, &alice), other_db);
        let mut other_collection = make_entry(None);
        other_collection.collection = "othercol".to_owned();
        store.add_cursor(key(4, &alice), other_collection);
        store.add_cursor(key(4, &principal!("bob", 2)), make_entry(None));

        assert!(store.get_cursor(&key(1, &admin)).is_none());
        let (removed, missing) = store.kill_cursors(&[1, 2, 3, 4, 99], &admin, true);
        assert_eq!(removed, vec![1, 2, 3, 4]);
        assert_eq!(missing, vec![99]);
        assert!(store.is_empty());
    }

    #[test]
    fn kill_metric_counts_every_ended_cursor_sharing_an_id() {
        let recorder = RecordingMetricsRecorder::default();
        let store = CursorStore {
            cursors: Arc::new(DashMap::new()),
            metrics: metrics::with_local_recorder(&recorder, || SessionResourceMetrics::new(true)),
            _reaper: None,
        };
        let admin = principal!("admin", 3);
        store.add_cursor(key(1, &admin), make_entry(None));
        store.add_cursor(key(2, &principal!("alice", 1)), make_entry(None));
        store.add_cursor(key(2, &principal!("bob", 2)), make_entry(None));

        let (removed, missing) = store.kill_cursors(&[1, 2, 99], &admin, true);

        assert_eq!(removed, vec![1, 2]);
        assert_eq!(missing, vec![99]);
        assert_eq!(
            recorder.counter(
                metric_names::CURSOR_ENDED,
                &[(labels::CURSOR_END_REASON, "killed")]
            ),
            Some(3)
        );
    }

    #[test]
    fn same_id_counts_each_owner() {
        let store = make_store();
        let alice = principal!("alice", 1);
        let bob = principal!("bob", 2);
        store.add_cursor(key(1, &alice), make_entry(None));
        let mut other = make_entry(None);
        other.db = "otherdb".to_owned();
        store.add_cursor(key(1, &bob), other);
        store.add_cursor(key(1, &alice), make_entry(None));
        assert_eq!(store.len(), 2);

        store.invalidate_cursors_by_database("testdb");
        assert_eq!(store.len(), 1);
        assert!(store.get_cursor(&key(1, &bob)).is_some());
        assert!(store.is_empty());
    }

    #[test]
    fn expiry_preserves_live_owner_with_the_same_id() {
        let store = make_store();
        let alice = principal!("alice", 1);
        let bob = principal!("bob", 2);
        let mut expired = make_entry(None);
        expired.cursor_timeout = Duration::ZERO;
        store.add_cursor(key(1, &alice), expired);
        store.add_cursor(key(1, &bob), make_entry(None));

        store
            .cursors
            .retain(|_, entry| entry.timestamp.elapsed() < entry.cursor_timeout);

        assert_eq!(store.len(), 1);
        assert!(store.get_cursor(&key(1, &alice)).is_none());
        assert!(store.get_cursor(&key(1, &bob)).is_some());
        assert!(store.is_empty());
    }

    #[test]
    fn privileged_kill_of_missing_id_leaves_other_cursors() {
        let store = make_store();
        let alice = principal!("alice", 1);
        store.add_cursor(key(1, &alice), make_entry(None));

        let (removed, missing) = store.kill_cursors(&[2], &principal!("admin", 3), true);

        assert!(removed.is_empty());
        assert_eq!(missing, vec![2]);
        assert_eq!(store.len(), 1);
        assert!(store.get_cursor(&key(1, &alice)).is_some());
    }

    #[test]
    fn same_id_churn_across_owners_leaves_no_entries() {
        let store = Arc::new(make_store());
        let barrier = Arc::new(std::sync::Barrier::new(3));
        let workers: Vec<_> = [principal!("alice", 1), principal!("bob", 2)]
            .into_iter()
            .map(|owner| {
                let store = Arc::clone(&store);
                let barrier = Arc::clone(&barrier);
                std::thread::spawn(move || {
                    barrier.wait();
                    for _ in 0..500 {
                        store.add_cursor(key(1, &owner), make_entry(None));
                        std::thread::yield_now();
                        assert!(store.get_cursor(&key(1, &owner)).is_some());
                    }
                })
            })
            .collect();
        barrier.wait();
        for worker in workers {
            worker.join().unwrap();
        }
        assert!(store.is_empty());
    }

    #[test]
    fn privileged_kill_races_with_same_id_owner_churn() {
        let store = Arc::new(make_store());
        let barrier = Arc::new(std::sync::Barrier::new(3));
        let owner_store = Arc::clone(&store);
        let owner_barrier = Arc::clone(&barrier);
        let owner_worker = std::thread::spawn(move || {
            let owner = principal!("owner", 1);
            owner_barrier.wait();
            for _ in 0..500 {
                owner_store.add_cursor(key(1, &owner), make_entry(None));
                std::thread::yield_now();
                // The privileged kill may already have removed this cursor.
                let _ = owner_store.get_cursor(&key(1, &owner));
            }
        });
        let target_store = Arc::clone(&store);
        let target_barrier = Arc::clone(&barrier);
        let target_worker = std::thread::spawn(move || {
            let owner = principal!("target", 2);
            target_barrier.wait();
            for _ in 0..500 {
                target_store.add_cursor(key(1, &owner), make_entry(None));
                let (removed, missing) =
                    target_store.kill_cursors(&[1], &principal!("admin", 3), true);
                assert_eq!(removed, vec![1]);
                assert!(missing.is_empty());
                assert!(target_store.get_cursor(&key(1, &owner)).is_none());
            }
        });
        barrier.wait();
        owner_worker.join().unwrap();
        target_worker.join().unwrap();
        assert!(store.is_empty());
    }
}
