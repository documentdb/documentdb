-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal,public;
SET citus.next_shard_id TO 267103000;
SET documentdb.next_collection_id TO 26710300;
SET documentdb.next_collection_index_id TO 26710300;
SET documentdb_core.enableCollation TO ON;
SET documentdb.skipFailOnCollation TO OFF;
SET citus.propagate_set_commands TO 'local';
SET citus.max_cached_conns_per_worker TO 0;
SET client_min_messages TO warning;
SET documentdb.enableSchemaValidation TO ON;
SET documentdb.enableBypassDocumentValidation TO ON;

SELECT documentdb_api.create_collection('update_one_ast_remote', 'remote');
CALL documentdb_distributed_test_helpers.place_collection_on_node('update_one_ast_remote', 'remote', 1);
SELECT documentdb_api.create_collection('update_one_ast_remote', 'sharded');
SELECT documentdb_api.shard_collection('update_one_ast_remote', 'sharded', '{"tenant":"hashed"}', false);
SELECT documentdb_api.create_collection_view('update_one_ast_remote', '{"create":"validated","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"strict","validationAction":"error"}');
CALL documentdb_distributed_test_helpers.place_collection_on_node('update_one_ast_remote', 'validated', 1);
SELECT documentdb_api.create_collection_view('update_one_ast_remote', '{"create":"validated_sharded","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"strict","validationAction":"error"}');
SELECT documentdb_api.shard_collection('update_one_ast_remote', 'validated_sharded', '{"tenant":"hashed"}', false);
SELECT documentdb_api.create_collection_view('update_one_ast_remote', '{"create":"moderate_sharded","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"moderate","validationAction":"error"}');
SELECT documentdb_api.shard_collection('update_one_ast_remote', 'moderate_sharded', '{"tenant":"hashed"}', false);
SELECT c.collection_name, bool_or(p.groupid <> 0) AS has_remote_placement
FROM documentdb_api_catalog.collections c
JOIN pg_dist_shard s ON s.logicalrelid = ('documentdb_data.documents_' || c.collection_id)::regclass
JOIN pg_dist_placement p ON p.shardid = s.shardid AND p.shardstate = 1
WHERE c.database_name = 'update_one_ast_remote'
  AND c.collection_name IN ('remote', 'sharded', 'validated', 'validated_sharded', 'moderate_sharded')
GROUP BY c.collection_name ORDER BY c.collection_name;

CREATE TEMP TABLE remote_update_one_cases (
    seq int PRIMARY KEY, label text, target text, command bson,
    matched int, modified int, selected_id int, fails bool DEFAULT false
);
INSERT INTO remote_update_one_cases VALUES
 (1, 'remote residual match', 'remote', '{"update":"remote","updates":[{"q":{"_id":1,"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (2, 'remote residual rejection', 'remote', '{"update":"remote","updates":[{"q":{"_id":1,"group":"missing"},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, false),
 (3, 'remote no-op', 'remote', '{"update":"remote","updates":[{"q":{"value":10},"u":{"$set":{"value":10}}}]}', 1, 0, NULL, false),
 (4, 'remote protected ID', 'remote', '{"update":"remote","updates":[{"q":{"_id":1},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (5, 'remote let pipeline', 'remote', '{"update":"remote","let":{"wanted":10,"increment":2},"updates":[{"q":{"$expr":{"$eq":["$value","$$wanted"]}},"u":[{"$set":{"value":{"$add":["$value","$$increment"]}}}]}]}', 1, 1, NULL, false),
 (6, 'remote positional collation', 'remote', '{"update":"remote","updates":[{"q":{"value":10,"items.label":"CAT"},"u":{"$inc":{"items.$.qty":5}},"collation":{"locale":"en","strength":2}}]}', 1, 1, NULL, false),
 (7, 'targeted general predicate', 'sharded', '{"update":"sharded","updates":[{"q":{"tenant":1,"value":10},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (8, 'targeted ID with residual', 'sharded', '{"update":"sharded","updates":[{"q":{"tenant":1,"_id":1,"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (9, 'scatter ID with residual', 'sharded', '{"update":"sharded","updates":[{"q":{"_id":1,"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (10, 'scatter residual rejection', 'sharded', '{"update":"sharded","updates":[{"q":{"_id":1,"group":"missing"},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, false),
 (11, 'shard key move', 'sharded', '{"update":"sharded","updates":[{"q":{"tenant":1,"_id":1,"group":"x"},"u":{"$set":{"tenant":99}}}]}', 1, 1, NULL, false),
 (12, 'targeted upsert', 'sharded', '{"update":"sharded","updates":[{"q":{"tenant":99,"value":99},"u":{"$set":{"_id":4}},"upsert":true}]}', 1, 0, NULL, false),
 (13, 'remote sorted old', 'remote', '{"findAndModify":"remote","query":{"group":"x"},"sort":{"value":-1},"update":{"$inc":{"value":1}}}', NULL, NULL, 2, false),
 (14, 'remote sorted collated new', 'remote', '{"findAndModify":"remote","query":{"group":"x"},"sort":{"label":1,"value":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2},"fields":{"_id":1,"value":1}}', NULL, NULL, 2, false),
 (15, 'targeted sorted collated new', 'sharded', '{"findAndModify":"sharded","query":{"tenant":1,"group":"x"},"sort":{"label":-1,"value":1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2},"fields":{"_id":1,"value":1}}', NULL, NULL, 1, false),
 (16, 'remote batch visibility', 'remote', '{"update":"remote","updates":[{"q":{"value":10},"u":{"$set":{"seen":true}}},{"q":{"seen":true},"u":{"$inc":{"value":1}}}]}', 2, 2, NULL, false),
 (17, 'remote schema valid', 'validated', '{"update":"validated","updates":[{"q":{"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (18, 'remote schema invalid', 'validated', '{"update":"validated","updates":[{"q":{"group":"x"},"u":{"$set":{"value":"invalid"}}}]}', 0, 0, NULL, true),
 (19, 'remote schema bypass', 'validated', '{"update":"validated","bypassDocumentValidation":true,"updates":[{"q":{"group":"x"},"u":{"$set":{"value":"bypassed"}}}]}', 1, 1, NULL, false),
 (20, 'schema targeted valid', 'validated_sharded', '{"update":"validated_sharded","updates":[{"q":{"tenant":1,"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (21, 'schema scatter mixed ID invalid', 'validated_sharded', '{"update":"validated_sharded","updates":[{"q":{"_id":1,"group":"x"},"u":{"$set":{"value":"invalid"}}}]}', 0, 0, NULL, true),
 (22, 'moderate invalid to invalid', 'moderate_sharded', '{"update":"moderate_sharded","updates":[{"q":{"tenant":2,"group":"y"},"u":{"$set":{"value":"still invalid"}}}]}', 1, 1, NULL, false),
 (23, 'remote schema sorted invalid', 'validated', '{"findAndModify":"validated","query":{"group":"x"},"sort":{"value":-1},"update":{"$set":{"value":"invalid"}}}', NULL, NULL, 2, true),
 (24, 'schema targeted sorted valid', 'validated_sharded', '{"findAndModify":"validated_sharded","query":{"tenant":1,"group":"x"},"sort":{"value":-1},"update":{"$inc":{"value":1}},"new":true}', NULL, NULL, 2, false);

CREATE TEMP TABLE remote_update_one_results (
    pass text, seq int, response text, failure text, documents text[], PRIMARY KEY(pass, seq)
);
BEGIN;
SET LOCAL citus.enable_ddl_propagation TO OFF;
CREATE FUNCTION pg_temp.run_remote_update_one_cases(pass_name text) RETURNS int
LANGUAGE plpgsql AS $$
DECLARE c record; response bson; succeeded bool; failure text; before_docs text[]; after_docs text[];
BEGIN
    FOR c IN SELECT * FROM remote_update_one_cases ORDER BY seq LOOP
        PERFORM documentdb_api.delete('update_one_ast_remote',
            format('{"delete":"%s","deletes":[{"q":{},"limit":0}]}', c.target)::bson);
        PERFORM documentdb_api.insert('update_one_ast_remote', format(
            '{"insert":"%s","bypassDocumentValidation":true,"documents":[
             {"_id":1,"tenant":1,"group":"x","label":"Cat","value":10,"items":[{"label":"Cat","qty":1}]},
             {"_id":2,"tenant":1,"group":"x","label":"cat","value":20,"items":[]},
             {"_id":3,"tenant":2,"group":"y","label":"dog","value":%s,"items":[]}]}',
            c.target, CASE WHEN c.target = 'moderate_sharded' THEN '"invalid"' ELSE '30' END)::bson);
        SELECT array_agg(document::text ORDER BY object_id) INTO before_docs
        FROM documentdb_api.collection('update_one_ast_remote', c.target);
        response := NULL;
        succeeded := NULL;
        failure := NULL;
        BEGIN
            IF c.selected_id IS NULL THEN
                SELECT p_result, p_success INTO response, succeeded
                FROM documentdb_api.update('update_one_ast_remote', c.command);
            ELSE
                SELECT p_result, p_success INTO response, succeeded
                FROM documentdb_api.find_and_modify('update_one_ast_remote', c.command);
            END IF;
        EXCEPTION WHEN OTHERS THEN
            failure := SQLSTATE || ': ' || SQLERRM;
        END;
        IF c.fails IS DISTINCT FROM (failure IS NOT NULL OR succeeded IS NOT TRUE) THEN
            RAISE EXCEPTION 'Unexpected outcome for %: %, %', c.label, response, failure;
        END IF;
        IF c.fails AND position('Document failed validation' IN
               COALESCE(failure, bson_get_value_text(response, 'writeErrors'), '')) = 0 THEN
            RAISE EXCEPTION 'Expected validation failure for %: %, %', c.label, response, failure;
        END IF;
        IF c.selected_id IS NULL AND
           (bson_get_value_text(response, 'n')::int IS DISTINCT FROM c.matched OR
            bson_get_value_text(response, 'nModified')::int IS DISTINCT FROM c.modified) THEN
            RAISE EXCEPTION 'Unexpected counts for %: %', c.label, response;
        END IF;
        IF c.selected_id IS NOT NULL AND NOT c.fails AND
           (response @@ format('{"value._id":%s}', c.selected_id)::bson) IS NOT TRUE THEN
            RAISE EXCEPTION 'Wrong candidate for %: %', c.label, response;
        END IF;
        SELECT array_agg(document::text ORDER BY object_id) INTO after_docs
        FROM documentdb_api.collection('update_one_ast_remote', c.target);
        IF (c.fails OR (c.modified = 0 AND c.seq <> 12)) AND before_docs IS DISTINCT FROM after_docs THEN
            RAISE EXCEPTION 'Unexpected document changes for %', c.label;
        END IF;
        INSERT INTO remote_update_one_results VALUES(pass_name, c.seq, response::text, failure, after_docs);
    END LOOP;
    RETURN (SELECT count(*)::int FROM remote_update_one_cases);
END;
$$;
CREATE FUNCTION pg_temp.configure_update_one_workers(enabled bool) RETURNS bool LANGUAGE SQL AS $$
    SELECT bool_and(success) FROM run_command_on_workers(format(
        'SET LOCAL citus.enable_ddl_propagation TO OFF;
         ALTER DATABASE postgres SET documentdb.enable_update_query_ast = %L;
         ALTER DATABASE postgres SET documentdb_core.enableCollation = on;',
        enabled));
$$;
COMMIT;

PREPARE remote_update_one_prepared(text) AS SELECT pg_temp.run_remote_update_one_cases($1);
SELECT pg_temp.configure_update_one_workers(false);
BEGIN;
SET LOCAL documentdb.enable_update_query_ast TO OFF;
EXECUTE remote_update_one_prepared('legacy');
COMMIT;
SELECT pg_temp.configure_update_one_workers(true);
BEGIN;
SET LOCAL documentdb.enable_update_query_ast TO ON;
SELECT bool_and(success AND result = 'on') AS worker_ast_enabled
FROM run_command_on_workers('SHOW documentdb.enable_update_query_ast');
EXECUTE remote_update_one_prepared('native');
COMMIT;
SELECT pg_temp.configure_update_one_workers(false);
BEGIN;
SET LOCAL documentdb.enable_update_query_ast TO OFF;
EXECUTE remote_update_one_prepared('legacy_again');
COMMIT;

DO $$
BEGIN
    IF (SELECT count(*) FROM remote_update_one_results) <> 3 * (SELECT count(*) FROM remote_update_one_cases)
       OR EXISTS (
           SELECT 1 FROM remote_update_one_results a JOIN remote_update_one_results b USING(seq)
           WHERE a.pass = 'legacy' AND b.pass <> 'legacy' AND
                 ROW(a.response, a.failure, a.documents) IS DISTINCT FROM ROW(b.response, b.failure, b.documents)
       ) THEN
        RAISE EXCEPTION 'Remote single-update AST parity failed';
    END IF;
END;
$$;
SELECT c.label, bool_and(ROW(a.response, a.failure, a.documents) IS NOT DISTINCT FROM
                        ROW(b.response, b.failure, b.documents)) AS exact_parity
FROM remote_update_one_cases c JOIN remote_update_one_results a USING(seq)
JOIN remote_update_one_results b USING(seq)
WHERE a.pass = 'legacy' AND b.pass <> 'legacy'
GROUP BY c.seq, c.label ORDER BY c.seq;
SELECT c.label, r.response, r.documents
FROM remote_update_one_cases c JOIN remote_update_one_results r USING(seq)
WHERE r.pass = 'native' AND c.seq IN (11, 12, 14, 15) ORDER BY c.seq;
SELECT c.label, COALESCE(r.failure, r.response) AS outcome
FROM remote_update_one_cases c JOIN remote_update_one_results r USING(seq)
WHERE r.pass = 'native' AND c.seq >= 17 ORDER BY c.seq;
DEALLOCATE remote_update_one_prepared;
SELECT bool_and(success) FROM run_command_on_workers(
    'SET LOCAL citus.enable_ddl_propagation TO OFF;
     ALTER DATABASE postgres RESET documentdb.enable_update_query_ast;
     ALTER DATABASE postgres RESET documentdb_core.enableCollation;');
SELECT documentdb_api.drop_database('update_one_ast_remote');
RESET documentdb_core.enableCollation;
RESET documentdb.skipFailOnCollation;
RESET documentdb.enableSchemaValidation;
RESET documentdb.enableBypassDocumentValidation;
RESET client_min_messages;
