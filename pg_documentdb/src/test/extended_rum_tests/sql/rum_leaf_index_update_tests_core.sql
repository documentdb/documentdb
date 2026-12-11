-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

TRUNCATE rum_leaf_index_test.postings;
-- Promote the repeated terms to posting trees before shrinking the leaves;
-- starting with 30 rows alone would exercise inline posting lists instead.
INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(1, 2000) i;
REINDEX INDEX rum_leaf_index_test.postings_idx;
SELECT min(npostings) = 2000 AND max(npostings) = 2000 AS rebuilt_unsplit_tree,
       bool_and(ordinal = CASE
           WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 1 + checkpoint * 125
           ELSE greatest(checkpoint, checkpoint * npostings / 33 + 1) END)
           AS rebuilt_checkpoint_spacing
FROM rum_leaf_index_test.bookmarks();

INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(2001, 8000) i;
SELECT max(npostings) < 8000 AS posting_tree_split,
       bool_and(ordinal = CASE
           WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 1 + checkpoint * 125
           ELSE greatest(checkpoint, checkpoint * npostings / 33 + 1) END)
           AS split_checkpoint_spacing
FROM rum_leaf_index_test.bookmarks();

DELETE FROM rum_leaf_index_test.postings WHERE id > 30;
VACUUM rum_leaf_index_test.postings;

SELECT min(npostings) = 30 AND max(npostings) = 30 AS small_posting_tree,
       min(checkpoints) = max(checkpoints) AND max(checkpoints) =
           CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 0 ELSE 30 END AS vacuum_checkpoint_count,
       (SELECT bool_and(ordinal = CASE
           WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 1 + checkpoint * 125
           ELSE greatest(checkpoint, checkpoint * npostings / 33 + 1) END)
        FROM rum_leaf_index_test.bookmarks()) IS NOT FALSE AS vacuum_checkpoint_spacing
FROM rum_leaf_index_test.leaf_stats();

BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM rum_leaf_index_test.postings
    WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
        AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT array_agg(id ORDER BY id) = ARRAY(SELECT generate_series(1, 30))
    AS small_tree_index_results
FROM rum_leaf_index_test.postings
WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
    AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson;
COMMIT;

INSERT INTO rum_leaf_index_test.postings VALUES (31, '{"a":[1,2]}', false);
SELECT min(npostings) = 31 AND max(npostings) = 31 AS postings_31,
       min(checkpoints) = max(checkpoints) AND max(checkpoints) =
           CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 0 ELSE 31 END AS checkpoints_31
FROM rum_leaf_index_test.leaf_stats();
INSERT INTO rum_leaf_index_test.postings VALUES (32, '{"a":[1,2]}', false);
SELECT min(npostings) = 32 AND max(npostings) = 32 AS postings_32,
       min(checkpoints) = max(checkpoints) AND max(checkpoints) =
           CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 0 ELSE 32 END AS checkpoints_32
FROM rum_leaf_index_test.leaf_stats();
INSERT INTO rum_leaf_index_test.postings VALUES (33, '{"a":[1,2]}', false);
SELECT min(npostings) = 33 AND max(npostings) = 33 AS postings_33,
       min(checkpoints) = max(checkpoints) AND max(checkpoints) =
           CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
               THEN 0 ELSE 32 END AS spaced_checkpoints
FROM rum_leaf_index_test.leaf_stats();

INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(34, 35) i;
CREATE TEMP TABLE checkpoints_before AS SELECT * FROM rum_leaf_index_test.bookmarks();
SELECT min(npostings) = 35 AND max(npostings) = 35 AS postings_35
FROM rum_leaf_index_test.leaf_stats();
CREATE TEMP TABLE posting_bytes_before AS
SELECT blkno, substring(raw FROM 41 FOR (page_header(raw)).lower - 40) AS posting_bytes
FROM rum_leaf_index_test.leaf_stats() b
CROSS JOIN LATERAL (SELECT get_raw_page('rum_leaf_index_test.postings_idx', blkno) AS raw) p;
SELECT max(ctid)::text AS previous_last_tid FROM rum_leaf_index_test.postings \gset
INSERT INTO rum_leaf_index_test.postings VALUES (36, '{"a":[1,2]}', false);
SELECT ctid > :'previous_last_tid'::tid AS appended_after_previous_last
FROM rum_leaf_index_test.postings WHERE id = 36;
SELECT min(npostings) = 36 AND max(npostings) = 36 AS postings_36
FROM rum_leaf_index_test.leaf_stats();
SELECT bool_and(substring(get_raw_page('rum_leaf_index_test.postings_idx', blkno)
    FROM 41 FOR octet_length(posting_bytes)) = posting_bytes) AS old_posting_bytes_unchanged
FROM posting_bytes_before;

-- Legacy spacing redistributes separated groups; fixed spacing changes no slots.
WITH changed AS (
    SELECT a.blkno, array_agg(a.checkpoint ORDER BY a.checkpoint) AS checkpoints
    FROM rum_leaf_index_test.bookmarks() a JOIN checkpoints_before b
      USING (blkno, checkpoint)
    WHERE (a.predecessor, a.ordinal, a.byte_offset) IS DISTINCT FROM
          (b.predecessor, b.ordinal, b.byte_offset)
    GROUP BY a.blkno)
SELECT CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
    THEN count(*) = 0
    ELSE count(*) > 0 AND bool_and(
        checkpoints = ARRAY[11,12,13,14,15,16,22,23,24,25,26,27,28,29,30,31,32])
    END AS expected_checkpoint_changes
FROM changed;
DROP TABLE checkpoints_before, posting_bytes_before;

-- A fixed slot is created at posting 126, not when existing spacing shifts.
INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(37, 125) i;
CREATE TEMP TABLE checkpoints_before AS SELECT * FROM rum_leaf_index_test.bookmarks();
INSERT INTO rum_leaf_index_test.postings VALUES (126, '{"a":[1,2]}', false);
SELECT NOT current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
    OR bool_and(ordinal = 1 + checkpoint * 125)
    AS fixed_boundary_ordinals
FROM rum_leaf_index_test.bookmarks();
SELECT CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
    THEN count(*) = 0 ELSE count(*) > 0 END AS expected_boundary_changes
FROM rum_leaf_index_test.bookmarks() a JOIN checkpoints_before b
    USING (blkno, checkpoint)
WHERE (a.predecessor, a.ordinal, a.byte_offset) IS DISTINCT FROM
      (b.predecessor, b.ordinal, b.byte_offset);
SELECT CASE WHEN current_setting('documentdb_rum.enable_optimized_item_indexes_update')::boolean
    THEN max(checkpoint) = 1 AND max(ordinal) = 126
    ELSE max(checkpoint) = 32 END AS boundary_slot_created
FROM rum_leaf_index_test.bookmarks();
DROP TABLE checkpoints_before;

BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT array_agg(id ORDER BY id) = ARRAY(SELECT generate_series(1, 126))
    AS first_bookmark_index_results
FROM rum_leaf_index_test.postings
WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
    AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson;
COMMIT;

-- Keep heap row slots small so 3400 compressed postings fit in one leaf.
-- Exercise large fixed layouts and lazy conversion to and from legacy spacing.
TRUNCATE rum_leaf_index_test.postings;
ALTER TABLE rum_leaf_index_test.postings SET (fillfactor = 25);
BEGIN;
SET LOCAL documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(1, 3400) i;
SELECT min(npostings) = 3400 AND max(npostings) = 3400 AS unsplit_leaves,
       max(checkpoint) = 27 AND bool_and(ordinal = 1 + checkpoint * 125)
           AS fixed_125_posting_intervals,
       min(npostings - ordinal) FILTER (WHERE checkpoint = 27) > 0
           AS tail_after_last_checkpoint
FROM rum_leaf_index_test.bookmarks();

CREATE TEMP TABLE checkpoints_before AS SELECT * FROM rum_leaf_index_test.bookmarks();
INSERT INTO rum_leaf_index_test.postings VALUES (3401, '{"a":[1,2]}', false);
SELECT count(*) = 0 AS tail_append_preserves_checkpoints
FROM rum_leaf_index_test.bookmarks() a FULL JOIN checkpoints_before b
    USING (blkno, checkpoint)
WHERE (a.predecessor, a.ordinal, a.byte_offset) IS DISTINCT FROM
      (b.predecessor, b.ordinal, b.byte_offset);
DROP TABLE checkpoints_before;

-- Disabling the feature rewrites fixed checkpoints with the original placement.
SET LOCAL documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO rum_leaf_index_test.postings VALUES (3402, '{"a":[1,2]}', false);
SELECT max(checkpoint) = 32 AND
       bool_and(ordinal = checkpoint * npostings / 33 + 1) AS converted_to_legacy
FROM rum_leaf_index_test.bookmarks();
SET LOCAL documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.postings VALUES (3403, '{"a":[1,2]}', false);
SELECT max(checkpoint) = 27 AND bool_and(ordinal = 1 + checkpoint * 125)
    AS legacy_converted_back_to_fixed
FROM rum_leaf_index_test.bookmarks();
COMMIT;

-- A sparse second term must seek into the dense stream beyond its last bookmark.
BEGIN;
SET LOCAL documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.postings VALUES (3404, '{"a":[1,4]}', false);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM rum_leaf_index_test.postings
    WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
        AND document OPERATOR(documentdb_api_catalog.@=) '{"a":4}'::bson
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT array_agg(id) = ARRAY[3404] AS sparse_tail_seek_finds_row
FROM rum_leaf_index_test.postings
WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
    AND document OPERATOR(documentdb_api_catalog.@=) '{"a":4}'::bson;
COMMIT;
ALTER TABLE rum_leaf_index_test.postings RESET (fillfactor);

-- Leave heap gaps across several blocks, then verify actual non-tail TIDs.
TRUNCATE rum_leaf_index_test.postings;
INSERT INTO rum_leaf_index_test.postings
SELECT i, CASE WHEN i % 8 = 0 THEN '{"a":[1,2]}'::bson
               WHEN i % 4 = 0 THEN '{"a":[1,4]}'::bson
               ELSE '{"a":[3]}'::bson END,
       i % 4 <> 0 FROM generate_series(1, 8000) i;
SELECT max(ctid)::text AS seed_last_tid FROM rum_leaf_index_test.postings WHERE NOT filler \gset
DELETE FROM rum_leaf_index_test.postings WHERE filler;
VACUUM rum_leaf_index_test.postings;
SELECT count(*) > 0 AS vacuumed_checkpoints_valid FROM rum_leaf_index_test.bookmarks();

INSERT INTO rum_leaf_index_test.postings
SELECT i, '{"a":[1,2]}'::bson, false FROM generate_series(8001, 9000) i;
SELECT count(*) = 1000 AND bool_and(ctid < :'seed_last_tid'::tid) AS inserted_into_earlier_gaps,
       count(DISTINCT (ctid::text::point)[0]) > 1 AS spans_heap_blocks
FROM rum_leaf_index_test.postings WHERE id > 8000;
SELECT count(*) > 0 AS gap_insert_checkpoints_valid FROM rum_leaf_index_test.bookmarks();

-- Switch implementations without rewriting the index, then insert once more.
BEGIN;
SELECT set_config('documentdb_rum.enable_optimized_item_indexes_update',
    CASE current_setting('documentdb_rum.enable_optimized_item_indexes_update')
        WHEN 'on' THEN 'off' ELSE 'on' END, true) AS switched_mode;
INSERT INTO rum_leaf_index_test.postings VALUES (9001, '{"a":[1,2]}', false);
SELECT count(*) > 0 AS switched_mode_checkpoints_valid FROM rum_leaf_index_test.bookmarks();
COMMIT;

-- The second term is sparser, so intersecting the streams must skip postings.
-- Compare complete result sets, not just counts.
BEGIN;
SET LOCAL enable_indexscan TO off;
SET LOCAL enable_bitmapscan TO off;
CREATE TEMP TABLE checkpoint_seq_results AS
SELECT id FROM rum_leaf_index_test.postings
WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
    AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson;
COMMIT;

BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM rum_leaf_index_test.postings
    WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
        AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson
$$);
COMMIT;

BEGIN;
SET LOCAL enable_seqscan TO off;
CREATE TEMP TABLE checkpoint_index_results AS
SELECT id FROM rum_leaf_index_test.postings
WHERE document OPERATOR(documentdb_api_catalog.@=) '{"a":1}'::bson
    AND document OPERATOR(documentdb_api_catalog.@=) '{"a":2}'::bson;
COMMIT;
SELECT count(*) = 2001 AS expected_rows FROM checkpoint_index_results;
SELECT NOT EXISTS (
    (SELECT * FROM checkpoint_seq_results EXCEPT ALL SELECT * FROM checkpoint_index_results)
    UNION ALL
    (SELECT * FROM checkpoint_index_results EXCEPT ALL SELECT * FROM checkpoint_seq_results)
) AS index_matches_sequential_scan;
DROP TABLE checkpoint_seq_results, checkpoint_index_results;
