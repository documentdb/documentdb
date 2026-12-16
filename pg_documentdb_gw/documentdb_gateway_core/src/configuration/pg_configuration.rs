// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

/*-------------------------------------------------------------------------
 * documentdb_gateway_core/src/configuration/pg_configuration.rs
 *
 *-------------------------------------------------------------------------
 */

use std::{
    collections::HashMap,
    fmt::Debug,
    path::Path,
    sync::{Arc, Weak},
    time::SystemTime,
};

use arc_swap::{ArcSwap, ArcSwapOption};
use bson::{rawbson, RawBson};
use serde::Deserialize;
use tokio::{
    task::JoinHandle,
    time::{Duration, Instant},
};

use crate::{
    configuration::{
        dynamic::{parse_cluster_version, ClusterVersion, POSTGRES_RECOVERY_KEY},
        DynamicConfiguration, SetupConfiguration, ENABLE_REQUEST_METRICS_KEY,
        MAX_REQUEST_TIMEOUT_DEFAULT_SEC, MAX_REQUEST_TIMEOUT_SEC_KEY,
        TRANSACTION_TIMEOUT_DEFAULT_SEC, TRANSACTION_TIMEOUT_SEC_KEY,
    },
    error::{DocumentDBError, Result},
    postgres::{conn_mgmt::PoolManager, PgDocument},
};

#[derive(Debug, Deserialize, Default, Clone)]
#[serde(rename_all = "PascalCase")]
pub struct HostConfig {
    #[serde(default)]
    is_primary: String,
    #[serde(default)]
    send_shutdown_responses: String,
}

/// Inner struct that holds the dependencies needed for loading configurations.
#[derive(Debug, Clone)]
struct PgConfigurationInner {
    dynamic_config_path: String,
    settings_prefixes: Vec<String>,
    pool_manager: Arc<PoolManager>,
    instance_kind: String,
    enable_pg_file_settings_refresh: bool,
    allow_transaction_snapshot_default: bool,
}

impl PgConfigurationInner {
    /// Loads configurations from the database and config file using the provided connection.
    async fn load_configurations(&self) -> Result<HashMap<String, String>> {
        let mut configs = HashMap::new();

        match Self::load_host_config(&self.dynamic_config_path).await {
            Ok(host_config) => {
                configs.insert(
                    "IsPrimary".to_owned(),
                    host_config.is_primary.to_lowercase(),
                );
                configs.insert(
                    "SendShutdownResponses".to_owned(),
                    host_config.send_shutdown_responses.to_lowercase(),
                );
            }
            Err(e) => tracing::warn!("Host Config file not able to be loaded: {e}"),
        }

        // One connection for every query below: the system pool is small, and a
        // failed acquisition now fails the whole load.
        let conn = self.pool_manager.system_requests_connection().await?;
        let pg_config_rows = conn
            .query(self.pool_manager.query_catalog().pg_settings(), &[], &[])
            .await?;

        // Fetch most up-to-date switch-related values from pg_file_settings for settings that are set there. pg_settings may have stale
        // values if pg_reload_conf() failed or if 030-user-supplied-server-parameters.conf was updated after the gateway started. Then
        // upsert them into the HashSet. This ensures that we have the most accurate settings without relying on pg_reload_conf() succeeding.
        let pg_file_settings_query = self.pool_manager.query_catalog().pg_file_settings();
        let pg_file_settings_rows =
            if !self.enable_pg_file_settings_refresh || pg_file_settings_query.is_empty() {
                Vec::new()
            } else {
                conn.query(pg_file_settings_query, &[], &[]).await?
            };

        let all_config_rows: Vec<_> = pg_config_rows
            .into_iter()
            .chain(pg_file_settings_rows)
            .collect();

        for pg_config in all_config_rows {
            let mut key: String = pg_config.try_get(0)?;

            for settings_prefix in &self.settings_prefixes {
                if key.starts_with(settings_prefix) {
                    key = key[settings_prefix.len()..].to_string();
                    break;
                }
            }

            let mut value: String = pg_config.try_get(1)?;
            if value == "on" || value.eq_ignore_ascii_case("true") {
                "true".clone_into(&mut value);
            } else if value == "off" || value.eq_ignore_ascii_case("false") {
                "false".clone_into(&mut value);
            }
            configs.insert(key.clone(), value);
        }

        let pg_is_in_recovery_rows = conn
            .query(
                self.pool_manager.query_catalog().pg_is_in_recovery(),
                &[],
                &[],
            )
            .await?;
        let pg_is_in_recovery_row = pg_is_in_recovery_rows.first().ok_or_else(|| {
            DocumentDBError::internal_error("pg_is_in_recovery query returned no rows".to_owned())
        })?;
        let in_recovery: bool = pg_is_in_recovery_row.try_get(0)?;
        configs.insert(POSTGRES_RECOVERY_KEY.to_owned(), in_recovery.to_string());

        tracing::info!("Dynamic configurations loaded: {configs:?}");
        Ok(configs)
    }

    async fn load_host_config(dynamic_config_path: &str) -> Result<HostConfig> {
        let config: HostConfig = serde_json::from_str(
            &tokio::fs::read_to_string(dynamic_config_path).await?,
        )
        .map_err(|e| DocumentDBError::internal_error(format!("Failed to read config file: {e}")))?;
        Ok(config)
    }
}

#[derive(Debug)]
pub struct PgConfiguration {
    inner: PgConfigurationInner,
    values: ArcSwap<HashMap<String, String>>,
    last_update_at: ArcSwap<Instant>,
    topology_bson: ArcSwap<RawBson>,
    cluster_version: ArcSwap<Option<ClusterVersion>>,
    refresh_task: Option<JoinHandle<()>>,
    watch_task: Option<JoinHandle<()>>,
    refresh_observer: ArcSwapOption<RefreshObserver>,
}

/// Receives successful configuration-publication notifications off the request path.
pub trait ConfigurationRefreshObserver: Debug + Send + Sync {
    /// Called after values, topology and freshness have been published.
    ///
    /// Implementations must not block or trigger another refresh synchronously.
    fn configuration_refreshed(&self);
}

#[derive(Debug)]
struct RefreshObserver(Weak<dyn ConfigurationRefreshObserver>);

#[derive(Clone, Debug, Eq, PartialEq)]
struct WatchedFileState {
    exists: bool,
    modified_at: Option<SystemTime>,
    len: Option<u64>,
}

impl PgConfiguration {
    fn start_dynamic_configuration_refresh_thread(
        configuration: Weak<Self>,
        refresh_interval: u32,
    ) -> JoinHandle<()> {
        tokio::spawn(async move {
            let mut interval =
                tokio::time::interval(Duration::from_secs(u64::from(refresh_interval)));
            interval.tick().await;

            loop {
                interval.tick().await;

                let Some(configuration) = configuration.upgrade() else {
                    break;
                };
                Self::reload_configuration(&configuration).await;
            }
        })
    }

    async fn reload_configuration(configuration: &Self) {
        if let Err(e) = configuration.refresh_configuration().await {
            tracing::error!("Config reload failed! {e}");
        }
    }

    async fn get_file_state(path: &Path) -> WatchedFileState {
        match tokio::fs::metadata(path).await {
            Ok(metadata) => WatchedFileState {
                exists: true,
                modified_at: metadata.modified().ok(),
                len: Some(metadata.len()),
            },
            Err(_) => WatchedFileState {
                exists: false,
                modified_at: None,
                len: None,
            },
        }
    }

    /// # Errors
    ///
    /// Returns an error if the operation fails.
    pub async fn new(
        setup_configuration: &dyn SetupConfiguration,
        pool_manager: Arc<PoolManager>,
        settings_prefixes: Vec<String>,
    ) -> Result<Arc<Self>> {
        let inner = PgConfigurationInner {
            dynamic_config_path: setup_configuration.dynamic_configuration_file(),
            settings_prefixes,
            pool_manager,
            instance_kind: setup_configuration.instance_kind().to_owned(),
            enable_pg_file_settings_refresh: setup_configuration
                .enable_pg_file_settings_refresh()
                .unwrap_or(false),
            allow_transaction_snapshot_default: setup_configuration
                .allow_transaction_snapshot()
                .unwrap_or(false),
        };

        let values = ArcSwap::from_pointee(inner.load_configurations().await?);
        let last_update_at = ArcSwap::from_pointee(Instant::now());
        // Startup tolerates a missing topology so the gateway can still serve while
        // the extension catalog is unavailable; refresh does not, so a later failure
        // cannot silently blank an already-known version.
        let topology = Self::load_topology(&inner.pool_manager, &inner.instance_kind)
            .await
            .unwrap_or_else(|e| {
                tracing::error!("Failed to load topology versions: {e}");
                rawbson!({})
            });
        let cluster_version = ArcSwap::from_pointee(parse_cluster_version(&topology));
        let topology_bson = ArcSwap::from_pointee(topology);

        let refresh_interval = setup_configuration.dynamic_configuration_refresh_interval_secs();
        let watch_interval_ms = setup_configuration.host_configuration_watch_interval_ms();
        let dynamic_config_path = inner.dynamic_config_path.clone();

        // The tasks hold a `Weak` so they do not keep this alive: an owning handle
        // would make `Drop` unreachable and leave them running after the last owner
        // is gone.
        let configuration = Arc::new_cyclic(|weak| {
            let refresh_task = Self::start_dynamic_configuration_refresh_thread(
                Weak::clone(weak),
                refresh_interval,
            );
            let watch_task = Self::start_config_watcher(
                Weak::clone(weak),
                &dynamic_config_path,
                watch_interval_ms,
            );

            Self {
                inner,
                values,
                last_update_at,
                topology_bson,
                cluster_version,
                refresh_task: Some(refresh_task),
                watch_task: Some(watch_task),
                refresh_observer: ArcSwapOption::empty(),
            }
        });

        Ok(configuration)
    }

    pub fn last_update_at(&self) -> Instant {
        *self.last_update_at.load_full()
    }

    /// Replaces the publication observer without keeping its owner alive.
    ///
    /// Registration does not issue an initial notification. Failed refreshes
    /// retain the last published state and do not notify the observer.
    pub fn set_refresh_observer(&self, observer: Weak<dyn ConfigurationRefreshObserver>) {
        self.refresh_observer
            .store(Some(Arc::new(RefreshObserver(observer))));
    }

    /// # Errors
    ///
    /// Returns an error if the operation fails.
    pub async fn refresh_configuration(&self) -> Result<()> {
        // Everything is loaded before anything is stored so a partial failure
        // leaves the previous values, and the freshness timestamp, untouched.
        let new_config = self.inner.load_configurations().await.inspect_err(|e| {
            tracing::error!("Failed to reload configuration: {e}");
        })?;
        let new_topology = Self::load_topology(&self.inner.pool_manager, &self.inner.instance_kind)
            .await
            .inspect_err(|e| {
                tracing::error!("Failed to reload topology versions: {e}");
            })?;
        let parsed_version = parse_cluster_version(&new_topology);

        self.values.store(Arc::new(new_config));
        self.topology_bson.store(Arc::new(new_topology));
        self.cluster_version.store(Arc::new(parsed_version));
        self.last_update_at.store(Arc::new(Instant::now()));
        if let Some(observer) = self
            .refresh_observer
            .load_full()
            .and_then(|observer| observer.0.upgrade())
        {
            observer.configuration_refreshed();
        }

        Ok(())
    }

    fn start_config_watcher(
        configuration: Weak<Self>,
        dynamic_config_path: &str,
        watch_interval_ms: u64,
    ) -> JoinHandle<()> {
        let file_path = Path::new(dynamic_config_path).to_path_buf();
        let poll_interval = Duration::from_millis(watch_interval_ms);

        tracing::info!(
            "Config file polling watcher enabled on: {} ({}ms)",
            dynamic_config_path,
            poll_interval.as_millis()
        );

        tokio::spawn(async move {
            let mut interval = tokio::time::interval(poll_interval);
            let mut previous_state = Self::get_file_state(&file_path).await;

            loop {
                interval.tick().await;
                let current_state = Self::get_file_state(&file_path).await;

                if current_state != previous_state {
                    tracing::info!(
                        "Config file state changed for {}. Reloading dynamic configuration.",
                        file_path.display()
                    );
                    let Some(configuration) = configuration.upgrade() else {
                        break;
                    };
                    Self::reload_configuration(&configuration).await;
                    previous_state = current_state;
                }
            }
        })
    }

    async fn load_topology(pool_manager: &PoolManager, instance_kind: &str) -> Result<RawBson> {
        let extension_versions_query = pool_manager.query_catalog().extension_versions();
        if extension_versions_query.is_empty() {
            return Ok(rawbson!({}));
        }

        let conn = pool_manager.system_requests_connection().await?;
        let results = conn.query(extension_versions_query, &[], &[]).await?;

        let Some(result) = results.first() else {
            return Err(DocumentDBError::internal_error(
                "No results returned for extension versions query".to_owned(),
            ));
        };

        let doc: PgDocument = result.try_get(0).map_err(|e| {
            DocumentDBError::internal_error(format!("Failed to parse extension versions: {e}"))
        })?;

        tracing::info!("Topology acquired: {doc:?}");

        // An absent "internal" key is a shape the backend can legitimately
        // return, unlike a failed query, so it stays a successful empty topology.
        match doc.0.get("internal") {
            Ok(Some(value)) => Ok(rawbson!({
                "documentdb_versions": value.to_raw_bson(),
                "kind": instance_kind
            })),
            _ => Ok(rawbson!({})),
        }
    }
}

impl DynamicConfiguration for PgConfiguration {
    fn get_str(&self, key: &str) -> Option<String> {
        self.values.load_full().get(key).cloned()
    }
    fn get_bool(&self, key: &str, default: bool) -> bool {
        self.values
            .load_full()
            .get(key)
            .map_or(default, |v| v.parse::<bool>().unwrap_or(default))
    }
    fn get_i32(&self, key: &str, default: i32) -> i32 {
        self.values
            .load_full()
            .get(key)
            .map_or(default, |v| v.parse::<i32>().unwrap_or(default))
    }
    fn get_u64(&self, key: &str, default: u64) -> u64 {
        self.values
            .load_full()
            .get(key)
            .map_or(default, |v| v.parse::<u64>().unwrap_or(default))
    }
    fn get_usize(&self, key: &str, default: usize) -> usize {
        usize::try_from(self.get_u64(key, default as u64)).unwrap_or(default)
    }
    fn equals_value(&self, key: &str, value: &str) -> bool {
        self.values.load_full().get(key).is_some_and(|v| v == value)
    }

    fn topology(&self) -> RawBson {
        self.topology_bson.load_full().as_ref().clone()
    }

    fn cluster_version(&self) -> Option<ClusterVersion> {
        *self.cluster_version.load_full().as_ref()
    }

    fn max_connections(&self) -> usize {
        let max_connections = self.get_i32("max_connections", -1);
        match max_connections {
            n if n < 0 => {
                // theoretically we can't end up here, since Postgres always provide values
                tracing::error!("GUC max_connections is not setup correctly");
                25usize
            }
            n => usize::try_from(n).unwrap_or(25),
        }
    }

    fn enable_request_metrics(&self) -> bool {
        self.get_bool(ENABLE_REQUEST_METRICS_KEY, false)
    }

    fn allow_transaction_snapshot(&self) -> bool {
        // A loaded `mongoAllowTransactionSnapshot` setting wins; otherwise the setup file's
        // `AllowTransactionSnapshot`, which a self-managed deployment can set (the `documentdb.`
        // GUC prefix is reserved, so it cannot define that setting itself).
        self.get_bool(
            "mongoAllowTransactionSnapshot",
            self.inner.allow_transaction_snapshot_default,
        )
    }

    fn max_request_timeout_sec(&self) -> u64 {
        self.get_u64(MAX_REQUEST_TIMEOUT_SEC_KEY, MAX_REQUEST_TIMEOUT_DEFAULT_SEC)
    }

    fn transaction_timeout_sec(&self) -> u64 {
        self.get_u64(TRANSACTION_TIMEOUT_SEC_KEY, TRANSACTION_TIMEOUT_DEFAULT_SEC)
    }

    fn as_any(&self) -> &dyn std::any::Any {
        self
    }
}

impl Drop for PgConfiguration {
    fn drop(&mut self) {
        if let Some(refresh_task) = &self.refresh_task {
            refresh_task.abort();
        }

        if let Some(watch_task) = &self.watch_task {
            watch_task.abort();
        }
    }
}
