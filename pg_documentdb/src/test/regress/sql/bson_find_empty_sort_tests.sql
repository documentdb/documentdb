-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 4600;
SET documentdb.next_collection_index_id TO 4600;

-- An empty sort document on find means no sort; an empty $sort stage is an error.
SELECT documentdb_api.insert_one('emptySortDb', 'coll', '{ "_id": 1, "a": 3 }', NULL);
SELECT documentdb_api.insert_one('emptySortDb', 'coll', '{ "_id": 2, "a": 1 }', NULL);
SELECT documentdb_api.insert_one('emptySortDb', 'coll', '{ "_id": 3, "a": 2 }', NULL);

-- find with an empty sort returns documents as if no sort was given
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": {} }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "filter": {}, "sort": {} }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "filter": { "a": { "$gt": 1 } }, "sort": {} }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "filter": { "a": { "$gt": 1 } }, "sort": {}, "skip": 1, "limit": 1, "projection": { "_id": 0, "a": 1 } }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": {}, "limit": 2 }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": {}, "projection": { "a": 1 } }');

-- through the cursor API
SELECT bson_dollar_project(cursorPage, '{ "cursor.firstBatch": 1, "ok": 1 }') FROM find_cursor_first_page('emptySortDb', '{ "find": "coll", "sort": {}, "batchSize": 1 }');

-- a non-empty sort is still applied
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": { "a": 1 } }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "filter": {}, "sort": { "a": -1 }, "limit": 2 }');

-- sort must still be a document
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": 1 }');

-- find on a view with an empty sort
SELECT documentdb_api.create_collection_view('emptySortDb', '{ "create": "coll_view", "viewOn": "coll", "pipeline": [ { "$match": { "a": { "$gte": 2 } } } ] }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll_view", "sort": {} }');

-- an empty $sort stage in an aggregation pipeline is still an error
SELECT document FROM bson_aggregation_pipeline('emptySortDb', '{ "aggregate": "coll", "pipeline": [ { "$sort": {} } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('emptySortDb', '{ "aggregate": "coll", "pipeline": [ { "$match": {} }, { "$sort": {} } ], "cursor": {} }');

-- findAndModify with an empty sort acts on the first matching document
SELECT documentdb_api.find_and_modify('emptySortDb', '{ "findAndModify": "coll", "query": { "a": { "$gte": 1 } }, "sort": {}, "remove": true }');
SELECT documentdb_api.find_and_modify('emptySortDb', '{ "findAndModify": "coll", "query": { "a": { "$gte": 1 } }, "sort": {}, "update": { "$inc": { "a": 10 } }, "new": true }');
SELECT document FROM bson_aggregation_find('emptySortDb', '{ "find": "coll", "sort": { "_id": 1 } }');
