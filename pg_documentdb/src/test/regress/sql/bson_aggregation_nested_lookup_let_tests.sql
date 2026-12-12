-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 4100;
SET documentdb.next_collection_index_id TO 4100;

-- A nested $lookup's let can reference variables defined by the let of an
-- enclosing $lookup (https://github.com/documentdb/documentdb/issues/863).
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'outer_coll', '{ "_id": 1 }');
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'outer_coll', '{ "_id": 2 }');
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'mid_coll', '{ "_id": 11, "a": 1 }');
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'mid_coll', '{ "_id": 12, "a": 2 }');
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'inner_coll', '{ "_id": 21, "a": 1 }');
SELECT documentdb_api.insert_one('nested_lookup_let_db', 'deep_coll', '{ "_id": 31, "a": 1, "x": "deep" }');

-- single level let still works
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$project": { "_id": 0, "v": "$$a" } } ], "as": "j" } } ], "cursor": {} }');

-- inner let re-binds a variable of the outer let (the case from the issue)
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "aa": "$$a" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$aa" ] } } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- three levels: each let references the enclosing one, and the innermost
-- pipeline can still see the outermost variable directly
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "aa": "$$a" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$aa" ] } } }, { "$lookup": { "from": "deep_coll", "let": { "aaa": "$$aa" }, "pipeline": [ { "$match": { "$expr": { "$and": [ { "$eq": [ "$a", "$$aaa" ] }, { "$eq": [ "$a", "$$a" ] } ] } } }, { "$project": { "_id": 0, "x": 1, "a1": "$$a", "a2": "$$aa", "a3": "$$aaa" } } ], "as": "m" } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- inner let shadows an outer variable: the inner let expression sees the outer
-- value, the inner pipeline sees the inner value and the outer pipeline keeps the outer value
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "a": { "$add": [ "$$a", 100 ] } }, "pipeline": [ { "$project": { "_id": 0, "inner": "$$a" } } ], "as": "k" } }, { "$addFields": { "outer": "$$a" } } ], "as": "j" } } ], "cursor": {} }');

-- localField/foreignField combined with let and pipeline at both levels
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "localField": "_id", "foreignField": "a", "let": { "a": "$_id" }, "pipeline": [ { "$lookup": { "from": "inner_coll", "localField": "a", "foreignField": "a", "let": { "aa": { "$multiply": [ "$$a", 2 ] } }, "pipeline": [ { "$project": { "_id": 0, "v": "$$aa", "o": "$$a" } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- $$NOW alongside an outer variable in the inner let
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "aa": "$$a", "t": "$$NOW" }, "pipeline": [ { "$project": { "_id": 0, "aa": "$$aa", "sameNow": { "$eq": [ "$$t", "$$NOW" ] } } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- an outer variable bound to a missing field stays missing in the inner let
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "m": "$missing", "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "mm": "$$m" }, "pipeline": [ { "$project": { "_id": 0, "mm": "$$mm", "isMissing": { "$eq": [ { "$type": "$$mm" }, "missing" ] } } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- document and array valued outer variables, including a dotted reference
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "o": { "id": "$_id", "arr": [ "$_id", 7 ] } }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$o.id" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "oo": "$$o", "first": { "$arrayElemAt": [ "$$o.arr", 1 ] } }, "pipeline": [ { "$project": { "_id": 0, "oo": "$$oo", "first": "$$first" } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {} }');

-- command level let combined with an outer lookup let in a nested lookup let
SELECT document FROM bson_aggregation_pipeline('nested_lookup_let_db',
    '{ "aggregate": "outer_coll", "pipeline": [ { "$sort": { "_id": 1 } }, { "$lookup": { "from": "mid_coll", "let": { "a": "$_id" }, "pipeline": [ { "$match": { "$expr": { "$eq": [ "$a", "$$a" ] } } }, { "$lookup": { "from": "inner_coll", "let": { "s": { "$add": [ "$$a", "$$x" ] } }, "pipeline": [ { "$project": { "_id": 0, "s": "$$s", "x": "$$x" } } ], "as": "k" } } ], "as": "j" } } ], "cursor": {}, "let": { "x": 5 } }');
