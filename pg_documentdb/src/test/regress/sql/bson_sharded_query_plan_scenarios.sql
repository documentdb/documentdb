-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Suboptimal candidate summary (indexed phase unless a variant is named):
--
-- | Cases                                    | Observed extra work                    | Why it is a candidate                         |
-- |------------------------------------------|----------------------------------------|-----------------------------------------------|
-- | S08                                      | Two overlapping RUM bitmaps            | Broader OR branch already covers the other.   |
-- | P01; P02                                 | Bitmap versus index scan               | Selectivity/startup cost may favor a scan.    |
-- | S21 bitmap alternative                   | Document _id range Filter              | Native object_id bounds repeat the range.    |
--
-- C05/A03 now use tuple-covering RUM bounds without a hash-only bitmap.
-- Redundant hash bitmap intersections are avoided or trimmed.
-- OPTIMIZED below means redundant work was removed, not that the chosen plan
-- is optimal. P01/P02 compare selected bitmaps with index-scan alternatives;
-- removing a bitmap child alone does not reconsider their selectivity and cost.
-- O09/O10 primary-key hints supply ordering without Sort or duplicate _id filters.
-- Synthetic B-tree IS NOT NULL and redundant RUM fullScan clauses from the shard
-- marker are trimmed after path generation. Explicit scan clauses remain.
-- Bitmap rechecks can also retain the always-true shard_key_qual marker.
-- Redundant runtime shard-hash filters are trimmed for complete single and
-- multi-path keys, including IN, nested AND/OR, count, and trailing-key queries.
-- Required lossy BSON rechecks, document checks for hash collisions, and
-- predicates on partial keys must remain.
-- Full raw plans and correctness controls follow.

SET search_path TO documentdb_api, documentdb_api_catalog, documentdb_core;
SET documentdb.next_collection_id TO 9920000;
SET documentdb.next_collection_index_id TO 9920000;
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SET documentdb.enablePlannerStatisticsNewCollections TO on;
SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.enableCompositeIndexPlanner TO off;
SET documentdb_core.enableCollation TO on;
SET enable_seqscan TO on;
SET enable_bitmapscan TO on;
SET enable_indexscan TO on;
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET documentdb.enable_support_function_id_pushdown TO off;
\set shard_plan_previous_echo :ECHO

-- Keep setup committed and refresh only these collections' statistics.
-- Logical sharding exercises local planner quals, not cross-node execution.
SELECT documentdb_api.create_collection('shard_query_plans', 'by_tenant');
SELECT documentdb_api.shard_collection(
    'shard_query_plans', 'by_tenant', '{"tenantId":"hashed"}', false);
SELECT documentdb_api.create_collection('shard_query_plans', 'by_tuple');
SELECT documentdb_api.shard_collection(
    'shard_query_plans', 'by_tuple', '{"tenantId":"hashed","regionCode":"hashed"}', false);

-- Independent SQL columns provide the result oracle for the document queries.
CREATE TEMP TABLE shard_plan_fixture AS
WITH values AS MATERIALIZED (
    SELECT i AS id, (i - 1) % 100 AS tenant_id,
           'r' || ((i - 1) / 100 % 5)::text AS region_code,
           ((i - 1) / 100 % 10)::float8 + 0.25 AS sample_value
    FROM generate_series(1, 1000) i
)
SELECT *, bson_build_document(
    '_id'::text, id, 'tenantId'::text, tenant_id,
    'regionCode'::text, region_code, 'sampleValue'::text, sample_value,
    'payload'::text, repeat('x', 768)) AS document
FROM values;
INSERT INTO shard_plan_fixture VALUES
    (1001, NULL, 'r2', 9.25, '{"_id":1001,"regionCode":"r2","sampleValue":9.25}'),
    (1002, NULL, 'r2', 9.25, '{"_id":1002,"tenantId":null,"regionCode":"r2","sampleValue":9.25}');
SELECT COUNT(documentdb_api.insert_one('shard_query_plans', 'by_tenant', document))
FROM shard_plan_fixture;
SELECT COUNT(documentdb_api.insert_one('shard_query_plans', 'by_tuple', document))
FROM shard_plan_fixture;
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_query_plans","mode":"updateStats"}');
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_query_plans","mode":"updateStats"}');

CREATE TEMP TABLE shard_plan_cases (
    case_id text PRIMARY KEY,
    api_name text NOT NULL CHECK (api_name IN (
        'bson_aggregation_find', 'bson_aggregation_count', 'bson_aggregation_pipeline')),
    command bson NOT NULL,
    expected bson[] NOT NULL,
    ordered boolean NOT NULL DEFAULT false
);
INSERT INTO shard_plan_cases (case_id, api_name, command, expected, ordered)
SELECT case_id, 'bson_aggregation_find', command::bson,
       ARRAY(SELECT bson_build_document('id'::text, id) -> 'id'
             FROM unnest(expected_ids) WITH ORDINALITY AS wanted(id, ordinal)
             ORDER BY ordinal),
       ordered
FROM (VALUES
    ('S01 implicit equality', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S02 explicit $eq', '{"find":"by_tenant","filter":{"tenantId":{"$eq":42},"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S03 multi-value $in', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IN (42,43) AND sample_value >= 9.25 ORDER BY id), false),
    ('S04 singleton $in', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42]},"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S05 duplicate $in values', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,42,43]},"sampleValue":{"$gte":9.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IN (42,43) AND sample_value >= 9.25 ORDER BY id), false),
    ('S06 empty $in', '{"find":"by_tenant","filter":{"tenantId":{"$in":[]},"sampleValue":{"$gte":7.25}}}',
     ARRAY[]::int[], false),
    ('S07 nested $and', '{"find":"by_tenant","filter":{"$and":[{"tenantId":42},{"$and":[{"tenantId":{"$in":[42,43]}},{"sampleValue":{"$gte":7.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S08 overlapping $or of $ands', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S09 different-key $or of $ands', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]},{"$and":[{"tenantId":43},{"sampleValue":{"$gte":9.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE (tenant_id = 42 AND sample_value >= 8.25) OR (tenant_id = 43 AND sample_value >= 9.25) ORDER BY id), false),
    ('S10 untargeted $or branch', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]},{"sampleValue":{"$gte":9.25}}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE (tenant_id = 42 AND sample_value >= 8.25) OR sample_value >= 9.25 ORDER BY id), false),
    ('S11 contradictory $and', '{"find":"by_tenant","filter":{"$and":[{"tenantId":42},{"tenantId":43}]}}',
     ARRAY[]::int[], false),
    ('S12 no shard predicate', '{"find":"by_tenant","filter":{"sampleValue":{"$gte":9.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE sample_value >= 9.25 ORDER BY id), false),
    ('S13 shard equality only', '{"find":"by_tenant","filter":{"tenantId":42}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 ORDER BY id), false),
    ('S14 sorted limit', '{"find":"by_tenant","filter":{"tenantId":42},"sort":{"sampleValue":-1},"limit":3}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 ORDER BY sample_value DESC LIMIT 3), true),
    ('S15 shard equality and id range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 700 ORDER BY id), false),
    ('S16 null and missing shard values', '{"find":"by_tenant","filter":{"tenantId":null,"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IS NULL AND sample_value >= 7.25 ORDER BY id), false),
    ('S17 numerically equivalent long key', '{"find":"by_tenant","filter":{"tenantId":{"$eq":{"$numberLong":"42"}},"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('S18 intersecting $in predicates', '{"find":"by_tenant","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"tenantId":{"$in":[43,44]}},{"sampleValue":{"$gte":9.25}}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 43 AND sample_value >= 9.25 ORDER BY id), false),
    ('S19 shard range without equality', '{"find":"by_tenant","filter":{"tenantId":{"$gte":42,"$lt":44},"sampleValue":{"$gte":9.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id >= 42 AND tenant_id < 44 AND sample_value >= 9.25 ORDER BY id), false),
    ('S20 shard equality and id equality', '{"find":"by_tenant","filter":{"tenantId":42,"_id":43}}',
     ARRAY[43], false),
    ('S21 shard equality and broad id range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id), false),
    ('M01 full tuple equality', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('M02 full tuple $eq', '{"find":"by_tuple","filter":{"tenantId":{"$eq":42},"regionCode":{"$eq":"r2"},"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('M03 $in on both tuple components', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]},"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IN (42,43) AND region_code IN ('r2','r4') AND sample_value >= 7.25 ORDER BY id), false),
    ('M04 nested full-tuple $and', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"$and":[{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('M05 $or of full-tuple $ands', '{"find":"by_tuple","filter":{"$or":[{"$and":[{"tenantId":42},{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"tenantId":43},{"regionCode":"r4"},{"sampleValue":{"$gte":7.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE ((tenant_id = 42 AND region_code = 'r2') OR (tenant_id = 43 AND region_code = 'r4')) AND sample_value >= 7.25 ORDER BY id), false),
    ('M06 leading shard component only', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('M07 trailing shard component only', '{"find":"by_tuple","filter":{"regionCode":"r2","sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('M08 $or with an incomplete tuple', '{"find":"by_tuple","filter":{"$or":[{"$and":[{"tenantId":42},{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"regionCode":"r4"},{"sampleValue":{"$gte":9.25}}]}]}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE (tenant_id = 42 AND region_code = 'r2' AND sample_value >= 7.25) OR (region_code = 'r4' AND sample_value >= 9.25) ORDER BY id), false),
    ('M09 contradictory tuple component', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"regionCode":"r2"},{"regionCode":"r3"}]}}',
     ARRAY[]::int[], false),
    ('M10 null tuple component', '{"find":"by_tuple","filter":{"tenantId":null,"regionCode":"r2","sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IS NULL AND region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('M11 case-insensitive tuple comparison', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND lower(region_code) = lower('R2') AND sample_value >= 7.25 ORDER BY id), false),
    ('M12 binary tuple comparison', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}}}',
     ARRAY[]::int[], false),
    ('M13 $in on one tuple component', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":"r2","sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id IN (42,43) AND region_code = 'r2' AND sample_value >= 7.25 ORDER BY id), false),
    ('P01 selective find', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25 ORDER BY id), false),
    ('P03 collated find limit', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":9.25},"regionCode":"R4"},"limit":1,"collation":{"locale":"en","strength":2}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 9.25 AND lower(region_code) = lower('R4') ORDER BY id), false),
    ('O01 tenant sort broad range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"tenantId":1}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id), false),
    ('O02 id sort broad range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id), true),
    ('O03 id sort selective range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}},"sort":{"_id":1}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 700 ORDER BY id), true),
    ('O04 id sort singleton range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 900 ORDER BY id), true),
    ('O05 backward id sort limit', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":-1},"limit":3}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id DESC LIMIT 3), true),
    ('O06 collated id sort limit', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"limit":3,"collation":{"locale":"en","strength":2}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id LIMIT 3), true),
    ('O07 ordered primary alternative', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1},"hint":"_id_"}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 900 ORDER BY id), true),
    ('O08 id sort two-row range', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1}}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 800 ORDER BY id), true),
    ('O09 two-row primary alternative', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1},"hint":"_id_"}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 800 ORDER BY id), true),
    ('O10 broad primary alternative', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"hint":"_id_"}',
     ARRAY(SELECT id FROM shard_plan_fixture WHERE tenant_id = 42 AND id > 5 ORDER BY id), true)
) AS cases(case_id, command, expected_ids, ordered);

INSERT INTO shard_plan_cases (case_id, api_name, command, expected)
SELECT case_id, 'bson_aggregation_count', command::bson,
       ARRAY[bson_build_document('n'::text, expected_count) -> 'n']
FROM (VALUES
    ('C01 single-key equality', '{"count":"by_tenant","query":{"tenantId":42,"sampleValue":{"$gte":7.25}}}', 3),
    ('C02 single-key $in', '{"count":"by_tenant","query":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}', 2),
    ('C03 skip and limit', '{"count":"by_tenant","query":{"tenantId":42},"skip":1,"limit":2}', 2),
    ('C04 full tuple', '{"count":"by_tuple","query":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}', 1),
    ('C05 tuple $or', '{"count":"by_tuple","query":{"$or":[{"tenantId":42,"regionCode":"r2"},{"tenantId":43,"regionCode":"r4"}]}}', 4),
    ('C06 empty $in', '{"count":"by_tenant","query":{"tenantId":{"$in":[]}}}', 0),
    ('C07 collated tuple count', '{"count":"by_tuple","query":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}', 1)
) AS cases(case_id, command, expected_count);

INSERT INTO shard_plan_cases (case_id, api_name, command, expected, ordered) VALUES
    ('A01 match and count', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$count":"total"}]}',
     ARRAY['{"total":3}'::bson], false),
    ('A02 separate match stages and group', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":42}},{"$match":{"regionCode":"r2","sampleValue":{"$gte":7.25}}},{"$group":{"_id":"$regionCode","total":{"$sum":1}}}]}',
     ARRAY['{"_id":"r2","total":1}'::bson], false),
    ('A03 tuple $in and grouped counts', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]}}},{"$group":{"_id":"$regionCode","total":{"$sum":1}}}]}',
     ARRAY['{"_id":"r2","total":4}'::bson,'{"_id":"r4","total":4}'::bson], false),
    ('A04 match sort limit project', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42}},{"$sort":{"sampleValue":-1}},{"$limit":3},{"$project":{"_id":1,"sampleValue":1}}]}',
     ARRAY['{"_id":943,"sampleValue":9.25}'::bson,'{"_id":843,"sampleValue":8.25}'::bson,'{"_id":743,"sampleValue":7.25}'::bson], true),
    ('A05 empty match and count', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":{"$in":[]},"regionCode":"r2"}},{"$count":"total"}]}',
     ARRAY['{"total":0}'::bson], false),
    ('A06 collated tuple match and count', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}}},{"$count":"total"}],"collation":{"locale":"en","strength":2}}',
     ARRAY['{"total":1}'::bson], false),
    ('P02 sorted aggregate limit', 'bson_aggregation_pipeline',
     '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$sort":{"sampleValue":-1}},{"$limit":1},{"$project":{"_id":1,"sampleValue":1}}]}',
     ARRAY(SELECT bson_build_document('_id'::text, id, 'sampleValue'::text, sample_value)
           FROM shard_plan_fixture WHERE tenant_id = 42 AND sample_value >= 7.25
           ORDER BY sample_value DESC LIMIT 1), true);

-- The matrix validates results only. Every plan is printed explicitly below.
-- Complete arrays catch duplicates, omissions, and wrong ordering.
-- Emit constant API arguments in top-level SELECTs so query rewriting runs.
CREATE TEMP VIEW shard_plan_validation_commands AS
SELECT case_id,
       format($query$
           WITH actual AS MATERIALIZED (
               SELECT document FROM documentdb_api_catalog.%I(%L, %L::documentdb_core.bson)
           )
           SELECT %L AS case_id, pg_catalog.count(*) AS returned_rows,
                  COALESCE(pg_catalog.array_agg(%s%s), ARRAY[]::documentdb_core.bson[])
                      OPERATOR(pg_catalog.=) %L::documentdb_core.bson[] AS correct_result
           FROM actual;
       $query$, api_name, 'shard_query_plans', command::text, case_id, result_expression,
                CASE WHEN ordered THEN '' ELSE ' ORDER BY ' || result_expression END,
                expected) AS result_sql
FROM (
    SELECT *, CASE api_name
        WHEN 'bson_aggregation_find' THEN 'documentdb_core.bson_get_value(document, ''_id'')'
        WHEN 'bson_aggregation_count' THEN 'documentdb_core.bson_get_value(document, ''n'')'
        WHEN 'bson_aggregation_pipeline' THEN 'document'
    END AS result_expression
    FROM shard_plan_cases
) cases;

-- CONTROL: only the default primary key exists. Complete equality/IN targeting
-- should bound its shard hash; an incomplete tuple cannot supply that hash.
-- S01: primary-key bitmap bounded by the shard hash, not a sequential scan.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S03: primary-key bitmap for the two shard hashes, using OR or ANY bounds.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- M01: complete tuple supplies the primary-key hash bound.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M06: incomplete tuple cannot derive a hash; sequential scan is a valid fallback.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);

\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('S01 implicit equality', 'S03 multi-value $in',
                  'M01 full tuple equality', 'M06 leading shard component only')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tenant","indexes":[{"name":"tenant_sample","key":{"tenantId":1,"sampleValue":1}}]}',
    true);
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tuple","indexes":[{"name":"tenant_region_sample","key":{"tenantId":1,"regionCode":1,"sampleValue":1}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_query_plans","mode":"updateStats"}');
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_query_plans","mode":"updateStats"}');

-- Compound indexes containing every shard-key path.
-- Candidate labels identify extra scans, filters, or sorting, not permission to remove required
-- lossy BSON rechecks or document shard-key checks that protect against collisions.

-- S01: OPTIMIZED: RUM bounds need no hash-only primary-key bitmap.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S02: OPTIMIZED: explicit $eq needs no redundant BitmapAnd.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$eq":42},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S03: OPTIMIZED: complete-key IN needs no runtime shard-hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- S04: OPTIMIZED: singleton $in needs no redundant hash bitmap.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42]},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S05: OPTIMIZED: duplicate IN values need no runtime shard-hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- S06: CONTROL: empty $in folds to Result without scanning.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[]},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S07: OPTIMIZED: nested AND retains full RUM bounds without a runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$and":[{"tenantId":42},{"$and":[{"tenantId":{"$in":[42,43]}},{"sampleValue":{"$gte":7.25}}]}]}}')
$cmd$);
-- S08: SUBOPTIMAL CANDIDATE: the broader RUM OR branch already covers the other.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]}]}}')
$cmd$);
-- S09: OPTIMIZED: complete-key OR branches need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]},{"$and":[{"tenantId":43},{"sampleValue":{"$gte":9.25}}]}]}}')
$cmd$);
-- S10: CONTROL: an untargeted OR branch prevents a global shard-hash restriction.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$or":[{"$and":[{"tenantId":42},{"sampleValue":{"$gte":8.25}}]},{"sampleValue":{"$gte":9.25}}]}}')
$cmd$);
-- S11: CONTROL: contradictory shard predicates return no documents.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$and":[{"tenantId":42},{"tenantId":43}]}}')
$cmd$);
-- S12: CONTROL: sampleValue-only query has neither a hash nor a leading index bound.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- S13: OPTIMIZED: shard-only equality needs only the RUM bitmap.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42}}')
$cmd$);
-- S14: OPTIMIZED: no redundant hash bitmap before the sort and limit.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42},"sort":{"sampleValue":-1},"limit":3}')
$cmd$);
-- S15: CONTROL: primary key supplies both hash and document-id range bounds.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}}}')
$cmd$);
-- S16: OPTIMIZED: null/missing key matches need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":null,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S17: OPTIMIZED: numerically equivalent long key needs no redundant BitmapAnd.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$eq":{"$numberLong":"42"}},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S18: CONTROL: intersecting INs use RUM without a residual shard-hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"$and":[{"tenantId":{"$in":[42,43]}},{"tenantId":{"$in":[43,44]}},{"sampleValue":{"$gte":9.25}}]}}')
$cmd$);
-- S19: CONTROL: shard ranges give document bounds, not hash-equality targeting.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$gte":42,"$lt":44},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- S20: CONTROL: primary-key point lookup; keep the document check for collisions.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":43}}')
$cmd$);

-- M01: OPTIMIZED: complete tuple bounds need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M02: OPTIMIZED: explicit tuple $eq needs no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":{"$eq":42},"regionCode":{"$eq":"r2"},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M03: OPTIMIZED: both IN components are bounded without runtime hash filtering.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]},"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M04: OPTIMIZED: nested complete-tuple AND needs no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"$and":[{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]}]}}')
$cmd$);
-- M05: OPTIMIZED: full-tuple OR bounds need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"$or":[{"$and":[{"tenantId":42},{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"tenantId":43},{"regionCode":"r4"},{"sampleValue":{"$gte":7.25}}]}]}}')
$cmd$);
-- M06: CONTROL: partial tuple uses the leading index path without a full hash.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M07: CONTROL: missing leading key and incomplete tuple permit a sequential scan.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M08: CONTROL: an incomplete-tuple OR branch prevents a global hash restriction.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"$or":[{"$and":[{"tenantId":42},{"regionCode":"r2"},{"sampleValue":{"$gte":7.25}}]},{"$and":[{"regionCode":"r4"},{"sampleValue":{"$gte":9.25}}]}]}}')
$cmd$);
-- M09: CONTROL: contradictory tuple component returns no documents.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"$and":[{"tenantId":42},{"regionCode":"r2"},{"regionCode":"r3"}]}}')
$cmd$);
-- M10: OPTIMIZED: null tuple component needs no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":null,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M11: CONTROL: collated strings cannot use binary hash targeting or this binary index.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}')
$cmd$);
-- M12: CONTROL: binary comparison distinguishes R2 from r2.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- M13: OPTIMIZED: single-component IN needs no full-tuple runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":{"$in":[42,43]},"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);

-- C01: OPTIMIZED: count needs no redundant primary-key BitmapAnd.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tenant","query":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- C02: OPTIMIZED: IN count needs no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tenant","query":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- C03: OPTIMIZED: no redundant hash bitmap below count's skip/limit.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tenant","query":{"tenantId":42},"skip":1,"limit":2}')
$cmd$);
-- C04: OPTIMIZED: full-tuple count needs no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tuple","query":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
-- C05: OPTIMIZED: tuple-covering RUM OR no longer intersects a hash-only bitmap.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tuple","query":{"$or":[{"tenantId":42,"regionCode":"r2"},{"tenantId":43,"regionCode":"r4"}]}}')
$cmd$);
-- C06: CONTROL: empty IN count folds to Result and returns n:0.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tenant","query":{"tenantId":{"$in":[]}}}')
$cmd$);
-- C07: CONTROL: non-default collation falls back without binary hash targeting.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tuple","query":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}')
$cmd$);

-- A01: OPTIMIZED: match/count needs no redundant hash bitmap.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$count":"total"}]}')
$cmd$);
-- A02: CONTROL: RUM bounds cover both match stages without a runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":42}},{"$match":{"regionCode":"r2","sampleValue":{"$gte":7.25}}},{"$group":{"_id":"$regionCode","total":{"$sum":1}}}]}')
$cmd$);
-- A03: OPTIMIZED: grouped tuple IN needs no hash-only bitmap for its four tuples.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":{"$in":[42,43]},"regionCode":{"$in":["r2","r4"]}}},{"$group":{"_id":"$regionCode","total":{"$sum":1}}}]}')
$cmd$);
-- A04: OPTIMIZED: no redundant hash bitmap before sort/limit/project.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42}},{"$sort":{"sampleValue":-1}},{"$limit":3},{"$project":{"_id":1,"sampleValue":1}}]}')
$cmd$);
-- A05: CONTROL: empty scan folds to Result; the direct SQL aggregate emits total:0.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":{"$in":[]},"regionCode":"r2"}},{"$count":"total"}]}')
$cmd$);
-- A06: CONTROL: collated match/count avoids binary shard hashing.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}}},{"$count":"total"}],"collation":{"locale":"en","strength":2}}')
$cmd$);

\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

SET documentdb.enableCompositeIndexPlanner TO on;
-- Composite index planner enabled: retain raw plans for the alternative setting.
-- S01: OPTIMIZED: the redundant hash bitmap is trimmed with this planner enabled.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
-- S03: OPTIMIZED: the runtime hash filter is trimmed with this planner enabled.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- M01: OPTIMIZED: full-tuple RUM bounds need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('S01 implicit equality', 'S03 multi-value $in', 'M01 full tuple equality')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo
SET documentdb.enableCompositeIndexPlanner TO off;

-- Matching non-default collation must exercise an index path as well as the
-- binary-index fallback above, without introducing binary string hash targeting.
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tuple","indexes":[{"name":"tenant_region_sample_ci","key":{"tenantId":1,"regionCode":1,"sampleValue":1},"collation":{"locale":"en","strength":2}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_query_plans","mode":"updateStats"}');
-- CONTROL: matching collation uses the index for find, count, and aggregation,
-- without an invalid binary shard-hash restriction.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_count('shard_query_plans', '{"count":"by_tuple","query":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}},"collation":{"locale":"en","strength":2}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tuple","pipeline":[{"$match":{"tenantId":42,"regionCode":"R2","sampleValue":{"$gte":7.25}}},{"$count":"total"}],"collation":{"locale":"en","strength":2}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('M11 case-insensitive tuple comparison', 'C07 collated tuple count',
                  'A06 collated tuple match and count')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo
CALL documentdb_api.drop_indexes('shard_query_plans',
    '{"dropIndexes":"by_tuple","index":"tenant_region_sample_ci"}');
RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;

-- Cost-sensitive candidates: removing a redundant bitmap does not prove that
-- the remaining bitmap is preferable to an index scan. Compare the same data,
-- indexes, predicates, and results under three settings. Disabling bitmap scans
-- exposes an alternative; it does not prove that alternative is faster.
-- P01: SUBOPTIMAL CANDIDATE: three matches out of 1002 may not justify a bitmap.
-- P02: SUBOPTIMAL CANDIDATE: sorted LIMIT also depends on startup and sort cost.
-- P03: CONTROL: collation prevents this binary RUM index from supplying bounds;
-- the hash-only primary-key bitmap must not be pruned without another bound.
-- Selected plans with shard-qual pruning enabled.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$sort":{"sampleValue":-1}},{"$limit":1},{"$project":{"_id":1,"sampleValue":1}}]}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":9.25},"regionCode":"R4"},"limit":1,"collation":{"locale":"en","strength":2}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'P0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

-- CONTROL: disable the feature to retain the hash clause and original bitmap.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$sort":{"sampleValue":-1}},{"$limit":1},{"$project":{"_id":1,"sampleValue":1}}]}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":9.25},"regionCode":"R4"},"limit":1,"collation":{"locale":"en","strength":2}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'P0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

-- ALTERNATIVE: re-enable pruning but discourage bitmap scans. Keep predicates
-- unchanged so an index-scan alternative cannot silently omit a required qual.
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET enable_bitmapscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('shard_query_plans', '{"aggregate":"by_tenant","pipeline":[{"$match":{"tenantId":42,"sampleValue":{"$gte":7.25}}},{"$sort":{"sampleValue":-1}},{"$limit":1},{"$project":{"_id":1,"sampleValue":1}}]}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":9.25},"regionCode":"R4"},"limit":1,"collation":{"locale":"en","strength":2}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'P0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo
SET enable_bitmapscan TO on;

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tenant","indexes":[{"name":"tenant_id","key":{"tenantId":1,"_id":1}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_query_plans","mode":"updateStats"}');
-- CONTROL: even with a tenantId/_id RUM index, the primary key supplies both
-- hash and document-id bounds without an intersection for these predicates.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":43}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('S15 shard equality and id range', 'S20 shard equality and id equality')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

-- S21: competing bounds: shard equality plus _id > 5 can be bounded by either
-- the tenantId/_id RUM index or the primary key. The selected index scan is a
-- control against an unnecessary BitmapAnd. Also expose the bitmap alternative:
-- if both branches remain, one repeats bounds already supplied by the other.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id = 'S21 shard equality and broad id range' \gexec
\set ECHO :shard_plan_previous_echo
-- CONTROL: retain the shard clause with the optimization disabled.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id = 'S21 shard equality and broad id range' \gexec
\set ECHO :shard_plan_previous_echo
-- CONTROL: inspect the bitmap alternative without claiming it was selected
-- under the normal settings above.
-- SUBOPTIMAL: the document _id > 5 Filter repeats the native object_id bounds.
-- The document tenantId check is still required to protect against hash collisions.
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET enable_indexscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id = 'S21 shard equality and broad id range' \gexec
\set ECHO :shard_plan_previous_echo
SET enable_indexscan TO on;
-- ALTERNATIVE: allow an index scan over the same shard and document-id bounds.
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET enable_bitmapscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id = 'S21 shard equality and broad id range' \gexec
\set ECHO :shard_plan_previous_echo
SET enable_bitmapscan TO on;

-- Ordering-sensitive comparisons with the tenantId/_id RUM index present.
-- Replace the unordered RUM index with an explicitly ordered index; otherwise
-- an Index Scan over the same keys need not provide the requested ordering.
CALL documentdb_api.drop_indexes('shard_query_plans',
    '{"dropIndexes":"by_tenant","index":"tenant_id"}');
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tenant","indexes":[{"name":"tenant_id","key":{"tenantId":1,"_id":1},"enableOrderedIndex":1}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_query_plans","mode":"updateStats"}');
SET documentdb.enableCompositeIndexPlanner TO on;
-- O01 is the exact tenant-sorted query. All tenantId values are 42, so ties
-- have no required document-id order; its oracle checks the complete result set.
-- O02-O04 sort by the nonconstant _id and change the cutoff from 5 to 700 to 900
-- (10, 3, and 1 matches). O05 checks backward ordering and LIMIT startup cost.
-- An index-scan alternative proves sort avoidance only when it has no Sort,
-- not merely because its scan node differs from the selected bitmap plan.
-- O06 retains the collation-aware ordering fallback and verifies its order.
-- O08/O09 cover the two-row cutoff between O03's three and O04's one match.
-- O02/O03/O05/O08 retain native primary-key ordering with the shard-qual
-- optimization both enabled and disabled.
-- O04 still needs Sort over its RUM scan; O07/O09 use ordered primary-key scans.
-- With id support pushdown, unhinted RUM bitmaps still need Sort; primary-key
-- hints retain native ordering without duplicate document _id filters.
-- Do not attribute an unchanged shard-qual flag-off plan to shard-qual pruning.
-- Selected plans with both scan types enabled and shard-qual pruning enabled.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"tenantId":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":-1},"limit":3}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"limit":3,"collation":{"locale":"en","strength":2}}')
$cmd$);
-- O08/O09: compare the two-row cutoff with an ordered primary-key alternative.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1},"hint":"_id_"}')
$cmd$);
-- O07: hint only the access path; keep O04's predicates and requested ordering.
-- This hinted primary-key scan supplies the order without Sort.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1},"hint":"_id_"}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'O0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

-- CONTROL: the same predicates and requested ordering with pruning disabled.
SET documentdb.enable_sharded_qual_planner_optimization TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"tenantId":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":-1},"limit":3}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"limit":3,"collation":{"locale":"en","strength":2}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'O0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

-- ALTERNATIVE: re-enable pruning and discourage bitmap scans. Retain the full
-- sort nodes/order-by conditions so a residual Sort cannot masquerade as pushdown.
SET documentdb.enable_sharded_qual_planner_optimization TO on;
SET enable_bitmapscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"tenantId":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":700}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":900}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":-1},"limit":3}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"limit":3,"collation":{"locale":"en","strength":2}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands WHERE case_id LIKE 'O0%' ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo
SET enable_bitmapscan TO on;

-- Id support pushdown changes predicate representation and selectivity.
-- Both scan types and shard-qual pruning remain enabled for this comparison.
-- O01/O02 no longer intersect a primary-key bitmap, but their RUM bitmap needs
-- Sort and a document _id Filter because its index has no _id bound.
-- O10's primary-key hint supplies ordering and native object_id bounds without
-- Sort or a duplicate document _id Filter. The document tenantId check still
-- protects against hash collisions.
SET documentdb.enable_support_function_id_pushdown TO on;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"tenantId":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":5}},"sort":{"_id":1},"hint":"_id_"}')
$cmd$);
-- O08's two-row RUM bitmap needs Sort even though its bounds include _id.
-- O09's hinted primary-key scan supplies ordering without Sort or an _id Filter.
-- Sort avoidance alone does not establish which plan is faster.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"_id":{"$gt":800}},"sort":{"_id":1},"hint":"_id_"}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('O01 tenant sort broad range', 'O02 id sort broad range',
                  'O08 id sort two-row range', 'O09 two-row primary alternative',
                  'O10 broad primary alternative')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo
SET documentdb.enable_support_function_id_pushdown TO off;
SET documentdb.enableCompositeIndexPlanner TO off;

CALL documentdb_api.drop_indexes('shard_query_plans',
    '{"dropIndexes":"by_tenant","index":["tenant_sample","tenant_id"]}');
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tenant","indexes":[{"name":"sample_tenant","key":{"sampleValue":1,"tenantId":1}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tenant","$db":"shard_query_plans","mode":"updateStats"}');
-- A trailing shard key does not make an otherwise unbounded leading path eligible.
-- Trailing shard-key path, with and without a leading predicate.
-- OPTIMIZED: complete RUM key bounds need no runtime hash filter.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":{"$in":[42,43]},"sampleValue":{"$gte":9.25}}}')
$cmd$);
-- CONTROL: shard-only query retains the primary-key fallback without a leading bound.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tenant","filter":{"tenantId":42}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('S01 implicit equality', 'S03 multi-value $in', 'S13 shard equality only')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

CALL documentdb_api.drop_indexes('shard_query_plans',
    '{"dropIndexes":"by_tuple","index":"tenant_region_sample"}');
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_query_plans',
    '{"createIndexes":"by_tuple","indexes":[{"name":"tuple_tenant_sample","key":{"tenantId":1,"sampleValue":1}}]}',
    true);
SELECT documentdb_api.compact(
    '{"compact":"by_tuple","$db":"shard_query_plans","mode":"updateStats"}');
-- CORRECTNESS: regionCode is absent from the index. Do not classify the tuple's
-- hash/document filters as redundant merely because tenantId has an index bound.
-- Index covers only one component of the multi-path shard key.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"regionCode":"r2","sampleValue":{"$gte":7.25}}}')
$cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$ EXPLAIN (VERBOSE ON, COSTS OFF)
SELECT document FROM documentdb_api_catalog.bson_aggregation_find('shard_query_plans', '{"find":"by_tuple","filter":{"tenantId":42,"sampleValue":{"$gte":7.25}}}')
$cmd$);
\set ECHO none
SELECT result_sql FROM shard_plan_validation_commands
WHERE case_id IN ('M01 full tuple equality', 'M06 leading shard component only')
ORDER BY case_id \gexec
\set ECHO :shard_plan_previous_echo

SELECT documentdb_api.drop_collection('shard_query_plans', 'by_tenant');
SELECT documentdb_api.drop_collection('shard_query_plans', 'by_tuple');
DROP VIEW shard_plan_validation_commands;
DROP TABLE shard_plan_cases, shard_plan_fixture;
RESET documentdb.enablePerCollectionPlannerStatistics;
RESET documentdb.enablePlannerStatisticsNewCollections;
RESET documentdb.defaultUseCompositeOpClass;
RESET documentdb.enableCompositeIndexPlanner;
RESET documentdb_core.enableCollation;
RESET enable_seqscan;
RESET enable_bitmapscan;
RESET enable_indexscan;
RESET documentdb.enable_sharded_qual_planner_optimization;
RESET documentdb.enable_support_function_id_pushdown;
RESET search_path;
\unset shard_plan_previous_echo
