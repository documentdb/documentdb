-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET documentdb.next_collection_id TO 10700;
SET documentdb.next_collection_index_id TO 10700;

CREATE SCHEMA rum_int4_test;
SET search_path TO rum_int4_test, public;

CREATE TABLE integers(id integer, value integer) WITH (autovacuum_enabled = false);
INSERT INTO integers SELECT i, CASE WHEN i % 11 = 0 THEN NULL ELSE i % 5 - 2 END
FROM generate_series(1, 10000) i;
INSERT INTO integers VALUES (10001, '-2147483648'), (10002, '2147483647');
CREATE INDEX integers_idx ON integers USING documentdb_extended_rum(value);
ANALYZE integers;

SELECT amvalidate(oid) AS valid_int4_opclass FROM pg_opclass
WHERE opcname = 'int4_ops'
AND opcnamespace = 'documentdb_extended_rum_catalog'::regnamespace;

CREATE TEMP TABLE predicates(predicate text, matching_ids integer[]);
BEGIN;
SET LOCAL enable_indexscan TO off;
SET LOCAL enable_bitmapscan TO off;
DO $$
DECLARE
    op text;
    boundary integer;
    predicate text;
    matching_ids integer[];
BEGIN
    FOREACH op IN ARRAY ARRAY['<', '<=', '=', '>=', '>'] LOOP
        FOREACH boundary IN ARRAY ARRAY['-2147483648'::integer, -2, -1, 0, 1, 2, 7, '2147483647'::integer] LOOP
            predicate := format('value OPERATOR(pg_catalog.%s) %L::integer', op, boundary);
            EXECUTE 'SELECT array_agg(id ORDER BY id) FROM integers WHERE ' || predicate
                INTO matching_ids;
            INSERT INTO predicates VALUES (predicate, matching_ids);
        END LOOP;
    END LOOP;
    FOREACH predicate IN ARRAY ARRAY[
        'value IS NULL', 'value IS NOT NULL',
        'value > -2 AND value < 2',
        'value >= -1 AND value <= 1',
        'value < -2 AND value > 2',
        'value IN (-2, 0, 2)'
    ] LOOP
        EXECUTE 'SELECT array_agg(id ORDER BY id) FROM integers WHERE ' || predicate
            INTO matching_ids;
        INSERT INTO predicates VALUES (predicate, matching_ids);
    END LOOP;
END;
$$;
COMMIT;

BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM integers WHERE value < 0
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM integers WHERE value <= 0
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM integers WHERE value = 0
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM integers WHERE value >= 0
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM integers WHERE value > 0
$$);
COMMIT;

-- Recheck every predicate after inserts, deletion, and index maintenance.
INSERT INTO integers VALUES (10003, '-2147483648'), (10004, '2147483647'),
    (10005, NULL), (10006, 0);
DELETE FROM integers WHERE id IN (10001, 10002, 10005, 10006);
VACUUM integers;
REINDEX INDEX integers_idx;
-- Preserve the original expected IDs while replacing the extreme-value rows.
UPDATE integers SET id = 10001 WHERE id = 10003;
UPDATE integers SET id = 10002 WHERE id = 10004;

BEGIN;
SET LOCAL enable_seqscan TO off;
DO $$
DECLARE
    expected record;
    actual integer[];
BEGIN
    FOR expected IN SELECT * FROM predicates LOOP
        EXECUTE 'SELECT array_agg(id ORDER BY id) FROM integers WHERE ' || expected.predicate
            INTO actual;
        IF actual IS DISTINCT FROM expected.matching_ids THEN
            RAISE EXCEPTION 'integer index result mismatch for %', expected.predicate;
        END IF;
    END LOOP;
END;
$$;
COMMIT;

DROP TABLE predicates, integers;
RESET search_path;
DROP SCHEMA rum_int4_test;
