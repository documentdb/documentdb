-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Covering-index candidate state (native planner and shard-qual optimization enabled):
--
-- | Case | Fully targeted predicate       | State     | Index-only control                |
-- |------|--------------------------------|-----------|-----------------------------------|
-- | I01  | Full tuple equality            | OPTIMIZED | I02 partial key; I11 equal range   |
-- | I03  | Nested $and                    | OPTIMIZED | I04 partial-key $and              |
-- | I05  | Singleton $in on both keys     | OPTIMIZED | I06 partial-key singleton $in     |
-- | I07  | Multi-value $in on both keys   | OPTIMIZED | I08 partial-key multi-value $in   |
-- | I09  | Nested $and / multi-value $in  | OPTIMIZED | I10 partial-key $and/$in          |
--
-- Previously suboptimal I01/I03/I05/I07/I09 now use Index Only Scan because
-- tuple_cover contains every scalar filter and projection path. Their
-- incomplete-key controls use the same covered access on the same index.
-- I11 remains result-equivalent: range bounds return exactly I01's projected
-- row without complete equality targeting; both now use index-only access.
-- Redundant shard-marker fullScan conditions are trimmed without changing
-- index-only scans or projected results. Explicit full-scan hints remain.
-- OPTIMIZED records covered access, not a measured cost-optimality claim.
-- Flag-off I01 retains its native hash Filter and is a compatibility control,
-- not a claim that a required correctness check may simply be removed.

SET search_path TO documentdb_api, documentdb_api_catalog, documentdb_core;
SET documentdb.next_collection_id TO 26720000;
SET documentdb.next_collection_index_id TO 26720000;
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SET documentdb.enablePlannerStatisticsNewCollections TO on;
SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.enable_sharded_qual_planner_optimization TO on;
\set shard_covering_previous_echo :ECHO

-- Logical sharding exercises local shard quals without cross-node execution.
SELECT documentdb_api.create_collection('shard_covering_plans', 'by_tuple');
SELECT documentdb_api.shard_collection(
    'shard_covering_plans', 'by_tuple',
    '{"tenantId":"hashed","regionCode":"hashed"}', false);

-- Independent scalar columns supply the complete projected-result oracle.
CREATE TEMP TABLE shard_covering_fixture AS
SELECT i AS id, (i - 1) % 100 AS tenant_id,
       'r' || ((i - 1) / 100 % 5)::text AS region_code,
       ((i - 1) / 100 % 10)::float8 + 0.25 AS sample_value
FROM generate_series(1, 1000) i;
SELECT COUNT(documentdb_api.insert_one('shard_covering_plans', 'by_tuple',
    bson_build_document(
        '_id'::text, id, 'tenantId'::text, tenant_id,
        'regionCode'::text, region_code, 'sampleValue'::text, sample_value,
        'payload'::text, repeat('x', 768))))
FROM shard_covering_fixture;

CREATE TEMP TABLE shard_covering_cases (
    case_id text PRIMARY KEY,
    command bson NOT NULL,
    expected bson[] NOT NULL
);
-- Emit constant command arguments at top level so query rewriting runs.
CREATE TEMP VIEW shard_covering_validation_commands AS
SELECT case_id,
       format($query$
           WITH actual AS MATERIALIZED (
               SELECT document FROM documentdb_api_catalog.bson_aggregation_find(
                   %L, %L::documentdb_core.bson)
           )
           SELECT %L AS case_id, pg_catalog.count(*) AS returned_rows,
                  COALESCE(pg_catalog.array_agg(document ORDER BY document),
                           ARRAY[]::documentdb_core.bson[])
                      OPERATOR(pg_catalog.=) %L::documentdb_core.bson[] AS correct_result
           FROM actual;
       $query$, 'shard_covering_plans', command::text, case_id, expected) AS result_sql
FROM shard_covering_cases;

-- Covering-index eligibility: all filter and projection paths below are scalar
-- and present in the same ordered index. Excluding _id avoids an uncovered
-- projection. Discourage other scan types, but do not force index-only: that
-- testing override can reconsider eligibility after shard quals are pruned.
-- Native eligibility accounts for the shard marker and redundant hash qual,
-- so complete targeting no longer blocks a fully covered projection.
-- Incomplete targeting needs no native hash qual and supplies the control.
SET documentdb.enableCompositeIndexPlanner TO on;
SET documentdb.enableIndexMetadataGlobalTracking TO on;
SET documentdb.enableIndexOnlyScanForFindProject TO on;
SET documentdb.enable_native_planner_index_only_scan TO on;
SET documentdb.forceIndexOnlyScanIfAvailable TO off;
SET enable_indexonlyscan TO on;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_covering_plans',
    '{"createIndexes":"by_tuple","indexes":[{"name":"tuple_cover","key":{"tenantId":1,"regionCode":1,"sampleValue":1},"storageEngine":{"enableOrderedIndex":true}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_covering_plans","mode":"updateStats"}');

INSERT INTO shard_covering_cases (case_id, command, expected)
SELECT case_id, command::bson,
       ARRAY(SELECT bson_build_document(
                 'tenantId'::text, tenant_id, 'regionCode'::text, region_code,
                 'sampleValue'::text, sample_value)
             FROM shard_covering_fixture
             WHERE tenant_id = ANY(tenants) AND
                   (regions IS NULL OR region_code = ANY(regions)) AND
                   sample_value >= 7.25
             ORDER BY tenant_id, region_code, sample_value)
FROM (VALUES
    ('I01 full tuple covering equality',
     '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], ARRAY['r2']::text[]),
    ('I02 partial tuple covering equality',
     '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], NULL::text[]),
    ('I03 full tuple covering nested $and',
     '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"$and":[{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], ARRAY['r2']::text[]),
    ('I04 partial tuple covering $and',
     '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"sampleValue":{"$gte":7.25}}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], NULL::text[]),
    ('I05 full tuple covering singleton $in',
     '{"find":"by_tuple","filter":{"tenantId":{"$in":[42]},"regionCode":{"$in":["r2"]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], ARRAY['r2']::text[]),
    ('I06 partial tuple covering singleton $in',
     '{"find":"by_tuple","filter":{"tenantId":{"$in":[42]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], NULL::text[]),
    ('I07 full tuple covering multi-value $in',
     '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42,43], ARRAY['r2','r4']::text[]),
    ('I08 partial tuple covering multi-value $in',
     '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42,43], NULL::text[]),
    ('I09 full tuple covering nested $and/$in',
     '{"find":"by_tuple","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"$and":[{"regionCode":{"$in":["r2","r4"]}},{"sampleValue":{"$gte":7.25}}]}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42,43], ARRAY['r2','r4']::text[]),
    ('I10 partial tuple covering $and/$in',
     '{"find":"by_tuple","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"sampleValue":{"$gte":7.25}}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42,43], NULL::text[]),
    ('I11 equivalent untargeted tuple range',
     '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":{"$gte":"r2","$lte":"r2"},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}',
     ARRAY[42], ARRAY['r2']::text[])
) cases(case_id, command, tenants, regions);

-- I01: OPTIMIZED: full-key equality now uses the covered projection.
-- I02: CONTROL: an incomplete tuple uses index-only access on the same index.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
-- I03: OPTIMIZED: nested $and now permits the covered projection.
-- I04: CONTROL: partial-key $and permits index-only access.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"$and":[{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"sampleValue":{"$gte":7.25}}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
-- I05: OPTIMIZED: a complete singleton $in target now permits index-only access.
-- I06: CONTROL: partial-key singleton $in permits index-only access.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42]},"regionCode":{"$in":["r2"]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
-- I07: OPTIMIZED: multiple complete $in targets now permit index-only access.
-- I08: CONTROL: incomplete $in targeting permits index-only access.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
-- I09: OPTIMIZED: complete nested $and/$in targeting now permits index-only access.
-- I10: CONTROL: partial-key $and/$in permits index-only access.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"$and":[{"regionCode":{"$in":["r2","r4"]}},{"sampleValue":{"$gte":7.25}}]}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"sampleValue":{"$gte":7.25}}]},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
-- I11 returns exactly I01's projected row using equivalent range bounds.
-- No tuple equality is extracted, so this control can use an index-only scan
-- without changing the covered fields or the number of matching documents.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":{"$gte":"r2","$lte":"r2"},"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_covering_validation_commands WHERE case_id LIKE 'I%' ORDER BY case_id \gexec
\set ECHO :shard_covering_previous_echo

-- Flag-off control: native hash targeting alone also prevents index-only access;
-- removing the planner-only marker does not make the fully covered query eligible.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}},"projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_covering_validation_commands
WHERE case_id IN ('I01 full tuple covering equality', 'I02 partial tuple covering equality')
ORDER BY case_id \gexec
\set ECHO :shard_covering_previous_echo

-- An explicit full-scan hint must still return all projected rows.
SET documentdb.enable_sharded_qual_planner_optimization TO on;
INSERT INTO shard_covering_cases (case_id, command, expected)
SELECT 'F01 explicit full-scan hint',
       '{"find":"by_tuple","filter":{},"hint":"tuple_cover","projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}'::bson,
       ARRAY(SELECT bson_build_document(
                 'tenantId'::text, tenant_id, 'regionCode'::text, region_code,
                 'sampleValue'::text, sample_value)
             FROM shard_covering_fixture ORDER BY tenant_id, region_code, sample_value);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_covering_plans', '{"find":"by_tuple","filter":{},"hint":"tuple_cover","projection":{"_id":0,"tenantId":1,"regionCode":1,"sampleValue":1}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_covering_validation_commands
WHERE case_id = 'F01 explicit full-scan hint' \gexec
\set ECHO :shard_covering_previous_echo

-- A directly supplied range has no shard-marker provenance and remains indexed.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_covering_plans', 'by_tuple')
WHERE document @<> '{"tenantId":{"fullScan":true}}'::bson
  AND documentdb_api_internal.bson_dollar_index_hint(
      document, 'tuple_cover', '{}', false)
$cmd$);
SELECT 'F02 explicit full-scan range' AS case_id, count(*) AS returned_rows,
       count(*) = (SELECT count(*) FROM shard_covering_fixture) AS correct_result
FROM documentdb_api.collection('shard_covering_plans', 'by_tuple')
WHERE document @<> '{"tenantId":{"fullScan":true}}'::bson
  AND documentdb_api_internal.bson_dollar_index_hint(
      document, 'tuple_cover', '{}', false);

-- A sole marker-derived full scan still supplies the ordered scan's anchor.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api.collection('shard_covering_plans', 'by_tuple')
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed","regionCode":"hashed"}', shard_key_value)
  AND documentdb_api_internal.bson_dollar_index_hint(
      document, 'tuple_cover', '{}', false)
$cmd$);
SELECT 'F03 sole marker full scan' AS case_id, count(*) AS returned_rows,
       count(*) = (SELECT count(*) FROM shard_covering_fixture) AS correct_result
FROM documentdb_api.collection('shard_covering_plans', 'by_tuple')
WHERE documentdb_api_internal.shard_key_qual(
    document, '{"tenantId":"hashed","regionCode":"hashed"}', shard_key_value)
  AND documentdb_api_internal.bson_dollar_index_hint(
      document, 'tuple_cover', '{}', false);

SELECT documentdb_api.drop_collection('shard_covering_plans', 'by_tuple');
DROP VIEW shard_covering_validation_commands;
DROP TABLE shard_covering_cases, shard_covering_fixture;
RESET documentdb.enablePerCollectionPlannerStatistics;
RESET documentdb.enablePlannerStatisticsNewCollections;
RESET documentdb.defaultUseCompositeOpClass;
RESET documentdb.enableCompositeIndexPlanner;
RESET documentdb.enableIndexMetadataGlobalTracking;
RESET documentdb.enableIndexOnlyScanForFindProject;
RESET documentdb.enable_native_planner_index_only_scan;
RESET documentdb.forceIndexOnlyScanIfAvailable;
RESET enable_indexonlyscan;
RESET enable_seqscan;
RESET enable_bitmapscan;
RESET documentdb.enable_sharded_qual_planner_optimization;
RESET search_path;
\unset shard_covering_previous_echo
