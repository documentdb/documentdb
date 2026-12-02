-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal,public;

SET citus.next_shard_id TO 300030000;
SET documentdb.next_collection_id TO 30003000;
SET documentdb.next_collection_index_id TO 30003000;

-- The unsorted $firstN and $lastN accumulators retain source documents in a
-- typed transition state that Citus ships between nodes as a partial aggregate.
-- These cases run on a real multi-node cluster so a partial state is built on a
-- worker, serialized, transported, and combined on the coordinator.
--
-- Shard visit order decides which documents a group retains, and the order the
-- coordinator combines remote partial states in is not a contract, so the cases
-- below assert order independent properties of the retained set. They still pin
-- a serial task pool and disable local execution so the combine path stays the
-- remote one rather than collapsing into a local scan.
SET documentdb.enable_first_last_n_with_expr TO on;
SET citus.propagate_set_commands TO 'local';

-- Earlier tests may exclude the coordinator from shard placement.
CREATE TEMP TABLE first_last_n_node_properties AS
SELECT nodename, nodeport, shouldhaveshards
FROM pg_dist_node WHERE noderole = 'primary';
DO $$
BEGIN
    PERFORM citus_set_node_property(nodename, nodeport, 'shouldhaveshards', true)
    FROM first_last_n_node_properties;
END;
$$;

-- 120 documents over 3 categories and 8 shards leaves roughly 5 documents per
-- category in every shard. Any n below that produces partial states that are
-- already at capacity, so combining them has to evict across partials rather
-- than simply concatenate.
SELECT count(*) AS inserted FROM (
    SELECT documentdb_api.insert_one('fln_mn_db', 'sharded_groups',
        format('{"_id":%s,"category":"%s","val":%s,"tag":"%s"}',
               position, chr(65 + position % 3), position,
               CASE WHEN position % 3 = 0 THEN 'a' ELSE 'A' END)::bson)
    FROM generate_series(1, 120) position
) documents;

SELECT documentdb_api.shard_collection('fln_mn_db', 'sharded_groups', '{ "_id": "hashed" }', false);

-- Partial states only cross a node boundary if the shards do, so check that this
-- collection's shards are spread over more than one node. A false here would mean
-- the rest of this file silently degraded into a single node run.
SELECT count(DISTINCT n.nodeport) > 1 AS shards_span_multiple_nodes
FROM documentdb_api_catalog.collections c
JOIN pg_dist_shard s ON s.logicalrelid = ('documentdb_data.documents_' || c.collection_id)::regclass
JOIN pg_dist_placement p ON p.shardid = s.shardid AND p.shardstate = 1
JOIN pg_dist_node n ON n.groupid = p.groupid
WHERE c.database_name = 'fln_mn_db' AND c.collection_name = 'sharded_groups';

-- ===== Transition on the worker, combine on the coordinator =====
-- Assert the shape of the distributed plan as properties rather than pinning the
-- rendered plan, because which task Citus displays, which shard that task reads
-- and whether the worker picks a hash or a sorted aggregate are all cost or
-- ordering details that carry no meaning here. The patterns stay loose around the
-- partial and combine helper names so they also match the binary spellings Citus
-- uses on newer versions, and the trailing parenthesis keeps bsonfirstnwithexpr
-- from also matching bsonfirstnwithexprinternal.
SET documentdb.enableExtendedExplainPlans TO on;
SELECT count(*) FILTER (WHERE plan_line LIKE '%partial_agg%bsonfirstnwithexpr(%') AS worker_partial_firstn,
       count(*) FILTER (WHERE plan_line LIKE '%partial_agg%bsonlastnwithexpr(%') AS worker_partial_lastn,
       count(*) FILTER (WHERE plan_line LIKE '%combine_agg%') AS coordinator_combines,
       count(*) FILTER (WHERE plan_line LIKE '%Task Count: 8%') AS eight_shard_tasks
FROM documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
  EXPLAIN (COSTS OFF, VERBOSE ON)
  SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":2,"input":"$val"}},"last":{"$lastN":{"n":2,"input":"$val"}}}}]}')
$cmd$, p_ignore_distributed_subplan_ids => true) AS plan_line;
RESET documentdb.enableExtendedExplainPlans;

BEGIN;
SET LOCAL citus.max_adaptive_executor_pool_size TO 1;
SET LOCAL citus.enable_local_execution TO off;

-- Which documents a group keeps depends on the order the coordinator combines
-- remote partial states in, and that order is not a contract once a group spans
-- shards, so these cases summarize the retained set instead of printing it.
-- Category A holds exactly the values with val % 3 = 0, B those with 1 and C
-- those with 2, so a single residue per group shows that every retained
-- document came from the right group and survived transport intact. The distinct
-- counts catch a combine that re-appends a document it already holds.
--
-- Whether a transition state travels as text or as bytea is decided by the
-- planner from the state type, not by citus.enable_binary_protocol, so the two
-- encodings below are not selected here. Both settings are still exercised
-- because the protocol governs how the intermediate result itself is written
-- back, and the two must agree.

-- ===== Partial states at capacity =====
-- A shard holds roughly 5 documents per category, so at n = 2 a single remote
-- partial already fills the result. For $firstN the combine then stops early and
-- discards the rest, and for $lastN it keeps appending and evicting from the
-- front, so this is the case where the two accumulators diverge most.
SET LOCAL citus.enable_binary_protocol TO off;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":2,"input":"$val"}},"last":{"$lastN":{"n":2,"input":"$val"}}}},{"$project":{"firstCount":{"$size":"$first"},"firstDistinct":{"$size":{"$setUnion":["$first"]}},"lastCount":{"$size":"$last"},"lastDistinct":{"$size":{"$setUnion":["$last"]}},"residues":{"$setUnion":[{"$map":{"input":{"$concatArrays":["$first","$last"]},"as":"v","in":{"$mod":["$$v",3]}}}]}}},{"$sort":{"_id":1}}]}');

-- ===== An n above the group size retains everything =====
-- Nothing is evicted, so $firstN and $lastN hold the identical set and the
-- whole group. Sorted comparison plus the aggregates over the retained values
-- pin the content exactly without depending on the combine order. This runs
-- under both protocol settings because it is the strongest content oracle here.
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":200,"input":"$val"}},"last":{"$lastN":{"n":200,"input":"$val"}}}},{"$project":{"retained":{"$size":"$first"},"sameSet":{"$eq":[{"$sortArray":{"input":"$first","sortBy":1}},{"$sortArray":{"input":"$last","sortBy":1}}]},"min":{"$min":"$first"},"max":{"$max":"$first"},"sum":{"$sum":"$first"}}},{"$sort":{"_id":1}}]}');

-- ===== The same two cases with the binary protocol on =====
SET LOCAL citus.enable_binary_protocol TO on;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":2,"input":"$val"}},"last":{"$lastN":{"n":2,"input":"$val"}}}},{"$project":{"firstCount":{"$size":"$first"},"firstDistinct":{"$size":{"$setUnion":["$first"]}},"lastCount":{"$size":"$last"},"lastDistinct":{"$size":{"$setUnion":["$last"]}},"residues":{"$setUnion":[{"$map":{"input":{"$concatArrays":["$first","$last"]},"as":"v","in":{"$mod":["$$v",3]}}}]}}},{"$sort":{"_id":1}}]}');
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":200,"input":"$val"}},"last":{"$lastN":{"n":200,"input":"$val"}}}},{"$project":{"retained":{"$size":"$first"},"sameSet":{"$eq":[{"$sortArray":{"input":"$first","sortBy":1}},{"$sortArray":{"input":"$last","sortBy":1}}]},"min":{"$min":"$first"},"max":{"$max":"$first"},"sum":{"$sum":"$first"}}},{"$sort":{"_id":1}}]}');

-- ===== No single partial state can satisfy the request =====
-- A group holds 40 documents spread over 8 shards, so n = 25 cannot be reached
-- from one shard's partial state. Reporting 25 proves the coordinator really
-- merged several remote partials, which the small n cases above cannot show
-- because one partial alone already fills them.
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":25,"input":"$val"}},"last":{"$lastN":{"n":25,"input":"$val"}}}},{"$project":{"firstCount":{"$size":"$first"},"firstDistinct":{"$size":{"$setUnion":["$first"]}},"lastCount":{"$size":"$last"},"lastDistinct":{"$size":{"$setUnion":["$last"]}},"residues":{"$setUnion":[{"$map":{"input":{"$concatArrays":["$first","$last"]},"as":"v","in":{"$mod":["$$v",3]}}}]}}},{"$sort":{"_id":1}}]}');

-- ===== The new accumulators agree with the legacy ones =====
SET LOCAL documentdb.enable_first_last_n_with_expr TO off;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":25,"input":"$val"}},"last":{"$lastN":{"n":25,"input":"$val"}}}},{"$project":{"firstCount":{"$size":"$first"},"firstDistinct":{"$size":{"$setUnion":["$first"]}},"lastCount":{"$size":"$last"},"lastDistinct":{"$size":{"$setUnion":["$last"]}},"residues":{"$setUnion":[{"$map":{"input":{"$concatArrays":["$first","$last"]},"as":"v","in":{"$mod":["$$v",3]}}}]}}},{"$sort":{"_id":1}}]}');
SET LOCAL documentdb.enable_first_last_n_with_expr TO on;

-- ===== Variables and collation survive the node boundary =====
-- The partial state carries the let spec and the collation, so a case
-- insensitive comparison has to produce the same answer on every worker. Every
-- document in a group projects to the same value here, so the result does not
-- depend on which documents the group kept.
SET LOCAL documentdb_core.enableCollation TO on;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":3,"input":{"matched":{"$eq":["$tag","$$target"]},"nested":["$category","$$label","$missing"]}}},"last":{"$lastN":{"n":3,"input":{"matched":{"$eq":["$tag","$$target"]},"nested":["$category","$$label","$missing"]}}}}},{"$sort":{"_id":1}}],"let":{"target":"a","label":{"key":{"$numberLong":"42"}}},"collation":{"locale":"en","strength":1}}');

-- ===== Computed documents feed remote partial aggregation =====
-- Retaining the whole group makes the result independent of shard visit order.
SET LOCAL documentdb.enableExtendedExplainPlans TO on;
SELECT count(*) FILTER (WHERE plan_line LIKE '%partial_agg%bsonfirstnwithexpr(%') > 0 AS worker_partial_firstn,
       count(*) FILTER (WHERE plan_line LIKE '%partial_agg%bsonlastnwithexpr(%') > 0 AS worker_partial_lastn,
       count(*) FILTER (WHERE plan_line LIKE '%combine_agg%') > 0 AS coordinator_combines
FROM documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
  EXPLAIN (COSTS OFF, VERBOSE ON)
  SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$project":{"category":1,"tag":{"$concat":["$tag","$$suffix"]}}},{"$group":{"_id":"$category","first":{"$firstN":{"n":200,"input":{"$eq":["$tag","$$target"]}}},"last":{"$lastN":{"n":200,"input":{"$eq":["$tag","$$target"]}}}}},{"$project":{"firstCount":{"$size":"$first"},"lastCount":{"$size":"$last"},"allMatch":{"$eq":[{"$setUnion":["$first","$last"]},[true]]}}},{"$sort":{"_id":1}}],"let":{"suffix":"!","target":"a!"},"collation":{"locale":"en","strength":1}}')
$cmd$, p_ignore_distributed_subplan_ids => true) AS plan_line;
SET LOCAL documentdb.enableExtendedExplainPlans TO off;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"sharded_groups","pipeline":[{"$project":{"category":1,"tag":{"$concat":["$tag","$$suffix"]}}},{"$group":{"_id":"$category","first":{"$firstN":{"n":200,"input":{"$eq":["$tag","$$target"]}}},"last":{"$lastN":{"n":200,"input":{"$eq":["$tag","$$target"]}}}}},{"$project":{"firstCount":{"$size":"$first"},"lastCount":{"$size":"$last"},"allMatch":{"$eq":[{"$setUnion":["$first","$last"]},[true]]}}},{"$sort":{"_id":1}}],"let":{"suffix":"!","target":"a!"},"collation":{"locale":"en","strength":1}}');
ROLLBACK;

-- ===== Window operators over a sharded collection =====
-- $setWindowFields evaluates on the coordinator over a distributed subplan, so
-- this covers the document expression the window path hands to the accumulator.
-- Window functions never combine or serialize a transition state, so this section
-- exercises transition and final in a distributed query shape only and adds no
-- wire path coverage.
-- The new accumulators are only selected when there is no sortBy, and without a
-- sortBy the row order inside a partition is not defined, so every case below
-- asserts an order independent property rather than a positional one.
SELECT count(*) AS inserted FROM (
    SELECT documentdb_api.insert_one('fln_mn_db', 'window_groups',
        format('{"_id":%s,"category":"%s","val":%s}',
               position, chr(65 + position % 3), position)::bson)
    FROM generate_series(1, 9) position
) documents;

SELECT documentdb_api.shard_collection('fln_mn_db', 'window_groups', '{ "_id": "hashed" }', false);

-- The window results below are identical with the flag on and with it off, so
-- first pin which aggregate the window path actually selected. Without this the
-- flag off cases would still pass if the no-sortBy gate stopped routing to the
-- new accumulators altogether.
SET documentdb.enableExtendedExplainPlans TO on;
SELECT count(*) FILTER (WHERE plan_line LIKE '%bsonfirstnwithexpr(%') AS firstn_with_expr,
       count(*) FILTER (WHERE plan_line LIKE '%bsonfirstnonsorted(%') AS firstn_legacy
FROM documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
  EXPLAIN (COSTS OFF, VERBOSE ON)
  SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":5,"input":"$val"}}}}}]}')
$cmd$, p_ignore_window_details => true, p_ignore_distributed_subplan_ids => true) AS plan_line;

SET documentdb.enable_first_last_n_with_expr TO off;
SELECT count(*) FILTER (WHERE plan_line LIKE '%bsonfirstnwithexpr(%') AS firstn_with_expr,
       count(*) FILTER (WHERE plan_line LIKE '%bsonfirstnonsorted(%') AS firstn_legacy
FROM documentdb_distributed_test_helpers.run_explain_and_trim($cmd$
  EXPLAIN (COSTS OFF, VERBOSE ON)
  SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":5,"input":"$val"}}}}}]}')
$cmd$, p_ignore_window_details => true, p_ignore_distributed_subplan_ids => true) AS plan_line;
SET documentdb.enable_first_last_n_with_expr TO on;
RESET documentdb.enableExtendedExplainPlans;

BEGIN;
SET LOCAL citus.max_adaptive_executor_pool_size TO 1;
SET LOCAL citus.enable_local_execution TO off;

-- An n at or above the partition size retains the whole partition, so sorting
-- the result makes it independent of the row order the window sees.
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":5,"input":"$val"}},"last":{"$lastN":{"n":5,"input":"$val"}}}}},{"$project":{"_id":1,"partition":{"$sortArray":{"input":"$first","sortBy":1}},"sameSet":{"$eq":[{"$sortArray":{"input":"$first","sortBy":1}},{"$sortArray":{"input":"$last","sortBy":1}}]}}},{"$sort":{"_id":1}}]}');

-- Each partition holds 3 rows, so with n = 2 the first and last windows overlap
-- by exactly one row and their union is always the whole partition.
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":2,"input":"$val"}},"last":{"$lastN":{"n":2,"input":"$val"}}}}},{"$project":{"_id":1,"firstCount":{"$size":"$first"},"lastCount":{"$size":"$last"},"covered":{"$sortArray":{"input":{"$setUnion":["$first","$last"]},"sortBy":1}}}},{"$sort":{"_id":1}}]}');

-- The legacy accumulators satisfy the same order independent properties.
SET LOCAL documentdb.enable_first_last_n_with_expr TO off;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":5,"input":"$val"}},"last":{"$lastN":{"n":5,"input":"$val"}}}}},{"$project":{"_id":1,"partition":{"$sortArray":{"input":"$first","sortBy":1}},"sameSet":{"$eq":[{"$sortArray":{"input":"$first","sortBy":1}},{"$sortArray":{"input":"$last","sortBy":1}}]}}},{"$sort":{"_id":1}}]}');
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"window_groups","pipeline":[{"$setWindowFields":{"partitionBy":"$category","output":{"first":{"$firstN":{"n":2,"input":"$val"}},"last":{"$lastN":{"n":2,"input":"$val"}}}}},{"$project":{"_id":1,"firstCount":{"$size":"$first"},"lastCount":{"$size":"$last"},"covered":{"$sortArray":{"input":{"$setUnion":["$first","$last"]},"sortBy":1}}}},{"$sort":{"_id":1}}]}');
ROLLBACK;

-- ===== Large retained states cross the wire =====
-- 16 retained documents of 64 KiB each make a partial state of about a megabyte,
-- which is far above the single tuple sizes the other cases produce. A shard
-- holds roughly 3 documents per category, so reaching 16 also requires merging
-- several remote partials.
SELECT count(*) AS inserted FROM (
    SELECT documentdb_api.insert_one('fln_mn_db', 'large_state',
        json_build_object('_id', position,
                          'category', chr(65 + position % 2),
                          'payload', repeat('x', 64 * 1024))::text::bson)
    FROM generate_series(1, 48) position
) documents;

SELECT documentdb_api.shard_collection('fln_mn_db', 'large_state', '{ "_id": "hashed" }', false);

BEGIN;
SET LOCAL citus.max_adaptive_executor_pool_size TO 1;
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL citus.enable_binary_protocol TO off;
SELECT document FROM bson_aggregation_pipeline('fln_mn_db', '{"aggregate":"large_state","pipeline":[{"$group":{"_id":"$category","first":{"$firstN":{"n":16,"input":{"$strLenBytes":"$payload"}}},"last":{"$lastN":{"n":16,"input":{"$strLenBytes":"$payload"}}}}},{"$project":{"firstRetained":{"$size":"$first"},"lastRetained":{"$size":"$last"},"payloadBytes":{"$setUnion":["$first","$last"]}}},{"$sort":{"_id":1}}]}');
ROLLBACK;

-- Cleanup
SELECT documentdb_api.drop_collection('fln_mn_db', 'sharded_groups');
SELECT documentdb_api.drop_collection('fln_mn_db', 'window_groups');
SELECT documentdb_api.drop_collection('fln_mn_db', 'large_state');
DO $$
BEGIN
    PERFORM citus_set_node_property(nodename, nodeport, 'shouldhaveshards', shouldhaveshards)
    FROM first_last_n_node_properties;
END;
$$;
DROP TABLE first_last_n_node_properties;
RESET citus.propagate_set_commands;
RESET documentdb.enable_first_last_n_with_expr;
