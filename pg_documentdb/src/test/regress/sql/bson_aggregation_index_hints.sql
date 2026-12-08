-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_api_catalog,documentdb_api_internal,documentdb_core;

SET documentdb.next_collection_id TO 69500;
SET documentdb.next_collection_index_id TO 69500;

-- Force V2 even when its feature flag is off, so legacy matching cannot mask failures.
SET documentdb.use_index_hints_v2 TO off;
SET documentdb.force_use_index_hints_v2 TO on;

SELECT documentdb_api.drop_collection('hint_db', 'query_index_hints') IS NOT NULL;
SELECT documentdb_api.create_collection('hint_db', 'query_index_hints');

-- create various kinds of indexes.
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db', '{ "createIndexes": "query_index_hints", "indexes": [ { "key": { "a": 1, "b": 1 }, "name": "a_b_1" }] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db', '{ "createIndexes": "query_index_hints", "indexes": [ { "key": { "a": 1, "c": 1 }, "name": "a_1_c_1" }] }', true);

SELECT documentdb_api.insert_one('hint_db', 'query_index_hints', '{ "_id": 1, "a": 1, "b": 1, "c": 1 }');

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "query_index_hints", "sort": { "a": 1 }, "hint": { "a": 1, "c": 1 } }') $cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "query_index_hints", "sort": { "a": 1 }, "hint": { "a": 1, "b": 1 } }') $cmd$);

-- redo with ordered indexes off
SELECT documentdb_api.drop_collection('hint_db', 'query_index_hints') IS NOT NULL;
SELECT documentdb_api.create_collection('hint_db', 'query_index_hints');

-- create various kinds of indexes.
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db', '{ "createIndexes": "query_index_hints", "indexes": [ { "key": { "a": 1, "b": 1 }, "name": "a_b_1", "enableOrderedIndex": false }] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db', '{ "createIndexes": "query_index_hints", "indexes": [ { "key": { "a": 1, "c": 1 }, "name": "a_1_c_1", "enableOrderedIndex": false }] }', true);

SELECT documentdb_api.insert_one('hint_db', 'query_index_hints', '{ "_id": 1, "a": 1, "b": 1, "c": 1 }');

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "query_index_hints", "sort": { "a": 1 }, "hint": { "a": 1, "c": 1 } }') $cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "query_index_hints", "sort": { "a": 1 }, "hint": { "a": 1, "b": 1 } }') $cmd$);

-- An explicit "sparse": false index is not sparse: hinting it by name or by key must return documents missing the indexed field.
SELECT documentdb_api.create_collection('hint_db', 'sparse_false_hints');
SELECT documentdb_api.insert_one('hint_db', 'sparse_false_hints', '{ "_id": 1, "a": 1 }');
SELECT documentdb_api.insert_one('hint_db', 'sparse_false_hints', '{ "_id": 2, "b": 1 }');
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db', '{ "createIndexes": "sparse_false_hints", "indexes": [ { "key": { "a": 1 }, "name": "a_sparse_false", "sparse": false }, { "key": { "a": -1 }, "name": "a_sparse_true", "sparse": true } ] }', true);

SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": "a_sparse_false" }');
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": { "a": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": "a_sparse_false" }') $cmd$);
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": { "a": 1 } }') $cmd$);

-- A "sparse": true index still skips documents missing the indexed field.
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": "a_sparse_true" }');
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
    EXPLAIN (COSTS OFF, VERBOSE OFF, TIMING OFF, SUMMARY OFF, BUFFERS OFF, ANALYZE ON) SELECT document from bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "sort": { "_id": 1 }, "hint": "a_sparse_true" }') $cmd$);

-- A selective filter exercises path matching, not just alternate full-scan creation.
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }')
$cmd$);
SELECT document FROM bson_aggregation_pipeline('hint_db', '{ "aggregate": "sparse_false_hints", "pipeline": [ { "$match": { "a": 1 } } ], "hint": { "a": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_pipeline('hint_db', '{ "aggregate": "sparse_false_hints", "pipeline": [ { "$match": { "a": 1 } } ], "hint": { "a": 1 } }')
$cmd$);

-- Primary-key and natural hints do not have a secondary-index physical name.
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "hint": "_id_" }');
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "hint": { "_id": 1 } }');
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "hint": { "$natural": 1 } }');
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "hint": { "$natural": -1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "hint": { "$natural": 1 } }')
$cmd$);

SELECT index_id,
       format('{"$indexId":{"$numberLong":"%s"}}', index_id) AS hint_v2_options,
       format('{"$indexId":{"$numberLong":"%s"}}', index_id::bigint + 4294967296) AS hint_v2_overflow_options,
       format('documents_rum_index_%s', index_id) AS hint_v2_index_name,
       format('documents_rum_index_%s_101', index_id) AS hint_v2_suffixed_name,
       format('documents_rum_index_%s0', index_id) AS hint_v2_lookalike_name
FROM documentdb_api_catalog.collection_indexes
WHERE collection_id = 69503 AND (index_spec).index_name = 'a_sparse_false'
\gset

-- Force V2 must reject absent, unknown, mistyped, and overflowing index IDs.
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', '{"a":1}', false);
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', '{"$indexId":{"$numberLong":"2147483647"}}', false);
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', '{"$indexId":"invalid"}', false);
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', :'hint_v2_overflow_options', false);

-- Both the path-matching callback and full-scan path must work without the catalog.
BEGIN;
ALTER TABLE documentdb_api_catalog.collection_indexes RENAME TO hidden_hint_indexes;
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', :'hint_v2_options', false)
  AND document OPERATOR(documentdb_api_catalog.@@) '{"a":1}';
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', :'hint_v2_options', false)
ORDER BY object_id;
ROLLBACK;

-- Accept a physical suffix without confusing a longer numeric ID for the same index.
BEGIN;
ALTER INDEX documentdb_data.:"hint_v2_index_name" RENAME TO :"hint_v2_suffixed_name";
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }')
$cmd$);
ROLLBACK;
BEGIN;
ALTER INDEX documentdb_data.:"hint_v2_index_name" RENAME TO :"hint_v2_lookalike_name";
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
ROLLBACK;

-- Ordinary V2 still permits legacy payloads, including those used by TTL callers.
SET documentdb.force_use_index_hints_v2 TO off;
SET documentdb.use_index_hints_v2 TO on;
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', '{"a":1}', false)
ORDER BY object_id;
SELECT document FROM documentdb_data.documents_69503
WHERE bson_dollar_index_hint(document, 'a_sparse_false', '{"$indexId":{"$numberLong":"2147483647"}}', false)
ORDER BY object_id;

-- Disabling both switches retains legacy planning for name and key hints.
SET documentdb.use_index_hints_v2 TO off;
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": { "a": 1 } }')
$cmd$);

SET documentdb.force_use_index_hints_v2 TO on;

-- A cached statement must resolve a replacement index instead of retaining its old ID.
PREPARE hint_v2_cached AS
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
EXECUTE hint_v2_cached;
CALL documentdb_api.drop_indexes('hint_db', '{"dropIndexes":"sparse_false_hints","index":"a_sparse_false"}');
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db',
    '{"createIndexes":"sparse_false_hints","indexes":[{"key":{"a":1},"name":"a_sparse_false","sparse":false}]}', true);
EXECUTE hint_v2_cached;
DEALLOCATE hint_v2_cached;

-- Force V2 must preserve collation-aware filtering through the hinted index.
SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_api.create_collection('hint_db', 'collated_hints');
SELECT documentdb_api.insert_one('hint_db', 'collated_hints', '{"_id":1,"value":"Alpha"}');
SELECT documentdb_api.insert_one('hint_db', 'collated_hints', '{"_id":2,"value":"alpha"}');
SELECT documentdb_api.insert_one('hint_db', 'collated_hints', '{"_id":3,"value":"Beta"}');
SELECT documentdb_api_internal.create_indexes_non_concurrently('hint_db',
    '{"createIndexes":"collated_hints","indexes":[{"key":{"value":1},"name":"value_ci","collation":{"locale":"en","strength":2}}]}', true);
SELECT document FROM bson_aggregation_find('hint_db',
    '{"find":"collated_hints","filter":{"value":"ALPHA"},"sort":{"_id":1},"hint":"value_ci","collation":{"locale":"en","strength":2}}');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db',
        '{"find":"collated_hints","filter":{"value":"ALPHA"},"sort":{"_id":1},"hint":"value_ci","collation":{"locale":"en","strength":2}}')
$cmd$);
-- An incompatible query collation keeps its runtime filter on the hinted full scan.
SELECT document FROM bson_aggregation_find('hint_db',
    '{"find":"collated_hints","filter":{"value":"Alpha"},"hint":"value_ci","collation":{"locale":"simple"}}');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db',
        '{"find":"collated_hints","filter":{"value":"Alpha"},"hint":"value_ci","collation":{"locale":"simple"}}')
$cmd$);

RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb_core.enableCollation;

-- Shard-key filtering must preserve the forced secondary-index match.
SELECT documentdb_api.shard_collection('hint_db', 'sparse_false_hints', '{"a":"hashed"}', false);
SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, TIMING OFF, SUMMARY OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_find('hint_db', '{ "find": "sparse_false_hints", "filter": { "a": 1 }, "hint": "a_sparse_false" }')
$cmd$);

RESET documentdb.force_use_index_hints_v2;
RESET documentdb.use_index_hints_v2;
