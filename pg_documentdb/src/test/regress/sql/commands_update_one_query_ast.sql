-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET documentdb.next_collection_id TO 26710200;
SET documentdb.next_collection_index_id TO 26710200;
SET documentdb_core.enableCollation TO ON;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO ON;
SET documentdb.defaultUseCompositeOpClass TO ON;
SET documentdb.skipFailOnCollation TO OFF;
SET client_min_messages TO warning;
SET documentdb.enable_support_function_id_pushdown TO OFF;
SET documentdb.enableSchemaValidation TO ON;
SET documentdb.enableBypassDocumentValidation TO ON;
SHOW documentdb.enable_update_query_ast;

SELECT documentdb_api.create_collection('update_one_ast', 'plain');
SELECT documentdb_api.create_collection_view('update_one_ast', '{"create":"described","enableUpdateDescription":true}');
SELECT documentdb_api.create_collection('update_one_ast', 'indexed');
SELECT documentdb_api.create_collection_view('update_one_ast', '{"create":"strict","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"strict","validationAction":"error"}');
SELECT documentdb_api.create_collection_view('update_one_ast', '{"create":"moderate","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"moderate","validationAction":"error"}');
SELECT documentdb_api.create_collection_view('update_one_ast', '{"create":"strict_invalid","validator":{"$jsonSchema":{"properties":{"value":{"bsonType":"int"}}}},"validationLevel":"strict","validationAction":"error"}');
SELECT documentdb_api_internal.create_indexes_non_concurrently('update_one_ast',
    '{"createIndexes":"indexed","indexes":[{"key":{"label":1,"value":-1},"name":"label_value","collation":{"locale":"en","strength":2}}]}', true);

CREATE TEMP TABLE update_one_cases (
    seq int PRIMARY KEY, label text, target text, command bson,
    matched int, modified int, selected_id int, fails bool DEFAULT false
);
INSERT INTO update_one_cases VALUES
 (1, 'one of several matches', 'plain', '{"update":"plain","updates":[{"q":{"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (2, 'no-op', 'plain', '{"update":"plain","updates":[{"q":{"group":"x"},"u":{"$set":{"group":"x"}}}]}', 1, 0, NULL, false),
 (3, 'no match', 'plain', '{"update":"plain","updates":[{"q":{"group":"missing"},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, false),
 (4, 'mixed ID match', 'plain', '{"update":"plain","updates":[{"q":{"_id":2,"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (5, 'mixed ID rejection', 'plain', '{"update":"plain","updates":[{"q":{"_id":2,"group":"missing"},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, false),
 (6, 'ID range', 'plain', '{"update":"plain","updates":[{"q":{"_id":{"$gt":2}},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (7, 'protected ID equality', 'plain', '{"update":"plain","updates":[{"q":{"_id":2},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (8, 'protected repeated ID', 'plain', '{"update":"plain","updates":[{"q":{"$and":[{"_id":2},{"_id":{"$eq":2}}]},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (9, 'empty filter fallback', 'plain', '{"update":"plain","updates":[{"q":{},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (10, 'array filters', 'plain', '{"update":"plain","updates":[{"q":{"value":10},"u":{"$inc":{"items.$[item].qty":5}},"arrayFilters":[{"item.qty":{"$lt":3}}]}]}', 1, 1, NULL, false),
 (11, 'let and now pipeline', 'plain', '{"update":"plain","let":{"wanted":10,"increment":2},"updates":[{"q":{"$expr":{"$eq":["$value","$$wanted"]}},"u":[{"$set":{"value":{"$add":["$value","$$increment"]},"stamp":"$$NOW"}},{"$set":{"same_now":{"$eq":["$stamp","$$NOW"]}}},{"$unset":"stamp"}]}]}', 1, 1, NULL, false),
 (12, 'collated positional match', 'plain', '{"update":"plain","updates":[{"q":{"value":10,"items.label":"CAT"},"u":{"$inc":{"items.$.qty":5}},"collation":{"locale":"en","strength":2}}]}', 1, 1, NULL, false),
 (13, 'upsert', 'plain', '{"update":"plain","updates":[{"q":{"value":99},"u":{"$set":{"_id":4,"group":"new"}},"upsert":true}]}', 1, 0, NULL, false),
 (14, 'replacement', 'plain', '{"update":"plain","updates":[{"q":{"value":10},"u":{"group":"replaced","value":15}}]}', 1, 1, NULL, false),
 (15, 'batch write visibility', 'plain', '{"update":"plain","updates":[{"q":{"value":10},"u":{"$set":{"seen":true}}},{"q":{"seen":true},"u":{"$inc":{"value":1}}}]}', 2, 2, NULL, false),
 (16, 'description', 'described', '{"update":"described","updates":[{"q":{"value":10},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (17, 'invalid update without match', 'plain', '{"update":"plain","updates":[{"q":{"group":"missing"},"u":{"$unknown":{"value":1}}}]}', 0, 0, NULL, true),
 (18, 'near rejection', 'plain', '{"update":"plain","updates":[{"q":{"location":{"$near":[0,0]}},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, true),
 (19, 'nearSphere rejection', 'plain', '{"update":"plain","updates":[{"q":{"location":{"$nearSphere":[0,0]}},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, true),
 (20, 'sorted old document', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":-1},"update":{"$inc":{"value":1}}}', NULL, NULL, 2, false),
 (21, 'sorted new projection', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":1},"update":{"$inc":{"value":1}},"new":true,"fields":{"_id":1,"value":1}}', NULL, NULL, 1, false),
 (22, 'sorted no-op new', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":-1},"update":{"$set":{"group":"x"}},"new":true}', NULL, NULL, 2, false),
 (23, 'runtime collated ascending', 'plain', '{"findAndModify":"plain","query":{"value":{"$gte":10}},"sort":{"label":1,"value":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2}}', NULL, NULL, 2, false),
 (24, 'runtime collated descending', 'plain', '{"findAndModify":"plain","query":{"value":{"$gte":10}},"sort":{"label":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2}}', NULL, NULL, 3, false),
 (25, 'indexed collated ascending', 'indexed', '{"findAndModify":"indexed","query":{"value":{"$gte":10}},"sort":{"label":1,"value":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2}}', NULL, NULL, 2, false),
 (26, 'indexed collated descending', 'indexed', '{"findAndModify":"indexed","query":{"value":{"$gte":10}},"sort":{"label":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2}}', NULL, NULL, 3, false),
 (27, 'mixed ID collated sort', 'indexed', '{"findAndModify":"indexed","query":{"_id":1,"label":"CAT"},"sort":{"label":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"en","strength":2}}', NULL, NULL, 1, false),
 (28, 'let projection', 'plain', '{"findAndModify":"plain","query":{"$expr":{"$eq":["$value","$$wanted"]}},"let":{"wanted":10,"increment":2},"update":[{"$set":{"value":{"$add":["$value","$$increment"]}}}],"new":true,"fields":{"_id":1,"value":1,"requested":"$$wanted"}}', NULL, NULL, 1, false),
 (29, 'unchanged remove path', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":-1},"remove":true}', NULL, NULL, 2, false),
 (30, 'contradictory IDs', 'plain', '{"update":"plain","updates":[{"q":{"$and":[{"_id":1},{"_id":2}],"group":"x"},"u":{"$inc":{"value":1}}}]}', 0, 0, NULL, false),
 (31, 'sorted no-op old', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":-1},"update":{"$set":{"group":"x"}}}', NULL, NULL, 2, false),
 (32, 'sorted no match', 'plain', '{"findAndModify":"plain","query":{"group":"missing"},"sort":{"value":-1},"update":{"$inc":{"value":1}},"new":true}', NULL, NULL, NULL, false),
 (34, 'missing sort field tie', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"absent":1,"value":-1},"update":{"$inc":{"value":1}},"new":true}', NULL, NULL, 2, false),
 (35, 'binary multifield sort', 'plain', '{"findAndModify":"plain","query":{"group":"x"},"sort":{"group":1,"label":-1},"update":{"$inc":{"value":1}},"new":true,"collation":{"locale":"simple"}}', NULL, NULL, 2, false),
-- Validation runs on the selected candidate, so validated collections share the native select.
 (36, 'strict valid', 'strict', '{"update":"strict","updates":[{"q":{"group":"x"},"u":{"$inc":{"value":1}}}]}', 1, 1, NULL, false),
 (37, 'strict invalid', 'strict', '{"update":"strict","updates":[{"q":{"group":"x"},"u":{"$set":{"value":"invalid"}}}]}', 0, 0, NULL, true),
 (38, 'strict bypass', 'strict', '{"update":"strict","bypassDocumentValidation":true,"updates":[{"q":{"group":"x"},"u":{"$set":{"value":"bypassed"}}}]}', 1, 1, NULL, false),
 (39, 'strict invalid upsert', 'strict', '{"update":"strict","updates":[{"q":{"group":"missing"},"u":{"$set":{"value":"invalid"}},"upsert":true}]}', 0, 0, NULL, true),
 (40, 'moderate valid to invalid', 'moderate', '{"update":"moderate","updates":[{"q":{"group":"x"},"u":{"$set":{"value":"invalid"}}}]}', 0, 0, NULL, true),
 (41, 'moderate invalid to invalid', 'moderate', '{"update":"moderate","updates":[{"q":{"group":"y"},"u":{"$set":{"value":"still invalid"}}}]}', 1, 1, NULL, false),
 (42, 'strict existing invalid unrelated field', 'strict_invalid', '{"update":"strict_invalid","updates":[{"q":{"group":"y"},"u":{"$set":{"label":"DOG"}}}]}', 0, 0, NULL, true),
 (43, 'strict existing invalid made valid', 'strict_invalid', '{"update":"strict_invalid","updates":[{"q":{"group":"y"},"u":{"$set":{"value":30}}}]}', 1, 1, NULL, false),
 (44, 'strict sorted valid', 'strict', '{"findAndModify":"strict","query":{"group":"x"},"sort":{"value":-1},"update":{"$inc":{"value":1}},"new":true}', NULL, NULL, 2, false),
 (45, 'strict sorted invalid', 'strict', '{"findAndModify":"strict","query":{"group":"x"},"sort":{"value":-1},"update":{"$set":{"value":"invalid"}}}', NULL, NULL, NULL, true),
 (46, 'moderate sorted invalid to invalid', 'moderate', '{"findAndModify":"moderate","query":{"value":{"$type":"string"}},"sort":{"value":1},"update":{"$set":{"seen":true}},"new":true}', NULL, NULL, 3, false);

CREATE TEMP TABLE update_one_results (
    pass text, seq int, response text, success bool, failure text, documents text[],
    PRIMARY KEY(pass, seq)
);
CREATE FUNCTION pg_temp.run_update_one_cases(pass_name text) RETURNS int
LANGUAGE plpgsql AS $$
DECLARE
    c record;
    response bson;
    succeeded bool;
    failure text;
    before_docs text[];
    after_docs text[];
BEGIN
    FOR c IN SELECT * FROM update_one_cases ORDER BY seq LOOP
        PERFORM documentdb_api.delete('update_one_ast',
            format('{"delete":"%s","deletes":[{"q":{},"limit":0}]}', c.target)::bson);
        PERFORM documentdb_api.insert('update_one_ast', format(
            '{"insert":"%s","bypassDocumentValidation":true,"documents":[
             {"_id":1,"group":"x","label":"Cat","value":10,"items":[{"label":"Cat","qty":1},{"label":"Dog","qty":5}]},
             {"_id":2,"group":"x","label":"cat","value":20,"items":[{"label":"cat","qty":2}]},
             {"_id":3,"group":"y","label":"dog","value":%s,"items":[]}]}',
            c.target, CASE WHEN c.target IN ('moderate', 'strict_invalid') THEN '"invalid"' ELSE '30' END)::bson);
        SELECT array_agg(document::text ORDER BY object_id) INTO before_docs
        FROM documentdb_api.collection('update_one_ast', c.target);
        response := NULL;
        succeeded := NULL;
        failure := NULL;
        IF NOT c.command @@ '{"findAndModify":{"$exists":true}}'::bson THEN
            BEGIN
                SELECT p_result, p_success INTO response, succeeded
                FROM documentdb_api.update('update_one_ast', c.command);
            EXCEPTION WHEN OTHERS THEN
                failure := SQLSTATE || ': ' || SQLERRM;
                succeeded := false;
            END;
            IF c.fails AND failure IS NULL AND
               position('Document failed validation' IN
                        COALESCE(bson_get_value_text(response, 'writeErrors'), '')) = 0 AND
               c.seq >= 36 THEN
                RAISE EXCEPTION 'Expected validation failure for %: %', c.label, response;
            END IF;
            IF succeeded IS DISTINCT FROM NOT c.fails OR
               (response @@ format('{"n":%s,"nModified":%s}', c.matched, c.modified)::bson) IS NOT TRUE THEN
                RAISE EXCEPTION 'Unexpected counts or outcome for %: %', c.label, response;
            END IF;
        ELSE
            BEGIN
                SELECT p_result, p_success INTO response, succeeded
                FROM documentdb_api.find_and_modify('update_one_ast', c.command);
            EXCEPTION WHEN OTHERS THEN
                failure := SQLSTATE || ': ' || SQLERRM;
                succeeded := false;
            END;
            IF c.fails AND c.seq >= 36 AND
               position('Document failed validation' IN COALESCE(failure, '')) = 0 THEN
                RAISE EXCEPTION 'Expected validation failure for %: %, %', c.label, response, failure;
            END IF;
            IF succeeded IS DISTINCT FROM NOT c.fails OR
               (NOT c.fails AND (response @@
                   CASE WHEN c.selected_id IS NULL THEN '{"value":null}'::bson
                   ELSE format('{"value._id":%s}', c.selected_id)::bson END) IS NOT TRUE) THEN
                RAISE EXCEPTION 'Wrong candidate for %: %', c.label, response;
            END IF;
        END IF;
        SELECT array_agg(document::text ORDER BY object_id) INTO after_docs
        FROM documentdb_api.collection('update_one_ast', c.target);
        IF (c.fails OR (c.modified = 0 AND c.seq <> 13)) AND before_docs IS DISTINCT FROM after_docs THEN
            RAISE EXCEPTION 'Unexpected document changes for %', c.label;
        END IF;
        INSERT INTO update_one_results VALUES(pass_name, c.seq, response::text, succeeded, failure, after_docs);
    END LOOP;
    RETURN (SELECT count(*)::int FROM update_one_cases);
END;
$$;

PREPARE update_one_cases_prepared(text) AS SELECT pg_temp.run_update_one_cases($1);
SET documentdb.enable_update_query_ast TO OFF;
EXECUTE update_one_cases_prepared('legacy');
SET documentdb.enable_update_query_ast TO ON;
EXECUTE update_one_cases_prepared('native');
SET documentdb.enable_update_query_ast TO OFF;
EXECUTE update_one_cases_prepared('legacy_again');
SET documentdb.enable_support_function_id_pushdown TO ON;
EXECUTE update_one_cases_prepared('legacy_id_pushdown');
SET documentdb.enable_update_query_ast TO ON;
EXECUTE update_one_cases_prepared('native_id_pushdown');

DO $$
BEGIN
    IF (SELECT count(*) FROM update_one_results) <> 5 * (SELECT count(*) FROM update_one_cases)
       OR EXISTS (
           SELECT 1 FROM update_one_results a JOIN update_one_results b USING(seq)
           WHERE a.pass = 'legacy' AND b.pass <> 'legacy' AND
                 ROW(a.response, a.success, a.failure, a.documents) IS DISTINCT FROM
                 ROW(b.response, b.success, b.failure, b.documents)
       ) THEN
        RAISE EXCEPTION 'Single-update AST parity failed';
    END IF;
END;
$$;
SELECT c.label, bool_and(ROW(a.response, a.success, a.failure, a.documents) IS NOT DISTINCT FROM
                        ROW(b.response, b.success, b.failure, b.documents)) AS exact_parity
FROM update_one_cases c JOIN update_one_results a USING(seq) JOIN update_one_results b USING(seq)
WHERE a.pass = 'legacy' AND b.pass <> 'legacy'
GROUP BY c.seq, c.label ORDER BY c.seq;
SELECT c.label, r.response FROM update_one_cases c JOIN update_one_results r USING(seq)
WHERE r.pass = 'native' AND c.seq IN (11, 13, 20, 21, 22, 23, 24, 25, 26, 28) ORDER BY c.seq;
SELECT c.label, r.success, COALESCE(r.failure, r.response) AS outcome
FROM update_one_cases c JOIN update_one_results r USING(seq)
WHERE r.pass = 'native' AND c.seq >= 36 ORDER BY c.seq;

-- Collated string IDs cannot become binary object_id equalities.
SELECT 1 FROM documentdb_api.insert_one('update_one_ast', 'plain', '{"_id":"CASE","group":"s","value":1}');
BEGIN;
SET LOCAL documentdb.enable_update_query_ast TO OFF;
SELECT documentdb_api.update('update_one_ast', '{"update":"plain","updates":[{"q":{"_id":"case","group":"s"},"u":{"$inc":{"value":1}},"collation":{"locale":"en","strength":2}}]}');
ROLLBACK;
BEGIN;
SET LOCAL documentdb.enable_update_query_ast TO ON;
SELECT documentdb_api.update('update_one_ast', '{"update":"plain","updates":[{"q":{"_id":"case","group":"s"},"u":{"$inc":{"value":1}},"collation":{"locale":"en","strength":2}}]}');
ROLLBACK;

-- These sort errors escape command response handling.
SET documentdb.enable_update_query_ast TO OFF;
SELECT documentdb_api.find_and_modify('update_one_ast',
    '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":0},"update":{"$inc":{"value":1}}}');
SELECT documentdb_api.find_and_modify('update_one_ast',
    '{"findAndModify":"plain","query":{"group":"x"},"sort":{"score":{"$meta":"textScore"}},"update":{"$inc":{"value":1}},"collation":{"locale":"en","strength":2}}');
SET documentdb.enable_update_query_ast TO ON;
SELECT documentdb_api.find_and_modify('update_one_ast',
    '{"findAndModify":"plain","query":{"group":"x"},"sort":{"value":0},"update":{"$inc":{"value":1}}}');
SELECT documentdb_api.find_and_modify('update_one_ast',
    '{"findAndModify":"plain","query":{"group":"x"},"sort":{"score":{"$meta":"textScore"}},"update":{"$inc":{"value":1}},"collation":{"locale":"en","strength":2}}');
DEALLOCATE update_one_cases_prepared;
RESET documentdb.enable_update_query_ast;
RESET documentdb.enable_support_function_id_pushdown;
RESET documentdb.enableSchemaValidation;
RESET documentdb.enableBypassDocumentValidation;
RESET documentdb_core.enableCollation;
RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb.defaultUseCompositeOpClass;
RESET documentdb.skipFailOnCollation;
RESET client_min_messages;
SELECT documentdb_api.drop_database('update_one_ast');
