-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api_catalog, documentdb_core, documentdb_api, public;
SET citus.next_shard_id TO 6750000;
SET documentdb.next_collection_id TO 67500;
SET documentdb.next_collection_index_id TO 67500;

-- Delete all other indexes from previous tests to reduce flakiness
WITH deleted AS (
  DELETE FROM documentdb_api_catalog.collection_indexes
  WHERE collection_id != 67500
  RETURNING 1
) SELECT true FROM deleted UNION ALL SELECT true LIMIT 1;


-- Reset the counters by making a call to the counter and discarding the results
select count(*)*0 as count from documentdb_api_internal.command_feature_counter_stats(true);

-- Cursor deletion counts each non-null cursor ID.
SELECT documentdb_api_internal.delete_cursors(ARRAY[67501, 67502, NULL]::bigint[]);
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Empty role creation increments only the general createRole counter.
SET documentdb.enableRoleCrud TO ON;
SELECT documentdb_api.create_role('{"createRole":"featureCounterEmptyRole", "roles":[], "privileges":[], "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Parent-role inheritance increments its dedicated counter.
SELECT documentdb_api.create_role('{"createRole":"featureCounterParentRole", "roles":["readAnyDatabase"], "privileges":[], "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Reusing an existing role name exercises the input-specific counters before
-- the duplicate-role failure.
SELECT documentdb_api.create_role('{"createRole":"featureCounterEmptyRole", "roles":[], "privileges":[{"resource":{"db":"featureCounterDb","collection":"featureCounterCollection"},"actions":["find"]}], "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.create_role('{"createRole":"featureCounterParentRole", "roles":["readAnyDatabase"], "privileges":[{"resource":{"db":"featureCounterDb","collection":"featureCounterCollection"},"actions":["find"]}], "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- User creation with a custom role excludes built-in role assignments.
SELECT documentdb_api.create_user('{"createUser":"featureCounterCustomUser", "pwd":"Valid$123Pass", "roles":[{"role":"featureCounterParentRole","db":"admin"}], "$db":"admin"}');
SELECT documentdb_api.create_user('{"createUser":"featureCounterBuiltinUser", "pwd":"Valid$123Pass", "roles":[{"role":"readAnyDatabase","db":"admin"}], "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Password expiration attempts count even when the feature flag rejects them.
SET documentdb.enable_user_password_expiration TO OFF;
SELECT documentdb_api.create_user('{"createUser":"featureCounterExpirationUser", "pwd":"Valid$123Pass", "roles":[{"role":"readAnyDatabase","db":"admin"}], "customData":{"validUntil":{"$date":"2500-01-01T00:00:00.123Z"}}, "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update_user('{"updateUser":"featureCounterBuiltinUser", "customData":{"validUntil":null}, "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SET documentdb.enable_user_password_expiration TO ON;
SELECT documentdb_api.create_user('{"createUser":"featureCounterExpirationUser", "pwd":"Valid$123Pass", "roles":[{"role":"readAnyDatabase","db":"admin"}], "customData":{"validUntil":{"$date":"2500-01-01T00:00:00.123Z"}}, "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update_user('{"updateUser":"featureCounterExpirationUser", "customData":{"validUntil":{"$date":"2501-01-01T00:00:00.456Z"}}, "$db":"admin"}');
SELECT documentdb_api.update_user('{"updateUser":"featureCounterExpirationUser", "customData":{"validUntil":null}, "$db":"admin"}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
RESET documentdb.enable_user_password_expiration;

SELECT documentdb_api.drop_user('{"dropUser":"featureCounterExpirationUser", "$db":"admin"}');
SELECT documentdb_api.drop_user('{"dropUser":"featureCounterCustomUser", "$db":"admin"}');
SELECT documentdb_api.drop_user('{"dropUser":"featureCounterBuiltinUser", "$db":"admin"}');
SELECT documentdb_api.drop_role('{"dropRole":"featureCounterEmptyRole", "$db":"admin"}');
SELECT documentdb_api.drop_role('{"dropRole":"featureCounterParentRole", "$db":"admin"}');
RESET documentdb.enableRoleCrud;
SELECT count(*) * 0 AS reset_count FROM documentdb_api_internal.command_feature_counter_stats(true);

-- vector index creation error
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "a": "cosmosSearch"}, "name": "foo_1"  } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "a": 1 }, "name": "foo_1", "cosmosSearchOptions": { } } ] }', true);

-- create collection
SELECT documentdb_api.create_collection_view('db', '{ "create": "feature_counter_col" }');

-- create view
SELECT documentdb_api.create_collection_view('db', '{ "create": "feature_counter_col_view", "viewOn": "feature_counter_col" }');

-- now collMod it
SELECT documentdb_api.coll_mod('db', 'feature_counter_col_view', '{ "collMod": "feature_counter_col_view", "viewOn": "feature_counter_col", "pipeline": [ { "$limit": 10 } ] }');

-- create a valid indexes
SET client_min_messages TO WARNING;
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "a": "cosmosSearch" }, "name": "foo_1", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 100, "similarity": "COS", "dimensions": 3 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "b": "cosmosSearch" }, "name": "foo_2", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 200, "similarity": "IP", "dimensions": 3 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "c": "cosmosSearch" }, "name": "foo_3", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 300, "similarity": "L2", "dimensions": 3 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "f": "text" }, "name": "a_text" } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "uniq": 1 }, "name": "uniq_1", "unique": true } ] }', true);
RESET client_min_messages;

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT document -> 'a' FROM documentdb_api.collection('db', 'feature_counter_col') ORDER BY documentdb_api_internal.bson_extract_vector(document, 'elem') <=> '[10, 1, 2]';
SELECT document -> 'a' FROM documentdb_api.collection('db', 'feature_counter_col') ORDER BY documentdb_api_internal.bson_extract_vector(document, 'elem') <=> '[10, 1, 2]';

-- bad queries 
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col", "pipeline": [{ "$vectorSearch": { "queryVector": [8.0, 1.0], "limit": 1, "path": "myvector", "numCandidates": 10 } }, { "$project": { "myvector": 1, "_id": 0 }} ]}');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col", "pipeline": [{ "$vectorSearch": { "queryVector": [8.0, 1.0], "limit": 1, "path": "myvector", "numCandidates": 10 } }, { "$project": { "myvector": 1, "_id": 0 }} ]}');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col", "pipeline": [{ "$vectorSearch": { "limit": 1, "path": "myvector", "numCandidates": 10 } }, { "$project": { "myvector": 1, "_id": 0 }} ]}');

-- Use unwind, lookup 
SELECT document FROM bson_aggregation_pipeline('db', 
    '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$lookup": { "from": "agg_pipeline_inventory", "as": "matched_docs", "localField": "item", "foreignField": "sku" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', 
    '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$lookup": { "from": "agg_pipeline_inventory", "as": "matched_docs", "pipeline": [ { "$count": "efe" } ] } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$addFields": { "newField" : "1", "a.y": ["p", "q"] } }, { "$addFields": { "newField2": "someOtherField" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$project": { "_id" : 1, "a.b": 1 } } ], "cursor": {} }');
-- add $unset
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$unset": "_id" }, { "$set": { "newField2": "someOtherField" } }], "cursor": {} }');
-- add skip + limit
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$project": { "_id" : 1, "a.b": 1 } }, { "$limit": 1 }, { "$skip": 1 }], "cursor": {} }');

-- match + project + match
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$match": { "_id": { "$gt": "1" } } }, { "$project": { "a.b": 1, "c": "$_id", "_id": 0 } }, { "$match": { "c": { "$gt": "2" } } }], "cursor": {} }');
-- replaceRoot
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$addFields": { "e": {  "f": "$a.b" } } }, { "$replaceRoot": { "newRoot": "$e" } } ], "cursor": {} }');
-- replaceWith
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$addFields": { "e": {  "f": "$a.b" } } }, { "$replaceWith": "$e" } ], "cursor": {} }');
-- sort + match
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$sort": { "_id": 1 } }, { "$match": { "_id": { "$gt": "1" } } } ], "cursor": {} }');
-- match + sort
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$match": { "_id": { "$gt": "1" } } }, { "$sort": { "_id": 1 } } ], "cursor": {} }');
-- sortByCount
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$sortByCount": { "$eq": [ { "$mod": [ { "$toInt": "$_id" }, 2 ] }, 0  ] } }, { "$sort": { "_id": 1 } }], "cursor": {} }');
-- $group
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$max": "$_id" }, "e": { "$count": {} } } }], "cursor": {} }');

SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$max": "$_id" }, "e": { "$count": {} } } }], "cursor": {} }');

-- $group with $count with non-empty arg errors (requires 0 arguments)
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": null, "e": { "$count": 1 } } }], "cursor": {} }');

-- $group scalar aggregate: constant _id with a simple $field accumulator (tracks group_scalar_agg_index_pushdown feature counter)
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col", "pipeline": [ { "$group": { "_id": null, "m": { "$max": "$a" } } }], "cursor": {} }');

SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$sum": "$_id" }, "e": { "$count": 1 } } }], "cursor": {} }');

-- $group with first/last
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$first": "$_id" }, "e": { "$last":  "$_id" } } }], "cursor": {} }');
-- $group with firstN/lastN
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$firstN": { "input":"$_id", "n":5 } }, "e": { "$lastN": { "input":"$_id", "n":5 } } } }], "cursor": {} }');
-- $group with firstN/lastN w N>10
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": { "$mod": [ { "$toInt": "$_id" }, 2 ] }, "d": { "$firstN": { "input":"$_id", "n":15 } }, "e": { "$lastN": { "input":"$_id", "n":15 } } } }], "cursor": {} }');
-- collation
SET documentdb_core.enablecollation TO on;
SELECT document FROM bson_aggregation_find('db', '{ "find": "feature_counter_col2", "filter": { "$or" : [{ "a": { "$eq": "cat" } }, { "a": { "$eq": "DOG" } }] }, "sort": { "_id": 1 }, "skip": 0, "limit": 5, "collation": { "locale": "en", "strength" : 1} }');
SELECT document FROM bson_aggregation_find('db', '{ "find": "feature_counter_col2", "filter": { "$or" : [{ "a": { "$eq": "cat" } }, { "b": { "$eq": "DOG" } }] }, "sort": { "_id": 1 }, "skip": 0, "limit": 10, "collation": { "locale": "fr_CA", "strength" : 3 } }');
-- $group accumulator that cannot honor the collation. skipFailOnCollation lets
-- the accumulator run so the counter is reported without the error.
SET documentdb.skipFailOnCollation TO on;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": null, "a": { "$push": "$a" } } } ], "cursor": {}, "collation": { "locale": "en", "strength": 1 } }');
RESET documentdb.skipFailOnCollation;
RESET documentdb_core.enablecollation;

-- A qualifying $unwind/$replaceRoot window reports the project-pushup counter.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
DO $body$
BEGIN
    PERFORM document
    FROM bson_aggregation_pipeline(
        'db',
        '{ "aggregate": "feature_counter_col2", "pipeline": [
            { "$unwind": "$a" },
            { "$replaceRoot": { "newRoot": { "id": "$_id" } } }
        ], "cursor": {} }');
END
$body$;
RESET documentdb.enable_project_pushup_before_unwind_with_replace_root;

-- Create TTL index
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{"createIndexes": "feature_counter_col2", "indexes": [{"key": {"ttl": 1}, "name": "ttl_index", "v" : 1, "expireAfterSeconds": 5}]}', true);

-- Run validate command
SELECT documentdb_api.validate('db', '{ "validate" : "feature_counter_col2", "repair" : true }' );

-- Print without resetting the counters
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(false);

-- print and reset the counters
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- A supported accumulator reports its own counter, not an unsupported collation.
SET documentdb_core.enablecollation TO on;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col2", "pipeline": [ { "$group": { "_id": null, "a": { "$addToSet": "$a" } } } ], "cursor": {}, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
RESET documentdb_core.enablecollation;

-- check other two vector indexes
SET client_min_messages TO WARNING;
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "myvector3": "cosmosSearch" }, "name": "foo_3_ip", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 2, "similarity": "IP", "dimensions": 3 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "myvector4": "cosmosSearch" }, "name": "foo_4_l2", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 2, "similarity": "L2", "dimensions": 4 } } ] }', true);
RESET client_min_messages;

SELECT documentdb_api.insert_one('db', 'vectorIndexCollFC', '{ "elem": "some sentence3", "myvector3": [8.0, 1.0, 9.0 ] }');
SELECT documentdb_api.insert_one('db', 'vectorIndexCollFC', '{ "elem": "some sentence3", "myvector4": [8.0, 1.0, 8.0, 8 ] }');

SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [{ "$vectorSearch": { "queryVector": [8.0, 1.0, 9.0], "limit": 1, "path": "myvector3", "numCandidates": 10 } }, { "$project": { "myvector3": 1, "_id": 0 }} ]}');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [{ "$vectorSearch": { "queryVector": [8.0, 1.0, 8.0, 7], "limit": 1, "path": "myvector4", "numCandidates": 10 } }, { "$project": { "myvector4": 1, "_id": 0 }} ]}');

-- Query on a non-existent collection
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorCollNonExistent", "pipeline": [{ "$vectorSearch": { "queryVector": [8.0, 1.0, 8.0, 7], "limit": 1, "path": "myvector4", "numCandidates": 10 } }, { "$project": { "myvector4": 1, "_id": 0 }} ]}');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- check vector indexes
SET client_min_messages TO WARNING;
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "vector_ivf": "cosmosSearch" }, "name": "ivf_index", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 2, "similarity": "L2", "dimensions": 3 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "vector_hnsw": "cosmosSearch" }, "name": "hnsw_index", "cosmosSearchOptions": { "kind": "vector-hnsw", "m": 4, "efConstruction": 16, "similarity": "COS", "dimensions": 4 } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "vector_ivf_half": "cosmosSearch" }, "name": "ivf_index_half", "cosmosSearchOptions": { "kind": "vector-ivf", "numLists": 2, "similarity": "L2", "dimensions": 3, "compression": "half" } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "vector_hnsw_half": "cosmosSearch" }, "name": "hnsw_index_half", "cosmosSearchOptions": { "kind": "vector-hnsw", "m": 4, "efConstruction": 16, "similarity": "COS", "dimensions": 4, "compression": "half" } } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "vectorIndexCollFC", "indexes": [ { "key": { "elem": 1 }, "name": "elem_index" } ] }', true);
RESET client_min_messages;

SELECT documentdb_api.insert_one('db', 'vectorIndexCollFC', '{ "_id": 1, "elem": "some sentence ivf", "vector_ivf": [8.0, 1.0, 9.0 ] }');
SELECT documentdb_api.insert_one('db', 'vectorIndexCollFC', '{ "_id": 2, "elem": "some sentence hnsw", "vector_hnsw": [8.0, 1.0, 8.0, 8 ] }');
ANALYZE;

SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0 ], "k": 2, "path": "vector_ivf", "nProbes": 10}  } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0, 1.0 ], "k": 2, "path": "vector_hnsw", "efSearch": 5 }  } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0 ], "k": 2, "path": "vector_ivf_half" }  } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0, 1.0 ], "k": 2, "path": "vector_hnsw_half" }  } } ], "cursor": {} }');

BEGIN;
SET LOCAL documentdb.enableVectorPreFilter = on;
SET local enable_seqscan = off;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0 ], "k": 2, "path": "vector_ivf", "nProbes": 10, "filter": { "elem": { "$gt": "some p" } }  }}} ], "cursor": {} }');
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enableVectorPreFilter = on;
SET local enable_seqscan = off;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0, 1.0 ], "k": 2, "path": "vector_hnsw", "efSearch": 5, "filter": { "elem": { "$gt": "some p" } }  }}} ], "cursor": {} }');
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enableVectorPreFilter = on;
SET LOCAL documentdb.vector_auto_filter_selectivity_threshold = 1.0;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0 ], "k": 2, "path": "vector_ivf", "nProbes": 10, "filter": { "elem": { "$gt": "some p" } }, "filterMode": "autoSelect" } } } ], "cursor": {} }');
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enableVectorPreFilter = on;
SET LOCAL default_statistics_target = 10000;
SET LOCAL documentdb.vector_auto_filter_selectivity_threshold = 0;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "vectorIndexCollFC", "pipeline": [ { "$search": { "cosmosSearch": { "vector": [ 3.0, 4.9, 1.0 ], "k": 2, "path": "vector_ivf", "nProbes": 10, "filter": { "elem": { "$gt": "some p" } }, "filterMode": "autoSelect" } } } ], "cursor": {} }');
ROLLBACK;

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- aggregation operators counters
SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{"a": 1}');
SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{"a": 2}');
SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{"a": 1}');

-- should only count once per query, not once per document
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"_id": 0, "result": { "$add": ["$a", 1]}}}], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(false);

SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"_id": 0, "result": { "$add": ["$a", 1]}}}], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"_id": 0, "result": { "$multiply": ["$a", 1]}}}], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- nested should be counted
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"_id": 0, "result": { "$filter": {"input": [1, 2, 3, 4], "cond": {"$eq": ["$$this", 3]}}}}}], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"_id": 0, "result": { "$filter": {"input": [1, 2, 3, 4], "cond": {"$gt": ["$$this", 3]}}}}}], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- should not count for non-existent operators
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_counter_col3", "pipeline": [ {"$project": {"result": { "$nonExistent": {"input": [1, 2, 3, 4], "cond": {"$eq": ["$$this", 3]}}}}}], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Test feature counters for geospatial
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "2dkey": "2d"}, "name": "my_2d_idx"  } ] }', true);
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col", "indexes": [ { "key": { "2dspherekey": "2dsphere"}, "name": "my_2dsphere_idx"  } ] }', true);

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{"2dkey": [1, 1]}');
SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{"2dspherekey": [1, 1]}');

SELECT document -> '2dkey' FROM documentdb_api.collection('db', 'feature_counter_col3') WHERE document @@ '{"2dkey": {"$geoWithin": {"$box": [[0, 0], [1, 1]]}}}';
SELECT document -> '2dkey' FROM documentdb_api.collection('db', 'feature_counter_col3') WHERE document @@ '{"2dkey": {"$within": {"$box": [[0, 0], [1, 1]]}}}';
SELECT document -> '2dspherekey' FROM documentdb_api.collection('db', 'feature_counter_col3') WHERE document @@ '{"2dspherekey": {"$geoWithin": {"$geometry": { "type": "Polygon", "coordinates": [[[0, 0], [0, 1], [1, 1], [1, 0], [0,0]]] } }}}';
SELECT document -> '2dspherekey' FROM documentdb_api.collection('db', 'feature_counter_col3') WHERE document @@ '{"2dspherekey": {"$geoIntersects": {"$geometry": { "type": "Point", "coordinates": [1, 1] } }}}';

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Test feature counter for $text
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "feature_counter_col3", "indexes": [ { "key": { "textkey": "text" }, "name": "my_txt_idx" } ] }', true);

SELECT documentdb_api.insert_one('db', 'feature_counter_col3', '{ "textkey": "this is a cat" }');

SELECT document -> 'textkey' FROM documentdb_api.collection('db', 'feature_counter_col3') WHERE document @@ '{ "$text": { "$search": "cat" } }';

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- TTL index usage tests

SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 0, "ttl" : { "$date": { "$numberLong": "-1000" } } }', NULL);
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 1, "ttl" : { "$date": { "$numberLong": "0" } } }', NULL);
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 2, "ttl" : { "$date": { "$numberLong": "100" } } }', NULL);
    -- Documents with date older than when the test was written
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 3, "ttl" : { "$date": { "$numberLong": "1657900030774" } } }', NULL);
    -- Documents with date way in future
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 4, "ttl" : { "$date": { "$numberLong": "2657899731608" } } }', NULL);
    -- Documents with date array
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 5, "ttl" : [{ "$date": { "$numberLong": "100" }}] }', NULL);
    -- Documents with date array, should be deleted based on min timestamp
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 6, "ttl" : [{ "$date": { "$numberLong": "100" }}, { "$date": { "$numberLong": "2657899731608" }}] }', NULL);
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 7, "ttl" : [true, { "$date": { "$numberLong": "100" }}, { "$date": { "$numberLong": "2657899731608" }}] }', NULL);
    -- Documents with non-date ttl field
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 8, "ttl" : true }', NULL);
    -- Documents with non-date ttl field
SELECT documentdb_api.insert_one('db','feature_usage_ttlcoll', '{ "_id" : 9, "ttl" : "would not expire" }', NULL);

-- 1. Create TTL Index --
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{"createIndexes": "feature_usage_ttlcoll", "indexes": [{"key": {"ttl": 1}, "name": "ttl_index", "v" : 1, "expireAfterSeconds": 5}]}', true);

-- 2. List All indexes --
SELECT bson_dollar_unwind(cursorpage, '$cursor.firstBatch') FROM documentdb_api.list_indexes_cursor_first_page('db','{ "listIndexes": "feature_usage_ttlcoll" }') ORDER BY 1;
SELECT * FROM documentdb_distributed_test_helpers.get_collection_indexes('db', 'feature_usage_ttlcoll') ORDER BY collection_id, index_id;

-- 4. Call ttl purge procedure with a batch size of 2
SET documentdb.repeatPurgeIndexesForTTLTask to off;
CALL documentdb_api_internal.delete_expired_rows(3);
CALL documentdb_api_internal.delete_expired_rows(3);
CALL documentdb_api_internal.delete_expired_rows(3);

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Feature counter for _internalInhibitOptimization
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_usage_inhibit", "pipeline": [ { "$addFields": { "e": {  "f": "$a.b" } } }, { "$_internalInhibitOptimization": 1 }, { "$replaceWith": "$e" } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_usage_inhibit", "pipeline": [ { "$sort": { "_id": 1 } }, { "$_internalInhibitOptimization": 1 }, { "$match": { "_id": { "$gt": "1" } } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "feature_usage_inhibit", "pipeline": [ { "$addFields": { "newField" : "1", "a.y": ["p", "q"] } }, { "$_internalInhibitOptimization": 1 }, { "$addFields": { "newField2": "someOtherField" } } ], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.insert('db', '{"insert":"writeFC", "documents":[
   { "_id" : 1, "movie": "Iron Man 3", "Budget": 180000000, "year": 2011 }
]}');

SELECT documentdb_api.insert('db', '{"insert":"writeFC", "documents":[
   { "_id" : 2, "movie": "Wolverine", "Budget": 180000000, "year": 2012 },
   { "_id" : 3, "movie": "Spider Man", "Budget": 180000000, "year": 2013 },
   { "_id": 4, "movie": "AntMan", "Budget": 180000000, "year": 2015, "actors": ["Paul Rudd", "Evangeline Lilly"], "tags": ["Marvel", "Superhero"], "ratings": {"critics": 80, "audience": 90}}
]}');

SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 1},"u":{"$set":{"year": "1998" }},"multi":true}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 1},"u":{"$set":{"year": "2001" }},"multi":true}, {"q": {"_id": 2},"u":{"$set":{"year": "2002" }},"multi":true}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$inc":{"year": 1 }},"multi":false}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$min":{"year": 3000 }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$max":{"year": 2000 }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$push":{"actors": "New Actor" }},"multi":false}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$pop": { "actors": -1 }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$rename": { "year": "Year" }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$setOnInsert": { "Year": 2015 }},"multi":false}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$addToSet": { "actors": "Paul Rudd" }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$pullAll": { "actors": ["No Actor"] }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$pull": { "actors": "No Actor" }},"multi":false}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$mul": { "Budget": 1 }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$currentDate": { "updatedAt": true }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$bit": { "Year": { "and": 2016 } }},"multi":false}]}');
SELECT documentdb_api.update('db', '{"update": "writeFC", "updates":[{"q": {"_id": 4},"u":{"$unset": { "tags": "" }},"multi":false}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

CALL documentdb_api.delete_txn_proc('db', '{"delete":"writeFC", "deletes":[{"q":{"_id":{"$eq":4}},"limit":0}]}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Test delete batch size feature counters.
SELECT documentdb_api.delete(
    'db',
    FORMAT(
        '{"delete":"missingDeleteBatchCounter","deletes":[%s]}',
        (SELECT string_agg('{"q":{},"limit":0}', ',') FROM generate_series(1, batch_size))
    )::documentdb_core.bson
)
FROM unnest(ARRAY[1, 2, 101, 501, 1001]) AS batch_size;

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Test: Feature counter for list_databases command
-- Reset feature counters
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- execute list_databases command but suppress all output with LIMIT 0 to avoid varying result
SELECT * FROM documentdb_api.list_databases('{"listDatabases": 1, "nameOnly":true}') LIMIT 0;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(false);

SELECT * FROM documentdb_api.list_databases('{"listDatabases": 1}') LIMIT 0;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Test: Feature counter for saop queries that didn't meet the treshold for $in
SELECT documentdb_api.insert_one('saop_feature', 'counter_value', '{"_id": 1, "a": 1, "b": 10}');
SELECT documentdb_api.insert_one('saop_feature', 'counter_value', '{"_id": 2, "a": 2, "b": 9}');

-- if documentdb_extended_rum exists, set alternate index handler
SELECT pg_catalog.set_config('documentdb.alternate_index_handler_name', 'extended_rum', false), extname FROM pg_extension WHERE extname = 'documentdb_extended_rum';

set enable_seqscan to off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('saop_feature', '{ "createIndexes": "counter_value", "indexes": [ { "key": { "a": 1, "b": 1 }, "name": "a_1_b_1", "storageEngine": { "enableOrderedIndex": true }} ] }', true);
SELECT document FROM bson_aggregation_pipeline('saop_feature', '{ "aggregate": "counter_value", "pipeline": [ { "$match": { "a": { "$in": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10] }, "b": { "$in": [10, 9, 8, 7, 6, 5, 4, 3, 2, 1] } } }, {"$sort": { "a": 1 } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('saop_feature', '{ "aggregate": "counter_value", "pipeline": [ { "$match": { "a": { "$in": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10] }, "b": { "$in": [6, 5, 4, 3, 2, 1] } } }, {"$sort": { "a": 1 } } ], "cursor": {} }');

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.drop_database('saop_feature');

-- Test: Feature counter for cursor topology

-- Reset feature counters
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Local unsharded: find on an unsharded collection (first page)
SELECT documentdb_api.insert_one('topo_db', 'unshard_coll', '{"_id": 1, "a": 1}');
SELECT documentdb_api.insert_one('topo_db', 'unshard_coll', '{"_id": 2, "a": 2}');
SELECT document FROM bson_aggregation_find('topo_db', '{"find": "unshard_coll", "filter": {}}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Local unsharded: getMore path
-- Keep coverage of the legacy streaming counter independent of the default.
SET documentdb.enableDynamicCursors TO off;
CREATE TEMP TABLE topo_first_page AS
SELECT continuation FROM find_cursor_first_page(database => 'topo_db',
    commandSpec => '{"find": "unshard_coll", "filter": {}, "batchSize": 1}', cursorId => 4294967294);
SELECT continuation AS r1_continuation FROM topo_first_page \gset
SELECT cursorPage FROM cursor_get_more(database => 'topo_db',
    getMoreSpec => '{"getMore": {"$numberLong": "4294967294"}, "collection": "unshard_coll"}'::bson,
    continuationSpec => :'r1_continuation');
DROP TABLE topo_first_page;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
RESET documentdb.enableDynamicCursors;

-- Sharded with shard key equality (first page)
SELECT documentdb_api.shard_collection('topo_db', 'shard_coll', '{"sk": "hashed"}', false);
SELECT documentdb_api.insert_one('topo_db', 'shard_coll', '{"_id": 1, "sk": "val1", "a": 1}');
SELECT documentdb_api.insert_one('topo_db', 'shard_coll', '{"_id": 2, "sk": "val1", "a": 2}');
SELECT document FROM bson_aggregation_find('topo_db', '{"find": "shard_coll", "filter": {"sk": "val1"}}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Sharded with shard key equality: getMore path
CREATE TEMP TABLE topo_first_page AS
SELECT continuation FROM find_cursor_first_page(database => 'topo_db',
    commandSpec => '{"find": "shard_coll", "filter": {"sk": "val1"}, "batchSize": 1}', cursorId => 4294967294);
SELECT continuation AS r1_continuation FROM topo_first_page \gset
SELECT cursorPage FROM cursor_get_more(database => 'topo_db',
    getMoreSpec => '{"getMore": {"$numberLong": "4294967294"}, "collection": "shard_coll"}'::bson,
    continuationSpec => :'r1_continuation');
DROP TABLE topo_first_page;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- Sharded with $in on shard key (first page and getMore)
SELECT document FROM bson_aggregation_find('topo_db', '{"find": "shard_coll", "filter": {"sk": {"$in": ["val1", "val2"]}}}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

CREATE TEMP TABLE topo_first_page AS
SELECT continuation FROM find_cursor_first_page(database => 'topo_db',
    commandSpec => '{"find": "shard_coll", "filter": {"sk": {"$in": ["val1", "val2"]}}, "batchSize": 1}', cursorId => 4294967294);
SELECT continuation AS r1_continuation FROM topo_first_page \gset
SELECT cursorPage FROM cursor_get_more(database => 'topo_db',
    getMoreSpec => '{"getMore": {"$numberLong": "4294967294"}, "collection": "shard_coll"}'::bson,
    continuationSpec => :'r1_continuation');
DROP TABLE topo_first_page;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- General sharded (no shard key in filter) first page and getMore
SELECT document FROM bson_aggregation_find('topo_db', '{"find": "shard_coll", "filter": {"a": 1}}');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

CREATE TEMP TABLE topo_first_page AS
SELECT continuation FROM find_cursor_first_page(database => 'topo_db',
    commandSpec => '{"find": "shard_coll", "filter": {}, "batchSize": 1}', cursorId => 4294967294);
SELECT continuation AS r1_continuation FROM topo_first_page \gset
SELECT cursorPage FROM cursor_get_more(database => 'topo_db',
    getMoreSpec => '{"getMore": {"$numberLong": "4294967294"}, "collection": "shard_coll"}'::bson,
    continuationSpec => :'r1_continuation');
DROP TABLE topo_first_page;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.drop_database('topo_db');

-- $sample heap skip feature counter: an Index Scan child with no residual filter engages heap
-- skip, recording sample_heap_skip. Oversampling then sorting keeps the output deterministic.
SELECT COUNT(*) FROM (SELECT documentdb_api.insert_one('feature_counter_hs_db', 'sampleHeapSkipColl', FORMAT('{ "_id": %s, "a": %s }', g, g)::documentdb_core.bson) FROM generate_series(1, 40) g) ig;
-- Reset the counters by making a call to the counter and discarding the results
SELECT count(*) * 0 AS count FROM documentdb_api_internal.command_feature_counter_stats(true);
SET documentdb.enableDollarSampleHeapSkipReservoirScan TO on;
SELECT document FROM bson_aggregation_pipeline('feature_counter_hs_db', '{ "aggregate": "sampleHeapSkipColl", "pipeline": [ { "$match": { "_id": { "$gte": 0 } } }, { "$sample": { "size": 40 } }, { "$sort": { "_id": 1 } }, { "$limit": 3 }, { "$project": { "_id": 1 } } ], "cursor": {} }');
RESET documentdb.enableDollarSampleHeapSkipReservoirScan;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

-- $sample heap skip eligibility counter: when the heap skip flag is off but the plan is
-- structurally heap skip capable (a plain Index Scan child with no residual filter),
-- sample_heap_skip_eligible records the query as a candidate for turning the flag on.
-- Reset the counters by making a call to the counter and discarding the results
SELECT count(*) * 0 AS count FROM documentdb_api_internal.command_feature_counter_stats(true);
SET documentdb.enableDollarSampleHeapSkipReservoirScan TO off;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;
SELECT document FROM bson_aggregation_pipeline('feature_counter_hs_db', '{ "aggregate": "sampleHeapSkipColl", "pipeline": [ { "$match": { "_id": { "$gte": 0 } } }, { "$sample": { "size": 40 } }, { "$sort": { "_id": 1 } }, { "$limit": 3 }, { "$project": { "_id": 1 } } ], "cursor": {} }');
RESET enable_bitmapscan;
RESET enable_seqscan;
RESET documentdb.enableDollarSampleHeapSkipReservoirScan;
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.drop_database('feature_counter_hs_db');


-- Update many noop feature flags

SELECT documentdb_api.insert('db', '{"insert":"updateMany", "documents":[
    { "_id" : 1, "a": 1, "b": "noChange", "c": 1 },
    { "_id" : 2, "a": 1, "b": "noChange", "c": 2 },
    { "_id" : 3, "a": 1, "b": "noChange", "c": 3 },
    { "_id" : 4, "a": 1, "b": "noChange", "c": 4 },
    { "_id" : 5, "a": 1, "b": "noChange", "c": 5 },
    { "_id" : 6, "a": 1, "b": "noChange", "c": 6 },
    { "_id" : 7, "a": 1, "b": "noChange", "c": 7 },
    { "_id" : 8, "a": 1, "b": "noChange", "c": 8 },
    { "_id" : 9, "a": 1, "b": "noChange", "c": 9 },
    { "_id" : 10, "a": 1, "b": "noChange", "c": 10 },
    { "_id" : 11, "a": 1, "b": "noChange", "c": 11 },
    { "_id" : 12, "a": 1, "b": "noChange", "c": 12 },
    { "_id" : 13, "a": 1, "b": "noChange", "c": 13 },
    { "_id" : 14, "a": 1, "b": "noChange", "c": 14 },
    { "_id" : 15, "a": 1, "b": "noChange", "c": 15 }
]}');

SELECT documentdb_api.update('db', '{"update": "updateMany", "updates":[{"q": {"_id": {"$lte": 10}},"u":{"$set":{"b": "noChange" }},"multi":true}]}');
SELECT documentdb_api.update('db', '{"update": "updateMany", "updates":[{"q": {"_id": {"$lte": 11}},"u":{"$set":{"b": "noChange" }},"multi":true}]}');
SELECT documentdb_api.update('db', '{"update": "updateMany", "updates":[{"q": {"_id": {"$lte": 11}},"u":{"$set":{"b": "change" }},"multi":true}]}');

-- index_only_scan_for_find_project_candidate: with enableIndexOnlyScanForFindProject
-- disabled a find with a covered projection over an ordered index is recorded as a
-- candidate so accounts that would benefit can be identified.
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "updateMany", "indexes": [ { "key": { "c": 1 }, "storageEngine": { "enableOrderedIndex": true }, "name": "iosfp_c_1" } ] }', true);
SET documentdb.enableIndexOnlyScanForFindProject TO off;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;
SELECT document FROM bson_aggregation_find('db', '{ "find": "updateMany", "filter": { "c": { "$gte": 1 } }, "projection": { "c": 1, "_id": 0 } }');
RESET enable_seqscan;
RESET enable_bitmapscan;
RESET documentdb.enableIndexOnlyScanForFindProject;

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);

SELECT documentdb_api.drop_collection('db', 'updateMany');

-- Ordered $first distinct-scan candidates suppressed by the feature flag.
SELECT documentdb_api.insert_one('db', 'orderedFirstCandidate', '{ "_id": 1, "x": "a", "y": 10 }');
SELECT documentdb_api.insert_one('db', 'orderedFirstCandidate', '{ "_id": 2, "x": "a", "y": 20 }');
SELECT documentdb_api.insert_one('db', 'orderedFirstCandidate', '{ "_id": 3, "x": "b", "y": 30 }');
SET documentdb.defaultUseCompositeOpClass TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "orderedFirstCandidate", "indexes": [ { "key": { "x": 1, "y": -1 }, "name": "idx_x_y_desc" } ] }', true);
SELECT count(*) * 0 AS count FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enable_distinct_scan_for_ordered_group_first TO off;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "orderedFirstCandidate", "hint": "idx_x_y_desc", "pipeline": [ { "$sort": { "x": 1, "y": -1 } }, { "$group": { "_id": "$x", "f": { "$first": "$y" } } }, { "$sort": { "_id": 1 } } ] }');
RESET enable_bitmapscan;
RESET enable_seqscan;
RESET documentdb.enable_distinct_scan_for_ordered_group_first;
RESET documentdb.defaultUseCompositeOpClass;

SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
SELECT documentdb_api.drop_collection('db', 'orderedFirstCandidate');

-- Collated term truncation is counted even when rejection is disabled.
SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.indexTermLimitOverride TO 50;
SET documentdb.fail_on_collated_index_term_truncation TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'db',
    '{"createIndexes":"collatedTruncationCounter","indexes":[{"key":{"a":1},"name":"collated_a_1","collation":{"locale":"en","strength":1},"enableCompositeTerm":true}]}',
    true);
SELECT count(*) * 0 AS count FROM documentdb_api_internal.command_feature_counter_stats(true);
SELECT documentdb_api.insert_one(
    'db', 'collatedTruncationCounter',
    format('{"_id":1,"a":"%s"}', repeat('a', 80))::documentdb_core.bson);
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
RESET documentdb.fail_on_collated_index_term_truncation;
RESET documentdb.indexTermLimitOverride;
RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb_core.enableCollation;
SELECT documentdb_api.drop_collection('db', 'collatedTruncationCounter');

-- An empty array marks a composite index without per-path multi-key tracking as
-- multi-key, which is counted when the empty array is the only array value.
SET documentdb.enableIndexMetadataGlobalTracking TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{ "createIndexes": "emptyArrayMultiKey", "indexes": [ { "key": { "val": 1 }, "name": "val_1", "enableOrderedIndex": 1 } ] }', true);
SELECT documentdb_api.insert_one('db', 'emptyArrayMultiKey', '{ "_id": 1, "val": 1 }');
SELECT count(*) * 0 AS count FROM documentdb_api_internal.command_feature_counter_stats(true);
SELECT documentdb_api.insert_one('db', 'emptyArrayMultiKey', '{ "_id": 2, "val": [] }');
SELECT documentdb_distributed_test_helpers.get_feature_counter_pretty(true);
RESET documentdb.enableIndexMetadataGlobalTracking;
SELECT documentdb_api.drop_collection('db', 'emptyArrayMultiKey');
