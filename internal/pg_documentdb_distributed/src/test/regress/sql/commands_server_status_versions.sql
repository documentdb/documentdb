-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api, documentdb_core, documentdb_api_catalog;
SET documentdb.next_collection_id TO 9050400;
SET documentdb.next_collection_index_id TO 9050400;
SET citus.next_shard_id TO 90504000;

\set additional_info '{"host":"status-host","version":"8.0.0","process":"mongod","pid":{"$numberLong":"42"},"uptime":{"$numberDouble":"12.345"},"uptimeMillis":{"$numberLong":"12345"},"uptimeEstimate":{"$numberLong":"12"},"localTime":{"$date":{"$numberLong":"1700000000000"}}}'

-- The augmentation hook must report the initialized version stored in metadata.
SELECT bson_get_value_text(
    documentdb_api.server_status('{"serverStatus":1,"documentdb":true}', :'additional_info'),
    'documentdb.initializedVersion') =
    bson_get_value_text(metadata, 'initialized_version') AS initialized_version_matches_metadata
FROM documentdb_api_distributed.documentdb_cluster_data;
