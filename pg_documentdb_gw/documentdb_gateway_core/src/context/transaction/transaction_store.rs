/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/context/transaction/transaction_store.rs
 *
 *-------------------------------------------------------------------------
 */

use std::{collections::HashSet, sync::Arc};

use dashmap::DashMap;
use tokio::time::Duration;
use tokio_postgres::IsolationLevel;

use crate::{
    collections::cache::{AsyncCache, CacheConfiguration, TtlCache},
    context::{
        session::SessionKey,
        transaction::{
            transaction_error::map_transaction_error, GatewayTransaction, RequestTransactionInfo,
            TransactionError,
        },
        ConnectionContext, LogicalSessionId, SessionResourceMetrics, TransactionNumber,
    },
    error::{DocumentDBError, ErrorCode, Result},
    postgres::{conn_mgmt::Connection, PgDataClient},
    security::principal::Principal,
    time::EpochClock,
};

#[derive(Debug, PartialEq, Eq, Copy, Clone)]
enum TransactionState {
    Started,
    Committed,
    Aborted,
}

#[derive(Debug, PartialEq, Eq, Copy, Clone)]
pub struct LastSeenTransaction {
    transaction_number: TransactionNumber,
    state: TransactionState,
}

impl LastSeenTransaction {
    const fn with_state(transaction_number: TransactionNumber, state: TransactionState) -> Self {
        Self {
            transaction_number,
            state,
        }
    }

    pub const fn started(transaction_number: TransactionNumber) -> Self {
        Self::with_state(transaction_number, TransactionState::Started)
    }

    pub const fn committed(transaction_number: TransactionNumber) -> Self {
        Self::with_state(transaction_number, TransactionState::Committed)
    }

    pub const fn aborted(transaction_number: TransactionNumber) -> Self {
        Self::with_state(transaction_number, TransactionState::Aborted)
    }
}

type TransactionEntry = (u64, GatewayTransaction);

#[derive(Debug)]
pub struct TransactionStore {
    pub transactions: Arc<DashMap<SessionKey, TransactionEntry>>,
    last_seen_transactions: Arc<TtlCache<SessionKey, LastSeenTransaction>>,
    metrics: SessionResourceMetrics,
    default_ttl: Duration,
}

impl TransactionStore {
    #[must_use]
    pub fn new(default_ttl: Duration, metrics: SessionResourceMetrics) -> Self {
        let transactions = Arc::new(DashMap::new());
        let last_seen_transactions =
            Arc::new(TtlCache::new(CacheConfiguration::with_ttl(default_ttl)));

        Self {
            default_ttl,
            transactions: Arc::clone(&transactions),
            metrics,
            last_seen_transactions: Arc::clone(&last_seen_transactions),
        }
    }

    #[must_use]
    pub fn len(&self) -> usize {
        self.transactions.len()
    }

    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.transactions.is_empty()
    }

    /// Removes every transaction whose lease has elapsed and hands ownership
    /// of them to the caller, which is responsible for rolling them back.
    pub async fn evict_expired(&self) -> Vec<(SessionKey, GatewayTransaction)> {
        let mut evicted = Vec::new();

        let expired_keys: Vec<SessionKey> = self
            .transactions
            .iter()
            .filter_map(|entry| {
                (EpochClock::almost_now_timestamp() >= entry.value().0).then(|| entry.key().clone())
            })
            .collect();

        for key in expired_keys {
            // Re-check under the shard lock: the key is the session, so a
            // client that started a fresh transaction must not be evicted live.
            let removed = self.transactions.remove_if(&key, |_, (expires_at, _)| {
                EpochClock::almost_now_timestamp() >= *expires_at
            });

            if let Some((session, (_, transaction))) = removed {
                evicted.push((session, transaction));
            }
        }

        let _ = self.last_seen_transactions.evict_expired_async().await;

        // Track expiring transaction count
        self.metrics.transactions_expired(evicted.len());

        evicted
    }

    #[must_use]
    pub fn get_connection(
        &self,
        lsid: &LogicalSessionId,
        caller: &Principal,
    ) -> Option<Arc<Connection>> {
        let key = SessionKey::new(lsid.clone(), caller.clone());

        self.transactions
            .get(&key)
            .and_then(|entry| entry.value().1.get_connection())
    }

    /// # Errors
    ///
    /// Returns an error if the operation fails.
    #[expect(
        clippy::too_many_lines,
        reason = "This function is long due to the number of checks and operations required to create a transaction."
    )]
    pub async fn create(
        &self,
        connection_context: &ConnectionContext,
        transaction_info: &RequestTransactionInfo,
        lsid: LogicalSessionId,
        pg_data_client: &impl PgDataClient,
        caller: &Principal,
        activity_id: &str,
    ) -> Result<()> {
        let key = SessionKey::new(lsid.clone(), caller.clone());

        if let Some((_, transaction_number)) = connection_context.transaction.as_ref() {
            if transaction_number > &transaction_info.transaction_number {
                return Err(DocumentDBError::documentdb_error(
                    ErrorCode::TransactionTooOld,
                    "Transaction number is lower than last seen transaction".to_owned(),
                ));
            }
        }

        if transaction_info.start_transaction && !transaction_info.auto_commit {
            if let Some(last_transaction) = self.last_seen_transactions.get_async(&key).await {
                if let Some(error_message) = (last_transaction.transaction_number
                    == transaction_info.transaction_number)
                    .then(|| match last_transaction.state {
                        TransactionState::Committed => format!(
                            "Transaction {} is already committed.",
                            transaction_info.transaction_number
                        ),
                        TransactionState::Aborted => format!(
                            "Transaction {} is already aborted.",
                            transaction_info.transaction_number
                        ),
                        TransactionState::Started => format!(
                            "Transaction {} is already started.",
                            transaction_info.transaction_number
                        ),
                    })
                {
                    return Err(DocumentDBError::documentdb_error(
                        ErrorCode::ConflictingOperationInProgress,
                        error_message,
                    ));
                }
            }

            if let Some((_, mut old_transaction)) = self.transactions.remove(&key) {
                if old_transaction.1.transaction_number == transaction_info.transaction_number {
                    return Err(DocumentDBError::documentdb_error(
                        ErrorCode::ConflictingOperationInProgress,
                        "This transaction is already started.".to_owned(),
                    ));
                }

                old_transaction.1.abort().await.map_err(|e| {
                    map_transaction_error(
                        e,
                        connection_context
                            .dynamic_configuration()
                            .is_replica_cluster(),
                        activity_id,
                    )
                })?;

                self.metrics.transaction_aborted();
            }

            let is_replica_cluster = connection_context
                .dynamic_configuration()
                .is_replica_cluster();

            let transaction = GatewayTransaction::start(
                transaction_info,
                Arc::new(
                    pg_data_client
                        .pull_connection_with_transaction(true)
                        .await?,
                ),
                transaction_info
                    .isolation_level
                    .unwrap_or(IsolationLevel::ReadCommitted),
                lsid.clone(),
                caller.clone(),
            )
            .await
            .map_err(|e| map_transaction_error(e, is_replica_cluster, activity_id))?;

            let _ = self
                .last_seen_transactions
                .upsert_async(
                    key.clone(),
                    LastSeenTransaction::started(transaction.transaction_number()),
                )
                .await;

            let expires_at = EpochClock::almost_now_timestamp() + self.default_ttl.as_secs();

            self.transactions.insert(key, (expires_at, transaction));

            // Track transaction start metric
            self.metrics.transaction_started();

            return Ok(());
        }

        if let Some(transaction_entry) = self.transactions.get(&key) {
            let transaction = &transaction_entry.value().1;
            return if transaction.transaction_number() == transaction_info.transaction_number {
                Ok(())
            } else {
                Err(DocumentDBError::documentdb_error(
                    ErrorCode::NoSuchTransaction,
                    format!(
                        "Cannot continue transaction {}",
                        transaction_info.transaction_number
                    ),
                ))
            };
        }

        if let Some(last_seen) = self.last_seen_transactions.get_async(&key).await {
            if last_seen.transaction_number == transaction_info.transaction_number
                && last_seen.state == TransactionState::Committed
            {
                return Err(DocumentDBError::documentdb_error(
                    ErrorCode::TransactionCommitted,
                    format!(
                        "Transaction {} already committed",
                        transaction_info.transaction_number
                    ),
                ));
            }
        }

        // Return an error since the request is trying to continue a transaction that doesn't exist.
        Err(DocumentDBError::documentdb_error(
            ErrorCode::NoSuchTransaction,
            format!(
                "Cannot continue transaction {}",
                transaction_info.transaction_number
            ),
        ))
    }

    /// Removes the active transaction for `lsid`, aborts it, and marks the
    /// last-seen transaction as aborted.
    ///
    /// Returns `Ok(None)` when there is no active transaction for the session.
    ///
    /// # Errors
    ///
    /// Returns `ErrorCode::NoSuchTransaction` if the transaction is found but the
    /// last-seen record is missing, or if aborting the transaction fails.
    pub async fn remove_transaction_by_session(
        &self,
        lsid: &LogicalSessionId,
        caller: &Principal,
    ) -> std::result::Result<Option<(LogicalSessionId, TransactionEntry)>, TransactionError> {
        let key = SessionKey::new(lsid.clone(), caller.clone());

        let Some((deleted_lsid, mut transaction_entry)) = self.transactions.remove(&key) else {
            return Ok(None);
        };

        transaction_entry.1.abort().await?;
        self.metrics.transaction_aborted();

        let last_seen_transaction =
            LastSeenTransaction::aborted(transaction_entry.1.transaction_number());

        let _ = self
            .last_seen_transactions
            .upsert_async(deleted_lsid.clone(), last_seen_transaction)
            .await;

        Ok(Some((transaction_entry.1.lsid.clone(), transaction_entry)))
    }

    /// Aborts and removes the active transaction for `lsid`.
    ///
    /// # Errors
    ///
    /// Returns `ErrorCode::NoSuchTransaction` when there is no active
    /// transaction for the session or when the removal fails.
    pub async fn abort(
        &self,
        lsid: &LogicalSessionId,
        caller: &Principal,
    ) -> std::result::Result<(), TransactionError> {
        self.remove_transaction_by_session(lsid, caller)
            .await?
            .map(|_| ())
            .ok_or_else(|| {
                TransactionError::SimpleError(
                    ErrorCode::NoSuchTransaction,
                    "No such transaction to abort".to_owned(),
                )
            })
    }

    /// Aborts and removes every active transaction owned by `owner`, returning
    /// the aborted transaction numbers.
    ///
    /// Matching is by owner identity, so this never aborts another principal's
    /// transactions. It backs the caller-scoped form of `killAllSessions`.
    pub async fn remove_transactions_by_owner(&self, owner: &Principal) -> Vec<TransactionNumber> {
        self.remove_transactions_where(|transaction_owner| transaction_owner == owner)
            .await
    }

    /// Aborts and removes every active transaction owned by a principal whose
    /// name is in `user_names`, returning the aborted transaction numbers.
    ///
    /// This backs the privileged, user-scoped form of `killAllSessions`.
    pub async fn remove_transactions_by_owner_names(
        &self,
        user_names: &HashSet<String>,
    ) -> Vec<TransactionNumber> {
        self.remove_transactions_where(|transaction_owner| {
            user_names.contains(transaction_owner.name())
        })
        .await
    }

    /// Aborts and removes every active transaction, regardless of owner,
    /// returning the aborted transaction numbers.
    ///
    /// This backs the privileged, unrestricted form of `killAllSessions`.
    pub async fn remove_all_transactions(&self) -> Vec<TransactionNumber> {
        self.remove_transactions_where(|_| true).await
    }

    /// Aborts and removes every active transaction whose owner satisfies
    /// `should_remove_owner`, returning the aborted transaction numbers.
    ///
    /// Aborts are best effort: a failure is logged and the transaction is still
    /// dropped so the session is terminated.
    async fn remove_transactions_where(
        &self,
        should_remove_owner: impl Fn(&Principal) -> bool,
    ) -> Vec<TransactionNumber> {
        let matching_keys: Vec<SessionKey> = self
            .transactions
            .iter()
            .filter(|entry| should_remove_owner(entry.key().owner()))
            .map(|entry| entry.key().clone())
            .collect();

        let mut aborted = Vec::new();
        for key in matching_keys {
            let Some((_, (_, mut transaction))) = self.transactions.remove(&key) else {
                continue;
            };

            let transaction_number = transaction.transaction_number();
            if let Err(e) = transaction.abort().await {
                tracing::warn!(
                    "Failed to abort transaction {transaction_number} during killAllSessions: {e}"
                );
            } else {
                self.metrics.transaction_aborted();
            }

            let _ = self
                .last_seen_transactions
                .upsert_async(key, LastSeenTransaction::aborted(transaction_number))
                .await;

            aborted.push(transaction_number);
        }

        aborted
    }

    /// Commits a transaction
    ///
    /// # Errors
    ///
    /// Returns an error if the operation fails.
    pub async fn commit(
        &self,
        lsid: &LogicalSessionId,
        caller: &Principal,
    ) -> std::result::Result<(), TransactionError> {
        let key = SessionKey::new(lsid.clone(), caller.clone());

        if let Some((_, (_, mut transaction))) = self.transactions.remove(&key) {
            transaction.commit().await?;

            let _ = self
                .last_seen_transactions
                .upsert_async(
                    key,
                    LastSeenTransaction::committed(transaction.transaction_number()),
                )
                .await;

            self.metrics.transaction_committed();
            Ok(())
        } else {
            Err(TransactionError::SimpleError(
                ErrorCode::NoSuchTransaction,
                "No such transaction to commit".to_owned(),
            ))
        }
    }
}
