-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;

SET documentdb.next_collection_id TO 87000;
SET documentdb.next_collection_index_id TO 87000;

-- ============================================================================
-- Project push-up before $unwind — single-node tests
--
-- Covers:
--   Section 1 — positive trigger cases (rewrite fires, result equality,
--               EXPLAIN shows the synthetic $project with the expected fields)
--   Section 2 — bail-out cases (rewrite must NOT fire)
--   Section 3 — multiple $unwind stages before the $group
--   Section 4 — telemetry (applicability counter)
--   Section 5 — index-pushdown preservation
--   Section 6 — project push-up across a view boundary
--   Section 7 — $replaceRoot / $replaceWith reshape stage
--   Section 8 — telemetry for the new reshape stages
--
-- The synthetic $project, when emitted, looks like:
--   bson_dollar_project(collection.document,
--                       '{ "<f1>" : 1, ..., "_id" : <0|1> }'::bson, ...)
-- and sits immediately under bson_dollar_unwind in the plan.
-- ============================================================================


-- ----------------------------------------------------------------------------
-- Setup: dataset
-- ----------------------------------------------------------------------------

-- Each document has:
--   regionId    — a top-level scalar (used by upstream $match)
--   ownerId     — a top-level scalar (used by downstream $group)
--   noise       — a wide payload field that the synthetic project should drop
--   items       — an array of sub-documents (the $unwind target)
--   tag         — used to test field-prefix dedup interaction
SELECT documentdb_api.insert_one('proj_pushup_db', 'orders_coll',
    '{ "_id": 1, "regionId": "north", "ownerId": "A",
       "noise": "wide-payload-aaaaa",
       "tag": "t1",
       "items": [ {"kind": "x", "qty": 1}, {"kind": "y", "qty": 2} ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'orders_coll',
    '{ "_id": 2, "regionId": "north", "ownerId": "B",
       "noise": "wide-payload-bbbbb",
       "tag": "t2",
       "items": [ {"kind": "x", "qty": 3} ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'orders_coll',
    '{ "_id": 3, "regionId": "south", "ownerId": "A",
       "noise": "wide-payload-ccccc",
       "tag": "t3",
       "items": [ {"kind": "x", "qty": 4}, {"kind": "z", "qty": 5} ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'orders_coll',
    '{ "_id": 4, "regionId": "north", "ownerId": "B",
       "noise": "wide-payload-ddddd",
       "tag": "t4",
       "items": [ {"kind": "y", "qty": 6}, {"kind": "x", "qty": 7} ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'dynamic_field_coll',
    '{ "_id": 1, "items": [0], "selector": "payload", "payload": { "x": 1 } }', NULL);

-- Index on regionId, used by Section 5 to assert the pre-unwind $match still
-- pushes to the index after our $project is injected above $unwind.
SET client_min_messages TO WARNING;
SELECT documentdb_api_internal.create_indexes_non_concurrently('proj_pushup_db',
    '{ "createIndexes": "orders_coll", "indexes": [ { "key": { "regionId": 1 }, "name": "regionId_1" } ] }',
    true);
RESET client_min_messages;


-- ============================================================================
-- Section 1 — positive trigger cases
--
-- For each: run the pipeline with the GUC off (baseline) and then on (so the
-- result rows in the two outputs are identical, proving result equivalence)
-- and inspect the GUC-on EXPLAIN to confirm the synthetic project's field
-- list. A $sort at the tail keeps row ordering deterministic.
-- ============================================================================


-- 1.1 Canonical shape: $match -> $unwind -> $match -> $group
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.2 Accumulator with a "$path" argument — accumulator's source field is
-- carried through. items is already in the set (from unwind) so no duplicate.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } }
    ],
    "cursor": {}
}');


-- 1.3 Accumulator with a constant argument — contributes no field reference;
-- the project list contains only the unwind path + group _id top-level.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$sum": 1 } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');


-- 1.4 Compound _id — every key in the _id document contributes its top-level.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "owner": "$ownerId", "region": "$regionId" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "owner": "$ownerId", "region": "$regionId" } } }
    ],
    "cursor": {}
}');


-- 1.5 $group references _id ($_id) — synthetic project keeps _id (_id: 1).
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$_id" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$_id" } }
    ],
    "cursor": {}
}');


-- 1.6 $match between $unwind and $group references _id — project keeps _id.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "_id": { "$gte": 2 } } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "_id": { "$gte": 2 } } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.7 Group accumulator references _id ($first: "$_id") — project keeps _id.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "firstId": { "$first": "$_id" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "firstId": { "$first": "$_id" } } }
    ],
    "cursor": {}
}');


-- 1.8 $unwind in document form, with preserveNullAndEmptyArrays — the option
-- does not affect what source fields are needed; rewrite still fires.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": { "path": "$items", "preserveNullAndEmptyArrays": true } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": { "path": "$items", "preserveNullAndEmptyArrays": true } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.9 $match using dotted paths — project list keeps only top-level "items".
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "items.qty": { "$gte": 4 } } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "items.qty": { "$gte": 4 } } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.10 $match with $and / $or logical operators — recursive walk
-- handles nested logical subdocs and dotted paths.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "$and": [ { "regionId": "north" }, { "$or": [ { "ownerId": "A" }, { "tag": "t4" } ] } ] } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "$and": [ { "items.kind": "x" }, { "$or": [ { "items.qty": 1 }, { "items.qty": 7 } ] } ] } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.11 Multiple $match stages between $unwind and $group — every match's
-- top-levels are accumulated into the consumed set.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$match": { "ownerId": "A" } },
        { "$group": { "_id": "$tag" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$match": { "ownerId": "A" } },
        { "$group": { "_id": "$tag" } }
    ],
    "cursor": {}
}');


-- 1.12 Tail stages after $group ($sort, $limit) don't block the rewrite —
-- they execute after the group and don't reference new source-doc fields.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$sum": 1 } } },
        { "$sort": { "_id": 1 } },
        { "$limit": 5 }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$sum": 1 } } },
        { "$sort": { "_id": 1 } },
        { "$limit": 5 }
    ],
    "cursor": {}
}');


-- 1.13 $unwind on a nested path ("$items.qty") — only the top-level "items"
-- is added to the project.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items.qty" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.14 $match with $nor logical operator — recursive walk extracts the
-- top-level field references from the negated subdocs.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "$nor": [ { "regionId": "south" }, { "tag": "t2" } ] } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "$nor": [ { "regionId": "south" }, { "tag": "t2" } ] } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.15 Multiple accumulators in one $group (incl. $push which returns an
-- array). Each accumulator's $path arg contributes its top-level to the
-- consumed set; constants contribute nothing. items is already present
-- (from the unwind), so $sum:"$items.qty" doesn't add a duplicate.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": {
            "_id": "$ownerId",
            "n": { "$sum": 1 },
            "total": { "$sum": "$items.qty" },
            "firstTag": { "$first": "$tag" },
            "kinds": { "$push": "$items.kind" }
        } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": {
            "_id": "$ownerId",
            "n": { "$sum": 1 },
            "total": { "$sum": "$items.qty" },
            "firstTag": { "$first": "$tag" },
            "kinds": { "$push": "$items.kind" }
        } }
    ],
    "cursor": {}
}');


-- 1.16 $group _id is a constant (null, scalar, literal string, or empty
-- doc) — groups every row into a single bucket and references no source
-- fields. The synthetic project keeps only the unwind-path top-level.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": null, "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": null, "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');


-- 1.17 $match with top-level $comment — $comment is a pure metadata no-op,
-- so the optimizer skips it in the walk instead of bailing. The remaining
-- field references (e.g. ownerId) populate the consumed set.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "$comment": "trace-tag-xyz", "ownerId": "A" } },
        { "$group": { "_id": "$ownerId" } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "$comment": "trace-tag-xyz", "ownerId": "A" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 1.18 Accumulator argument is an empty document (canonical for $count).
-- An empty BSON document references no source fields, so it contributes
-- nothing to the consumed set and is treated equivalently to a constant.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$count": {} } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "n": { "$count": {} } } }
    ],
    "cursor": {}
}');


-- ============================================================================
-- Section 2 — bail-out cases
--
-- For each: GUC is ON, but the pipeline shape (or downstream stage) must
-- prevent the rewrite from firing. EXPLAIN must not show bson_dollar_project
-- between the collection scan and bson_dollar_unwind (or above the scan in
-- "no unwind" cases).
-- ============================================================================

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;


-- 2.1 No $unwind in pipeline — nothing to do.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.2 $unwind but no $group after it.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" }
    ],
    "cursor": {}
}');


-- 2.3 $addFields between $unwind and $group — not an allowed intermediate
-- stage, so bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$addFields": { "extra": 1 } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.4 $project between $unwind and $group — not an allowed intermediate
-- stage, so bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$project": { "ownerId": 1, "items": 1 } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.5 $sort between $unwind and $group — not an allowed intermediate
-- stage, so bail. (Logically safe to support: $sort just reorders rows.
-- Deferred — see plan.md.)
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$sort": { "items.qty": 1 } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.5a Once $sort disqualifies the tracking window, later allowed stages do
-- not make the pipeline eligible again.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$sort": { "items.qty": 1 } },
        { "$unwind": "$items" },
        { "$match": { "ownerId": "A" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.6 $group _id is $$ROOT — the rewrite cannot infer a safe projection.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$$ROOT" } }
    ],
    "cursor": {}
}');


-- 2.7 $group _id is a complex expression — TryExtractFlatDollarFieldPaths
-- returns false, we bail (the simple-paths-only constant special case in
-- ValueReferencesNoSourceFields does not match arbitrary expression docs).
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "$concat": [ "$ownerId", "$regionId" ] } } }
    ],
    "cursor": {}
}');


-- 2.8 Accumulator argument is a complex expression — out of scope; bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "z": { "$sum": { "$multiply": [ "$items.qty", 2 ] } } } }
    ],
    "cursor": {}
}');


-- 2.9 Accumulator argument is $$ROOT — out of scope; bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId", "snap": { "$first": "$$ROOT" } } }
    ],
    "cursor": {}
}');


-- 2.10 $match with $expr — special top-level operator; bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "$expr": { "$eq": [ "$ownerId", "A" ] } } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.11 $match with $jsonSchema — special top-level operator; bail.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "$jsonSchema": { "required": [ "ownerId" ] } } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.12 Pipeline contains $lookup (joinStatus = HasJoinsOrUnions) — bail
-- even though the unwind/group pair downstream looks otherwise eligible.
SELECT documentdb_api.insert_one('proj_pushup_db', 'lookup_target',
    '{ "_id": 1, "ownerId": "A", "name": "Alice" }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'lookup_target',
    '{ "_id": 2, "ownerId": "B", "name": "Bob" }', NULL);

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$lookup": { "from": "lookup_target", "localField": "ownerId", "foreignField": "ownerId", "as": "owner_doc" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.13 Pipeline contains $unionWith — same bail reason as 2.12.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unionWith": { "coll": "lookup_target" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.14 Match references more distinct top-level fields than the optimizer's
-- PROJECT_PUSHUP_MAX_FIELDS cap (64). TryAddFieldToSet returns false on
-- overflow → CollectMatchTopLevelPaths returns false → the rewrite bails.
-- The counter still bumps for the candidate unwind/group shape. We exercise this with a $and of 70
-- single-field subdocs (f1..f70), and use a DO block + counter assertion to
-- avoid embedding the 70-field JSON in the EXPLAIN output.
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
DO $body$
DECLARE
    j text;
    i int;
BEGIN
    j := '{"$and":[';
    FOR i IN 1..70 LOOP
        IF i > 1 THEN
            j := j || ',';
        END IF;
        j := j || format('{"f%s":%s}', i, i);
    END LOOP;
    j := j || ']}';
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db'::text,
        ('{"aggregate":"orders_coll","pipeline":[{"$unwind":"$items"},{"$match":' || j || '},{"$group":{"_id":"$ownerId"}}],"cursor":{}}')::documentdb_core.bson
    );
END $body$;

-- Counter must bump: the consumed-field-set overflow prevents the rewrite,
-- but the pipeline is still a candidate unwind/group shape for telemetry.
SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_group';


-- 2.15 $unwind with includeArrayIndex — the synthesized index field is
-- created post-unwind, so the optimization does not apply. No synthetic
-- $project is injected before the $unwind.
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": { "path": "$items", "includeArrayIndex": "ix" } },
        { "$group": { "_id": "$ownerId", "maxIdx": { "$max": "$ix" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": { "path": "$items", "includeArrayIndex": "ix" } },
        { "$group": { "_id": "$ownerId", "maxIdx": { "$max": "$ix" } } }
    ],
    "cursor": {}
}');


-- 2.16 includeArrayIndex name equals the unwind path's top-level. The
-- optimization is disabled whenever includeArrayIndex is present, so no
-- synthetic $project is injected before the $unwind.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": { "path": "$items", "includeArrayIndex": "items" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 2.17 $group _id is an operator expression with a simple "$path" argument.
-- The operator can have dependencies beyond that direct path, so the rewrite
-- must bail rather than treating it as a compound object.
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "$getField": "$selector" }, "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "$getField": "$selector" }, "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$group": { "_id": { "$getField": "$selector" }, "n": { "$sum": 1 } } }
    ],
    "cursor": {}
}');


-- ============================================================================
-- Section 3 — multiple $unwind stages before the $group
--
-- The optimization allows more than one $unwind between the first $unwind and
-- the anchoring $group. Every $unwind's top-level path, plus any intervening
-- $match's fields, must be preserved by the synthetic $project. A dedicated
-- collection with two array fields ("items" and "tags") lets us chain them.
-- ============================================================================

SELECT documentdb_api.insert_one('proj_pushup_db', 'multi_unwind_coll',
    '{ "_id": 1, "regionId": "north", "ownerId": "A",
       "noise": "wide-payload-aaaaa",
       "items": [ { "qty": 1 }, { "qty": 2 } ],
       "tags": [ "red", "blue" ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'multi_unwind_coll',
    '{ "_id": 2, "regionId": "north", "ownerId": "B",
       "noise": "wide-payload-bbbbb",
       "items": [ { "qty": 3 } ],
       "tags": [ "green" ] }', NULL);
SELECT documentdb_api.insert_one('proj_pushup_db', 'multi_unwind_coll',
    '{ "_id": 3, "regionId": "south", "ownerId": "A",
       "noise": "wide-payload-ccccc",
       "items": [ { "qty": 4 } ],
       "tags": [ "red" ] }', NULL);


-- 3.1 Two consecutive $unwind stages on different top-level array fields.
-- Both "items" and "tags" must survive the synthetic $project, along with the
-- $group key "ownerId" and the accumulator's source field "items".
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } }
    ],
    "cursor": {}
}');


-- 3.2 A $match sits between the two $unwind stages. The intermediate match's
-- top-level field ("tags") must also be carried into the synthetic $project.
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "tags": "red" } },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "tags": "red" } },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "tags": "red" } },
        { "$unwind": "$tags" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } }
    ],
    "cursor": {}
}');


-- 3.3 A later $unwind carries includeArrayIndex. The optimization is disabled
-- whenever any $unwind in the window uses includeArrayIndex, so no synthetic
-- $project is injected before the first $unwind (bail).
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": { "path": "$tags", "includeArrayIndex": "tagIdx" } },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');


-- 3.4 The second $unwind targets a nested path under the first $unwind's
-- field ("$items" then "$items.qty"). Both resolve to the same top-level
-- "items", so the synthetic $project keeps "items" once with no separate
-- nested entry; off vs on documents result equivalence.
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$items.qty" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$items.qty" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$items.qty" },
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } }
    ],
    "cursor": {}
}');



-- ============================================================================
-- Section 4 — telemetry (applicability counter)
--
-- The FEATURE_STAGE_PROJECT_PUSHUP_BEFORE_UNWIND_WITH_GROUP counter is bumped
-- when the pipeline shape matches the optimization's trigger, regardless of
-- whether the GUC is on. That gives operators prevalence data for rollout
-- decisions even before they flip the GUC.
--
-- DO blocks (PERFORM) are used to execute the pipeline without an outer
-- aggregate / projection; SELECT count(*) FROM bson_aggregation_pipeline(...)
-- trips the "Projector must be a single column" validator before planning
-- reaches our optimizer, so the counter wouldn't get a chance to bump.
-- ============================================================================

-- Reset all feature counters.
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);


-- 4.1 Bail-out shape with GUC on — counter still bumps for telemetry.
SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
DO $body$
BEGIN
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$group": { "_id": "$$ROOT" } } ], "cursor": {} }'
    );
END $body$;

SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_group';


-- 4.2 Applicable shape with GUC OFF — counter MUST bump (applicability
-- semantics, independent of GUC).
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
DO $body$
BEGIN
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$group": { "_id": "$ownerId" } } ], "cursor": {} }'
    );
END $body$;

SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_group';


-- 4.3 Multiple applicable invocations bump the counter monotonically.
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
DO $body$
BEGIN
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$group": { "_id": "$ownerId" } } ], "cursor": {} }'
    );
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$group": { "_id": "$tag" } } ], "cursor": {} }'
    );
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$group": { "_id": "$regionId" } } ], "cursor": {} }'
    );
END $body$;

SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_group';


-- ============================================================================
-- Section 5 — index-pushdown preservation
--
-- The synthetic $project sits ABOVE the pre-unwind $match in the pipeline, so
-- when an index exists on the pre-unwind match's field, the index scan must
-- still appear in the plan with the GUC on. This guards against accidentally
-- breaking index pushdown for upstream filters.
--
-- The dataset is tiny so the planner would normally prefer a Seq Scan; we
-- disable Seq Scan locally to force the index path so we can observe that
-- the filter still binds to the indexed column (not to a derived FuncExpr).
-- ============================================================================

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SET enable_seqscan TO off;

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');

RESET enable_seqscan;


-- 5.2 An index on the $group key (ownerId) cannot drive a GroupAggregate
-- pushdown when there's a $unwind in the pipeline: $unwind produces a
-- ProjectSet that breaks the ordering invariant GroupAggregate-from-index
-- requires. So the plan must fall back to HashAggregate regardless of our
-- GUC; the only structural difference between GUC-off and GUC-on should be
-- the synthetic project. This guards against accidentally regressing (or
-- spuriously triggering) any future group-by-index path through this shape.
SET client_min_messages TO WARNING;
SELECT documentdb_api_internal.create_indexes_non_concurrently('proj_pushup_db',
    '{ "createIndexes": "orders_coll", "indexes": [ { "key": { "ownerId": 1 }, "name": "ownerId_1" } ] }',
    true);
RESET client_min_messages;

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$group": { "_id": "$ownerId" } }
    ],
    "cursor": {}
}');

-- ============================================================================
-- Section 6 - project push-up crosses a view boundary
-- ============================================================================

SELECT documentdb_api.create_collection_view(
    'proj_pushup_db',
    '{
      "create": "orders_items_view",
      "viewOn": "orders_coll",
      "pipeline": [
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } }
      ]
    }'
);

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_items_view",
    "pipeline": [
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enableProjectPushUpBeforeUnwindWithGroup TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_items_view",
    "pipeline": [
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } },
        { "$sort": { "_id": 1 } }
    ],
    "cursor": {}
}');

-- The synthetic project should be pushed below the view's unwind.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_items_view",
    "pipeline": [
        { "$group": { "_id": "$ownerId", "totalQty": { "$sum": "$items.qty" } } }
    ],
    "cursor": {}
}');


-- ============================================================================
-- Section 7 — $replaceRoot / $replaceWith reshape stage
--
-- The optimization also fires when the closing stage that reshapes the
-- document is a $replaceRoot or $replaceWith. Both are gated by
-- documentdb.enable_project_pushup_before_unwind_with_replace_root and report the
-- project_pushup_before_unwind_with_replace_root feature counter.
--
-- Same pattern as Section 1: run GUC-off then GUC-on for result equality, then
-- inspect the GUC-on EXPLAIN for the synthetic $project. A tail $sort keeps
-- ordering deterministic.
-- ============================================================================

-- 7.1 $replaceRoot with an object-literal newRoot referencing bounded fields.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "kind": "$items.kind" } } },
        { "$sort": { "owner": 1, "kind": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "kind": "$items.kind" } } },
        { "$sort": { "owner": 1, "kind": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$match": { "regionId": "north" } },
        { "$unwind": "$items" },
        { "$match": { "items.kind": "x" } },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "kind": "$items.kind" } } }
    ],
    "cursor": {}
}');


-- 7.2 $replaceRoot with a "$path" newRoot (the unwound sub-document itself).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": "$items" } },
        { "$sort": { "kind": 1, "qty": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": "$items" } },
        { "$sort": { "kind": 1, "qty": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": "$items" } }
    ],
    "cursor": {}
}');


-- 7.3 $replaceWith (bare newRoot expression) with an object literal.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "o": "$ownerId", "q": "$items.qty" } },
        { "$sort": { "o": 1, "q": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "o": "$ownerId", "q": "$items.qty" } },
        { "$sort": { "o": 1, "q": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "o": "$ownerId", "q": "$items.qty" } }
    ],
    "cursor": {}
}');


-- 7.3a $replaceWith with a constant empty document. The reshape contributes
-- no source dependencies; the first $unwind path still makes the synthetic
-- inclusion projection non-empty.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": {} }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": {} }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": {} }
    ],
    "cursor": {}
}');


-- 7.4 Bail-out: newRoot references $$ROOT — the whole document is needed, so
-- the rewrite must NOT fire (no synthetic bson_dollar_project under $unwind).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": "$$ROOT" } }
    ],
    "cursor": {}
}');


-- 7.5 Bail-out: newRoot is an operator expression ($mergeObjects) whose inputs
-- we can't statically bound.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "$mergeObjects": [ "$items", { "o": "$ownerId" } ] } }
    ],
    "cursor": {}
}');


-- 7.6 Bail-out: $replaceRoot spec with an unknown key (malformed) must not fire.
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "o": "$ownerId" }, "bogus": 1 } }
    ],
    "cursor": {}
}');


-- 7.7 GUC gating: applicable shape with the ReplaceRoot GUC OFF must not inject
-- the synthetic $project, even though the shape matches.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "o": "$ownerId" } } }
    ],
    "cursor": {}
}');
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;


-- 7.8 $replaceWith with a bare "$path" newRoot (the $replaceWith analog of 7.2,
-- which exercised the same bare-path shape via $replaceRoot).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": "$items" },
        { "$sort": { "kind": 1, "qty": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": "$items" },
        { "$sort": { "kind": 1, "qty": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": "$items" }
    ],
    "cursor": {}
}');


-- 7.9 Bail-out: $replaceRoot newRoot is a NESTED object literal
-- ({ "a": { "b": "$items.kind" } }). A newRoot follows the same flat "$path"
-- contract as a $group compound _id: only a scalar "$field" or a one-level
-- object of "$field"s is bounded. A nested sub-document is not, so the rewrite
-- bails (consistent with $group's compound _id, which also bounds only flat,
-- one-level references). $replaceRoot does not recurse into the sub-document
-- (unlike $project, cf. case 7.13).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "a": { "b": "$items.kind" } } } }
    ],
    "cursor": {}
}');


-- 7.10 Bail-out: $replaceRoot newRoot mixes a literal constant with a "$path"
-- ({ "label": "x", "o": "$ownerId" }). A flat newRoot must reference only
-- "$field"s; a constant-valued entry is not a bounded reference, so — like a
-- $group compound _id with a non-"$field" key — the rewrite bails.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "label": "x", "o": "$ownerId" } } }
    ],
    "cursor": {}
}');


-- 7.11 $replaceRoot newRoot references the source "_id" ($_id) — the synthetic
-- $project must therefore keep _id (_id: 1). (No prior $replaceRoot/$replaceWith
-- case referenced _id.)
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "id": "$_id", "k": "$items.kind" } } },
        { "$sort": { "id": 1, "k": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "id": "$_id", "k": "$items.kind" } } },
        { "$sort": { "id": 1, "k": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "id": "$_id", "k": "$items.kind" } } }
    ],
    "cursor": {}
}');


-- 7.12 Bail-out: a newRoot entry has a sub-document value holding an operator
-- expression ({ "a": { "$concat": [...] } }). A flat newRoot only bounds
-- one-level "$field" entries, so any sub-document value bails regardless of its
-- contents (cf. the plain nested object in 6.9).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "a": { "$concat": [ "$ownerId", "$regionId" ] } } } }
    ],
    "cursor": {}
}');


-- 7.13 Bail-out: a newRoot entry value is an array ({ "arr": [...] }). A flat
-- newRoot only bounds scalar "$field" entries, so an array value bails (the
-- stage itself stays valid, unlike a top-level array newRoot, which $replaceRoot
-- rejects outright).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "arr": [ "$ownerId", "$items" ] } } }
    ],
    "cursor": {}
}');


-- 7.14 Bail-out: $replaceRoot newRoot is a top-level operator expression
-- ($mergeObjects) — the $replaceRoot analog of 6.5 (which used $replaceWith).
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "orders_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceRoot": { "newRoot": { "$mergeObjects": [ "$items", { "o": "$ownerId" } ] } } }
    ],
    "cursor": {}
}');


-- 7.15 Multiple $unwind stages before $replaceRoot — the multi-$unwind window
-- also applies to $replaceRoot. Both unwound top-level fields ("items", "tags")
-- must survive the synthetic $project, along with the newRoot's "ownerId".
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "q": "$items.qty", "t": "$tags" } } },
        { "$sort": { "owner": 1, "q": 1, "t": 1 } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "q": "$items.qty", "t": "$tags" } } },
        { "$sort": { "owner": 1, "q": 1, "t": 1 } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "multi_unwind_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$unwind": "$tags" },
        { "$replaceRoot": { "newRoot": { "owner": "$ownerId", "q": "$items.qty", "t": "$tags" } } }
    ],
    "cursor": {}
}');


-- 7.16 Bail-out: $replaceWith is an operator expression with a simple "$path"
-- argument. $getField uses that path to choose another source field at runtime,
-- so the dependency set cannot be bounded statically.
SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "$getField": "$selector" } }
    ],
    "cursor": {}
}');

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "$getField": "$selector" } }
    ],
    "cursor": {}
}');

EXPLAIN (COSTS OFF, VERBOSE ON) SELECT document FROM bson_aggregation_pipeline('proj_pushup_db', '{
    "aggregate": "dynamic_field_coll",
    "pipeline": [
        { "$unwind": "$items" },
        { "$replaceWith": { "$getField": "$selector" } }
    ],
    "cursor": {}
}');


-- ============================================================================
-- Section 8 — telemetry for $replaceRoot and $replaceWith
--
-- Applicability counters bump whenever the pipeline shape matches, regardless
-- of the GUC. $replaceRoot and $replaceWith share the
-- project_pushup_before_unwind_with_replace_root counter.
-- ============================================================================

-- 8.1 $replaceRoot bumps the replace_root counter (GUC on).
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO on;
DO $body$
BEGIN
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$replaceRoot": { "newRoot": { "o": "$ownerId" } } } ], "cursor": {} }'
    );
END $body$;

SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_replace_root';


-- 8.2 $replaceWith bumps the same replace_root counter with the GUC off.
SELECT count(*) * 0 AS reset
FROM documentdb_api_internal.command_feature_counter_stats(true);

SET documentdb.enable_project_pushup_before_unwind_with_replace_root TO off;
DO $body$
BEGIN
    PERFORM document FROM bson_aggregation_pipeline(
        'proj_pushup_db',
        '{ "aggregate": "orders_coll", "pipeline": [ { "$unwind": "$items" }, { "$replaceWith": { "o": "$ownerId" } } ], "cursor": {} }'
    );
END $body$;

SELECT feature_name, usage_count
FROM documentdb_api_internal.command_feature_counter_stats(false)
WHERE feature_name = 'project_pushup_before_unwind_with_replace_root';


-- Clean up
-- ============================================================================

SELECT documentdb_api.drop_collection('proj_pushup_db', 'orders_items_view');
SELECT documentdb_api.drop_collection('proj_pushup_db', 'orders_coll');
SELECT documentdb_api.drop_collection('proj_pushup_db', 'lookup_target');
SELECT documentdb_api.drop_collection('proj_pushup_db', 'multi_unwind_coll');
