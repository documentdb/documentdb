-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Tests for Index Only Scan (IOS) dynamic cursor continuation with compound
-- and multi-path indexes. Verifies that getMore correctly advances past the
-- continuation point for all sort-direction combinations and various batch sizes.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog,documentdb_api_internal;

-- Clean up from any prior runs
SELECT documentdb_api.drop_collection('ios_idx_db', 'ios_coll');
SELECT documentdb_api.drop_collection('ios_idx_db', 'ios_cross_coll');
SELECT documentdb_api.drop_collection('ios_idx_db', 'ios_wildcard_coll');

SET documentdb.next_collection_id TO 9600;
SET documentdb.next_collection_index_id TO 9600;

SET documentdb.enableDynamicCursors TO on;
SET documentdb.enable_dynamic_cursor_shared_detoast TO on;
SET documentdb.enable_dynamic_cursor_early_index_lock_release TO on;
SET documentdb.enableIndexOnlyScanForFindProject TO on;
SET enable_seqscan TO off;

-- ---------------------------------------------------------------------------
-- Data setup: 18 docs with a="v1", b in {1,2,3}, c in {1..6} per b value.
-- Each compound key (a,b) has 6 docs; each 3-key compound key (a,b,c) is unique.
-- ---------------------------------------------------------------------------
SELECT documentdb_api.insert_one('ios_idx_db', 'ios_coll',
    FORMAT('{ "a": "v1", "b": %s, "c": %s }',
           ((i - 1) / 6) + 1,
           ((i - 1) % 6) + 1
    )::documentdb_core.bson)
FROM generate_series(1, 18) AS i;

ANALYZE;

-- ---------------------------------------------------------------------------
-- Indexes: cover all ASC/DESC combinations across 2 and 3 paths.
-- ---------------------------------------------------------------------------
-- 2-path indexes
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": 1}, "name": "idx_ab_aa"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": -1}, "name": "idx_ab_ad"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": -1, "b": 1}, "name": "idx_ab_da"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": -1, "b": -1}, "name": "idx_ab_dd"}]}', true);

-- 3-path indexes
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": 1, "c": 1}, "name": "idx_abc_aaa"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": -1, "c": 1}, "name": "idx_abc_ada"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": 1, "c": -1}, "name": "idx_abc_aad"}]}', true);

SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_coll", "indexes": [{"key": {"a": 1, "b": -1, "c": -1}, "name": "idx_abc_add"}]}', true);

-- Verify that the feature releases unused index locks on the first page and
-- again on a subsequent getMore page (each page re-plans the query), and that
-- it remains inert when the feature is off.
--
-- ios_coll has 9 indexes (the _id index plus the 8 created above). The hint
-- forces a single-index plan (idx_ab_aa), so the other 8 planner-acquired
-- index locks are released. With DEBUG1 logging on, the per-plan released count
-- is emitted for the first page and again for the getMore page. The
-- find/getMore calls are issued as plain selects (no CREATE TABLE AS) so the
-- DEBUG1 window only contains deterministic documentdb catalog lookups and the
-- release log, not non-deterministic temp-table toast index build output.
SET client_min_messages TO DEBUG1;

SELECT continuation AS lr_continuation FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{"find": "ios_coll", "filter": {"a": "v1"}, "batchSize": 1, "hint": "idx_ab_aa"}',
    cursorId => 535) \gset

RESET client_min_messages;

SELECT :'lr_continuation'::documentdb_core.bson IS NOT NULL AS t;

SET client_min_messages TO DEBUG1;

SELECT cursorPage IS NOT NULL AS t
FROM cursor_get_more(
    database => 'ios_idx_db',
    getMoreSpec => '{"getMore": {"$numberLong": "535"}, "collection": "ios_coll", "batchSize": 1}',
    continuationSpec => :'lr_continuation'::documentdb_core.bson);

RESET client_min_messages;

-- Feature off: the streamable plan releases no locks, so nothing is logged.
SET documentdb.enable_dynamic_cursor_early_index_lock_release TO off;

SET client_min_messages TO DEBUG1;

SELECT continuation IS NOT NULL AS t
FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{"find": "ios_coll", "filter": {"a": "v1"}, "batchSize": 1, "hint": "idx_ab_aa"}',
    cursorId => 535);

RESET client_min_messages;

SET documentdb.enable_dynamic_cursor_early_index_lock_release TO on;

-- ---------------------------------------------------------------------------
-- Drain helper: reports only batch sizes for stability.
-- 18 docs total:
--   batchSize=1 -> 18 pages of 1
--   batchSize=2 ->  9 pages of 2
--   batchSize=5 ->  4 pages (5+5+5+3)
--   batchSize=8 ->  3 pages (8+8+2)
-- ---------------------------------------------------------------------------
PREPARE drain_ios(bson, bson) AS
    (WITH RECURSIVE cte AS (
        SELECT cursorPage, continuation
          FROM find_cursor_first_page(database => 'ios_idx_db',
                                      commandSpec => $1, cursorId => 536)
        UNION ALL
        SELECT gm.cursorPage, gm.continuation
          FROM cte,
               cursor_get_more(database => 'ios_idx_db',
                               getMoreSpec => $2,
                               continuationSpec => cte.continuation) gm
         WHERE cte.continuation IS NOT NULL
    )
    SELECT bson_dollar_project(cursorPage,
        '{"batchSize": { "$max": [
            { "$size": { "$ifNull": ["$cursor.firstBatch", []]}},
            { "$size": { "$ifNull": ["$cursor.nextBatch", []]}}
          ]}}')
      FROM cte);

-- ===========================================================================
-- EXPLAIN ANALYZE: verify plan shapes and continuation bounds for composite
-- index scans. One representative case for each category:
--   2-path ASC+DESC, 3-path ASC+DESC+ASC, cross-boundary DESC+ASC+DESC
-- ===========================================================================
SET documentdb.enableCursorsOnAggregationQueryRewrite TO on;

-- A batch cap bounds index-only execution, including the first resumed row.
SET documentdb.dynamic_cursor_max_batch_size TO 3;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ios_idx_db',
        '{"find":"ios_coll","filter":{"a":"v1"},"projection":{"a":1,"b":1,"_id":0},"hint":"idx_ab_ad"}');
$cmd$, true);

SELECT continuation AS batch_continuation FROM find_cursor_first_page(
    'ios_idx_db',
    '{"find":"ios_coll","filter":{"a":"v1"},"projection":{"a":1,"b":1,"_id":0},"hint":"idx_ab_ad","batchSize":2}',
    537) \gset
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_getmore('ios_idx_db',
        '{"getMore":{"$numberLong":"537"},"collection":"ios_coll","batchSize":2}',
        $cmd$ || quote_literal(:'batch_continuation') || $cmd$::bson);
$cmd$, true);

SET documentdb.dynamic_cursor_max_batch_size TO 1;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_getmore('ios_idx_db',
        '{"getMore":{"$numberLong":"537"},"collection":"ios_coll","batchSize":2}',
        $cmd$ || quote_literal(:'batch_continuation') || $cmd$::bson);
$cmd$, true);
RESET documentdb.dynamic_cursor_max_batch_size;

-- Covered residual predicates need the reconstructed document even after moving up.
SET documentdb.dynamic_cursor_max_batch_size TO 3;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document FROM bson_aggregation_find('ios_idx_db',
    '{"find":"ios_coll","filter":{"a":"v1","b":{"$in":[1,3]},"c":{"$in":[1,6]},"$or":[{"b":1,"c":1},{"b":3,"c":6}]},"projection":{"_id":0,"a":1,"b":1,"c":1},"hint":"idx_abc_aaa","batchSize":1}');
$cmd$);
WITH RECURSIVE pages AS (
    SELECT cursorPage, continuation, 1 AS page
    FROM find_cursor_first_page('ios_idx_db',
        '{"find":"ios_coll","filter":{"a":"v1","b":{"$in":[1,3]},"c":{"$in":[1,6]},"$or":[{"b":1,"c":1},{"b":3,"c":6}]},"projection":{"_id":0,"a":1,"b":1,"c":1},"hint":"idx_abc_aaa","batchSize":1}',
        537)
    UNION ALL
    SELECT gm.cursorPage, gm.continuation, pages.page + 1
    FROM pages,
        cursor_get_more('ios_idx_db',
            '{"getMore":{"$numberLong":"537"},"collection":"ios_coll","batchSize":1}',
            pages.continuation) gm
    WHERE pages.continuation IS NOT NULL AND pages.page < 10
)
SELECT page, bson_dollar_project(cursorPage,
    '{"cursor.firstBatch":1,"cursor.nextBatch":1}') AS batch
FROM pages ORDER BY page;
RESET documentdb.dynamic_cursor_max_batch_size;

-- ---------------------------------------------------------------------------
-- 2-path ASC+DESC {a:1, b:-1}: first page + getMore with continuation
-- ---------------------------------------------------------------------------
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ios_idx_db',
        '{ "find": "ios_coll", "filter": { "a": "v1" }, "projection": { "a": 1, "b": 1, "_id": 0 }, "batchSize": 5, "hint": "idx_ab_ad" }');
$cmd$, true);

CREATE TEMP TABLE ios_explain_resp AS
SELECT cursorPage, continuation FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{ "find": "ios_coll", "filter": { "a": "v1" }, "projection": { "a": 1, "b": 1, "_id": 0 }, "batchSize": 5, "hint": "idx_ab_ad" }',
    cursorId => 536);
SELECT continuation AS r1_continuation FROM ios_explain_resp \gset

SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_getmore('ios_idx_db',
        '{ "getMore": { "$numberLong": "536" }, "collection": "ios_coll", "batchSize": 5 }', $cmd$ || quote_literal(:'r1_continuation') || $cmd$::documentdb_core.bson);
$cmd$, true);
DROP TABLE ios_explain_resp;

-- ---------------------------------------------------------------------------
-- 3-path ASC+DESC+ASC {a:1, b:-1, c:1}: first page + getMore with continuation
-- ---------------------------------------------------------------------------
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ios_idx_db',
        '{ "find": "ios_coll", "filter": { "a": "v1" }, "projection": { "a": 1, "b": 1, "c": 1, "_id": 0 }, "batchSize": 5, "hint": "idx_abc_ada" }');
$cmd$, true);

CREATE TEMP TABLE ios_explain_resp AS
SELECT cursorPage, continuation FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{ "find": "ios_coll", "filter": { "a": "v1" }, "projection": { "a": 1, "b": 1, "c": 1, "_id": 0 }, "batchSize": 5, "hint": "idx_abc_ada" }',
    cursorId => 536);
SELECT continuation AS r1_continuation FROM ios_explain_resp \gset

SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_getmore('ios_idx_db',
        '{ "getMore": { "$numberLong": "536" }, "collection": "ios_coll", "batchSize": 5 }', $cmd$ || quote_literal(:'r1_continuation') || $cmd$::documentdb_core.bson);
$cmd$, true);
DROP TABLE ios_explain_resp;

-- ===========================================================================
-- 2-path ASC+ASC {a:1, b:1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 1, "hint": "idx_ab_aa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 2, "hint": "idx_ab_aa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "idx_ab_aa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "idx_ab_aa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 2-path ASC+DESC {a:1, b:-1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 1, "hint": "idx_ab_ad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 2, "hint": "idx_ab_ad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "idx_ab_ad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "idx_ab_ad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 2-path DESC+ASC {a:-1, b:1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 1, "hint": "idx_ab_da"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 2, "hint": "idx_ab_da"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "idx_ab_da"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "idx_ab_da"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 2-path DESC+DESC {a:-1, b:-1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 1, "hint": "idx_ab_dd"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 2, "hint": "idx_ab_dd"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "idx_ab_dd"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "idx_ab_dd"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 3-path ASC+ASC+ASC {a:1, b:1, c:1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 1, "hint": "idx_abc_aaa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 2, "hint": "idx_abc_aaa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "idx_abc_aaa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "idx_abc_aaa"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 3-path ASC+DESC+ASC {a:1, b:-1, c:1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 1, "hint": "idx_abc_ada"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 2, "hint": "idx_abc_ada"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "idx_abc_ada"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "idx_abc_ada"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 3-path ASC+ASC+DESC {a:1, b:1, c:-1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 1, "hint": "idx_abc_aad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 2, "hint": "idx_abc_aad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "idx_abc_aad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "idx_abc_aad"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- 3-path ASC+DESC+DESC {a:1, b:-1, c:-1}
-- ===========================================================================
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 1, "hint": "idx_abc_add"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 1}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 2, "hint": "idx_abc_add"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 2}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "idx_abc_add"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 5}');
EXECUTE drain_ios(
    '{"find": "ios_coll", "filter": {"a": "v1"}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "idx_abc_add"}',
    '{"getMore": {"$numberLong": "536"}, "collection": "ios_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary tests: first column has 2 distinct values ("v1" and "v2"),
-- each covering 50% of rows. No equality filter on the first column, so the
-- scan traverses all 36 docs and crosses the first-column boundary mid-batch.
-- ===========================================================================

-- Data: 36 docs total. a in {"v1","v2"}, b in {1..3}, c in {1..6} per (a,b).
SELECT documentdb_api.insert_one('ios_idx_db', 'ios_cross_coll',
    FORMAT('{ "a": "v%s", "b": %s, "c": %s }',
           ((i - 1) / 18) + 1,
           (((i - 1) % 18) / 6) + 1,
           ((i - 1) % 6) + 1
    )::documentdb_core.bson)
FROM generate_series(1, 36) AS i;

ANALYZE;

-- 2-path indexes (all direction combos)
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": 1, "b": 1}, "name": "xidx_ab_aa"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": 1, "b": -1}, "name": "xidx_ab_ad"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": -1, "b": 1}, "name": "xidx_ab_da"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": -1, "b": -1}, "name": "xidx_ab_dd"}]}', true);

-- 3-path indexes (mixed directions)
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": 1, "b": 1, "c": 1}, "name": "xidx_abc_aaa"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": 1, "b": -1, "c": 1}, "name": "xidx_abc_ada"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": -1, "b": 1, "c": -1}, "name": "xidx_abc_dad"}]}', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes": "ios_cross_coll", "indexes": [{"key": {"a": -1, "b": -1, "c": -1}, "name": "xidx_abc_ddd"}]}', true);

-- Drain helper for cross-boundary collection (no filter → scans all 36 docs).
-- 36 docs total:
--   batchSize=5 → 8 pages (5+5+5+5+5+5+5+1), crosses at page 4
--   batchSize=8 → 5 pages (8+8+8+8+4), crosses at page 3
PREPARE drain_cross(bson, bson) AS
    (WITH RECURSIVE cte AS (
        SELECT cursorPage, continuation
          FROM find_cursor_first_page(database => 'ios_idx_db',
                                      commandSpec => $1, cursorId => 537)
        UNION ALL
        SELECT gm.cursorPage, gm.continuation
          FROM cte,
               cursor_get_more(database => 'ios_idx_db',
                               getMoreSpec => $2,
                               continuationSpec => cte.continuation) gm
         WHERE cte.continuation IS NOT NULL
    )
    SELECT bson_dollar_project(cursorPage,
        '{"batchSize": { "$max": [
            { "$size": { "$ifNull": ["$cursor.firstBatch", []]}},
            { "$size": { "$ifNull": ["$cursor.nextBatch", []]}}
          ]}}')
      FROM cte);

-- ---------------------------------------------------------------------------
-- Cross-boundary EXPLAIN: DESC+ASC+DESC {a:-1, b:1, c:-1} first page + getMore
-- ---------------------------------------------------------------------------
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ios_idx_db',
        '{ "find": "ios_cross_coll", "filter": { "a": { "$gte": "v1" } }, "projection": { "a": 1, "b": 1, "c": 1, "_id": 0 }, "batchSize": 5, "hint": "xidx_abc_dad" }');
$cmd$, true);

CREATE TEMP TABLE ios_cross_explain_resp AS
SELECT cursorPage, continuation FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{ "find": "ios_cross_coll", "filter": { "a": { "$gte": "v1" } }, "projection": { "a": 1, "b": 1, "c": 1, "_id": 0 }, "batchSize": 5, "hint": "xidx_abc_dad" }',
    cursorId => 537);
SELECT continuation AS r1_continuation FROM ios_cross_explain_resp \gset

SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_getmore('ios_idx_db',
        '{ "getMore": { "$numberLong": "537" }, "collection": "ios_cross_coll", "batchSize": 5 }', $cmd$ || quote_literal(:'r1_continuation') || $cmd$::documentdb_core.bson);
$cmd$, true);
DROP TABLE ios_cross_explain_resp;

-- ===========================================================================
-- Cross-boundary 2-path ASC+ASC {a:1, b:1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_ab_aa"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_ab_aa"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 2-path ASC+DESC {a:1, b:-1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_ab_ad"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_ab_ad"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 2-path DESC+ASC {a:-1, b:1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_ab_da"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_ab_da"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 2-path DESC+DESC {a:-1, b:-1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_ab_dd"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_ab_dd"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 3-path ASC+ASC+ASC {a:1, b:1, c:1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_abc_aaa"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_abc_aaa"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 3-path ASC+DESC+ASC {a:1, b:-1, c:1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_abc_ada"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_abc_ada"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 3-path DESC+ASC+DESC {a:-1, b:1, c:-1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_abc_dad"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_abc_dad"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Cross-boundary 3-path DESC+DESC+DESC {a:-1, b:-1, c:-1}
-- ===========================================================================
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 5, "hint": "xidx_abc_ddd"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 5}');
EXECUTE drain_cross(
    '{"find": "ios_cross_coll", "filter": {"a": {"$gte": "v1"}}, "projection": {"a": 1, "b": 1, "c": 1, "_id": 0}, "batchSize": 8, "hint": "xidx_abc_ddd"}',
    '{"getMore": {"$numberLong": "537"}, "collection": "ios_cross_coll", "batchSize": 8}');

-- ===========================================================================
-- Sparse compound $in continuation restart
-- ===========================================================================
CREATE TEMP TABLE compound_restart_command(command_spec documentdb_core.bson);
INSERT INTO compound_restart_command VALUES ('{
    "find": "ios_coll",
    "filter": {
        "a": { "$in": [
            "x010", "x020", "x030", "x040", "x050",
            "x060", "x070", "x080", "x090", "x100",
            "x110", "x120", "x130", "x140", "x150",
            "x160", "x170", "x180", "x190", "x200",
            "x210", "x220", "x230", "x240", "x250"
        ] },
        "b": { "$in": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12] }
    },
    "projection": { "a": 1, "b": 1, "_id": 0 },
    "batchSize": 500
}');

CREATE TEMP TABLE compound_restart_continuations(
    cursor_id bigint,
    continuation documentdb_core.bson);

-- Capture independent resume keys before loading the sparse rows. Replacing
-- only qd keeps the real index and tuple state while applying the target query.
CREATE TEMP TABLE compound_restart_seed AS
SELECT cursorPage, continuation
FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{
        "find": "ios_coll",
        "filter": { "a": "v1" },
        "projection": { "a": 1, "b": 1, "_id": 0 },
        "batchSize": 5,
        "hint": "idx_ab_ad"
    }',
    cursorId => 538);

INSERT INTO compound_restart_continuations
SELECT
    538,
    bson_dollar_add_fields(
        continuation,
        FORMAT('{ "qd": { "$literal": %s } }', command_spec::text)::documentdb_core.bson)
FROM compound_restart_seed, compound_restart_command;

DROP TABLE compound_restart_seed;
CREATE TEMP TABLE compound_restart_seed AS
SELECT cursorPage, continuation
FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{
        "find": "ios_coll",
        "filter": { "a": "v1" },
        "projection": { "a": 1, "b": 1, "_id": 0 },
        "batchSize": 5,
        "hint": "idx_ab_ad"
    }',
    cursorId => 539);

INSERT INTO compound_restart_continuations
SELECT
    539,
    bson_dollar_add_fields(
        continuation,
        FORMAT('{ "qd": { "$literal": %s } }', command_spec::text)::documentdb_core.bson)
FROM compound_restart_seed, compound_restart_command;

DROP TABLE compound_restart_seed;
CREATE TEMP TABLE compound_restart_seed AS
SELECT cursorPage, continuation
FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{
        "find": "ios_coll",
        "filter": { "a": "v1" },
        "projection": { "a": 1, "b": 1, "_id": 0 },
        "batchSize": 5,
        "hint": "idx_ab_ad"
    }',
    cursorId => 540);

INSERT INTO compound_restart_continuations
SELECT
    540,
    bson_dollar_add_fields(
        continuation,
        FORMAT('{ "qd": { "$literal": %s } }', command_spec::text)::documentdb_core.bson)
FROM compound_restart_seed, compound_restart_command;

SELECT COUNT(documentdb_api.insert_one(
    'ios_idx_db',
    'ios_coll',
    bson_build_document(
        '_id', product_id * 100 + language_id + 100000,
        'a', FORMAT('x%s', LPAD(product_id::text, 3, '0')),
        'b', language_id,
        'payload', REPEAT('x', 200))))
FROM generate_series(1, 250) AS product_id
CROSS JOIN generate_series(1, 12) AS language_id;

ANALYZE;

SET documentdb.max_non_ordered_term_scan_threshold TO 500;

SELECT explain_line
FROM documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document
    FROM bson_aggregation_find(
        'ios_idx_db',
        '{
            "find": "ios_coll",
            "filter": {
                "a": { "$in": [
                    "x010", "x020", "x030", "x040", "x050",
                    "x060", "x070", "x080", "x090", "x100",
                    "x110", "x120", "x130", "x140", "x150",
                    "x160", "x170", "x180", "x190", "x200",
                    "x210", "x220", "x230", "x240", "x250"
                ] },
                "b": { "$in": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12] }
            },
            "projection": { "a": 1, "b": 1, "_id": 0 },
            "hint": "idx_ab_ad"
        }')
$cmd$, true) AS explain_line;

SELECT continuation AS unchunked_continuation
FROM compound_restart_continuations
WHERE cursor_id = 538 \gset

SELECT explain_line
FROM documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document
    FROM bson_aggregation_getmore(
        'ios_idx_db',
        '{ "getMore": { "$numberLong": "538" }, "collection": "ios_coll", "batchSize": 500 }',
$cmd$ || quote_literal(:'unchunked_continuation') || $cmd$::documentdb_core.bson)
$cmd$, true) AS explain_line;

SET documentdb.max_non_ordered_term_scan_threshold TO 1;

SELECT continuation AS chunked_continuation
FROM compound_restart_continuations
WHERE cursor_id = 539 \gset

SELECT explain_line
FROM documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document
    FROM bson_aggregation_getmore(
        'ios_idx_db',
        '{ "getMore": { "$numberLong": "539" }, "collection": "ios_coll", "batchSize": 500 }',
$cmd$ || quote_literal(:'chunked_continuation') || $cmd$::documentdb_core.bson)
$cmd$, true) AS explain_line;

SELECT continuation AS result_continuation
FROM compound_restart_continuations
WHERE cursor_id = 540 \gset

SELECT bson_dollar_project(
    cursorPage,
    '{ "count": { "$size": { "$ifNull": ["$cursor.nextBatch", []] } } }')
FROM cursor_get_more(
    database => 'ios_idx_db',
    getMoreSpec => '{
        "getMore": { "$numberLong": "540" },
        "collection": "ios_coll",
        "batchSize": 500
    }',
    continuationSpec => :'result_continuation');

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enable_dynamic_cursor_shared_detoast;

-- ===========================================================================
-- Single-path wildcard continuation restart
-- ===========================================================================
SELECT documentdb_api.create_collection('ios_idx_db', 'ios_wildcard_coll');

SELECT COUNT(documentdb_api.insert_one(
    'ios_idx_db',
    'ios_wildcard_coll',
    FORMAT('{ "_id": %s, "a": %s, "b": %s }', i, i, i)::documentdb_core.bson))
FROM generate_series(1, 20) AS i;

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'ios_idx_db',
    '{
        "createIndexes": "ios_wildcard_coll",
        "indexes": [ { "key": { "$**": 1 }, "name": "ios_wildcard_idx" } ]
    }',
    true);

ANALYZE documentdb_data.documents_9603;

CREATE TEMP TABLE wildcard_restart_seed AS
SELECT cursorPage, continuation
FROM find_cursor_first_page(
    database => 'ios_idx_db',
    commandSpec => '{
        "find": "ios_wildcard_coll",
        "filter": {
            "a": { "$gt": 2 },
            "b": { "$gt": 2 }
        },
        "batchSize": 7,
        "hint": "ios_wildcard_idx"
    }',
    cursorId => 541);

SELECT continuation AS wildcard_continuation
FROM wildcard_restart_seed \gset

SELECT explain_line
FROM documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document
    FROM bson_aggregation_getmore(
        'ios_idx_db',
        '{ "getMore": { "$numberLong": "541" }, "collection": "ios_wildcard_coll", "batchSize": 7 }',
$cmd$ || quote_literal(:'wildcard_continuation') || $cmd$::documentdb_core.bson)
$cmd$, true) AS explain_line;

WITH RECURSIVE wildcard_cursor AS (
    SELECT cursorPage, continuation
    FROM find_cursor_first_page(
        database => 'ios_idx_db',
        commandSpec => '{
            "find": "ios_wildcard_coll",
            "filter": {
                "a": { "$gt": 2 },
                "b": { "$gt": 2 }
            },
            "batchSize": 7,
            "hint": "ios_wildcard_idx"
        }',
        cursorId => 542)
    UNION ALL
    SELECT get_more.cursorPage, get_more.continuation
    FROM wildcard_cursor,
         cursor_get_more(
             database => 'ios_idx_db',
             getMoreSpec => '{
                 "getMore": { "$numberLong": "542" },
                 "collection": "ios_wildcard_coll",
                 "batchSize": 7
             }',
             continuationSpec => wildcard_cursor.continuation) AS get_more
    WHERE wildcard_cursor.continuation IS NOT NULL
)
SELECT bson_dollar_project(
    cursorPage,
    '{ "batchSize": { "$max": [
        { "$size": { "$ifNull": ["$cursor.firstBatch", []] } },
        { "$size": { "$ifNull": ["$cursor.nextBatch", []] } }
    ] } }')
FROM wildcard_cursor;

-- Index-only reconstructed strings must survive slot reuse within and across pages.
SET documentdb.enable_dynamic_cursor_shared_detoast TO on;
CREATE TEMP TABLE borrowed_ios_documents AS
SELECT i, bson_build_document('_id', i, 'a', 'v1'::text, 'b', repeat(chr(64 + i), i * 40),
    'c', i % 3) AS document FROM generate_series(1, 8) i;
SELECT count(documentdb_api.insert_one('ios_idx_db', 'borrowed_ios', document))
FROM borrowed_ios_documents;
SELECT documentdb_api_internal.create_indexes_non_concurrently('ios_idx_db',
    '{"createIndexes":"borrowed_ios","indexes":[{"key":{"a":1,"b":-1,"c":1},"name":"borrowed_abc"}]}', true);

SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document FROM bson_aggregation_find('ios_idx_db',
    '{"find":"borrowed_ios","filter":{"a":"v1"},"projection":{"_id":0,"a":1,"b":1,"c":1},"hint":"borrowed_abc","batchSize":1}');
$cmd$);
SELECT continuation AS borrowed_ios_continuation FROM find_cursor_first_page('ios_idx_db',
    '{"find":"borrowed_ios","filter":{"a":"v1"},"projection":{"_id":0,"a":1,"b":1,"c":1},"hint":"borrowed_abc","batchSize":1}',
    4246) \gset
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document FROM bson_aggregation_getmore('ios_idx_db',
    '{"getMore":{"$numberLong":"4246"},"collection":"borrowed_ios","batchSize":3}',
    $cmd$ || quote_literal(:'borrowed_ios_continuation') || $cmd$::bson);
$cmd$);

DO $$
DECLARE
    test_case record;
    page bson;
    cursor_state bson;
    persistent boolean;
    actual jsonb;
    batch jsonb;
    expected jsonb;
    pages integer;
BEGIN
    SELECT jsonb_agg(document::text::jsonb - '_id' ORDER BY i DESC)
    INTO expected FROM borrowed_ios_documents;
    FOR test_case IN SELECT * FROM (VALUES
        ('borrowed_index_only', true, true),
        ('copied_index_only', false, false),
        ('enable_on_resume', false, true),
        ('disable_on_resume', true, false)
    ) AS cases(label, first_enabled, resume_enabled)
    LOOP
        PERFORM set_config('documentdb.enable_dynamic_cursor_shared_detoast',
            test_case.first_enabled::text, false);
        SELECT fp.cursorPage, fp.continuation, fp.persistConnection
        INTO STRICT page, cursor_state, persistent
        FROM find_cursor_first_page('ios_idx_db',
            '{"find":"borrowed_ios","filter":{"a":"v1"},"projection":{"_id":0,"a":1,"b":1,"c":1},"hint":"borrowed_abc","batchSize":1}',
            4246) fp;
        IF persistent IS DISTINCT FROM false OR
            cursor_state::text::jsonb #>> '{dc,type,$numberInt}' IS DISTINCT FROM '7' THEN
            RAISE EXCEPTION '% did not use an index-only dynamic cursor', test_case.label;
        END IF;
        actual := page::text::jsonb #> '{cursor,firstBatch}';
        IF jsonb_array_length(actual) IS DISTINCT FROM 1 THEN
            RAISE EXCEPTION '% did not respect the first batch size', test_case.label;
        END IF;
        pages := 1;
        PERFORM set_config('documentdb.enable_dynamic_cursor_shared_detoast',
            test_case.resume_enabled::text, false);
        WHILE cursor_state IS NOT NULL LOOP
            IF cursor_state::text::jsonb #>> '{dc,type,$numberInt}' IS DISTINCT FROM '7' THEN
                RAISE EXCEPTION '% changed index-only scan type on resume', test_case.label;
            END IF;
            SELECT gm.cursorPage, gm.continuation INTO STRICT page, cursor_state
            FROM cursor_get_more('ios_idx_db',
                '{"getMore":{"$numberLong":"4246"},"collection":"borrowed_ios","batchSize":3}',
                cursor_state) gm;
            batch := page::text::jsonb #> '{cursor,nextBatch}';
            IF jsonb_array_length(batch) IS DISTINCT FROM
                LEAST(3, jsonb_array_length(expected) - jsonb_array_length(actual)) THEN
                RAISE EXCEPTION '% did not respect the resumed batch size', test_case.label;
            END IF;
            actual := actual || batch;
            pages := pages + 1;
            IF pages > 5 THEN
                RAISE EXCEPTION '% did not terminate', test_case.label;
            END IF;
        END LOOP;
        IF actual IS DISTINCT FROM expected OR pages <> 4 THEN
            RAISE EXCEPTION '% changed reconstructed values or page boundaries', test_case.label;
        END IF;
        RAISE NOTICE '% preserves all reconstructed strings across % pages', test_case.label, pages;
    END LOOP;
END;
$$;
RESET documentdb.enable_dynamic_cursor_shared_detoast;
DROP TABLE borrowed_ios_documents;
SELECT documentdb_api.drop_collection('ios_idx_db', 'borrowed_ios');