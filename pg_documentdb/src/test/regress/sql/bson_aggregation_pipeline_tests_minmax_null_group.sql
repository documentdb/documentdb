-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_api_catalog,documentdb_core,pg_catalog;

SET documentdb.next_collection_id TO 25705000;
SET documentdb.next_collection_index_id TO 25705000;

-- =============================================================================
-- $min / $max null / missing handling matrix.
--
-- $min / $max ignore explicit null and missing values, returning null only
-- when every value in the group is null / missing.
--
-- Missing fields are excluded by WithExpr.
-- =============================================================================

SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "normal_100", "score": 100 }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "normal_65", "score": 65 }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "explicit_null", "score": null }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "missing_score" }');

-- Group where every value is null or missing.
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "all_null_1", "grp": "empty", "score": null }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "all_null_2", "grp": "empty" }');

-- Group whose only non-null value is MinKey. Although MinKey sorts below null,
-- $max must return MinKey.
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "minkey_1", "grp": "mk", "score": { "$minKey": 1 } }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "minkey_2", "grp": "mk", "score": null }');

-- Group mixing normal values with a missing field only (no explicit null).
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "miss_100", "grp": "miss", "score": 100 }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "miss_65", "grp": "miss", "score": 65 }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "miss_none", "grp": "miss" }');

-- Group whose values are all explicit null (no missing).
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "allnull_1", "grp": "allnull", "score": null }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "allnull_2", "grp": "allnull", "score": null }');

-- Group whose values are all missing (field absent, no explicit null).
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "allmissing_1", "grp": "allmissing" }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "allmissing_2", "grp": "allmissing" }');

-- =============================================================================
-- WithExpr accumulators exclude null and missing values.
-- =============================================================================

-- $group: $min skips explicit null / missing -> 65
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": { "$exists": false } } }, { "$group": { "_id": null, "min_score": { "$min": "$score" } } } ] }');
-- $group: $max skips explicit null / missing -> 100
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": { "$exists": false } } }, { "$group": { "_id": null, "max_score": { "$max": "$score" } } } ] }');
-- $group: all values null/missing -> null
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "empty" } }, { "$group": { "_id": "$grp", "min_score": { "$min": "$score" }, "max_score": { "$max": "$score" } } } ] }');
-- $group: all explicit null (no missing) -> null
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "allnull" } }, { "$group": { "_id": "$grp", "min_score": { "$min": "$score" }, "max_score": { "$max": "$score" } } } ] }');
-- $group: all missing (no explicit null) -> null
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "allmissing" } }, { "$group": { "_id": "$grp", "min_score": { "$min": "$score" }, "max_score": { "$max": "$score" } } } ] }');
-- $group: $max over { MinKey, null } skips null -> MinKey
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "mk" } }, { "$group": { "_id": "$grp", "max_score": { "$max": "$score" } } } ] }');
-- $group: missing-only group -> $min 65, $max 100
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "miss" } }, { "$group": { "_id": "$grp", "min_score": { "$min": "$score" }, "max_score": { "$max": "$score" } } } ] }');
-- $setWindowFields: mixed null/missing partition
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": { "$exists": false } } }, { "$setWindowFields": { "sortBy": { "_id": 1 }, "output": { "min_score": { "$min": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } }, "max_score": { "$max": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } } } } }, { "$limit": 1 }, { "$project": { "_id": 0, "min_score": 1, "max_score": 1 } } ] }');
-- $setWindowFields: all null/missing partition
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "empty" } }, { "$setWindowFields": { "sortBy": { "_id": 1 }, "output": { "min_score": { "$min": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } }, "max_score": { "$max": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } } } } }, { "$limit": 1 }, { "$project": { "_id": 0, "min_score": 1, "max_score": 1 } } ] }');
-- $setWindowFields: { MinKey, null } partition -> $max MinKey
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "mk" } }, { "$setWindowFields": { "sortBy": { "_id": 1 }, "output": { "max_score": { "$max": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } } } } }, { "$limit": 1 }, { "$project": { "_id": 0, "max_score": 1 } } ] }');
-- $setWindowFields: missing-only partition -> $min 65, $max 100
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "miss" } }, { "$setWindowFields": { "sortBy": { "_id": 1 }, "output": { "min_score": { "$min": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } }, "max_score": { "$max": "$score", "window": { "documents": [ "unbounded", "unbounded" ] } } } } }, { "$limit": 1 }, { "$project": { "_id": 0, "min_score": 1, "max_score": 1 } } ] }');

-- Null-skipping must preserve case-insensitive string ordering.
SET documentdb_core.enableCollation TO on;
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "collated_1", "grp": "collated", "score": "a" }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "collated_2", "grp": "collated", "score": "B" }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "collated_3", "grp": "collated", "score": null }');
SELECT documentdb_api.insert_one('db','minmax_null_test','{ "_id": "collated_4", "grp": "collated" }');
SELECT document FROM bson_aggregation_pipeline('db', '{ "aggregate": "minmax_null_test", "pipeline": [ { "$match": { "grp": "collated" } }, { "$group": { "_id": null, "min_score": { "$min": "$score" }, "max_score": { "$max": "$score" } } } ], "collation": { "locale": "en", "strength": 2 } }');
RESET documentdb_core.enableCollation;
