-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_core, public;
SET documentdb.next_collection_id TO 10500;
SET documentdb.next_collection_index_id TO 10500;

CREATE SCHEMA rum_leaf_index_test;
CREATE TABLE rum_leaf_index_test.postings(id int, document bson, filler boolean)
    WITH (autovacuum_enabled = false);
CREATE INDEX postings_idx ON rum_leaf_index_test.postings USING documentdb_extended_rum
    (document documentdb_extended_rum_catalog.bson_extended_rum_single_path_ops(path = 'a'));

CREATE FUNCTION rum_leaf_index_test.uint16(raw bytea, pos int, little_endian boolean)
RETURNS int LANGUAGE sql IMMUTABLE STRICT AS $$
    SELECT CASE WHEN little_endian
        THEN get_byte(raw, pos) + 256 * get_byte(raw, pos + 1)
        ELSE 256 * get_byte(raw, pos) + get_byte(raw, pos + 1) END;
$$;

CREATE FUNCTION rum_leaf_index_test.leaf_stats(
    index_name regclass DEFAULT 'rum_leaf_index_test.postings_idx'::regclass)
RETURNS TABLE(blkno int, npostings int, checkpoints int)
LANGUAGE sql AS $$
    WITH pages AS MATERIALIZED (
        SELECT page_number AS blkno, get_raw_page(index_name::text, page_number) AS raw
        FROM generate_series(1, (pg_relation_size(index_name) /
             current_setting('block_size')::int - 1)::int) page_number
    ), leaves AS MATERIALIZED (
        SELECT blkno, raw, documentdb_api_internal.documentdb_rum_page_get_stats(raw) AS stats
        FROM pages
    )
    SELECT blkno, (stats->>'nEntries')::int,
           (SELECT count(*)::int
            FROM documentdb_api_internal.documentdb_rum_page_get_item_indexes(raw) item
            WHERE (item->>'valid')::boolean)
    FROM leaves
    WHERE stats->>'flagsStr' = 'LEAF|DATA' AND (stats->>'nEntries')::int > 0;
$$;

-- Decode from the beginning, without using any bookmark to seek or restoring
-- decoder state from one. Validate stored predecessor TIDs and byte offsets
-- independently of checkpoint placement, since untouched leaves can retain
-- either layout. Check ordinal spacing separately at the insertion boundaries.
CREATE FUNCTION rum_leaf_index_test.bookmarks(
    index_name regclass DEFAULT 'rum_leaf_index_test.postings_idx'::regclass)
RETURNS TABLE(blkno int, checkpoint int, predecessor tid, ordinal int,
              byte_offset int, npostings int)
LANGUAGE plpgsql AS $$
DECLARE
    raw bytea;
    header record;
    stats jsonb;
    little_endian boolean;
    bookmarks jsonb[];
    stored jsonb;
    ptr int;
    previous_block bigint;
    previous_slot int;
    delta bigint;
    slot int;
    octet int;
    shift int;
    j int;
    page_number int;
    -- The built-in resource-manager layout places leftlink before free space.
    free_offset int := CASE WHEN
        current_setting('documentdb_extended_rum.rum_use_builtin_rmgr_modules')::boolean
        THEN 12 ELSE 10 END;
    found_page boolean := false;
BEGIN
    FOR page_number IN 1..(pg_relation_size(index_name) /
                     current_setting('block_size')::int - 1)::int LOOP
        blkno := page_number;
        raw := get_raw_page(index_name::text, blkno);
        stats := documentdb_api_internal.documentdb_rum_page_get_stats(raw);
        IF stats->>'flagsStr' <> 'LEAF|DATA' THEN
            CONTINUE;
        END IF;
        found_page := true;
        SELECT * INTO STRICT header FROM page_header(raw);
        little_endian := get_byte(raw, 12) + 256 * get_byte(raw, 13) = header.lower;
        SELECT array_agg(value ORDER BY (value->>'checkpoint')::int)
        INTO bookmarks
        FROM documentdb_api_internal.documentdb_rum_page_get_item_indexes(raw) value;
        IF cardinality(bookmarks) IS DISTINCT FROM 32 THEN
            RAISE EXCEPTION 'expected 32 checkpoint slots on page %', blkno;
        END IF;
        npostings := (stats->>'nEntries')::int;
        -- The 64-bit layout has a 24-byte page header and a 16-byte RumItem
        -- right bound before the compressed postings.
        ptr := 40;
        previous_block := 0;
        previous_slot := 0;
        j := 0;
        FOR i IN 1..npostings LOOP
            IF j < 32 AND i = (bookmarks[j + 1]->>'offsetNumber')::int THEN
                stored := bookmarks[j + 1];
                predecessor := format('(%s,%s)', previous_block, previous_slot)::tid;
                ordinal := i;
                byte_offset := ptr - 40;
                checkpoint := j + 1;
                IF (stored->>'valid')::boolean IS DISTINCT FROM true
                   OR (stored->>'checkpoint')::int IS DISTINCT FROM checkpoint
                   OR (stored->>'predecessorTid')::tid IS DISTINCT FROM predecessor
                   OR (stored->>'offsetNumber')::int IS DISTINCT FROM i
                   OR (stored->>'pageOffset')::int IS DISTINCT FROM byte_offset THEN
                    RAISE EXCEPTION 'checkpoint mismatch on page %, checkpoint %', blkno, checkpoint;
                END IF;
                RETURN NEXT;
                j := j + 1;
            END IF;
            delta := 0;
            shift := 0;
            LOOP
                octet := get_byte(raw, ptr);
                ptr := ptr + 1;
                delta := delta | ((octet & 127)::bigint << shift);
                EXIT WHEN octet < 128;
                shift := shift + 7;
            END LOOP;
            slot := 0;
            shift := 0;
            LOOP
                octet := get_byte(raw, ptr);
                ptr := ptr + 1;
                IF octet < 128 THEN
                    slot := slot | ((octet & 63) << shift);
                    IF (octet & 64) = 0 THEN
                        RAISE EXCEPTION 'fixture unexpectedly contains additional information';
                    END IF;
                    EXIT;
                END IF;
                slot := slot | ((octet & 127) << shift);
                shift := shift + 7;
            END LOOP;
            IF format('(%s,%s)', previous_block + delta, slot)::tid <=
               format('(%s,%s)', previous_block, previous_slot)::tid THEN
                RAISE EXCEPTION 'postings out of order on page %', blkno;
            END IF;
            previous_block := previous_block + delta;
            previous_slot := slot;
        END LOOP;
        IF npostings > 125 AND j = 0 THEN
            RAISE EXCEPTION 'large leaf has no checkpoints on page %', blkno;
        END IF;
        WHILE j < 32 LOOP
            stored := bookmarks[j + 1];
            IF (stored->>'valid')::boolean IS DISTINCT FROM false
               OR (stored->>'offsetNumber')::int IS DISTINCT FROM 0
               OR stored->'predecessorTid' IS DISTINCT FROM 'null'::jsonb
               OR stored->'pageOffset' IS DISTINCT FROM 'null'::jsonb THEN
                RAISE EXCEPTION 'unused checkpoint is valid on page %, slot %', blkno, j + 1;
            END IF;
            j := j + 1;
        END LOOP;
        IF ptr <> header.lower OR
           rum_leaf_index_test.uint16(raw, header.special + free_offset, little_endian) <>
               header.upper - header.lower THEN
            RAISE EXCEPTION 'incorrect posting end or free space on page %: decoded %, lower %, upper %, free %, postings %',
                blkno, ptr, header.lower, header.upper,
                rum_leaf_index_test.uint16(raw, header.special + free_offset, little_endian), npostings;
        END IF;
    END LOOP;
    IF NOT found_page THEN
        RAISE EXCEPTION 'fixture has no posting-tree leaf';
    END IF;
END;
$$;

CREATE OPERATOR CLASS rum_leaf_index_test.int4_array_ops
FOR TYPE integer[] USING documentdb_extended_rum AS
    OPERATOR 1 pg_catalog.&& (anyarray, anyarray),
    FUNCTION 1 pg_catalog.btint4cmp(integer, integer),
    FUNCTION 2 pg_catalog.ginarrayextract(anyarray, internal, internal),
    FUNCTION 3 pg_catalog.ginqueryarrayextract(anyarray, internal, int2,
        internal, internal, internal, internal),
    FUNCTION 4 pg_catalog.ginarrayconsistent(internal, int2, anyarray,
        int4, internal, internal, internal, internal),
    STORAGE integer;

\i sql/rum_leaf_index_update_tests_layouts.sql

-- Exercise both implementations on identical fixtures, including reads of
-- pages subsequently modified with the other setting.
SET documentdb_rum.enable_optimized_item_indexes_update TO off;
\i sql/rum_leaf_index_update_tests_core.sql
SET documentdb_rum.enable_optimized_item_indexes_update TO on;
\i sql/rum_leaf_index_update_tests_core.sql
RESET documentdb_rum.enable_optimized_item_indexes_update;

DROP FUNCTION rum_leaf_index_test.bookmarks(regclass);
DROP FUNCTION rum_leaf_index_test.leaf_stats(regclass);
DROP TABLE rum_leaf_index_test.postings;
DROP FUNCTION rum_leaf_index_test.uint16(bytea, int, boolean);
DROP OPERATOR CLASS rum_leaf_index_test.int4_array_ops USING documentdb_extended_rum;
DROP OPERATOR FAMILY rum_leaf_index_test.int4_array_ops USING documentdb_extended_rum;
DROP SCHEMA rum_leaf_index_test;
