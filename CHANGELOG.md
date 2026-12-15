### documentdb v1.4-0 (Unreleased) ###
* Use Citus 14.4.1 with PostgreSQL 17 and 18 for planner compatibility and correct orphan-cleanup snapshots. *[Bugfix]*
* Preserve the `BadValue` response for over-depth `$text` queries when PostgreSQL reports its operator-stack limit as a program-limit error. *[Bugfix]*

<!-- changelog v1.4-0 slot 1 -->
* Enable admin-database validation for user-management commands by default and supply the admin database during container and test-server user creation; defer planned enablement of comparable terms, high-key optimization, `_id` support-function pushdown, standalone read-write-any-database role enforcement, vacuum-cleanup posting-tree pruning, and inline bulk-delete data pages by one release. *[Refactor]*
* Exempt gateway connections from IPv4 loopback (`127.0.0.0/8`) and IPv6 loopback (`::1`) peers from connection capacity, connection-rate limits, and runtime connection tracking; retain connection limits for non-loopback TCP peers and Unix-domain sockets. *[Bugfix]*

<!-- changelog v1.4-0 slot 2 -->
* Fix regex `$in` matching, collation handling, predicate construction including OR-branch index bounds, and point-read bounds with `documentdb.enable_support_function_id_pushdown` enabled; gate lookup cost overrides on planner statistics and default-on `documentdb.enable_primary_key_lookup_estimates`, keeping ID support pushdown default off. *[Bugfix]*
* Inject a field-pruning `$project` before `$unwind` when the downstream reshape stage is `$replaceRoot` or `$replaceWith` (with only `$match` and additional `$unwind` stages in between), keeping only the top-level fields consumed downstream so the unwound rows are smaller. Guarded by the `enable_project_pushup_before_unwind_with_replace_root` feature flag, disabled by default while pending stabilization. *[Perf]*

<!-- changelog v1.4-0 slot 3 -->
* Fix `$dateFromString` dropping leading zeros from milliseconds (for example parsing `.005` and `.05` as 500 ms instead of 5 ms and 50 ms), which also made `$dateToString` output fail to round-trip. *[Bugfix]*([#854](https://github.com/documentdb/documentdb/issues/854))

<!-- changelog v1.4-0 slot 4 -->

<!-- changelog v1.4-0 slot 5 -->
* Reduce posting-tree insert CPU with fixed 125-posting checkpoint spacing, an implicit page-start seek point, and write-start bookmark selection for TID and alternative ordering across page creation, splits, vacuum, and inserts, including lazy conversion of existing pages, controlled by `documentdb_rum.enable_optimized_item_indexes_update` with the original rebuild when disabled, preserving the on-disk format; add raw-page and index/block checkpoint inspectors for diagnostics. *[Perf]*
* Add a `server_status` command that accepts gateway identity in a separate BSON document, reports `process: "mongod"` and the current time from the backend, and preserves diagnostic sections and section toggles, using the last value for repeated opt-in toggles; expose binary-version diagnostics in an opt-in `documentdb` section with an augmentation hook; make the gateway command always available. *[Feature]*
* Harden gateway authentication input handling: reject SASL SCRAM payloads with duplicate attributes, an empty username or nonce, or a non-ASCII GS2 header, and reject messages between the 250,000-byte pre-authentication limit and the maximum message size with `BadValue` from the wire header without reading the body, including after authentication expires on an idle connection. *[Bugfix]*

<!-- changelog v1.4-0 slot 6 -->
* Add the default-off, hidden test setting `documentdb.enable_physical_sparse_indexes` to persist the physical sparse option on newly created sparse composite indexes. *[Feature]*

<!-- changelog v1.4-0 slot 7 -->
* Add an extended-RUM `int4_ops` operator class for integer equality and range predicates, including attached integer ordering. *[Feature]*
* Use forward-only persisted cursors by default, avoiding backward scans by saving the fetched but unreturned document for the next `getMore`. Controlled by `documentdb.enable_forward_only_persisted_cursors`. Reject retries after a persisted portal page fails in either scroll mode, rather than resume past discarded results. *[Refactor]*

<!-- changelog v1.4-0 slot 8 -->
* Support dynamic cursors for sharded finds and aggregation pipelines with shard-key equality, controlled by the default-off `documentdb.enable_dynamic_cursors_on_shard_key_equals` setting and requiring dynamic cursors to be enabled. Aggregation requires equality in consecutive leading `$match` stages and excludes joins, unions, and other multi-collection stages. Indexed sorts stream when their order can be pushed into the index; other sorts use remote file cursors. GetMore revalidates eligibility and the original routing hash before resuming. Count successful first-page dispatches, including exhausted cursors, with `cursor_dynamic_shard_key_equality`. Queries without eligible shard-key equality retain their existing cursor behavior. *[Feature]*

<!-- changelog v1.4-0 slot 9 -->
* Reuse resolved index IDs during hint planning behind `documentdb.use_index_hints_v2`, preserving selective bounds for copied index-only paths, with strict no-fallback testing through `documentdb.force_use_index_hints_v2`. *[Feature]*

<!-- changelog v1.4-0 slot 10 -->

<!-- changelog v1.4-0 slot 11 -->

<!-- changelog v1.4-0 slot 12 -->

<!-- changelog v1.4-0 slot 13 -->
* Reuse each candidate document's detoasted BSON across dynamic-cursor residual filters and projection, controlled by the default-off `documentdb.enable_dynamic_cursor_shared_detoast` setting, and report logical scan filters and `sharedMaterialize` in query-planner output while preserving existing examined-key totals and retaining child scan statistics on synthetic IXSCAN stages. *[Perf]*
* Enforce streaming worker-page byte limits for projected BSON documents, including `$project`, `$addFields`, and find projections. *[Bugfix]*

<!-- changelog v1.4-0 slot 14 -->
* Honor stored index collation when comparing index terms, independently of planner feature settings. Rebuild collated indexes built or updated while `documentdb.enableCollationWithNonUniqueOrderedIndexes` was off. *[Bugfix]*

<!-- changelog v1.4-0 slot 15 -->

<!-- changelog v1.4-0 slot 16 -->
* Use file-based persisted cursors by default for all persisted cursors, including sharded, view, and collection-agnostic fallbacks, when dynamic cursors are enabled, honoring `documentdb.use_file_based_persisted_dynamic_cursors` while preserving streaming queries and the legacy storage setting when dynamic cursors are disabled. *[Bugfix]*

* Fix queries that hint an index created with an explicit `sparse: false` skipping documents that lack the indexed field. *[Bugfix]*
* Report node-wide base backup progress in `currentOp` under `basebackup`, including `phase`, `backup_total`, and `backup_streamed`, without PID-derived identifiers. *[Feature]*
* Increase the default file-based cursor expiry from one minute to ten minutes, while preserving explicit expiry overrides. *[Bugfix]*
* Update the gateway and retained Nacelle workspace to `0.4.0-rc.2`, preserving connection admission, wire framing, request telemetry, and silent completion of one-way requests on framework failures. *[Refactor]*
* Allow extensions loaded through `shared_preload_libraries` to register their own top-level index options. *[Feature]*
* Avoid redundant shard-key scans and filters using the planner-only `shard_key_qual` marker, while preserving primary-key ordering, index-only scans, and cursor continuation. Controlled by the default-on `documentdb.enable_sharded_qual_planner_optimization` setting. *[Refactor]*
* Honor `killAnyCursor` for cross-user cursor termination while retaining owner-scoped cursor continuation and ordinary-user termination; match killed cursors by id regardless of the named namespace, reclaim owned cursors before looking up privileges for the remaining ids, always look up privileges for unowned ids so response timing does not reveal other users' cursors, and match unresolved ids across owners with a single cursor-store scan only after authorization. *[Bugfix]*
* Retire `emitEnableOrderedIndexFalseInResponse`, `track_index_only_scan_find_candidate`, `enable_existential_null_array_match`, `enableGroupByCompoundIdIndexPushdown`, `enableDistinctCustomScan`, and `enableWriteDocumentsInRepath`, retaining explicit unordered-index metadata, covered-projection candidate diagnostics, existential null matching across arrays, compound-key grouping pushdown, distinct skip scans, and repathed documents; defer `enableNewNamespaceValidation` retirement by one release to preserve existing explicit opt-outs; and defer planned enablement of the RUM projection wrapper, early cursor index-lock release, array planner statistics, scalar-aggregate index pushdown, dead index-item support, persisted-cursor match subquery pushdown, and distinct multikey sort pushdown. *[Refactor]*
* Preserve remaining results when a dynamic cursor scans a secondary index backward and its saved, unemitted boundary key is deleted between pages. *[Bugfix]*
* Support ordered secondary-index streaming cursors on non-multikey indexes, including equality and `$in` pagination, controlled by the default-off `documentdb.enable_index_scan_on_streaming_cursors` setting. When planner statistics or the composite-index planner are enabled, cost cursor markers as non-filtering with negligible per-tuple overhead. *[Feature]*
* Add the default-off `documentdb.enable_delete_many_worker_pushdown` setting to execute sharded `deleteMany` requests on workers and aggregate their deleted counts. *[Perf]*
* Execute `$merge` for collectionless aggregation pipelines such as `$documents`, and for missing named sources with input supplied by `$unionWith`, instead of returning the input documents without writing them to the target collection. Preserve these writes for database-colocated targets with no collection input and support storage-backed inputs. Permit read-write-any-database roles to use both blob source stages. Add the default-on `enable_dollar_merge_on_agnostic_sources` feature flag to control independent-source writes. *[Bugfix]*
* Run cursor cleanup through its dedicated background-worker entry point, with independently gated recovery cleanup and default-off primary ownership through `documentdb.enable_cursor_cleanup_background` when the promotion barrier is enabled. Retain the scheduled cleanup entry point for fallback. *[Refactor]*
* Report collection autovacuum and autoanalyze workers in `currentOp` as `autocompact`, including maintenance progress even when application-name filtering is enabled. *[Feature]*
* Use Generic WAL for built-in-rmgr RUM entry inserts when GIN WAL consistency checking is enabled, preventing false GIN consistency failures caused by unlogged hints. Normal optimized inserts continue to use GIN WAL. *[Bugfix]*
* Skip page-reuse WAL for unlogged and temporary RUM indexes, avoiding unnecessary recovery-conflict cancellations of unrelated standby readers. *[Bugfix]*
* Build schema-validated general-match multi-document updates with native query trees when `documentdb.enable_update_query_ast` is enabled, preserving strict, moderate, and bypass behavior. *[Refactor]*
* Let the native planner generate and cost eligible composite index-only scans, including parallel scans, through a planner support marker, while preserving sample-scan eligibility, covered ordered-merge scans, and unfiltered primary-key index-only scans. Controlled by the default-on `documentdb.enable_native_planner_index_only_scan` setting. *[Perf]*
* Add the default-off `documentdb_rum.enable_single_pass_deferred_leaf_delete` setting, which makes single-pass RUM vacuum delete an emptied posting-tree leaf only after vacuuming its right sibling. The delete rewrites that sibling's left link, so deleting first can log a full-page image of the sibling while its dead items are still on it. This reduces WAL volume for range deletes without changing which pages are reclaimed. *[Perf]*
* Support `$collStats.queryExecStats` with grouped collection and index scan counters and independent `$collStats.compactStats` with `lastCompact` and `lastCompactStats` timestamps per shard for the latest manual or automatic maintenance, skipping workers without compact statistics. Add sampled raw sizes for `avgObjSize` and `size` plus `avgObjSizeStored`, controlled by the default-on `documentdb.enable_avg_size_from_sample` setting. *[Feature]*
* Include extended-statistics counts for analyze and dead-tuple and index-vacuum counts for vacuum in current operation maintenance progress. *[Feature]*
* Retire `enableDistinctScanForGroupFirst` and `enableGroupByDistinctScan`, retaining distinct-scan optimization for eligible `$group` pipelines with only `$first` accumulators or no accumulators. *[Refactor]*
* Retire `enableVectorCompressionHalf` and `enableVectorCompressionPQ`, retaining always-on support for half and pq vector index compression *[Refactor]*
* Retire `enableVectorCalculateDefaultSearchParam`, retaining always-on calculation of default nProbes/efSearch from the estimated row count. *[Refactor]*
* Add `bson_to_bson_external(bson)` for measuring dictionary-free Zstandard compression with `pg_column_size`, returning a `bson_external` value with BSON round-trip conversion and text/binary I/O. Readers also accept flag-0 uncompressed BSON payloads. Binary I/O preserves flag-prefixed encoded bytes without the PostgreSQL varlena header and validates them on receive; text I/O uses uncompressed BSON representations. The conversion UDF and text input always compress at the default Zstandard level; small documents can grow. Existing collection storage is unchanged. *[Feature]*
* Reclaim dead postings during index insertion to avoid posting-list promotion and entry-page splits, controlled by the default-off `documentdb_rum.enable_insert_time_posting_list_reclaim` and `documentdb_rum.enable_insert_time_deletion` settings. *[Perf]*
* Report a node that cannot accept a connection during `collStats`, `count` without a query, `dbStats`, `$indexStats`, and `currentOp` as a connection failure (SQLSTATE `08006`) instead of an internal error. *[Bugfix]*
* Fix `getMore` failing with an internal error when an aggregation pipeline has `$match` after `$project` and dynamic cursors are enabled, but the query falls back to a streaming cursor (for example, on a sharded collection). *[Bugfix]*
* Select and lock general-match single-document update candidates, including on schema-validated collections, with shared native query builders when `documentdb.enable_update_query_ast` is enabled, preserving the optimized ID-only path. *[Refactor]*
* Fix the gateway rejecting legacy `OP_QUERY` commands wrapped in `$query` with `CommandNotFound`. The gateway now runs the wrapped command, validates and preserves an outer `$readPreference`, and rejects ambiguous wrapper fields. *[Bugfix]*
* Recognize the all-lowercase spelling of mixed-case command names, such as `getlasterror`, as legacy clients send them. Unsupported commands report `CommandNotSupported` instead of `CommandNotFound` for those spellings, and `listindexes`, `dropindexes`, `shardcollection`, `reshardcollection`, and `unshardcollection` name their collection. `collstats` reports that the `collStats` field is missing. *[Bugfix]*
* Support the legacy `deleteIndexes` command as an alias for `dropIndexes` in the gateway. *[Feature]*
* Report the documented wire-protocol error codes for malformed `OP_MSG` frames in the gateway instead of `BadValue` or an internal error: `InvalidBSON` (22) for a document whose bytes or length field are malformed, `Location40432` for an unknown section kind, `Overflow` (15) for a document sequence header that does not fit the message, and `Location40587` for a message without a body section. *[Bugfix]*
* Fix the gateway's `explain` panicking when an index or runtime filter value shown in the plan is larger than 100 KB, such as a long `$in` list. *[Bugfix]*

### documentdb v1.3-0 (Unreleased) ###
* Accept nonzero `readConcern.afterClusterTime` timestamp values for request-shape compatibility without enforcing causal visibility, while retaining read-concern validation enabled by default, and treat a null `readConcern` as omitted with validation on or off. *[Bugfix]*
* Enable single-pass posting-tree vacuum by default. Set `documentdb_rum.enable_single_pass_posting_tree_vacuum = off` to retain the two-pass pruning path. *[Perf]*
* Report physical heap-block and tuple progress during unique-index validation through `currentOp`, including `collMod` and background unique-index builds. Keep background validation visible with application-name filtering and identify its collection and index. *[Feature]*
* End a dynamic cursor's `getMore` with a query-plan-killed error when its collection was dropped and created again, or another collection was renamed onto its name, after the previous page. Such a `getMore` previously resumed in the new collection's table at the old position, returning its documents or crashing the server process. *[Bugfix]*
* Preserve PostgreSQL 18 disabled-node counts through custom scan wrappers so planner scan preferences remain effective. *[Bugfix]*
* Cache index names within extended PostgreSQL explain callbacks and report estimated document counts and all-visible heap-page fractions independently of namespace reporting, preserving these statistics through plan copying and serialization. Expose the statistics as `collectionPlannerStatistics` on gateway query-planner stages. Statistics reporting is controlled by `documentdb.enable_explain_scan_relation_stats`. *[Perf/Bugfix]*
* Turn on `documentdb.enableCompactVacuumFull` by default, so `compact` with `mode: "full"` runs VACUUM FULL. `compact` with no mode still runs a regular, non-blocking VACUUM. *[Feature]*
* Avoid repeated evaluation of computed input across group keys and accumulators when `documentdb.enable_subquery_pushdown_for_group` is enabled. *[Bugfix]*
* Retry a failed batch-insert group one document at a time only once when a document fails validation before the group insert runs (for example schema validation, an invalid `_id`, or an invalid shard key value), instead of retrying the group again after every document up to the failing one. Controlled by the default-on `documentdb.enable_batch_insert_retry_end_index_fix` setting. *[Bugfix]*
* Convert supported insert and update errors to wire-protocol codes, including batched inserts, controlled by the default-on `documentdb.enable_write_error_code_conversion` setting. *[Feature]*
* Release transient insert and update processing memory after each subtransaction instead of retaining it for the full request. *[Bugfix]*
* Enable dynamic cursors by default. Set `documentdb.enableDynamicCursors = off` to retain the non-dynamic cursor path. *[Feature]*
* Enable optional shard-key terms for supported unique indexes and global per-path index metadata tracking by default for newly created indexes. Metadata-tracked indexes reject parallel arrays by default. Existing index definitions are unchanged. *[Perf]*
* Preserve full-value rechecks for truncated metadata-tracked index terms, and require metadata-write support before enabling tracking on new indexes. *[Bugfix]*
* Preserve correlated multi-key predicate and sort semantics when selecting index-only scans and sort pushdown, safely merge scalar `$elemMatch` bounds on non-leading index paths, and avoid dereferencing exhausted ordered-scan state during distinct re-seeks. *[Bugfix]*
* Track cursor-deletion usage with the `command_kill_cursors` feature counter, counting once per non-null cursor ID. *[Feature]*
* Preserve inclusive and exclusive boundaries when pushing constant-first or variable-first `$expr` comparisons to ordered indexes. *[Bugfix]*
* Hide reserved login-role names from `usersInfo` and `admin.system.users` while preserving customer users and their public role names, including prefixed customer users when prefix enforcement is disabled. *[Bugfix]*
* **Breaking change:** The gateway's shipped `SetupConfiguration.json` no longer sets `TelemetryOptions.Metrics` or `TelemetryOptions.Tracing`, so `OTEL_*` environment variables such as `OTEL_METRICS_ENABLED`, `OTEL_TRACES_ENABLED`, and `OTEL_EXPORTER_OTLP_ENDPOINT` now configure telemetry for gateways that use that file. Defaults are unchanged when those variables are unset. To keep telemetry off regardless of the environment, set `TelemetryOptions.Metrics.Enabled` and `TelemetryOptions.Tracing.Enabled` to `false`. *[Feature]*
* Publish gateway backend connection pool metrics and backend connection creation outcomes over OpenTelemetry, record `docdb.gateway.operation.duration` with explicit bucket boundaries, and let documentdb-local `--enable-telemetry true` enable gateway OTLP metrics. *[Feature]*
* Add the default-off `documentdb.enable_insert_worker_pushdown` setting to push remote single-document and batch inserts to `insert_worker` when document compression is disabled. Inserts are still pushed down whenever document compression is enabled. *[Feature]*
* Wake the waiting background index builder when queued requests commit, avoiding a wait for the next scheduled run. Only task 1 waits for notifications; other tasks drain available work and exit when idle. Release collection locks before idle checks and limit each invocation's wait to the remaining scheduling interval. Refresh catalog lookups after physical builds so reindex retries find the rebuilt index. Controlled by the default-on `documentdb.enable_background_index_build_notify` setting. *[Bugfix]* ([#798](https://github.com/documentdb/documentdb/issues/798))
* Derive tight index bounds for regex prefixes anchored with `\A`, including in multiline mode, retain mandatory prefixes before `?` and `*` quantifiers even when separated by inline comments or ignored quoting markers, and preserve matches when counted repetitions or alternation, including after control escapes, prevent safe prefix bounds. *[Bugfix]* ([#806](https://github.com/documentdb/documentdb/issues/806))
* Gate full-scan cost and selectivity overrides on collection planner statistics or the composite-index planner, preserving legacy estimates otherwise. *[Bugfix]*
* Skip posting-tree root cleanup locks for empty boundary leaves during targeted and cleanup vacuum pruning, while preserving empty-tree accounting. *[Perf]*
* Push sort and group ordering down to a non-leading dotted path of a composite index that shares a common sub-path when the index is not multi-key. Controlled by the default-on `documentdb.enable_reduced_correlated_non_multikey_order_by` setting. *[Perf]*
* Retire `enable_min_max_skip_null_values` and `enableSortPushToAccumulatorWithPrefix`, retaining null-skipping for `$min`/`$max` accumulators and prefix-based sort pushdown into group accumulators. *[Refactor]*
* Prevent a backend crash from out-of-bounds reads when a composite index scan with more scan keys than index paths, such as a large `$all` on an array field, falls back to an ordered scan. *[Bugfix]*
* Reuse constant sort specifications and collation options across rows when producing index sort keys. *[Perf]*
* Prevent high-key optimization from ending compound-index scans early when a range predicate precedes a suffix filter. *[Bugfix]*
* Prevent high-key optimization from skipping page-level filter checks when an `$exists` predicate is combined with other predicates (such as `$mod`, `$ne`, or `$nin`) on the same indexed path. *[Bugfix]*
* Prevent lock-upgrade deadlocks during concurrent collection creation with pre-image or update-description options, and preserve pre-image replica identity when sharding, resharding, redistributing, or unsharding collections. *[Bugfix]*
* Build text indexes specified with the `{ _fts: "text", _ftsx: 1 }` key format as text indexes when ordered indexes are enabled by default, so `$text` queries work on them. *[Bugfix]*
* Preserve ordered `_id` scan candidates and range bounds when filters are present, and enable cost-time ordering when collection or native btree statistics are enabled. Controlled by the default-on `documentdb.enable_btree_order_by_with_filters` and `documentdb.enable_order_by_id_on_cost_function_with_stats` settings. *[Bugfix]*
* Preserve released schema definitions when introducing the change-stream heartbeat task. *[Bugfix]* (work item 5713030)
* Retire `skip_legacy_id_index_stats_check` and always read planner-statistics enablement from collection options instead of legacy index metadata. *[Refactor]*
* Support create collection with collation on unsharded collections when `documentdb.enable_collation_with_create_collection` is enabled. *[Feature]*
* Preserve MinKey lower-bound predicates during native range selectivity estimation so sparse existence predicates retain their custom selectivity. *[Bugfix]*
* Apply native range selectivity to ordered-index traversal boundaries as well as returned-row estimates, without treating trailing filters as traversal bounds. *[Bugfix]*
* Reject `dropUser` and `updateUser` user names of 64 bytes or more before PostgreSQL truncates them, so an overlong name can no longer drop or modify an existing user whose name is its 63-byte prefix (#734). *[Bugfix]*
* Enable index-only scans for find queries with projections by default (`documentdb.enableIndexOnlyScanForFindProject`), and add a hook so hosting extensions can decide the default per cluster. *[Perf]*
* Mark composite indexes as multi-key when an indexed path holds an empty array, even without per-path multi-key tracking, so index-only count, group, and find queries no longer drop documents with empty arrays on array range filters. Existing indexes are marked when an empty array is next inserted or updated; rebuild existing indexes that already contain empty arrays to apply the fix. Controlled for non-wildcard indexes by the default-on `documentdb.enable_empty_array_multi_key_marking` setting, tracked by the `index_empty_array_marked_multi_key` feature counter, and the index-level flag of a composite non-wildcard index can be cleared with the `documentdb_extended_rum_repair_unset_multi_key_status` C entry point in `pg_documentdb_extended_rum` (no SQL function is installed). The repair rejects wildcard, per-path tracked, invalid, and not-ready indexes, and calls that are not in their own transaction; clear the flag only after all array values (empty or not) on the indexed paths are removed and committed, otherwise queries can return wrong results; reindex is the fallback. *[Bugfix]*
* Support collation when deduplicating `$group` `$addToSet` values, preserving their original representation and applying parsed collation metadata consistently during hashing and comparison. *[Feature]*

### documentdb v1.2-0 (November 12, 2026) ###
* Use PostgreSQL `date_bin` for `$dateTrunc` with `unit: "day"`, preserving exact calendar days, reference-aligned bins, and timezone boundaries. Reject strides and results outside PostgreSQL's supported range. Controlled by the default-on `documentdb.enable_date_trunc_day_with_pg_bin` setting; turn it off to restore legacy interval-based behavior. *[Bugfix]*
* Restrict access to the change-stream heartbeat task and skip heartbeat WAL emission during read-only transactions or disk-full read-only mode. *[Bugfix]* (work item 5713030)
* Bound timestamp-based change-stream startup scans by the configured archive-segment download limit. *[Bugfix]* (work item 5713030)
* Skip parallel scan plans for dynamic cursor queries without collection planner statistics by default, controlled by `documentdb.enable_skip_parallel_plans_without_stats`. *[Bugfix]*
* Reject dynamic streaming paths early for `$unionWith` and SQL set operations so persistent cursors retain selective scan alternatives. *[Bugfix]*
* Compress eligible remote single-document and batch inserts on the shard before storing them, preserving every document in partial batches and accurate insert counts. *[Bugfix]*
* Apply the configured inline document compression threshold to multi-document updates. *[Bugfix]*
* Enforce null/missing conflicts in descending unique indexes by starting conflict probes at the correct bound, including compound keys and collated indexes. Controlled by the default-on `documentdb.enable_unique_null_missing_semantics` setting. *[Bugfix]*
* Filter the full internal RBAC role-name prefix from client-facing role metadata. *[Bugfix]* (PR 2319746)
* Estimate direct equality, range, and regular-expression children and pushed index bounds for `$elemMatch` from per-path statistics instead of using a fixed fallback. Controlled by the default-on `documentdb.enable_elem_match_selectivity_from_stats` setting, with compound-index selection regression coverage. *[Bugfix/Perf]* ([#405](https://github.com/documentdb/documentdb/issues/405))
* Reject collation-aware values that require truncation on both writes and indexed reads by default through the `documentdb.fail_on_collated_index_term_truncation` feature flag. *[Bugfix]* (work item 5643482)
* Reject passwords that fail SASLprep in `createUser` and `updateUser` before creating or changing native users. *[Bugfix]* ([#765](https://github.com/documentdb/documentdb/issues/765))
* Reuse prepared statements for delete worker dispatch when the default-off `documentdb.enable_delete_worker_plan_cache` setting is enabled. *[Perf]*
* Estimate the inner side of a `$lookup` join from collected statistics instead of a fixed fallback selectivity, so an index on the `foreignField` is costed correctly. Controlled by the default-on `documentdb.enable_lookup_join_selectivity_from_stats` setting. *[Perf]*
* Support `timestamptz` values in `bson_build_document`, writing them as BSON dates with millisecond precision. *[Feature]*
* Allow scalar leading-key distinct pushdown on multikey reduced-correlated indexes when `documentdb.enable_distinct_multi_key_sort_pushdown` is enabled. *[Perf]*
* Support explicit command collation for `findAndModify`. *[Feature]*
* Allow `_id` support-function predicates to prove eligible partial RUM index filters when `documentdb.enable_support_function_id_pushdown` is enabled, with the default-on `documentdb.enable_support_object_id_function_pfe_pushdown` setting independently controlling partial-index implication. *[Bugfix/Perf]*
* Apply find, count, and distinct command stages after a view's terminal aggregation stage, preventing grouped views from producing invalid aggregate plans. *[Bugfix]*

### documentdb v1.1-0 (November 12, 2026) [Release skipped] ###
* The v1.1-0 release was skipped; these changes were included in v1.2-0.
* Remove gateway SQLCommenter injection and its build feature while preserving gateway spans and incoming trace context. *[Refactor]*
* Preserve backward-compatible `connectionStatus` role reporting through PostgreSQL membership catalogs, filter helper roles, and emit each client-facing role once. *[Bugfix]* (PR 2319746)
* Return supported built-in role definitions from `rolesInfo`, restricting each definition to callers that inherit the role or can view all roles, and preserve built-in memberships alongside custom roles in `usersInfo` and `connectionStatus`. *[Bugfix]*
* Add a default-on `documentdb.enable_full_scan_cost_and_selectivity` setting to control full-scan planner estimates and synthetic execution cost. *[Perf]*
* Allow `collMod` to rename an index when its key pattern and current name both match the catalog entry. *[Feature]*
* Preserve `admin.system.users` system-catalog permission checks while filtering memberships to catalog-backed custom roles. *[Bugfix]*
* Return custom-role metadata from `admin.system.roles` in `rolesInfo` and from `admin.system.users` in `usersInfo` and `connectionStatus`. Admin- and root-role users can list or inspect every catalog role, while other users can list or inspect roles they inherit directly or transitively; built-in roles remain excluded. *[Bugfix]*
* Extend subquery pushdown of `$match` on computed fields to queries using persisted cursors (previously only applied when dynamic cursors were enabled). Guarded by `enable_subquery_pushdown_for_match_on_persisted_cursors` feature flag, disabled by default while pending stabilization. *[Perf]*
* Derive `$merge` target permissions from its configured actions instead of unconditionally requiring read, insert, and update, and avoid requiring update permission for `$out`'s insert-only query. *[Bugfix]*
* Preserve UTF-8 string boundaries in trim expressions and string-to-binData conversions. *[Bugfix]*
* Limit result string size for `$concat`. *[Bugfix]*
* Reject non-string values resolved by `$meta` before accessing string data. *[Bugfix]*
* Prevent backend crashes and incorrect results when a correlated `$lookup` rescans a `$densify` stage using full bounds, including scans stopped early by a downstream `$limit`. Release copied partition keys, projection trees, and date intervals between scans to reduce peak query memory. *[Bugfix]*
* Allow unfiltered `$sample` queries to be pushed down to a `Sample Scan` when a dynamic cursor marker is present. Guarded by the `enable_sample_scan_pushdown_for_dynamic_cursor` feature flag. *[Bugfix/Perf]*
* Treat an explicit `simple` collation as no collation, emitting no collation tag so it uses binary comparison on every query and index path. *[Bugfix]*
* Preserve sorting and grouping results when a null equality lies between compound-index sort keys. *[Bugfix]*
* Prevent low-fill-factor rightmost RUM leaf splits from overflowing the right page when large index terms leave too little space under the requested split target. *[Bugfix]*
* Retire the `enableSkipDottedFieldIndexTerms` feature flag and always skip index terms for non-array fields with dotted names. *[Refactor]*
* Reclassify `isNativeAuthEnabled` as a long-term system configuration without changing its behavior or runtime name. *[Refactor]*
* Retire the `enable_ordered_operator_scans` feature flag and retain ordered operator scans unconditionally. *[Refactor]*
* Enable order-by pushdown for `$group` over multi-key composite ordered indexes by default when per-path metadata proves the grouped and ordered columns are scalar. *[Perf]*
* Generate single bound for $nin and use an HTAB for index recheck for ordered indexes. *[Perf]*
* Enable the field-pruning `$project` injection before `$unwind` (the `enableProjectPushUpBeforeUnwindWithGroup` feature flag) by default now that it has stabilized. *[Perf]*
* Fall back to a logical posting-tree sweep when inline RUM vacuum observes a concurrent root split, ensuring dead TIDs are removed from leaves allocated behind the disk-order cursor. *[Bugfix]*
* Support collation with `distinct` command *[Feature]*
* Apply per-update collation when selecting documents and evaluating comparison-sensitive update effects, including single-document, multi-document, and upsert paths. *[Feature]*
* Prevent a backend crash by rejecting `$documents` directly inside a `$facet` sub-pipeline. *[Bugfix]*
* Enforce `$facet` restrictions on `$collStats`, `$facet`, `$geoNear`, `$indexStats`, and `$planCacheStats` in nested `$lookup` and `$unionWith` pipelines while preserving parent-stage validation and valid collectionless pipelines. *[Bugfix]*
* Reclaim orphaned empty RUM posting-tree leaves during vacuum cleanup when bulk deletion is skipped because the heap has no new dead tuples, and keep planner statistics consistent with entry-page and posting-page pruning. Guarded by the default-off `documentdb_rum.enable_vacuum_cleanup_posting_tree_pruning` setting. *[Bugfix/Perf]*
* Reduce lock-manager pressure for dynamic cursor queries on heavily indexed collections by releasing planner-acquired `AccessShareLock`s for indexes not referenced by the final streamable plan immediately after planning. Guarded by the default-off `documentdb.enable_dynamic_cursor_early_index_lock_release` setting. *[Perf]*

### documentdb v1.0-0 (October 19, 2026) ###
* Release executable memory allocated for PCRE2 JIT-compiled regular expressions when their memory context resets. *[Bugfix]* (work item 5530914)
* Prevent RUM vacuum from processing internal entry-tree and posting-tree roots as leaf pages after concurrent root splits. *[Bugfix]*
* Restore vacuum cost delays and interrupt handling between RUM posting-tree leaf pages. *[Bugfix]*
* Keep background index callers waiting after retryable failures, and report an error only after the request becomes terminal. *[Bugfix]*
* Promote overflowing 64-bit integer intermediate products to double in covariance and standard-deviation accumulators instead of reporting an internal calculation error. *[Bugfix]*
* Fix a backend crash when `$getField`, `$setField` or `$unsetField` were given an `input` document that constant-folds to a system variable, such as `{ "$redact": { "$getField": { "field": "f", "input": { "f": "$$PRUNE" } } } }`. The parse-time null-check evaluated the input without a lifetime tracker, so materializing a non-inline result dereferenced a null pointer and terminated the backend. *[Bugfix]*
* Fix a lock-upgrade deadlock between two overlapping non-concurrent `dropIndexes` on the same collection by acquiring the final `AccessExclusiveLock` on the collection table up front instead of upgrading from `AccessShareLock`. *[Bugfix]*
* Fix `$near`, `$nearSphere` and `$geoNear` failing with an internal wrong-order error on a `2dsphere` index. The index bound is derived from bounding boxes while the ordering is rechecked with an exact spherical distance, and the two disagree by a sub-micrometre amount for locations that are nearly coincident or that use longitude -180, which violated the ordering guarantee the scan relies on. The index bound now carries a small allowance so it stays a true lower bound. *[Bugfix]*
* Allow `collMod` to convert an eligible existing single-field index into a TTL index when selected by name or key pattern. *[Bugfix]*
* Allow nested `$lookup` stages to run after the parent equality join so enrichment applies only to matched foreign documents. Guarded by the default-off `documentdb.force_nested_lookup_pipeline_after_join` setting; unsupported query shapes may fail when it is enabled. *[Perf]*
* Support collation with the `$stdDevPop`, `$stdDevSamp`, `$median` and `$percentile` `$group` accumulators. They only do arithmetic, so the collation is applied when their input expression is evaluated. *[Feature]*
* Prevent index-only scans on collated indexes for all field-consuming projection and aggregation targets, while preserving them for constant-only targets such as `$count`. *[Bugfix]*
* Enable targeted posting-tree pruning by default so vacuum takes brief posting-tree root cleanup locks for individual deletion attempts instead of holding one root lock across an entire pruning traversal. *[Perf]*
* Enable RUM empty entry-leaf page pruning (`documentdb_rum.prune_rum_empty_pages`) by default. *[Perf]*
* Apply collation to the symbol BSON type, so symbols compare and hash like the equivalent string under the active collation. *[Feature]*
* Fix collation-aware hashing and index term generation for code with scope. *[Bugfix]*
* Support collation with `count` command *[Feature]*
* Persist and manage custom roles through the data plane: `createRole`/`dropRole`/`rolesInfo` are backed by the roles catalog (keyed by role name). Guarded by `documentdb.enableRoleCrud` feature flag, disabled by default. *[Feature]*
* Report `compact`'s `bytesFreed` as the measured reduction in on-disk size across the VACUUM instead of a statistics-based bloat estimate, and stop running the expensive bloat estimate query when no `freeSpaceTargetMB` was requested. *[Bugfix/Perf]*

### documentdb v0.117-0 (September 10, 2026) ###
* Keep let-only single-document update selection stable when a cached candidate plan switches to generic execution. *[Bugfix]*
* Reject embedded null characters in command namespaces when `documentdb.enable_null_collection_validation` is enabled. *[Bugfix]*
* Reject NaN `$bucketAuto` group values when `granularity` is specified instead of reporting an internal preferred-number-series error. *[Bugfix]*
* Estimate `_id` btree range and prefix filters as a merged range instead of multiplying the lower/upper bounds as independent clauses, fixing large mid-range selectivity overestimates. Engages when per-collection planner statistics exist for the relation, or when `enableBsonSelectivityFromBtreeStats` is set, and the required operators are available in the installed schema. *[Bugfix/Perf]*
* Fix a backend crash when the with-expr `$min`, `$max`, `$first`, and `$last` accumulators ran under a parallel partial-aggregation plan: their transition state embeds pointers only valid in the process that built it, which became dangling when PostgreSQL copied the raw state across a parallel worker boundary. These accumulators are now declared parallel-unsafe, and parallel-safe internal-state variants (`bson*withexprinternal`) were added that transfer their state via serialize/deserialize functions. *[Bugfix]*
* Ignore null and missing values in `$mergeObjects` accumulators, returning an empty object when a group has no object inputs instead of reporting an internal input-format error or leaking an empty field. *[Bugfix]*
* Reclaim posting-tree leaf pages that were emptied by an earlier vacuum cycle but remained linked after structural pruning could not proceed or was disabled. Posting-tree cleanup previously reported only leaves emptied during the current cycle, so an already-empty leaf could not trigger another pruning attempt unless a different leaf also became empty. Single-pass vacuum now retries the leaf inline, while targeted and full-scan vacuum use it to trigger their second pruning pass. Applies to the existing `documentdb_rum.enable_single_pass_posting_tree_vacuum` and `documentdb_rum.enable_targeted_posting_tree_pruning` paths, as well as the default full-scan path. *[Bugfix/Perf]*
* Preserve the full 64-bit range for `$push` `$slice` and `$position` modifiers, avoiding overflow and invalid array bounds for extreme long values. *[Bugfix]*
* Fix nested geospatial predicates and prevent output stages from writing root-pruned documents. *[Bugfix]*
* Clamp numeric command options before storing int32 values, preventing metadata constraint violations in `collMod` and divide-by-zero failures in `$collStats`. *[Bugfix]*
* Preserve the remainder of a worker-owned RUM entry page when advancing ordered scan entries, and apply scalar-array skip bounds within parallel-owned pages without bypassing shared page assignment. *[Bugfix/Perf]*
* Prevent vacuum page deletion from removing either half of an incomplete RUM split, preserving the state needed to install the missing parent downlink. *[Bugfix]*
* Enable index scan for scalar `$group` aggregates with a constant `_id` (e.g. `{ _id: null, total: { $sum: "$a" } }`) by hinting a covering index from simple `"$field"` accumulator references. Guarded by `documentdb.enable_scalar_aggregate_index_pushdown`, disabled by default; the accumulator path collection can be independently disabled via `documentdb.enable_scalar_aggregate_accumulator_path_collection`. *[Perf]*
* Default the RUM index library (`documentdb.rum_library_load_option`) to `require_documentdb_extended_rum` on all supported PostgreSQL versions, instead of only on PG 18+. The option can still be set to `none` to opt out. *[Refactor]*
* Extend the field-pruning `$project` injection before `$unwind` to pipelines with multiple `$unwind` stages (previously a second `$unwind` disabled the optimization); the injected projection now unions the top-level fields consumed by every `$unwind`, `$match`, and the terminal `$group` in the window. Still guarded by the `enableProjectPushUpBeforeUnwindWithGroup` feature flag. *[Perf]*
* Prefer an equality `$elemMatch` owner when multiple predicates constrain the leading reduced-correlated composite-index path, retaining its same-element secondary bounds while runtime-rechecking competing owners. A default-off first-owner fallback for predicates without a leading equality is available through `documentdb.enable_composite_reduced_correlated_first_owner_fallback`. *[Bugfix/Perf]*
* Make the `$max`, `$min`, `$maxN`, and `$minN` expressions collation-aware, and align `$maxN`/`$minN` equal-value selection with the documented tie semantics. *[Feature/Bugfix]*
* Support collation with $group keys *[Feature|Bugfix]*
* Prevent index-only scans from reading field values from collated indexes, whose shared entries cannot reconstruct each row's stored values. *[Bugfix]*
* Refactor Gateway telemetry and metrics to be provider neutral *[Refactor]*

### documentdb v0.116-0 (August 20, 2026) ###
* Rename the `$sample` EXPLAIN metric `Sample Heap Skips` to `Sample Heap Fetches`. *[Refactor]*
* Enable pushing suffix sort keys into the accumulator in `$sortGroup` when group-by keys form a non-dotted prefix of the sort keys by default (`enableSortPushToAccumulatorWithPrefix`). *[Perf]*
* Fix `$sample` size coercion and validation to be wire protocol compatible. *[Bugfix]*
* Harden feature-flagged RUM empty entry-leaf page pruning (`documentdb_rum.prune_rum_empty_pages`): revalidate that the left/right siblings still bracket the target after re-locking (a concurrent left-sibling split could otherwise drop pages from the leaf chain), zero the retained high-key tuple's posting-tree pointer as intended, and acquire posting-tree root cleanup locks conditionally up front instead of blocking while holding sibling/parent/target locks. *[Bugfix]*
* Stream `$group` aggregations under dynamic cursors when the group keys can be provided in order by an index (sorted GroupAggregate over an ordered index scan), instead of falling back to a persistent cursor. Guarded by `documentdb.enable_group_by_dynamic_streaming` feature flag, enabled by default while pending stabilization. *[Perf]*
* Push safe indexed `$elemMatch` conditions into reduced-correlated composite scans and prune cross-element bounds during planning, aligning index costing with execution. Guarded by `documentdb.enable_composite_reduced_correlated_bounds_planning`. *[Bugfix/Perf]*
* Reject parallel arrays on metadata-backed composite indexes by default for compatible compound-index semantics. Guarded by `documentdb.enable_failure_on_parallel_index_arrays_for_metadata_tracking`. *[Bugfix]*
* Fix per-path multikey metadata so an array ancestor marks every indexed descendant, including fields absent from the document. *[Bugfix]*
* Support the `enum` keyword in `$jsonSchema` validators, requiring a value to equal one of the listed allowed values, both at the top level and for individual properties. *[Feature]*
* Support the `oneOf` keyword in `$jsonSchema` validators, matching the documented semantics where a value must validate against exactly one of the listed subschemas, both at the top level and for individual properties. *[Feature]*
* Fix the gateway tearing down warm PostgreSQL connection pools: idle-pool cleanup evicted pools that were still serving requests (the last-used timestamp was written in seconds but compared as nanoseconds), and every authentication rebuilt the user's pool from scratch. A user's pool is now reused across re-authentication while the credential is unchanged, and replaced when it rotates. *[Bugfix/Perf]*

### documentdb v0.115-0 (August 20, 2026) [Release skipped] ###
* The v0.115-0 release was skipped; these changes were included in v0.116-0.
* Fix `$min` and `$max` accumulators to skip null and missing values when non-null values are present, only returning null when all values are null or missing. Guarded by `enable_min_max_skip_null_values`, enabled by default. *[Bugfix]*
* Optimize `$sample` over an Index Scan by avoiding heap reads for rows the reservoir discards (visible rows are counted via the visibility map). Applies to Index Scans without runtime filters over btree or regular RUM indexes. *[Perf]*
* Fix `$exists` argument coercion so falsy non-boolean values (`null`, `undefined`, `0`) are treated as `$exists: false` and truthy non-boolean values as `$exists: true`, matching the documented truthiness semantics. Previously `$exists: null` behaved like `$exists: true`. *[Bugfix]*
* Fix `$size` returning wrong results when applied to a field path nested inside `$elemMatch`. *[Bugfix]*
* Fix backend crash (heap-buffer-overflow) in `$setUnion`/`$setIntersection` element deduplication when hashing `CodeWScope` values (wrong union member read), and fix `Regex` values failing to deduplicate plus a latent over-read for long patterns, in `BsonValueHashUint32`. *[Bugfix]*
* Inject a field-pruning `$project` before `$unwind` when the downstream is `$group` (with only `$match` stages in between), keeping only the top-level fields consumed downstream so the unwound rows are smaller. Guarded by `enableProjectPushUpBeforeUnwindWithGroup` feature flag, disabled by default while pending stabilization. *[Perf]*
* Fix crash in `$fill` with `partitionByFields` when the pipeline includes a stage that migrates the window query into a subquery (e.g. a preceding `$sort` or a `$limit`). The partition expression is now built after the migration so it references the correct range-table level. *[Bugfix]*
* Fix backend crash (use-after-free) when a `$let` declaring more than one variable has an `in` that produces a document or array and is evaluated more than once (across multiple documents, or nested inside `$map`/`$filter`/`$reduce` iterating over multiple elements). The shared variable table is no longer destroyed on the writer finalization path when it is flagged to be preserved. *[Bugfix]*
* Add feature-flagged single-pass RUM posting-tree vacuum that prunes emptied leaf pages inline during the bulk-delete TID cleanup walk instead of a separate pruning pass. Guarded by `enable_single_pass_posting_tree_vacuum`, disabled by default while pending stabilization. *[Perf]*
* Fix backend crash when serializing a SQL array that contains a NULL element. *[Bugfix]*
* Fix memory usage in tokio-postgres Framed/BytesMut crate *[Bugfix/Perf]*

### documentdb v0.114-0 (July 16, 2026) ###
* Add a `mode` field to the `compact` command spec to select between `full` (VACUUM FULL, the default and blocking) and `standard` (a non-blocking regular VACUUM). Only `full` is gated by the `documentdb.enableCompactVacuumFull` flag; the non-blocking `standard` mode always runs. *[Feature]*
* Extend `enableNewNamespaceValidation` to block create/drop/rename/createIndex on reserved collections in `admin` and `local` databases, and complete the `config` reserved-collection list (added sharding-runtime names: `changelog`, `mongos`, `placementHistory`, `tags`, `transactions`, `locks`, `lockpings`, `migrations`, `migrationCoordinators`, `rangeDeletions`, `reshardingOperations`, `cache.collections`, `cache.databases`). *[Feature]*
* Emit a btree `REUSE_PAGE` WAL marker before a RUM page is reused from the FSM, so streaming standbys resolve recovery conflicts before the page contents are overwritten. Mirrors nbtree's `_bt_allocbuf` behavior. Guarded by `documentdb_rum.enable_emit_reuse_page_on_recycle` feature flag, disabled by default while pending stabilization. *[Perf]*
* Support configuring the gateway via `DOCUMENTDB_*` environment variables for systemd-managed installs, and add a `documentdb-gateway check` connectivity-probe subcommand. *[Feature]*
* Support non-blocking background unique index build for ordered indexes via `CREATE INDEX CONCURRENTLY` with post-processing to register exclusion constraints and validate existing rows. Guarded by `documentdb.enableNonBlockingUniqueIndexBuild` flag, enabled by default. *[Feature]*
* Add feature-flagged targeted RUM posting-tree pruning to shorten root cleanup-lock hold time during vacuum. Guarded by `enable_targeted_posting_tree_pruning`, disabled by default while pending stabilization. *[Perf]*
* Fix crash when `$natural` sort on non-base relations that are already sorted by pipeline. *[Bugfix]* (#532)
* Fix schema validation propagation and ensure correct caching of the parsed validator across calls. *[Bugfix]*
* Fix `$sample` TABLESAMPLE optimization not being applied on sharded collections when preceded by an empty filter. Guarded by `enableSampleScanFixOnSharded` feature flag *[Bugfix]*
* Schema Validation: enabled by default.
* Reservoir sampling CustomScan for `$sample` after filter stages, replacing `ORDER BY random() LIMIT K` with O(N) single pass sampling. Guarded by `enableDollarSampleReservoirScan` feature flag *[Perf]*

### documentdb v0.113-0 (June 22, 2026) ###
* Add `EnableSortPushToAccumulator` GUC to control pushing sort order into accumulator in `$sortGroup` stage *[Perf]*
* Support collation with non-unique ordered indexes with $elemMatch. Requires `EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Use in-place tuple overwrite instead of delete-and-reinsert when vacuuming RUM entry page posting lists *[Perf]*
* Push suffix sort keys into accumulator in `$sortGroup` when group-by keys form a non-dotted prefix of the sort keys. Guarded by `enableSortPushToAccumulatorWithPrefix` feature flag, disabled by default while pending stabilization. *[Perf]*
* Support collation with non-unique ordered indexes with `$in` and `$nin` but not with ordered scans. Requires `documentdb.EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Support for pruning dead index entry on ordered TTL indexes. Requires `EnableDeadIndexEntryMarkingByTTLTask` to be on. *[Perf]*
* Support `$elemMatch`, `$slice`, and `$` positional projection operators in `findAndModify` by routing through the find-specific projection path *[Feature]*
* Enable index-only scan for `$group` accumulators when all referenced fields are covered by the composite index *[Perf]*

### documentdb v0.112-0 (May 26, 2026) ###
* Removed feature flag `documentdb.enableUpdateBsonDocument` and dropped legacy composite-returning `bson_update_document` UDF — all callers now use the scalar `update_bson_document` UDF
* Eliminate subquery migration in $group for unsharded and sharded with constant _id aggregation queries. Guarded with `EnableGroupSubqueryElimination` *[Perf]*
* Support collation with non-unique ordered indexes with $lt, $lte. Requires `EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Support index pushdown for `$group` stage when `_id` is a multi-field document expression *[Perf]*
* Support collation with non-unique ordered indexes with $ne. Requires `EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Support collation with non-unique ordered indexes with `$not` combined with `$gt`, `$gte`, `$lt`, `$lte`. Requires `EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Fix crash in `BsonOrderFinal` and `BsonOrderFinalOnSorted` when `BSONFIRSTN`/`BSONLASTN` aggregates run on empty sharded collections, caused by a NULL datum not being detected before detoasting. Also fix similar crash in `bson_maxminn_combine` for `BSONMAXN`/`BSONMINN` *[Bugfix]* (#531)
* Migrate `DrainStreamingQuery` from SPI cursor-based execution to direct executor invocation via `DestReceiver`, eliminating Portal/SPI overhead for streaming queries *[Perf]*

### documentdb v0.111-0 (May 11, 2026) ###
* Support index pushdown for `$group` stage when `_id` is a single-field document expression (e.g., `{ _id: { "field": "$path" } }`) *[Perf]*
* Add init background job infrastructure for running one time C callback initialization tasks before the periodic job loop. Guarded by `enableBackgroundWorkerInitJobs` feature flag *[Feature]*
* Add feature flag `enableCollationWithIndexes` to `enableCollationWithNonUniqueOrderedIndexes` to gate collation support specifically for non-unique ordered/composite indexes. Collation is rejected for other index types/options *[Feature]*
* Fix `$count:{}` accumulator in `$group` to reject invalid arguments. Guarded by `failOnNonEmptyGroupCountArg` feature flag *[Bugfix]*
* Reject duplicate `_id` in `$group` stage. Guarded by `failOnGroupIdDuplicate` feature flag *[Bugfix]*
* Update file modification time in `DeserializeFileState` to prevent TTL-based cleanup from expiring actively-used cursor files *[Bugfix]*
* Improved performance for `$first` and `$last` accumulators in `$group` pipeline stage (no preceding `$sort`) under flag `enableNewWithExprAccumulators`. *[Perf]* (#457)
* Support `$db` field in wire protocol command specs for insert, update, delete, findAndModify, createIndexes, dropIndexes, collMod, and background index commands *[Feature]*
* Removed feature flag `documentdb.enableNowSystemVariable` — `$$NOW` time system variable support is now always enabled
* Fixes crash that occurs when `enableDebugQueryText` is enabled and certain commands (e.g., `count_query`, `find_cursor_first_page`) operate on queries whose query trees are mutated by the PostgreSQL planner. *[Bugfix]* (#484)
* Map PostgreSQL `Gather Merge` plan node to `PARALLEL_SORT_MERGE` in explain output *[Bugfix]*
* Fix crash in `BsonTextGenerateTSQueryCore` when `$text` search contains only stop words or empty string, causing `QT2QTN` to read past the end of an empty TSQuery *[Bugfix]*
* Support collation with $min and $max aggregation $group accumulators. Guarded by `EnableNewWithExprAccumulators` and `EnableCollation`
* Optimize OP_INSERT and refactor opcode parsers
* Enable index only scan by default and move to the cost estimate function *[Feature]*
* Optimize index boundaries for $regex when there is an anchored prefix *[Perf]*
* Push $in filters on object_id to the primary key index, during evaluation of a streaming cursor query *[Bugfix]*
* Improved performance for `$sum` and `$avg` accumulators in `$group` and `$setWindowFields` pipeline stages under flag `enableNewWithExprAccumulators`, with moving window support via inverse transition. (#457)
* Fix segfault due to use after free in bson_dollar_project_find *[Bugfix]*
* Remove unnecessary explicit frees of items allocated on tuple-context *[Perf]*
* Add support for ordering by index term order (matching the ordering spec more closely) for both index and runtime. This also makes index and runtime orders match *[Bugfix]*
* Support collation with non-unique ordered indexes with $eq, $gt, $gte. Requires `EnableCollationWithNonUniqueOrderedIndexes` flag to be `on`.  *[Feature]*
* Enable collated index pushdown for collation-insensitive operators; avoid pushdown for unsupported operator strategies. *[Feature]*

### documentdb v0.110-0 (April 22, 2026) ###
* Add support for keyword `description` in `$jsonSchema` *[Feature]*
* Integrate cargo tools to identify dependencies for pg_documentdb_gw *[Feature]* (#263)
* Add support for killSessions command *[Feature]* (#402)
* Support arbitrary database user and password *[Feature]* (#306)
* Improved performance for `$max` and `$min` accumulators in `$group` and `$setWindowFields` pipeline stages under flag `enableNewMinMaxAccumulators`. (#457)
* Fix crash in `bson_dollar_lookup_project` when matched documents array contains NULL elements from LEFT JOIN *[Bugfix]* (#465)
* Fix crash in `$densify` with `partitionByFields` on shard key due to mismatched sort operators for INT8 partition expression *[Bugfix]* (#464)
* Fix crash in `shard_collection` when implicit collection creation fails and returns NULL *[Bugfix]* (#462)
* Fix crash in `$let` when `in` expression is a constant *[Bugfix]* (#463)
* Support for TTL cron job to repeat deletes in batches until the one minute budget is exhausted, instead of deleting one batch per index per minute.*[Perf]*
* Crash fix when zero rows reach $first/$last/$firstN/$lastN accumulators in $group stage with no $sort *[Bugfix]*. (#466)

### documentdb v0.109-0 (March 09, 2026) ###
* Support collation with find positional queries *[Feature]*
* Short-circuit in `$cond` runtime evaluation *[Perf]*
* Support operator variables(eg: $map.as alias) in let variable spec *[Bugfix]*
* Support for `killOp` administrative command *[Feature]*
* Fix `$addToSet` behavior and skip the top-level field rewrite because it's already done in the operator *[Bugfix]*
* Performance improvements for $addToSet update operator up to ~70x for large existing and update arrays. *[Perf]*
* Removed feature flags `documentdb.enableCompact`, `documentdb.enableBucketAutoStage` and `documentdb.enableIndexHintSupport`
* Fix use-after-free segmentation fault in `$let` *[Bugfix]* 
* Optimize `$makeArray` on constant expressions.*[Perf]*
* Short-circuit in `$switch` at parse time *[Perf]*
* Enable ordered indexes by default. Can be turned off by specifying "storageEngine": {"enableOrderedIndex": false} for a single index or by turning off the `documentdb.defaultUseCompositeOpClass` GUC.
* Fix NULL document crash from `$in: []` optimization on sharded collections.

### documentdb v0.108-0 (January 08, 2026) ###
* Top-level `let` variables and `$$NOW` supported by default.
* Fix collation support on find and aggregation when variableSpec is not available *[Bugfix]*.
* Support `dropRole` command *[Feature]*
* Support `rolesInfo` command *[Feature]*
* Fix concurrent upsert behavior, update the documents in case of conflicts during insert *[Bugfix]* (#295).
* Support collation with `$sortArray` aggregation operator *[Feature]*
* Add support for keyword `required` in `$jsonSchema` *[Feature]*
* Fix a segmentation fault when using ordered aggregate such as `$last` with `$setWindowFields` aggregation stage. *[Bugfix]*
* Fix crash when building lookup pipeline queries from nested pipelines and $group aggregates *[Bugfix]*
* Add basic support for compiling with pg18 *[Feature]*
* Drop unused environment variable `ENFORCE_SSL` in dockerfile *[Bugfix]* (#313)
* Remove the explicit dependency on the RUM extension (it's now implicit on the .so file). Flip to documentdb_extended_rum for PG18+ *[Feature]*
* Use the appropriate GUC for the user_crud_commands.sql *[Bugfix]* (#319)
* Provide Rust dev environment in devcontainer *[Feature]*
* Add extension that adds a gateway host that's run as a postgres background worker *[Feature]*

### documentdb v0.107-0 (October 22, 2025) ###
* Support sort by _id against the _id index using the enableIndexOrderbyPushdown flag *[Feature]*.
* Improvements to explain for various scan types *[Feature]*.
* Support schema enforcement with CSFLE integration *[Preview]*
* Validate $jsonSchema syntax during rule creation or modification(schema validation) *[Preview]*

### documentdb v0.106-0 (August 29, 2025) ###
* Add internal extension that provides extensions to the `rum` index. *[Feature]*
* Enable let support for update queries *[Feature]*. Requires `EnableVariablesSupportForWriteCommands` to be `on`.
* Enable let support for findAndModify queries *[Feature]*. Requires `EnableVariablesSupportForWriteCommands` to be `on`.
* Add internal extension that provides extensions to the `rum` index. *[Feature]*
* Optimized query for `usersInfo` command.
* Support collation with `delete` *[Feature]*. Requires `EnableCollation` to be `on`.
* Support for index hints for find/aggregate/count/distinct *[Feature]*
* Support `createRole` command *[Feature]*
* Add schema changes for Role CRUD APIs *[Feature]*
* Add support for using EntraId tokens via Plain Auth

### documentdb v0.105-0 (July 28, 2025) ###
* Support `$bucketAuto` aggregation stage, with granularity types: `POWERSOF2`, `1-2-5`, `R5`, `R10`, `R20`, `R40`, `R80`, `E6`, `E12`, `E24`, `E48`, `E96`, `E192` *[Feature]*
* Support `conectionStatus` command *[Feature]*.

### documentdb v0.104-0 (June 09, 2025) ###
* Add string case support for `$toDate` operator
* Support `sort` with collation in runtime*[Feature]*
* Support collation with `$indexOfArray` aggregation operator. *[Feature]*
* Support collation with arrays and objects comparisons *[Feature]*
* Support background index builds *[Bugfix]* (#36)
* Enable user CRUD by default *[Feature]*
* Enable let support for delete queries *[Feature]*. Requires `EnableVariablesSupportForWriteCommands` to be `on`.
* Enable rum_enable_index_scan as default on *[Perf]*
* Add public `documentdb-local` Docker image with gateway to GHCR
* Support `compact` command *[Feature]*. Requires `documentdb.enablecompact` GUC to be `on`.
* Enable role privileges for `usersInfo` command *[Feature]* 

### documentdb v0.103-0 (May 09, 2025) ###
* Support collation with aggregation and find on sharded collections *[Feature]*
* Support `$convert` on `binData` to `binData`, `string` to `binData` and `binData` to `string` (except with `format: auto`) *[Feature]*
* Fix list_databases for databases with size > 2 GB *[Bugfix]* (#119)
* Support half-precision vector indexing, vectors can have up to 4,000 dimensions *[Feature]*
* Support ARM64 architecture when building docker container *[Preview]*
* Support collation with `$documents` and `$replaceWith` stage of the aggregation pipeline *[Feature]*
* Push pg_documentdb_gw for documentdb connections *[Feature]*

### documentdb v0.102-0 (March 26, 2025) ###
* Support index pushdown for vector search queries *[Bugfix]*
* Support exact search for vector search queries *[Feature]*
* Inline $match with let in $lookup pipelines as JOIN Filter *[Perf]*
* Support TTL indexes *[Bugfix]* (#34)
* Support joining between postgres and documentdb tables *[Feature]* (#61)
* Support current_op command *[Feature]* (#59)
* Support for list_databases command *[Feature]* (#45)
* Disable analyze statistics for unique index uuid columns which improves resource usage *[Perf]*
* Support collation with `$expr`, `$in`, `$cmp`, `$eq`, `$ne`, `$lt`, `$lte`, `$gt`, `$gte` comparison operators (Opt-in) *[Feature]*
* Support collation in `find`, aggregation `$project`, `$redact`, `$set`, `$addFields`, `$replaceRoot` stages (Opt-in) *[Feature]*
* Support collation with `$setEquals`, `$setUnion`, `$setIntersection`, `$setDifference`, `$setIsSubset` in the aggregation pipeline (Opt-in) *[Feature]*
* Support unique index truncation by default with new operator class *[Feature]*
* Top level aggregate command `let` variables support for `$geoNear` stage *[Feature]*
* Enable Backend Command support for Statement Timeout *[Feature]*
* Support type aggregation operator `$toUUID`. *[Feature]*
* Support Partial filter pushdown for `$in` predicates *[Perf]*
* Support the $dateFromString operator with full functionality *[Feature]*
* Support extended syntax for `$getField` aggregation operator. Now the value of 'field' could be an expression that resolves to a string. *[Feature]*

### documentdb v0.101-0 (February 12, 2025) ###
* Push $graphlookup recursive CTE JOIN filters to index *[Perf]*
* Build pg_documentdb for PostgreSQL 17 *[Infra]* (#13)
* Enable support of currentOp aggregation stage, along with collstats, dbstats, and indexStats *[Commands]* (#52)
* Allow inlining $unwind with $lookup with `preserveNullAndEmptyArrays` *[Perf]*
* Skip loading documents if group expression is constant *[Perf]*
* Fix Merge stage not outputing to target collection *[Bugfix]* (#20)

### documentdb v0.100-0 (January 23rd, 2025) ###
Initial Release
