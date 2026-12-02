-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;

SET documentdb.next_collection_id TO 8300;
SET documentdb.next_collection_index_id TO 8300;

SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.defaultUseCompositeOpClass TO on;

-- ============================================================================
-- Basic collation index support matrix.
--
-- Validates which index types accept a collation specification. Collation is
-- only supported on ordered (composite) indexes, and only when
-- enableCollationWithNonUniqueOrderedIndexes is enabled. Unique, non-ordered,
-- hashed, 2d, text and 2dsphere indexes must all reject collation.
-- ============================================================================

-- ordered/composite index with collation should fail when
-- enableCollationWithNonUniqueOrderedIndexes is OFF
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO off;

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_guc_off_fail",
    "indexes": [{
      "key": { "a": 1 },
      "name": "a_coll_guc_off_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;

-- unique ordered index with collation should fail
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_unique_fail",
    "indexes": [{
      "key": { "a": 1, "b": 1 },
      "name": "a_b_unique_coll_idx",
      "unique": true,
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

-- non-ordered index with collation should fail
SET documentdb.defaultUseCompositeOpClass TO off;

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_non_ordered_fail",
    "indexes": [{
      "key": { "a": 1 },
      "name": "a_non_ordered_coll_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.defaultUseCompositeOpClass TO on;

-- hashed index with collation should fail
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_hashed_fail",
    "indexes": [{
      "key": { "a": "hashed" },
      "name": "a_hashed_coll_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- 2d index with collation should fail
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_2d_fail",
    "indexes": [{
      "key": { "loc": "2d" },
      "name": "loc_2d_coll_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- text index with collation should fail
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_text_fail",
    "indexes": [{
      "key": { "content": "text" },
      "name": "content_text_coll_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- 2dsphere index with collation should fail
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_2dsphere_fail",
    "indexes": [{
      "key": { "loc": "2dsphere" },
      "name": "loc_2dsphere_coll_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- ============================================================================
-- Null and empty command collation.
-- ============================================================================

SELECT documentdb_api.insert_one('collation_basic_db', 'coll_null_empty', '{ "_id": 1, "s": "A" }');
SELECT documentdb_api.insert_one('collation_basic_db', 'coll_null_empty', '{ "_id": 2, "s": "a" }');

-- Find treats an empty document as omission but still rejects null.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": {} }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": null }');

-- Aggregate and count treat null and empty documents as omission.
SELECT document FROM bson_aggregation_pipeline('collation_basic_db', '{ "aggregate": "coll_null_empty", "pipeline": [ { "$match": { "s": "a" } }, { "$sort": { "_id": 1 } } ], "cursor": {}, "collation": null }');
SELECT document FROM bson_aggregation_pipeline('collation_basic_db', '{ "aggregate": "coll_null_empty", "pipeline": [ { "$match": { "s": "a" } }, { "$sort": { "_id": 1 } } ], "cursor": {}, "collation": {} }');
SELECT documentdb_api.count_query('collation_basic_db', '{ "count": "coll_null_empty", "query": { "s": "a" }, "collation": null }');
SELECT documentdb_api.count_query('collation_basic_db', '{ "count": "coll_null_empty", "query": { "s": "a" }, "collation": {} }');

-- Delete treats null and empty documents as omission.
BEGIN;
SELECT documentdb_api.delete('collation_basic_db', '{ "delete": "coll_null_empty", "deletes": [ { "q": { "s": "a" }, "limit": 0, "collation": null } ] }');
ROLLBACK;

BEGIN;
SELECT documentdb_api.delete('collation_basic_db', '{ "delete": "coll_null_empty", "deletes": [ { "q": { "s": "a" }, "limit": 0, "collation": {} } ] }');
ROLLBACK;

-- Index creation rejects null and empty documents when index collation is enabled.
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently('collation_basic_db', '{ "createIndexes": "coll_null_empty", "indexes": [ { "key": { "s": 1 }, "name": "idx_enabled_null_collation", "collation": null } ] }', TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('collation_basic_db', '{ "createIndexes": "coll_null_empty", "indexes": [ { "key": { "other": 1 }, "name": "idx_enabled_empty_collation", "collation": {} } ] }', TRUE);

-- Update treats null and empty documents as omission for both write modes.
BEGIN;
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "multi": false, "collation": null } ] }');
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 2 } }, "multi": true, "collation": null } ] }');
SELECT document FROM documentdb_api.collection('collation_basic_db', 'coll_null_empty') ORDER BY object_id;
ROLLBACK;

BEGIN;
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "multi": false, "collation": {} } ] }');
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 2 } }, "multi": true, "collation": {} } ] }');
SELECT document FROM documentdb_api.collection('collation_basic_db', 'coll_null_empty') ORDER BY object_id;
ROLLBACK;

-- Nonempty collation still controls matching and retains its validation.
BEGIN;
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 3 } }, "multi": true, "collation": { "locale": "en", "strength": 1 } } ] }');
SELECT document FROM documentdb_api.collection('collation_basic_db', 'coll_null_empty') ORDER BY object_id;
ROLLBACK;

SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "collation": "en" } ] }');
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "collation": [] } ] }');
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "collation": { "strength": 1 } } ] }');

-- Omitted forms do not bypass the update collation feature gate.
SET documentdb_core.enableCollation TO off;
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "collation": null } ] }');
SELECT documentdb_api.update('collation_basic_db', '{ "update": "coll_null_empty", "updates": [ { "q": { "s": "a" }, "u": { "$set": { "selected": 1 } }, "collation": {} } ] }');
SET documentdb_core.enableCollation TO on;

-- Strength conversion preserves BSON numeric types without narrowing overflow.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": { "$numberLong": "1" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": { "$numberDouble": "1.9" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": { "$numberDecimal": "0.9" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": { "$numberDecimal": "2.5" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": { "$numberDecimal": "3.5" } } }');

-- Reject out-of-range and non-finite strengths.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": -1 } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": { "$numberLong": "-4294967297" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": 6 } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": { "$numberLong": "4294967297" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": { "$numberDouble": "NaN" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": { "$numberDouble": "Infinity" } } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": { "$numberDecimal": "1E6144" } } }');

-- Reject duplicates across every effective option, including equal values.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "locale": "fr" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": 1, "strength": 1 } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "caseLevel": false, "caseLevel": true } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "caseFirst": "off", "caseFirst": "upper" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "numericOrdering": false, "numericOrdering": true } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "backwards": false, "backwards": true } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "normalization": false, "normalization": true } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "alternate": "non-ignorable", "alternate": "shifted" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "maxVariable": "punct", "maxVariable": "space" } }');

-- Embedded nulls must not let C-string validation see only a valid prefix.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en\u0000ignored" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "caseFirst": "off\u0000ignored" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "alternate": "shifted\u0000ignored" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "maxVariable": "punct\u0000ignored" } }');

-- Type checks precede duplicate detection; repeated values are not interpreted.
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": 1, "strength": true } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "en", "strength": 1, "strength": 99 } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "filter": { "s": "a" }, "sort": { "_id": 1 }, "collation": { "strength": { "$numberLong": "1" }, "locale": "simple", "version": "ignored" } }');
SELECT document FROM bson_aggregation_find('collation_basic_db', '{ "find": "coll_null_empty", "collation": { "locale": "simple", "strength": 1, "strength": 1 } }');

SELECT documentdb_api.drop_collection('collation_basic_db', 'coll_null_empty');

-- ============================================================================
-- Collator cache identity and failed initialization.
-- ============================================================================

-- These tags collide under the old djb2 key. ICU ignores the foo keyword.
-- Primary strength matches case variants; tertiary strength does not.
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=primary;foo=aaaaaaaaaaaaaa"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=tertiary;foo=aoxqauyiyuysji"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=primary;foo=aaaaaaaaaaaaaa"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=tertiary;foo=aoxqauyiyuysji"}'::bson);

-- A common suffix preserves the collision and gives fresh keys for reverse order.
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=tertiary;foo=aoxqauyiyuysjia"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=primary;foo=aaaaaaaaaaaaaaa"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=tertiary;foo=aoxqauyiyuysjia"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=primary;foo=aaaaaaaaaaaaaaa"}'::bson);

-- Both attempts must fail, without leaving an unusable cached collator.
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=bogus"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en@colStrength=bogus"}'::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', '{"a": "cat", "collation": "en-u-ks-level1"}'::bson);

-- A 109-byte key is accepted, a 110-byte key is rejected, and retry still works.
SELECT bson_dollar_eq('{"a": "Cat"}', json_build_object(
  'a', 'cat',
  'collation', 'en@colStrength=primary;foo=' || repeat('a', 109 - length('en@colStrength=primary;foo='))
)::text::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', json_build_object(
  'a', 'cat',
  'collation', 'en@colStrength=primary;foo=' || repeat('a', 110 - length('en@colStrength=primary;foo='))
)::text::bson);
SELECT bson_dollar_eq('{"a": "Cat"}', json_build_object(
  'a', 'cat',
  'collation', 'en@colStrength=primary;foo=' || repeat('a', 109 - length('en@colStrength=primary;foo='))
)::text::bson);

-- Shifted collation ignores punctuation at primary strength; simple comparison does not.
SELECT bson_dollar_eq('{"a": ""}', '{"a": "-", "collation": "en-u-ks-level1-ka-shifted"}'::bson);
SELECT bson_dollar_eq('{"a": ""}', '{"a": "-"}'::bson);

-- BSON strings remain UTF-8 in a LATIN1 database. pg_cron permits extension
-- installation in contrib_regression as well as its configured database.
\set ON_ERROR_STOP on
SELECT current_database() AS original_database \gset
CREATE DATABASE contrib_regression TEMPLATE template0 ENCODING 'LATIN1' LOCALE_PROVIDER libc LOCALE 'C';
\connect contrib_regression
SET client_min_messages TO WARNING;
CREATE EXTENSION documentdb CASCADE;
SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;
SET documentdb_core.enableCollation TO on;

-- Primary strength ignores the accent; tertiary strength distinguishes it.
SELECT document FROM bson_aggregation_pipeline('collation_basic_db',
    '{ "aggregate": 1, "pipeline": [
        { "$documents": [{ "value": "e" }, { "value": "\u00e9" }] },
        { "$group": { "_id": null, "values": { "$addToSet": "$value" } } },
        { "$project": { "_id": 0, "count": { "$size": "$values" }, "equal": { "$eq": ["e", "\u00e9"] } } }
    ], "collation": { "locale": "en", "strength": 1 } }');
SELECT document FROM bson_aggregation_pipeline('collation_basic_db',
    '{ "aggregate": 1, "pipeline": [
        { "$documents": [{ "value": "e" }, { "value": "\u00e9" }] },
        { "$group": { "_id": null, "values": { "$addToSet": "$value" } } },
        { "$project": { "_id": 0, "count": { "$size": "$values" }, "equal": { "$eq": ["e", "\u00e9"] } } }
    ], "collation": { "locale": "en", "strength": 3 } }');

-- Roll back decoding in the same session after the UTF-8 converter has been used.
SET documentdb_core.use_bson_utf8_for_collation_sort_keys TO off;
SELECT document FROM bson_aggregation_pipeline('collation_basic_db',
    '{ "aggregate": 1, "pipeline": [
        { "$documents": [{ "value": "e" }, { "value": "\u00e9" }] },
        { "$group": { "_id": null, "values": { "$addToSet": "$value" } } },
        { "$project": { "_id": 0, "count": { "$size": "$values" }, "equal": { "$eq": ["e", "\u00e9"] } } }
    ], "collation": { "locale": "en", "strength": 1 } }');
RESET documentdb_core.use_bson_utf8_for_collation_sort_keys;

\connect :original_database
DROP DATABASE contrib_regression;

RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb_core.enableCollation;
