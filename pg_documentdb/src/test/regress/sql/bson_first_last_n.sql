/* Copyright (c) Microsoft Corporation. All rights reserved.
 * Licensed under the MIT License. SPDX-License-Identifier: MIT
 */
SET search_path TO documentdb_api, documentdb_api_catalog, documentdb_api_internal, documentdb_core, public;
SET documentdb.next_collection_id TO 3700;
SET documentdb.next_collection_index_id TO 3700;
SET max_parallel_workers_per_gather = 0;

-- ============================================================================
-- ========== Retention and Boundaries ==========
-- ============================================================================
-- Keep the first or last N inputs in order without allocating N slots up front.

-- === FirstN keeps the prefix; lastN keeps the suffix ===
SELECT bsonfirstnwithexpr(document, 3, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 3, '{"":"$v"}', NULL, NULL)
FROM (SELECT format('{"v":%s}', value)::bson document FROM generate_series(1, 40) value) documents;

-- === N=1 and lastN growth beyond the initial capacity ===
SELECT bsonfirstnwithexpr(document, 1, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 1, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 20, '{"":"$v"}', NULL, NULL)
FROM (SELECT format('{"v":%s}', value)::bson document FROM generate_series(1, 40) value) documents;

-- === Empty input returns empty arrays ===
SELECT bsonfirstnwithexpr(document, 3, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 3, '{"":"$v"}', NULL, NULL)
FROM (SELECT '{}'::bson document WHERE false) documents;

-- === Huge N with one input avoids eager allocation ===
SELECT bsonfirstnwithexpr('{"v":1}', 9223372036854775807, '{"":"$v"}', NULL, NULL);

-- === Both state variants match slices across growth and wraparound boundaries ===
WITH cases AS (
    SELECT n, length FROM unnest(ARRAY[2,16,17,32,33]) n
    CROSS JOIN LATERAL unnest(ARRAY[0,1,n-1,n,n+1,3*n+1]) length
), results AS (
    SELECT n, length, aggregates.*,
           ARRAY(SELECT value FROM generate_series(1,least(n,length)) value) expected_first,
           ARRAY(SELECT value FROM generate_series(greatest(1,length-n+1),length) value) expected_last
    FROM cases CROSS JOIN LATERAL (
        SELECT bsonfirstnwithexpr(format('{"v":%s}', value)::bson, n, '{"":"$v"}', NULL, NULL ORDER BY value) first_value,
               bsonlastnwithexpr(format('{"v":%s}', value)::bson, n, '{"":"$v"}', NULL, NULL ORDER BY value) last_value,
               bsonfirstnwithexprinternal(format('{"v":%s}', value)::bson, n, '{"":"$v"}', NULL, NULL ORDER BY value) first_internal,
               bsonlastnwithexprinternal(format('{"v":%s}', value)::bson, n, '{"":"$v"}', NULL, NULL ORDER BY value) last_internal
        FROM generate_series(1,length) value
    ) aggregates
)
SELECT count(*) AS cases,
    bool_and(first_value IS NOT DISTINCT FROM json_build_object('',expected_first)::text::bson AND first_internal IS NOT DISTINCT FROM first_value) AS first_ok,
    bool_and(last_value IS NOT DISTINCT FROM json_build_object('',expected_last)::text::bson AND last_internal IS NOT DISTINCT FROM last_value) AS last_ok
FROM results;

-- ============================================================================
-- ========== NULL and BSON Fidelity ==========
-- ============================================================================
-- NULL slots count toward N; retained values keep their BSON shape and type.

-- === SQL NULL, null fields, and missing fields differ from empty containers ===
SELECT bsonfirstnwithexpr(document, 10, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 3, '{"":"$v"}', NULL, NULL)
FROM (VALUES (NULL::bson), ('{"v":null}'::bson), ('{}'::bson), ('{"v":[]}'::bson), ('{"v":{}}'::bson)) documents(document);

-- === A zero-leading varlena header is not a NULL slot ===
SELECT bsonfirstnwithexpr(document, 2, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 2, '{"":"$v"}', NULL, NULL)
FROM (VALUES (('{"_id":1,"v":"' || repeat('x',38) || '"}')::bson), (NULL::bson), ('{"v":2}'::bson)) documents(document);

-- === Duplicates and NULL eviction preserve positions; only documents evaluate ===
WITH documents(position, document) AS (
    VALUES (1,'{"v":7}'::bson), (2,NULL::bson), (3,'{}'::bson),
           (4,'{"v":7}'::bson), (5,'{"v":7}'::bson), (6,NULL::bson)
)
SELECT bsonfirstnwithexpr(document, 3, '{"":"$v"}', NULL, NULL ORDER BY position),
       bsonlastnwithexpr(document, 3, '{"":"$v"}', NULL, NULL ORDER BY position),
       bsonfirstnwithexprinternal(document, 3, '{"":{"$ifNull":["$v",99]}}', NULL, NULL ORDER BY position),
       bsonlastnwithexprinternal(document, 3, '{"":{"$ifNull":["$v",99]}}', NULL, NULL ORDER BY position)
FROM documents;

-- === All-NULL input retains N NULL slots ===
SELECT bsonfirstnwithexpr(document, 2, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexprinternal(document, 2, '{"":"$v"}', NULL, NULL)
FROM (VALUES (NULL::bson),(NULL::bson),(NULL::bson)) documents(document);

-- === Missing fields finalize as null ===
SELECT bsonfirstnwithexprinternal(document, 2, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexpr(document, 2, '{"":"$v"}', NULL, NULL)
FROM (VALUES ('{}'::bson),('{}'::bson),('{}'::bson)) documents(document);

-- === Nested values, BSON scalar types, and literal null survive finalization ===
WITH documents(document) AS (
    VALUES ('{"nested":{"array":[1,null,{"k":"v"}]},"long":{"$numberLong":"42"},"decimal":{"$numberDecimal":"1.25"},"date":{"$date":{"$numberLong":"0"}},"binary":{"$binary":{"base64":"AQID","subType":"00"}}}'::bson)
)
SELECT bsonfirstnwithexpr(document, 2, '{"":"$$ROOT"}', NULL, NULL),
       bsonlastnwithexprinternal(document, 2, '{"":"$nested.array"}', NULL, NULL),
       bsonfirstnwithexprinternal(document, 2, '{"":null}', NULL, NULL)
FROM documents;

-- ============================================================================
-- ========== Expression Evaluation ==========
-- ============================================================================
-- Evaluate only retained documents at finalization, so discarded errors stay silent.

-- === FirstN skips an error after its retained prefix ===
SELECT bsonfirstnwithexpr(document, 1, '{"":{"$divide":[12,"$v"]}}', NULL, NULL)
FROM (VALUES ('{"v":2}'::bson), ('{"v":0}'::bson)) documents(document);

-- === LastN skips an error evicted from its retained suffix ===
SELECT bsonlastnwithexpr(document, 1, '{"":{"$divide":[12,"$v"]}}', NULL, NULL)
FROM (VALUES ('{"v":0}'::bson), ('{"v":3}'::bson)) documents(document);

-- === FirstN raises an error in a retained document ===
SELECT bsonfirstnwithexpr('{"v":0}', 1, '{"":{"$divide":[12,"$v"]}}', NULL, NULL);

-- === Internal lastN raises an error in a retained document ===
SELECT bsonlastnwithexprinternal('{"v":0}', 1, '{"":{"$divide":[12,"$v"]}}', NULL, NULL);

-- ============================================================================
-- ========== Window Frames ==========
-- ============================================================================
-- Repeated finalization must preserve state as frames grow, restart, or empty.

-- === Growing, sliding, and empty frames finalize repeatedly ===
SELECT value,
    bsonfirstnwithexpr(document, 2, '{"":"$v"}', NULL, NULL) OVER (ORDER BY value ROWS BETWEEN 2 PRECEDING AND CURRENT ROW),
    bsonlastnwithexpr(document, 2, '{"":"$v"}', NULL, NULL) OVER (ORDER BY value ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW),
    bsonfirstnwithexprinternal(document, 2, '{"":"$v"}', NULL, NULL) OVER (ORDER BY value ROWS BETWEEN 1 PRECEDING AND 1 PRECEDING)
FROM (SELECT value, format('{"v":%s}', value)::bson document FROM generate_series(1,5) value) documents;

-- === Both variants match frame slices with variables and partition resets ===
CREATE FUNCTION first_last_n_window_checks() RETURNS TABLE(frame text, matches boolean)
LANGUAGE plpgsql AS $function$
DECLARE frame_spec text;
BEGIN
    FOREACH frame_spec IN ARRAY ARRAY[
        -- === Whole-partition frame ===
        'ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING',
        -- === Growing prefix ===
        'ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW',
        -- === Sliding frame smaller than N ===
        'ROWS BETWEEN 1 PRECEDING AND CURRENT ROW',
        -- === Sliding frame equal to N ===
        'ROWS BETWEEN 2 PRECEDING AND CURRENT ROW',
        -- === Sliding frame larger than N ===
        'ROWS BETWEEN 4 PRECEDING AND CURRENT ROW',
        -- === Shrinking suffix ===
        'ROWS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING',
        -- === Following frame becomes empty ===
        'ROWS BETWEEN 1 FOLLOWING AND 2 FOLLOWING',
        -- === Single-row frame ===
        'ROWS BETWEEN CURRENT ROW AND CURRENT ROW'
    ] LOOP
        frame := frame_spec;
        EXECUTE format($query$
            WITH documents AS (
                SELECT partition_id, position,
                       CASE WHEN position %% 4 = 0 THEN NULL::bson ELSE
                           json_build_object('v',position,'payload',repeat(partition_id::text,3000))::text::bson END document,
                       CASE WHEN position %% 4 = 0 THEN NULL::text ELSE
                           repeat(partition_id::text,3000) || (position+10)::text END expected
                FROM generate_series(1,3) partition_id CROSS JOIN generate_series(1,9) position
            ), windows AS (
                SELECT array_agg(expected) OVER current_frame expected,
                       bsonfirstnwithexpr(document,3,'{"":{"$concat":["$payload",{"$toString":{"$add":["$v","$$offset"]}}]}}','{"let":{"offset":10}}',NULL) OVER current_frame first_value,
                       bsonlastnwithexpr(document,3,'{"":{"$concat":["$payload",{"$toString":{"$add":["$v","$$offset"]}}]}}','{"let":{"offset":10}}',NULL) OVER current_frame last_value,
                       bsonfirstnwithexprinternal(document,3,'{"":{"$concat":["$payload",{"$toString":{"$add":["$v","$$offset"]}}]}}','{"let":{"offset":10}}',NULL) OVER current_frame first_internal,
                       bsonlastnwithexprinternal(document,3,'{"":{"$concat":["$payload",{"$toString":{"$add":["$v","$$offset"]}}]}}','{"let":{"offset":10}}',NULL) OVER current_frame last_internal
                FROM documents WINDOW current_frame AS (PARTITION BY partition_id ORDER BY position %s)
            )
            SELECT bool_and(
                first_value IS NOT DISTINCT FROM json_build_object('',coalesce(expected[1:3],ARRAY[]::text[]))::text::bson AND first_internal IS NOT DISTINCT FROM first_value AND
                last_value IS NOT DISTINCT FROM json_build_object('',coalesce(expected[greatest(1,cardinality(expected)-2):cardinality(expected)],ARRAY[]::text[]))::text::bson AND last_internal IS NOT DISTINCT FROM last_value)
            FROM windows
        $query$, frame_spec) INTO matches;
        RETURN NEXT;
    END LOOP;
END;
$function$;
SELECT * FROM first_last_n_window_checks();
DROP FUNCTION first_last_n_window_checks();

-- ============================================================================
-- ========== Serialization and Combine ==========
-- ============================================================================
-- Preserve ordered retention and configuration across independently owned states.

-- Helpers expose partial states and their combination without finalizing early.
CREATE AGGREGATE first_n_partial(bson, bigint, bson, bson, text)
    (SFUNC = bson_firstn_with_expr_transition, STYPE = bsonfirstlastnstate);
CREATE AGGREGATE last_n_partial(bson, bigint, bson, bson, text)
    (SFUNC = bson_lastn_with_expr_transition, STYPE = bsonfirstlastnstate);
CREATE AGGREGATE first_n_merge(bsonfirstlastnstate)
    (SFUNC = bson_firstn_with_expr_combine, STYPE = bsonfirstlastnstate, FINALFUNC = bson_firstn_lastn_with_expr_final);
CREATE AGGREGATE last_n_merge(bsonfirstlastnstate)
    (SFUNC = bson_lastn_with_expr_combine, STYPE = bsonfirstlastnstate, FINALFUNC = bson_firstn_lastn_with_expr_final);
CREATE AGGREGATE first_n_merge_partial(bsonfirstlastnstate)
    (SFUNC = bson_firstn_with_expr_combine, STYPE = bsonfirstlastnstate);
CREATE AGGREGATE last_n_merge_partial(bsonfirstlastnstate)
    (SFUNC = bson_lastn_with_expr_combine, STYPE = bsonfirstlastnstate);

-- === Round-trip partials combine in order and retain NULL slots ===
WITH partials AS (
    SELECT partition, first_n_partial(document, 3, '{"":"$v"}', NULL, NULL)::text state
    FROM (VALUES (1,'{"v":1}'::bson), (1,NULL::bson), (2,'{"v":3}'::bson), (2,'{"v":4}'::bson)) documents(partition,document)
    GROUP BY partition)
SELECT first_n_merge(state::bsonfirstlastnstate),
       last_n_merge(state::bsonfirstlastnstate)
FROM (SELECT state FROM partials ORDER BY partition) ordered_partials;

-- === Wrapped lastN state survives a round trip ===
SELECT last_n_merge(state::bsonfirstlastnstate)
FROM (SELECT last_n_partial(format('{"v":%s}', value)::bson, 3, '{"":"$v"}', NULL, NULL)::text state
      FROM generate_series(1,40) value) partials;

-- === Extended JSON output includes state configuration and retained documents ===
SET documentdb_core.bsonUseEJson = on;
SELECT first_n_partial('{"v":"a"}', 2, '{"":"$v"}', NULL, NULL)::text;
RESET documentdb_core.bsonUseEJson;

-- === Combining only NULL states returns empty arrays ===
SELECT first_n_merge(NULL::bsonfirstlastnstate), last_n_merge(NULL::bsonfirstlastnstate);

-- === Partial, full, and wrapped states preserve ordered reassociation ===
-- Sort serialized text, never the pointer-bearing state itself.
CREATE FUNCTION first_last_n_combine_checks() RETURNS int LANGUAGE plpgsql AS $function$
DECLARE
    left_count int; right_count int; use_last boolean; partial_name text; merge_name text;
    states text[]; expected int[]; result bson; associated bson; completed int := 0;
BEGIN
    FOREACH use_last IN ARRAY ARRAY[false,true] LOOP
        partial_name := CASE WHEN use_last THEN 'last_n_partial' ELSE 'first_n_partial' END;
        merge_name := CASE WHEN use_last THEN 'last_n_merge' ELSE 'first_n_merge' END;
        FOREACH left_count IN ARRAY ARRAY[0,1,3,8] LOOP
            FOREACH right_count IN ARRAY ARRAY[0,1,3,8] LOOP
                EXECUTE format($query$
                    SELECT array_agg(state ORDER BY part) FROM (
                        SELECT part, %I(format('{"v":%%s}',value)::bson,3,'{"":"$v"}',NULL,NULL ORDER BY value)::text state
                        FROM (VALUES (1,1,$1),(2,101,$2),(3,201,2)) chunks(part,start_value,length)
                        CROSS JOIN LATERAL generate_series(start_value,start_value+length-1) value GROUP BY part
                    ) partials
                $query$, partial_name) INTO states USING left_count,right_count;
                SELECT array_agg(value ORDER BY value) INTO expected FROM (
                    SELECT generate_series(1,left_count) value UNION ALL
                    SELECT generate_series(101,100+right_count) UNION ALL SELECT 201 UNION ALL SELECT 202
                ) documents;
                expected := CASE WHEN use_last THEN expected[greatest(1,cardinality(expected)-2):cardinality(expected)] ELSE expected[1:3] END;
                EXECUTE format('SELECT %I(state::bsonfirstlastnstate) FROM (SELECT state FROM unnest($1) WITH ORDINALITY partials(state,position) ORDER BY position) ordered',merge_name)
                    INTO result USING states;
                EXECUTE format($query$
                    SELECT %I(state::bsonfirstlastnstate) FROM (
                        SELECT 0 position, $1[1] state
                        UNION ALL SELECT 1, (SELECT %I(state::bsonfirstlastnstate)::text FROM
                            (SELECT state FROM unnest($1[2:3]) WITH ORDINALITY partials(state,position) ORDER BY position) ordered)
                        ORDER BY position
                    ) combined
                $query$,merge_name,merge_name || '_partial') INTO associated USING states;
                IF result IS DISTINCT FROM json_build_object('',expected)::text::bson OR associated IS DISTINCT FROM result THEN
                    RAISE EXCEPTION 'Combine mismatch: last %, left %, right %',use_last,left_count,right_count;
                END IF;
                completed := completed+1;
            END LOOP;
        END LOOP;
    END LOOP;
    RETURN completed;
END;
$function$;
SELECT first_last_n_combine_checks() AS combine_cases_passed;
DROP FUNCTION first_last_n_combine_checks();

-- === NULL and empty states do not alter retained documents ===
WITH partials(position,state) AS (
    VALUES (1,NULL::text),
           (2,'{"version":1,"n":{"$numberLong":"2"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[]}'),
           (3,'{"version":1,"n":{"$numberLong":"2"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{"v":7},null]}'),
           (4,NULL::text)
)
SELECT first_n_merge(state::bsonfirstlastnstate),last_n_merge(state::bsonfirstlastnstate)
FROM (SELECT state FROM partials ORDER BY position) ordered;

-- === Combine rejects mismatched N ===
SELECT first_n_merge(state::bsonfirstlastnstate) FROM (
    SELECT json_build_object('version',1,'n',json_build_object('$numberLong',limit_value::text),
                            'input',json_build_object('','$v'),'variables',NULL,'collation',NULL,'documents',json_build_array(json_build_object('v',1)))::text state
    FROM (VALUES (2),(3)) limits(limit_value)
) partials;

-- === FirstN combine discards a partial state's error-producing document ===
WITH partials AS (
    SELECT position,first_n_partial(format('{"v":%s}',value)::bson,1,'{"":{"$divide":[12,"$v"]}}',NULL,NULL)::text state
    FROM (VALUES (1,2),(2,0)) documents(position,value) GROUP BY position
)
SELECT first_n_merge(state::bsonfirstlastnstate) FROM (SELECT state FROM partials ORDER BY position) ordered;

-- === LastN combine evicts a partial state's error-producing document ===
WITH partials AS (
    SELECT position,last_n_partial(format('{"v":%s}',value)::bson,1,'{"":{"$divide":[12,"$v"]}}',NULL,NULL)::text state
    FROM (VALUES (1,0),(2,3)) documents(position,value) GROUP BY position
)
SELECT last_n_merge(state::bsonfirstlastnstate) FROM (SELECT state FROM partials ORDER BY position) ordered;

-- === Variables, collation, and nested values survive state round trips ===
SET documentdb_core.enableCollation = on;
SET documentdb_core.bsonUseEJson = on;
WITH partials AS (
    SELECT position,first_n_partial(document,2,'{"":{"matched":{"$eq":["$v","$$target"]},"nested":"$nested"}}',
                                   '{"let":{"target":"A"}}','en@colStrength=primary')::text state
    FROM (VALUES (1,'{"v":"a","nested":[1,{"k":"x"}]}'::bson),(2,'{"v":"A","nested":[null]}'::bson)) documents(position,document)
    GROUP BY position
)
SELECT first_n_merge(state::bsonfirstlastnstate),last_n_merge(state::bsonfirstlastnstate)
FROM (SELECT state FROM partials ORDER BY position) ordered;
RESET documentdb_core.bsonUseEJson;
RESET documentdb_core.enableCollation;

-- === Reject an unsupported state version ===
SELECT '{"version":2}'::bsonfirstlastnstate;

-- === Reject more retained documents than N ===
SELECT '{"version":1,"n":{"$numberLong":"1"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{},{}]}'::bsonfirstlastnstate;

-- === Reject a missing state field ===
SELECT '{"version":1}'::bsonfirstlastnstate;

-- === Reject a state field with the wrong type ===
SELECT '{"version":1,"n":"2"}'::bsonfirstlastnstate;

-- === Reject an empty input-expression specification ===
SELECT '{"version":1,"n":{"$numberLong":"2"},"input":{},"variables":null,"collation":null,"documents":[]}'::bsonfirstlastnstate;

-- === Reject a non-document, non-null retained entry ===
SELECT '{"version":1,"n":{"$numberLong":"2"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[1]}'::bsonfirstlastnstate;

-- === Reject truncated BSON state input ===
SELECT 'BSONHEX05000000'::bsonfirstlastnstate;

-- ============================================================================
-- ========== Memory and Ownership ==========
-- ============================================================================
-- Limit evaluated and serialized sizes, not raw document storage.

-- === Raw document storage is limited only when serializing ===
CREATE FUNCTION first_last_n_size_checks() RETURNS TABLE(test text, outcome text)
LANGUAGE plpgsql AS $function$
DECLARE
    aggregate_name text; document bson; result bson;
    payload_size int := 8*1024*1024-pg_column_size('{"v":""}'::bson);
BEGIN
    document := json_build_object('v',repeat('x',payload_size))::text::bson;
    IF pg_column_size(document) <> 8*1024*1024 THEN RAISE EXCEPTION 'Unexpected document size'; END IF;
    -- === Both variants retain more than the serialization limit without transport ===
    FOREACH aggregate_name IN ARRAY ARRAY['bsonfirstnwithexpr','bsonlastnwithexpr','bsonfirstnwithexprinternal','bsonlastnwithexprinternal'] LOOP
        test := aggregate_name || ' large source';
        BEGIN
            EXECUTE format('SELECT %I($1,66,''{"":{"$strLenBytes":"$v"}}'',NULL,NULL) FROM generate_series(1,70)',aggregate_name)
                INTO result USING document;
            outcome := CASE WHEN result = json_build_object('',array_fill(payload_size,ARRAY[66]))::text::bson THEN 'retained 66' ELSE 'incorrect result' END;
        EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
        END;
        RETURN NEXT;
    END LOOP;
    -- === Window states are finalized locally without transporting raw documents ===
    test := 'local window large source';
    BEGIN
        SELECT bsonfirstnwithexpr(document,34,'{"":{"$strLenBytes":"$v"}}',NULL,NULL) OVER ()
            INTO result FROM generate_series(1,34) LIMIT 1;
        outcome := CASE WHEN result = json_build_object('',array_fill(payload_size,ARRAY[34]))::text::bson THEN 'retained 34' ELSE 'incorrect result' END;
    EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
    END;
    RETURN NEXT;
    -- === Mixed-size and NULL entries survive repeated eviction ===
    SELECT bsonlastnwithexprinternal(CASE WHEN position%3=0 THEN NULL WHEN position%3=1 THEN document ELSE '{"v":"x"}'::bson END,
                                    32,'{"":{"$strLenBytes":"$v"}}',NULL,NULL ORDER BY position)
        INTO result FROM generate_series(1,123) position;
    test := 'large cumulative input with large/small/null eviction';
    outcome := CASE WHEN result = json_build_object('',ARRAY(SELECT CASE WHEN position%3=0 THEN NULL WHEN position%3=1 THEN payload_size ELSE 1 END FROM generate_series(92,123) position))::text::bson
                    THEN 'correct retained suffix' ELSE 'incorrect result' END;
    RETURN NEXT;
    -- === Transportable partials combine into a larger state without reserialization ===
    FOREACH aggregate_name IN ARRAY ARRAY['first_n_merge','last_n_merge'] LOOP
        test := aggregate_name || ' large source';
        BEGIN
            EXECUTE format($query$
                SELECT %I(state::bsonfirstlastnstate) FROM (
                    SELECT part,first_n_partial($1,66,'{"":1}',NULL,NULL)::text state
                    FROM generate_series(1,66) position CROSS JOIN LATERAL (SELECT position %% 2 part) parts
                    GROUP BY part ORDER BY part
                ) partials
            $query$,aggregate_name) INTO result USING document;
            outcome := CASE WHEN result = json_build_object('',array_fill(1,ARRAY[66]))::text::bson THEN 'retained 66' ELSE 'incorrect result' END;
        EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
        END;
        RETURN NEXT;
    END LOOP;
    -- === The same oversized raw state fails only when text or binary output is needed ===
    test := 'oversized text serialization';
    BEGIN
        PERFORM first_n_partial(document,66,'{"":1}',NULL,NULL)::text FROM generate_series(1,66);
        outcome := 'unexpected success';
    EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
    END;
    RETURN NEXT;
    test := 'oversized binary serialization';
    BEGIN
        PERFORM bsonfirstlastnstate_send(last_n_partial(document,66,'{"":1}',NULL,NULL)) FROM generate_series(1,66);
        outcome := 'unexpected success';
    EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
    END;
    RETURN NEXT;
END;
$function$;
SELECT * FROM first_last_n_size_checks();
DROP FUNCTION first_last_n_size_checks();

-- === Evaluated arrays share a 100 MiB limit across both state variants ===
CREATE FUNCTION first_last_n_evaluated_size_checks() RETURNS TABLE(test text, outcome text)
LANGUAGE plpgsql AS $function$
DECLARE
    aggregate_name text; adjustment int; document bson; boundary_document bson; result bson;
BEGIN
    document := json_build_object('v',repeat('x',8*1024*1024))::text::bson;
    FOREACH aggregate_name IN ARRAY ARRAY['bsonfirstnwithexpr','bsonlastnwithexpr','bsonfirstnwithexprinternal','bsonlastnwithexprinternal'] LOOP
        FOREACH adjustment IN ARRAY ARRAY[-1,0,1] LOOP
            -- Thirteen array entries add 112 bytes of BSON structure.
            boundary_document := json_build_object('v',repeat('x',4*1024*1024-112+adjustment))::text::bson;
            test := aggregate_name || ' evaluated boundary ' || adjustment;
            BEGIN
                EXECUTE format('SELECT %I(CASE WHEN position=13 THEN $2 ELSE $1 END,13,''{"":"$v"}'',NULL,NULL) FROM generate_series(1,13) position',aggregate_name)
                    INTO result USING document,boundary_document;
                outcome := CASE WHEN pg_column_size(result)=100*1024*1024+adjustment+11 THEN 'accepted evaluated size' ELSE 'incorrect evaluated size' END;
            EXCEPTION WHEN OTHERS THEN outcome := SQLERRM;
            END;
            RETURN NEXT;
        END LOOP;
    END LOOP;
END;
$function$;
SELECT * FROM first_last_n_evaluated_size_checks();
DROP FUNCTION first_last_n_evaluated_size_checks();

DROP AGGREGATE first_n_merge_partial(bsonfirstlastnstate);
DROP AGGREGATE last_n_merge_partial(bsonfirstlastnstate);
DROP AGGREGATE first_n_partial(bson,bigint,bson,bson,text);
DROP AGGREGATE last_n_partial(bson,bigint,bson,bson,text);
DROP AGGREGATE first_n_merge(bsonfirstlastnstate);
DROP AGGREGATE last_n_merge(bsonfirstlastnstate);

-- === Stored fixtures exercise compressed and external BSON ===
CREATE TABLE first_last_n_stored(group_id int, position int, compressed bson, external bson);
ALTER TABLE first_last_n_stored ALTER COLUMN external SET STORAGE EXTERNAL;
INSERT INTO first_last_n_stored
SELECT group_id,position,document,document FROM generate_series(1,4) group_id CROSS JOIN generate_series(1,45) position
CROSS JOIN LATERAL (
    SELECT CASE WHEN position%5=0 THEN NULL::bson ELSE json_build_object('v',position+100*group_id,'payload',repeat(group_id::text,CASE WHEN position%2=0 THEN 24000 ELSE 3 END))::text::bson END document
) documents;
SELECT bool_and(pg_column_size(compressed)<1000) AS compressed_documents,
       bool_and(pg_column_size(external)>24000) AS external_documents
FROM first_last_n_stored WHERE position%2=0 AND position%5<>0;

-- === Multiple groups and accumulators retain independent document copies ===
WITH grouped AS (
    SELECT group_id,
           bsonfirstnwithexpr(compressed,17,'{"":{"$add":["$v","$$offset"]}}','{"let":{"offset":10}}',NULL ORDER BY position) first_value,
           bsonlastnwithexpr(external,17,'{"":{"$strLenBytes":"$payload"}}',NULL,NULL ORDER BY position) last_value,
           bsonfirstnwithexprinternal(external,2,'{"":"$v"}',NULL,NULL ORDER BY position) first_internal,
           bsonlastnwithexprinternal(compressed,2,'{"":"$v"}',NULL,NULL ORDER BY position) last_internal
    FROM first_last_n_stored GROUP BY group_id
)
SELECT count(*) AS groups,
         bool_and(first_value IS NOT DISTINCT FROM json_build_object('',ARRAY(SELECT CASE WHEN position%5=0 THEN NULL ELSE position+100*group_id+10 END FROM generate_series(1,17) position))::text::bson) AS first_ok,
         bool_and(last_value IS NOT DISTINCT FROM json_build_object('',ARRAY(SELECT CASE WHEN position%5=0 THEN NULL WHEN position%2=0 THEN 24000 ELSE 3 END FROM generate_series(29,45) position))::text::bson) AS last_ok,
         bool_and(first_internal IS NOT DISTINCT FROM json_build_object('',ARRAY[100*group_id+1,100*group_id+2])::text::bson AND
                     last_internal IS NOT DISTINCT FROM json_build_object('',ARRAY[100*group_id+44,NULL])::text::bson) AS independent_accumulators
FROM grouped;
DROP TABLE first_last_n_stored;

-- ============================================================================
-- ========== Planner and Feature Gate ==========
-- ============================================================================
-- Select the intended aggregate signatures and honor flag changes and missing SQL.

-- === The new accumulator path is disabled by default ===
SHOW documentdb.enable_first_last_n_with_expr;

-- Shared collection and helper for routing and visible pipeline plans.
SELECT documentdb_api.insert_one('db', 'first_last_n_routing', '{"_id":1,"v":1}');
SELECT documentdb_api.insert_one('db', 'first_last_n_routing', '{"_id":2,"v":2}');
SELECT documentdb_api.insert_one('db', 'first_last_n_routing', '{"_id":3,"v":3}');
CREATE FUNCTION first_last_n_plan_uses(windowed boolean, first_name text, last_name text)
RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE
    plan json;
    command text := CASE WHEN windowed THEN
        '{"aggregate":"first_last_n_routing","pipeline":[{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}}]}'
    ELSE
        '{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}]}'
    END;
BEGIN
    EXECUTE format('EXPLAIN (COSTS OFF, VERBOSE, FORMAT JSON) SELECT document FROM bson_aggregation_pipeline(''db'', %L)', command) INTO plan;
    RETURN strpos(plan::text, first_name || '(') > 0 AND strpos(plan::text, last_name || '(') > 0;
END;
$$;

-- === Flag-off group uses legacy aggregates ===
SELECT first_last_n_plan_uses(false, 'bsonfirstnonsorted', 'bsonlastnonsorted') AS group_flag_off;

-- === Flag-off window uses legacy aggregates ===
SELECT first_last_n_plan_uses(true, 'bsonfirstnonsorted', 'bsonlastnonsorted') AS window_flag_off;

-- === Group routing depends on the new flag, not the older accumulator flag ===
SET documentdb.enable_parallel_safe_with_expr_accumulators = off;
SET documentdb.enable_first_last_n_with_expr = on;
SELECT first_last_n_plan_uses(false, 'bsonfirstnwithexprinternal', 'bsonlastnwithexprinternal') AS group_independent_of_old_flag;

-- === Flag-on window uses named-state aggregates ===
SELECT first_last_n_plan_uses(true, 'bsonfirstnwithexpr', 'bsonlastnwithexpr') AS window_flag_on;

-- === Enabling both flags keeps the new group path ===
SET documentdb.enable_parallel_safe_with_expr_accumulators = on;
SELECT first_last_n_plan_uses(false, 'bsonfirstnwithexprinternal', 'bsonlastnwithexprinternal') AS group_both_flags_on;

-- === Disabling the flag restores legacy group routing after cached lookup ===
SET documentdb.enable_first_last_n_with_expr = off;
SELECT first_last_n_plan_uses(false, 'bsonfirstnonsorted', 'bsonlastnonsorted') AS group_disabled_after_lookup;

-- === Disabling the flag restores legacy window routing after cached lookup ===
SELECT first_last_n_plan_uses(true, 'bsonfirstnonsorted', 'bsonlastnonsorted') AS window_disabled_after_lookup;
DROP FUNCTION first_last_n_plan_uses(boolean,text,text);

-- === Constant accumulator inputs do not retain the source document ===
-- A constant input never reads the document, so the accumulator receives an
-- empty bson const instead of the document column. Retaining the document
-- would keep unnecessary document copies in memory.
-- Returns the accumulator's first argument as rendered by EXPLAIN.
CREATE FUNCTION first_last_n_document_arg(accumulator text, input text)
RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    plan text;
    marker text := 'withexprinternal(';
    argStart int;
    arg text;
    command text := format('{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"acc":{"%s":{"n":2,"input":%s}}}}]}', accumulator, input);
BEGIN
    EXECUTE format('EXPLAIN (COSTS OFF, VERBOSE, FORMAT JSON) SELECT document FROM bson_aggregation_pipeline(''db'', %L)', command) INTO plan;
    argStart := strpos(plan, marker) + length(marker);
    IF argStart <= length(marker) THEN
        RETURN 'accumulator not found';
    END IF;
    arg := substr(plan, argStart, strpos(substr(plan, argStart), ',') - 1);
    /* Trailing parens appear when the document is wrapped in a bson conversion. */
    RETURN CASE WHEN rtrim(arg, ')') ~ '(^|\.|\()document$'
                THEN 'reads document' ELSE 'const' END;
END;
$$;

SET documentdb.enable_first_last_n_with_expr = on;

-- Field-path inputs still read the document.
SELECT first_last_n_document_arg('$firstN', '"$v"') AS firstn_field;
SELECT first_last_n_document_arg('$lastN', '"$v"') AS lastn_field;

-- Constant inputs do not.
SELECT first_last_n_document_arg('$firstN', '"constant"') AS firstn_literal;
SELECT first_last_n_document_arg('$lastN', '"constant"') AS lastn_literal;
SELECT first_last_n_document_arg('$firstN', '5') AS firstn_number;
SELECT first_last_n_document_arg('$lastN', '{"$literal":"$v"}') AS lastn_literal_operator;

-- An expression that folds to a constant does not read the document either.
SELECT first_last_n_document_arg('$firstN', '{"$add":[1,2]}') AS firstn_foldable;

-- An expression that references a field still does.
SELECT first_last_n_document_arg('$lastN', '{"$add":["$v",1]}') AS lastn_field_expression;
DROP FUNCTION first_last_n_document_arg(text,text);

-- === Constant accumulator inputs still produce the documented results ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"constant"}},"last":{"$lastN":{"n":2,"input":{"$add":[1,2]}}}}}]}');

-- Constant inputs agree with the legacy accumulators.
SET documentdb.enable_first_last_n_with_expr = off;
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"constant"}},"last":{"$lastN":{"n":2,"input":{"$add":[1,2]}}}}}]}');
SET documentdb.enable_first_last_n_with_expr = on;

-- Constant inputs behave in the window path as well.
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2,"input":"constant"}}}}},{"$project":{"_id":1,"first":1}},{"$sort":{"_id":1}}]}');

-- Enough data for serial and parallel explains on the same collection.
SELECT count(*) FROM (
    SELECT documentdb_api.insert_one('db','first_last_n_routing',format('{"_id":%s,"v":7}',position)::bson)
    FROM generate_series(4,5003) position
) inserted;
SET documentdb.enable_first_last_n_with_expr = on;
SET documentdb.enableExtendedExplainPlans = on;
SET enable_bitmapscan = off;
SET enable_indexscan = off;
SET enable_indexonlyscan = off;

-- === Extended serial group explain exposes internal aggregate signatures ===
EXPLAIN (COSTS OFF, VERBOSE)
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}]}');

-- === Extended window explain exposes named-state aggregate signatures ===
EXPLAIN (COSTS OFF, VERBOSE)
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}}]}');

-- === Extended parallel group explain exposes partial and final aggregation ===
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
EXPLAIN (COSTS OFF, VERBOSE)
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":"first_last_n_routing","pipeline":[{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}]}');
SET max_parallel_workers_per_gather = 0;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET documentdb.enableExtendedExplainPlans;
RESET enable_bitmapscan;
RESET enable_indexscan;
RESET enable_indexonlyscan;
SELECT documentdb_api.drop_collection('db', 'first_last_n_routing');
SET documentdb.enable_first_last_n_with_expr = on;
RESET documentdb.enable_parallel_safe_with_expr_accumulators;

-- Rename signatures and invalidate cached OIDs; rollback restores all objects.
BEGIN;
ALTER AGGREGATE bsonfirstnwithexpr(bson,bigint,bson,bson,text) RENAME TO first_n_saved;
ALTER AGGREGATE bsonlastnwithexpr(bson,bigint,bson,bson,text) RENAME TO last_n_saved;
ALTER AGGREGATE bsonfirstnwithexprinternal(bson,bigint,bson,bson,text) RENAME TO first_n_internal_saved;
ALTER AGGREGATE bsonlastnwithexprinternal(bson,bigint,bson,bson,text) RENAME TO last_n_internal_saved;
ALTER TABLE documentdb_api_catalog.collections SET (autovacuum_enabled = true);
SAVEPOINT missing_aggregate;

-- === Enabled firstN group rejects a missing aggregate signature ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":1},{"v":2},{"v":3}]},{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"$v"}}}}]}');
ROLLBACK TO SAVEPOINT missing_aggregate;

-- === Enabled lastN group rejects a missing aggregate signature ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":1},{"v":2},{"v":3}]},{"$group":{"_id":null,"last":{"$lastN":{"n":2,"input":"$v"}}}}]}');
ROLLBACK TO SAVEPOINT missing_aggregate;

-- === Enabled firstN window rejects a missing aggregate signature ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":1},{"v":2},{"v":3}]},{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2,"input":"$v"}}}}}]}');
ROLLBACK TO SAVEPOINT missing_aggregate;

-- === Enabled lastN window rejects a missing aggregate signature ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":1},{"v":2},{"v":3}]},{"$setWindowFields":{"output":{"last":{"$lastN":{"n":2,"input":"$v"}}}}}]}');
ROLLBACK;

-- ============================================================================
-- ========== Pipeline Semantics and Validation ==========
-- ============================================================================
-- Honor expression context, preserve legacy-compatible results, and reject invalid inputs.

-- === Group expressions use variables with case-insensitive collation ===
SET documentdb_core.enableCollation = on;
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":"a"},{"v":"A"},{"v":"b"}]},{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":{"$eq":["$v","$$target"]}}},"last":{"$lastN":{"n":2,"input":{"$eq":["$v","$$target"]}}}}}],"let":{"target":"A"},"collation":{"locale":"en","strength":1}}');

-- === Without collation, the same expressions use binary comparison ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":"a"},{"v":"A"},{"v":"b"}]},{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":{"$eq":["$v","$$target"]}}},"last":{"$lastN":{"n":2,"input":{"$eq":["$v","$$target"]}}}}}],"let":{"target":"A"}}');
RESET documentdb_core.enableCollation;

-- === Unpartitioned unsorted windows return the full-partition prefix and suffix ===
SELECT document FROM bson_aggregation_pipeline('db', '{"aggregate":1,"pipeline":[{"$documents":[{"v":1},{"v":2},{"v":3}]},{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}}]}');

-- === Flag-off and flag-on pipelines agree on shared semantics ===
CREATE FUNCTION first_last_n_pipeline_parity() RETURNS TABLE(test text, matches boolean)
LANGUAGE plpgsql AS $function$
DECLARE command text; old_result bson[]; new_result bson[];
BEGIN
    FOR test,command IN SELECT * FROM (VALUES
        -- === Unsorted groups preserve expression results and missing fields ===
        ('unsorted group','{"aggregate":1,"pipeline":[{"$documents":[{"g":1,"v":3},{"g":2,"v":5},{"g":1,"v":1},{"g":1,"v":2},{"g":2}]},{"$group":{"_id":"$g","first":{"$firstN":{"n":2,"input":{"$add":["$v",10]}}},"last":{"$lastN":{"n":2,"input":{"$add":["$v",10]}}}}},{"$sort":{"_id":1}}]}'),
        -- === Sorted group results remain unchanged ===
        ('sorted group control','{"aggregate":1,"pipeline":[{"$documents":[{"v":3},{"v":1},{"v":2}]},{"$sort":{"v":1}},{"$group":{"_id":null,"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}]}'),
        -- === Unsorted windows preserve partition-local results ===
        ('unsorted partitioned window','{"aggregate":1,"pipeline":[{"$documents":[{"id":1,"g":1,"v":7},{"id":2,"g":2,"v":8},{"id":3,"g":1,"v":7}]},{"$setWindowFields":{"partitionBy":"$g","output":{"first":{"$firstN":{"n":2,"input":"$v"}},"last":{"$lastN":{"n":2,"input":"$v"}}}}},{"$sort":{"id":1}}]}'),
        -- === Sorted window frames remain unchanged ===
        ('sorted window control','{"aggregate":1,"pipeline":[{"$documents":[{"v":3},{"v":1},{"v":2}]},{"$setWindowFields":{"sortBy":{"v":1},"output":{"first":{"$firstN":{"n":2,"input":"$v"},"window":{"documents":[-1,0]}},"last":{"$lastN":{"n":2,"input":"$v"},"window":{"documents":[0,1]}}}}},{"$sort":{"v":1}}]}')
    ) commands(label,query) LOOP
        PERFORM set_config('documentdb.enable_first_last_n_with_expr','off',true);
        EXECUTE format('WITH pipeline AS MATERIALIZED (SELECT document FROM bson_aggregation_pipeline(''db'',%L)) SELECT array_agg(document) FROM pipeline',command) INTO old_result;
        PERFORM set_config('documentdb.enable_first_last_n_with_expr','on',true);
        EXECUTE format('WITH pipeline AS MATERIALIZED (SELECT document FROM bson_aggregation_pipeline(''db'',%L)) SELECT array_agg(document) FROM pipeline',command) INTO new_result;
        matches := cardinality(old_result)>0 AND old_result IS NOT DISTINCT FROM new_result;
        RETURN NEXT;
    END LOOP;
END;
$function$;
SELECT * FROM first_last_n_pipeline_parity();
DROP FUNCTION first_last_n_pipeline_parity();

-- === Partitioned unsorted windows evaluate command variables ===
SELECT document FROM bson_aggregation_pipeline('db','{"aggregate":1,"pipeline":[{"$documents":[{"id":1,"g":1,"v":7},{"id":2,"g":2,"v":8},{"id":3,"g":1,"v":7}]},{"$setWindowFields":{"partitionBy":"$g","output":{"first":{"$firstN":{"n":2,"input":{"$add":["$v","$$offset"]}}},"last":{"$lastN":{"n":2,"input":{"$add":["$v","$$offset"]}}}}}},{"$sort":{"id":1}}],"let":{"offset":10}}');

-- === Direct firstN rejects zero N ===
SELECT bsonfirstnwithexpr('{}', 0, '{"":"$v"}', NULL, NULL);

-- === Direct lastN rejects SQL NULL N ===
SELECT bsonlastnwithexpr('{}', NULL, '{"":"$v"}', NULL, NULL);

-- === Direct firstN rejects a SQL NULL input expression ===
SELECT bsonfirstnwithexpr('{}', 1, NULL, NULL, NULL);

-- === Group firstN requires N ===
SELECT document FROM bson_aggregation_pipeline('db','{"aggregate":1,"pipeline":[{"$documents":[{"v":1}]},{"$group":{"_id":null,"first":{"$firstN":{"input":"$v"}}}}]}');

-- === Group lastN rejects zero N ===
SELECT document FROM bson_aggregation_pipeline('db','{"aggregate":1,"pipeline":[{"$documents":[{"v":1}]},{"$group":{"_id":null,"last":{"$lastN":{"n":0,"input":"$v"}}}}]}');

-- === Window firstN requires an input expression ===
SELECT document FROM bson_aggregation_pipeline('db','{"aggregate":1,"pipeline":[{"$documents":[{"v":1}]},{"$setWindowFields":{"output":{"first":{"$firstN":{"n":2}}}}}]}');

-- === Window lastN rejects negative N ===
SELECT document FROM bson_aggregation_pipeline('db','{"aggregate":1,"pipeline":[{"$documents":[{"v":1}]},{"$setWindowFields":{"output":{"last":{"$lastN":{"n":-1,"input":"$v"}}}}}]}');

-- ============================================================================
-- ========== Native Parallel Execution ==========
-- ============================================================================
-- Transfer internal states through workers and verify configuration and final results.

-- Shared fixture for partial/final planning and execution.
CREATE TABLE first_last_n_parallel(document bson);
ALTER TABLE first_last_n_parallel SET (parallel_workers = 2);
INSERT INTO first_last_n_parallel SELECT format('{"v":"%s"}', repeat('x',100))::bson FROM generate_series(1,20000);
ANALYZE first_last_n_parallel;
SET max_parallel_workers_per_gather = 2;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;

-- === Internal aggregates select partial and final aggregation ===
EXPLAIN (COSTS OFF)
SELECT bsonfirstnwithexprinternal(document, 3, '{"":"$v"}', NULL, NULL),
       bsonlastnwithexprinternal(document, 3, '{"":"$v"}', NULL, NULL) FROM first_last_n_parallel;

-- === Parallel string-expression results retain the expected N values ===
SELECT bsonfirstnwithexprinternal(document, 3, '{"":{"$strLenBytes":"$v"}}', NULL, NULL),
       bsonlastnwithexprinternal(document, 3, '{"":{"$strLenBytes":"$v"}}', NULL, NULL) FROM first_last_n_parallel;

-- === Dense, sparse, and NULL-only groups survive parallel state transport ===
TRUNCATE first_last_n_parallel;
ALTER TABLE first_last_n_parallel ADD COLUMN group_id int;
INSERT INTO first_last_n_parallel(document,group_id)
SELECT json_build_object('v','a','nested',json_build_array(position%8,json_build_object('k','value')),'padding',repeat('x',100))::text::bson,position%8
FROM generate_series(1,40000) position;
INSERT INTO first_last_n_parallel(document,group_id) VALUES ('{"v":"a","nested":[8,{"k":"value"}]}',8),(NULL,9);
ANALYZE first_last_n_parallel;
SET parallel_leader_participation = off;
SET documentdb_core.enableCollation = on;
CREATE FUNCTION first_last_n_parallel_checks() RETURNS TABLE(workers_launched boolean, worker_rows boolean, partial_plan boolean, results_match boolean, expected_results boolean)
LANGUAGE plpgsql AS $function$
DECLARE
    plan jsonb; parallel_result jsonb; serial_result jsonb;
    command text := $query$
        SELECT group_id,
               bsonfirstnwithexprinternal(document,3,'{"":{"matches":{"$eq":["$v","$$target"]},"nested":"$nested"}}','{"let":{"target":"A"}}','en@colStrength=primary') first_value,
               bsonlastnwithexprinternal(document,2,'{"":{"matches":{"$eq":["$v","$$target"]},"nested":"$nested"}}','{"let":{"target":"A"}}','en@colStrength=primary') last_value
        FROM first_last_n_parallel GROUP BY group_id ORDER BY group_id
    $query$;
BEGIN
    -- === Workers actually launch and produce rows under a partial/final plan ===
    EXECUTE 'EXPLAIN (ANALYZE,VERBOSE,COSTS OFF,TIMING OFF,SUMMARY OFF,FORMAT JSON) ' || command INTO plan;
    workers_launched := jsonb_path_exists(plan,'$.**."Workers Launched" ? (@ > 0)');
    worker_rows := jsonb_path_exists(plan,'$.**.Workers[*]."Actual Rows" ? (@ > 0)');
    partial_plan := jsonb_path_exists(plan,'$.**."Partial Mode" ? (@ == "Partial")') AND jsonb_path_exists(plan,'$.**."Partial Mode" ? (@ == "Finalize")');
    EXECUTE 'SELECT jsonb_agg(to_jsonb(results)) FROM (' || command || ') results' INTO parallel_result;
    -- === Variables, collation, nested values, and group sizes survive transport ===
    EXECUTE $check$
        SELECT count(*)=10 AND bool_and(
            first_value IS NOT DISTINCT FROM json_build_object('',array_fill(CASE WHEN group_id=9 THEN NULL::json ELSE json_build_object('matches',true,'nested',json_build_array(group_id,json_build_object('k','value'))) END,ARRAY[CASE WHEN group_id>=8 THEN 1 ELSE 3 END]))::text::bson AND
            last_value IS NOT DISTINCT FROM json_build_object('',array_fill(CASE WHEN group_id=9 THEN NULL::json ELSE json_build_object('matches',true,'nested',json_build_array(group_id,json_build_object('k','value'))) END,ARRAY[CASE WHEN group_id>=8 THEN 1 ELSE 2 END]))::text::bson)
        FROM ($check$ || command || ') results' INTO expected_results;
    -- === Parallel and serial execution return identical grouped results ===
    PERFORM set_config('max_parallel_workers_per_gather','0',true);
    EXECUTE 'SELECT jsonb_agg(to_jsonb(results)) FROM (' || command || ') results' INTO serial_result;
    results_match := parallel_result = serial_result;
    RETURN NEXT;
END;
$function$;
SELECT * FROM first_last_n_parallel_checks();
DROP FUNCTION first_last_n_parallel_checks();

-- === Binary partial states transport more than 256 MiB of raw documents ===
-- One heap page keeps all source rows in the same worker's partial state.
TRUNCATE first_last_n_parallel;
INSERT INTO first_last_n_parallel(document,group_id)
SELECT '{"v":1}'::bson,0 FROM generate_series(1,34);
ANALYZE first_last_n_parallel;
SET max_parallel_workers_per_gather = 2;
EXPLAIN (COSTS OFF)
SELECT bsonfirstnwithexprinternal(json_build_object('v',repeat('x',8*1024*1024+group_id))::text::bson,
                                34,'{"":{"$strLenBytes":"$v"}}',NULL,NULL)
FROM first_last_n_parallel;
SELECT bsonfirstnwithexprinternal(json_build_object('v',repeat('x',8*1024*1024+group_id))::text::bson,
                                34,'{"":{"$strLenBytes":"$v"}}',NULL,NULL)
           = json_build_object('',array_fill(8*1024*1024,ARRAY[34]))::text::bson AS large_binary_first,
       bsonlastnwithexprinternal(json_build_object('v',repeat('x',8*1024*1024+group_id))::text::bson,
                               34,'{"":{"$strLenBytes":"$v"}}',NULL,NULL)
           = json_build_object('',array_fill(8*1024*1024,ARRAY[34]))::text::bson AS large_binary_last
FROM first_last_n_parallel;
RESET documentdb_core.enableCollation;
RESET parallel_leader_participation;
DROP TABLE first_last_n_parallel;
RESET max_parallel_workers_per_gather;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET documentdb.enable_first_last_n_with_expr;

-- Seeded states share pointer-backed storage until combine makes an owned copy.
CREATE AGGREGATE first_n_merge_seeded(bsonfirstlastnstate)
    (SFUNC = bson_firstn_with_expr_combine, STYPE = bsonfirstlastnstate,
     FINALFUNC = bson_firstn_lastn_with_expr_final,
     INITCOND = '{"version":1,"n":{"$numberLong":"3"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{"v":0}]}');
CREATE AGGREGATE last_n_merge_seeded(bsonfirstlastnstate)
    (SFUNC = bson_lastn_with_expr_combine, STYPE = bsonfirstlastnstate,
     FINALFUNC = bson_firstn_lastn_with_expr_final,
     INITCOND = '{"version":1,"n":{"$numberLong":"3"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{"v":0}]}');
WITH grouped AS (
    SELECT group_id,
           first_n_merge_seeded(state::bsonfirstlastnstate) first_result,
           last_n_merge_seeded(state::bsonfirstlastnstate) last_result
    FROM (VALUES
        (1,'{"version":1,"n":{"$numberLong":"3"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{"v":1}]}'),
        (2,'{"version":1,"n":{"$numberLong":"3"},"input":{"":"$v"},"variables":null,"collation":null,"documents":[{"v":2}]}')
    ) partials(group_id,state)
    GROUP BY group_id
)
SELECT count(*) groups,
       bool_and(first_result = json_build_object('',ARRAY[0,group_id])::text::bson) first_independent,
       bool_and(last_result = json_build_object('',ARRAY[0,group_id])::text::bson) last_independent
FROM grouped;
DROP AGGREGATE first_n_merge_seeded(bsonfirstlastnstate);
DROP AGGREGATE last_n_merge_seeded(bsonfirstlastnstate);