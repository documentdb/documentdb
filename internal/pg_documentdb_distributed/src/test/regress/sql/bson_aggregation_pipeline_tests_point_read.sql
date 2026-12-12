-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET citus.next_shard_id TO 423000;
SET documentdb.next_collection_id TO 4230;
SET documentdb.next_collection_index_id TO 4230;

SELECT documentdb_api.insert_one('db','aggregation_find_point_read_noncoll','{"_id":"1", "int": 10, "a" : { "b" : [ "x", 1, 2.0, true ] } }', NULL);
SELECT documentdb_api.insert_one('db','aggregation_find_point_read_noncoll','{"_id":"2", "double": 2.0, "a" : { "b" : {"c": 3} } }', NULL);
SELECT documentdb_api.insert_one('db','aggregation_find_point_read_noncoll','{"_id":"3", "boolean": false, "a" : "no", "b": "yes", "c": true }', NULL);


SELECT documentdb_api.insert_one('agg_db','aggregation_find_point_read','{"_id":"1", "int": 10, "a" : { "b" : [ "x", 1, 2.0, true ] } }', NULL);
SELECT documentdb_api.insert_one('agg_db','aggregation_find_point_read','{"_id":"2", "double": 2.0, "a" : { "b" : {"c": 3} } }', NULL);
SELECT documentdb_api.insert_one('agg_db','aggregation_find_point_read','{"_id":"3", "boolean": false, "a" : "no", "b": "yes", "c": true }', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently('agg_db', '{ "createIndexes": "aggregation_find_point_read", "indexes": [ { "key": { "$**": "text" }, "name": "my_txt" }]}', true);

-- fetch all rows
SELECT shard_key_value, object_id, document FROM documentdb_api.collection('agg_db', 'aggregation_find_point_read') ORDER BY object_id;

-- basic point read (colocated table) - uses fast path
SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }}');
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }}')
$cmd$);

-- same point read on non-colocated table - uses slow path
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('db', '{ "find": "aggregation_find_point_read_noncoll", "filter": { "_id": "2" }}')
$cmd$);

-- now test point reads with various find features for fast path

-- limit
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "limit": 0 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "limit": 1 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "limit": 2 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "limit": 3 }')
$cmd$);

-- skip
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 0 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 1 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 2 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 3 }')
$cmd$);

-- skip + limit
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 0, "limit": 0 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 0, "limit": 1 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 1, "limit": 1 }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "skip": 2, "limit": 2 }')
$cmd$);

-- sort
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "sort": { "_id": 1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "sort": { "_id": -1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "sort": { "a": -1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "sort": { "a": 1 } }')
$cmd$);

-- projection
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "projection": { "a.b": 1 } }')
$cmd$);

-- filter
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "a": { "$exists": true } }, "sort": { "a": 1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "a": { "$exists": false } }, "sort": { "a": 1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "_id": { "$gt": 1 } }, "sort": { "a": 1 } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "_id": { "$gt": 2 } }, "sort": { "a": 1 } }')
$cmd$);

-- filter with special operators
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$text": { "$search": "abc" } }, "sort": { "$meta": 1 } }')
$cmd$);
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "g": { "$nearSphere": { "$geometry": { "type" : "Point", "coordinates": [0, 0] } }} }, "sort": { "a": 1 } }');

-- filters with and/nested and.
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "$and": [ { "_id": { "$gt": "1" } }, { "$and": [ {"_id": "2" }, {"_id": { "$gt": "0" } } ] } ] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": { "$gt": "1" }, "_id": "2", "_id": { "$gt": "0" } } }')
$cmd$);

SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "$and": [ { "a": { "$gt": "1" } }, { "$and": [ {"_id": "2" }, {"a": { "$gt": "0" } } ] } ] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "a": { "$gt": "1" }, "_id": "2", "a": { "$gt": "0" } } }')
$cmd$);

-- singleBatch
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2" }, "sort": { "a": 1 }, "singleBatch": true }')
$cmd$);

-- batchSize
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "_id": { "$gt": 2 } }, "sort": { "a": 1 }, "batchSize": 0 }')
$cmd$);

-- multiple _id
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE ON, VERBOSE ON, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('agg_db', '{ "find": "aggregation_find_point_read", "filter": { "$and": [ { "_id": "2" }, { "_id": { "$regex": "^\\d+" } } ] } }')
$cmd$);

-- Additional ID bounds belong in the fast point-read index scan, except lossy predicates.
-- Session settings keep these statements eligible for direct-shard point-read planning.
SELECT documentdb_api.insert_one('agg_db', 'aggregation_find_point_read', '{ "_id": "abc" }');
SET documentdb.enable_support_function_id_pushdown TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$gte": "2", "$lte": "2" } }] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$gt": 1 } }] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$in": ["1", "2"] } }] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$regex": "^2[0-9]" } }] } }')
$cmd$);
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$in": [{ "$regularExpression": { "pattern": "^2", "options": "" } }, "3"] } }] } }')
$cmd$);
SET documentdb.enable_support_function_id_pushdown TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$and": [{ "_id": { "$in": ["1", "2"] } }] } }')
$cmd$);
SET documentdb.enable_support_function_id_pushdown TO on;
-- OR-branch equalities do not make the whole query a point read.
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS OFF, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "$or": [{ "_id": "1", "int": 10 }, { "_id": "2", "double": 2.0 }] } }')
$cmd$);
-- An unconditional ID equality remains a point read beside the OR.
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS OFF, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "2", "$or": [{ "_id": "1", "int": 10 }, { "_id": "2", "double": 2.0 }] } }')
$cmd$);
SET documentdb_core.enableCollation TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (ANALYZE, COSTS ON, BUFFERS OFF, TIMING OFF, SUMMARY OFF)
SELECT document FROM bson_aggregation_find('agg_db',
    '{ "find": "aggregation_find_point_read", "filter": { "_id": "ABC", "$and": [{ "_id": { "$gte": "abc" } }] }, "collation": { "locale": "en", "strength": 2 } }')
$cmd$);
RESET documentdb_core.enableCollation;
RESET documentdb.enable_support_function_id_pushdown;