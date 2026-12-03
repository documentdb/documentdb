SET search_path TO documentdb_api,documentdb_api_catalog,documentdb_api_internal,documentdb_core;

SET documentdb.next_collection_id TO 69500;
SET documentdb.next_collection_index_id TO 69500;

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
