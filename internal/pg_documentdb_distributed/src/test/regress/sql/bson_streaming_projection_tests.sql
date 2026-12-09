-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Verify worker byte limits and continuation correctness for streaming reads.
--
-- Fixture and cases:
--   640 documents with 32 KiB payloads provide 20 MiB of logical payload, enough
--   to require client pagination. Cover an unprojected control, variable-aware
--   $project, $addFields copying the payload, find projection, and a projection
--   with non-default collation. The projection overloads can return a BSON type
--   different from the stored document type, which must not bypass accounting.
--
-- Observe worker output independently of the client batch writer:
--   Build SQL with cursor_state specifying an INT_MAX row cap, a 100000-byte
--   hint, and document column 1 as the tracked attribute. Disable Citus local
--   execution so the coordinator dispatches SQL to a worker connection, even
--   when the single-node runner connects back to the same PostgreSQL instance.
--   The worker cursor custom scan remains active; this is not a direct worker
--   connection and does not bypass the worker's continuation or limit logic.
--   EXPLAIN ANALYZE shows the worker DocumentDBApiScan row count. Disable the
--   extended explain wrapper so it cannot move the projection above that scan.
--   CREATE TEMP TABLE AS consumes the complete SQL result without the cursor
--   response writer or an outer LIMIT. Count its rows and measure BSON bytes,
--   requiring 100000 <= page_bytes < 100000 + largest_document. A broken worker
--   limit therefore cannot be hidden by coordinator client-batch truncation.
--   Copying the payload with $addFields must reduce the rows fitting in a page.
--
-- Check cursor resumption separately:
--   Disable dynamic cursors and primary-key cursor scans, set maxWorkerCursorSize
--   to 100000, and call the first-page APIs and getMore without a batchSize.
--   Require persistConnection=false, multiple client pages, termination,
--   and IDs 1 through 640 exactly once. Check payload contents, the copied field,
--   and case-insensitive collation results while draining every cursor.
--   These checks catch lost or repeated documents when worker pages stop early;
--   successful client pagination alone would not detect worker over-fetching.
--
-- This covers one shard through remote SQL execution, not cross-worker
-- continuation merging, physical I/O volume, or temporary-file usage.

SET search_path TO documentdb_api, documentdb_core, documentdb_api_catalog, documentdb_api_internal, public;
SET documentdb.next_collection_id TO 30123100;
SET documentdb.next_collection_index_id TO 30123100;
SET citus.next_shard_id TO 301231000;

SELECT documentdb_api.create_collection('streaming_projection_db', 'docs');
SELECT count(documentdb_api.insert_one('streaming_projection_db', 'docs',
    format('{"_id":%s,"payload":"%s","label":"%s"}', i, repeat('x', 32768),
        CASE WHEN i % 2 = 0 THEN 'Alpha' ELSE 'alpha' END)::bson))
FROM generate_series(1, 640) i;
SELECT documentdb_api.compact(
    '{"compact":"docs","$db":"streaming_projection_db","mode":"updateStats"}');

-- Reuse the exact worker SELECT for EXPLAIN and byte-limit assertions.
CREATE TEMP TABLE streaming_projection_cases AS
SELECT label,
    format($query$
        SELECT %s AS document
        FROM documentdb_api.collection('streaming_projection_db', 'docs') collection
        WHERE documentdb_api_internal.cursor_state(document,
            '{"continuation":[],"getpage_batchCount":2147483647,"getpage_batchSizeHint":100000,"getpage_batchSizeAttr":1}'::bson)
    $query$, expression) AS worker_query,
    command::bson AS command
FROM (VALUES
    ('unprojected', 'document', '{"find":"docs"}'),
    ('project',
        $expr$documentdb_api_internal.bson_dollar_project(document, '{"_id":1,"payload":1}'::bson, '{}'::bson)$expr$,
        '{"aggregate":"docs","pipeline":[{"$project":{"_id":1,"payload":1}}],"cursor":{}}'),
    ('add_fields',
        $expr$documentdb_api_internal.bson_dollar_add_fields(document, '{"copy":"$payload"}'::bson, '{}'::bson)$expr$,
        '{"aggregate":"docs","pipeline":[{"$addFields":{"copy":"$payload"}}],"cursor":{}}'),
    ('find_projection',
        $expr$documentdb_api_internal.bson_dollar_project_find(document, '{"_id":1,"payload":1}'::bson, '{}'::bson, '{}'::bson)$expr$,
        '{"find":"docs","projection":{"_id":1,"payload":1}}'),
    ('collation',
        $expr$documentdb_api_internal.bson_dollar_project(document, '{"payload":1,"same":{"$eq":["$label","ALPHA"]}}'::bson, '{}'::bson, 'en-u-ks-level2')$expr$,
        '{"aggregate":"docs","pipeline":[{"$project":{"payload":1,"same":{"$eq":["$label","ALPHA"]}}}],"cursor":{},"collation":{"locale":"en","strength":2}}')
) cases(label, expression, command);

-- The stored-document control must also stop at the worker byte limit.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enable_default_extended_explain TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
    'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, BUFFERS OFF, SUMMARY OFF) ' || worker_query)
FROM streaming_projection_cases WHERE label = 'unprojected';
ROLLBACK;

-- Keep the projection below DocumentDBApiScan, not above an explain wrapper.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enable_default_extended_explain TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
    'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, BUFFERS OFF, SUMMARY OFF) ' || worker_query)
FROM streaming_projection_cases WHERE label = 'project';
ROLLBACK;

-- Adding a second payload must reduce the worker's row count.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enable_default_extended_explain TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
    'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, BUFFERS OFF, SUMMARY OFF) ' || worker_query)
FROM streaming_projection_cases WHERE label = 'add_fields';
ROLLBACK;

-- Find projections use a different projection function.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enable_default_extended_explain TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
    'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, BUFFERS OFF, SUMMARY OFF) ' || worker_query)
FROM streaming_projection_cases WHERE label = 'find_projection';
ROLLBACK;

-- Exercise the projection overload that receives a non-default collation.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enable_default_extended_explain TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SET LOCAL documentdb_core.enableCollation TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
    'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, TIMING OFF, BUFFERS OFF, SUMMARY OFF) ' || worker_query)
FROM streaming_projection_cases WHERE label = 'collation';
ROLLBACK;

BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SET LOCAL documentdb_core.enableCollation TO on;
DO $$
DECLARE
    test_case record;
    page_rows bigint;
    page_bytes bigint;
    largest_document int;
BEGIN
    FOR test_case IN SELECT * FROM streaming_projection_cases ORDER BY label LOOP
        EXECUTE 'CREATE TEMP TABLE worker_projection_page AS ' || test_case.worker_query;
        SELECT count(*), sum(length(document::bytea)), max(length(document::bytea))
        INTO page_rows, page_bytes, largest_document FROM worker_projection_page;
        IF page_bytes < 100000 OR page_bytes >= 100000 + largest_document THEN
            RAISE EXCEPTION '%: worker returned % rows / % bytes for a 100000-byte page',
                test_case.label, page_rows, page_bytes;
        END IF;
        RAISE NOTICE '%: worker returned % rows / % bytes', test_case.label, page_rows, page_bytes;
        DROP TABLE worker_projection_page;
    END LOOP;
END;
$$;
COMMIT;

-- No command specifies batchSize. The fixture exceeds the client byte limit,
-- so every cursor must resume through multiple getMore calls.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL citus.enable_local_execution TO off;
SET LOCAL documentdb.enableDynamicCursors TO off;
SET LOCAL documentdb.enablePrimaryKeyCursorScan TO off;
SET LOCAL documentdb.maxWorkerCursorSize TO 100000;
SET LOCAL documentdb_core.enableCollation TO on;
DO $$
DECLARE
    test_case record;
    cursor_page bson;
    cursor_continuation bson;
    holds_portal bool;
    batch jsonb;
    ids int[];
    batch_ids int[];
    sorted_ids int[];
    distinct_ids bigint;
    pages int;
BEGIN
    FOR test_case IN SELECT * FROM streaming_projection_cases ORDER BY label LOOP
        ids := '{}';
        pages := 0;
        IF test_case.command::text::jsonb ? 'find' THEN
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection
            INTO cursor_page, cursor_continuation, holds_portal
            FROM documentdb_api.find_cursor_first_page(
                'streaming_projection_db', test_case.command, 725) fp;
        ELSE
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection
            INTO cursor_page, cursor_continuation, holds_portal
            FROM documentdb_api.aggregate_cursor_first_page(
                'streaming_projection_db', test_case.command, 725) fp;
        END IF;
        IF holds_portal THEN
            RAISE EXCEPTION '%: expected a streaming cursor', test_case.label;
        END IF;
        LOOP
            pages := pages + 1;
            IF pages > 16 THEN
                RAISE EXCEPTION '%: cursor did not terminate', test_case.label;
            END IF;
            batch := COALESCE(
                cursor_page::text::jsonb #> '{cursor,firstBatch}',
                cursor_page::text::jsonb #> '{cursor,nextBatch}');
            IF EXISTS (
                SELECT FROM jsonb_array_elements(batch) doc
                WHERE length(doc ->> 'payload') <> 32768 OR
                    (test_case.label = 'add_fields' AND doc ->> 'copy' IS DISTINCT FROM doc ->> 'payload') OR
                    (test_case.label = 'collation' AND doc -> 'same' IS DISTINCT FROM 'true'::jsonb)
            ) THEN
                RAISE EXCEPTION '%: incorrect projected document', test_case.label;
            END IF;
            SELECT array_agg((doc -> '_id' ->> '$numberInt')::int)
            INTO batch_ids FROM jsonb_array_elements(batch) doc;
            ids := ids || COALESCE(batch_ids, '{}');
            EXIT WHEN cursor_continuation IS NULL;
            SELECT gm.cursorPage, gm.continuation INTO cursor_page, cursor_continuation
            FROM documentdb_api.cursor_get_more('streaming_projection_db',
                '{"getMore":{"$numberLong":"725"},"collection":"docs"}', cursor_continuation) gm;
        END LOOP;
        SELECT array_agg(id ORDER BY id), count(DISTINCT id)
        INTO sorted_ids, distinct_ids FROM unnest(ids) id;
        IF sorted_ids IS DISTINCT FROM ARRAY(SELECT generate_series(1, 640)) OR
            cardinality(ids) <> distinct_ids OR pages < 3 THEN
            RAISE EXCEPTION '%: incomplete cursor drain or duplicate documents (% rows, % distinct, % pages)',
                test_case.label, cardinality(ids), distinct_ids, pages;
        END IF;
        RAISE NOTICE '%: % documents, no duplicates, exhausted in % pages',
            test_case.label, cardinality(ids), pages;
    END LOOP;
END;
$$;
COMMIT;

DROP TABLE streaming_projection_cases;
SELECT documentdb_api.drop_collection('streaming_projection_db', 'docs');
