-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;
SET documentdb.next_collection_id TO 49600;
SET documentdb.next_collection_index_id TO 49600;

-- Sanity-check that the physical sparse opclass option round-trips through
-- pg_attribute.attoptions when the test configuration is enabled.

SELECT NOT EXISTS (
    SELECT FROM pg_settings
    WHERE name = 'documentdb.enable_physical_sparse_indexes'
) AS is_hidden;

-- The test configuration defaults to off, so logical sparse indexes keep the old
-- physical format.
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'sparse_options',
    '{"createIndexes":"gate_off","indexes":[{"key":{"a":1},"name":"a_1","sparse":true,"enableOrderedIndex":true}]}',
    true) \gset
SELECT collection_id AS gate_off_collection_id
FROM documentdb_api_catalog.collections
WHERE database_name = 'sparse_options' AND collection_name = 'gate_off' \gset
SELECT COALESCE('sp=true' = ANY(attr.attoptions), false) AS is_physically_sparse
FROM pg_index
JOIN pg_class ON pg_class.oid = pg_index.indexrelid
JOIN pg_attribute attr ON attr.attrelid = pg_index.indexrelid
    AND attr.attnum = 1
WHERE indrelid =
      ('documentdb_data.documents_' || :'gate_off_collection_id')::regclass
  AND relname LIKE 'documents_rum_index%';

SET documentdb.enable_physical_sparse_indexes TO on;

-- Explicitly enabling the test configuration persists the option on sparse
-- indexes, but leaves non-sparse indexes unchanged.
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'sparse_options',
    '{"createIndexes":"gate_on","indexes":[
        {"key":{"a":1},"name":"a_1","sparse":true,"enableOrderedIndex":true},
        {"key":{"a":1,"b":1},"name":"a_1_b_1","sparse":true,"enableOrderedIndex":true},
        {"key":{"c":1},"name":"c_1","enableOrderedIndex":true}
    ]}',
    true) \gset
SELECT collection_id AS gate_on_collection_id
FROM documentdb_api_catalog.collections
WHERE database_name = 'sparse_options' AND collection_name = 'gate_on' \gset
SELECT relname,
       COALESCE('sp=true' = ANY(attr.attoptions), false) AS is_physically_sparse
FROM pg_index
JOIN pg_class ON pg_class.oid = pg_index.indexrelid
JOIN pg_attribute attr ON attr.attrelid = pg_index.indexrelid
    AND attr.attnum = 1
WHERE indrelid =
      ('documentdb_data.documents_' || :'gate_on_collection_id')::regclass
  AND relname LIKE 'documents_rum_index%'
ORDER BY relname;

RESET documentdb.enable_physical_sparse_indexes;
