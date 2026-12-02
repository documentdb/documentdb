-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal,public;

-- Only workers are eligible for placement, including the shared sharded cases.
SELECT shouldhaveshards AS coordinator_had_shards FROM pg_dist_node
WHERE groupid = 0 AND noderole = 'primary' \gset
SELECT citus_set_node_property(nodename, nodeport, 'shouldhaveshards', false)
FROM pg_dist_node WHERE groupid = 0 AND noderole = 'primary';
SELECT bool_and(groupid <> 0) AS remote_placement_only
FROM pg_dist_node WHERE shouldhaveshards AND noderole = 'primary';

-- Collation must also be enabled in the remote worker sessions.
SELECT bool_and(success) FROM run_command_on_all_nodes(
    $cmd$ALTER SYSTEM SET documentdb_core.enableCollation = 'on'$cmd$);
SELECT bool_and(success) FROM run_command_on_all_nodes($cmd$SELECT pg_reload_conf()$cmd$);
CALL documentdb_distributed_test_helpers.wait_for_command_result_on_all_nodes(
    'SHOW documentdb_core.enableCollation', 'on');

\i sql/commands_delete_worker_plan_cache.sql

SET documentdb.enable_delete_worker_plan_cache TO ON;
SELECT documentdb_api.insert('delete_plan_cache', '{"insert":"remote","documents":[
    {"_id":1,"zero":0},{"_id":2,"zero":0},{"_id":3,"zero":0},
    {"_id":4,"zero":0},{"_id":5,"zero":0},{"_id":6,"zero":0}
]}');
SELECT bool_and(p.groupid <> 0) AS collection_is_remote
FROM documentdb_api_catalog.collections c
JOIN pg_dist_shard s ON s.logicalrelid = ('documentdb_data.documents_' || c.collection_id)::regclass
JOIN pg_dist_placement p ON p.shardid = s.shardid AND p.shardstate = 1
WHERE c.database_name = 'delete_plan_cache' AND c.collection_name = 'remote';

PREPARE remote_delete(bson, bsonsequence, text) AS
    SELECT * FROM documentdb_api.delete('delete_plan_cache', $1, $2, $3);

-- The remote unsharded path dispatches the whole batch, including a sequence.
BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO OFF;
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":1},"limit":1},{"q":{"_id":2},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":3},"limit":1},{"q":{"_id":999},"limit":0}]}', NULL);
SELECT documentdb_api.find_and_modify('delete_plan_cache', '{"findAndModify":"remote","query":{"_id":4},"remove":true,"fields":{"zero":0}}');
EXECUTE remote_delete('{"delete":"remote","deletes":[{"q":{"_id":5},"limit":0}]}', NULL, NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'remote') ORDER BY object_id;
ROLLBACK;

BEGIN;
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":1},"limit":1},{"q":{"_id":2},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":3},"limit":1},{"q":{"_id":999},"limit":0}]}', NULL);
SELECT documentdb_api.find_and_modify('delete_plan_cache', '{"findAndModify":"remote","query":{"_id":4},"remove":true,"fields":{"zero":0}}');
EXECUTE remote_delete('{"delete":"remote","deletes":[{"q":{"_id":5},"limit":0}]}', NULL, NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'remote') ORDER BY object_id;
ROLLBACK;

BEGIN;
SET LOCAL plan_cache_mode TO force_custom_plan;
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":1},"limit":1},{"q":{"_id":2},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":3},"limit":1},{"q":{"_id":4},"limit":1}]}', NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'remote') ORDER BY object_id;
ROLLBACK;

-- The cached remote dispatch must also survive forced generic planning.
-- The uncached remote path retains its existing generic-plan limitation.
BEGIN;
SET LOCAL plan_cache_mode TO force_generic_plan;
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":1},"limit":1},{"q":{"_id":2},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":3},"limit":1},{"q":{"_id":4},"limit":1}]}', NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'remote') ORDER BY object_id;
ROLLBACK;

-- Ordered and unordered worker failures must not poison subsequent executions.
BEGIN;
EXECUTE remote_delete('{"delete":"remote","ordered":true}', '{"":[{"q":{"_id":1},"limit":1},{"q":{"_id":2,"$expr":{"$eq":[{"$divide":[1,"$zero"]},1]}},"limit":1},{"q":{"_id":3},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote","ordered":false}', '{"":[{"q":{"_id":4},"limit":1},{"q":{"_id":2,"$expr":{"$eq":[{"$divide":[1,"$zero"]},1]}},"limit":1},{"q":{"_id":5},"limit":1}]}', NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":6},"limit":1}]}', NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'remote') ORDER BY object_id;
ROLLBACK;

-- A worker still returns exactly one result after the collection becomes empty.
EXECUTE remote_delete('{"delete":"remote","deletes":[{"q":{},"limit":0}]}', NULL, NULL);
EXECUTE remote_delete('{"delete":"remote"}', '{"":[{"q":{"_id":1},"limit":1},{"q":{},"limit":0}]}', NULL);
SELECT count(*) FROM documentdb_api.collection('delete_plan_cache', 'remote');
DEALLOCATE remote_delete;
SELECT documentdb_api.drop_collection('delete_plan_cache', 'remote');
RESET documentdb.enable_delete_worker_plan_cache;
SELECT bool_and(success) FROM run_command_on_all_nodes(
    $cmd$ALTER SYSTEM RESET documentdb_core.enableCollation$cmd$);
SELECT bool_and(success) FROM run_command_on_all_nodes($cmd$SELECT pg_reload_conf()$cmd$);

-- Later tests in the schedule place collections on the coordinator.
SELECT citus_set_node_property(nodename, nodeport, 'shouldhaveshards', :'coordinator_had_shards'::boolean)
FROM pg_dist_node WHERE groupid = 0 AND noderole = 'primary';
