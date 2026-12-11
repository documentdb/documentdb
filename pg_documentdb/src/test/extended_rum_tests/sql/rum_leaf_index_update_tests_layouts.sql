-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Each term gets its own posting tree before vacuum shrinks its leaf to
-- 1..32 postings. This preserves legacy layouts with every valid slot count;
-- building those small terms directly would leave inline posting lists.
-- Singleton integer arrays use the server's existing GIN support functions.
SET documentdb_rum.enable_optimized_item_indexes_update TO off;
CREATE TABLE rum_leaf_index_test.layout_postings(id int, term int[])
    WITH (autovacuum_enabled = false, fillfactor = 25);
INSERT INTO rum_leaf_index_test.layout_postings
SELECT i, ARRAY[t] FROM generate_series(1, 32) t CROSS JOIN generate_series(1, 2000) i;
CREATE INDEX layout_postings_idx ON rum_leaf_index_test.layout_postings
USING documentdb_extended_rum (term rum_leaf_index_test.int4_array_ops);
DELETE FROM rum_leaf_index_test.layout_postings WHERE id > term[1];
VACUUM rum_leaf_index_test.layout_postings;

CREATE TEMP TABLE layouts_legacy AS
SELECT blkno, npostings, count(*) AS checkpoints,
       bool_and(ordinal = greatest(checkpoint, checkpoint * npostings / 33 + 1)) AS spacing_valid
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx')
GROUP BY blkno, npostings;
SELECT array_agg(npostings ORDER BY npostings) = ARRAY(SELECT generate_series(1, 32))
    AS every_legacy_bookmark_count
FROM layouts_legacy;

SET documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 2001, ARRAY[t] FROM generate_series(1, 32) t;
CREATE TEMP TABLE layouts_fixed AS
SELECT l.blkno, l.npostings, l.checkpoints,
       bool_and(b.checkpoint IS NULL OR b.ordinal = 1 + b.checkpoint * 125) AS spacing_valid
FROM rum_leaf_index_test.leaf_stats('rum_leaf_index_test.layout_postings_idx') l
LEFT JOIN rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx') b
    USING (blkno, npostings)
GROUP BY l.blkno, l.npostings, l.checkpoints;

SET documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 2002, ARRAY[t] FROM generate_series(1, 32) t;
CREATE TEMP TABLE layouts_rollback AS
SELECT blkno, npostings, count(*) AS checkpoints,
       bool_and(ordinal = greatest(checkpoint, checkpoint * npostings / 33 + 1)) AS spacing_valid
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx')
GROUP BY blkno, npostings;

SET documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 2003, ARRAY[t] FROM generate_series(1, 32) t;
CREATE TEMP TABLE layouts_restored AS
SELECT l.blkno, l.npostings, l.checkpoints,
       bool_and(b.checkpoint IS NULL OR b.ordinal = 1 + b.checkpoint * 125) AS spacing_valid
FROM rum_leaf_index_test.leaf_stats('rum_leaf_index_test.layout_postings_idx') l
LEFT JOIN rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx') b
    USING (blkno, npostings)
GROUP BY l.blkno, l.npostings, l.checkpoints;

SELECT l.npostings AS legacy_bookmarks,
       l.checkpoints = l.npostings AND l.spacing_valid AS legacy_layout,
       f.checkpoints = 0 AND f.npostings = l.npostings + 1 AND f.spacing_valid
           AS first_insert_healed,
       r.checkpoints = least(l.npostings + 2, 32) AND
           r.npostings = l.npostings + 2 AND r.spacing_valid AS first_insert_rolled_back,
       a.checkpoints = 0 AND a.npostings = l.npostings + 3 AND a.spacing_valid
           AS first_insert_healed_again
FROM layouts_legacy l
LEFT JOIN layouts_fixed f USING (blkno)
LEFT JOIN layouts_rollback r USING (blkno)
LEFT JOIN layouts_restored a USING (blkno)
ORDER BY l.npostings;
DROP TABLE layouts_legacy, layouts_fixed, layouts_rollback, layouts_restored;

-- Term t starts at 125*t - 1 postings. Conversion on the next insert ends
-- exactly at a fixed interval; the following insert creates one more slot.
-- Build larger posting trees before vacuum so even the 124-posting term
-- stays out of inline storage. Small heap slots keep the largest leaf unsplit.
TRUNCATE rum_leaf_index_test.layout_postings;
SET documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT i, ARRAY[t] FROM generate_series(1, 29) t CROSS JOIN generate_series(1, 3624) i;
REINDEX INDEX rum_leaf_index_test.layout_postings_idx;
DELETE FROM rum_leaf_index_test.layout_postings WHERE id >= 125 * term[1];
VACUUM rum_leaf_index_test.layout_postings;

SELECT count(DISTINCT blkno) = 29 AND min(npostings) = 124 AND max(npostings) = 3624
           AS unsplit_boundary_layouts,
       bool_and(ordinal = checkpoint * npostings / 33 + 1) AS legacy_boundary_spacing
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx');
SELECT max(ctid)::text AS layout_last_tid FROM rum_leaf_index_test.layout_postings \gset
SET documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 4000, ARRAY[t] FROM generate_series(1, 29) t;
SELECT bool_or(ctid < :'layout_last_tid'::tid) AS conversion_reuses_heap_gaps
FROM rum_leaf_index_test.layout_postings WHERE id = 4000;
CREATE TEMP TABLE layouts_fixed AS
SELECT l.blkno, l.npostings, l.checkpoints,
       bool_and(b.checkpoint IS NULL OR b.ordinal = 1 + b.checkpoint * 125) AS spacing_valid
FROM rum_leaf_index_test.leaf_stats('rum_leaf_index_test.layout_postings_idx') l
LEFT JOIN rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx') b
    USING (blkno, npostings)
GROUP BY l.blkno, l.npostings, l.checkpoints;
SELECT array_agg(checkpoints ORDER BY checkpoints) = ARRAY(SELECT generate_series(0, 28))
           AS every_fixed_bookmark_count,
       bool_and(npostings = (checkpoints + 1) * 125 AND spacing_valid)
           AS healed_at_interval_end
FROM layouts_fixed;

INSERT INTO rum_leaf_index_test.layout_postings
SELECT 4001, ARRAY[t] FROM generate_series(1, 29) t;
CREATE TEMP TABLE layouts_boundary AS
SELECT blkno, npostings, count(*) AS checkpoints,
       bool_and(ordinal = 1 + checkpoint * 125) AS spacing_valid
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx')
GROUP BY blkno, npostings;

SET documentdb_rum.enable_optimized_item_indexes_update TO off;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 4002, ARRAY[t] FROM generate_series(1, 29) t;
CREATE TEMP TABLE layouts_rollback AS
SELECT blkno, npostings, count(*) AS checkpoints,
       bool_and(ordinal = checkpoint * npostings / 33 + 1) AS spacing_valid
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx')
GROUP BY blkno, npostings;
SET documentdb_rum.enable_optimized_item_indexes_update TO on;
INSERT INTO rum_leaf_index_test.layout_postings
SELECT 4003, ARRAY[t] FROM generate_series(1, 29) t;
CREATE TEMP TABLE layouts_restored AS
SELECT blkno, npostings, count(*) AS checkpoints,
       bool_and(ordinal = 1 + checkpoint * 125) AS spacing_valid
FROM rum_leaf_index_test.bookmarks('rum_leaf_index_test.layout_postings_idx')
GROUP BY blkno, npostings;

SELECT b.checkpoints AS fixed_bookmarks,
       a.checkpoints = b.checkpoints + 1 AND a.npostings = b.npostings + 1
           AND a.spacing_valid AS boundary_slot_created,
       r.checkpoints = 32 AND r.npostings = b.npostings + 2 AND r.spacing_valid
           AS first_insert_rolled_back,
       f.checkpoints = b.checkpoints + 1 AND f.npostings = b.npostings + 3
           AND f.spacing_valid AS first_insert_healed_again
FROM layouts_fixed b
LEFT JOIN layouts_boundary a USING (blkno)
LEFT JOIN layouts_rollback r USING (blkno)
LEFT JOIN layouts_restored f USING (blkno)
ORDER BY b.checkpoints;
DROP TABLE layouts_fixed, layouts_boundary, layouts_rollback, layouts_restored;

BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT documentdb_test_helpers.run_explain_and_trim($$
    EXPLAIN (COSTS OFF) SELECT id FROM rum_leaf_index_test.layout_postings
    WHERE term && ARRAY[29] AND id >= 4000
$$);
COMMIT;
BEGIN;
SET LOCAL enable_seqscan TO off;
SELECT array_agg(id ORDER BY id) = ARRAY[4000,4001,4002,4003]
    AS converted_boundary_seek_finds_rows
FROM rum_leaf_index_test.layout_postings
WHERE term && ARRAY[29] AND id >= 4000;
COMMIT;
DROP TABLE rum_leaf_index_test.layout_postings;
RESET documentdb_rum.enable_optimized_item_indexes_update;
