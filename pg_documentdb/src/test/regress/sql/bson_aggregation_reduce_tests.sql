-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET documentdb.next_collection_id TO 4200;
SET documentdb.next_collection_index_id TO 4200;

-- $reduce with a null or missing initialValue still evaluates 'in' for every element
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": null, "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": null, "in": 5 } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": "$nofield", "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": false, "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": null, "in": { "$sum": ["$$value", "$$this"] } } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": null, "in": { "$concatArrays": [{ "$ifNull": ["$$value", []] }, ["$$this"]] } } } }');

-- $$value on the first iteration is null for a null initialValue and missing for a missing one
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [5], "initialValue": null, "in": { "$type": "$$value" } } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [5], "initialValue": "$nofield", "in": { "$type": "$$value" } } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1], "initialValue": null, "in": { "$ifNull": ["$$value", "x"] } } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1], "initialValue": "$nofield", "in": { "$ifNull": ["$$value", "x"] } } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": null, "in": "$$value" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": "$nofield", "in": "$$value" } } }');

-- empty input returns the initialValue as is: null stays null, missing stays missing
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [], "initialValue": null, "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [], "initialValue": "$nofield", "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$type": { "$reduce": { "input": [], "initialValue": "$nofield", "in": "$$this" } } } }');

-- a null or missing input still returns null
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": null, "initialValue": 0, "in": "$$this" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": "$nofield", "initialValue": "$nofield", "in": "$$this" } } }');

-- document-dependent input and initialValue
SELECT documentdb_api.insert_one('db', 'reduce_null_initial', '{ "_id": 1, "arr": [1, 2], "n": null, "empty": [] }');
SELECT documentdb_api.insert_one('db', 'reduce_null_initial', '{ "_id": 2, "arr": [3], "n": 10, "empty": [] }');
SELECT documentdb_api.insert_one('db', 'reduce_null_initial', '{ "_id": 3, "n": null }');

SELECT document FROM bson_aggregation_pipeline('db',
  '{ "aggregate": "reduce_null_initial", "pipeline": [ { "$sort": { "_id": 1 } }, { "$project": {
      "a": { "$reduce": { "input": "$arr", "initialValue": "$n", "in": "$$this" } },
      "b": { "$reduce": { "input": "$arr", "initialValue": "$n", "in": { "$add": [{ "$ifNull": ["$$value", 0] }, "$$this"] } } },
      "c": { "$reduce": { "input": "$arr", "initialValue": "$nofield", "in": { "$type": "$$value" } } },
      "d": { "$reduce": { "input": "$empty", "initialValue": "$n", "in": "$$this" } },
      "e": { "$reduce": { "input": "$empty", "initialValue": "$nofield", "in": "$$this" } }
  } } ] }');

-- an 'in' expression that evaluates to missing leaves $$value and the result missing
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": 0, "in": "$nofield" } } }');
SELECT bson_dollar_project('{}', '{"result": { "$reduce": { "input": [1, 2], "initialValue": 0, "in": { "$cond": [{ "$eq": ["$$this", 1] }, "$nofield", { "$type": "$$value" }] } } } }');
