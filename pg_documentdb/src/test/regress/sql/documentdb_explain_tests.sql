-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api, documentdb_api_catalog,documentdb_core;
SET documentdb.next_collection_id TO 1300;
SET documentdb.next_collection_index_id TO 1300;
SET documentdb.enable_explain_scan_relation_stats TO off;

CREATE OR REPLACE FUNCTION documentdb_test_helpers.documentdb_explain(
    p_explain_spec bson,
    p_append_cursor_params boolean DEFAULT FALSE)
 RETURNS bson
 LANGUAGE c
 VOLATILE
AS 'pg_documentdb', $$documentdb_explain$$;


CREATE OR REPLACE FUNCTION documentdb_test_helpers.explain_and_mask_numbers(
    p_explain_spec bson,
    p_append_cursor_params boolean DEFAULT FALSE)
 RETURNS SETOF text AS $$
 DECLARE
     explain_result bson;
 BEGIN
    SELECT documentdb_test_helpers.documentdb_explain(p_explain_spec, p_append_cursor_params) INTO explain_result;

    SELECT regexp_replace(explain_result::text, '"startupCost" : { "\$numberDouble" : "[0-9eE\.]+" }', '"startupCost" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"totalCost" : { "\$numberDouble" : "[0-9eE\.]+" }', '"totalCost" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"executionStartAtTimeMillis" : { "\$numberDouble" : "[0-9eE\.]+" }', '"executionStartAtTimeMillis" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"executionTimeMillis" : { "\$numberDouble" : "[0-9eE\.]+" }', '"executionTimeMillis" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"numBlocksFromCache" : { "\$numberDouble" : "[0-9eE\.]+" }', '"numBlocksFromCache" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"numBlocksFromDisk" : { "\$numberDouble" : "[0-9eE\.]+" }', '"numBlocksFromDisk" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"ioReadTimeMillis" : { "\$numberDouble" : "[0-9eE\.]+" }', '"ioReadTimeMillis" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"totalDataSizeSortedBytesEstimate" : { "\$numberDouble" : "[0-9eE\.]+" }', '"totalDataSizeSortedBytesEstimate" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;
    SELECT regexp_replace(explain_result::text, '"estimatedTotalKeysExamined" : { "\$numberDouble" : "[0-9eE\.]+" }', '"estimatedTotalKeysExamined" : { "$numberDouble" : "0.0" }', 1, 0, 'g')::bson INTO explain_result;

    RETURN QUERY WITH r1 AS (SELECT explain_result AS explain_val),
        r2 AS (SELECT regexp_split_to_table(explain_val::text, ',') AS line from r1),
        r3 AS ( SELECT row_number() over () as rn, line FROM r2)
        SELECT STRING_AGG(line, ',' ORDER BY rn ASC) || ',' FROM r3 GROUP BY round(rn / 4);
 END;
 $$ LANGUAGE plpgsql;

-- basic invalid inputs on spec.
SELECT documentdb_test_helpers.documentdb_explain('{}'::bson);
SELECT documentdb_test_helpers.documentdb_explain('{ "$db": "expdb" }'::bson);
SELECT documentdb_test_helpers.documentdb_explain('{ "explain": { "find": "foo" } }'::bson);
SELECT documentdb_test_helpers.documentdb_explain('{ "explain": { "find": "foo" }, "$db": "expdb" }'::bson);
SELECT documentdb_test_helpers.documentdb_explain('{ "explain": { "find": "foo" }, "verbosity": "queryPlanner" }'::bson);
SELECT documentdb_test_helpers.documentdb_explain('{ "explain": { "find": "foo" },  "$db": "expdb", "verbosity": "queryPlannerInvalid" }'::bson);

-- test find (with multiple combos) on non-existent collection.
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent" }, "$db": "expdb", "verbosity": "queryPlanner" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent" }, "$db": "expdb", "verbosity": "executionStats" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "limit": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "filter": { "b": { "$gt": 1 } }, "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- last one with all options
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "projection": { "c": 1 }, "filter": { "b": { "$gt": 1 } }, "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "queryPlanner" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "nonexistent", "projection": { "c": 1 }, "filter": { "b": { "$gt": 1 } }, "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- now do the same with a simple COLLSCAN (runtime scan) on a collection that exists.
SELECT documentdb_api.insert_one('expdb', 'coll1', '{ "_id": 1, "a": 1, "b": 2 }');
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "b": { "$gt": 1 } }, "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "queryPlanner" }'::bson);
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "b": { "$gt": 1 } }, "sort": { "a": 1 }, "limit": 1, "skip": 1 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- sort on the index (_id index)
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "_id": { "$gt": 1 } }, "sort": { "_id": -1 }, "limit": 2 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- incremental sort on the index (_id index)
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "_id": { "$gt": 1 } }, "sort": { "_id": 1, "b": 1 }, "limit": 2 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- now do with a RUM index.
SELECT documentdb_api_internal.create_indexes_non_concurrently('expdb', '{ "createIndexes": "coll1", "indexes": [ { "key": { "a": 1, "b": 1 }, "name": "a_b_1" } ] }'::bson, TRUE);

set enable_seqscan to off;
set documentdb.forceDisableSeqScan to on;
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "a": { "$gt": 1 }, "d": 1 }, "limit": 2 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- cannot test sort pushdown here (or Idxos)
SELECT documentdb_test_helpers.explain_and_mask_numbers('{ "explain": { "find": "coll1", "projection": { "c": 1 }, "filter": { "a": { "$gt": 1 }, "d": 1 }, "sort": { "a": 1, "d": 1 }, "limit": 2 }, "$db": "expdb", "verbosity": "executionStats" }'::bson);

-- Sanity test: the EXPLAIN hook enables extended explain plans by default.
-- Returns whether a raw SQL EXPLAIN emits the extended explain custom scan node.
CREATE OR REPLACE FUNCTION documentdb_test_helpers.explain_uses_extended(p_query text)
 RETURNS boolean AS $$
 DECLARE
     line text;
     found boolean := false;
 BEGIN
     FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || p_query LOOP
         IF position('DocumentDBApiExplainQueryScan' in line) > 0 THEN
             found := true;
         END IF;
     END LOOP;
     RETURN found;
 END;
 $$ LANGUAGE plpgsql;

-- The base extended-explain GUC is off; the hook is what turns it on for EXPLAIN.
SHOW documentdb.enableExtendedExplainPlans;

-- With the guard on, the hook injects extended explain even though the base GUC is off.
SET documentdb.enable_default_extended_explain TO on;
SELECT documentdb_test_helpers.explain_uses_extended($Q$ SELECT document FROM documentdb_api.collection('expdb', 'coll1') WHERE document OPERATOR(documentdb_api_catalog.@@) '{ "a": { "$gt": 1 } }' $Q$) AS extended_when_guard_on;

-- Sequential scan wrapping can be disabled independently for performance-sensitive tests.
SHOW documentdb.enable_explain_scan_seq_scan;
SET enable_seqscan TO on;
SET documentdb.forceDisableSeqScan TO off;
SET enable_indexscan TO off;
SET enable_indexonlyscan TO off;
SET enable_bitmapscan TO off;
SET documentdb.enable_explain_scan_seq_scan TO off;
SELECT documentdb_test_helpers.explain_uses_extended($Q$ SELECT document FROM documentdb_api.collection('expdb', 'coll1') WHERE document OPERATOR(documentdb_api_catalog.@@) '{ "a": { "$gt": 1 } }' $Q$) AS seq_scan_extended_when_disabled;
RESET documentdb.enable_explain_scan_seq_scan;
SET enable_seqscan TO off;
SET documentdb.forceDisableSeqScan TO on;
RESET enable_indexscan;
RESET enable_indexonlyscan;
RESET enable_bitmapscan;

-- With the guard off, the hook does not inject extended explain.
SET documentdb.enable_default_extended_explain TO off;
SELECT documentdb_test_helpers.explain_uses_extended($Q$ SELECT document FROM documentdb_api.collection('expdb', 'coll1') WHERE document OPERATOR(documentdb_api_catalog.@@) '{ "a": { "$gt": 1 } }' $Q$) AS extended_when_guard_off;

-- Running EXPLAIN through the hook must not leak the base GUC onto later queries.
SHOW documentdb.enableExtendedExplainPlans;
RESET documentdb.enable_default_extended_explain;

CREATE OR REPLACE FUNCTION documentdb_test_helpers.explain_plan_json(
    p_query text, p_analyze boolean DEFAULT FALSE)
 RETURNS jsonb AS $$
 DECLARE
     result jsonb;
 BEGIN
     EXECUTE format(
         'EXPLAIN (FORMAT JSON, COSTS OFF, ANALYZE %s, TIMING OFF, SUMMARY OFF) %s',
         CASE WHEN p_analyze THEN 'TRUE' ELSE 'FALSE' END, p_query) INTO result;
     RETURN result->0->'Plan';
 END;
 $$ LANGUAGE plpgsql;

SELECT format('VACUUM (ANALYZE) documentdb_data.documents_%s', collection_id)
FROM documentdb_api_catalog.collections
WHERE database_name = 'expdb' AND collection_name = 'coll1'
\gexec

SET documentdb.enable_default_extended_explain TO on;
SET documentdb.forceDisableSeqScan TO off;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;
SET enable_indexonlyscan TO off;
SET documentdb.enable_explain_scan_relation_stats TO on;

-- A wrapped disabled sequential scan must not beat an enabled index scan.
WITH explain AS (
    SELECT documentdb_test_helpers.explain_plan_json($Q$
        SELECT document FROM documentdb_api.collection('expdb', 'coll1')
        WHERE document OPERATOR(documentdb_api_catalog.@@) '{"a": {"$gt": 0}}'
    $Q$) AS plan
)
SELECT plan->'Plans'->0->>'Node Type' = 'Index Scan' AS enabled_index_selected,
       (plan->>'estimatedDocumentCount')::numeric = 1 AS estimated_count_preserved,
       (plan->>'allVisibleFraction')::numeric = 1 AS visibility_preserved,
       plan->>'namespaceName' = 'expdb.coll1' AS namespace_present
FROM explain;

WITH explain AS (
    SELECT documentdb_test_helpers.explain_plan_json($Q$
        SELECT document FROM documentdb_api_catalog.bson_aggregation_pipeline('expdb',
            '{"aggregate": "coll1", "pipeline": [
                {"$match": {"_id": {"$gte": 1}}},
                {"$sample": {"size": 1}}
            ]}')
    $Q$) AS plan
)
SELECT plan->'Plans'->0->>'Custom Plan Provider' = 'DocumentDBApiReservoirSample'
           AS reservoir_wrapper_present,
       plan->'Plans'->0->'Plans'->0->>'Node Type' = 'Index Scan'
           AS reservoir_enabled_index_selected
FROM explain;

-- Statistics remain available when namespace reporting is disabled.
SET documentdb.enableExplainScanNamespaceName TO off;
WITH explain AS (
    SELECT documentdb_test_helpers.explain_plan_json($Q$
        SELECT document FROM documentdb_api.collection('expdb', 'coll1')
        WHERE document OPERATOR(documentdb_api_catalog.@@) '{"a": {"$gt": 0}}'
    $Q$, TRUE) AS plan
)
SELECT (plan->>'estimatedDocumentCount')::numeric = 1 AS estimated_count_without_namespace,
       (plan->>'allVisibleFraction')::numeric = 1 AS visibility_without_namespace,
       NOT plan ? 'namespaceName' AS namespace_omitted
FROM explain;

SET enable_seqscan TO on;
SET enable_indexscan TO off;
WITH explain AS (
    SELECT documentdb_test_helpers.explain_plan_json($Q$
        SELECT document FROM documentdb_api.collection('expdb', 'coll1')
        WHERE document OPERATOR(documentdb_api_catalog.@@) '{"a": {"$gt": 0}}'
    $Q$) AS plan
)
SELECT plan->'Plans'->0->>'Node Type' = 'Seq Scan' AS enabled_seq_scan_selected,
       (plan->>'estimatedDocumentCount')::numeric = 1 AS seq_scan_estimated_count
FROM explain;

SET documentdb.enable_explain_scan_relation_stats TO off;
RESET documentdb.enableExplainScanNamespaceName;
WITH explain AS (
    SELECT documentdb_test_helpers.explain_plan_json($Q$
        SELECT document FROM documentdb_api.collection('expdb', 'coll1')
        WHERE document OPERATOR(documentdb_api_catalog.@@) '{"a": {"$gt": 0}}'
    $Q$) AS plan
)
SELECT NOT plan ? 'estimatedDocumentCount' AND NOT plan ? 'allVisibleFraction'
           AS statistics_omitted_when_disabled,
       plan->>'namespaceName' = 'expdb.coll1' AS namespace_independent_of_statistics
FROM explain;

RESET enable_seqscan;
RESET enable_indexscan;
RESET enable_indexonlyscan;
RESET enable_bitmapscan;
RESET documentdb.enableExplainScanNamespaceName;
RESET documentdb.enable_default_extended_explain;
