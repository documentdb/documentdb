-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api_catalog, documentdb_api, documentdb_core, public;
SET documentdb.next_collection_id TO 3400;
SET documentdb.next_collection_index_id TO 3400;

-- Preserve legacy streaming continuation coverage across writes.
SET documentdb.enableDynamicCursors TO off;

-- insert 100 documents
DO $$
DECLARE i int;
BEGIN
FOR i IN 1..10 LOOP
PERFORM documentdb_api.insert_one('db', 'aggregation_cursor_txn', FORMAT('{ "_id": %s, "sk": %s, "a": "%s", "c": [ %s "d" ] }',  i, mod(i, 2), repeat('Sample', 10), repeat('"' || repeat('a', 10) || '", ', 5))::documentdb_core.bson);
END LOOP;
END;
$$;

-- create an index to force non HOT path
SELECT documentdb_api_internal.create_indexes_non_concurrently('db', '{"createIndexes": "aggregation_cursor_txn", "indexes": [{"key": {"a": 1}, "name": "a_1" }]}', TRUE);

-- create a streaming cursor (that doesn't drain)
CREATE TEMP TABLE firstPageResponse AS
SELECT bson_dollar_project(cursorpage, '{ "cursor.firstBatch._id": 1, "cursor.id": 1 }'), continuation, persistconnection, cursorid FROM
    documentdb_api.find_cursor_first_page(database => 'db', commandSpec => '{ "find": "aggregation_cursor_txn", "batchSize": 5 }', cursorId => 4294967294);

SELECT * FROM firstPageResponse;

-- now drain it
SELECT continuation AS r1_continuation FROM firstPageResponse \gset
SELECT bson_dollar_project(cursorpage, '{ "cursor.nextBatch._id": 1, "cursor.id": 1 }'), continuation FROM
    documentdb_api.cursor_get_more(database => 'db', getMoreSpec => '{ "collection": "aggregation_cursor_txn", "getMore": 4294967294, "batchSize": 6 }', continuationSpec => :'r1_continuation');

-- Held portals must preserve a rejected lookahead row across transactions.
RESET documentdb.enable_forward_only_persisted_cursors;
SET documentdb.useFileBasedPersistedCursors TO off;
CREATE TEMP TABLE forward_cursor_response AS
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":2}', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';

CREATE FUNCTION pg_temp.forward_cursor_get_more(batch_size int, collection_name text DEFAULT 'aggregation_cursor_txn')
RETURNS bson LANGUAGE plpgsql AS $$
DECLARE page bson;
BEGIN
    UPDATE forward_cursor_response r
    SET (cursorpage, continuation) = (
        SELECT * FROM documentdb_api.cursor_get_more(
            'db', format('{"getMore":{"$numberLong":"3401"},"collection":"%s","batchSize":%s}',
                         collection_name, batch_size)::bson, r.continuation))
    RETURNING cursorpage INTO STRICT page;
    RETURN bson_dollar_project(page, '{"ids":"$cursor.nextBatch._id","cursor.id":1}');
END;
$$;

-- A zero-sized getMore must not consume the pending third document.
SET documentdb.enable_forward_only_persisted_cursors TO off;
SELECT pg_temp.forward_cursor_get_more(0);
SELECT pg_temp.forward_cursor_get_more(3);
SELECT pg_temp.forward_cursor_get_more(5);
SELECT count(*) AS portals_after_exhaustion FROM pg_cursors WHERE name = 'cursor_3401';

-- Dynamic planning must also hold a forward-only portal when file persistence is off.
RESET documentdb.enable_forward_only_persisted_cursors;
SET documentdb.enableDynamicCursors TO on;
SET documentdb.use_file_based_persisted_dynamic_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page(
    'db', '{"aggregate":"aggregation_cursor_txn","pipeline":[{"$group":{"_id":"$_id","n":{"$sum":1}}},{"$sort":{"_id":1}}],"cursor":{"batchSize":2}}', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more(0);
SELECT pg_temp.forward_cursor_get_more(3);
SELECT pg_temp.forward_cursor_get_more(5);
SELECT count(*) AS portals_after_exhaustion FROM pg_cursors WHERE name = 'cursor_3401';
RESET documentdb.use_file_based_persisted_dynamic_cursors;
SET documentdb.enableDynamicCursors TO off;

-- Live transaction portals must also work without backward scans, including Agg.
BEGIN;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page(
    'db', '{"aggregate":"aggregation_cursor_txn","pipeline":[{"$group":{"_id":null,"n":{"$sum":1}}}],"cursor":{"batchSize":0}}', 3401);
SELECT is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more(0);
SELECT bson_dollar_project(m.cursorpage, '{"counts":"$cursor.nextBatch.n","cursor.id":1}')
FROM forward_cursor_response r CROSS JOIN LATERAL documentdb_api.cursor_get_more(
    'db', '{"getMore":{"$numberLong":"3401"},"collection":"aggregation_cursor_txn","batchSize":1}',
    r.continuation) AS m;
ROLLBACK;
SELECT count(*) AS portals_after_rollback FROM pg_cursors WHERE name = 'cursor_3401';

-- Size-limited batches must retain the rejected BSON after SPI and hold conversion.
SELECT count(documentdb_api.insert_one('db', 'forward_cursor_large',
    format('{"_id":%s,"payload":"%s"}', i, repeat('x', 6 * 1024 * 1024))::bson))
FROM generate_series(1, 6) AS i;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"forward_cursor_large","sort":{"_id":1},"batchSize":100}', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT pg_temp.forward_cursor_get_more(0, 'forward_cursor_large');
SELECT pg_temp.forward_cursor_get_more(100, 'forward_cursor_large');
SELECT pg_temp.forward_cursor_get_more(100, 'forward_cursor_large');

-- Replacement and rollback must discard a pending document from the old portal.
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":2}', 3401);
BEGIN;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":-1},"batchSize":1}', 3401);
SELECT pg_temp.forward_cursor_get_more(1);
ROLLBACK;
SELECT count(*) AS portals_after_pending_rollback FROM pg_cursors WHERE name = 'cursor_3401';
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":0}', 3401);
SELECT pg_temp.forward_cursor_get_more(10);

-- An unrelated SQL portal must not consume the tracked cursor's pending document.
BEGIN;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":2}', 3401);
DECLARE unrelated_cursor NO SCROLL CURSOR FOR SELECT '{"_id":999}'::bson;
SET documentdb.enable_forward_only_persisted_cursors TO off;
SAVEPOINT mismatched_portal;
SELECT * FROM documentdb_api.cursor_get_more(
    'db', '{"getMore":{"$numberLong":"3401"},"collection":"aggregation_cursor_txn","batchSize":1}',
    '{"qi":{"$numberLong":"3401"},"qp":true,"qk":{"$numberInt":"1"},"qn":"unrelated_cursor"}');
ROLLBACK TO SAVEPOINT mismatched_portal;
SELECT pg_temp.forward_cursor_get_more(3);
CLOSE unrelated_cursor;
ROLLBACK;

-- Flag-off cursors must also reject continuations naming an unrelated portal.
BEGIN;
SET documentdb.enable_forward_only_persisted_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":2}', 3401);
DECLARE unrelated_cursor SCROLL CURSOR FOR SELECT '{"_id":999}'::bson;
RESET documentdb.enable_forward_only_persisted_cursors;
SAVEPOINT mismatched_portal;
SELECT * FROM documentdb_api.cursor_get_more(
    'db', '{"getMore":{"$numberLong":"3401"},"collection":"aggregation_cursor_txn","batchSize":1}',
    '{"qi":{"$numberLong":"3401"},"qp":true,"qk":{"$numberInt":"1"},"qn":"unrelated_cursor"}');
ROLLBACK TO SAVEPOINT mismatched_portal;
SELECT pg_temp.forward_cursor_get_more(3);
ROLLBACK;

-- Re-enabling the flag must not change an existing legacy cursor's fetch mode.
SET documentdb.enable_forward_only_persisted_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":2}', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more(0);
SELECT pg_temp.forward_cursor_get_more(3);
RESET documentdb.enable_forward_only_persisted_cursors;
SELECT pg_temp.forward_cursor_get_more(5);

-- Dynamic fallback also retains the legacy scrollable mode.
SET documentdb.enable_forward_only_persisted_cursors TO off;
SET documentdb.enableDynamicCursors TO on;
SET documentdb.use_file_based_persisted_dynamic_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page(
    'db', '{"aggregate":"aggregation_cursor_txn","pipeline":[{"$group":{"_id":"$_id","n":{"$sum":1}}},{"$sort":{"_id":1}}],"cursor":{"batchSize":2}}', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more(0);
SELECT pg_temp.forward_cursor_get_more(3);
SELECT pg_temp.forward_cursor_get_more(5);
RESET documentdb.enable_forward_only_persisted_cursors;
RESET documentdb.use_file_based_persisted_dynamic_cursors;
SET documentdb.enableDynamicCursors TO off;

-- A failed page must never resume past documents discarded with its response.
-- Document 3 is valid but document 4 exceeds the BSON limit after projection.
\set failed_page_command '{"aggregate":"forward_cursor_large","pipeline":[{"$group":{"_id":"$_id","payload":{"$first":"$payload"}}},{"$sort":{"_id":1}},{"$project":{"payload":{"$cond":[{"$eq":["$_id",4]},{"$concat":["$payload","$payload","$payload"]},"small"]}}}],"cursor":{"batchSize":2}}'
CREATE FUNCTION pg_temp.forward_cursor_get_more_state(batch_size int)
RETURNS text LANGUAGE plpgsql AS $$
BEGIN
    PERFORM pg_temp.forward_cursor_get_more(batch_size, 'forward_cursor_large');
    RETURN '00000';
EXCEPTION WHEN OTHERS THEN
    RETURN SQLSTATE;
END;
$$;

-- Forced persistence, forward-only: the held portal survives the failed page.
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page('db', :'failed_page_command', 3401);
SELECT bson_dollar_project(cursorpage, '{"ids":"$cursor.firstBatch._id"}') AS first_batch
FROM forward_cursor_response;
SELECT is_holdable, is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT * FROM documentdb_api.cursor_get_more(
    'db', '{"getMore":{"$numberLong":"3401"},"collection":"forward_cursor_large","batchSize":100}',
    (SELECT continuation FROM forward_cursor_response));
SELECT pg_temp.forward_cursor_get_more_state(0) AS empty_retry;
SELECT pg_temp.forward_cursor_get_more_state(100) AS retry;
SELECT count(*) AS portals_before_close FROM pg_cursors WHERE name = 'cursor_3401';
CLOSE cursor_3401;
SELECT count(*) AS portals_after_close FROM pg_cursors WHERE name = 'cursor_3401';

-- Dynamic fallback, forward-only: replacing the failed portal resets the guard.
SET documentdb.enableDynamicCursors TO on;
SET documentdb.use_file_based_persisted_dynamic_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page('db', :'failed_page_command', 3401);
SELECT is_holdable, is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more_state(100) AS failed_page;
SELECT pg_temp.forward_cursor_get_more_state(100) AS retry;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":0}', 3401);
SELECT pg_temp.forward_cursor_get_more(10);

-- Forced persistence, scrollable: fail closed even if refetch could repeat the error.
SET documentdb.enableDynamicCursors TO off;
SET documentdb.enable_forward_only_persisted_cursors TO off;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page('db', :'failed_page_command', 3401);
SELECT is_holdable, is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
SELECT pg_temp.forward_cursor_get_more_state(100) AS failed_page;
SELECT pg_temp.forward_cursor_get_more_state(100) AS retry;
CLOSE cursor_3401;

-- Dynamic fallback, scrollable: neither the planner nor a live flag toggle bypasses it.
SET documentdb.enableDynamicCursors TO on;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page('db', :'failed_page_command', 3401);
SELECT is_holdable, is_scrollable FROM pg_cursors WHERE name = 'cursor_3401';
RESET documentdb.enable_forward_only_persisted_cursors;
SELECT pg_temp.forward_cursor_get_more_state(100) AS failed_page;
SELECT pg_temp.forward_cursor_get_more_state(100) AS retry;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.find_cursor_first_page(
    'db', '{"find":"aggregation_cursor_txn","sort":{"_id":1},"batchSize":0}', 3401);
SELECT pg_temp.forward_cursor_get_more(10);

-- A live transaction cannot resume a failed page after rolling back a savepoint.
BEGIN;
TRUNCATE forward_cursor_response;
INSERT INTO forward_cursor_response
SELECT * FROM documentdb_api.aggregate_cursor_first_page('db', :'failed_page_command', 3401);
SAVEPOINT failed_page;
SELECT * FROM documentdb_api.cursor_get_more(
    'db', '{"getMore":{"$numberLong":"3401"},"collection":"forward_cursor_large","batchSize":100}',
    (SELECT continuation FROM forward_cursor_response));
ROLLBACK TO SAVEPOINT failed_page;
SELECT pg_temp.forward_cursor_get_more_state(100) AS retry;
ROLLBACK;
SELECT count(*) AS portals_after_failed_rollback FROM pg_cursors WHERE name = 'cursor_3401';
RESET documentdb.use_file_based_persisted_dynamic_cursors;
SET documentdb.enableDynamicCursors TO off;
RESET documentdb.useFileBasedPersistedCursors;

-- repeat with an update
DROP TABLE firstPageResponse;

-- create a streaming cursor (that doesn't drain)
CREATE TEMP TABLE firstPageResponse AS
SELECT bson_dollar_project(cursorpage, '{ "cursor.firstBatch._id": 1, "cursor.id": 1 }'), continuation, persistconnection, cursorid FROM
    documentdb_api.find_cursor_first_page(database => 'db', commandSpec => '{ "find": "aggregation_cursor_txn", "batchSize": 5 }', cursorId => 4294967294);

SELECT * FROM firstPageResponse;

-- now update all the rows
SELECT documentdb_api.update('db', '{ "update": "aggregation_cursor_txn", "updates": [ { "q": { "_id": { "$gt": 0 } }, "u": { "$set": { "someField": "Updated" } }, "multi": true } ] }');

-- now drain it - should still drain.
SELECT continuation AS r1_continuation FROM firstPageResponse \gset
SELECT bson_dollar_project(cursorpage, '{ "cursor.nextBatch._id": 1, "cursor.id": 1 }'), continuation FROM
    documentdb_api.cursor_get_more(database => 'db', getMoreSpec => '{ "collection": "aggregation_cursor_txn", "getMore": 4294967294, "batchSize": 6 }', continuationSpec => :'r1_continuation');

SELECT documentdb_api.shard_collection('db', 'aggregation_cursor_txn', '{ "sk": "hashed" }', FALSE);


-- repeat with sharded setup
-- repeat with an update
DROP TABLE firstPageResponse;

-- create a streaming cursor (that doesn't drain)
CREATE TEMP TABLE firstPageResponse AS
SELECT bson_dollar_project(cursorpage, '{ "cursor.firstBatch._id": 1, "cursor.id": 1 }'), continuation, persistconnection, cursorid FROM
    documentdb_api.find_cursor_first_page(database => 'db', commandSpec => '{ "find": "aggregation_cursor_txn", "batchSize": 5 }', cursorId => 4294967294);

SELECT * FROM firstPageResponse;

-- now update all the rows
SELECT documentdb_api.update('db', '{ "update": "aggregation_cursor_txn", "updates": [ { "q": { "_id": { "$gt": 0 } }, "u": { "$set": { "someField": "Updated" } }, "multi": true } ] }');

-- now drain it - should still drain.
SELECT continuation AS r1_continuation FROM firstPageResponse \gset
SELECT bson_dollar_project(cursorpage, '{ "cursor.nextBatch._id": 1, "cursor.id": 1 }'), continuation FROM
    documentdb_api.cursor_get_more(database => 'db', getMoreSpec => '{ "collection": "aggregation_cursor_txn", "getMore": 4294967294, "batchSize": 6 }', continuationSpec => :'r1_continuation');
