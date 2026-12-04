-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api, documentdb_core, documentdb_api_catalog;
SET documentdb.next_collection_id TO 9930000;
SET documentdb.next_collection_index_id TO 9930000;
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET documentdb_core.enableCollation TO on;

SELECT to_regprocedure(
    'documentdb_api_internal.shard_key_qual(documentdb_core.bson,documentdb_core.bson,int8)')
    IS NOT NULL AS three_argument_marker;

SELECT documentdb_api.create_collection('shard_key_marker', 'by_tenant');
SELECT documentdb_api.shard_collection(
    'shard_key_marker', 'by_tenant', '{"tenantId":"hashed"}', false);
SELECT documentdb_api.create_collection('shard_key_marker', 'by_tuple');
SELECT documentdb_api.shard_collection(
    'shard_key_marker', 'by_tuple', '{"tenantId":"hashed","regionCode":"hashed"}', false);
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":1,"tenantId":1,"regionCode":"A"}');
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":2,"tenantId":"A","regionCode":"B"}');
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tuple', '{"_id":1,"tenantId":1,"regionCode":"A"}');
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'unsharded', '{"_id":1,"tenantId":1,"regionCode":"A"}');
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_key_marker","mode":"updateStats"}');
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_key_marker","mode":"updateStats"}');

-- Rewritten SQL exposes the marker and original shard specification before trimming.
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":{"$in":[1,2]}}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"count":"by_tenant","query":{"tenantId":1}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}');

-- No marker without a complete shard-hash qual, including collation-sensitive keys.
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tuple","filter":{"tenantId":1}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"unsharded","filter":{"tenantId":1}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":"a"},"collation":{"locale":"en","strength":2}}');
-- Numeric keys can still supply a binary shard hash under a non-default collation.
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"collation":{"locale":"en","strength":2}}');

-- Direct query-operator expansion and the custom point-lookup planner trim the marker.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}'
$cmd$);
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}';
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS ON)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1,"_id":1},"batchSize":1}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1,"_id":1},"batchSize":1}');

-- Ordinary scan paths must also remove the marker and preserve the real filters.
SET enable_indexscan TO off;
SET enable_bitmapscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1}'
$cmd$);
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1}';
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_pipeline('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}')
$cmd$);
SELECT document FROM bson_aggregation_pipeline('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}');
RESET enable_indexscan;
RESET enable_bitmapscan;

-- Serial index paths remove the synthetic null test but retain the hash bound.
SET enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1}'
$cmd$);
-- Early ordering runs before synthetic marker index clauses are trimmed.
BEGIN;
SET LOCAL documentdb.enableOrderByIdOnCostFunction TO on;
SET LOCAL documentdb.enableCompositeIndexPlanner TO off;
SET LOCAL enable_bitmapscan TO off;
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":3,"tenantId":1}');
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":4,"tenantId":2}');
-- A single shard equality supplies forward and backward primary-key ordering.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":1}}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":1}}');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}');
-- An object_id bound alone does not fix the leading shard column.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document -> '_id' AS id FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE object_id > '{"":1}'
ORDER BY bson_orderby(document, '{"_id":1}') DESC
$cmd$);
SELECT document -> '_id' AS id FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE object_id > '{"":1}'
ORDER BY bson_orderby(document, '{"_id":1}') DESC;
-- The binary primary key cannot supply collation-aware ordering.
SAVEPOINT collated_ids;
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":"Z","tenantId":1}');
SELECT documentdb_api.insert_one(
    'shard_key_marker', 'by_tenant', '{"_id":"a","tenantId":1}');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1},"collation":{"locale":"en","strength":2}}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1},"collation":{"locale":"en","strength":2}}');
ROLLBACK TO SAVEPOINT collated_ids;
-- Disabling the marker retains the same native backward ordering.
SET LOCAL documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}');
-- The late ordering hook also recognizes the shard equality.
SET LOCAL documentdb.enable_sharded_qual_planner_optimization TO on;
SET LOCAL documentdb.enableOrderByIdOnCostFunction TO off;
SET LOCAL documentdb.enable_order_by_id_on_cost_function_with_stats TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}')
$cmd$);
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1},"projection":{"_id":1},"sort":{"_id":-1}}');
ROLLBACK;
-- Without a real bound, preserve the sole marker-derived B-tree scan key.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed"}', shard_key_value)
$cmd$);
SELECT count(*) FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed"}', shard_key_value);
-- Parallel index paths receive the same provenance-based cleanup.
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SET documentdb.enablePlannerStatisticsNewCollections TO on;
SELECT documentdb_api.create_collection('shard_key_marker', 'parallel_tenant');
SELECT documentdb_api.shard_collection(
    'shard_key_marker', 'parallel_tenant', '{"tenantId":"hashed"}', false);
SELECT count(documentdb_api.insert_one('shard_key_marker', 'parallel_tenant',
    bson_build_document('_id'::text, i, 'tenantId'::text, i % 2)))
FROM generate_series(1, 5000) AS documents(i);
SELECT documentdb_api.compact(
    '{"compact":"parallel_tenant","$db":"shard_key_marker","mode":"updateStats"}');
SET enable_bitmapscan TO off;
SET min_parallel_index_scan_size TO 0;
SET min_parallel_table_scan_size TO 0;
SET parallel_setup_cost TO 0;
SET parallel_tuple_cost TO 0;
SET max_parallel_workers_per_gather TO 2;
SET parallel_leader_participation TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'parallel_tenant')
WHERE document @@ '{"tenantId":1}'
$cmd$);
SELECT count(*) FROM documentdb_api.collection('shard_key_marker', 'parallel_tenant')
WHERE document @@ '{"tenantId":1}';
-- Flag-off parallel paths retain native shard targeting without marker pruning.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'parallel_tenant')
WHERE document @@ '{"tenantId":1}'
$cmd$);
SELECT count(*) FROM documentdb_api.collection('shard_key_marker', 'parallel_tenant')
WHERE document @@ '{"tenantId":1}';
SET documentdb.enable_sharded_qual_planner_optimization TO on;
RESET min_parallel_index_scan_size;
RESET min_parallel_table_scan_size;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET max_parallel_workers_per_gather;
RESET parallel_leader_participation;
RESET enable_bitmapscan;
RESET documentdb.enablePerCollectionPlannerStatistics;
RESET documentdb.enablePlannerStatisticsNewCollections;
RESET enable_seqscan;
SELECT documentdb_api.drop_collection('shard_key_marker', 'parallel_tenant');

-- The disabled path omits the marker without losing shard targeting or results.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1}}');
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}'
$cmd$);
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}';
SELECT document FROM bson_aggregation_count('shard_key_marker',
    '{"count":"by_tenant","query":{"tenantId":1}}');
SET documentdb.enable_sharded_qual_planner_optimization TO on;

-- A supported schema must contain the marker when the feature is enabled.
BEGIN;
ALTER FUNCTION documentdb_api_internal.shard_key_qual(
    documentdb_core.bson, documentdb_core.bson, int8)
    RENAME TO shard_key_qual_unavailable;
SELECT documentdb_api_internal.invalidate_collection_cache();
SELECT to_regprocedure(
    'documentdb_api_internal.shard_key_qual(documentdb_core.bson,documentdb_core.bson,int8)')
    IS NULL AS marker_unavailable;
SAVEPOINT missing_marker;
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1}}');
ROLLBACK TO SAVEPOINT missing_marker;
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}');
ROLLBACK TO SAVEPOINT missing_marker;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}'
$cmd$);
ROLLBACK TO SAVEPOINT missing_marker;
SELECT document FROM documentdb_api.collection('shard_key_marker', 'by_tenant')
WHERE document @@ '{"tenantId":1,"_id":1}';
ROLLBACK TO SAVEPOINT missing_marker;
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1,"_id":1},"batchSize":1}');
ROLLBACK TO SAVEPOINT missing_marker;
SELECT document FROM bson_aggregation_pipeline('shard_key_marker',
    '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":1,"regionCode":"A"}}],"cursor":{}}');
ROLLBACK TO SAVEPOINT missing_marker;
SELECT document FROM bson_aggregation_count('shard_key_marker',
    '{"count":"by_tenant","query":{"tenantId":1}}');
ROLLBACK TO SAVEPOINT missing_marker;
-- Disabling the optimization must not require the marker.
SET LOCAL documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT document FROM bson_aggregation_find('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1,"_id":1},"batchSize":1}');
ROLLBACK;
-- Restore marker resolution without requiring another metadata-cache reset.
SELECT documentdb_api_internal.bson_get_rewritten_sql('shard_key_marker',
    '{"find":"by_tenant","filter":{"tenantId":1}}');

-- A plain SQL table keeps the explicit marker visible: its support function
-- must preserve row count and cost without collection planner statistics.
CREATE TEMP TABLE shard_key_marker_costs AS
SELECT bson_build_document('tenantId'::text, i) AS document,
       i::int8 AS shard_key_value
FROM generate_series(1, 10) AS i;
ANALYZE shard_key_marker_costs;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS ON)
SELECT document FROM shard_key_marker_costs
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS ON)
SELECT document FROM shard_key_marker_costs
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed"}', shard_key_value)
$cmd$);
SELECT count(*) FROM shard_key_marker_costs
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed"}', shard_key_value);

-- An explicit null-test index condition on nullable SQL data must remain.
INSERT INTO shard_key_marker_costs VALUES ('{"tenantId":null}', NULL);
CREATE INDEX shard_key_marker_null_test ON shard_key_marker_costs (shard_key_value);
SET enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT shard_key_value FROM shard_key_marker_costs
WHERE shard_key_value IS NOT NULL
$cmd$);
SELECT count(*) FROM shard_key_marker_costs WHERE shard_key_value IS NOT NULL;
RESET enable_seqscan;

DROP TABLE shard_key_marker_costs;
SELECT documentdb_api.drop_collection('shard_key_marker', 'by_tenant');
SELECT documentdb_api.drop_collection('shard_key_marker', 'by_tuple');
SELECT documentdb_api.drop_collection('shard_key_marker', 'unsharded');
RESET documentdb.enable_sharded_qual_planner_optimization;
RESET documentdb_core.enableCollation;
RESET search_path;
