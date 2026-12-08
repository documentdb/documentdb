-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core, documentdb_api, documentdb_api_catalog;
SET citus.next_shard_id TO 280200000;
SET documentdb.next_collection_id TO 28020000;
SET documentdb.next_collection_index_id TO 28020000;
SET documentdb_core.enableCollation TO on;
SET documentdb.enable_collation_with_create_collection TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SET documentdb.enable_collated_unique_indexes TO on;
SET documentdb.enable_composite_unique_optional_key TO on;
SET documentdb.alternate_index_handler_name TO 'extended_rum';

-- Both collection placement modes must create one logical collated _id_ index.
SET documentdb.enableNativeColocation TO off;
SELECT documentdb_api.create_collection_view('collated_creation_dist',
    '{"create":"legacy","collation":{"locale":"en","strength":2}}');
SET documentdb.enableNativeColocation TO on;
SELECT documentdb_api.create_collection_with_options('collated_creation_native_dist', 'native',
    '{"collation":{"locale":"fr","strength":1}}');
SELECT collection_name, partmethod,
    (SELECT count(*) FROM documentdb_api_catalog.collection_indexes i
        WHERE i.collection_id = c.collection_id) AS logical_indexes
FROM documentdb_api_catalog.collections c
JOIN pg_dist_partition p ON p.logicalrelid =
    ('documentdb_data.documents_' || c.collection_id)::regclass
WHERE database_name IN ('collated_creation_dist','collated_creation_native_dist')
    AND collection_name IN ('legacy','native')
ORDER BY collection_name;

-- Both placement modes enforce case and accent equivalence, including hinted matches.
SELECT documentdb_api.insert_one('collated_creation_dist', 'legacy', '{"_id":"Alpha"}');
SELECT documentdb_api.insert_one('collated_creation_dist', 'legacy', '{"_id":"ALPHA"}');
SELECT documentdb_api.insert_one('collated_creation_native_dist', 'native', '{"_id":"Cafe"}');
SELECT documentdb_api.insert_one('collated_creation_native_dist', 'native', '{"_id":"CAF\u00c9"}');
SELECT documentdb_api.compact(
    '{"compact":"legacy","$db":"collated_creation_dist","mode":"updateStats"}');
SELECT documentdb_api.compact(
    '{"compact":"native","$db":"collated_creation_native_dist","mode":"updateStats"}');
SET enable_seqscan TO off;
SELECT document FROM bson_aggregation_find('collated_creation_dist',
    '{"find":"legacy","filter":{"_id":"ALPHA"},"hint":"_id_"}');
SELECT document FROM bson_aggregation_find('collated_creation_native_dist',
    '{"find":"native","filter":{"_id":"caf\u00e9"},"hint":"_id_"}');
RESET enable_seqscan;
SELECT cursorpage FROM documentdb_api.list_indexes_cursor_first_page(
    'collated_creation_native_dist', '{"listIndexes":"native"}');
SELECT documentdb_api.validate('collated_creation_dist', '{"validate":"legacy"}');
SELECT documentdb_api.validate('collated_creation_native_dist', '{"validate":"native"}');
SELECT document FROM bson_aggregation_pipeline(
    'collated_creation_native_dist', '{"aggregate":"native","pipeline":[{"$indexStats":{}},{"$count":"logical_indexes"}]}');
-- An omitted default keeps binary identifier uniqueness.
SELECT documentdb_api.create_collection('collated_creation_dist', 'binary');
SELECT documentdb_api.insert_one('collated_creation_dist', 'binary', '{"_id":"Alpha"}');
SELECT documentdb_api.insert_one('collated_creation_dist', 'binary', '{"_id":"ALPHA"}');
SELECT documentdb_api.drop_collection('collated_creation_dist', 'legacy');
SELECT documentdb_api.drop_collection('collated_creation_native_dist', 'native');
SELECT documentdb_api.drop_collection('collated_creation_dist', 'binary');
RESET documentdb.alternate_index_handler_name;
RESET documentdb.enableNativeColocation;
