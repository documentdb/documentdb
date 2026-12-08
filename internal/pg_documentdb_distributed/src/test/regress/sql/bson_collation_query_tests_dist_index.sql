-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET citus.next_shard_id TO 95100000;
SET documentdb.next_collection_id TO 95100;
SET documentdb.next_collection_index_id TO 95100;

SET documentdb_api.forceUseIndexIfAvailable TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.enableExtendedExplainPlans TO on;
SET enable_seqscan TO OFF;

-- ======================================================================
-- Create collation-aware indexes (en, strength 1) on every runtime collection
-- the core body queries. The core body subsequently inserts rows and
-- shards the collections; indexes propagate to all shards.
-- ======================================================================

-- coll_lookup_d: $lookup join key on `a.b`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_lookup_d",
     "indexes": [{ "key": {"a.b": 1}, "name": "idx_ab_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_graph_src_d: $graphLookup startWith on `pet`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_graph_src_d",
     "indexes": [{ "key": {"pet": 1}, "name": "idx_pet_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_graph_dst_d: $graphLookup connectToField `name`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_graph_dst_d",
     "indexes": [{ "key": {"name": 1}, "name": "idx_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_agg_d: equality / aggregation predicates on `a`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_agg_d",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- single_field_d: aggregation predicates on `a`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "single_field_d",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_delete_d: delete predicates on `a` (also the shard key).
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_delete_d",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_qm_d: bson_query_match predicates on `a`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_qm_d",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_id_d: equality / range predicates on a string `_id`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_id_d",
     "indexes": [{ "key": {"_id": 1}, "name": "idx_id_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_update_select_d: collated predicates on `name` and global `_id`
-- candidate selection followed by `rank` sorting.
SELECT pg_catalog.set_config(
  'documentdb.alternate_index_handler_name', 'extended_rum', false), extname
FROM pg_extension
WHERE extname = 'documentdb_extended_rum';

SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_update_select_d",
     "indexes": [
       { "key": {"name": 1}, "name": "idx_update_name_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"_id": 1, "rank": 1}, "name": "idx_update_id_rank_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"_id": 1, "bucket": 1, "rank": -1},
         "name": "idx_update_id_bucket_rank_en_s1",
         "collation": {"locale": "en", "strength": 1} }
     ] }', TRUE);

RESET documentdb.alternate_index_handler_name;

-- coll_update_worker_one_d: routed single-document predicate.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_update_worker_one_d",
     "indexes": [{ "key": {"shard": 1, "name": 1},
                   "name": "idx_update_shard_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_update_unsharded_d: unsharded update-many predicate.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_update_unsharded_d",
     "indexes": [{ "key": {"name": 1}, "name": "idx_update_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- coll_distinct_d: scalar, dotted, and multikey distinct paths.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_dist_db',
  '{ "createIndexes": "coll_distinct_d",
     "indexes": [
       { "key": {"a": 1}, "name": "idx_a_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"nested.a": 1}, "name": "idx_nested_a_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"arr": 1}, "name": "idx_arr_en_s1",
         "collation": {"locale": "en", "strength": 1} }
     ] }', TRUE);

\i sql/bson_collation_query_tests_dist_core.sql
