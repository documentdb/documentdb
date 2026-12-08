-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET citus.next_shard_id TO 8500000;
SET documentdb.next_collection_id TO 8500;
SET documentdb.next_collection_index_id TO 8500;

SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.enableExtendedExplainPlans TO on;
SET enable_seqscan TO OFF;

-- ======================================================================
-- Create collation-aware indexes (en, strength 1) on every runtime collection.
-- One index per collection on the field most exercised by the core body.
-- create_indexes_non_concurrently auto-creates the collection so subsequent
-- inserts in the core body populate the index as they happen.
-- ======================================================================

-- Section 1 coll_strings, Section 2 coll_multi_collation: equality / range / $or on `a`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_strings",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_multi_collation",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 3 coll_order_tests0/1: sort by `b` under collation / numericOrdering.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_order_tests0",
     "indexes": [{ "key": {"b": 1}, "name": "idx_b_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_order_tests1",
     "indexes": [{ "key": {"b": 1}, "name": "idx_b_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 6 coll_agg_proj: $expr / equality on `a` under various locales.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_agg_proj",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 9 coll_lookup_src: $lookup join on `a.b`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_lookup_src",
     "indexes": [{ "key": {"a.b": 1}, "name": "idx_ab_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 9 coll_graph_target: $graphLookup connectToField `name`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_graph_target",
     "indexes": [{ "key": {"name": 1}, "name": "idx_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 11 coll_find_positional: equality on `a` for positional projection.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_find_positional",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 11 coll_in_empty: $in on `name`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_in_empty",
     "indexes": [{ "key": {"name": 1}, "name": "idx_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 13 coll_delete and coll_delete_sort: delete predicates on `a`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_delete",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_delete_sort",
     "indexes": [{ "key": {"a": 1}, "name": "idx_a_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 21 coll_ios: compound index with `_id` as the trailing key, so a
-- covered $count on the leading `country` field can use an index-only scan.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_ios",
     "indexes": [{ "key": {"country": 1, "_id": 1}, "name": "idx_country_id_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 21 coll_id_ios: collation-aware ordered index led by `_id`.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_id_ios",
     "indexes": [{ "key": {"_id": 1, "v": 1}, "name": "idx_id_v_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 20 coll_distinct: scalar, dotted, numeric-ordering, and multikey
-- collation-aware distinct paths.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_distinct",
     "indexes": [
       { "key": {"value": 1}, "name": "idx_value_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"nested.value": 1}, "name": "idx_nested_value_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"numeric": 1}, "name": "idx_numeric_en_s1",
         "collation": {"locale": "en", "strength": 1, "numericOrdering": true} },
       { "key": {"items.label": 1}, "name": "idx_items_label_en_s1",
         "collation": {"locale": "en", "strength": 1} }
     ] }', TRUE);

-- Section 22 coll_minmax_idx: collated index on the "grp" match field so the
-- $match in the aggregate is served by the index under the matching collation.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_minmax_idx",
     "indexes": [{ "key": {"grp": 1}, "name": "idx_grp_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 23 coll_code_collation: index over values whose types a collation must
-- not reach, so index terms and the runtime comparator are checked against each
-- other. Also covers building terms for code with scope.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_code_collation",
     "indexes": [{ "key": {"v": 1}, "name": "idx_v_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 26 coll_update_select: collated update predicates on `_id`, `group`,
-- `name`, and the positional-match array.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_update_select",
     "indexes": [
       { "key": {"_id": 1}, "name": "idx_update_id_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"group": 1}, "name": "idx_update_group_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"name": 1}, "name": "idx_update_name_en_s1",
         "collation": {"locale": "en", "strength": 1} },
       { "key": {"values": 1}, "name": "idx_update_values_en_s1",
         "collation": {"locale": "en", "strength": 1} }
     ] }', TRUE);

-- Section 27 coll_update_sort: matching predicate and sort keys.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_update_sort",
     "indexes": [{ "key": {"group": 1, "name": 1},
                   "name": "idx_update_group_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- Section 27 coll_update_validator: validator-aware update-many predicate.
SELECT documentdb_api_internal.create_indexes_non_concurrently('coll_q_db',
  '{ "createIndexes": "coll_update_validator",
     "indexes": [{ "key": {"name": 1}, "name": "idx_update_name_en_s1",
                   "collation": {"locale": "en", "strength": 1} }] }', TRUE);

-- ======================================================================
-- Source the core body so all queries run against indexed collections.
-- ======================================================================
\i sql/bson_collation_query_tests_core.sql
