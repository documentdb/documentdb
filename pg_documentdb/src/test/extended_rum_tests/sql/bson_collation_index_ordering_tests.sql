-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET documentdb.next_collection_id TO 8100;
SET documentdb.next_collection_index_id TO 8100;

SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.defaultUseCompositeOpClass TO on;

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;

CREATE SCHEMA IF NOT EXISTS collation_ordered_test_schema;

CREATE FUNCTION collation_ordered_test_schema.gin_bson_index_term_to_bson(bytea) 
RETURNS bson
LANGUAGE c
AS '$libdir/pg_documentdb', 'gin_bson_index_term_to_bson';


-- ===== Section 1: Single-key ordered index with numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_numord_true",
    "indexes": [{
      "key": { "item": 1 },
      "name": "item_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_true', '{"_id": 1, "item": "item1"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_true', '{"_id": 2, "item": "item10"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_true', '{"_id": 3, "item": "item2"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_true', '{"_id": 4, "item": "item20"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_true', '{"_id": 5, "item": "item3"}', NULL);

\d documentdb_data.documents_8101
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_numord_true"}');

-- numericOrdering=true: sorted numerically as item1 < item2 < item3 < item10 < item20
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8102', 1), 
    'documentdb_data.documents_rum_index_8102'::regclass
) entry;

-- Collation-aware sorted limits: an index whose collation matches the requested
-- one genuinely provides the sort order, so it streams with the remaining limit
-- tracked. A mismatching collation does not satisfy the requested ordering, so it
-- must fall back to a persistent cursor rather than stream rows in the wrong
-- order.
SET documentdb.enableDynamicCursors TO on;
SET documentdb.enable_dynamic_cursor_with_skiplimit TO on;

CREATE TEMP TABLE matching_collation_limit AS
SELECT cursorpage, continuation, persistconnection
FROM find_cursor_first_page(
    'ord_coll_ordered_db',
    '{ "find": "ord_numord_true", "sort": { "item": 1 }, "hint": "item_numord_true_idx", "collation": { "locale": "en", "numericOrdering": true }, "limit": 4, "batchSize": 2 }',
    81001);
SELECT persistconnection,
       bson_dollar_project(continuation, '{ "dc.type": 1, "lim": 1 }') AS continuation_flags
FROM matching_collation_limit;
SELECT bson_dollar_project(cursorpage, '{ "cursor.nextBatch._id": 1 }')
FROM cursor_get_more(
    'ord_coll_ordered_db',
    '{ "getMore": { "$numberLong": "81001" }, "collection": "ord_numord_true", "batchSize": 2 }',
    (SELECT continuation FROM matching_collation_limit));
DROP TABLE matching_collation_limit;

-- If collation ordering is disabled between pages, the unchanged index still
-- resolves by OID but no longer provides the required pathkeys.
CREATE TEMP TABLE changed_collation_limit AS
SELECT continuation
FROM find_cursor_first_page(
    'ord_coll_ordered_db',
    '{ "find": "ord_numord_true", "sort": { "item": 1 }, "hint": "item_numord_true_idx", "collation": { "locale": "en", "numericOrdering": true }, "limit": 4, "batchSize": 2 }',
    81003);
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO off;
SELECT cursorpage
FROM cursor_get_more(
    'ord_coll_ordered_db',
    '{ "getMore": { "$numberLong": "81003" }, "collection": "ord_numord_true", "batchSize": 2 }',
    (SELECT continuation FROM changed_collation_limit));
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
DROP TABLE changed_collation_limit;

CREATE TEMP TABLE mismatching_collation_limit AS
SELECT cursorpage, continuation, persistconnection
FROM find_cursor_first_page(
    'ord_coll_ordered_db',
    '{ "find": "ord_numord_true", "sort": { "item": 1 }, "hint": "item_numord_true_idx", "collation": { "locale": "en", "numericOrdering": false }, "limit": 4, "batchSize": 2 }',
    81002);
SELECT persistconnection,
       bson_dollar_project(continuation, '{ "dc.type": 1, "lim": 1 }') AS continuation_flags
FROM mismatching_collation_limit;
SELECT bson_dollar_project(cursorpage, '{ "cursor.nextBatch._id": 1 }')
FROM cursor_get_more(
    'ord_coll_ordered_db',
    '{ "getMore": { "$numberLong": "81002" }, "collection": "ord_numord_true", "batchSize": 2 }',
    (SELECT continuation FROM mismatching_collation_limit));
DROP TABLE mismatching_collation_limit;

RESET documentdb.enable_dynamic_cursor_with_skiplimit;
RESET documentdb.enableDynamicCursors;

-- ===== Section 2: Single-key ordered index with numericOrdering=false ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_numord_false",
    "indexes": [{
      "key": { "item": 1 },
      "name": "item_numord_false_idx",
      "collation": { "locale": "en", "numericOrdering": false }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_false', '{"_id": 1, "item": "item1"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_false', '{"_id": 2, "item": "item10"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_false', '{"_id": 3, "item": "item2"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_false', '{"_id": 4, "item": "item20"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_numord_false', '{"_id": 5, "item": "item3"}', NULL);

\d documentdb_data.documents_8102
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_numord_false"}');

-- numericOrdering=false: sorted lexically as item1 < item10 < item2 < item20 < item3
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8104', 1), 
    'documentdb_data.documents_rum_index_8104'::regclass
) entry;


-- ===== Section 3: Compound ordered index with numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_compound_numord_true",
    "indexes": [{
      "key": { "item": 1, "qty": 1 },
      "name": "item_qty_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_true', '{"_id": 1, "item": "item1", "qty": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_true', '{"_id": 2, "item": "item10", "qty": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_true', '{"_id": 3, "item": "item2", "qty": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_true', '{"_id": 4, "item": "item20", "qty": 40}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_true', '{"_id": 5, "item": "item3", "qty": 50}', NULL);

\d documentdb_data.documents_8103
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_compound_numord_true"}');

-- numericOrdering=true compound: item sorted numerically, qty is number so unaffected
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8106', 1), 
    'documentdb_data.documents_rum_index_8106'::regclass
) entry;


-- ===== Section 4: Compound ordered index with numericOrdering=false ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_compound_numord_false",
    "indexes": [{
      "key": { "item": 1, "qty": 1 },
      "name": "item_qty_numord_false_idx",
      "collation": { "locale": "en", "numericOrdering": false }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_false', '{"_id": 1, "item": "item1", "qty": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_false', '{"_id": 2, "item": "item10", "qty": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_false', '{"_id": 3, "item": "item2", "qty": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_false', '{"_id": 4, "item": "item20", "qty": 40}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_numord_false', '{"_id": 5, "item": "item3", "qty": 50}', NULL);

\d documentdb_data.documents_8104
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_compound_numord_false"}');

-- numericOrdering=false compound: item sorted lexically
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8108', 1), 
    'documentdb_data.documents_rum_index_8108'::regclass
) entry;


-- ===== Section 5: Single-key ordered index with strength=1 ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_single_s1",
    "indexes": [{
      "key": { "name": 1 },
      "name": "name_s1_idx",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 1, "name": "Apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 2, "name": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 3, "name": "APPLE"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 4, "name": "Banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 5, "name": "banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_single_s1', '{"_id": 6, "name": "cherry"}', NULL);

\d documentdb_data.documents_8105
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_single_s1"}');

-- Strength=1: Apple/apple/APPLE collapse to the same collation sort key
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8110', 1), 
    'documentdb_data.documents_rum_index_8110'::regclass
) entry;


-- ===== Section 6: Compound ordered index with strength=1 and numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_compound_s1_numord",
    "indexes": [{
      "key": { "name": 1, "age": 1 },
      "name": "name_age_s1_numord_idx",
      "collation": { "locale": "en", "strength": 1, "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 1, "name": "Apple", "age": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 2, "name": "apple", "age": 25}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 3, "name": "APPLE", "age": 35}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 4, "name": "Banana", "age": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 5, "name": "banana", "age": 40}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s1_numord', '{"_id": 6, "name": "cherry", "age": 15}', NULL);

\d documentdb_data.documents_8106
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_compound_s1_numord"}');

-- Compound strength=1 + numericOrdering: case-insensitive name, numeric age
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8112', 1), 
    'documentdb_data.documents_rum_index_8112'::regclass
) entry;


-- ===== Section 7: Compound ordered index with strength=3 ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_compound_s3",
    "indexes": [{
      "key": { "name": 1, "age": 1 },
      "name": "name_age_s3_idx",
      "collation": { "locale": "en", "strength": 3 }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s3', '{"_id": 1, "name": "Apple", "age": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s3', '{"_id": 2, "name": "apple", "age": 25}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s3', '{"_id": 3, "name": "APPLE", "age": 35}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s3', '{"_id": 4, "name": "Banana", "age": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_s3', '{"_id": 5, "name": "banana", "age": 40}', NULL);

\d documentdb_data.documents_8107
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_compound_s3"}');

-- Compound strength=3: case variants produce distinct composite terms
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8114', 1), 
    'documentdb_data.documents_rum_index_8114'::regclass
) entry;


-- ===== Section 8: Arrays in single-key ordered index with numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_array_numord",
    "indexes": [{
      "key": { "codes": 1 },
      "name": "codes_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_array_numord', '{"_id": 1, "codes": ["code1", "code10"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_array_numord', '{"_id": 2, "codes": ["code2", "code20"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_array_numord', '{"_id": 3, "codes": ["code3"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_array_numord', '{"_id": 4, "codes": "code100"}', NULL);

\d documentdb_data.documents_8108
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_array_numord"}');

-- Array with numericOrdering=true: code1 < code2 < code3 < code10 < code20 < code100
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8116', 1), 
    'documentdb_data.documents_rum_index_8116'::regclass
) entry;


-- ===== Section 9: Arrays in compound ordered index with numericOrdering=false ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_compound_array",
    "indexes": [{
      "key": { "codes": 1, "priority": 1 },
      "name": "codes_priority_numord_false_idx",
      "collation": { "locale": "en", "numericOrdering": false }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_array', '{"_id": 1, "codes": ["code1", "code10"], "priority": 1}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_array', '{"_id": 2, "codes": ["code2", "code20"], "priority": 2}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_compound_array', '{"_id": 3, "codes": "code3", "priority": 3}', NULL);

\d documentdb_data.documents_8109
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_compound_array"}');

-- Array compound numericOrdering=false: codes sorted lexically (code1 < code10 < code2 < code20 < code3)
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8118', 1), 
    'documentdb_data.documents_rum_index_8118'::regclass
) entry;


-- ===== Section 10: Index build — documents before index creation, numericOrdering=true ======
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_build_numord', '{"_id": 1, "item": "item1", "tag": "A"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_build_numord', '{"_id": 2, "item": "item10", "tag": "B"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_build_numord', '{"_id": 3, "item": "item2", "tag": "C"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_build_numord', '{"_id": 4, "item": "item20", "tag": "D"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_build_numord', '{"_id": 5, "item": "item3", "tag": "E"}', NULL);

-- Create the collated ordered index on existing documents
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_build_numord",
    "indexes": [{
      "key": { "item": 1, "tag": 1 },
      "name": "item_tag_build_numord_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

\d documentdb_data.documents_8110
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_build_numord"}');

-- Index build numericOrdering=true: item sorted numerically (item1 < item2 < item3 < item10 < item20)
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8120', 1), 
    'documentdb_data.documents_rum_index_8120'::regclass
) entry;


-- ===== Section 11: Missing fields and nulls with numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_missing",
    "indexes": [{
      "key": { "x": 1, "y": 1 },
      "name": "x_y_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 1, "x": "item1", "y": "val1"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 2, "x": "item10"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 3, "y": "val2"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 4}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 5, "x": null, "y": "val3"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_missing', '{"_id": 6, "x": 42, "y": "val4"}', NULL);

\d documentdb_data.documents_8111
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_missing"}');

-- Missing/null: collation only applies to string values; missing and null use standard ordering
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8122', 1), 
    'documentdb_data.documents_rum_index_8122'::regclass
) entry;


-- ===== Section 12: Multiple collations on same collection (numericOrdering true vs false) ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_multi_coll",
    "indexes": [{
      "key": { "item": 1, "value": 1 },
      "name": "item_val_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_multi_coll",
    "indexes": [{
      "key": { "item": 1, "value": 1 },
      "name": "item_val_numord_false_idx",
      "collation": { "locale": "en", "numericOrdering": false }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_multi_coll', '{"_id": 1, "item": "item1", "value": 100}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_multi_coll', '{"_id": 2, "item": "item10", "value": 200}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_multi_coll', '{"_id": 3, "item": "item2", "value": 300}', NULL);

\d documentdb_data.documents_8112
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_multi_coll"}');

-- numericOrdering=true index: item1 < item2 < item10
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8124', 1), 
    'documentdb_data.documents_rum_index_8124'::regclass
) entry;

-- numericOrdering=false index: item1 < item10 < item2
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8125', 1), 
    'documentdb_data.documents_rum_index_8125'::regclass
) entry;


-- ===== Section 13: Three-key compound with numericOrdering=true ======
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_three_key",
    "indexes": [{
      "key": { "region": 1, "code": 1, "seq": 1 },
      "name": "region_code_seq_numord_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_three_key', '{"_id": 1, "region": "us-east-1", "code": "code1", "seq": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_three_key', '{"_id": 2, "region": "us-east-10", "code": "code2", "seq": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_three_key', '{"_id": 3, "region": "us-east-2", "code": "code10", "seq": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_three_key', '{"_id": 4, "region": "us-west-1", "code": "code3", "seq": 40}', NULL);

\d documentdb_data.documents_8113
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_three_key"}');

-- Three-key numericOrdering=true: region sorted numerically (us-east-1 < us-east-2 < us-east-10 < us-west-1)
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8127', 1), 
    'documentdb_data.documents_rum_index_8127'::regclass
) entry;


-- ===== Section 14: Truncated long strings with numericOrdering=true ======
SET documentdb.fail_on_collated_index_term_truncation TO off;

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_truncated",
    "indexes": [{
      "key": { "longfield": 1, "tag": 1 },
      "name": "longfield_tag_numord_true_idx",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_truncated',
  bson_build_document('_id'::text, 1, 'longfield'::text, ('item1' || repeat('x', 3000))::text, 'tag'::text, 'A'::text), NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_truncated',
  bson_build_document('_id'::text, 2, 'longfield'::text, ('item10' || repeat('x', 3000))::text, 'tag'::text, 'B'::text), NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_truncated',
  bson_build_document('_id'::text, 3, 'longfield'::text, ('item2' || repeat('y', 3000))::text, 'tag'::text, 'C'::text), NULL);

\d documentdb_data.documents_8114
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{"listIndexes": "ord_truncated"}');

-- Truncated with numericOrdering=true: item1... < item2... < item10... ; $flags=1 indicates truncation
SELECT entry->>'offset' AS offset,
       collation_ordered_test_schema.gin_bson_index_term_to_bson((entry->>'firstEntry')::bytea) AS index_term
FROM documentdb_api_internal.documentdb_rum_page_get_entries(
    public.get_raw_page('documentdb_data.documents_rum_index_8129', 1), 
    'documentdb_data.documents_rum_index_8129'::regclass
) entry;

RESET documentdb.fail_on_collated_index_term_truncation;


-- ===== Section 15: Ordered scans with collation — $not comparison operators ======
-- Category A: Overlapping intervals, bound precision, edge cases
SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- Setup: collection with dense data spanning the full alphabet, plus mixed types.
-- This gives us plenty of rows in every interval so we can validate that the
-- ordered scan correctly includes/excludes documents across disjoint bounds.
-- Strings: apple(x3 cases), apricot, avocado, banana(x3), blueberry, cantaloupe,
--          cherry(x3), cranberry, date(x2), elderberry, fig, grape, honeydew,
--          kiwi, lemon, mango
-- Non-string: 42, true, null, missing-field
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 1, "a": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 2, "a": "Apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 3, "a": "APPLE"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 4, "a": "apricot"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 5, "a": "avocado"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 6, "a": "banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 7, "a": "Banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 8, "a": "BANANA"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 9, "a": "blueberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 10, "a": "cantaloupe"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 11, "a": "cherry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 12, "a": "Cherry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 13, "a": "CHERRY"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 14, "a": "cranberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 15, "a": "date"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 16, "a": "Date"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 17, "a": "elderberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 18, "a": "fig"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 19, "a": "grape"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 20, "a": "honeydew"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 21, "a": "kiwi"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 22, "a": "lemon"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 23, "a": "mango"}', NULL);
-- Non-string types: should appear in the non-string bound of $not operators
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 24, "a": 42}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 25, "a": true}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 26, "a": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_not_intervals', '{"_id": 27}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_not_intervals",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_intervals_en_strength1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- Verify index creation
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{ "listIndexes": "ord_not_intervals" }');

-- ===== A1: Overlapping intervals with dense excluded data =====
-- $not $gt "cherry" → [MinKey, "cherry"] ∪ (non-string types, MaxKey]
-- Excluded intermediate range: strings > "cherry" (cranberry, date, elderberry, fig, grape, honeydew, kiwi, lemon, mango)
-- Should return: apple(x3), apricot, avocado, banana(x3), blueberry, cantaloupe, cherry(x3), 42, true, null, missing = 17 docs
-- Should NOT return: cranberry, date(x2), elderberry, fig, grape, honeydew, kiwi, lemon, mango = 10 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ===== A2: Inclusive vs exclusive boundary — $not $gt (≤) vs $not $gte (<) =====
-- $not $gt "cherry" → a ≤ "cherry" (inclusive of cherry)
-- $not $gte "cherry" → a < "cherry" (exclusive of cherry)
-- The ONLY difference should be the 3 cherry docs (ids 11,12,13)

-- A2a: $not $gt "cherry" — cherry IS included (≤)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- A2b: $not $gte "cherry" — cherry is NOT included (<)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- A2c: $not $lt "cherry" — cherry IS included (≥)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- A2d: $not $lte "cherry" — cherry is NOT included (>)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ===== A3: Boundary at empty string =====
-- $not $gt "" — everything ≤ "" plus non-strings.
-- At strength-1, "" is the minimum string, so all strings are ≥ "".
-- $not $gt "" means a ≤ "" — no regular string matches, only non-strings + null + missing
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- $not $lt "" — everything ≥ "" plus non-strings.
-- All strings are ≥ "" so all strings match; plus non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A4: All documents match — boundary beyond all data =====
-- $not $gt "zzzzz" — everything ≤ "zzzzz" — all strings are below "zzzzz" so all match
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "zzzzz" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "zzzzz" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- $not $lt "a" — everything ≥ "a" — only strings starting at "a" or later
-- Should exclude nothing because even "apple" ≥ "a" at strength-1
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "a" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A5: No string documents match — boundary below all data =====
-- $not $lt "zzzzz" — everything ≥ "zzzzz" plus non-strings.
-- No string in our data is ≥ "zzzzz", so only non-string types match
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "zzzzz" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "zzzzz" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ===== A6: Overlapping negations on same field — narrow band =====
-- $not $gt "cherry" AND $not $lt "banana" → banana ≤ a ≤ cherry (collation-wise)
-- Should return: banana(x3), blueberry, cantaloupe, cherry(x3) = 8 string docs + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "$and": [ { "a": { "$not": { "$gt": "cherry" } } }, { "a": { "$not": { "$lt": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "$and": [ { "a": { "$not": { "$gt": "cherry" } } }, { "a": { "$not": { "$lt": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- A6b: Exclusive band — $not $gte "cherry" AND $not $lte "banana" → banana < a < cherry
-- Should return: blueberry, cantaloupe = 2 string docs + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "$and": [ { "a": { "$not": { "$gte": "cherry" } } }, { "a": { "$not": { "$lte": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- A6c: Very narrow band — $not $gt "cantaloupe" AND $not $lt "cantaloupe" → exactly "cantaloupe"
-- Should return: cantaloupe (id 10) + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "$and": [ { "a": { "$not": { "$gt": "cantaloupe" } } }, { "a": { "$not": { "$lt": "cantaloupe" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- A6d: Impossible band — $not $gt "banana" AND $not $lt "cherry" → banana ≥ a AND a ≥ cherry
-- With banana < cherry collation-wise, no string can satisfy both → only non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "$and": [ { "a": { "$not": { "$gt": "banana" } } }, { "a": { "$not": { "$lt": "cherry" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A7: Dense data in the excluded middle =====
-- $not $gt "avocado" — everything ≤ "avocado"
-- Excluded: banana(x3), blueberry, cantaloupe, cherry(x3), cranberry, date(x2),
--           elderberry, fig, grape, honeydew, kiwi, lemon, mango = 18 docs excluded
-- Included: apple(x3), apricot, avocado = 5 strings + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "avocado" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "avocado" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- $not $lt "lemon" — everything ≥ "lemon"
-- Excluded: apple(x3), apricot, avocado, banana(x3), blueberry, cantaloupe,
--           cherry(x3), cranberry, date(x2), elderberry, fig, grape, honeydew, kiwi = 21 docs excluded
-- Included: lemon, mango = 2 strings + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "lemon" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A8: Case-insensitivity proof at the boundary =====
-- At strength-1: "CHERRY" = "cherry" = "Cherry"
-- $not $gt "CHERRY" should produce same results as $not $gt "cherry"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "CHERRY" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- $not $lte "BANANA" should produce same results as $not $lte "banana"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lte": "BANANA" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A9: $ne with collation ordered scan =====
-- $ne "cherry" — everything except cherry (all 3 case variants are excluded at strength-1)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- $ne "banana" — everything except banana (all 3 case variants excluded)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$ne": "banana" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ===== A10: Mismatched collation — should fall back to _id index =====
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "de", "strength": 2 } }')
$cmd$);

-- No collation on query — should also fall back
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 } }')
$cmd$);

-- ===== Section 16: Composite index (a, b) — positive on first key, negation on second =====
-- Setup: collection with two string fields, dense data across both dimensions
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 1, "a": "apple", "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 2, "a": "apple", "b": "green"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 3, "a": "apple", "b": "yellow"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 4, "a": "banana", "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 5, "a": "banana", "b": "green"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 6, "a": "banana", "b": "yellow"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 7, "a": "cherry", "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 8, "a": "cherry", "b": "green"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 9, "a": "cherry", "b": "yellow"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 10, "a": "cherry", "b": "blue"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 11, "a": "date", "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 12, "a": "date", "b": "green"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 13, "a": "elderberry", "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 14, "a": "elderberry", "b": "purple"}', NULL);
-- Mixed-case variants: at strength-1 these equal their lowercase counterparts,
-- at strength-3 they are distinct values
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 15, "a": "Cherry", "b": "Red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 16, "a": "Cherry", "b": "Green"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 17, "a": "CHERRY", "b": "RED"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 18, "a": "CHERRY", "b": "YELLOW"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 19, "a": "Banana", "b": "Red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 20, "a": "APPLE", "b": "GREEN"}', NULL);
-- Non-matching types to test bound behavior
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 21, "a": "cherry", "b": 99}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 22, "a": "cherry", "b": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 23, "a": 42, "b": "red"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_comp_pos_neg', '{"_id": 24, "a": "cherry"}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_comp_pos_neg",
    "indexes": [{
      "key": { "a": 1, "b": 1 },
      "name": "idx_comp_ab_en_strength1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page('ord_coll_ordered_db', '{ "listIndexes": "ord_comp_pos_neg" }');

-- B1: a = "cherry" AND b: {$not: {$gt: "red"}}
-- Equality on first key, negation on second. b ≤ "red" at strength-1
-- At strength-1 "cherry"="Cherry"="CHERRY", "red"="Red"="RED"
-- cherry-like docs: 7,8,9,10,15,16,17,18,21,22,24
-- b ≤ "red": red/Red/RED(7,15,17), green/Green(8,16), blue(10), 99(21), null(22), missing(24)
-- b > "red": yellow/YELLOW(9,18) excluded
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- B2: a = "cherry" AND b: {$not: {$lt: "red"}}
-- b ≥ "red" at strength-1.
-- cherry-like docs with b ≥ "red": red/Red/RED(7,15,17), yellow/YELLOW(9,18) + non-strings: 99(21), null(22), missing(24)
-- cherry-like docs with b < "red": green/Green(8,16), blue(10) excluded
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$not": { "$lt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- B3: a = "cherry" AND b: {$ne: "green"}
-- All cherry-like docs except b = "green"/"Green" at strength-1
-- Excluded: green(8), Green(16)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$ne": "green" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- B4: a: {$gt: "cherry"} AND b: {$not: {$gt: "red"}}
-- Range on first key (date, elderberry), negation on second key
-- date+green(12), elderberry+purple(14) have b ≤ "red"
-- date+red(11), elderberry+red(13) also have b ≤ "red"
-- Nothing excluded since all b values for date/elderberry are ≤ "red"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$gt": "cherry" }, "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$gt": "cherry" }, "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- B5: a: {$gte: "cherry"} AND b: {$not: {$lte: "green"}}
-- a ≥ "cherry": cherry-like(7-10,15-18,21,22,24), date(11,12), elderberry(13,14)
-- b > "green": red/Red/RED(7,11,13,15,17), yellow/YELLOW(9,18), purple(14) + non-string b(21,22,24)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$gte": "cherry" }, "b": { "$not": { "$lte": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- B6: a: {$lt: "cherry"} AND b: {$not: {$gte: "red"}}
-- a < "cherry": apple(1-3,20), banana(4-6,19)
-- b < "red": green/GREEN(2,5,20); red/Red(1,4,19) and yellow(3,6) excluded
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$lt": "cherry" }, "b": { "$not": { "$gte": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- B7: a: {$gt: "banana", $lt: "elderberry"} AND b: {$not: {$gt: "green"}}
-- a range: cherry-like(7-10,15-18,21,22,24), date(11,12)
-- b ≤ "green": green/Green(8,12,16), blue(10) + non-string b(21,22,24)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$gt": "banana", "$lt": "elderberry" }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$gt": "banana", "$lt": "elderberry" }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);


-- ===== Section 17: Composite index (a, b) — negation on first key, positive on second =====
-- Reuse ord_comp_pos_neg collection and index

-- C1: a: {$not: {$gt: "cherry"}} AND b = "red"
-- a ≤ "cherry" (or non-string a) AND b = "red" at strength-1
-- Matches: apple+red(1), banana+red(4), cherry+red(7), Cherry+Red(15),
-- CHERRY+RED(17), Banana+Red(19), 42+red(23)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": "red" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": "red" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- C2: a: {$not: {$gt: "cherry"}} AND b: {$gt: "green"}
-- a ≤ "cherry" (or non-string a) AND b > "green" (positive op, strings only)
-- red/Red/RED(1,4,7,15,17,19,23), yellow/YELLOW(3,6,9,18) = 11 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$gt": "green" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$gt": "green" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- C3: a: {$not: {$lt: "cherry"}} AND b = "green"
-- a ≥ "cherry": cherry+green(8), Cherry+Green(16), date+green(12)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$lt": "cherry" } }, "b": "green" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- C4: a: {$not: {$lte: "banana"}} AND b: {$lt: "red"}
-- a > "banana" (or non-string a): cherry-like, date, elderberry, 42(23)
-- b < "red" (positive — only string b): green/Green(8,12,16), blue(10), purple(14)
-- 42+red(23) excluded because b="red" is NOT < "red"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$lte": "banana" } }, "b": { "$lt": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$lte": "banana" } }, "b": { "$lt": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- C5: a: {$ne: "cherry"} AND b: {$gte: "red"}
-- All docs except a="cherry" at strength-1, with b ≥ "red" (positive, strings only)
-- apple+red(1), apple+yellow(3), banana+red(4), banana+yellow(6),
-- date+red(11), elderberry+red(13), Banana+Red(19), 42+red(23)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$ne": "cherry" }, "b": { "$gte": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- C6: a: {$not: {$gt: "cherry"}} AND b: {$gt: "green", $lt: "yellow"}
-- a ≤ "cherry" (or non-string) AND green < b < yellow → b in (purple, red) at strength-1
-- red/Red/RED(1,4,7,15,17,19), 42+red(23) = 7 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$gt": "green", "$lt": "yellow" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');


-- ===== Section 18: Composite index (a, b) — negation on both keys =====
-- Reuse ord_comp_pos_neg collection and index

-- D1: a: {$not: {$gt: "cherry"}} AND b: {$not: {$gt: "green"}}
-- a ≤ "cherry" (or non-string a) AND b ≤ "green" (or non-string b)
-- green/Green/GREEN(2,5,8,16,20), blue(10) + non-string b: 99(21), null(22), missing(24)
-- 42+red(23) excluded because b="red" > "green"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- D2: a: {$not: {$lt: "cherry"}} AND b: {$not: {$lt: "red"}}
-- a ≥ "cherry" (or non-string a) AND b ≥ "red" (or non-string b)
-- red/Red/RED(7,11,13,15,17), yellow/YELLOW(9,18) + non-string b(21,22,24)
-- + non-string a: 42+red(23)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$lt": "cherry" } }, "b": { "$not": { "$lt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$lt": "cherry" } }, "b": { "$not": { "$lt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- D3: a: {$not: {$gte: "cherry"}} AND b: {$not: {$lte: "green"}}
-- a < "cherry" (or non-string a) AND b > "green" (or non-string b)
-- red/Red(1,4,19), yellow(3,6) + 42+red(23) = 6 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gte": "cherry" } }, "b": { "$not": { "$lte": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- D4: a: {$ne: "cherry"} AND b: {$ne: "red"}
-- Excludes a="cherry" at strength-1 (ids 7-10,15-18,21,22,24) AND b="red" (1,4,11,13,19,23)
-- Remaining: green/GREEN(2,5,20), yellow(3,6), date+green(12), elderberry+purple(14)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$ne": "cherry" }, "b": { "$ne": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$ne": "cherry" }, "b": { "$ne": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- D5: a: {$not: {$gt: "banana"}} AND b: {$not: {$lt: "red"}}
-- a ≤ "banana" (or non-string a) AND b ≥ "red" (or non-string b)
-- red/Red(1,4,19), yellow(3,6) + 42+red(23) = 6 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "banana" } }, "b": { "$not": { "$lt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- D6: Mixed — a: {$not: {$gt: "cherry"}}, b: {$not: {$lt: "green"}}, a: {$gt: "banana"}
-- Effectively: "banana" < a ≤ "cherry" AND b ≥ "green" (or non-string b)
-- Only cherry-like docs qualify for a range (cantaloupe would match if it existed)
-- b ≥ "green": green/Green(8,16), red/Red/RED(7,15,17), yellow/YELLOW(9,18) + non-string b(21,22,24)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" }, "$gt": "banana" }, "b": { "$not": { "$lt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" }, "$gt": "banana" }, "b": { "$not": { "$lt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);


-- ===== Section 19: Collation case-flavor variations on composite index =====
-- Reuse ord_comp_pos_neg collection and idx_comp_ab_en_strength1 (strength-1)
-- At strength-1: "CHERRY" = "cherry" = "Cherry", "RED" = "red" = "Red"
-- These tests prove that UPPERCASE/MixedCase filter values produce identical results
-- to their lowercase equivalents, exercising the collation comparison path.

-- E1: UPPERCASE filter values — same result as B1 (a="cherry", b $not $gt "red")
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "CHERRY", "b": { "$not": { "$gt": "RED" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- E2: MixedCase filter values — same result as B1
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "Cherry", "b": { "$not": { "$gt": "Red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- E3: UPPERCASE negation on first key — same result as C1 (a $not $gt "cherry", b="red")
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "CHERRY" } }, "b": "RED" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- E4: MixedCase both-negation — same result as D1 (a $not $gt "cherry", b $not $gt "green")
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "Cherry" } }, "b": { "$not": { "$gt": "Green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- E5: $ne with UPPERCASE — same result as D4 (a $ne "cherry", b $ne "red")
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$ne": "CHERRY" }, "b": { "$ne": "RED" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- E6: Vinod's example with ALL CAPS — same result as D6
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "CHERRY" }, "$gt": "BANANA" }, "b": { "$not": { "$lt": "GREEN" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');


-- ===== Section 20: Strength-3 (case-sensitive) — different results than strength-1 =====
-- Create a second composite index with strength-3 (case-sensitive) collation.
-- At strength-3: "cherry" ≠ "Cherry", "red" ≠ "Red"
-- Collation order at strength-3: "cherry" < "Cherry" < "CHERRY" (lowercase first)
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_comp_pos_neg",
    "indexes": [{
      "key": { "a": 1, "b": 1 },
      "name": "idx_comp_ab_en_strength3",
      "collation": { "locale": "en", "strength": 3 }
    }]
  }',
  TRUE
);

-- F1: a = "cherry" with strength-3 — only matches lowercase "cherry"
-- cherry docs at strength-3: 7,8,9,10,21,22,24 (not Cherry/CHERRY)
-- b $not $gt "red": b ≤ "red" or non-string → excludes yellow(9)
-- Result: 7,8,10,21,22,24 (6 rows)
-- Contrast with B1 at strength-1 which also matched Cherry/CHERRY docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "cherry", "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }')
$cmd$);

-- F2: a = "Cherry" with strength-3 — matches Cherry docs (ids 15,16)
-- b $not $gt "red" at strength-3: "Red"(15) > "red" (lowercase first) → excluded
-- "Green"(16) < "red" → included. Result: only id 16 (1 row)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": "Cherry", "b": { "$not": { "$gt": "red" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

-- F3: $not $gt "cherry" at strength-3 — case-sensitive ordering matters
-- At strength-3: "cherry" < "Cherry" < "CHERRY" (lowercase first)
-- a ≤ "cherry": lowercase apple/banana/cherry + APPLE(20), Banana(19), plus 42(23)
-- b = "red" at strength-3: only exact lowercase "red" → ids 1,4,7,23
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": "red" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

-- F4: $not $gt "Cherry" at strength-3 — wider a range than F3 but same result
-- a ≤ "Cherry" includes lowercase cherry too (since "cherry" < "Cherry")
-- Cherry docs (15,16) have b="Red"/"Green" ≠ "red" at strength-3 → excluded by b
-- Result: apple+red(1), banana+red(4), cherry+red(7), 42+red(23) — same as F3
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "Cherry" } }, "b": "red" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

-- F5: $ne "cherry" at strength-3 — only excludes exact lowercase "cherry"
-- $ne "cherry" excludes only lowercase cherry: 7,8,9,10,21,22,24 (not Cherry/CHERRY)
-- $ne "red" excludes only lowercase red: 1,4,11,13,23
-- Remaining: 2,3,5,6,12,14,15,16,17,18,19,20 (12 rows, includes Cherry/CHERRY/Banana/APPLE)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$ne": "cherry" }, "b": { "$ne": "red" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

-- F6: Both negation at strength-3 — a $not $gt "cherry", b $not $gt "green"
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }')
$cmd$);

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- =============================================================================
-- Section 21: Disjoint bound merging with dense intermediate data
-- =============================================================================
-- A $not comparison operator (e.g. $not $gt "cherry") generates TWO disjoint
-- index bounds that the ordered scan must merge:
--   Bound A  — strings satisfying the negation  (e.g. [MinKey, "cherry"])
--   Bound B  — non-string BSON types            (numbers, bools, null, missing)
-- Strings that violate the negation sit in the EXCLUDED intermediate range
-- between the two bounds. The ordered scan must skip them all.
--
-- This section uses a 40-doc collection with 25 strings spread across the
-- alphabet and 15 non-string values.  We slide the negation boundary from
-- near the start to near the end of the string space, producing gaps of
-- varying width, and verify the scan merges both bounds correctly.

-- Data: 25 strings (ids 1-25), 15 non-strings (ids 26-40)
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 1,  "a": "aardvark"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 2,  "a": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 3,  "a": "Apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 4,  "a": "APPLE"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 5,  "a": "apricot"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 6,  "a": "avocado"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 7,  "a": "banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 8,  "a": "Banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 9,  "a": "blueberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 10, "a": "cantaloupe"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 11, "a": "cherry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 12, "a": "Cherry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 13, "a": "CHERRY"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 14, "a": "cranberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 15, "a": "date"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 16, "a": "elderberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 17, "a": "fig"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 18, "a": "grape"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 19, "a": "honeydew"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 20, "a": "kiwi"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 21, "a": "lemon"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 22, "a": "mango"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 23, "a": "nectarine"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 24, "a": "papaya"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 25, "a": "zucchini"}', NULL);
-- Non-string types: integers, floats, negative, zero, booleans, nulls, missing
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 26, "a": 1}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 27, "a": 2}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 28, "a": 42}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 29, "a": 100}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 30, "a": 999}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 31, "a": -5}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 32, "a": 3.14}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 33, "a": 0}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 34, "a": true}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 35, "a": false}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 36, "a": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 37, "a": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 38}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 39}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_disjoint_dense', '{"_id": 40, "a": []}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_disjoint_dense",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_disjoint_en_strength1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- ---------------------------------------------------------------------------
-- 21a: $not $gt "cherry" — mid-alphabet boundary
-- ---------------------------------------------------------------------------
-- Bound A (strings ≤ "cherry" at strength-1):
--   aardvark(1), apple(2), Apple(3), APPLE(4), apricot(5), avocado(6),
--   banana(7), Banana(8), blueberry(9), cantaloupe(10),
--   cherry(11), Cherry(12), CHERRY(13)                             = 13 strings
-- Bound B (non-strings):
--   1(26), 2(27), 42(28), 100(29), 999(30), -5(31), 3.14(32), 0(33),
--   true(34), false(35), null(36), null(37), missing(38), missing(39), [](40)
--                                                                  = 15 non-strings
-- EXCLUDED intermediate (strings > "cherry"):
--   cranberry(14), date(15), elderberry(16), fig(17), grape(18),
--   honeydew(19), kiwi(20), lemon(21), mango(22), nectarine(23),
--   papaya(24), zucchini(25)                                       = 12 strings
-- Total returned: 28.  Excluded: 12.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21b: $not $gt "avocado" — early boundary, HUGE excluded middle
-- ---------------------------------------------------------------------------
-- Bound A (strings ≤ "avocado" at strength-1):
--   aardvark(1), apple(2), Apple(3), APPLE(4), apricot(5), avocado(6)
--                                                                  = 6 strings
-- Bound B (non-strings):                                           = 15
-- EXCLUDED intermediate (strings > "avocado"):
--   banana(7), Banana(8), blueberry(9), cantaloupe(10),
--   cherry(11), Cherry(12), CHERRY(13), cranberry(14), date(15),
--   elderberry(16), fig(17), grape(18), honeydew(19), kiwi(20),
--   lemon(21), mango(22), nectarine(23), papaya(24), zucchini(25)
--                                                                  = 19 strings
-- Total returned: 21.  Excluded: 19.  Gap is larger than the match set.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "avocado" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "avocado" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21c: $not $gt "aardvark" — boundary at first value, nearly ALL excluded
-- ---------------------------------------------------------------------------
-- Bound A (strings ≤ "aardvark"):  aardvark(1) only                = 1 string
-- Bound B (non-strings):                                            = 15
-- EXCLUDED: 24 strings (everything from apple to zucchini)
-- Total returned: 16.  Excluded: 24.  Scan must skip the vast majority.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "aardvark" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "aardvark" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21d: $not $lt "lemon" — late boundary, flips which bound is large
-- ---------------------------------------------------------------------------
-- Bound A (strings ≥ "lemon" at strength-1):
--   lemon(21), mango(22), nectarine(23), papaya(24), zucchini(25)  = 5 strings
-- Bound B (non-strings):                                            = 15
-- EXCLUDED (strings < "lemon"):
--   aardvark(1), apple(2), Apple(3), APPLE(4), apricot(5), avocado(6),
--   banana(7), Banana(8), blueberry(9), cantaloupe(10),
--   cherry(11), Cherry(12), CHERRY(13), cranberry(14), date(15),
--   elderberry(16), fig(17), grape(18), honeydew(19), kiwi(20)
--                                                                   = 20 strings
-- Total returned: 20.  Excluded: 20.  Half the collection skipped.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$lt": "lemon" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$lt": "lemon" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21e: $not $lt "zucchini" — boundary at last value, tiny excluded set
-- ---------------------------------------------------------------------------
-- Bound A (strings ≥ "zucchini"):  zucchini(25) only               = 1 string
-- Bound B (non-strings):                                            = 15
-- EXCLUDED: 24 strings.  Mirror of 21c.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$lt": "zucchini" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- ---------------------------------------------------------------------------
-- 21f: $ne "cherry" — THREE disjoint string intervals + non-strings
-- ---------------------------------------------------------------------------
-- $ne creates [MinKey, "cherry") ∪ ("cherry", MaxKey] ∪ non-strings.
-- At strength-1 "cherry"="Cherry"="CHERRY", so all three cherry variants
-- are excluded, leaving three separate string intervals.
-- Bound A (strings < "cherry"):
--   aardvark(1), apple(2), Apple(3), APPLE(4), apricot(5), avocado(6),
--   banana(7), Banana(8), blueberry(9), cantaloupe(10)              = 10
-- Bound B (strings > "cherry"):
--   cranberry(14), date(15), elderberry(16), fig(17), grape(18),
--   honeydew(19), kiwi(20), lemon(21), mango(22), nectarine(23),
--   papaya(24), zucchini(25)                                        = 12
-- Bound C (non-strings):                                            = 15
-- EXCLUDED: cherry(11), Cherry(12), CHERRY(13)                      = 3
-- Total returned: 37.  Excluded: 3.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21g: $ne "cherry" at strength-3 — only lowercase "cherry" excluded
-- ---------------------------------------------------------------------------
-- At strength-3: "cherry" ≠ "Cherry" ≠ "CHERRY".
-- EXCLUDED: cherry(11) only = 1.
-- Total returned: 39.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

-- ---------------------------------------------------------------------------
-- 21h: Combined negations creating narrow band inside dense data
-- ---------------------------------------------------------------------------
-- $not $gt "grape" AND $not $lt "cantaloupe"  →  cantaloupe ≤ a ≤ grape
-- Matching strings:
--   cantaloupe(10), cherry(11), Cherry(12), CHERRY(13), cranberry(14),
--   date(15), elderberry(16), fig(17), grape(18)                    = 9
-- Non-strings: all 15 match (both negations include non-strings)
-- EXCLUDED low  (< cantaloupe): aardvark(1)..blueberry(9)          = 9
-- EXCLUDED high (> grape): honeydew(19)..zucchini(25)              = 7
-- Total returned: 24.  Excluded: 16.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "$and": [ { "a": { "$not": { "$gt": "grape" } } }, { "a": { "$not": { "$lt": "cantaloupe" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "$and": [ { "a": { "$not": { "$gt": "grape" } } }, { "a": { "$not": { "$lt": "cantaloupe" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21i: Impossible band — excluded range consumes everything
-- ---------------------------------------------------------------------------
-- $not $gt "avocado" AND $not $lt "lemon"  →  lemon ≤ a ≤ avocado
-- Since lemon > avocado, no string can satisfy both. Only non-strings match.
-- Total returned: 15 (non-strings only).  Excluded: all 25 strings.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "$and": [ { "a": { "$not": { "$gt": "avocado" } } }, { "a": { "$not": { "$lt": "lemon" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "$and": [ { "a": { "$not": { "$gt": "avocado" } } }, { "a": { "$not": { "$lt": "lemon" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- ---------------------------------------------------------------------------
-- 21j: $not $gte "cherry" — exclusive boundary (< cherry)
-- ---------------------------------------------------------------------------
-- Compared with 21a ($not $gt, inclusive ≤): here cherry variants are EXCLUDED.
-- Bound A (strings < "cherry"):
--   aardvark(1), apple(2), Apple(3), APPLE(4), apricot(5), avocado(6),
--   banana(7), Banana(8), blueberry(9), cantaloupe(10)              = 10
-- Bound B (non-strings):                                            = 15
-- EXCLUDED: cherry(11), Cherry(12), CHERRY(13) + everything after   = 15
-- Total returned: 25.  Excluded: 15.
-- Compare: 21a returned 28 (3 more — the cherry variants).
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gte": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- ===== Section 22: Data variety & negative cases =====
-- Reuse ord_not_intervals which has mixed types, null, missing.
-- Test that $not operators correctly handle non-string types in isolation.
SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- G1: Filter on a field with mixed types — $not $gt "cherry" should include
-- non-string types (42, true, null, missing) alongside strings ≤ cherry.
-- This is already tested in A1, but here we focus on the type breakdown:
-- Strings matching: apple(x3), apricot, avocado, banana(x3), blueberry, cantaloupe, cherry(x3) = 13
-- Non-strings matching: 42(id24), true(id25), null(id26), missing(id27) = 4
-- Total = 17
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- G2: $ne on null — excludes null (id26) and missing (id27), keeps everything else.
-- Total = 25 (27 - 2)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$ne": null } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$ne": null } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- G3: Duplicate collation-equivalent values — count verification
-- At strength-1: "apple"="Apple"="APPLE" (3 docs), "cherry"="Cherry"="CHERRY" (3 docs)
-- $not $gt "apple" at strength-1 → a ≤ "apple" → includes all 3 apple variants + non-strings
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "apple" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- G3b: Same at strength-3 — "apple" ≠ "Apple" ≠ "APPLE"
-- At strength-3 ordering: "apple" < "Apple" < "APPLE" (lowercase first).
-- $not $gt "apple" → only lowercase "apple"(id1) is ≤ "apple"; Apple(id2)
-- and APPLE(id3) are > "apple" at strength-3, so they're excluded.
-- Result: apple(1) + non-strings(24,25,26,27) = 5 rows.
-- Compare with strength-1 above which returned 7 (all three variants matched).
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "apple" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 3 } }');

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- ===== Section 23: Sort direction =====
SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- H1: Descending sort with $not $gt — should return same docs as A1 but in reverse _id order
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- H1b: Descending sort with $not $lt
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$not": { "$lt": "cherry" } } }, "sort": { "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');

-- H2: Compound sort {a: 1, _id: 1} on composite index with negation
-- Uses ord_comp_pos_neg and idx_comp_ab_en_strength1
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- H2b: Reverse compound sort {a: -1, _id: -1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "green" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- ===== Section 24: Collation-specific edge cases =====
SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- I1: Accented characters — "café" vs "cafe"
-- ICU primary level (strength-1) treats accents and case as equal, so
-- "cafe" = "café" = "CAFE" = "Café". Strength-2 keeps accents distinct
-- but ignores case. Strength-3 keeps both.
-- Ordering: at strength-1 all four cafe-variants tie; strength-2 puts
-- cafe/CAFE before café/Café before caff.
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 1, "a": "cafe"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 2, "a": "café"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 3, "a": "caff"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 4, "a": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 5, "a": "banana"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 6, "a": "date"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 7, "a": "elderberry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 8, "a": "Café"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_accent_coll', '{"_id": 9, "a": "CAFE"}', NULL);

-- Strength-1 index (case + accent insensitive — all cafe-variants collapse)
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_accent_coll",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_accent_en_strength1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- Strength-2 index (accent sensitive, case insensitive)
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_accent_coll",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_accent_en_strength2",
      "collation": { "locale": "en", "strength": 2 }
    }]
  }',
  TRUE
);

-- I1a: $ne "cafe" at strength-1 — excludes all four cafe-variants (1, 2, 8, 9)
-- because at primary level "cafe" = "café" = "CAFE" = "Café".
-- Should return: caff(3), apple(4), banana(5), date(6), elderberry(7) = 5 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$ne": "cafe" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$ne": "cafe" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- I1b: $ne "cafe" at strength-2 — excludes "cafe" and "CAFE" (case equiv) but NOT "café"/"Café" (accent differs)
-- Should return: café(2), caff(3), apple(4), banana(5), date(6), elderberry(7), Café(8) = 7 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$ne": "cafe" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$ne": "cafe" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

-- I1c: $not $gt "cafe" at strength-1 — a ≤ "cafe"
-- All four cafe-variants are equal to "cafe" at primary level, so they are
-- all ≤ "cafe"; "caff" is greater so it is excluded.
-- Should return: cafe(1), café(2), apple(4), banana(5), Café(8), CAFE(9) = 6 docs
-- Excluded: caff(3), date(6), elderberry(7)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$not": { "$gt": "cafe" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- I1d: $not $gt "cafe" at strength-2 — a ≤ "cafe" at strength-2
-- At strength-2: "cafe" < "café" (accent matters), so "café" > "cafe"
-- Should return: cafe(1), apple(4), banana(5), CAFE(9) but NOT café(2), Café(8)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$not": { "$gt": "cafe" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$not": { "$gt": "cafe" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

-- I1e: $not $gt "café" at strength-2 — a ≤ "café"
-- At strength-2: "cafe" < "café" so "cafe" IS ≤ "café"
-- Should include cafe(1), café(2), apple(4), banana(5), Café(8), CAFE(9)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "a": { "$not": { "$gt": "café" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }');

-- I2: Overlapping negations — already well-tested in A6a-d.
-- One more variation with accented boundary:
-- $not $gt "café" AND $not $lt "banana" at strength-1
-- banana ≤ a ≤ "café". Since café > cafe at all strengths, the upper bound is "café".
-- Should return: banana(5), cafe(1), café(2), Café(8), CAFE(9) = 5 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "$and": [ { "a": { "$not": { "$gt": "café" } } }, { "a": { "$not": { "$lt": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- I2b: Same at strength-2 — café ≠ cafe, so the boundary is "café" not "cafe"
-- banana ≤ a ≤ "café" at strength-2
-- Should return: banana(5), cafe(1), café(2), CAFE(9), Café(8)
-- Plus caff(3)? "caff" at strength-2: cafe < café < caff, so caff > café → excluded
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_accent_coll", "filter": { "$and": [ { "a": { "$not": { "$gt": "café" } } }, { "a": { "$not": { "$lt": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 2 } }');

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- =============================================================================
-- Section 25: Three-key composite index
-- =============================================================================
-- Tests $not operators on a 3-key composite index {a:1, b:1, c:1} with
-- strength-1 collation, covering: equality prefix + trailing negation,
-- negation on middle key, and all-negation on 3 keys.

-- 18 docs covering a×b×c combinations + non-string types
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 1,  "a": "apple",  "b": "red",    "c": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 2,  "a": "apple",  "b": "red",    "c": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 3,  "a": "apple",  "b": "green",  "c": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 4,  "a": "apple",  "b": "green",  "c": 5}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 5,  "a": "banana", "b": "red",    "c": 15}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 6,  "a": "banana", "b": "yellow", "c": 25}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 7,  "a": "cherry", "b": "red",    "c": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 8,  "a": "cherry", "b": "green",  "c": 20}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 9,  "a": "cherry", "b": "blue",   "c": 30}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 10, "a": "Cherry", "b": "Red",    "c": 40}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 11, "a": "date",   "b": "red",    "c": 50}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 12, "a": "date",   "b": "green",  "c": 60}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 13, "a": "elderberry", "b": "red", "c": 5}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 14, "a": "apple",  "b": "red",    "c": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 15, "a": "cherry", "b": null,     "c": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 16, "a": null,     "b": "red",    "c": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 17, "a": 42,       "b": "red",    "c": 10}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_three_key_coll', '{"_id": 18, "a": "cherry", "b": "red"}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_three_key_coll",
    "indexes": [{
      "key": { "a": 1, "b": 1, "c": 1 },
      "name": "idx_three_key_abc_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- 25a: Equality prefix on first two keys + negation on trailing key
-- a = "apple", b = "red", c: $not $gt 15
-- a="apple", b="red": ids 1(c=10), 2(c=20), 14(c=null)
-- c $not $gt 15 → c ≤ 15 or c is non-numeric: 1(c=10) ✓, 2(c=20) ✗, 14(c=null) ✓
-- Returned: 2 docs (ids 1, 14).
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": "apple", "b": "red", "c": { "$not": { "$gt": 15 } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": "apple", "b": "red", "c": { "$not": { "$gt": 15 } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 25b: Negation on middle key — a = "cherry", b: $not $gt "green", c: $gt 5
-- a="cherry" at s1: ids 7-10, 15, 18
-- b $not $gt "green" → b ≤ "green" or non-string b: green(8) ✓, blue(9) ✓,
--   null(15) ✓, missing(18) ✓. red(7) ✗, Red(10) ✗ (red > green).
-- c $gt 5: 8(c=20) ✓, 9(c=30) ✓, 15(c=10) ✓, 18(missing c) ✗.
-- Intersection: ids 8, 9, 15.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": "cherry", "b": { "$not": { "$gt": "green" } }, "c": { "$gt": 5 } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": "cherry", "b": { "$not": { "$gt": "green" } }, "c": { "$gt": 5 } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 25c: All three keys negation
-- a: $not $gt "cherry", b: $not $gt "red", c: $not $gt 25
-- a ≤ "cherry" at s1: apple(1-4,14), banana(5-6), cherry(7-10,15,18),
--   null(16), 42(17) = 16 docs. Excluded: date(11,12), elderberry(13).
-- b ≤ "red" at s1: red/Red ✓, green ✓, blue ✓, yellow ✗, null ✓, missing ✓.
-- c ≤ 25 or non-numeric c: 10 ✓, 20 ✓, 5 ✓, 15 ✓, 25 ✓, null ✓, missing ✓. 30 ✗.
-- Step through the 16 matching a ≤ cherry:
--   1(apple,red,10): b≤red ✓, c≤25 ✓ → ✓
--   2(apple,red,20): b≤red ✓, c≤25 ✓ → ✓
--   3(apple,green,30): b≤red ✓, c≤25 ✗ → ✗
--   4(apple,green,5): b≤red ✓, c≤25 ✓ → ✓
--   5(banana,red,15): b≤red ✓, c≤25 ✓ → ✓
--   6(banana,yellow,25): b≤red ✗ → ✗
--   7(cherry,red,10): b≤red ✓, c≤25 ✓ → ✓
--   8(cherry,green,20): b≤red ✓, c≤25 ✓ → ✓
--   9(cherry,blue,30): b≤red ✓, c≤25 ✗ → ✗
--   10(Cherry,Red,40): b≤red ✓, c≤25 ✗ → ✗
--   14(apple,red,null): b≤red ✓, c=null (non-numeric) ✓ → ✓
--   15(cherry,null,10): b=null (non-string) ✓, c≤25 ✓ → ✓
--   16(null,red,10): a=null (non-string) ✓, b≤red ✓, c≤25 ✓ → ✓
--   17(42,red,10): a=42 (non-string) ✓, b≤red ✓, c≤25 ✓ → ✓
--   18(cherry,red,missing): b≤red ✓, c=missing (non-numeric) ✓ → ✓
-- Total: 11 docs.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "red" } }, "c": { "$not": { "$gt": 25 } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$gt": "red" } }, "c": { "$not": { "$gt": 25 } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 25d: Negation on first key, equality on middle, range on third
-- a: $not $gt "banana", b = "red", c: $gt 10
-- a ≤ "banana": apple(1-4,14), banana(5-6), null(16), 42(17) = 10 docs.
-- b = "red": 1(red), 2(red), 5(red), 14(red), 16(red), 17(red) = 6 docs.
-- c > 10: 2(c=20) ✓, 5(c=15) ✓. 1(c=10) ✗, 14(c=null) ✗, 16(c=10) ✗, 17(c=10) ✗.
-- Returned: 2 docs (ids 2, 5).
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": { "$not": { "$gt": "banana" } }, "b": "red", "c": { "$gt": 10 } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": { "$not": { "$gt": "banana" } }, "b": "red", "c": { "$gt": 10 } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 25e: $ne on first key with equality on second — 3-key index
-- a $ne "cherry", b = "red"
-- Excluded a: cherry(7,10,18) where b=red: 7(cherry,red), 10(Cherry,Red), 18(cherry,red)
-- Matching a≠cherry AND b=red: 1, 2, 5, 11, 13, 14, 16, 17 = 8 docs
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_three_key_coll", "filter": { "a": { "$ne": "cherry" }, "b": "red" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- =============================================================================
-- Section 26: Descending and mixed-direction indexes
-- =============================================================================
-- Tests indexes with descending key direction and mixed {a:1, b:-1} indexes,
-- verifying that $not operators work correctly with non-ascending key order.

-- Descending single-field index
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_disjoint_dense",
    "indexes": [{
      "key": { "a": -1 },
      "name": "idx_disjoint_desc_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- Mixed-direction compound index on ord_comp_pos_neg: {a: 1, b: -1}
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_comp_pos_neg",
    "indexes": [{
      "key": { "a": 1, "b": -1 },
      "name": "idx_comp_ab_mixed_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- 26a: $not $gt "cherry" on DESCENDING index
-- Same logical result as 21a (28 docs) but index is {a: -1}.
-- Verifies the ordered scan adapts to descending key direction.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 26b: $not $lt "lemon" on DESCENDING index — 20 docs (same as 21d)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$lt": "lemon" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- 26c: $ne "cherry" on DESCENDING index — 37 docs (same as 21f)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 26d: Descending sort on DESCENDING index — natural order for descending
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_disjoint_dense", "filter": { "a": { "$not": { "$gt": "avocado" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');

-- 26e: Mixed-direction index {a:1, b:-1} with $not on both keys
-- a: $not $gt "cherry", b: $not $lt "green"
-- a ≤ "cherry" at s1: apple(1-3,20), banana(4-6,19), cherry(7-10,15-18,21-22,24)
-- b $not $lt "green" → b ≥ "green" or non-string b:
--   red ≥ green ✓, yellow ≥ green ✓, green = green ✓, blue < green ✗
-- Combined matching from ord_comp_pos_neg (24 docs):
--   1(apple,red) ✓, 3(apple,yellow) ✓, 2(apple,green) ✓,
--   4(banana,red) ✓, 6(banana,yellow) ✓, 5(banana,green) ✓,
--   7(cherry,red) ✓, 9(cherry,yellow) ✓, 8(cherry,green) ✓,
--   15(Cherry,Red) ✓, 16(Cherry,Green) ✓, 18(CHERRY,YELLOW) ✓,
--   17(CHERRY,RED) ✓, 19(Banana,Red) ✓, 20(APPLE,GREEN) ✓,
--   21(cherry,b=99) b=99 non-string ✓, 22(cherry,b=null) ✓, 24(cherry,b=missing) ✓
--   10(cherry,blue) b < green ✗
--   23(a=42,b=red) a non-string ✓
-- Total: 19 docs (all except 10(cherry,blue)).
-- Wait — need to also exclude docs where a > cherry: 11(date), 12(date),
-- 13(elderberry), 14(elderberry) → a > cherry, excluded.
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$lt": "green" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$lt": "green" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 26f: Mixed-direction sort {a: 1, b: -1} — leverages the mixed index
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$lt": "green" } } }, "sort": { "a": 1, "b": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$not": { "$gt": "cherry" } }, "b": { "$not": { "$lt": "green" } } }, "sort": { "a": 1, "b": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- =============================================================================
-- Section 27: Array values and edge types
-- =============================================================================
-- Test $not operators on documents containing array values in the indexed field.

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 1, "a": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 2, "a": "cherry"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 3, "a": "grape"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 4, "a": ["apple", "cherry"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 5, "a": ["banana", "date"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 6, "a": ["grape", "kiwi"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 7, "a": [1, "cherry"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 8, "a": []}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 9, "a": null}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_array_coll', '{"_id": 10, "a": "Cherry"}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_array_coll",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_array_en_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- 27a: $not $gt "cherry" with array docs
-- For arrays, $not $gt "cherry" matches if ANY element is ≤ "cherry" or non-string,
-- or if the document's "a" is not > "cherry" at any element.
-- Scalar docs: apple(1) ≤ cherry ✓, cherry(2) ≤ cherry ✓, grape(3) > cherry ✗,
--   Cherry(10) = cherry at s1 ✓
-- Array docs: [apple,cherry](4) has apple ≤ cherry ✓, [banana,date](5) has banana ≤ cherry ✓,
--   [grape,kiwi](6) all > cherry ✗, [1,cherry](7) has 1 (non-string) ✓
-- Other: [](8), null(9)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_array_coll", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_array_coll", "filter": { "a": { "$not": { "$gt": "cherry" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 27b: $ne "cherry" with array docs
-- $ne excludes docs where ANY element equals "cherry" at s1.
-- cherry(2) ✗, Cherry(10) ✗ (case-equiv), [apple,cherry](4) ✗ (contains cherry),
-- [1,cherry](7) ✗ (contains cherry)
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_array_coll", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_array_coll", "filter": { "a": { "$ne": "cherry" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 27c: Overlapping negations with arrays
-- $not $gt "cherry" AND $not $lt "banana"  →  banana ≤ a ≤ cherry
-- Scalar: apple(1) < banana ✗, cherry(2) ✓, grape(3) > cherry ✗, Cherry(10) ✓
-- Arrays: [apple,cherry](4) — cherry ≤ cherry but apple < banana → depends on semantics
-- [banana,date](5) — banana ≥ banana ✓ AND date > cherry → depends on semantics
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_array_coll", "filter": { "$and": [ { "a": { "$not": { "$gt": "cherry" } } }, { "a": { "$not": { "$lt": "banana" } } } ] }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

RESET documentdb.max_non_ordered_term_scan_threshold;


-- =============================================================================
-- Section 28: $in/$nin — ordered scan NOT supported with collation
-- =============================================================================
-- $in and $nin should use the collation index for filtering but NOT for
-- providing sort order. EXPLAIN should show scanType: regular (not an ordered
-- scan) on the Custom Scan node when sorting by the collated field.

-- 28.1: $in with sort on collated field "a" ascending — no ordered scan
-- Index used for filtering, separate Sort node for ordering
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "banana", "cherry"] } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "banana", "cherry"] } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28.2: $in with sort on collated field descending — no ordered scan
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "date"] } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "date"] } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28.3: $nin with sort on collated field ascending — no ordered scan
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$nin": ["apple", "cherry"] } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$nin": ["apple", "cherry"] } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28.4: $nin with sort on collated field descending — no ordered scan
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$nin": ["banana"] } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$nin": ["banana"] } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28.5: $in on compound with sort on both keys — no ordered scan
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$in": ["apple", "cherry"] } }, "sort": { "a": 1, "b": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_comp_pos_neg", "filter": { "a": { "$in": ["apple", "cherry"] } }, "sort": { "a": 1, "b": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28.6: $in with sort on _id (non-collated) — should work normally
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "banana"] } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_not_intervals", "filter": { "a": { "$in": ["apple", "banana"] } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


-- =============================================================================
-- Section 28: $elemMatch with ordered scan + collation
-- =============================================================================

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 1, "a": ["Apple", "banana", "Cherry"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 2, "a": ["apple", "BANANA", "cherry"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 3, "a": ["Dog", "elephant", "FOX"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 4, "a": [42, "apple", null]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 5, "a": []}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 6, "a": ["cherry", "CHERRY", "Cherry"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 7, "a": [null, "banana"]}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 8, "a": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 9, "other": "value"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_elemmatch_coll', '{"_id": 10, "a": ["grape"]}', NULL);

-- Ascending index
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_elemmatch_coll",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_ord_em_asc_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

-- Descending index
SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_elemmatch_coll",
    "indexes": [{
      "key": { "a": -1 },
      "name": "idx_ord_em_desc_s1",
      "collation": { "locale": "en", "strength": 1 }
    }]
  }',
  TRUE
);

SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET enable_seqscan TO OFF;

-- 28a: $elemMatch $eq "apple" with matching collation + sort {_id: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "apple" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "apple" } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28b: $elemMatch $eq "apple" + sort by collated field {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "apple" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "apple" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28c: $elemMatch range + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lte": "cherry" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lte": "cherry" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28d: $elemMatch $eq + descending sort {a: -1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "cherry" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "cherry" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28e: $elemMatch $gt (open upper bound) + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gt": "cherry" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gt": "cherry" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28f: $elemMatch $lt (open lower bound) + sort {a: -1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$lt": "banana" } } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$lt": "banana" } } }, "sort": { "a": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28g: $elemMatch with $not $gt + sort {_id: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$not": { "$gt": "cherry" } } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$not": { "$gt": "cherry" } } } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28h: $elemMatch $ne + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$ne": "apple" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$ne": "apple" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28i: $elemMatch with mismatched collation + sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "apple" } } }, "sort": { "a": 1 }, "collation": { "locale": "de", "strength": 1 } }')
$cmd$);

-- 28j: $elemMatch with non-string value + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": 42 } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": 42 } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28k: $elemMatch on all-case-variants + sort to verify tie ordering
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$eq": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28l: $elemMatch $exists: true + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$exists": true } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$exists": true } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28m: $elemMatch $type: "string" + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$type": "string" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$type": "string" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28n: $elemMatch $not: {$eq: "apple"} + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$not": { "$eq": "apple" } } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$not": { "$eq": "apple" } } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28o: $elemMatch three-way ($gt + $lt + $ne) + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gt": "apple", "$lt": "fox", "$ne": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gt": "apple", "$lt": "fox", "$ne": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28p: $elemMatch empty range + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lt": "banana" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lt": "banana" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28q: $elemMatch point range + sort {a: -1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lte": "banana" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$gte": "banana", "$lte": "banana" } } }, "sort": { "a": -1, "_id": -1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- 28r: $elemMatch $type + $gte + sort {a: 1}
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$type": "string", "$gte": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_elemmatch_coll", "filter": { "a": { "$elemMatch": { "$type": "string", "$gte": "cherry" } } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

RESET documentdb.max_non_ordered_term_scan_threshold;


-- ===== Section 29: ORDER BY pushdown with numericOrdering ======
SET documentdb.enableExtendedExplainPlans TO on;
SET enable_seqscan TO OFF;
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SET documentdb.enableOrderByIndexTerm TO on;
SET documentdb.forceUseIndexIfAvailable TO on;

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_numeric',
  FORMAT('{"_id": %s, "a": "%s"}', g.idx, g.a)::documentdb_core.bson, NULL)
FROM (VALUES
  (1, 'item20'), (2, 'item3'), (3, 'item11'),
  (4, 'item1'), (5, 'item100'), (6, 'item2')
) AS g(idx, a);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_orderby_numeric",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_orderby_numeric_en_num",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

ANALYZE;

-- 29a: ASC sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29b: DESC sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": -1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": -1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29c: top-N sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "limit": 3, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "limit": 3, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29d: locale mismatch retains a separate Sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "fr", "numericOrdering": true } }')
$cmd$);

-- 29e: numericOrdering mismatch retains a separate Sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "en" } }')
$cmd$);

-- 29f: uncollated query against numericOrdering index retains a separate Sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_numeric", "filter": {}, "sort": { "a": 1 } }')
$cmd$);

-- 29y: aggregation pipeline $sort + $skip + $limit with matching numericOrdering collation
SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_numeric", "pipeline": [ { "$sort": { "a": 1 } }, { "$skip": 2 }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_numeric", "pipeline": [ { "$sort": { "a": 1 } }, { "$skip": 2 }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29z: aggregation pipeline $sort + $limit with matching numericOrdering collation
SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_numeric", "pipeline": [ { "$sort": { "a": 1 } }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_numeric", "pipeline": [ { "$sort": { "a": 1 } }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_filter',
  FORMAT('{"_id": %s, "a": "%s", "tag": "%s"}', g.idx, g.a, g.tag)::documentdb_core.bson, NULL)
FROM (VALUES
  (1, 'item20', 'tag1'), (2, 'item3', 'tag2'), (3, 'item11', 'tag3'),
  (4, 'item1', 'tag4'), (5, 'item100', 'tag5'), (6, 'item2', 'tag6'),
  (10, 'item12', 'tag10'), (11, 'item10', 'tag11'), (12, 'item4', 'tag12')
) AS g(idx, a, tag);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_filter', '{"_id": 7, "tag": "missing-a"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_filter', '{"_id": 8, "a": 42, "tag": "number-a"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_filter', '{"_id": 9, "a": null, "tag": "null-a"}', NULL);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_orderby_filter",
    "indexes": [{
      "key": { "a": 1 },
      "name": "idx_orderby_filter_en_num",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

ANALYZE;

-- 29g: $exists true + sort on collated field
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$exists": true } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$exists": true } }, "sort": { "a": 1, "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29h: $type string + reverse sort on collated field
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$type": "string" } }, "sort": { "a": -1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$type": "string" } }, "sort": { "a": -1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29i: equality filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$eq": "item3" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$eq": "item3" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29j: greater-than filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gt": "item10" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gt": "item10" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29k: less-than filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$lt": "item10" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$lt": "item10" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29l: bounded range filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gte": "item3", "$lte": "item20" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gte": "item3", "$lte": "item20" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29m: not-equal filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$ne": "item3" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$ne": "item3" } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29n: negated comparison filter + sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$not": { "$gt": "item20" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$not": { "$gt": "item20" } } }, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29o: filter on collated field + sort on _id
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gt": "item10" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_filter", "filter": { "a": { "$gt": "item10" } }, "sort": { "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29x: aggregation pipeline $match + $sort + $project with matching numericOrdering collation
SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_filter", "pipeline": [ { "$match": { "a": { "$gte": "item3" } } }, { "$sort": { "a": 1 } }, { "$project": { "_id": 0, "a": 1 } }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ordered_db', '{ "aggregate": "ord_orderby_filter", "pipeline": [ { "$match": { "a": { "$gte": "item3" } } }, { "$sort": { "a": 1 } }, { "$project": { "_id": 0, "a": 1 } }, { "$limit": 3 } ], "cursor": {}, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_compound',
  FORMAT('{"_id": %s, "a": "%s", "b": "%s"}', g.idx, g.a, g.b)::documentdb_core.bson, NULL)
FROM (VALUES
  (1, 'item1', 'sub20'), (2, 'item2', 'sub3'), (3, 'item2', 'sub11'),
  (4, 'item10', 'sub10'), (5, 'item10', 'sub2'), (6, 'item3', 'sub2')
) AS g(idx, a, b);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_orderby_compound",
    "indexes": [{
      "key": { "a": 1, "b": 1 },
      "name": "idx_orderby_compound_en_num",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

ANALYZE;

-- 29p: compound sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_compound", "filter": {}, "sort": { "a": 1, "b": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_compound", "filter": {}, "sort": { "a": 1, "b": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29q: equality on leading compound key + sort on secondary numeric string key
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_compound", "filter": { "a": "item10" }, "sort": { "b": 1, "_id": 1 }, "limit": 4, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_compound", "filter": { "a": "item10" }, "sort": { "b": 1, "_id": 1 }, "limit": 4, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_mixed',
  FORMAT('{"_id": %s, "a": "%s", "b": "%s"}', g.idx, g.a, g.b)::documentdb_core.bson, NULL)
FROM (VALUES
  (1, 'item1', 'sub20'), (2, 'item2', 'sub3'), (3, 'item2', 'sub11'),
  (4, 'item10', 'sub10'), (5, 'item10', 'sub2'), (6, 'item3', 'sub2')
) AS g(idx, a, b);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_orderby_mixed",
    "indexes": [{
      "key": { "a": 1, "b": -1 },
      "name": "idx_orderby_mixed_en_num",
      "collation": { "locale": "en", "numericOrdering": true }
    }]
  }',
  TRUE
);

ANALYZE;

-- 29r: mixed-direction compound sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_mixed", "filter": {}, "sort": { "a": 1, "b": -1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_mixed", "filter": {}, "sort": { "a": 1, "b": -1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29s: reverse mixed-direction compound sort with matching numericOrdering collation
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_mixed", "filter": {}, "sort": { "a": -1, "b": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_mixed", "filter": {}, "sort": { "a": -1, "b": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29t: mixed-direction mismatch retains a separate Sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_mixed", "filter": {}, "sort": { "a": 1, "b": 1, "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_id',
  FORMAT('{"_id": "%s", "a": %s}', g.id, g.a)::documentdb_core.bson, NULL)
FROM (VALUES
  ('item1', 1), ('item10', 2), ('item2', 3),
  ('item20', 4), ('item3', 5), ('item30', 6)
) AS g(id, a);

ANALYZE;

-- 29u: _id sort without collation baseline
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_id", "filter": {}, "sort": { "_id": 1 } }')
$cmd$);

-- 29v: _id sort with collation does not use _id order
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_id", "filter": {}, "sort": { "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29w: _id equality filter + collated _id sort
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_id", "filter": { "_id": "item2" }, "sort": { "_id": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

SELECT documentdb_api.insert_one('ord_coll_ordered_db','ord_orderby_samefield',
  FORMAT('{"_id": %s, "a": "%s"}', g.idx, g.a)::documentdb_core.bson, NULL)
FROM (VALUES
  (1, 'item20'), (2, 'item3'), (3, 'item11'),
  (4, 'item1'), (5, 'item100'), (6, 'item2')
) AS g(idx, a);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
  'ord_coll_ordered_db',
  '{
    "createIndexes": "ord_orderby_samefield",
    "indexes": [
      {
        "key": { "a": 1 },
        "name": "idx_orderby_samefield_en_num",
        "collation": { "locale": "en", "numericOrdering": true }
      },
      {
        "key": { "a": 1 },
        "name": "idx_orderby_samefield_fr_num",
        "collation": { "locale": "fr", "numericOrdering": true }
      },
      {
        "key": { "a": 1 },
        "name": "idx_orderby_samefield_simple"
      }
    ]
  }',
  TRUE
);

SELECT
  (ci.index_spec).index_name,
  documentdb_api_internal.index_spec_as_bson(ci.index_spec, for_get_indexes=>true) AS index_spec,
  ci.index_is_valid
FROM documentdb_api_catalog.collection_indexes ci
JOIN documentdb_api_catalog.collections c ON c.collection_id = ci.collection_id
WHERE c.database_name = 'ord_coll_ordered_db'
  AND c.collection_name = 'ord_orderby_samefield'
  AND (ci.index_spec).index_name LIKE 'idx_orderby_samefield%'
ORDER BY (ci.index_spec).index_name;

ANALYZE;

-- 29aa: same field has three indexes; no hint picks matching numericOrdering index
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29ab: matching hint on the same field preserves ordered output
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_en_num", "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_en_num", "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29ac: locale-specific hint on the same field uses the matching collated index
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_fr_num", "collation": { "locale": "fr", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_fr_num", "collation": { "locale": "fr", "numericOrdering": true } }')
$cmd$);

-- 29ad: uncollated hint on the same field uses the simple index
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_simple" }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_simple" }')
$cmd$);

-- 29ae: wrong collation hint still returns correct order via a separate Sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_fr_num", "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_fr_num", "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29af: collated query with simple hint still returns correct order via a separate Sort
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_simple", "collation": { "locale": "en", "numericOrdering": true } }');
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_orderby_samefield", "filter": {}, "sort": { "a": 1 }, "hint": "idx_orderby_samefield_simple", "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29ag: a collated group cannot stream from a simple index. "item02" and
-- "item2" compare equal with numericOrdering but are separated in binary index
-- order, so omitting the Sort would split one logical group into two.

SELECT documentdb_api.insert_one(
  'ord_coll_ordered_db',
  'ord_orderby_samefield',
  '{ "_id": 7, "a": "item02" }'
);

SELECT document FROM bson_aggregation_pipeline(
  'ord_coll_ordered_db',
  '{ "aggregate": "ord_orderby_samefield",
     "pipeline": [
       { "$group": { "_id": "$a", "count": { "$sum": 1 } } },
       { "$sort": { "_id": 1 } }
     ],
     "hint": "idx_orderby_samefield_simple",
     "collation": { "locale": "en", "numericOrdering": true } }'
);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_pipeline(
      'ord_coll_ordered_db',
      '{ "aggregate": "ord_orderby_samefield",
         "pipeline": [
           { "$group": { "_id": "$a", "count": { "$sum": 1 } } },
           { "$sort": { "_id": 1 } }
         ],
         "hint": "idx_orderby_samefield_simple",
         "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);

-- 29ah: the matching collated index can provide the group ordering directly.
SELECT document FROM bson_aggregation_pipeline(
  'ord_coll_ordered_db',
  '{ "aggregate": "ord_orderby_samefield",
     "pipeline": [
       { "$group": { "_id": "$a", "count": { "$sum": 1 } } },
       { "$sort": { "_id": 1 } }
     ],
     "hint": "idx_orderby_samefield_en_num",
     "collation": { "locale": "en", "numericOrdering": true } }'
);
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF)
    SELECT document FROM bson_aggregation_pipeline(
      'ord_coll_ordered_db',
      '{ "aggregate": "ord_orderby_samefield",
         "pipeline": [
           { "$group": { "_id": "$a", "count": { "$sum": 1 } } },
           { "$sort": { "_id": 1 } }
         ],
         "hint": "idx_orderby_samefield_en_num",
         "collation": { "locale": "en", "numericOrdering": true } }')
$cmd$);


-- ============================================================
-- Section 30: index-only scan under collation on collation-aware
-- ordered indexes led by _id and by country.
-- A covered $count needs only indexed columns, so it resolves to
-- an Index Only Scan even under collation; a find that returns the
-- document needs the heap, so it stays an Index Scan.
-- ============================================================

-- distinct (byte-wise) string _id values including case variants so a
-- strength-1 collation index treats "cat"/"Cat"/"CAT" as equal
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "cat", "country": "usa", "seq": 1 }');
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "Cat", "country": "USA", "seq": 2 }');
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "CAT", "country": "Usa", "seq": 3 }');
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "dog", "country": "brazil", "seq": 4 }');
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "Dog", "country": "Brazil", "seq": 5 }');
SELECT documentdb_api.insert_one('ord_coll_ios_db', 'ios_coll', '{ "_id": "bird", "country": "mexico", "seq": 6 }');

-- A trailing key keeps this as an explicitly creatable compound index while
-- preserving collation-aware bounds on the leading _id key.
SELECT documentdb_api_internal.create_indexes_non_concurrently('ord_coll_ios_db', '{ "createIndexes": "ios_coll", "indexes": [ { "key": { "_id": 1, "seq": 1 }, "storageEngine": { "enableOrderedIndex": true }, "collation": { "locale": "en", "strength": 1 }, "name": "ios_id_seq_en_s1" }] }', true);

-- the ordered collation index rebuilds ios_coll onto a new backing table; disable
-- autovacuum and freeze it so the index-only scans below stay deterministic
ALTER TABLE documentdb_data.documents_8129 SET (autovacuum_enabled = off);
VACUUM (ANALYZE ON, FREEZE ON) documentdb_data.documents_8129;

SET enable_bitmapscan TO off;

-- covered $count with equality on _id under collation => Index Only Scan
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "_id": "cat" } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "_id": "cat" } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }');

-- count command with equality on _id under collation => Index Only Scan
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "_id": "cat" }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "_id": "cat" }, "collation": { "locale": "en", "strength": 1 } }');

-- covered $count with a range on _id under collation => Index Only Scan
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "_id": { "$gte": "cat" } } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "_id": { "$gte": "cat" } } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }');

-- count command with a range on _id under collation => Index Only Scan
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "_id": { "$gte": "cat" } }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "_id": { "$gte": "cat" } }, "collation": { "locale": "en", "strength": 1 } }');

-- returning the document needs the heap, so it stays an Index Scan (not IOS)
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "_id": "dog" }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "_id": "dog" }, "collation": { "locale": "en", "strength": 1 } }');

-- the index-only scan honors enable_indexonlyscan
SET enable_indexonlyscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "_id": { "$gte": "cat" } } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
RESET enable_indexonlyscan;

-- compound collation-aware ordered index (country, _id): covered $count on the
-- leading field resolves to an Index Only Scan under collation
SELECT documentdb_api_internal.create_indexes_non_concurrently('ord_coll_ios_db', '{ "createIndexes": "ios_coll", "indexes": [ { "key": { "country": 1, "_id": 1 }, "storageEngine": { "enableOrderedIndex": true }, "collation": { "locale": "en", "strength": 1 }, "name": "ios_country_id_en_s1" }] }', true);

VACUUM (ANALYZE ON, FREEZE ON) documentdb_data.documents_8129;

SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa" } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa" } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }');

-- count command on the leading compound key under collation => Index Only Scan
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "country": "usa" }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_count('ord_coll_ios_db', '{ "count": "ios_coll", "query": { "country": "usa" }, "collation": { "locale": "en", "strength": 1 } }');

SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": { "$gte": "brazil" } } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": { "$gte": "brazil" } } }, { "$count": "count" } ], "collation": { "locale": "en", "strength": 1 } }');

-- ==== Projection blocks IOS with _id range + collated country ====
SET documentdb.enable_support_function_id_pushdown TO on;
SET documentdb.enableIndexOnlyScanForFindProject TO on;

-- Collation-equivalent values can share one index entry, so each projected
-- value must come from its heap row.
-- _id $gt + collated country, projection on country + _id
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$gt": "bird" } }, "projection": { "country": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$gt": "bird" } }, "projection": { "country": 1, "_id": 1 }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- _id $gte with collated match ("CAT" >= "cat" at strength 1), projection on _id
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$gte": "CAT" } }, "projection": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$gte": "CAT" } }, "projection": { "_id": 1 }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- _id $lt + collated country, projection on country + _id
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "brazil", "_id": { "$lt": "dog" } }, "projection": { "country": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "brazil", "_id": { "$lt": "dog" } }, "projection": { "country": 1, "_id": 1 }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- A covered $count does not return index values and can still use IOS.
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa", "_id": { "$gte": "cat" } } }, { "$count": "n" } ], "cursor": {}, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa", "_id": { "$gte": "cat" } } }, { "$count": "n" } ], "cursor": {}, "collation": { "locale": "en", "strength": 1 } }');

-- _id $in + collated country, projection on country + _id
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$in": ["cat", "dog"] } }, "projection": { "country": 1, "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "country": "usa", "_id": { "$in": ["cat", "dog"] } }, "projection": { "country": 1, "_id": 1 }, "sort": { "_id": 1 }, "collation": { "locale": "en", "strength": 1 } }');

-- Field-consuming aggregate targets also require the stored row values.

SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa" } }, { "$group": { "_id": null, "value": { "$first": "$country" } } } ], "hint": "ios_country_id_en_s1", "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa" } }, { "$group": { "_id": null, "value": { "$last": "$country" } } } ], "hint": "ios_country_id_en_s1", "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_pipeline('ord_coll_ios_db', '{ "aggregate": "ios_coll", "pipeline": [ { "$match": { "country": "usa" } }, { "$group": { "_id": "$country", "count": { "$sum": 1 } } } ], "hint": "ios_country_id_en_s1", "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);


-- The index, rather than the query, determines whether values can be reconstructed.
SELECT documentdb_api_internal.create_indexes_non_concurrently('ord_coll_ios_db', '{ "createIndexes": "ios_coll", "indexes": [ { "key": { "seq": 1, "country": 1 }, "storageEngine": { "enableOrderedIndex": true }, "collation": { "locale": "en", "strength": 1 }, "name": "ios_seq_country_en_s1" }, { "key": { "seq": 1, "country": 1 }, "storageEngine": { "enableOrderedIndex": true }, "name": "ios_seq_country_simple" } ] }', true);
VACUUM (ANALYZE ON, FREEZE ON) documentdb_data.documents_8129;

-- A collation-free numeric predicate cannot safely project from a collated index.
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "seq": { "$gte": 1 } }, "projection": { "country": 1, "_id": 0 }, "hint": "ios_seq_country_en_s1" }') $$, p_ignore_heap_fetches => true);

-- A collated query can still project numeric-filtered values from a simple index.
SELECT documentdb_test_helpers.run_explain_and_trim($$ EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, VERBOSE ON, TIMING OFF, SUMMARY OFF) SELECT document FROM bson_aggregation_find('ord_coll_ios_db', '{ "find": "ios_coll", "filter": { "seq": { "$gte": 1 } }, "projection": { "country": 1, "_id": 0 }, "hint": "ios_seq_country_simple", "collation": { "locale": "en", "strength": 1 } }') $$, p_ignore_heap_fetches => true);

-- ===== Section 31: explicit simple uses binary index paths ======
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'simple_coll', '{"_id": "apple", "a": "apple", "b": 2}');
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'simple_coll', '{"_id": "banana", "a": "banana", "b": 1}');
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'simple_coll', '{"_id": "APPLE", "a": "APPLE", "b": 3}');
SELECT documentdb_api_internal.create_indexes_non_concurrently('ord_coll_ordered_db',
  '{ "createIndexes": "simple_coll", "indexes": [
    { "key": {"a": 1, "b": 1}, "name": "simpleidx", "collation": {"locale": "simple"} }
  ] }', TRUE);

SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": "apple"}, "collation": {"locale": "simple"} }')
$cmd$);
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": "apple"}, "collation": {"locale": "simple"} }');

-- Binary $in prefixes may merge per-value ordered scans for a suffix sort.
SET documentdb.enable_merge_sort_for_in_prefix TO on;
SET enable_sort TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": {"$in": ["apple", "banana"]}}, "sort": {"b": 1}, "collation": {"locale": "simple"} }')
$cmd$);
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": {"$in": ["apple", "banana"]}}, "sort": {"b": 1}, "collation": {"locale": "simple"} }');

-- simple is discarded from both the query and the index spec, so this is an
-- ordinary uncollated query and the index gate permits the index.
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": {"$in": ["apple", "banana"]}}, "sort": {"b": 1}, "collation": {"locale": "simple"} }')
$cmd$);
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;

-- A non-binary $in must retain the runtime sort and case-insensitive matches.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": {"$in": ["apple", "banana"]}}, "sort": {"b": 1}, "collation": {"locale": "en", "strength": 1} }')
$cmd$);
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"a": {"$in": ["apple", "banana"]}}, "sort": {"b": 1}, "collation": {"locale": "en", "strength": 1} }');
RESET enable_sort;
RESET documentdb.enable_merge_sort_for_in_prefix;

-- The _id point-lookup optimization applies, since simple leaves no collation.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"_id": "apple"}, "collation": {"locale": "simple"} }')
$cmd$);
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "simple_coll", "filter": {"_id": "apple"}, "collation": {"locale": "simple"} }');
SELECT documentdb_api.drop_collection('ord_coll_ordered_db', 'simple_coll');

RESET enable_bitmapscan;

-- ===== Section: update candidate selection order by pushdown ==========
-- Filler rows make the ordered index scan the cheaper plan.
RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.forceUseIndexIfAvailable;
SET enable_seqscan TO off;
SET enable_bitmapscan TO off;

SELECT documentdb_api_internal.create_indexes_non_concurrently('ord_coll_upd_db',
  '{ "createIndexes": "upd_coll", "indexes": [ { "key": { "name": 1 }, "name": "upd_name_en_s1", "collation": { "locale": "en", "strength": 1 } } ] }', TRUE);
SELECT documentdb_api.insert_one('ord_coll_upd_db', 'upd_coll', '{"_id": 1, "name": "apple"}', NULL);
SELECT documentdb_api.insert_one('ord_coll_upd_db', 'upd_coll', '{"_id": 2, "name": "Banana"}', NULL);
SELECT COUNT(*) FROM (SELECT documentdb_api.insert_one('ord_coll_upd_db', 'upd_coll', FORMAT('{"_id": %s, "name": "filler%s"}', i, i)::documentdb_core.bson, NULL) FROM generate_series(3, 200) i) filler;
SELECT collection_id AS upd_coll_id, format('ANALYZE documentdb_data.documents_%s;', collection_id) AS upd_analyze FROM documentdb_api_catalog.collections WHERE database_name = 'ord_coll_upd_db' AND collection_name = 'upd_coll' \gset
:upd_analyze

-- Ascending: Order By on the index scan, no Sort node.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF, VERBOSE ON)
SELECT document FROM bson_aggregation_update('ord_coll_upd_db',
  '{ "update": "upd_coll", "updates": [ { "q": { "name": { "$gte": "a" } }, "u": { "$set": { "picked": true } }, "sort": { "name": 1 }, "multi": false, "collation": { "locale": "en", "strength": 1 } } ] }')
$cmd$);

-- Descending: same, through the reverse index term function.
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
EXPLAIN (COSTS OFF, VERBOSE ON)
SELECT document FROM bson_aggregation_update('ord_coll_upd_db',
  '{ "update": "upd_coll", "updates": [ { "q": { "name": { "$gte": "a" } }, "u": { "$set": { "picked": true } }, "sort": { "name": -1 }, "multi": false, "collation": { "locale": "en", "strength": 1 } } ] }')
$cmd$);

-- Control: the prior form, without the index term ordering and the full scan
-- qual, still sorts at runtime.
SELECT documentdb_test_helpers.run_explain_and_trim(format($cmd$
EXPLAIN (COSTS OFF, VERBOSE ON) SELECT ctid, object_id, document, tableoid FROM documentdb_data.documents_%1$s WHERE shard_key_value = %1$s AND documentdb_api_internal.bson_query_match(document, '{ "name": { "$gte": "a" } }'::documentdb_core.bson, '{}'::documentdb_core.bson, 'en-u-ks-level1'::text) ORDER BY documentdb_api_internal.bson_orderby(document, '{ "name": 1 }'::documentdb_core.bson, 'en-u-ks-level1'::text) USING OPERATOR(documentdb_api_internal.<<<) LIMIT 1 FOR UPDATE
$cmd$, :upd_coll_id));

-- The update command picks the same document the ordering implies.
BEGIN;
SELECT documentdb_api.update('ord_coll_upd_db', '{ "update": "upd_coll", "updates": [ { "q": { "name": { "$gte": "a" } }, "u": { "$set": { "picked": true } }, "sort": { "name": 1 }, "multi": false, "collation": { "locale": "en", "strength": 1 } } ] }');
SELECT document FROM bson_aggregation_find('ord_coll_upd_db', '{ "find": "upd_coll", "filter": { "picked": true } }');
ROLLBACK;

BEGIN;
SELECT documentdb_api.update('ord_coll_upd_db', '{ "update": "upd_coll", "updates": [ { "q": { "name": { "$gte": "a" } }, "u": { "$set": { "picked": true } }, "sort": { "name": -1 }, "multi": false, "collation": { "locale": "en", "strength": 1 } } ] }');
SELECT document FROM bson_aggregation_find('ord_coll_upd_db', '{ "find": "upd_coll", "filter": { "picked": true } }');
ROLLBACK;

SELECT documentdb_api.drop_collection('ord_coll_upd_db', 'upd_coll');
RESET enable_bitmapscan;

RESET documentdb.max_non_ordered_term_scan_threshold;
RESET documentdb.enableOrderByIndexTerm;
RESET documentdb.forceUseIndexIfAvailable;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_seqscan;


DROP SCHEMA collation_ordered_test_schema CASCADE;

-- ===== Section: inherited collation dynamic cursor continuation ======
-- Seed the immutable default directly in the catalog because collection
-- creation does not yet accept it. The dynamic continuation must retain and
-- apply that collation.
SET documentdb.enableDynamicCursors TO on;
SET documentdb.enable_dynamic_cursor_with_skiplimit TO on;

UPDATE documentdb_api_catalog.collections
SET options = '{ "collation": { "locale": "en", "numericOrdering": true } }'
WHERE database_name = 'ord_coll_ordered_db'
  AND collection_name = 'ord_numord_true';
SELECT documentdb_api_internal.invalidate_collection_cache();

CREATE TEMP TABLE inherited_collation_limit AS
SELECT cursorpage, continuation, persistconnection
FROM find_cursor_first_page(
    'ord_coll_ordered_db',
    '{ "find": "ord_numord_true", "sort": { "item": 1 }, "hint": "item_numord_true_idx", "limit": 4, "batchSize": 2 }',
    81004);
SELECT bson_dollar_project(
           cursorpage, '{ "cursor.firstBatch._id": 1 }') AS first_page,
       persistconnection,
       continuation::text::jsonb ? 'cl' AS has_collation,
       continuation::text::jsonb ? 'qd' AS dynamic_streaming,
       bson_dollar_project(
           continuation, '{ "dc.type": 1, "lim": 1 }') AS continuation_flags
FROM inherited_collation_limit;

-- Supported commands cannot remove the immutable default. This catalog-only
-- fault makes metadata re-resolution binary so continuation must use cl.
UPDATE documentdb_api_catalog.collections
SET options = '{}'
WHERE database_name = 'ord_coll_ordered_db'
  AND collection_name = 'ord_numord_true';
SELECT documentdb_api_internal.invalidate_collection_cache();
SELECT bson_dollar_project(
           cursorpage, '{ "cursor.nextBatch._id": 1 }') AS second_page,
       continuation IS NULL AS exhausted
FROM cursor_get_more(
    'ord_coll_ordered_db',
    '{ "getMore": { "$numberLong": "81004" }, "collection": "ord_numord_true", "batchSize": 2 }',
    (SELECT continuation FROM inherited_collation_limit));
DROP TABLE inherited_collation_limit;

-- Restore the catalog state that preceded this test-only setup.
UPDATE documentdb_api_catalog.collections
SET options = '{}'
WHERE database_name = 'ord_coll_ordered_db'
  AND collection_name = 'ord_numord_true';
SELECT documentdb_api_internal.invalidate_collection_cache();

RESET documentdb.enable_dynamic_cursor_with_skiplimit;
RESET documentdb.enableDynamicCursors;

-- Collated $in point bounds must follow index order without a command sort.
-- The outer SQL ordering only stabilizes regression output.
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_membership', value::bson, NULL)
FROM (VALUES
    ('{ "_id": 40, "a": "short", "b": 0 }'),
    ('{ "_id": 41, "a": "SHORT", "b": 1 }'),
    ('{ "_id": 42, "a": "zzz", "b": 2 }'),
    ('{ "_id": 43, "b": 3 }'),
    ('{ "_id": 44, "a": ["short", "zzz"], "b": 4 }'),
    ('{ "_id": 45, "a": "abc", "b": 5 }')
) AS documents(value);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'ord_coll_ordered_db',
    '{
        "createIndexes": "ord_membership",
        "indexes": [{
            "key": { "a": 1, "b": 1 },
            "name": "membership_ascending",
            "collation": { "locale": "en", "strength": 1 },
            "enableCompositeTerm": true
        }, {
            "key": { "a": -1, "b": 1 },
            "name": "membership_descending",
            "collation": { "locale": "en", "strength": 1 },
            "enableCompositeTerm": true
        }, {
            "key": { "a": 1, "b": 1 },
            "name": "membership_simple",
            "collation": { "locale": "simple" },
            "enableCompositeTerm": true
        }]
    }',
    TRUE);

SET enable_seqscan TO off;
SET enable_indexscan TO on;
SET enable_bitmapscan TO on;
SET documentdb.enableExtendedExplainPlans TO on;
SET documentdb.max_non_ordered_term_scan_threshold TO 500;

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;

SET documentdb.max_non_ordered_term_scan_threshold TO 1;

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_ascending", "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_descending", "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

-- The ordered simple-collation path must retain binary $in bound ordering.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "hint": "membership_simple" }')
) AS query_result
ORDER BY document::text;

-- Two absent values still select the ordered path without producing a match.
SELECT count(*) AS matching_documents
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["no-match", "never"] } }, "hint": "membership_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result;
SELECT count(*) AS matching_documents
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["no-match", "never"] } }, "hint": "membership_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result;

SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": "short" } }, "hint": "membership_ascending", "collation": { "locale": "en", "strength": 1 } }');

-- Scalar-only data keeps the same-field range intersection on the index path.
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_membership_scalar', value::bson, NULL)
FROM (VALUES
    ('{ "_id": 40, "a": "short", "b": 0 }'),
    ('{ "_id": 41, "a": "SHORT", "b": 1 }'),
    ('{ "_id": 42, "a": "zzz", "b": 2 }'),
    ('{ "_id": 43, "b": 3 }'),
    ('{ "_id": 45, "a": "abc", "b": 5 }')
) AS documents(value);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'ord_coll_ordered_db',
    '{
        "createIndexes": "ord_membership_scalar",
        "indexes": [{
            "key": { "a": 1, "b": 1 },
            "name": "membership_scalar_ascending",
            "collation": { "locale": "en", "strength": 1 },
            "enableCompositeTerm": true
        }, {
            "key": { "a": -1, "b": 1 },
            "name": "membership_scalar_descending",
            "collation": { "locale": "en", "strength": 1 },
            "enableCompositeTerm": true
        }]
    }',
    TRUE);

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "hint": "membership_scalar_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "hint": "membership_scalar_ascending", "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "hint": "membership_scalar_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "hint": "membership_scalar_descending", "collation": { "locale": "en", "strength": 1 } }')
$cmd$);

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$gte": "w" } }] }, "hint": "membership_scalar_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$gte": "w" } }] }, "hint": "membership_scalar_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;

-- Disabling multi-range skip advancement must preserve the same intersection.
SET documentdb.enable_ordered_saop_multi_range_skip_advance TO off;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$gte": "w" } }] }, "hint": "membership_scalar_ascending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "hint": "membership_scalar_descending", "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
RESET documentdb.enable_ordered_saop_multi_range_skip_advance;

-- Standard permutations must intersect the point and range in index order.
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_membership_scalar', value::bson, NULL)
FROM (VALUES
    ('{ "_id": 46, "a": "a", "b": 6 }'),
    ('{ "_id": 47, "a": "b", "b": 7 }'),
    ('{ "_id": 48, "a": "Z", "b": 8 }'),
    ('{ "_id": 49, "a": "z", "b": 9 }')
) AS documents(value);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'ord_coll_ordered_db',
    '{
        "createIndexes": "ord_membership_scalar",
        "indexes": [{
            "key": { "a": 1, "b": 1 },
            "name": "raw_bounds_collated",
            "collation": { "locale": "en", "strength": 2 },
            "enableCompositeTerm": true
        }, {
            "key": { "a": 1, "b": 1 },
            "name": "raw_bounds_simple",
            "collation": { "locale": "simple" },
            "enableCompositeTerm": true
        }, {
            "key": { "$**": 1 },
            "name": "raw_bounds_wildcard",
            "collation": { "locale": "en", "strength": 2 },
            "enableOrderedIndex": true
        }]
    }',
    TRUE);

SET documentdb.max_non_ordered_term_scan_threshold TO 500;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["Z", "b"] } }, { "a": { "$gte": "a" } }] }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["Z", "b"] } }, { "a": { "$gte": "a" } }] }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

-- A simple index keeps binary extrema for the same predicates.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["Z", "b"] } }, { "a": { "$gte": "a" } }] }, "hint": "raw_bounds_simple" }')
) AS query_result
ORDER BY document::text;

-- Distinct raw endpoints that compare equal form a collated point bound.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "z" } }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "z" } }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

-- Advancing the second path reuses a collated-equal first-path prefix.
SET documentdb.max_non_ordered_term_scan_threshold TO 1;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "zzzz" }, "b": { "$in": [8, 9] } }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "zzzz" }, "b": { "$in": [8, 9] } }, "hint": "raw_bounds_collated", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);
SET documentdb.max_non_ordered_term_scan_threshold TO 500;

-- Wildcard bounds for the same path must keep the tighter collated lower bound.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$gte": "a" } }, { "a": { "$gte": "Z" } }] }, "hint": "raw_bounds_wildcard", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$gte": "a" } }, { "a": { "$gte": "Z" } }] }, "hint": "raw_bounds_wildcard", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

-- Partial $elemMatch merges combine a single range with the remaining points.
SELECT documentdb_api.insert_one('ord_coll_ordered_db', 'ord_membership_array', value::bson, NULL)
FROM (VALUES
    ('{ "_id": 50, "a": ["a", "Z"], "b": 0 }'),
    ('{ "_id": 51, "a": ["b"], "b": 1 }'),
    ('{ "_id": 52, "a": ["z"], "b": 2 }'),
    ('{ "_id": 53, "a": ["a"], "b": 3 }')
) AS documents(value);

SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'ord_coll_ordered_db',
    '{
        "createIndexes": "ord_membership_array",
        "indexes": [{
            "key": { "a": 1, "b": 1 },
            "name": "raw_bounds_array",
            "collation": { "locale": "en", "strength": 2 },
            "enableCompositeTerm": true
        }]
    }',
    TRUE);

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$in": ["Z", "b"], "$gte": "a" } } }, "hint": "raw_bounds_array", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$in": ["Z", "b"], "$gte": "a" } } }, "hint": "raw_bounds_array", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

SET documentdb.max_non_ordered_term_scan_threshold TO 1;

-- Ordered variable bounds classify inclusive collated-equal endpoints as a point.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$gte": "Z", "$lte": "z" } }, "b": { "$in": [0, 2] } }, "hint": "raw_bounds_array", "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT documentdb_test_helpers.run_explain_and_trim($cmd$
    EXPLAIN (COSTS OFF, ANALYZE ON, SUMMARY OFF, TIMING OFF, BUFFERS OFF) SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$gte": "Z", "$lte": "z" } }, "b": { "$in": [0, 2] } }, "hint": "raw_bounds_array", "collation": { "locale": "en", "strength": 2 } }')
$cmd$);

SET enable_seqscan TO on;
SET enable_indexscan TO off;
SET enable_bitmapscan TO off;

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } }, "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["\u0301short", "zzz"] } } }')
) AS query_result
ORDER BY document::text;
SELECT count(*) AS matching_documents
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": ["no-match", "never"] } }, "collation": { "locale": "en", "strength": 1 } }')
) AS query_result;
SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership", "filter": { "a": { "$in": "short" } }, "collation": { "locale": "en", "strength": 1 } }');

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$lte": "w" } }] }, "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["\u0301short", "zzz"] } }, { "a": { "$gte": "w" } }] }, "collation": { "locale": "en", "strength": 1 } }')
) AS query_result
ORDER BY document::text;

-- Sequential scans must agree with all three collated index paths.
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$in": ["Z", "b"] } }, { "a": { "$gte": "a" } }] }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "$and": [{ "a": { "$gte": "a" } }, { "a": { "$gte": "Z" } }] }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$in": ["Z", "b"], "$gte": "a" } } }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;

SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "z" } }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_scalar", "filter": { "a": { "$gte": "Z", "$lte": "zzzz" }, "b": { "$in": [8, 9] } }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;
SELECT document::text AS document
FROM (
    SELECT document FROM bson_aggregation_find('ord_coll_ordered_db', '{ "find": "ord_membership_array", "filter": { "a": { "$elemMatch": { "$gte": "Z", "$lte": "z" } }, "b": { "$in": [0, 2] } }, "collation": { "locale": "en", "strength": 2 } }')
) AS query_result
ORDER BY document::text;

RESET enable_seqscan;
RESET enable_indexscan;
RESET enable_bitmapscan;
RESET documentdb.enableExtendedExplainPlans;
RESET documentdb.max_non_ordered_term_scan_threshold;

RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb.defaultUseCompositeOpClass;
RESET documentdb_core.enableCollation;
