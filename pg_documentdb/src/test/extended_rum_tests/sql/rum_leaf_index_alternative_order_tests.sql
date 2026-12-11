-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET documentdb.next_collection_id TO 10600;
SET documentdb.next_collection_index_id TO 10600;

CREATE SCHEMA rum_leaf_index_alternative_test;
SET search_path TO rum_leaf_index_alternative_test, public;

CREATE OPERATOR CLASS int4_array_ops FOR TYPE integer[] USING documentdb_extended_rum AS
    OPERATOR 1 pg_catalog.&& (anyarray, anyarray),
    FUNCTION 1 pg_catalog.btint4cmp(integer, integer),
    FUNCTION 2 pg_catalog.ginarrayextract(anyarray, internal, internal),
    FUNCTION 3 pg_catalog.ginqueryarrayextract(anyarray, internal, int2, internal, internal, internal, internal),
    FUNCTION 4 pg_catalog.ginarrayconsistent(internal, int2, anyarray, int4, internal, internal, internal, internal),
    STORAGE integer;

CREATE TABLE postings(id integer, terms integer[], priority integer)
    WITH (autovacuum_enabled = false);
CREATE INDEX postings_idx ON postings USING documentdb_extended_rum
    (terms int4_array_ops, priority documentdb_extended_rum_catalog.int4_ops)
    WITH (attach = 'priority', to = 'terms', order_by_attach = true);

CREATE FUNCTION uint16(raw bytea, pos integer, little_endian boolean)
RETURNS integer LANGUAGE SQL IMMUTABLE STRICT AS $$
    SELECT CASE WHEN little_endian
        THEN get_byte(raw, pos) + 256 * get_byte(raw, pos + 1)
        ELSE 256 * get_byte(raw, pos) + get_byte(raw, pos + 1) END;
$$;

CREATE FUNCTION read_int4(raw bytea, pos integer, little_endian boolean)
RETURNS integer LANGUAGE SQL IMMUTABLE STRICT AS $$
    SELECT (CASE WHEN bits >= 2147483648 THEN bits - 4294967296 ELSE bits END)::integer
    FROM (SELECT CASE WHEN little_endian THEN
        uint16(raw, pos, little_endian) + 65536::bigint * uint16(raw, pos + 2, little_endian)
        ELSE 65536::bigint * uint16(raw, pos, little_endian) + uint16(raw, pos + 2, little_endian)
        END AS bits) decoded;
$$;

-- Decode every posting from the page beginning, independently of checkpoints.
-- Null-priority entries on the attached column have no payload either, so the
-- same decoder validates those leaves as well as the attached-value leaves.
CREATE FUNCTION checkpoints()
RETURNS TABLE(blkno integer, checkpoint integer, ordinal integer,
              npostings integer, predecessor_priority integer)
LANGUAGE plpgsql AS $$
DECLARE
    raw bytea;
    header record;
    stats jsonb;
    bookmarks jsonb[];
    stored jsonb;
    little_endian boolean;
    ptr integer;
    block_number bigint;
    slot integer;
    posting_tid tid;
    previous_tid tid;
    info_offset integer;
    priority_value integer;
    page_number integer;
    j integer;
    free_offset integer := CASE WHEN
        current_setting('documentdb_extended_rum.rum_use_builtin_rmgr_modules')::boolean
        THEN 12 ELSE 10 END;
    saw_leaf boolean := false;
BEGIN
    FOR page_number IN 1..(pg_relation_size('postings_idx') /
                         current_setting('block_size')::integer - 1)::integer LOOP
        blkno := page_number;
        raw := get_raw_page('postings_idx', blkno);
        stats := documentdb_api_internal.documentdb_rum_page_get_stats(raw);
        IF stats->>'flagsStr' <> 'LEAF|DATA' THEN
            CONTINUE;
        END IF;
        saw_leaf := true;
        SELECT * INTO STRICT header FROM page_header(raw);
        little_endian := get_byte(raw, 12) + 256 * get_byte(raw, 13) = header.lower;
        SELECT array_agg(value ORDER BY (value->>'checkpoint')::integer)
        INTO bookmarks
        FROM documentdb_api_internal.documentdb_rum_page_get_item_indexes(raw) value;
        IF cardinality(bookmarks) IS DISTINCT FROM 32 THEN
            RAISE EXCEPTION 'expected 32 checkpoint slots on page %', blkno;
        END IF;
        -- A 64-bit page has a 24-byte header and a 16-byte right-bound item.
        ptr := 40;
        previous_tid := '(0,0)'::tid;
        predecessor_priority := NULL;
        npostings := (stats->>'nEntries')::integer;
        j := 0;
        FOR i IN 1..npostings LOOP
            IF j < 32 AND i = (bookmarks[j + 1]->>'offsetNumber')::integer THEN
                stored := bookmarks[j + 1];
                IF (stored->>'valid')::boolean IS DISTINCT FROM true
                   OR (stored->>'pageOffset')::integer IS DISTINCT FROM ptr - 40
                   OR (stored->>'predecessorTid')::tid IS DISTINCT FROM
                       format('(%s,%s)', (previous_tid::text::point)[0]::bigint,
                           (previous_tid::text::point)[1]::integer |
                           CASE WHEN predecessor_priority IS NULL THEN 32768 ELSE 0 END)::tid THEN
                    RAISE EXCEPTION 'invalid alternative checkpoint on page %, slot %', blkno, j + 1;
                END IF;
                IF predecessor_priority IS NOT NULL THEN
                    -- On 64-bit builds each checkpoint is 24 bytes, with an
                    -- eight-byte Datum at +16. Check its signed integer value.
                    info_offset := header.upper + j * 24 + 16 +
                        CASE WHEN little_endian THEN 0 ELSE 4 END;
                    IF read_int4(raw, info_offset, little_endian) IS DISTINCT FROM predecessor_priority THEN
                        RAISE EXCEPTION 'incorrect checkpoint attached value on page %, slot %', blkno, j + 1;
                    END IF;
                END IF;
                checkpoint := j + 1;
                ordinal := i;
                RETURN NEXT;
                j := j + 1;
            END IF;
            block_number := 65536::bigint * uint16(raw, ptr, little_endian) +
                uint16(raw, ptr + 2, little_endian);
            slot := uint16(raw, ptr + 4, little_endian);
            ptr := ptr + 6;
            priority_value := NULL;
            IF (slot & 32768) = 0 THEN
                priority_value := read_int4(raw, ptr, little_endian);
                ptr := ptr + 4;
            END IF;
            posting_tid := format('(%s,%s)', block_number, slot & 32767)::tid;
            IF NOT EXISTS (SELECT FROM postings p
                           WHERE p.ctid = posting_tid AND p.priority IS NOT DISTINCT FROM priority_value) THEN
                RAISE EXCEPTION 'incorrect attached value on page %, posting %', blkno, i;
            END IF;
            IF i > 1 AND (
                (predecessor_priority IS NOT NULL AND
                    (priority_value IS NULL OR predecessor_priority > priority_value)) OR
                (predecessor_priority IS NOT DISTINCT FROM priority_value AND posting_tid <= previous_tid)) THEN
                RAISE EXCEPTION 'alternative postings out of order on page %, posting %', blkno, i;
            END IF;
            previous_tid := posting_tid;
            predecessor_priority := priority_value;
        END LOOP;
        WHILE j < 32 LOOP
            stored := bookmarks[j + 1];
            IF (stored->>'valid')::boolean IS DISTINCT FROM false
               OR (stored->>'offsetNumber')::integer IS DISTINCT FROM 0 THEN
                RAISE EXCEPTION 'unused checkpoint is valid on page %, slot %', blkno, j + 1;
            END IF;
            j := j + 1;
        END LOOP;
        IF ptr <> header.lower OR
           uint16(raw, header.special + free_offset, little_endian) <> header.upper - header.lower THEN
            RAISE EXCEPTION 'incorrect posting end or free space on page %', blkno;
        END IF;
    END LOOP;
    IF NOT saw_leaf THEN
        RAISE EXCEPTION 'fixture has no posting-tree leaf';
    END IF;
END;
$$;

SET documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO postings
SELECT i, CASE WHEN i % 7 = 0 THEN ARRAY[1,2] ELSE ARRAY[1] END,
       CASE WHEN i <= 125 THEN NULL ELSE i * 2 END
FROM generate_series(1, 500) i;
SELECT count(*) > 0 AND
       bool_and(ordinal = greatest(checkpoint, checkpoint * npostings / 33 + 1))
    AS legacy_checkpoints_valid
FROM checkpoints();

SET documentdb_rum.enable_optimized_item_indexes_update TO on;
-- The new null value occupies posting 126; 499 then occupies posting 251.
-- These exercise resumption with null and non-null predecessor state.
INSERT INTO postings VALUES (501, ARRAY[1,2], NULL);
SELECT count(*) > 0 AND bool_and(ordinal = 1 + checkpoint * 125)
    AS converted_checkpoints_valid FROM checkpoints();
INSERT INTO postings VALUES (502, ARRAY[1,2], 499);
SELECT bool_or(predecessor_priority IS NULL)
           AS null_predecessor_covered,
       bool_or(predecessor_priority IS NOT NULL)
           AS nonnull_predecessor_covered,
       bool_and(ordinal = 1 + checkpoint * 125)
           AS boundary_checkpoints_valid
FROM checkpoints();

SET documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO postings VALUES (503, ARRAY[1,2], -10);
SELECT count(*) > 0 AND
       bool_and(ordinal = greatest(checkpoint, checkpoint * npostings / 33 + 1))
    AS rollback_checkpoints_valid FROM checkpoints();
SET documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO postings VALUES (504, ARRAY[1,2], -20);
SELECT count(*) > 0 AND bool_and(ordinal = 1 + checkpoint * 125)
    AS restored_checkpoints_valid FROM checkpoints();
SELECT count(DISTINCT blkno) AS leaves_before FROM checkpoints() \gset
INSERT INTO postings
SELECT i, CASE WHEN i % 7 = 0 THEN ARRAY[1,2] ELSE ARRAY[1] END, 10000 - i
FROM generate_series(1001, 3000) i;
SELECT count(DISTINCT blkno) > :leaves_before AS posting_tree_split
FROM checkpoints();

DELETE FROM postings WHERE id % 3 = 0;
VACUUM postings;
SELECT count(*) > 0 AND bool_and(ordinal = 1 + checkpoint * 125)
    AS vacuum_checkpoints_valid FROM checkpoints();
REINDEX INDEX postings_idx;
SELECT count(*) > 0 AND bool_and(ordinal = 1 + checkpoint * 125)
    AS reindex_checkpoints_valid FROM checkpoints();
INSERT INTO postings VALUES (4001, ARRAY[1,2], NULL), (4002, ARRAY[1,2], -30);
SELECT count(*) > 0 AS post_reindex_insert_checkpoints_valid FROM checkpoints();

BEGIN;
SET LOCAL enable_indexscan TO off;
SET LOCAL enable_bitmapscan TO off;
CREATE TEMP TABLE alternative_seq_results AS
SELECT id FROM postings WHERE terms && ARRAY[1] AND terms && ARRAY[2];
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM postings
    WHERE terms && ARRAY[1] AND terms && ARRAY[2]
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
CREATE TEMP TABLE alternative_index_results AS
SELECT id FROM postings WHERE terms && ARRAY[1] AND terms && ARRAY[2];
COMMIT;
SELECT count(*) > 0 AS has_matching_rows FROM alternative_index_results;
SELECT NOT EXISTS (
    (SELECT * FROM alternative_seq_results EXCEPT ALL SELECT * FROM alternative_index_results)
    UNION ALL
    (SELECT * FROM alternative_index_results EXCEPT ALL SELECT * FROM alternative_seq_results)
) AS index_matches_sequential_scan;
DROP TABLE alternative_seq_results, alternative_index_results;
DROP TABLE postings;
DROP FUNCTION checkpoints(), read_int4(bytea, integer, boolean), uint16(bytea, integer, boolean);
DROP OPERATOR CLASS int4_array_ops USING documentdb_extended_rum;
DROP OPERATOR FAMILY int4_array_ops USING documentdb_extended_rum;
RESET documentdb_rum.enable_optimized_item_indexes_update;
RESET search_path;
DROP SCHEMA rum_leaf_index_alternative_test;
