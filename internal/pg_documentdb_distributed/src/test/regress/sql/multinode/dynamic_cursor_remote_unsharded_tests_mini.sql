-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.
-- SPDX-License-Identifier: MIT

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog,documentdb_api_internal;

SET documentdb.next_collection_id TO 42000;
SET citus.next_shard_id TO 4200000;
SET documentdb.next_collection_index_id TO 42000;

SET documentdb.enableDynamicCursors TO on;
SET documentdb.enableIndexOnlyScanForFindProject TO on;
SET enable_seqscan TO off;

-- ===========================================================================
-- SECTION R: Remote-unsharded end-to-end test
-- Simple smoke test: collection on remote worker, index on {a:1}, 100 docs,
-- find({}) with batchSize=10 — verify first page + all getMore pages drain
-- correctly using the remote-unsharded streaming or file cursor path.
-- ===========================================================================

SELECT documentdb_api.drop_collection('dyncur_sp_db', 'remote_e2e_coll');

SELECT COUNT(documentdb_api.insert_one('dyncur_sp_db', 'remote_e2e_coll',
    FORMAT('{ "_id": %s, "a": %s, "b": "doc_%s" }', i, i, i)::documentdb_core.bson))
FROM generate_series(1, 95) AS i;

SELECT documentdb_api_internal.create_indexes_non_concurrently('dyncur_sp_db',
    '{"createIndexes": "remote_e2e_coll", "indexes": [{"key": {"a": 1}, "name": "idx_a", "enableOrderedIndex": true}]}', true);

ANALYZE;

CALL documentdb_distributed_test_helpers.place_collection_on_node('dyncur_sp_db', 'remote_e2e_coll', 1);

\d documentdb_data.documents_41001
-- ===========================================================================
-- Helper UDF: drain a remote cursor and report per-page summary
-- p_find_spec    - full find command JSON
-- p_getmore_spec - full getMore command JSON (cursor id + collection + batchSize)
-- p_print_cont   - if true, also print the full continuation token
-- ===========================================================================
CREATE OR REPLACE FUNCTION remote_drain_and_report(
    p_find_spec    text,
    p_getmore_spec text,
    p_print_cont   bool DEFAULT false
) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    v_page        documentdb_core.bson;
    v_cont        documentdb_core.bson;
    v_persist     bool;
    v_page_num    int := 1;
    v_batch_count bigint;
    v_cursor_type int;
    v_cursor_type_name text;
    v_cursor_kind text;
    v_tbl         text;
    v_idx         text;
    v_portal_name text;
    v_is_aggregate bool;
    v_is_single_batch bool;
BEGIN
    -- Detect find vs aggregate from the spec itself (keeps the helper signature
    -- identical to the full test's so the two co-scheduled definitions don't
    -- create an ambiguous overload).
    v_is_aggregate := (bson_dollar_project(p_find_spec::documentdb_core.bson,
        '{ "aggregate": 1 }') ->> 'aggregate') IS NOT NULL;

    -- A singleBatch request (top-level "singleBatch" for find, "cursor.singleBatch"
    -- for aggregate) must return exactly one batch and close the cursor; it must
    -- never materialize a worker file cursor or a held portal. Used below to
    -- assert the continuation never resumes via a persisted path.
    v_is_single_batch := COALESCE(
        (bson_dollar_project(p_find_spec::documentdb_core.bson,
            '{ "singleBatch": 1 }') ->> 'singleBatch') = 'true',
        (bson_dollar_project(p_find_spec::documentdb_core.bson,
            '{ "cursor.singleBatch": 1 }') ->> 'cursor.singleBatch') = 'true',
        false);

    -- First page (find or aggregate entry point)
    IF v_is_aggregate THEN
        SELECT fp.cursorPage, fp.continuation, fp.persistconnection
        INTO v_page, v_cont, v_persist
        FROM aggregate_cursor_first_page(
            database    => 'dyncur_sp_db',
            commandSpec => p_find_spec::documentdb_core.bson,
            cursorId    => 538
        ) fp;
    ELSE
        SELECT fp.cursorPage, fp.continuation, fp.persistconnection
        INTO v_page, v_cont, v_persist
        FROM find_cursor_first_page(
            database    => 'dyncur_sp_db',
            commandSpec => p_find_spec::documentdb_core.bson,
            cursorId    => 538
        ) fp;
    END IF;

    SELECT (bson_dollar_project(v_page,
        '{ "c": { "$size": { "$ifNull": ["$cursor.firstBatch", []] } } }') ->> 'c')::bigint
    INTO v_batch_count;

    IF v_cont IS NOT NULL THEN
        -- Determine cursor kind from the query-spec key:
        --   qr + wc.dc.type = remote unsharded streaming
        --   qr without wc.dc.type = remote unsharded file
        --   qd = CursorKind_DynamicStreaming          (local streaming)
        --   qc = CursorKind_Streaming                 (legacy streaming)
        --   qn + qf = CursorKind_PersistedFile        (coordinator file cursor)
        --   qp = true + qn = CursorKind_Persisted     (coordinator portal)
        IF (bson_dollar_project(v_cont, '{ "qr": 1 }') ->> 'qr') IS NOT NULL THEN
            -- A streaming worker cursor carries a "wc.dc.type" scan type. A
            -- persisted worker cursor has none: it is a file cursor when it
            -- carries the "wc.qf" file-state binary, otherwise a held portal.
            -- Distinguishing them keeps a held portal from being mislabeled as
            -- a file cursor.
            IF (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type') IS NOT NULL THEN
                v_cursor_kind := 'DynamicStreamingRemote';
            ELSIF (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NOT NULL THEN
                v_cursor_kind := 'DynamicFileCursorRemote';
            ELSE
                v_cursor_kind := 'DynamicHoldPortalRemote';
            END IF;
        ELSIF (bson_dollar_project(v_cont, '{ "qd": 1 }') ->> 'qd') IS NOT NULL THEN
            v_cursor_kind := 'DynamicStreaming';
        ELSIF (bson_dollar_project(v_cont, '{ "qc": 1 }') ->> 'qc') IS NOT NULL THEN
            v_cursor_kind := 'Streaming';
        ELSIF (bson_dollar_project(v_cont, '{ "qf": 1 }') ->> 'qf') IS NOT NULL THEN
            v_cursor_kind := 'PersistedFile';
        ELSIF v_persist THEN
            v_cursor_kind := 'Persisted';
        ELSE
            v_cursor_kind := 'Unknown';
        END IF;

        -- A singleBatch query must never fall back to a worker file cursor or a
        -- held portal: a continuation of either kind means it persisted state
        -- instead of returning a single self-contained batch and closing.
        IF v_is_single_batch AND v_cursor_kind IN
            ('DynamicFileCursorRemote', 'DynamicHoldPortalRemote', 'Persisted', 'PersistedFile') THEN
            RAISE EXCEPTION 'singleBatch must not create a file or hold-portal cursor, got Kind=%, Continuation=%',
                v_cursor_kind, v_cont;
        END IF;

        SELECT (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type')::int
        INTO v_cursor_type;
        IF v_cursor_type IS NULL THEN
            v_cursor_type := 0;
        END IF;
        v_cursor_type_name := CASE
            WHEN v_cursor_kind IN ('Persisted', 'PersistedFile', 'Unknown') THEN 'N/A'
            WHEN v_cursor_type =  0 THEN v_cursor_kind
            WHEN v_cursor_type =  1 THEN 'QueryScanType_TidRangeScan'
            WHEN v_cursor_type =  2 THEN 'QueryScanType_PrimaryKeyScan'
            WHEN v_cursor_type =  3 THEN 'QueryScanType_SecondaryIndexScan'
            WHEN v_cursor_type =  4 THEN 'QueryScanType_SecondaryIndexBitmapScan'
            WHEN v_cursor_type =  5 THEN 'QueryScanType_SecondaryIndexBitmapAnd'
            WHEN v_cursor_type =  6 THEN 'QueryScanType_SecondaryIndexBitmapOr'
            WHEN v_cursor_type =  7 THEN 'QueryScanType_SecondaryIndexOnlyScan'
            WHEN v_cursor_type = -1 THEN 'Done'
            ELSE 'Unknown(' || v_cursor_type || ')'
        END;

        v_tbl         := bson_dollar_project(v_cont, '{ "wc.dc.tbl": 1 }') ->> 'wc.dc.tbl';
        v_idx         := bson_dollar_project(v_cont, '{ "wc.dc.idx": 1 }') ->> 'wc.dc.idx';
        v_portal_name := bson_dollar_project(v_cont, '{ "qn": 1 }') ->> 'qn';
    ELSE
        v_cursor_kind      := 'Done';
        v_cursor_type      := -1;
        v_cursor_type_name := 'Done';
        v_tbl              := NULL;
        v_idx              := NULL;
        v_portal_name      := NULL;
    END IF;

    IF p_print_cont THEN
        RAISE NOTICE 'Page %: batch=%, coordinator_holds_portal=%, kind=%, scan_type=%, remote_shard=%, idx=%, portal=%, continuation=%',
            v_page_num, v_batch_count, v_persist, v_cursor_kind, v_cursor_type_name, v_tbl, v_idx, v_portal_name, v_cont;
    ELSE
        RAISE NOTICE 'Page %: batch=%, coordinator_holds_portal=%, kind=%, scan_type=%, remote_shard=%, idx=%, portal=%',
            v_page_num, v_batch_count, v_persist, v_cursor_kind, v_cursor_type_name, v_tbl, v_idx, v_portal_name;
    END IF;

    -- getMore pages
    WHILE v_cont IS NOT NULL LOOP
        v_page_num := v_page_num + 1;

        SELECT gm.cursorPage, gm.continuation
        INTO v_page, v_cont
        FROM cursor_get_more(
            database         => 'dyncur_sp_db',
            getMoreSpec      => p_getmore_spec::documentdb_core.bson,
            continuationSpec => v_cont
        ) gm;

        SELECT (bson_dollar_project(v_page,
            '{ "c": { "$size": { "$ifNull": ["$cursor.nextBatch", []] } } }') ->> 'c')::bigint
        INTO v_batch_count;

        IF v_cont IS NOT NULL THEN
            IF (bson_dollar_project(v_cont, '{ "qr": 1 }') ->> 'qr') IS NOT NULL THEN
                -- A streaming worker cursor carries a "wc.dc.type" scan type. A
                -- persisted worker cursor has none: it is a file cursor when it
                -- carries the "wc.qf" file-state binary, otherwise a held portal.
                -- Distinguishing them keeps a held portal from being mislabeled
                -- as a file cursor.
                IF (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type') IS NOT NULL THEN
                    v_cursor_kind := 'DynamicStreamingRemote';
                ELSIF (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NOT NULL THEN
                    v_cursor_kind := 'DynamicFileCursorRemote';
                ELSE
                    v_cursor_kind := 'DynamicHoldPortalRemote';
                END IF;
            ELSIF (bson_dollar_project(v_cont, '{ "qd": 1 }') ->> 'qd') IS NOT NULL THEN
                v_cursor_kind := 'DynamicStreaming';
            ELSIF (bson_dollar_project(v_cont, '{ "qf": 1 }') ->> 'qf') IS NOT NULL THEN
                v_cursor_kind := 'PersistedFile';
            ELSIF v_persist THEN
                v_cursor_kind := 'Persisted';
            ELSE
                v_cursor_kind := 'Unknown';
            END IF;

            -- A singleBatch query must never resume via a worker file cursor or
            -- a held portal on getMore either.
            IF v_is_single_batch AND v_cursor_kind IN
                ('DynamicFileCursorRemote', 'DynamicHoldPortalRemote', 'Persisted', 'PersistedFile') THEN
                RAISE EXCEPTION 'singleBatch must not create a file or hold-portal cursor, got Kind=%, Continuation=%',
                    v_cursor_kind, v_cont;
            END IF;

            SELECT (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type')::int
            INTO v_cursor_type;
            IF v_cursor_type IS NULL THEN
                v_cursor_type := 0;
            END IF;
            v_cursor_type_name := CASE
                WHEN v_cursor_kind IN ('Persisted', 'PersistedFile', 'Unknown') THEN 'N/A'
                WHEN v_cursor_type =  0 THEN v_cursor_kind
                WHEN v_cursor_type =  1 THEN 'QueryScanType_TidRangeScan'
                WHEN v_cursor_type =  2 THEN 'QueryScanType_PrimaryKeyScan'
                WHEN v_cursor_type =  3 THEN 'QueryScanType_SecondaryIndexScan'
                WHEN v_cursor_type =  4 THEN 'QueryScanType_SecondaryIndexBitmapScan'
                WHEN v_cursor_type =  5 THEN 'QueryScanType_SecondaryIndexBitmapAnd'
                WHEN v_cursor_type =  6 THEN 'QueryScanType_SecondaryIndexBitmapOr'
                WHEN v_cursor_type =  7 THEN 'QueryScanType_SecondaryIndexOnlyScan'
                WHEN v_cursor_type = -1 THEN 'Done'
                ELSE 'Unknown(' || v_cursor_type || ')'
            END;

            v_tbl         := bson_dollar_project(v_cont, '{ "wc.dc.tbl": 1 }') ->> 'wc.dc.tbl';
            v_idx         := bson_dollar_project(v_cont, '{ "wc.dc.idx": 1 }') ->> 'wc.dc.idx';
            v_portal_name := bson_dollar_project(v_cont, '{ "qn": 1 }') ->> 'qn';
        ELSE
            v_cursor_kind      := 'Done';
            v_cursor_type      := -1;
            v_cursor_type_name := 'Done';
            v_tbl              := NULL;
            v_idx              := NULL;
            v_portal_name      := NULL;
        END IF;

        IF p_print_cont THEN
            RAISE NOTICE 'Page %: batch=%, coordinator_holds_portal=%, kind=%, scan_type=%, remote_shard=%, idx=%, portal=%, continuation=%',
                v_page_num, v_batch_count, v_persist, v_cursor_kind, v_cursor_type_name, v_tbl, v_idx, v_portal_name, v_cont;
        ELSE
            RAISE NOTICE 'Page %: batch=%, coordinator_holds_portal=%, kind=%, scan_type=%, remote_shard=%, idx=%, portal=%',
                v_page_num, v_batch_count, v_persist, v_cursor_kind, v_cursor_type_name, v_tbl, v_idx, v_portal_name;
        END IF;
    END LOOP;

    RAISE NOTICE 'Done: drained % pages', v_page_num;
END;
$$;

-- Projection-bearing commands include their returned documents in the report.
CREATE OR REPLACE FUNCTION remote_sorted_limit_report(
    p_find_spec text,
    p_getmore_spec text,
    p_expected_streaming bool,
    p_expected_type int,
    p_expected_count int,
    p_value_field text DEFAULT NULL,
    p_expected_values int[] DEFAULT NULL)
RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    v_page documentdb_core.bson;
    v_cont documentdb_core.bson;
    v_persist bool;
    v_pages int := 1;
    v_total int;
    v_batch_count int;
    v_type int;
    v_remaining bigint;
    v_values int[] := '{}';
    v_batch_values int[];
    v_documents text;
    v_batch_documents text;
    v_has_projection bool := p_find_spec::jsonb ? 'projection';
BEGIN
    SELECT cursorpage, continuation, persistconnection
    INTO v_page, v_cont, v_persist
    FROM find_cursor_first_page('dyncur_sp_db', p_find_spec::bson, 543);

    IF v_persist THEN
        RAISE EXCEPTION 'Coordinator must not hold a remote cursor portal';
    END IF;

    v_batch_count :=
        (bson_dollar_project(v_page,
            '{ "c": { "$size": { "$ifNull": [ "$cursor.firstBatch", [] ] } } }')
            ->> 'c')::int;
    v_total := v_batch_count;
    SELECT COALESCE(string_agg(
        regexp_replace(value::text,
            '\{"\$numberInt": "(-?[0-9]+)"\}', '\1', 'g'),
        ',' ORDER BY ordinality), '')
    INTO v_batch_documents
    FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'firstBatch')
         WITH ORDINALITY;
    v_documents := '[' || v_batch_documents || ']';
    IF p_value_field IS NOT NULL THEN
        SELECT array_agg((value->p_value_field->>'$numberInt')::int ORDER BY ordinality)
        INTO v_batch_values
        FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'firstBatch')
             WITH ORDINALITY;
        v_values := v_values || COALESCE(v_batch_values, '{}');
    END IF;

    WHILE v_cont IS NOT NULL LOOP
        v_type :=
            (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type')::int;
        v_remaining :=
            (bson_dollar_project(v_cont, '{ "wc.lim": 1 }') ->> 'wc.lim')::bigint;

        IF p_expected_streaming THEN
            IF v_type IS DISTINCT FROM p_expected_type OR
               v_remaining IS DISTINCT FROM (p_expected_count - v_total)::bigint OR
               (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NOT NULL THEN
                RAISE EXCEPTION 'Unexpected remote streaming state type %, remaining %',
                    v_type, v_remaining;
            END IF;
        ELSIF v_type IS NOT NULL OR v_remaining IS NOT NULL OR
              (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NULL THEN
            RAISE EXCEPTION 'Expected remote file cursor continuation';
        END IF;

        SELECT cursorpage, continuation
        INTO v_page, v_cont
        FROM cursor_get_more('dyncur_sp_db', p_getmore_spec::bson, v_cont);

        v_batch_count :=
            (bson_dollar_project(v_page,
                '{ "c": { "$size": { "$ifNull": [ "$cursor.nextBatch", [] ] } } }')
                ->> 'c')::int;
        v_total := v_total + v_batch_count;
        v_pages := v_pages + 1;
        SELECT COALESCE(string_agg(
            regexp_replace(value::text,
                '\{"\$numberInt": "(-?[0-9]+)"\}', '\1', 'g'),
            ',' ORDER BY ordinality), '')
        INTO v_batch_documents
        FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'nextBatch')
             WITH ORDINALITY;
        v_documents := v_documents || ' [' || v_batch_documents || ']';
        IF p_value_field IS NOT NULL THEN
            SELECT array_agg((value->p_value_field->>'$numberInt')::int ORDER BY ordinality)
            INTO v_batch_values
            FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'nextBatch')
                 WITH ORDINALITY;
            v_values := v_values || COALESCE(v_batch_values, '{}');
        END IF;
    END LOOP;

    IF v_total <> p_expected_count OR
       (p_expected_values IS NOT NULL AND v_values IS DISTINCT FROM p_expected_values) THEN
        RAISE EXCEPTION 'Expected % documents %, got % documents %',
            p_expected_count, p_expected_values, v_total, v_values;
    END IF;

    RETURN FORMAT('pages=%s docs=%s kind=%s%s', v_pages, v_total,
        CASE WHEN p_expected_streaming THEN 'streaming' ELSE 'file' END,
        CASE WHEN v_has_projection THEN ' projected=' || v_documents ELSE '' END);
END;
$$;

CREATE OR REPLACE FUNCTION remote_sorted_skip_report(
    p_find_spec text,
    p_getmore_spec text,
    p_expected_streaming bool,
    p_expected_type int,
    p_expected_values int[])
RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    v_page documentdb_core.bson;
    v_cont documentdb_core.bson;
    v_persist bool;
    v_pages int := 1;
    v_type int;
    v_values int[] := '{}';
    v_batch_values int[];
    v_documents text;
    v_batch_documents text;
    v_has_projection bool := p_find_spec::jsonb ? 'projection';
BEGIN
    SELECT cursorpage, continuation, persistconnection
    INTO v_page, v_cont, v_persist
    FROM find_cursor_first_page('dyncur_sp_db', p_find_spec::bson, 561);

    IF v_persist THEN
        RAISE EXCEPTION 'Coordinator must not hold a remote cursor portal';
    END IF;

    SELECT array_agg((value->'_id'->>'$numberInt')::int ORDER BY ordinality)
    INTO v_batch_values
    FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'firstBatch') WITH ORDINALITY;
    v_values := v_values || COALESCE(v_batch_values, '{}');
    SELECT COALESCE(string_agg(
        regexp_replace(value::text,
            '\{"\$numberInt": "(-?[0-9]+)"\}', '\1', 'g'),
        ',' ORDER BY ordinality), '')
    INTO v_batch_documents
    FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'firstBatch')
         WITH ORDINALITY;
    v_documents := '[' || v_batch_documents || ']';

    WHILE v_cont IS NOT NULL LOOP
        v_type :=
            (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type')::int;

        IF p_expected_streaming THEN
            -- A streaming worker continuation carries a "dc" scan position and no
            -- "qf" file state. No skip state is carried at all: the offset is
            -- consumed on the first page and cleared on every resume.
            IF v_type IS DISTINCT FROM p_expected_type OR
               (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NOT NULL THEN
                RAISE EXCEPTION 'Unexpected remote streaming state type %', v_type;
            END IF;
        ELSIF v_type IS NOT NULL OR
              (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NULL THEN
            RAISE EXCEPTION 'Expected remote file cursor continuation';
        END IF;

        SELECT cursorpage, continuation INTO v_page, v_cont
        FROM cursor_get_more('dyncur_sp_db', p_getmore_spec::bson, v_cont);

        SELECT array_agg((value->'_id'->>'$numberInt')::int ORDER BY ordinality)
        INTO v_batch_values
        FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'nextBatch') WITH ORDINALITY;
        v_values := v_values || COALESCE(v_batch_values, '{}');
        SELECT COALESCE(string_agg(
            regexp_replace(value::text,
                '\{"\$numberInt": "(-?[0-9]+)"\}', '\1', 'g'),
            ',' ORDER BY ordinality), '')
        INTO v_batch_documents
        FROM jsonb_array_elements((v_page::text::jsonb)->'cursor'->'nextBatch')
             WITH ORDINALITY;
        v_documents := v_documents || ' [' || v_batch_documents || ']';
        v_pages := v_pages + 1;
    END LOOP;

    IF v_values IS DISTINCT FROM p_expected_values THEN
        RAISE EXCEPTION 'Expected ids %, got %', p_expected_values, v_values;
    END IF;

    RETURN FORMAT('pages=%s ids=%s kind=%s%s', v_pages, v_values,
        CASE WHEN p_expected_streaming THEN 'streaming' ELSE 'file' END,
        CASE WHEN v_has_projection THEN ' projected=' || v_documents ELSE '' END);
END;
$$;

-- ===========================================================================
-- Helper UDF: EXPLAIN the first-page plan for a find or aggregate spec.
-- Auto-detects the entry point (find vs aggregate) from the spec's "aggregate"
-- key and routes through bson_aggregation_find / bson_aggregation_pipeline so a
-- single call works for both. run_explain_and_trim normalizes the volatile
-- distributed runtime details so the plan shape is deterministic.
-- ===========================================================================
CREATE OR REPLACE FUNCTION remote_explain_first_page(p_spec text)
    RETURNS SETOF text LANGUAGE plpgsql AS $fn$
DECLARE
    v_is_aggregate bool;
    v_first_fn text;
BEGIN
    v_is_aggregate := (bson_dollar_project(p_spec::documentdb_core.bson, '{ "aggregate": 1 }') ->> 'aggregate') IS NOT NULL;
    v_first_fn := CASE WHEN v_is_aggregate
                       THEN 'documentdb_api_catalog.bson_aggregation_pipeline'
                       ELSE 'documentdb_api_catalog.bson_aggregation_find' END;
    RETURN QUERY SELECT documentdb_distributed_test_helpers.run_explain_and_trim(
        format($q$EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document FROM %s('dyncur_sp_db', %L::documentdb_core.bson)$q$,
               v_first_fn, p_spec));
END;
$fn$;

-- ===========================================================================
-- example DynamicStreamingRemote cursor continuation
-- ===========================================================================
-- {
--     "qi": {
--         "$numberLong": "538"
--     },
--     "qp": false,
--     "qk": {
--         "$numberInt": "1"
--     },
--     "qr": {
--         "find": "remote_e2e_coll",
--         "filter": {},
--         "sort": {
--             "a": {
--                 "$numberInt": "1"
--             }
--         },
--         "projection": {
--             "_id": {
--                 "$numberInt": "1"
--             },
--             "a": {
--                 "$numberInt": "1"
--             }
--         },
--         "batchSize": {
--             "$numberInt": "10"
--         },
--         "hint": "idx_a"
--     },
--     "dc": {
--         "type": {
--             "$numberInt": "3"
--         },
--         "tbl": "documents_41001_4100002",
--         "tid": {
--             "$numberLong": "11"
--         },
--         "idx": "documents_rum_index_41002_4100002",
--         "sik": {
--             "$binary": {
--                 "base64": "BRAACwAAAA==",
--                 "subType": "00"
--             }
--         }
--     },
--     "dr": {
--         "$numberLong": "20224"
--     },
--     "numIters": {
--         "$numberInt": "1"
--     },
--     "sn": NOW_SYS_VARIABLE
-- }

-- ===========================================================================
-- Example DynamicFileCursorRemote continuation
-- ===========================================================================

-- {
--     "qi": {
--         "$numberLong": "538"
--     },
--     "qp": false,
--     "qk": {
--         "$numberInt": "1"
--     },
--     "qw": {
--         "find": "remote_e2e_coll",
--         "filter": {},
--         "sort": {
--             "b": {
--                 "$numberInt": "1"
--             }
--         },
--         "projection": {
--             "_id": {
--                 "$numberInt": "1"
--             },
--             "a": {
--                 "$numberInt": "1"
--             }
--         },
--         "batchSize": {
--             "$numberInt": "10"
--         },
--         "hint": "idx_a"
--     },
--     "dr": {
--         "$numberLong": "20224"
--     },
--     "qf": {
--         "$binary": {
--             "base64": "MAEAAHBnX2RvY3VtZW50ZGJfY3Vyc29yX2ZpbGVzL2N1cnNvcl81MjYzMjQwMzM1MzMzMzAwAAAAAAAAAAAAAAAAAAAAAAAAMgoAAA==",
--             "subType": "00"
--         }
--     },
--     "numIters": {
--         "$numberInt": "1"
--     },
--     "sn": NOW_SYS_VARIABLE
-- }


-- ---------------------------------------------------------------------------
-- Test R1: find({}), batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-NULLDB: the database name is supplied only via "$db" in the command
-- spec, so the function-level database argument is NULL (this is how documentdb's
-- internal command dispatch invokes the cursor entry points). The
-- remote-unsharded dynamic drain forwards the database name to the worker UDF;
-- a NULL database must be marshalled as a SQL NULL argument rather than a
-- non-null 0 pointer, otherwise the backend crashes while serializing the
-- remote-dispatch parameter. Drains first page + getMore with a NULL database.
--
-- Covers BOTH worker read sub-paths with a NULL database:
--   * sort {a:1} + idx_a  -> DynamicStreamingRemote (streaming worker drain)
--   * sort {b:1}          -> DynamicFileCursorRemote (file-based worker drain)
-- so the worker correctly recovers the database from "$db" in the spec on the
-- streaming path and ignores it on the file path.
--
-- The public *_cursor_first_page / cursor_get_more functions are STRICT, so a
-- NULL database short-circuits to a NULL result before reaching the C code. To
-- exercise the C path (as the internal dispatch does) we bind a non-strict
-- wrapper over the same underlying C symbols.
-- ---------------------------------------------------------------------------
CREATE OR REPLACE FUNCTION nulldb_find_first_page(
    database text, commandSpec documentdb_core.bson, cursorId int8 DEFAULT 0,
    OUT cursorPage documentdb_core.bson, OUT continuation documentdb_core.bson,
    OUT persistConnection bool, OUT cursorId int8)
RETURNS record LANGUAGE C VOLATILE
AS 'pg_documentdb', 'command_find_cursor_first_page';

CREATE OR REPLACE FUNCTION nulldb_cursor_get_more(
    database text, getMoreSpec documentdb_core.bson, continuationSpec documentdb_core.bson,
    OUT cursorPage documentdb_core.bson, OUT continuation documentdb_core.bson)
RETURNS record LANGUAGE C VOLATILE
AS 'pg_documentdb', 'command_cursor_get_more';

DO $$
DECLARE
    v_page      documentdb_core.bson;
    v_cont      documentdb_core.bson;
    v_pages     int;
    v_total     bigint;
    v_batch     bigint;
    v_case      record;
BEGIN
    FOR v_case IN
        SELECT 'streaming' AS label,
               '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "a": 1 }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a", "$db": "dyncur_sp_db" }' AS find_spec
        UNION ALL
        SELECT 'file' AS label,
               '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "b": 1 }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a", "$db": "dyncur_sp_db" }' AS find_spec
        ORDER BY label DESC
    LOOP
        SELECT fp.cursorPage, fp.continuation INTO v_page, v_cont
        FROM nulldb_find_first_page(
            NULL::text, v_case.find_spec::documentdb_core.bson, 538) fp;
        v_pages := 1;
        SELECT (bson_dollar_project(v_page,
            '{ "c": { "$size": { "$ifNull": ["$cursor.firstBatch", []] } } }') ->> 'c')::bigint
        INTO v_batch;
        v_total := v_batch;

        WHILE v_cont IS NOT NULL LOOP
            SELECT gm.cursorPage, gm.continuation INTO v_page, v_cont
            FROM nulldb_cursor_get_more(
                NULL::text,
                '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10, "$db": "dyncur_sp_db" }'::documentdb_core.bson,
                v_cont) gm;
            v_pages := v_pages + 1;
            SELECT (bson_dollar_project(v_page,
                '{ "c": { "$size": { "$ifNull": ["$cursor.nextBatch", []] } } }') ->> 'c')::bigint
            INTO v_batch;
            v_total := v_total + v_batch;
        END LOOP;

        RAISE NOTICE 'NULL-database remote drain (%): pages=%, total_docs=%',
            v_case.label, v_pages, v_total;
    END LOOP;
END $$;

-- ---------------------------------------------------------------------------
-- Test R2: find({ "a": { "$gt": 35 } }), batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { "a": { "$gt": 35 } }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R3: find({}) sort {a:1} batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "a": 1 }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R4: find({}) sort {b:1} batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "b": 1 }, "projection": { "_id": 1, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);


-- ---------------------------------------------------------------------------
-- Test R5: find({}) sort {a:1} "projection": { "_id": 0, "a": 1 } batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "a": 1 }, "projection": { "_id": 0, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R6: find({ "a": { "$gt": 35 } }), batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { "a": { "$gt": 35 } }, "projection": { "_id": 0, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R7: find({ "a": { "$gt": 35 } }), batchSize=10 — drain all 10 pages
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { "a": { "$gt": 35 } }, "sort": { "a": 1 },"projection": { "_id": 0, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);


-- ---------------------------------------------------------------------------
-- Test R8: find with _id range filter, PK scan, small batchSize=2
-- filter: { _id: { $gte: 10, $lte: 18 } }, 9 docs → 5 pages
-- No sort clause → streaming cursor (primary key scan)
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": {  "_id": { "$gte": 10, "$lte": 18 } },"projection": { "_id": 1}, "batchSize": 2, "hint": "_id_" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R9: _id range filter + ascending _id sort, PK scan, batchSize=2
-- filter: { _id: { $gte: 10, $lte: 18 } }, sort: { _id: 1 }
-- PK index satisfies sort → streaming cursor
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": {  "_id": { "$gte": 10, "$lte": 18 } }, "sort": { "_id": 1 },"projection": { "_id": 1}, "batchSize": 2 , "hint": "_id_"}',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R10: _id range filter + descending _id sort, PK backward scan, batchSize=2
-- filter: { _id: { $gte: 10, $lte: 18 } }, sort: { _id: -1 }
-- PK index satisfies descending sort → streaming cursor (backward scan)
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": {  "_id": { "$gte": 10, "$lte": 18 } }, "sort": { "_id": -1 },"projection": { "_id": 1}, "batchSize": 2, "hint": "_id_" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R11 (P1-8): find({}) skip>0 - worker file cursor fallback in the mini
-- suite. skip 40 over 95 docs → 55 rows drained across the getMore boundaries.
-- No sort clause; skip forces the persistent worker file cursor path.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "projection": { "_id": 1 }, "skip": 40, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Sorted positive limits: secondary and PK order stream on the worker; an
-- unindexed sort remains a worker file cursor.
-- ---------------------------------------------------------------------------
SELECT run_command_on_all_nodes(
    $$ALTER SYSTEM SET documentdb.enable_dynamic_cursor_with_skiplimit = 'on'$$);
SELECT run_command_on_all_nodes($$SELECT pg_reload_conf()$$);
CALL documentdb_distributed_test_helpers.wait_for_command_result_on_all_nodes(
    $$SELECT current_setting('documentdb.enable_dynamic_cursor_with_skiplimit')$$, 'on');

SELECT remote_sorted_limit_report(
    '{ "find": "remote_e2e_coll", "sort": { "a": 1 }, "projection": { "_id": 1, "a": 1 }, "hint": "idx_a", "limit": 5, "batchSize": 2 }',
    '{ "getMore": { "$numberLong": "543" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    true, 3, 5, 'a', ARRAY[1,2,3,4,5]) AS remote_secondary_sorted_limit;

SELECT remote_sorted_limit_report(
    '{ "find": "remote_e2e_coll", "filter": { "_id": { "$gte": 10, "$lte": 18 } }, "sort": { "_id": -1 }, "projection": { "_id": 1 }, "hint": "_id_", "limit": 5, "batchSize": 2 }',
    '{ "getMore": { "$numberLong": "543" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    true, 2, 5, '_id', ARRAY[18,17,16,15,14]) AS remote_pk_sorted_limit;

SELECT remote_sorted_limit_report(
    '{ "find": "remote_e2e_coll", "sort": { "b": 1 }, "projection": { "_id": 1, "b": 1 }, "hint": "idx_a", "limit": 5, "batchSize": 2 }',
    '{ "getMore": { "$numberLong": "543" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    false, 0, 5, '_id', ARRAY[1,10,11,12,13]) AS remote_runtime_sort_limit;

-- ---------------------------------------------------------------------------
-- Remote skip: the worker applies the offset once on the first page and clears
-- it on every resume. A re-applied offset would skip the same amount again from
-- the resumed position, so the ids are asserted per page rather than counted.
-- ---------------------------------------------------------------------------
-- PK-ordered skip streams on the worker: skip 3 then 6 rows from _id 4.
SELECT remote_sorted_skip_report(
    '{ "find": "remote_e2e_coll", "filter": { "_id": { "$lte": 20 } }, "sort": { "_id": 1 }, "projection": { "_id": 1 }, "hint": "_id_", "skip": 3, "limit": 6, "batchSize": 2 }',
    '{ "getMore": { "$numberLong": "561" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    true, 2, ARRAY[4,5,6,7,8,9]) AS remote_pk_sorted_skip;

-- Secondary-index ordered skip on the worker.
SELECT remote_sorted_skip_report(
    '{ "find": "remote_e2e_coll", "filter": { "a": { "$lte": 20 } }, "sort": { "a": 1 }, "projection": { "_id": 1, "a": 1 }, "hint": "idx_a", "skip": 4, "limit": 4, "batchSize": 3 }',
    '{ "getMore": { "$numberLong": "561" }, "collection": "remote_e2e_coll", "batchSize": 3 }',
    true, 3, ARRAY[5,6,7,8]) AS remote_secondary_sorted_skip;

-- Skip with no limit still streams and drains to the end of the filter range.
SELECT remote_sorted_skip_report(
    '{ "find": "remote_e2e_coll", "filter": { "_id": { "$lte": 8 } }, "sort": { "_id": 1 }, "projection": { "_id": 1 }, "hint": "_id_", "skip": 5, "batchSize": 2 }',
    '{ "getMore": { "$numberLong": "561" }, "collection": "remote_e2e_coll", "batchSize": 2 }',
    true, 2, ARRAY[6,7,8]) AS remote_skip_no_limit;

SELECT run_command_on_all_nodes(
    $$ALTER SYSTEM RESET documentdb.enable_dynamic_cursor_with_skiplimit$$);
SELECT run_command_on_all_nodes($$SELECT pg_reload_conf()$$);
CALL documentdb_distributed_test_helpers.wait_for_command_result_on_all_nodes(
    $$SELECT current_setting('documentdb.enable_dynamic_cursor_with_skiplimit')$$, 'off');

-- ---------------------------------------------------------------------------
-- Test R-AGG: aggregate pipeline on the same unsharded remote collection.
-- pipeline: [ { $match: { a: { $gt: 35 } } } ] with hint idx_a, batchSize 10.
-- The $match on {a:...} + hint "idx_a" forces the {a:1} index scan, mirroring
-- the find() tests but through the aggregate_cursor_first_page entry point.
-- The helper auto-detects the aggregate entry point from the "aggregate" key.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$gt": 80 } } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "idx_a", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-SEC-1: aggregate with $match range + $sort on secondary index.
-- pipeline: [ { $match: { a: { $gte: 50, $lte: 90 } } }, { $sort: { a: 1 } } ]
-- hint idx_a, batchSize 5.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$gte": 50, "$lte": 90 } } }, { "$sort": { "a": 1 } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "idx_a", "cursor": { "batchSize": 5 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 5 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-SEC-2: aggregate with $match equality on secondary index.
-- pipeline: [ { $match: { a: 42 } } ]
-- hint idx_a, batchSize 10.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": 42 } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "idx_a", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-SEC-3: aggregate with $match + $limit on secondary index.
-- pipeline: [ { $match: { a: { $lt: 20 } } }, { $limit: 3 } ]
-- hint idx_a, batchSize 10.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$lt": 20 } } }, { "$limit": 3 }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "idx_a", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-PRI-1: aggregate with $match range on _id (primary index).
-- pipeline: [ { $match: { _id: { $gt: 50 } } } ]
-- hint _id_, batchSize 10.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "_id": { "$gt": 50 } } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "_id_", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-PRI-2: aggregate with $match equality on _id (primary index).
-- pipeline: [ { $match: { _id: 25 } } ]
-- hint _id_, batchSize 10.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "_id": 25 } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "_id_", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-PRI-3: aggregate with $match _id range + $sort on primary index.
-- pipeline: [ { $match: { _id: { $gte: 10, $lte: 40 } } }, { $sort: { _id: -1 } } ]
-- hint _id_, batchSize 5.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "_id": { "$gte": 10, "$lte": 40 } } }, { "$sort": { "_id": -1 } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "_id_", "cursor": { "batchSize": 5 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 5 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-PRI-4: aggregate with $match _id $in on primary index.
-- pipeline: [ { $match: { _id: { $in: [5, 15, 25, 35, 45] } } } ]
-- hint _id_, batchSize 10.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "_id": { "$in": [5, 15, 25, 35, 45] } } }, { "$project": { "_id": 1, "a": 1 } } ], "hint": "_id_", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-1: $group — blocking stage, requires full scan.
-- Groups all docs by (a mod 10) and sums counts. Cannot stream.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$group": { "_id": { "$mod": ["$a", 10] }, "count": { "$sum": 1 } } } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-2: $group with $match — blocking due to $group.
-- Filters a > 20, then groups by (a mod 5) with $avg.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$gt": 20 } } }, { "$group": { "_id": { "$mod": ["$a", 5] }, "avgA": { "$avg": "$a" } } } ], "hint": "idx_a", "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-3: $sort on non-indexed field "b" — forces materialization.
-- Sort by "b" (string field, no index) requires full result set in memory/file.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$gt": 50 } } }, { "$sort": { "b": 1 } }, { "$project": { "_id": 1, "a": 1, "b": 1 } } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-4: $count — blocking, consumes entire input.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$gte": 10 } } }, { "$count": "total" } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-5: $sortByCount — blocking (combines $group + $sort).
-- Counts docs per (a mod 3) bucket, then sorts by count descending.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$sortByCount": { "$mod": ["$a", 3] } } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-6: $bucket — blocking, partitions into ranges.
-- Buckets values of "a" into [1,25,50,75,100] ranges with doc count.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$bucket": { "groupBy": "$a", "boundaries": [1, 25, 50, 75, 100], "default": "other", "output": { "count": { "$sum": 1 } } } } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-7: $group + $sort — double blocking.
-- Groups by (a mod 10), then sorts groups by sum descending.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$group": { "_id": { "$mod": ["$a", 10] }, "total": { "$sum": "$a" } } }, { "$sort": { "total": -1 } }, { "$project": { "_id": 1, "total": 1 } } ], "cursor": { "batchSize": 5 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 5 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Test R-AGG-NOSTREAM-8: $unwind + $group — non-streamable pipeline.
-- Splits "b" conceptually (here just groups post-unwind for blocking behavior).
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$match": { "a": { "$lte": 30 } } }, { "$addFields": { "tags": ["$b", "extra"] } }, { "$unwind": "$tags" }, { "$group": { "_id": "$tags", "count": { "$sum": 1 } } } ], "cursor": { "batchSize": 10 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);


-- ---------------------------------------------------------------------------
-- Test R-AGG-COUNT-0A: $count with batchSize 0 on a populated collection.
-- A zero first-batch size returns an empty firstBatch plus a cursor; the
-- getMore then drains the single { n: <count> } document. Exercises the
-- remote-unsharded drain of a blocking ($count) pipeline with batchSize 0.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$count": "n" } ], "cursor": { "batchSize": 0 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- Show the actual { n: <count> } document the count pipeline returns.
DO $$
DECLARE
    v_page documentdb_core.bson;
    v_cont documentdb_core.bson;
BEGIN
    SELECT fp.cursorPage, fp.continuation INTO v_page, v_cont
    FROM aggregate_cursor_first_page('dyncur_sp_db',
        '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$count": "n" } ], "cursor": { "batchSize": 0 } }'::documentdb_core.bson,
        538) fp;
    RAISE NOTICE 'count first page: %', bson_dollar_project(v_page, '{ "cursor.firstBatch": 1 }');
    WHILE v_cont IS NOT NULL LOOP
        SELECT gm.cursorPage, gm.continuation INTO v_page, v_cont
        FROM cursor_get_more('dyncur_sp_db',
            '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }'::documentdb_core.bson,
            v_cont) gm;
        RAISE NOTICE 'count batch: %', bson_dollar_project(v_page, '{ "cursor.nextBatch": 1 }');
    END LOOP;
END $$;

-- Setup: an empty (but existing) remote-unsharded collection.
SELECT documentdb_api.drop_collection('dyncur_sp_db', 'remote_e2e_empty_coll');
SELECT documentdb_api.create_collection('dyncur_sp_db', 'remote_e2e_empty_coll');
CALL documentdb_distributed_test_helpers.place_collection_on_node('dyncur_sp_db', 'remote_e2e_empty_coll', 1);
ANALYZE;

-- ---------------------------------------------------------------------------
-- Test R-AGG-COUNT-0B: $count with batchSize 0 on an EMPTY collection.
-- Regression for the empty-shard drain: the worker UDF must run exactly once
-- even when the shard has no rows, so the pipeline is evaluated on the worker
-- rather than the coordinator synthesizing a result without ever dispatching.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_empty_coll", "pipeline": [ { "$count": "n" } ], "cursor": { "batchSize": 0 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_empty_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- Show the count pipeline result on the empty collection.
DO $$
DECLARE
    v_page documentdb_core.bson;
    v_cont documentdb_core.bson;
BEGIN
    SELECT fp.cursorPage, fp.continuation INTO v_page, v_cont
    FROM aggregate_cursor_first_page('dyncur_sp_db',
        '{ "aggregate": "remote_e2e_empty_coll", "pipeline": [ { "$count": "n" } ], "cursor": { "batchSize": 0 } }'::documentdb_core.bson,
        538) fp;
    RAISE NOTICE 'empty count first page: %', bson_dollar_project(v_page, '{ "cursor.firstBatch": 1 }');
    WHILE v_cont IS NOT NULL LOOP
        SELECT gm.cursorPage, gm.continuation INTO v_page, v_cont
        FROM cursor_get_more('dyncur_sp_db',
            '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_empty_coll", "batchSize": 10 }'::documentdb_core.bson,
            v_cont) gm;
        RAISE NOTICE 'empty count batch: %', bson_dollar_project(v_page, '{ "cursor.nextBatch": 1 }');
    END LOOP;
END $$;


-- ===========================================================================
-- SECTION R-SingleBatch: a singleBatch find/aggregate must return exactly one
-- batch and close the cursor on the remote-unsharded path — never a worker-side
-- persisted/file cursor that drains the whole result. Verified by counting: a
-- single page is drained (kind=Done, no getMore) holding the requested batch,
-- for both a streamable query and a non-streamable ($group) one.
-- ===========================================================================
-- find singleBatch, streamable {a:1} sort, batchSize 5 => one batch of 5, closed.
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "a": 1 }, "projection": { "_id": 1, "a": 1 }, "singleBatch": true, "batchSize": 5, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 5 }',
    false  -- print continuation token
);
-- aggregate singleBatch, non-streamable $group, batchSize 5 => one batch, closed.
SELECT remote_drain_and_report(
    '{ "aggregate": "remote_e2e_coll", "pipeline": [ { "$group": { "_id": { "$mod": ["$a", 5] }, "count": { "$sum": 1 } } }, { "$sort": { "_id": 1 } } ], "cursor": { "singleBatch": true, "batchSize": 5 } }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 5 }',
    false  -- print continuation token
);


-- ===========================================================================
-- SECTION R-PointLookup: point _id lookup + sort on a non-indexed field, batchSize 1
-- A fresh remote-unsharded collection holding 100 documents (string _ids plus a
-- createdDateTime), including the specific _id the query targets. Reproduces a
-- customer-shaped find({ _id: <string> }).sort({ createdDateTime: -1 }) drained
-- one document per page through the remote-unsharded path.
-- ===========================================================================
SELECT documentdb_api.drop_collection('dyncur_sp_db', 'pointLookup');

-- The specific document the query targets.
SELECT documentdb_api.insert_one('dyncur_sp_db', 'pointLookup',
    '{ "_id": "dsdsdasdasdasdadewe68676wqeeq", "createdDateTime": { "$date": { "$numberLong": "1744859493000" } }, "app": "iconic" }');

-- 99 more documents to bring the collection to 100 records.
SELECT COUNT(documentdb_api.insert_one('dyncur_sp_db', 'pointLookup',
    FORMAT('{ "_id": "pointLookup_%s", "createdDateTime": { "$date": { "$numberLong": "%s" } }, "app": "doc_%s" }',
        i, 1744859493000 + i * 1000, i)::documentdb_core.bson))
FROM generate_series(1, 99) AS i;

CALL documentdb_distributed_test_helpers.place_collection_on_node('dyncur_sp_db', 'pointLookup', 1);

ANALYZE;

-- ---------------------------------------------------------------------------
-- Test R-PointLookup: find({ _id: "dsds..." }) sort { createdDateTime: -1 }, batchSize 1
-- A unique-_id point lookup returns a single document; with batchSize 1 it
-- drains in one page through the remote-unsharded path.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "pointLookup", "filter": { "_id": "dsdsdasdasdasdadewe68676wqeeq" }, "sort": { "createdDateTime": -1 }, "batchSize": 1 }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "pointLookup", "batchSize": 1 }',
    false  -- print continuation token
);

-- ---------------------------------------------------------------------------
-- Prove the pointLookup collection maps to shard table documents_42003_4200006
-- (the table the EXPLAIN below references) and that its shard is placed on the
-- remote worker node. A collection's logical Citus table is
-- documentdb_data.documents_<collection_id>; its single unsharded shard is
-- documents_<collection_id>_<shardid>.
-- ---------------------------------------------------------------------------
SELECT collection_id AS pointlookup_id FROM documentdb_api_catalog.collections
    WHERE database_name = 'dyncur_sp_db' AND collection_name = 'pointLookup' \gset

SELECT format('documents_%s_%s', :'pointlookup_id', s.shardid) AS shard_table,
       n.nodename,
       n.nodeport
FROM pg_dist_shard s
    JOIN pg_dist_placement p USING (shardid)
    JOIN pg_dist_node n USING (groupid)
WHERE s.logicalrelid = ('documentdb_data.documents_' || :'pointlookup_id')::regclass;

-- ---------------------------------------------------------------------------
-- Test R-PointLookup EXPLAIN: plan shape for the point _id lookup + sort.
-- createdDateTime is not indexed, so the planner adds a Sort node over the
-- _id point lookup; the scan is dispatched to the remote worker.
-- ---------------------------------------------------------------------------
SELECT remote_explain_first_page('{ "find": "pointLookup", "filter": { "_id": "dsdsdasdasdasdadewe68676wqeeq" }, "sort": { "createdDateTime": -1 }, "batchSize": 1 }');

BEGIN;
SET LOCAL client_min_messages TO WARNING;
SELECT documentdb_api.shard_collection('dyncur_sp_db','remote_e2e_coll', '{"_id":"hashed"}', false);
END;
ANALYZE;

-- ---------------------------------------------------------------------------
-- Test R-SHARDED-FALLBACK: collection sharded after cursor tests; verify local fallback
-- After shard_collection(), isShardRemote becomes false → coordinator handles
-- query locally. Verifies remote unsharded path is not taken for sharded colls.
-- ---------------------------------------------------------------------------
SELECT remote_drain_and_report(
    '{ "find": "remote_e2e_coll", "filter": { }, "sort": { "a": 1 }, "projection": { "_id": 0, "a": 1 }, "batchSize": 10, "hint": "idx_a" }',
    '{ "getMore": { "$numberLong": "538" }, "collection": "remote_e2e_coll", "batchSize": 10 }',
    false  -- print continuation token
);

-- ===========================================================================
-- SECTION R-RUNTIME-SORT: the planner picks a runtime Sort (persistent cursor)
-- instead of forcing the streaming index-order plan.
--
-- planner keep runtime-sort candidate paths whenever per-collection planner
-- statistics are available for the collection, instead of pruning every
-- candidate but the index-order path. With honest pathkeys the planner adds (and
-- costs) a runtime Sort on top of the cheapest unordered scan (served as a
-- primary-key scan); for a full-collection sort that beats a full ordered-index
-- scan, so the outermost plan node is a Sort (not a bare streaming CustomScan)
-- and the query is served by a persistent cursor. With statistics disabled the
-- planner has no reliable
-- estimates, so the dynamic-cursor planner keeps forcing the index-order
-- streaming plan for the same query.
-- ===========================================================================
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SET documentdb.enableCompositeIndexPlanner TO on;
SET documentdb.enablePlannerStatisticsNewCollections TO on;

SELECT documentdb_api.drop_collection('dyncur_sp_db', 'runtime_sort_coll');

-- val is scrambled across the id range so a broken sort would be detectable.
SELECT COUNT(documentdb_api.insert_one('dyncur_sp_db', 'runtime_sort_coll',
    FORMAT('{ "_id": %s, "val": %s }', i, (i * 37) % 500)::documentdb_core.bson))
FROM generate_series(1, 500) AS i;

SELECT documentdb_api_internal.create_indexes_non_concurrently('dyncur_sp_db',
    '{"createIndexes": "runtime_sort_coll", "indexes": [{"key": {"val": 1}, "name": "idx_val_asc", "enableOrderedIndex": true}]}', true);

CALL documentdb_distributed_test_helpers.place_collection_on_node('dyncur_sp_db', 'runtime_sort_coll', 1);

-- Reporter: drain the cursor fully and report only the deterministic signal —
-- whether the plan streamed (index-order) or fell back to a persistent runtime
-- Sort, and for the persistent case whether the worker materialized a
-- file-based cursor — plus the drained doc count and whether the values came
-- back sorted.
CREATE OR REPLACE FUNCTION runtime_sort_report(p_find text)
    RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    v_page    documentdb_core.bson;
    v_cont    documentdb_core.bson;
    v_persist bool;
    v_kind    text;
    v_file    text;
    v_vals    int[] := '{}';
    v_arr     int[];
BEGIN
    SELECT cursorPage, continuation, persistconnection INTO v_page, v_cont, v_persist
    FROM find_cursor_first_page('dyncur_sp_db', p_find::documentdb_core.bson, 538);

    -- A streaming worker cursor carries wc.dc.type. Anything else is a persistent
    -- cursor that materialized a runtime Sort on the worker; a persistent cursor
    -- that carries a wc.qf file-state binary is file-based, otherwise it is a
    -- held portal.
    IF (bson_dollar_project(v_cont, '{ "wc.dc.type": 1 }') ->> 'wc.dc.type') IS NOT NULL THEN
        v_kind := 'streaming (index order)';
        v_file := 'n/a';
    ELSE
        v_kind := 'persistent (runtime sort)';
        v_file := CASE WHEN (bson_dollar_project(v_cont, '{ "wc.qf": 1 }') ->> 'wc.qf') IS NOT NULL
                       THEN 'true' ELSE 'false' END;
    END IF;

    SELECT array_agg((e -> 'val' ->> '$numberInt')::int ORDER BY ord)
    INTO v_arr FROM jsonb_array_elements((v_page::text::jsonb) -> 'cursor' -> 'firstBatch') WITH ORDINALITY AS t(e, ord);
    v_vals := v_vals || COALESCE(v_arr, '{}');

    WHILE v_cont IS NOT NULL LOOP
        SELECT cursorPage, continuation INTO v_page, v_cont
        FROM cursor_get_more('dyncur_sp_db',
            '{ "getMore": { "$numberLong": "538" }, "collection": "runtime_sort_coll", "batchSize": 100 }'::documentdb_core.bson, v_cont);
        SELECT array_agg((e -> 'val' ->> '$numberInt')::int ORDER BY ord)
        INTO v_arr FROM jsonb_array_elements((v_page::text::jsonb) -> 'cursor' -> 'nextBatch') WITH ORDINALITY AS t(e, ord);
        v_vals := v_vals || COALESCE(v_arr, '{}');
    END LOOP;

    RETURN format('kind=%s, file_based=%s, docs=%s, sorted_ascending=%s',
        v_kind, v_file, array_length(v_vals, 1),
        v_vals = (SELECT array_agg(x ORDER BY x) FROM unnest(v_vals) x));
END;
$$;

-- Case 1: per-collection statistics enabled → the planner is free to choose the
-- cheaper seq-scan + runtime Sort, which is served by a persistent cursor (the
-- order-providing index scan no longer wins on cost). The values still come back
-- fully sorted.
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SELECT documentdb_api.coll_mod('dyncur_sp_db', 'runtime_sort_coll',
    '{ "collMod": "runtime_sort_coll", "enableStats": true }');
ANALYZE;

SELECT runtime_sort_report('{ "find": "runtime_sort_coll", "filter": { }, "sort": { "val": 1 }, "projection": { "_id": 0, "val": 1 }, "batchSize": 100 }')
    AS with_statistics;
