-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;

-- This test needs two ID blocks (30100-30299), including the unique-key matrices.
SET documentdb.next_collection_id TO 30100;
SET documentdb.next_collection_index_id TO 30100;

SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.enableCompositeUniqueHash TO on;
SET documentdb.enable_composite_unique_optional_key TO on;

-- NOTE: The optional-key reloption is emitted as
-- "cmp='true', optsk='<collId>'" and is consumed during extraction: when a
-- row's shard_key_value matches the stored optionalCollectionId, the
-- shard-exclusion terms are eliminated, so a unique index stores only the path
-- terms (10 entries, shard_entries=0). After sharding, rows whose
-- shard_key_value no longer matches the collectionId regenerate the
-- shard-exclusion terms (Section 7).

-- ===== Section 1: Index layout with optkey =====
-- With optkey, the shard exclusion column produces 0 entries,
-- so the index only has entries from the composite path column.
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "optkeyColl", "indexes": [ { "key": { "a": 1 }, "name": "a_1", "unique": true } ]}', TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "optkeyColl", "indexes": [ { "key": { "b": 1, "c": 1 }, "name": "b_c_1", "unique": true } ]}', TRUE);

-- Collection ID layout:
--   30100: db metadata
--   30101: optkeyColl -> pk 30101, rum idx a_1 = 30102, rum idx b_c_1 = 30103
-- With optkey consumed during extraction, the unique index stores only the
-- path terms (cmp='true', optsk='30101' on the shard opclass).
\d documentdb_data.documents_30101

SELECT COUNT(documentdb_api.insert_one('optkeydb', 'optkeyColl',
    bson_build_document('_id'::text, i, 'a'::text, i, 'b'::text, i, 'c'::text, i)))
FROM generate_series(1, 10) i;

VACUUM (FREEZE ON, INDEX_CLEANUP ON) documentdb_data.documents_30101;

-- Meta page: with optkey consumed, entries are 10 (path terms only, the shard
-- exclusion terms are eliminated when shard_key_value matches optsk).
-- Single-key index {a:1}: 10 entries
SELECT documentdb_api_internal.documentdb_rum_get_meta_page_info(
    public.get_raw_page('documentdb_data.documents_rum_index_30102', 0));
-- Compound-key index {b:1, c:1}: 10 entries
SELECT documentdb_api_internal.documentdb_rum_get_meta_page_info(
    public.get_raw_page('documentdb_data.documents_rum_index_30103', 0));

-- Entry layout: should only have attrNumber=1 path entries, no attrNumber=2 shard terms
SELECT i, (entry->>'offset')::int8, (entry->>'attrNumber')::int8, (entry->>'firstEntry')
FROM generate_series(1, 1) i JOIN LATERAL (
    SELECT entry FROM documentdb_api_internal.documentdb_rum_page_get_entries(
        public.get_raw_page('documentdb_data.documents_rum_index_30102', i),
        'documentdb_data.documents_rum_index_30102'::regclass) entry) q ON TRUE
ORDER BY i, (entry->>'offset')::int8;

SELECT i, (entry->>'offset')::int8, (entry->>'attrNumber')::int8, (entry->>'firstEntry')
FROM generate_series(1, 1) i JOIN LATERAL (
    SELECT entry FROM documentdb_api_internal.documentdb_rum_page_get_entries(
        public.get_raw_page('documentdb_data.documents_rum_index_30103', i),
        'documentdb_data.documents_rum_index_30103'::regclass) entry) q ON TRUE
ORDER BY i, (entry->>'offset')::int8;

-- Validate: exactly 10 path entries (attrNumber=1) and 0 shard entries
-- (attrNumber=2). optkey eliminates the shard-exclusion terms, so this prints
-- PASS.
SELECT
    (SELECT count(*) FROM documentdb_api_internal.documentdb_rum_page_get_entries(
        public.get_raw_page('documentdb_data.documents_rum_index_30102', 1),
        'documentdb_data.documents_rum_index_30102'::regclass) e
     WHERE (e->>'attrNumber')::int = 1) AS path_entries,
    (SELECT count(*) FROM documentdb_api_internal.documentdb_rum_page_get_entries(
        public.get_raw_page('documentdb_data.documents_rum_index_30102', 1),
        'documentdb_data.documents_rum_index_30102'::regclass) e
     WHERE (e->>'attrNumber')::int = 2) AS shard_entries,
    CASE
        WHEN (SELECT count(*) FROM documentdb_api_internal.documentdb_rum_page_get_entries(
                public.get_raw_page('documentdb_data.documents_rum_index_30102', 1),
                'documentdb_data.documents_rum_index_30102'::regclass) e
              WHERE (e->>'attrNumber')::int = 2) = 0
        THEN 'PASS: shard exclusion entries eliminated by optkey'
        ELSE 'FAIL: shard exclusion entries still present with optkey'
    END AS optkey_layout_check;

-- ===== Section 2: Unique constraint enforcement =====
-- Even with optkey (no shard exclusion entries), unique violations must be caught.

-- 2a: Duplicate on single-key index {a:1}
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 100, "a": 1, "b": 100, "c": 100 }');

-- 2b: Duplicate on compound-key index {b:1, c:1}
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 101, "a": 101, "b": 1, "c": 1 }');

-- 2c: Same "a" but different "b","c" should succeed
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 102, "a": 102, "b": 1, "c": 999 }');

-- 2d: Same "b" but different "c" should succeed (compound key)
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 103, "a": 103, "b": 1, "c": 998 }');

-- Verify row count after the above (2 inserts should succeed, 2 should fail)
SELECT count(*) as total_rows FROM documentdb_data.documents_30101;

-- ===== Section 3: Unique constraint with arrays =====
-- Array values generate multiple index terms; uniqueness must be checked per element.

-- Insert doc with array in unique field "a"
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 200, "a": [20, 21, 22], "b": 200, "c": 200 }');

-- This should fail: "a":20 already exists (from the array above)
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 201, "a": 20, "b": 201, "c": 201 }');

-- This should succeed: "a":23 is not in the array
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 202, "a": 23, "b": 202, "c": 202 }');

-- ===== Section 4: Unique constraint with missing/null fields =====
-- Missing fields are indexed as null. In this system, null values are treated
-- as equal for unique constraint purposes, so only one doc with a missing
-- unique field is allowed per index.

-- Insert doc without field "a" (indexed as null)
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 300, "b": 300, "c": 300 }');

-- Another doc without field "a" should fail (null = null for uniqueness)
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 301, "b": 301, "c": 301 }');

-- Explicit null should also fail (same unique value as missing field)
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 302, "a": null, "b": 302, "c": 302 }');

-- ===== Section 5: Update that causes unique violation =====
-- Updating a doc to conflict with an existing unique value should fail.
SELECT documentdb_api.update('optkeydb',
    '{ "update": "optkeyColl", "updates": [{ "q": { "_id": 102 }, "u": { "$set": { "a": 1 } } }] }');

-- Verify the update was rejected (a:102 should still be the value)
SELECT document FROM documentdb_api.collection('optkeydb', 'optkeyColl')
WHERE document @@ '{ "_id": 102 }';

-- ===== Section 6: Delete and re-insert =====
-- After deleting a doc, its unique value should be available again.
SELECT documentdb_api.delete('optkeydb',
    '{ "delete": "optkeyColl", "deletes": [{ "q": { "_id": 1 }, "limit": 1 }] }');

-- Now a:1 should be available
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 400, "a": 1, "b": 400, "c": 400 }');

-- Verify final count
SELECT count(*) as final_rows FROM documentdb_data.documents_30101;

-- ===== Section 7: After sharding, shard exclusion terms for cross-shard uniqueness =====
-- When a collection is sharded, documents can have different shard_key_values.
-- The optkey optimization skips shard terms when shard_key_value matches the
-- stored collectionId. After sharding, if shard_key_value changes for some docs,
-- the index will generate shard terms for those docs.
-- In the OSS non-distributed test, shard_collection doesn't change shard_key_value
-- so the optimization still applies and shard terms remain 0.
-- TODO: In a distributed environment, verify that docs with different
-- shard_key_values produce shard exclusion terms.

SELECT documentdb_api.shard_collection('optkeydb', 'optkeyColl', '{ "b": "hashed" }', false);

-- Show index definitions after sharding
\d documentdb_data.documents_30101

-- Insert more docs after sharding to populate multiple pages
SELECT COUNT(documentdb_api.insert_one('optkeydb', 'optkeyColl',
    bson_build_document('_id'::text, i, 'a'::text, i, 'b'::text, i, 'c'::text, i)))
FROM generate_series(500, 600) i;

VACUUM (FREEZE ON, INDEX_CLEANUP ON) documentdb_data.documents_30101;

-- Show meta page info for the EXCLUDE index after sharding
WITH idx AS (
    SELECT 'documentdb_data.' || indexname AS indexname_full
    FROM pg_indexes
    WHERE schemaname = 'documentdb_data' AND tablename = 'documents_30101'
    AND indexname LIKE '%rum%'
    AND indexdef LIKE '%generate_unique_shard%'
    ORDER BY indexname LIMIT 1
)
SELECT documentdb_api_internal.documentdb_rum_get_meta_page_info(
    public.get_raw_page(idx.indexname_full, 0))
FROM idx;

-- After sharding, the indexes are recreated. Find the current rum index for {a:1}.
-- Check ALL leaf entry pages for shard exclusion terms.
WITH idx AS (
    SELECT 'documentdb_data.' || indexname AS indexname_full
    FROM pg_indexes
    WHERE schemaname = 'documentdb_data' AND tablename = 'documents_30101'
    AND indexname LIKE '%rum%'
    AND indexdef LIKE '%generate_unique_shard%'
    ORDER BY indexname LIMIT 1
),
meta AS (
    SELECT (documentdb_api_internal.documentdb_rum_get_meta_page_info(
        public.get_raw_page(idx.indexname_full, 0))->>'totalPages')::int AS total_pages,
        idx.indexname_full
    FROM idx
),
all_entries AS (
    SELECT (e->>'attrNumber')::int AS attr_num
    FROM meta, generate_series(1, meta.total_pages - 1) page_num
    CROSS JOIN LATERAL documentdb_api_internal.documentdb_rum_page_get_entries(
        public.get_raw_page(meta.indexname_full, page_num),
        meta.indexname_full::regclass) e
)
SELECT
    count(*) FILTER (WHERE attr_num = 1) AS path_entries,
    count(*) FILTER (WHERE attr_num = 2) AS shard_entries,
    CASE
        WHEN count(*) FILTER (WHERE attr_num = 2) > 0
        THEN 'PASS: shard exclusion terms generated after sharding'
        ELSE 'FAIL (expected in OSS): shard terms still skipped - shard_key_value unchanged in non-distributed mode'
    END AS sharded_optkey_check
FROM all_entries;

-- ===== Section 8: Unique constraint is per-shard-key after sharding =====
-- After sharding, uniqueness is enforced per shard_key_value. Documents with
-- different shard keys can have the same unique field values.

-- Insert doc with a:1 and different shard key "b" — should succeed since
-- uniqueness is per-shard-key (the original a:1 doc was deleted in Section 6
-- and re-inserted with b:400, so a:1 exists with b:400).
-- This doc has b:9999 which hashes to a different shard key.
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 600, "a": 1, "b": 9999, "c": 1 }');

-- Same a:1 with same b:400 (same shard key) should fail
SELECT documentdb_api.insert_one('optkeydb', 'optkeyColl',
    '{ "_id": 601, "a": 1, "b": 400, "c": 1 }');

-- Verify both shard-key-scoped uniqueness outcomes
SELECT count(*) as final_rows FROM documentdb_data.documents_30101;

-- ===== Section 9: String value uniqueness =====
-- Uniqueness on a string field. Without collation, comparison is exact and
-- case-sensitive.
SELECT documentdb_api.create_collection('optkeydb', 'str_uniq');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "str_uniq", "indexes": [ { "key": { "s": 1 }, "name": "s_1", "unique": true } ]}', TRUE);

SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 1, "s": "apple" }');
-- Exact duplicate: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 2, "s": "apple" }');
-- Case difference is distinct without collation: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 3, "s": "APPLE" }');
-- Leading/trailing whitespace makes a distinct value: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 4, "s": " apple" }');
-- Distinct value: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 5, "s": "banana" }');
-- Empty string is a real value, distinct from a missing field: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 6, "s": "" }');
-- Missing field indexes as null: succeeds (first null).
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 7 }');
-- Second missing field conflicts with the null above: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'str_uniq', '{ "_id": 8 }');
SELECT count(*) as str_rows FROM documentdb_api.collection('optkeydb', 'str_uniq');

-- ===== Section 10: Numeric cross-type uniqueness =====
-- Numeric values compare equal across int32/int64/double/decimal128, so the
-- same magnitude in different numeric types is a duplicate.
SELECT documentdb_api.create_collection('optkeydb', 'num_uniq');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "num_uniq", "indexes": [ { "key": { "n": 1 }, "name": "n_1", "unique": true } ]}', TRUE);

-- Seed int32 1.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 1, "n": { "$numberInt": "1" } }');
-- int64 1 equals int32 1: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 2, "n": { "$numberLong": "1" } }');
-- double 1.0 equals 1: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 3, "n": { "$numberDouble": "1.0" } }');
-- decimal128 1 equals 1: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 4, "n": { "$numberDecimal": "1" } }');
-- Distinct integer 2: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 5, "n": { "$numberInt": "2" } }');
-- double 2.5: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 6, "n": { "$numberDouble": "2.5" } }');
-- decimal 2.5 equals the double 2.5: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'num_uniq', '{ "_id": 7, "n": { "$numberDecimal": "2.5" } }');
SELECT count(*) as num_rows FROM documentdb_api.collection('optkeydb', 'num_uniq');

-- ===== Section 11: Embedded-document value uniqueness =====
-- Embedded documents are compared as whole values, field order included.
SELECT documentdb_api.create_collection('optkeydb', 'doc_uniq');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "doc_uniq", "indexes": [ { "key": { "d": 1 }, "name": "d_1", "unique": true } ]}', TRUE);

SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 1, "d": { "x": 1, "y": 2 } }');
-- Identical document: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 2, "d": { "x": 1, "y": 2 } }');
-- Different field order is a distinct document: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 3, "d": { "y": 2, "x": 1 } }');
-- Different value: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 4, "d": { "x": 1, "y": 3 } }');
-- Nested document, seeded once.
SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 5, "d": { "x": { "z": 9 } } }');
-- Identical nested document: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'doc_uniq', '{ "_id": 6, "d": { "x": { "z": 9 } } }');
SELECT count(*) as doc_rows FROM documentdb_api.collection('optkeydb', 'doc_uniq');

-- ===== Section 12: Array value uniqueness (multi-term) =====
-- An array indexes one term per element; uniqueness is enforced per element.
SELECT documentdb_api.create_collection('optkeydb', 'arr_uniq');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "arr_uniq", "indexes": [ { "key": { "a": 1 }, "name": "a_1", "unique": true } ]}', TRUE);

SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 1, "a": [ 1, 2, 3 ] }');
-- Scalar 2 collides with element 2 of the array: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 2, "a": 2 }');
-- Array sharing element 3: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 3, "a": [ 3, 4 ] }');
-- Fully disjoint array: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 4, "a": [ 4, 5 ] }');
-- Wait: element 4 above now exists (from _id 4). A new array reusing 4: rejected.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 5, "a": [ 4, 6 ] }');
-- String elements are distinct from numeric elements: succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 6, "a": [ "1", "2" ] }');
-- Reusing string element "1": rejected.
SELECT documentdb_api.insert_one('optkeydb', 'arr_uniq', '{ "_id": 7, "a": "1" }');
SELECT count(*) as arr_rows FROM documentdb_api.collection('optkeydb', 'arr_uniq');

-- ===== Section 13: Truncation with differences beyond the truncation limit =====
-- With a small index-term truncation limit, values that share a long common
-- prefix produce identical (truncated) index terms and therefore collide on the
-- hash. The runtime recheck ("Executing unique index runtime recheck") then
-- compares the full stored values, so values differing only beyond the limit are
-- correctly treated as distinct, while truly identical values conflict.
SET documentdb.indexTermLimitOverride TO 50;
SELECT documentdb_api.create_collection('optkeydb', 'trunc_uniq');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "trunc_uniq", "indexes": [ { "key": { "t": 1 }, "name": "t_1", "unique": true } ]}', TRUE);

SET client_min_messages TO DEBUG1;
-- Seed a 200-char string (well beyond the 50-byte truncation limit).
SELECT documentdb_api.insert_one('optkeydb', 'trunc_uniq',
    bson_build_document('_id'::text, 1, 't'::text, repeat('a', 200) || 'AAAA_SUFFIX_X'));
-- Same 200-char prefix, differing only in the final suffix (beyond the limit):
-- terms collide, recheck fires, full values differ -> succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'trunc_uniq',
    bson_build_document('_id'::text, 2, 't'::text, repeat('a', 200) || 'AAAA_SUFFIX_Y'));
-- Exact duplicate of _id 1: terms collide, recheck fires, full values equal ->
-- rejected.
SELECT documentdb_api.insert_one('optkeydb', 'trunc_uniq',
    bson_build_document('_id'::text, 3, 't'::text, repeat('a', 200) || 'AAAA_SUFFIX_X'));
RESET client_min_messages;
SELECT count(*) as trunc_rows FROM documentdb_api.collection('optkeydb', 'trunc_uniq');
RESET documentdb.indexTermLimitOverride;

-- ===== Section 14: Nested array-of-arrays, deep difference beyond the limit =====
-- The unique field holds a single embedded-document value wrapping an
-- array-of-arrays, so the whole structure is one index term (not element-wise).
-- The only difference is deep inside: index 5 of the 3rd inner array. The
-- leading elements are padded so that byte offset pushes that difference beyond
-- the small truncation limit, forcing a hash collision and a runtime recheck
-- that must compare the full stored values.
SET documentdb.indexTermLimitOverride TO 50;
SELECT documentdb_api.create_collection('optkeydb', 'nested_arr_trunc');
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "nested_arr_trunc", "indexes": [ { "key": { "t": 1 }, "name": "t_1", "unique": true } ]}', TRUE);

SET client_min_messages TO DEBUG1;
-- Seed: 3rd inner array has "DEEP_A" at index 5.
SELECT documentdb_api.insert_one('optkeydb', 'nested_arr_trunc',
    '{ "_id": 1, "t": { "arr": [ ["aa_pad_00","aa_pad_01"], ["bb_pad_00","bb_pad_01"], ["cc_pad_00","cc_pad_01","cc_pad_02","cc_pad_03","cc_pad_04","DEEP_A","cc_tail_06"] ] } }');
-- Same structure, differing only at index 5 of the 3rd inner array ("DEEP_B"),
-- which is beyond the truncation limit: terms collide, recheck fires, full
-- values differ -> succeeds.
SELECT documentdb_api.insert_one('optkeydb', 'nested_arr_trunc',
    '{ "_id": 2, "t": { "arr": [ ["aa_pad_00","aa_pad_01"], ["bb_pad_00","bb_pad_01"], ["cc_pad_00","cc_pad_01","cc_pad_02","cc_pad_03","cc_pad_04","DEEP_B","cc_tail_06"] ] } }');
-- Exact duplicate of _id 1: terms collide, recheck fires, full values equal ->
-- rejected.
SELECT documentdb_api.insert_one('optkeydb', 'nested_arr_trunc',
    '{ "_id": 3, "t": { "arr": [ ["aa_pad_00","aa_pad_01"], ["bb_pad_00","bb_pad_01"], ["cc_pad_00","cc_pad_01","cc_pad_02","cc_pad_03","cc_pad_04","DEEP_A","cc_tail_06"] ] } }');
RESET client_min_messages;
SELECT count(*) as nested_arr_rows FROM documentdb_api.collection('optkeydb', 'nested_arr_trunc');
RESET documentdb.indexTermLimitOverride;

-- ===== Section 15: Sparse compound unique indexes =====
-- A sparse compound unique index skips documents missing every indexed path.
-- Documents with at least one indexed path are indexed, and the missing paths
-- compare as null.
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "sparse_compound", "indexes": [ { "key": { "x": 1, "y": 1 }, "name": "x_y_sparse", "unique": true, "sparse": true } ]}', TRUE);

-- The layout uses the optional key and the sparse unique projection.
SELECT pg_get_indexdef(i.indexrelid) ~ 'optsk=' AS has_optsk,
       pg_get_indexdef(i.indexrelid) ~ 'true, true\)' AS is_sparse_composite
FROM pg_index i
WHERE i.indrelid = (SELECT ('documentdb_data.documents_' || collection_id)::regclass
                    FROM documentdb_api_catalog.collections
                    WHERE database_name = 'optkeydb' AND collection_name = 'sparse_compound')
  AND i.indexrelid::regclass::text LIKE '%rum_index%';

-- 15a: documents missing every indexed path are not indexed: both succeed.
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 2, "z": 1 }');

-- 15b: one path present: a duplicate of the present path with the other path
-- missing fails, for either path.
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 3, "x": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 4, "x": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 4, "y": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 5, "y": 1 }');

-- The documented semantics index the missing path as null, so an explicit
-- null for it is the same key: duplicate key error, in either insert order
-- (see the parity check in 15i).
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 5, "x": 1, "y": null }');

-- 15c: explicit null on every path is indexed. A later document with the same
-- null and the other path missing is the same key and fails.
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 6, "x": null, "y": null }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 7, "x": null }');

-- 15d: both paths present: compound key must match exactly to conflict.
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 8, "x": 1, "y": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 9, "x": 1, "y": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 9, "x": 1.0, "y": { "$numberLong": "1" } }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 9, "x": 1, "y": 2 }');

-- 15e: arrays: any shared element on the array path conflicts for the same
-- value of the other path.
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 10, "x": [ 20, 21 ], "y": 5 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 11, "x": 21, "y": 5 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 11, "x": 21, "y": 6 }');

-- 15f: updates. Adding an indexed path to a skipped document makes it indexed
-- and enforced; removing every indexed path frees the key.
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 1 }, "u": { "$set": { "x": 1, "y": 1 } } }] }');
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 1 }, "u": { "$set": { "x": 1, "y": 3 } } }] }');
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 8 }, "u": { "$unset": { "x": 1, "y": 1 } } }] }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_compound', '{ "_id": 12, "x": 1, "y": 1 }');
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 12 }, "u": { "$unset": { "y": 1 } } }] }');

-- 15g: upsert into an existing key fails, into a skipped (no paths) key succeeds.
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 13 }, "u": { "$set": { "x": 21, "y": 6 } }, "upsert": true }] }');
SELECT documentdb_api.update('optkeydb',
    '{ "update": "sparse_compound", "updates": [{ "q": { "_id": 13 }, "u": { "$set": { "z": 13 } }, "upsert": true }] }');

SELECT document FROM documentdb_api.collection('optkeydb', 'sparse_compound') ORDER BY object_id;

-- 15h: dotted paths. A missing parent and a parent missing the leaf are both
-- skipped, while a present leaf is enforced.
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "sparse_dotted", "indexes": [ { "key": { "p.q": 1, "r": -1 }, "name": "pq_r_sparse", "unique": true, "sparse": true } ]}', TRUE);
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 1, "p": { "s": 1 } }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 2, "p": { "s": 1 } }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 3, "p": [ { "s": 1 } ] }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 4, "p": { "q": "v" } }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 5, "p": [ { "q": "v" } ] }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 5, "p": { "q": "v" }, "r": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'sparse_dotted', '{ "_id": 6, "p": { "q": "v" }, "r": 1 }');
SELECT count(*) AS sparse_dotted_rows FROM documentdb_api.collection('optkeydb', 'sparse_dotted');

-- 15i: parity with the optional key disabled. The same insert sequence runs
-- with and without the optional key. Documents missing every indexed path
-- never conflict in either layout (ords 1 and 2).
-- Explicit null and a missing path are the same key under the documented
-- semantics, so ords 4, 8, 16, 18 and 20 are duplicate key errors. With the
-- optional key every candidate reaches the runtime recheck
-- (bson_unique_shard_path_equal), which treats a path missing from one side
-- as null in either insert order.
-- CALLOUT: without the optional key these succeed, which is incorrect. A
-- sparse compound index still indexes a document that has at least one of the
-- indexed paths, and a missing path in such a document is the key null (e.g.
-- { x: 1 } and { x: 1, y: null } are both the key (1, null) and conflict in
-- either insert order). A sparse unique shard document omits missing paths and
-- the composite hash covers only the present paths, so a null and a missing
-- path hash differently and never reach the recheck. Fixing this changes the
-- stored hash terms, so it needs a versioned index option rather than an in
-- place change.
SET documentdb.enable_composite_unique_optional_key TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "sparse_compound_nooptkey", "indexes": [ { "key": { "x": 1, "y": 1 }, "name": "x_y_sparse", "unique": true, "sparse": true } ]}', TRUE);
SET documentdb.enable_composite_unique_optional_key TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "sparse_compound_parity", "indexes": [ { "key": { "x": 1, "y": 1 }, "name": "x_y_sparse", "unique": true, "sparse": true } ]}', TRUE);

SELECT c.collection_name, pg_get_indexdef(i.indexrelid) ~ 'optsk=' AS has_optsk
FROM documentdb_api_catalog.collections c
JOIN pg_index i ON i.indrelid = ('documentdb_data.documents_' || c.collection_id)::regclass
WHERE c.database_name = 'optkeydb'
  AND c.collection_name IN ('sparse_compound_nooptkey', 'sparse_compound_parity')
  AND i.indexrelid::regclass::text LIKE '%rum_index%'
ORDER BY 1;

WITH docs(ord, doc) AS (VALUES
    (1, '{ "_id": 1 }'), (2, '{ "_id": 2 }'), (3, '{ "_id": 3, "x": 1 }'),
    (4, '{ "_id": 4, "x": 1, "y": null }'), (5, '{ "_id": 5, "y": 1 }'),
    (6, '{ "_id": 6, "y": 1 }'), (7, '{ "_id": 7, "x": null, "y": null }'),
    (8, '{ "_id": 8, "x": null }'), (9, '{ "_id": 9, "x": [ 1, 2 ], "y": 1 }'),
    (10, '{ "_id": 10, "x": 2, "y": 1 }'), (11, '{ "_id": 11, "x": 2, "y": [ 1, 7 ] }'),
    (12, '{ "_id": 12, "x": { "$numberDecimal": "2" }, "y": 7 }'),
    (13, '{ "_id": 13, "x": "s", "y": "s" }'), (14, '{ "_id": 14, "x": "s", "y": "t" }'),
    (15, '{ "_id": 15, "x": 3, "y": null }'), (16, '{ "_id": 16, "x": 3 }'),
    (17, '{ "_id": 17, "y": 9 }'), (18, '{ "_id": 18, "x": null, "y": 9 }'),
    (19, '{ "_id": 19, "x": null, "y": 8 }'), (20, '{ "_id": 20, "y": 8 }'),
    (21, '{ "_id": 21, "x": 5, "y": null }'), (22, '{ "_id": 22, "x": 5, "y": null }')),
results AS (
    SELECT ord,
           documentdb_api.insert_one('optkeydb', 'sparse_compound_parity', doc::bson) AS with_optkey,
           documentdb_api.insert_one('optkeydb', 'sparse_compound_nooptkey', doc::bson) AS without_optkey
    FROM docs)
SELECT ord,
       with_optkey @? '{ "writeErrors": 1 }' AS optkey_dup,
       without_optkey @? '{ "writeErrors": 1 }' AS nooptkey_dup
FROM results ORDER BY ord;

SELECT document FROM documentdb_api.collection('optkeydb', 'sparse_compound_parity') ORDER BY object_id;
SELECT document FROM documentdb_api.collection('optkeydb', 'sparse_compound_nooptkey') ORDER BY object_id;

-- Section 16: a dotted path missing from some elements under an array
-- ancestor. A sparse index indexes only the present values of such a document,
-- so { a: [ { b: 2 }, { d: 1 } ] } has the key 2 only and does not conflict with
-- a literal null or with another array missing the path in some elements. A
-- non sparse index also indexes null for the elements missing the path, so
-- those are duplicates. The optional key must agree with the layout without it.
SET documentdb.enable_composite_unique_optional_key TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "partial_array_sparse_optkey", "indexes": [ { "key": { "a.b": 1 }, "name": "ab_sparse", "unique": true, "sparse": true } ]}', TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "partial_array_optkey", "indexes": [ { "key": { "a.b": 1 }, "name": "ab", "unique": true } ]}', TRUE);
SET documentdb.enable_composite_unique_optional_key TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "partial_array_sparse_nooptkey", "indexes": [ { "key": { "a.b": 1 }, "name": "ab_sparse", "unique": true, "sparse": true } ]}', TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "partial_array_nooptkey", "indexes": [ { "key": { "a.b": 1 }, "name": "ab", "unique": true } ]}', TRUE);
SET documentdb.enable_composite_unique_optional_key TO on;

-- Expected (sparse / non sparse): 1 ok / ok, 2 ok / dup, 3 ok / dup,
-- 4 dup / dup, 5 ok / ok, 6 ok / dup (a missing path is null and row 1
-- already holds null).
WITH docs(ord, doc) AS (VALUES
    (1, '{ "_id": 1, "a": [ { "b": 2 }, { "d": 1 } ] }'),
    (2, '{ "_id": 2, "a": { "b": null } }'),
    (3, '{ "_id": 3, "a": [ { "b": 3 }, { "d": 1 } ] }'),
    (4, '{ "_id": 4, "a": [ { "b": 2 } ] }'),
    (5, '{ "_id": 5, "a": [ { "b": 4 } ] }'),
    (6, '{ "_id": 6 }')),
results AS (
    SELECT ord,
           documentdb_api.insert_one('optkeydb', 'partial_array_sparse_optkey', doc::bson) AS sparse_optkey,
           documentdb_api.insert_one('optkeydb', 'partial_array_sparse_nooptkey', doc::bson) AS sparse_nooptkey,
           documentdb_api.insert_one('optkeydb', 'partial_array_optkey', doc::bson) AS optkey,
           documentdb_api.insert_one('optkeydb', 'partial_array_nooptkey', doc::bson) AS nooptkey
    FROM docs)
SELECT ord,
       sparse_optkey @? '{ "writeErrors": 1 }' AS sparse_optkey_dup,
       sparse_nooptkey @? '{ "writeErrors": 1 }' AS sparse_nooptkey_dup,
       optkey @? '{ "writeErrors": 1 }' AS optkey_dup,
       nooptkey @? '{ "writeErrors": 1 }' AS nooptkey_dup
FROM results ORDER BY ord;

-- Section 17: enable_unique_null_missing_equivalence off restores the previous
-- one way recheck: every path of the new document must match a term of the
-- existing document, and paths present only on the existing document are
-- ignored. A new null then no longer matches an existing missing path, while a
-- new missing path still matches an existing null.
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
  '{ "createIndexes": "null_missing_flag", "indexes": [ { "key": { "x": 1, "y": 1 }, "name": "x_y_sparse", "unique": true, "sparse": true } ]}', TRUE);

-- 17a: flag on: missing then null, and null then missing, are duplicates.
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 1, "x": 1 }');
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 2, "x": 1, "y": null }');
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 3, "x": 2, "y": null }');
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 4, "x": 2 }');

-- 17b: flag off: null after missing succeeds, missing after null is a duplicate.
SET documentdb.enable_unique_null_missing_equivalence TO off;
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 2, "x": 1, "y": null }');
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 4, "x": 2 }');

-- 17c: flag off: exact duplicates are still rejected.
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 5, "x": 1, "y": null }');
SELECT documentdb_api.insert_one('optkeydb', 'null_missing_flag', '{ "_id": 6, "x": 2 }');
RESET documentdb.enable_unique_null_missing_equivalence;

-- Section 18: null/missing conflict probes must start at the correct bound
-- for either direction, including nullable leading and trailing compound keys.
CREATE TEMP TABLE null_missing_order_results (
    optional_key boolean, comparable_terms boolean, key_position text, direction integer,
    missing_then_null_duplicate boolean, null_then_missing_duplicate boolean
);

DO $$
DECLARE
    optional_key boolean;
    comparable_terms boolean;
    key_position text;
    direction integer;
    collection_name text;
    key_spec text;
    missing_then_null_duplicate boolean;
    null_then_missing_duplicate boolean;
BEGIN
    FOREACH optional_key IN ARRAY ARRAY[false, true] LOOP
        PERFORM set_config('documentdb.enable_composite_unique_optional_key', optional_key::text, true);
        FOREACH comparable_terms IN ARRAY ARRAY[false, true] LOOP
            PERFORM set_config('documentdb.enableComparableTerms', comparable_terms::text, true);
            FOREACH key_position IN ARRAY ARRAY['single', 'leading', 'trailing'] LOOP
                FOREACH direction IN ARRAY ARRAY[1, -1] LOOP
                    collection_name := format('null_order_%s_%s_%s_%s', optional_key, comparable_terms, key_position, direction);
                    key_spec := CASE key_position
                        WHEN 'single' THEN format('{"a":%s}', direction)
                        WHEN 'leading' THEN format('{"a":%s,"b":1}', direction)
                        ELSE format('{"b":1,"a":%s}', direction)
                    END;
                    PERFORM documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
                        format('{"createIndexes":"%s","indexes":[{"key":%s,"name":"null_order","unique":true}]}',
                            collection_name, key_spec)::bson, true);
                    PERFORM documentdb_api.insert_one('optkeydb', collection_name, '{"_id":1,"b":1}');
                    missing_then_null_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                        '{"_id":2,"a":null,"b":1}') @? '{"writeErrors":1}';
                    PERFORM documentdb_api.delete('optkeydb',
                        format('{"delete":"%s","deletes":[{"q":{},"limit":0}]}', collection_name)::bson);
                    PERFORM documentdb_api.insert_one('optkeydb', collection_name, '{"_id":1,"a":null,"b":1}');
                    null_then_missing_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                        '{"_id":2,"b":1}') @? '{"writeErrors":1}';
                    INSERT INTO null_missing_order_results VALUES (
                        optional_key, comparable_terms, key_position, direction,
                        missing_then_null_duplicate, null_then_missing_duplicate
                    );
                END LOOP;
            END LOOP;
        END LOOP;
    END LOOP;
END;
$$;

SELECT * FROM null_missing_order_results
ORDER BY optional_key, comparable_terms, key_position, direction;
DROP TABLE null_missing_order_results;
RESET documentdb.enableComparableTerms;

-- The defensive flag applies to existing indexes without rebuilding them.
SET documentdb.enable_unique_null_missing_semantics TO off;
SELECT documentdb_api.insert_one('optkeydb', 'null_order_f_f_single_-1', '{"_id":2,"b":1}');
SELECT documentdb_api.insert_one('optkeydb', 'null_order_t_f_single_-1', '{"_id":2,"b":1}');
RESET documentdb.enable_unique_null_missing_semantics;
SELECT documentdb_api.insert_one('optkeydb', 'null_order_f_f_single_-1', '{"_id":3,"b":1}');
SELECT documentdb_api.insert_one('optkeydb', 'null_order_t_f_single_-1', '{"_id":3,"b":1}');

-- Section 19: DocumentDB currently treats null and literal undefined as
-- the same unique key. We accept this compatibility difference.
-- Both cross-type and exact-type duplicate columns should be true, regardless
-- of insertion order.
CREATE TEMP TABLE null_undefined_order_results (
    optional_key boolean, comparable_terms boolean, direction integer,
    null_then_undefined_duplicate boolean, undefined_then_null_duplicate boolean,
    null_duplicate boolean, undefined_duplicate boolean
);

DO $$
DECLARE
    optional_key boolean;
    comparable_terms boolean;
    direction integer;
    collection_name text;
    null_then_undefined_duplicate boolean;
    undefined_then_null_duplicate boolean;
    null_duplicate boolean;
    undefined_duplicate boolean;
BEGIN
    FOREACH optional_key IN ARRAY ARRAY[false, true] LOOP
        PERFORM set_config('documentdb.enable_composite_unique_optional_key', optional_key::text, true);
        FOREACH comparable_terms IN ARRAY ARRAY[false, true] LOOP
            PERFORM set_config('documentdb.enableComparableTerms', comparable_terms::text, true);
            FOREACH direction IN ARRAY ARRAY[1, -1] LOOP
                collection_name := format('undefined_order_%s_%s_%s', optional_key, comparable_terms, direction);
                PERFORM documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
                    format('{"createIndexes":"%s","indexes":[{"key":{"a":%s},"name":"undefined_order","unique":true}]}',
                        collection_name, direction)::bson, true);
                -- Accepted: the empty collection has no null key yet.
                PERFORM documentdb_api.insert_one('optkeydb', collection_name, '{"_id":1,"a":null}');
                -- Rejected: literal undefined is equivalent to _id:1's null.
                null_then_undefined_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                    '{"_id":2,"a":{"$undefined":true}}') @? '{"writeErrors":1}';
                -- Rejected: the null key duplicates _id:1.
                null_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                    '{"_id":3,"a":null}') @? '{"writeErrors":1}';
                PERFORM documentdb_api.delete('optkeydb',
                    format('{"delete":"%s","deletes":[{"q":{},"limit":0}]}', collection_name)::bson);
                -- Accepted: after deletion, no explicit undefined key exists.
                PERFORM documentdb_api.insert_one('optkeydb', collection_name, '{"_id":1,"a":{"$undefined":true}}');
                -- Rejected: null is equivalent to _id:1's literal undefined.
                undefined_then_null_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                    '{"_id":2,"a":null}') @? '{"writeErrors":1}';
                -- Rejected: the explicit undefined key duplicates _id:1.
                undefined_duplicate := documentdb_api.insert_one('optkeydb', collection_name,
                    '{"_id":3,"a":{"$undefined":true}}') @? '{"writeErrors":1}';
                INSERT INTO null_undefined_order_results VALUES (
                    optional_key, comparable_terms, direction,
                    null_then_undefined_duplicate, undefined_then_null_duplicate,
                    null_duplicate, undefined_duplicate
                );
            END LOOP;
        END LOOP;
    END LOOP;
END;
$$;

SELECT * FROM null_undefined_order_results
ORDER BY optional_key, comparable_terms, direction;
DROP TABLE null_undefined_order_results;
RESET documentdb.enableComparableTerms;

-- Section 20: optional shard keys apply only to composite indexes.
-- Single-path indexes retain their shard-hash check for truncated keys.
SET documentdb.defaultUseCompositeOpClass TO off;
SELECT documentdb_api_internal.create_indexes_non_concurrently('optkeydb',
    '{"createIndexes":"single_path_trunc","indexes":[{"key":{"k":1},"name":"k_1","unique":true}]}', true);

SELECT pg_get_indexdef(i.indexrelid) ~ 'single_path_ops' AS is_single_path,
       pg_get_indexdef(i.indexrelid) ~ 'optsk=' AS has_optsk
FROM pg_index i
WHERE i.indrelid = (SELECT ('documentdb_data.documents_' || collection_id)::regclass
                    FROM documentdb_api_catalog.collections
                    WHERE database_name = 'optkeydb' AND collection_name = 'single_path_trunc')
  AND i.indexrelid::regclass::text LIKE '%rum_index%';

SELECT i, 32 * (1 << i) AS key_length,
       NOT (documentdb_api.insert_one('optkeydb', 'single_path_trunc',
           bson_build_document('_id'::text, i, 'k'::text,
               repeat('aaaabbbbccccddddeeeeffffgggghhhh', 1 << i))) @? '{"writeErrors":1}') AS inserted
FROM generate_series(0, 9) i;

-- A genuine duplicate still conflicts.
SELECT documentdb_api.insert_one('optkeydb', 'single_path_trunc',
    bson_build_document('_id'::text, 10, 'k'::text,
        repeat('aaaabbbbccccddddeeeeffffgggghhhh', 256)));

-- Array elements with the same truncated prefix remain distinct full values.
SELECT documentdb_api.insert_one('optkeydb', 'single_path_trunc',
    format('{"_id":11,"k":["%sA","%sB"]}',
        repeat('aaaabbbbccccddddeeeeffffgggghhhh', 512),
        repeat('aaaabbbbccccddddeeeeffffgggghhhh', 512))::bson);
SELECT documentdb_api.insert_one('optkeydb', 'single_path_trunc',
    format('{"_id":12,"k":["%sA","%s"]}',
        repeat('aaaabbbbccccddddeeeeffffgggghhhh', 512),
        repeat('aaaabbbbccccddddeeeeffffgggghhhh', 256))::bson);
SELECT count(*) AS single_path_trunc_rows
FROM documentdb_api.collection('optkeydb', 'single_path_trunc');

RESET documentdb.enable_composite_unique_optional_key;
RESET documentdb.enableCompositeUniqueHash;
RESET documentdb.defaultUseCompositeOpClass;
