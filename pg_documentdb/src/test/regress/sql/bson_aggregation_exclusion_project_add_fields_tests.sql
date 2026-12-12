-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 4700;
SET documentdb.next_collection_index_id TO 4700;

-- An exclusion $project (or $unset) followed by $set/$addFields: the $set expressions
-- must be evaluated against the document after the exclusion.
SELECT documentdb_api.insert_one('db', 'excl_addfields', '{ "_id": 1, "a": 1, "b": 2, "c": 3 }');
SELECT documentdb_api.insert_one('db', 'excl_addfields_nested', '{ "_id": 1, "n": { "x": 1, "y": 2 }, "arr": [ { "x": 1, "y": 2 }, { "x": 3, "y": 4 } ] }');

-- exclusion $project followed by $set reading $$ROOT
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "doc": "$$ROOT" } } ], "cursor": {} }');

-- exclusion $project followed by $set reading the excluded field
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": "$b" } } ], "cursor": {} }');

-- $unset followed by $set reading $$CURRENT
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": "b" }, { "$set": { "doc": "$$CURRENT" } } ], "cursor": {} }');

-- exclusion $project followed by $addFields reading $$ROOT
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$addFields": { "doc": "$$ROOT" } } ], "cursor": {} }');

-- $$ROOT and $$CURRENT with a path to the excluded field
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": "$$ROOT.b", "y": "$$CURRENT.b" } } ], "cursor": {} }');

-- excluded field read inside an operator
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": { "$ifNull": [ "$b", "missing" ] } } } ], "cursor": {} }');

-- excluded field read through a $let variable
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": { "$let": { "vars": { "v": "$b" }, "in": "$$v" } } } } ], "cursor": {} }');

-- $unset with multiple fields
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": [ "b", "c" ] }, { "$set": { "doc": "$$ROOT" } } ], "cursor": {} }');

-- _id exclusion
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "_id": 0 } }, { "$set": { "x": "$_id", "doc": "$$ROOT" } } ], "cursor": {} }');

-- controls: another stage in between, inclusion projection, $group, $replaceRoot
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "y": 1 } }, { "$set": { "doc": "$$ROOT" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "a": 1, "c": 1 } }, { "$set": { "doc": "$$ROOT" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$group": { "_id": null, "doc": { "$first": "$$ROOT" } } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$replaceRoot": { "newRoot": { "doc": "$$ROOT" } } } ], "cursor": {} }');

-- expressions that do not read an excluded field
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": "$a", "y": "$$ROOT.c" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": 10, "y": { "$add": [ 1, 2 ] } } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": { "$literal": "$b" } } } ], "cursor": {} }');

-- an excluded field that is set again goes to the end of the document
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "b": "$a" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "b": 5, "x": 6 } } ], "cursor": {} }');

-- dotted and nested exclusions
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "v": "$n" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "v": "$n.x" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "arr.y": 0 } }, { "$set": { "v": "$arr.y", "w": "$arr" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n": 0 } }, { "$set": { "n.z": 1 } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "arr.y": 0 } }, { "$set": { "arr.z": 1 } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n": { "y": 0 } } }, { "$set": { "v": "$n" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "v": "$n.y" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n": 0 } }, { "$set": { "v": "$n.x" } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "n": 5 } } ], "cursor": {} }');

-- $unset does not take the variable spec, a $set after it still sees let variables and $$NOW
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": "b" }, { "$set": { "t": { "$type": "$$NOW" } } } ], "cursor": {} }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": "b" }, { "$set": { "t": "$$v" } } ], "cursor": {}, "let": { "v": 7 } }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "t": "$$v" } } ], "cursor": {}, "let": { "v": 7 } }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": "b" }, { "$set": { "t": 1 } } ], "cursor": {} }');

-- the exclusion is not merged into a $set that reads or writes an excluded field
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "doc": "$$ROOT" } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": "$b" } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$unset": "b" }, { "$set": { "doc": "$$CURRENT" } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "v": "$n" } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n": 0 } }, { "$set": { "n.z": 1 } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "b": 5, "x": 6 } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "n": 5 } } ], "cursor": {} }');

-- the exclusion is still merged into a $set that neither reads nor writes an excluded field
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": "$a", "y": "$$ROOT.c" } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields", "pipeline": [ { "$project": { "b": 0 } }, { "$set": { "x": 10, "y": { "$add": [ 1, 2 ] } } } ], "cursor": {} }');
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "excl_addfields_nested", "pipeline": [ { "$project": { "n.y": 0 } }, { "$set": { "v": "$n.x" } } ], "cursor": {} }');
