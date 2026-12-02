-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal,public;
SET citus.next_shard_id TO 981000000;
SET documentdb.next_collection_id TO 9810000;
SET documentdb.next_collection_index_id TO 9810000;
SET documentdb_core.enableCollation TO ON;

SELECT documentdb_api.insert('delete_plan_cache', '{"insert":"sharded","documents":[
    {"_id":1,"sk":1,"label":"ALPHA","zero":0},
    {"_id":2,"sk":2,"label":"beta","zero":0},
    {"_id":3,"sk":3,"label":"ALPHA","zero":0},
    {"_id":4,"sk":4,"label":"beta","zero":0},
    {"_id":5,"sk":5,"label":"ALPHA","rank":10,"zero":0},
    {"_id":6,"sk":5,"label":"alpha","rank":2,"zero":0},
    {"_id":7,"sk":7,"label":"keep","zero":0},
    {"_id":8,"sk":8,"label":"keep","zero":0}
]}');
SELECT documentdb_api.shard_collection('delete_plan_cache', 'sharded', '{"sk":"hashed"}', false);
SELECT documentdb_api.create_collection('delete_plan_cache', 'empty');
SELECT documentdb_api.shard_collection('delete_plan_cache', 'empty', '{"sk":"hashed"}', false);

-- The same statement is reused with different routing hashes and command specs.
-- Repeat the scenario from identical documents under each cache/plan mode.
SET citus.enable_ddl_propagation TO OFF;
CREATE FUNCTION pg_temp.delete_plan_cache_scenario()
RETURNS TABLE(step integer, result bson) LANGUAGE plpgsql AS $function$
DECLARE
    command bson;
BEGIN
    FOR step, command IN
        SELECT ordinal, spec::bson FROM (VALUES
            (1, '{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1},{"q":{"sk":2,"_id":999},"limit":1}]}'),
            (2, '{"delete":"sharded","deletes":[{"q":{"_id":3},"limit":1}]}'),
            (3, '{"delete":"sharded","let":{"target":4},"deletes":[{"q":{"sk":4,"$expr":{"$eq":["$_id","$$target"]}},"limit":1}]}'),
            (4, '{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1},{"q":{"_id":3},"limit":1}]}'),
            (5, '{"delete":"empty","deletes":[{"q":{"sk":999},"limit":1}]}')
        ) AS commands(ordinal, spec) ORDER BY ordinal
    LOOP
        SELECT p_result INTO result FROM documentdb_api.delete('delete_plan_cache', command);
        RETURN NEXT;
    END LOOP;
    step := 6;
    SELECT p_result INTO result FROM documentdb_api.find_and_modify('delete_plan_cache',
        '{"findAndModify":"sharded","query":{"sk":5},"remove":true,"sort":{"rank":1},"fields":{"_id":1,"rank":1}}');
    RETURN NEXT;
    step := 7;
    SELECT p_result INTO result FROM documentdb_api.delete('delete_plan_cache',
        '{"delete":"sharded","deletes":[{"q":{"sk":5,"label":"alpha"},"limit":1,"collation":{"locale":"en","strength":2}}]}');
    RETURN NEXT;
END;
$function$;
RESET citus.enable_ddl_propagation;

BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO OFF;
SELECT * FROM pg_temp.delete_plan_cache_scenario();
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

-- With default plan_cache_mode the cached dispatch uses custom plans for the first
-- executions and the generic plan afterwards; each must still reach its own shard.
-- This runs before any other cached dispatch so the plan starts fresh.
BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO ON;
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":2},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":3},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":4},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":5},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":5},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":7},"limit":1}]}');
SELECT documentdb_api.delete('delete_plan_cache', '{"delete":"sharded","deletes":[{"q":{"sk":8},"limit":1}]}');
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO ON;
SELECT * FROM pg_temp.delete_plan_cache_scenario();
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO ON;
SET LOCAL plan_cache_mode TO force_custom_plan;
SELECT * FROM pg_temp.delete_plan_cache_scenario();
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

BEGIN;
SET LOCAL documentdb.enable_delete_worker_plan_cache TO ON;
SET LOCAL plan_cache_mode TO force_generic_plan;
-- A generic worker plan checks the collation filter row by row, emitting a
-- notice per row; the row count depends on suite planner settings.
SET LOCAL client_min_messages TO WARNING;
SELECT * FROM pg_temp.delete_plan_cache_scenario();
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

SET documentdb.enable_delete_worker_plan_cache TO ON;
PREPARE cached_delete(bson, bsonsequence, text) AS
    SELECT * FROM documentdb_api.delete('delete_plan_cache', $1, $2, $3);

-- Retry IDs must remain execution parameters, not values retained from a plan.
BEGIN;
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":5},"limit":1}]}', NULL, 'delete-plan-cache-1');
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":5},"limit":1}]}', NULL, 'delete-plan-cache-1');
SELECT count(*) FROM documentdb_api.collection('delete_plan_cache', 'sharded') WHERE document @@ '{"sk":5}';
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":5},"limit":1}]}', NULL, 'delete-plan-cache-2');
SELECT count(*) FROM documentdb_api.collection('delete_plan_cache', 'sharded') WHERE document @@ '{"sk":5}';
ROLLBACK;

-- Division uses a document field, so the error occurs during worker execution.
BEGIN;
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1},{"q":{"sk":2,"$expr":{"$eq":[{"$divide":[1,"$zero"]},1]}},"limit":1},{"q":{"sk":3},"limit":1}],"ordered":true}', NULL, NULL);
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":7},"limit":1}]}', NULL, NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

BEGIN;
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1},{"q":{"sk":2,"$expr":{"$eq":[{"$divide":[1,"$zero"]},1]}},"limit":1},{"q":{"sk":3},"limit":1}],"ordered":false}', NULL, NULL);
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":8},"limit":1}]}', NULL, NULL);
SELECT object_id FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
ROLLBACK;

-- Toggle the flag on a populated cache, and isolate plans by collection.
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":7},"limit":1}]}', NULL, NULL);
SET documentdb.enable_delete_worker_plan_cache TO OFF;
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":8},"limit":1}]}', NULL, NULL);
SET documentdb.enable_delete_worker_plan_cache TO ON;
EXECUTE cached_delete('{"delete":"empty","deletes":[{"q":{"sk":1},"limit":1}]}', NULL, NULL);
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1}]}', NULL, NULL);
SELECT document FROM documentdb_api.collection('delete_plan_cache', 'sharded') ORDER BY object_id;
SELECT documentdb_api.drop_collection('delete_plan_cache', 'sharded');
SELECT documentdb_api.insert_one('delete_plan_cache', 'sharded', '{"_id":91,"sk":91,"fresh":true}');
SELECT documentdb_api.shard_collection('delete_plan_cache', 'sharded', '{"sk":"hashed"}', false);
EXECUTE cached_delete('{"delete":"sharded","deletes":[{"q":{"sk":1},"limit":1},{"q":{"sk":91},"limit":1}]}', NULL, NULL);
SELECT count(*) FROM documentdb_api.collection('delete_plan_cache', 'sharded');

DEALLOCATE cached_delete;
SELECT documentdb_api.drop_collection('delete_plan_cache', 'sharded');
SELECT documentdb_api.drop_collection('delete_plan_cache', 'empty');
DROP FUNCTION pg_temp.delete_plan_cache_scenario();
RESET documentdb.enable_delete_worker_plan_cache;
RESET documentdb_core.enableCollation;
