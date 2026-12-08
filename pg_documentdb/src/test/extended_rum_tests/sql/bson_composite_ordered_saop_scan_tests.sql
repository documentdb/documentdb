-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api,documentdb_core,documentdb_api_catalog;

SET documentdb.next_collection_id TO 1200;
SET documentdb.next_collection_index_id TO 1200;

set documentdb.defaultUseCompositeOpClass to on;

SELECT current_setting('documentdb.enable_ordered_saop_multi_range_skip_advance') AS ordered_saop_multi_range_skip_advance \gset
\echo ordered_saop_multi_range_skip_advance: :ordered_saop_multi_range_skip_advance

CREATE SCHEMA ordered_saop_scan_test;
CREATE FUNCTION ordered_saop_scan_test.insert_documents(collection_name text) RETURNS void
 LANGUAGE plpgsql
 AS $$
    BEGIN
    -- a goes from 2 to 2000 and 'b' will be half of a
    PERFORM documentdb_api.insert_one('ordered_saop_scan_test', collection_name,
        bson_build_document('_id', i, 'a', i * 2, 'b', i)) FROM generate_series(1, 1000) i;

    -- a goes from 1 to 1999 odd, and 'b' will be three times i
    PERFORM documentdb_api.insert_one('ordered_saop_scan_test', collection_name,
        bson_build_document('_id', i + 1000, 'a', (i * 2) - 1, 'b', i * 3)) FROM generate_series(1, 1000) i;
    -- 'a' goes from 2001 to 3000 and b walks that in reverse
    PERFORM documentdb_api.insert_one('ordered_saop_scan_test', collection_name,
        bson_build_document('_id', i, 'a', i, 'b', 3001 - i)) FROM generate_series(2001, 3000) i;

    -- now 'a' goes from 4000 to 3001 and 'b' walks that in ascending order
    PERFORM documentdb_api.insert_one('ordered_saop_scan_test', collection_name,
        bson_build_document('_id', i, 'a', 7001 - i, 'b', i)) FROM generate_series(3001, 4000) i;

    -- insert specific interesting values.
    PERFORM documentdb_api.insert_one('ordered_saop_scan_test', collection_name,
        bson_build_document('_id', 4001, 'a', 1000, 'b', 2000));
    END;
 $$;

SELECT ordered_saop_scan_test.insert_documents('ordered_saop_scan_coll');
SELECT ordered_saop_scan_test.insert_documents('ordered_saop_index_coll');
SELECT ordered_saop_scan_test.insert_documents('ordered_saop_index_reverse_coll');
SELECT ordered_saop_scan_test.insert_documents('ordered_saop_index_mixed_coll');
SELECT ordered_saop_scan_test.insert_documents('ordered_saop_index_mixed2_coll');

SELECT COUNT(*) FROM documentdb_api.collection('ordered_saop_scan_test', 'ordered_saop_scan_coll');
SELECT COUNT(*) FROM documentdb_api.collection('ordered_saop_scan_test', 'ordered_saop_index_coll');
SELECT COUNT(*) FROM documentdb_api.collection('ordered_saop_scan_test', 'ordered_saop_index_reverse_coll');
SELECT COUNT(*) FROM documentdb_api.collection('ordered_saop_scan_test', 'ordered_saop_index_mixed_coll');
SELECT COUNT(*) FROM documentdb_api.collection('ordered_saop_scan_test', 'ordered_saop_index_mixed2_coll');

-- create a multikey index on 'a' and 'b' for the index collection
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_coll", "indexes": [ { "key": { "a": 1, "b": 1 }, "name": "a_1_b_1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_reverse_coll", "indexes": [ { "key": { "a": -1, "b": -1 }, "name": "a_-1_b_-1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_mixed_coll", "indexes": [ { "key": { "a": -1, "b": 1 }, "name": "a_-1_b_1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_mixed2_coll", "indexes": [ { "key": { "a": 1, "b": -1 }, "name": "a_1_b_-1" } ] }'::bson, TRUE);


\d documentdb_data.documents_1202
\d documentdb_data.documents_1203
\d documentdb_data.documents_1204
\d documentdb_data.documents_1205

CREATE FUNCTION ordered_saop_scan_test.validate_index_runtime_equivalence(querySpec bson) RETURNS setof bson
 LANGUAGE plpgsql
 AS $$
    DECLARE
        index_query_spec bson;
        index_reverse_query_spec bson;
        index_mixed_query_spec bson;
        index_mixed2_query_spec bson;
        runtime_query_spec bson;
        index_query_backwards_spec bson;
    BEGIN
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_scan_coll" }') INTO runtime_query_spec;
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_index_coll" }') INTO index_query_spec;
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_index_reverse_coll" }') INTO index_reverse_query_spec;
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_index_mixed_coll" }') INTO index_mixed_query_spec;
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_index_mixed2_coll" }') INTO index_mixed2_query_spec;
        SELECT bson_dollar_add_fields(querySpec, '{ "find": "ordered_saop_index_coll", "sort": { "a": -1 } }') INTO index_query_backwards_spec;

        set client_min_messages to warning;
        DROP TABLE IF EXISTS runtime_results;
        DROP TABLE IF EXISTS index_results;
        DROP TABLE IF EXISTS index_reverse_results;
        DROP TABLE IF EXISTS index_mixed_results;
        DROP TABLE IF EXISTS index_mixed2_results;
        DROP TABLE IF EXISTS index_backwards_results;
        reset client_min_messages;

        -- run the runtime query.
        CREATE TEMP TABLE runtime_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', runtime_query_spec);

        -- run the index query
        CREATE TEMP TABLE index_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', index_query_spec);

        -- run the reverse query
        CREATE TEMP TABLE index_reverse_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', index_reverse_query_spec);

        -- run the mixed query
        CREATE TEMP TABLE index_mixed_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', index_mixed_query_spec);

        -- run the second mixed query
        CREATE TEMP TABLE index_mixed2_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', index_mixed2_query_spec);

        -- run the backwards scan query
        CREATE TEMP TABLE index_backwards_results AS SELECT document FROM bson_aggregation_find('ordered_saop_scan_test', index_query_backwards_spec);

        IF (SELECT COUNT(*) FROM (SELECT * FROM runtime_results EXCEPT SELECT * FROM index_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Runtime has results that are not in index results, runtime query %, index query %', runtime_query_spec, index_query_spec;
        END IF;
        IF (SELECT COUNT(*) FROM (SELECT * FROM index_results EXCEPT SELECT * FROM runtime_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Index has results that are not in runtime results, runtime query %, index query %', runtime_query_spec, index_query_spec;
        END IF;

        IF (SELECT COUNT(*) FROM (SELECT * FROM runtime_results EXCEPT SELECT * FROM index_reverse_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Runtime has results that are not in index reverse results, runtime query %, index reverse query %', runtime_query_spec, index_reverse_query_spec;
        END IF;
        IF (SELECT COUNT(*) FROM (SELECT * FROM index_reverse_results EXCEPT SELECT * FROM runtime_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Index reverse has results that are not in runtime results, runtime query %, index reverse query %', runtime_query_spec, index_reverse_query_spec;
        END IF;

        IF (SELECT COUNT(*) FROM (SELECT * FROM runtime_results EXCEPT SELECT * FROM index_mixed_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Runtime has results that are not in index mixed results, runtime query %, index mixed query %', runtime_query_spec, index_mixed_query_spec;
        END IF;
        IF (SELECT COUNT(*) FROM (SELECT * FROM index_mixed_results EXCEPT SELECT * FROM runtime_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Index mixed has results that are not in runtime results, runtime query %, index mixed query %', runtime_query_spec, index_mixed_query_spec;
        END IF;

        IF (SELECT COUNT(*) FROM (SELECT * FROM runtime_results EXCEPT SELECT * FROM index_mixed2_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Runtime has results that are not in index mixed2 results, runtime query %, index mixed2 query %', runtime_query_spec, index_mixed2_query_spec;
        END IF;
        IF (SELECT COUNT(*) FROM (SELECT * FROM index_mixed2_results EXCEPT SELECT * FROM runtime_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Index mixed2 has results that are not in runtime results, runtime query %, index mixed2 query %', runtime_query_spec, index_mixed2_query_spec;
        END IF;

        IF (SELECT COUNT(*) FROM (SELECT * FROM runtime_results EXCEPT SELECT * FROM index_backwards_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Runtime has results that are not in index backwards results, runtime query %, index backwards query %', runtime_query_spec, index_backwards_query_spec;
        END IF;
        IF (SELECT COUNT(*) FROM (SELECT * FROM index_backwards_results EXCEPT SELECT * FROM runtime_results) AS subquery) > 0 THEN
            RAISE EXCEPTION 'Index backwards has results that are not in runtime results, runtime query %, index backwards query %', runtime_query_spec, index_backwards_query_spec;
        END IF;
        RETURN QUERY SELECT document FROM index_results;
    END;
    $$;

-- make it so that > 1 variable terms force ordered scans.
set documentdb.max_non_ordered_term_scan_threshold to 1;

-- validate from explain we are using ordered scans
set documentdb.enableExtendedExplainPlans to on;
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson);
$cmd$);

-- TODO: This should not take 2999 loops
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": -1 } }'::bson);
$cmd$);

-- ===== Explain: sort matching index direction should not cause excessive loops =====

-- sort {a: 1} matches prefix of index {a: 1, b: 1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": 1 } }'::bson);
$cmd$);

-- sort {a: 1, b: 1} matches full index {a: 1, b: 1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": 1, "b": 1 } }'::bson);
$cmd$);

-- sort {a: -1} matches prefix of index {a: -1, b: -1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": -1 } }'::bson);
$cmd$);

-- sort {a: -1, b: -1} matches full index {a: -1, b: -1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": -1, "b": -1 } }'::bson);
$cmd$);

-- sort {a: -1} matches prefix of index {a: -1, b: 1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": -1 } }'::bson);
$cmd$);

-- sort {a: -1, b: 1} matches full index {a: -1, b: 1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": -1, "b": 1 } }'::bson);
$cmd$);

-- sort {a: 1} matches prefix of index {a: 1, b: -1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": 1 } }'::bson);
$cmd$);

-- sort {a: 1, b: -1} matches full index {a: 1, b: -1} with two $in
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } }, "sort": { "a": 1, "b": -1 } }'::bson);
$cmd$);

-- $in on 'a' with $lt on 'b', sort {a: 1} matching index prefix
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 5, 16, 100, 500, 1000, 2005, 3001 ] }, "b": { "$lt": 100 } }, "sort": { "a": 1 } }'::bson);
$cmd$);

-- large $in on 'a' with $lt on 'b', sort {a: 1} matching index prefix
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 2, 4, 6, 8, 10, 50, 100, 200, 500, 1000, 1500, 2000, 2500, 3000, 3500, 4000 ] }, "b": { "$lt": 500 } }, "sort": { "a": 1 } }'::bson);
$cmd$);

-- large $in on both with sort matching full index {a: 1, b: 1}
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 2, 4, 6, 8, 10, 50, 100, 200, 500, 1000, 1500, 2000, 2500, 3000, 3500, 4000 ] }, "b": { "$in": [ 1, 2, 3, 4, 5, 50, 100, 200, 500, 1000, 1500, 2000, 2500, 3000, 3500, 4000 ] } }, "sort": { "a": 1, "b": 1 } }'::bson);
$cmd$);

-- $in on 'a' with $lt on 'b', sort {a: -1} matching reverse index prefix
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 5, 16, 100, 500, 1000, 2005, 3001 ] }, "b": { "$lt": 100 } }, "sort": { "a": -1 } }'::bson);
$cmd$);

-- $in on 'a' with $lt on 'b', sort {a: 1} matching mixed2 index prefix
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 5, 16, 100, 500, 1000, 2005, 3001 ] }, "b": { "$lt": 100 } }, "sort": { "a": 1 } }'::bson);
$cmd$);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ] }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$gt": 5 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$gt": 16 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$lt": 16 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$gt": 10, "$lt": 16 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$gt": 10, "$lt": 20 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ] } } }'::bson
);

-- $in on 'a' combined with $gte/$lte (inclusive bounds) on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2500 ] }, "b": { "$gte": 5, "$lte": 500 } } }'::bson
);

-- $in on 'a' combined with $gt/$lt range on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2500 ] }, "b": { "$gt": 100, "$lt": 300 } } }'::bson
);

-- $in on 'b' combined with $gte/$lte range on 'a'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$gte": 100, "$lte": 500 }, "b": { "$in": [ 50, 100, 150, 200, 250 ] } } }'::bson
);

-- $in on both 'a' and 'b' with $gte on both
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 2005, 16, 3001 ], "$gte": 16 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ], "$gte": 2005 } } }'::bson
);

-- $in on both 'a' and 'b' with $lte on both
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 2005, 16, 3001 ], "$lte": 2005 }, "b": { "$in": [ 8, 6, 2005, 2995, 2996, 4000 ], "$lte": 8 } } }'::bson
);

-- Intervening index entries must not skip the next leading scalar-array value
-- when the descending suffix has values excluded by its fixed upper bound.
WITH results AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005 ] }, "b": { "$in": [ 8, 2005, 2995 ], "$lte": 8 } } }'::bson
)) SELECT COUNT(*) AS preserved_leading_value_count FROM results \gset
\echo preserved leading scalar-array value count: :preserved_leading_value_count

-- Advancing past an excluded suffix scalar-array value must preserve the next
-- valid leading/suffix pair.
WITH results AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 17, 2005 ], "$lte": 2005 }, "b": { "$in": [ 6, 8, 27, 2005 ], "$lte": 8 } } }'::bson
)) SELECT COUNT(*) AS preserved_suffix_pair_count FROM results \gset
\echo preserved valid leading/suffix pair count: :preserved_suffix_pair_count

-- $in on 'a' with $ne on 'b' (not equal)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 1000, 2500 ] }, "b": { "$ne": 500 } } }'::bson
);

-- $in on 'a' with exact equality on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": 5 } }'::bson
);

-- exact equality on 'a' with $in on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": 1000, "b": { "$in": [ 500, 1001, 2000, 2001 ] } } }'::bson
);

-- $in on 'a' with $nin on 'b' (not in)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 30, 40, 20, 50 ] }, "b": { "$nin": [ 5, 10, 15 ] } } }'::bson
);

-- $in on 'a' with $exists true on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 2500, 500, 3500 ] }, "b": { "$exists": true } } }'::bson
);

-- $in on 'a' with $gte/$lt range on 'b' (half-open interval)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 2, 3, 1999, 2000 ] }, "b": { "$gte": 1, "$lt": 1000 } } }'::bson
);

-- $in on 'a' with $gt/$lte range on 'b' (other half-open interval)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 2, 3, 1999, 2000 ] }, "b": { "$gt": 500, "$lte": 1000 } } }'::bson
);

-- large $in list on 'a' with range on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 50, 2000, 2500, 3000, 3500, 100, 200, 500, 1000, 1500, 4000 ] }, "b": { "$gt": 0, "$lt": 2000 } } }'::bson
);

-- $in on 'a' where no documents match (empty result expected)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5000, 6000, 7000 ] }, "b": { "$in": [ 1, 2, 3 ] } } }'::bson
);

-- $in on 'a' with single value, combined with $in on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1000 ] }, "b": { "$in": [ 500, 2000, 3000 ] } } }'::bson
);

-- $in with $gte and $lte forming a tight range on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 100, 200, 300 ], "$gte": 100, "$lte": 300 }, "b": { "$in": [ 50, 100, 150 ], "$gte": 50, "$lte": 150 } } }'::bson
);

-- $in with range that excludes all $in values on 'a' (contradictory - empty result)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 2005, 3001 ], "$gt": 5000 }, "b": { "$in": [ 8, 6 ] } } }'::bson
);

-- $in on 'a' with $mod on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200 ] }, "b": { "$mod": [ 3, 0 ] } } }'::bson
);

-- boundary values: $in covering edge ranges of all data batches
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 2, 2001, 3000, 3001, 1999, 2000, 4000 ] }, "b": { "$in": [ 1, 2000, 3000, 1000, 3001, 4000 ] } } }'::bson
);

-- $in on 'a' with overlapping values in data batches (a=1000 has two docs)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 998, 999, 1000, 1001, 1002 ] }, "b": { "$gte": 1, "$lte": 3000 } } }'::bson
);

-- $in on 'a' targeting only odd values with $in on 'b' targeting multiples of 3
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 3, 5, 7, 9, 11 ] }, "b": { "$in": [ 3, 6, 9, 12, 15, 18 ] } } }'::bson
);

-- $in on 'a' targeting only even values with range on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 4, 6, 8, 10, 12 ] }, "b": { "$gt": 0, "$lt": 10 } } }'::bson
);

-- sort ascending with $in on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": { "$in": [ 5, 50, 500, 1000 ] } }, "sort": { "a": 1 } }'::bson
);

-- sort descending with $in on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 1000, 100, 2000 ] }, "b": { "$in": [ 500, 5, 50, 1000 ] } }, "sort": { "a": -1 } }'::bson
);

-- sort on 'b' ascending with $in on 'a'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 1000, 100, 2000 ] }, "b": { "$gt": 0, "$lt": 1000 } }, "sort": { "b": 1 } }'::bson
);

-- sort matching full ascending index {a: 1, b: 1}
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": { "$in": [ 5, 50, 500, 1000 ] } }, "sort": { "a": 1, "b": 1 } }'::bson
);

-- sort matching full descending index {a: -1, b: -1}
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": { "$in": [ 5, 50, 500, 1000 ] } }, "sort": { "a": -1, "b": -1 } }'::bson
);

-- sort matching full mixed index {a: -1, b: 1}
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": { "$in": [ 5, 50, 500, 1000 ] } }, "sort": { "a": -1, "b": 1 } }'::bson
);

-- sort matching full mixed index {a: 1, b: -1}
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000, 2000 ] }, "b": { "$in": [ 5, 50, 500, 1000 ] } }, "sort": { "a": 1, "b": -1 } }'::bson
);

-- $in on 'a' with $lt on 'b', sort matching ascending prefix
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 16, 100, 500, 1000, 2005, 3001 ] }, "b": { "$lt": 100 } }, "sort": { "a": 1 } }'::bson
);

-- large $in on 'a' with $lte on 'b', sort matching ascending prefix
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 4, 6, 8, 10, 50, 100, 200, 500, 1000, 1500, 2000, 2500, 3000, 3500, 4000 ] }, "b": { "$lte": 500 } }, "sort": { "a": 1 } }'::bson
);

-- $in on 'a' with $gte/$lt range on 'b', sort matching full ascending index
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2000, 3000 ] }, "b": { "$gte": 10, "$lt": 200 } }, "sort": { "a": 1, "b": 1 } }'::bson
);

-- $in on both.
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 1000, 20, 2000, 100, 200, 500, 3000 ] }, "b": { "$in": [ 5, 100, 500, 10, 50, 1000 ] } } }'::bson
);

-- $in on both
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200, 500, 1000 ] }, "b": { "$in": [ 5, 10, 50, 100, 500 ] } } }'::bson
);

-- projection with $in on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 1000 ] }, "b": { "$in": [ 5, 50, 500 ] } }, "projection": { "a": 1, "b": 1 } }'::bson
);

-- ===== Additional operator tests =====

-- $in on 'a' with $type on 'b' (type 16 = int32, type 18 = int64)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    bson_build_document('filter', bson_build_document('a', bson_build_document('$in', '{ 10, 100, 500, 2000 }'::int4[]), 'b', bson_build_document('$type', 16)))
);

-- $in on 'a' with $type "number" on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2000 ] }, "b": { "$type": "int" } } }'::bson
);

-- $in on 'a' with $not wrapping $gt on 'b' (equivalent to $lte)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2000 ] }, "b": { "$not": { "$gt": 100 } } } }'::bson
);

-- $in on 'a' with $not wrapping $lt on 'b' (equivalent to $gte)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500, 2000 ] }, "b": { "$not": { "$lt": 50 } } } }'::bson
);

-- $in on 'a' with $not wrapping $in on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200 ] }, "b": { "$not": { "$in": [ 5, 10, 50, 100 ] } } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200 ] }, "b": { "$nin": [ 5, 10, 50, 100 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200 ] }, "b": { "$not": { "$in": [ 6, 12, 18, 24 ] } } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20, 100, 200 ] }, "b": { "$nin": [ 6, 12, 18, 24 ] } } }'::bson
);

-- $and with $in on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "$and": [ { "a": { "$in": [ 10, 100, 1000 ] } }, { "b": { "$in": [ 5, 50, 500 ] } } ] } }'::bson
);

-- $and with $in and range operators combined
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "$and": [ { "a": { "$in": [ 10, 100, 500, 1000, 2000 ] } }, { "a": { "$gte": 100 } }, { "b": { "$lt": 600 } } ] } }'::bson
);

-- $or at top-level with $in on both branches
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "$or": [ { "a": { "$in": [ 10, 20 ] }, "b": { "$in": [ 5, 10 ] } }, { "a": { "$in": [ 2500, 3000 ] }, "b": { "$in": [ 500, 1 ] } } ] } }'::bson
);

-- $or with mixed operators on different branches
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "$or": [ { "a": { "$in": [ 10, 100 ] }, "b": { "$gt": 0, "$lt": 10 } }, { "a": { "$gte": 2500, "$lte": 2600 }, "b": { "$in": [ 450, 400, 500 ] } } ] } }'::bson
);

-- $in on 'a' with $mod on 'b' (remainder 1 when divided by 5)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 4, 6, 8, 10 ] }, "b": { "$mod": [ 5, 1 ] } } }'::bson
);

-- $in on 'a' with $exists false on 'b' (all docs have 'b', should return nothing)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ] }, "b": { "$exists": false } } }'::bson
);

-- $in on both with $ne to exclude specific values
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 300, 10, 200, 20, 30, 100 ], "$ne": 20 }, "b": { "$in": [ 5, 10, 15, 50, 100, 150 ], "$ne": 10 } } }'::bson
);

-- $in on 'a' with compound $and/$or on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 1000, 100 ] }, "$or": [ { "b": { "$lt": 10 } }, { "b": { "$gt": 400 } } ] } }'::bson
);

-- ===== Unsatisfiable / contradictory query tests (should all return empty results) =====

-- $gt and $lt on 'a' with inverted range (gt > lt, impossible)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ], "$gt": 1000, "$lt": 5 }, "b": { "$in": [ 5, 50, 500 ] } } }'::bson
);

-- $gte and $lte on 'b' with inverted range (gte > lte, impossible)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ] }, "b": { "$in": [ 5, 50, 500 ], "$gte": 1000, "$lte": 1 } } }'::bson
);

-- $in on 'a' with values outside any data range, combined with range on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ -100, -50, 0 ] }, "b": { "$gt": 0, "$lt": 100 } } }'::bson
);

-- $in on 'b' with values that exist nowhere, combined with range on 'a'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$gte": 1, "$lte": 4000 }, "b": { "$in": [ -1, -2, -3 ] } } }'::bson
);

-- $gt on 'a' beyond max value (a max is 4000)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ], "$gt": 50000 }, "b": { "$in": [ 5, 50, 500 ] } } }'::bson
);

-- $lt on 'a' below min value (a min is 1)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ], "$lt": -100 }, "b": { "$in": [ 5, 50, 500 ] } } }'::bson
);

-- both 'a' and 'b' $in with completely non-overlapping values with range
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ], "$gt": 500 }, "b": { "$in": [ 5, 50, 500 ], "$lt": 5 } } }'::bson
);

-- $in with empty array on 'a' (no values to match at all)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [] }, "b": { "$in": [ 5, 50, 500 ] } } }'::bson
);

-- $in with empty array on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ] }, "b": { "$in": [] } } }'::bson
);

-- $in with empty arrays on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [] }, "b": { "$in": [] } } }'::bson
);

-- $in on 'a' with $gt that excludes every $in value, and tight $lte on 'b'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 5, 10, 15 ], "$gt": 15 }, "b": { "$lte": 100 } } }'::bson
);

-- $in on 'b' with $lt that excludes every $in value
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 100, 500 ] }, "b": { "$in": [ 50, 100, 500 ], "$lt": 50 } } }'::bson
);

-- $and with contradictory conditions on 'a'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "$and": [ { "a": { "$gt": 500 } }, { "a": { "$lt": 100 } } ], "b": { "$in": [ 5, 50, 500 ] } } }'::bson
);

-- $ne matching all $in values on 'a' (every value is excluded)
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10 ], "$ne": 10 }, "b": { "$in": [ 5, 50 ] } } }'::bson
);

-- $nin excluding all $in values on 'a'
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 10, 20 ], "$nin": [ 10, 20 ] }, "b": { "$in": [ 5, 10 ] } } }'::bson
);

-- very large non-existent values in $in on both paths
SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 999999, 888888, 777777 ] }, "b": { "$in": [ 999999, 888888, 777777 ] } } }'::bson
);

TRUNCATE documentdb_data.documents_1201;
TRUNCATE documentdb_data.documents_1202;
TRUNCATE documentdb_data.documents_1203;
TRUNCATE documentdb_data.documents_1204;
TRUNCATE documentdb_data.documents_1205;

-- now insert "a" going from 1 to 10, and b going from 1 to 10 for every value of a
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_scan_coll', bson_build_document('_id', i * 10 + j, 'a', i, 'b', j))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j;
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_index_coll', bson_build_document('_id', i * 10 + j, 'a', i, 'b', j))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j;
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_index_reverse_coll', bson_build_document('_id', i * 10 + j, 'a', i, 'b', j))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j;
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_index_mixed_coll', bson_build_document('_id', i * 10 + j, 'a', i, 'b', j))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j;
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_index_mixed2_coll', bson_build_document('_id', i * 10 + j, 'a', i, 'b', j))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j;

-- Verify that fixed bounds and scalar-array/range intersections return the
-- same results for runtime evaluation and every ordered index direction.
SET enable_seqscan TO off;

DO $$
DECLARE
    case_name text;
    query_spec_text text;
    expected_count bigint;
    plan_name text;
    command_fields_text text;
    index_query_spec_text text;
    result_count bigint;
    uses_ordered_scan bool;
BEGIN
FOR case_name, query_spec_text, expected_count IN
    SELECT *
    FROM (VALUES
        ('nin_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$nin": [ 1, 3 ] } }, { "b": 4 } ] } }',
         2::bigint),
        ('in_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$in": [ 2, 4, 8 ] } }, { "b": 4 } ] } }',
         2::bigint),
        ('gte_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$gte": 3 } }, { "b": 4 } ] } }',
         2::bigint),
        ('lte_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$lte": 8 } }, { "b": 4 } ] } }',
         2::bigint),
        ('bounded_range_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$gte": 3 } }, { "b": { "$lte": 8 } }, { "b": 4 } ] } }',
         2::bigint),
        ('all_operators_with_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$nin": [ 3, 7 ] } }, { "b": { "$in": [ 2, 4, 6, 8 ] } }, { "b": { "$gte": 4 } }, { "b": { "$lte": 8 } }, { "b": 6 } ] } }',
         2::bigint),
        ('all_operators_without_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$nin": [ 3, 7 ] } }, { "b": { "$in": [ 2, 4, 6, 8 ] } }, { "b": { "$gte": 4 } }, { "b": { "$lte": 8 } } ] } }',
         6::bigint),
        ('nin_excludes_equality',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$nin": [ 4, 7 ] } }, { "b": { "$in": [ 2, 4, 6, 8 ] } }, { "b": { "$gte": 4 } }, { "b": { "$lte": 8 } }, { "b": 4 } ] } }',
         0::bigint),
        ('inclusive_lower_boundary',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$gte": 4 } }, { "b": { "$lte": 8 } }, { "b": 4 } ] } }',
         2::bigint),
        ('inclusive_upper_boundary',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$gte": 4 } }, { "b": { "$lte": 8 } }, { "b": 8 } ] } }',
         2::bigint),
        ('disjoint_in_and_range',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$in": [ 2, 4 ] } }, { "b": { "$gte": 6 } }, { "b": { "$lte": 8 } } ] } }',
         0::bigint),
        ('in_value_outside_upper_bound',
         '{ "filter": { "a": { "$in": [ 2, 7 ] }, "$and": [ { "b": { "$in": [ 4, 8 ] } }, { "b": { "$gte": 2 } }, { "b": { "$lte": 6 } }, { "b": 8 } ] } }',
         0::bigint)
    ) AS cases(case_name, query_spec, expected_count)
LOOP
    FOR plan_name, command_fields_text IN
        SELECT *
        FROM (VALUES
            ('ascending', '{ "find": "ordered_saop_index_coll" }'),
            ('descending', '{ "find": "ordered_saop_index_reverse_coll" }'),
            ('mixed', '{ "find": "ordered_saop_index_mixed_coll" }'),
            ('mixed_reverse', '{ "find": "ordered_saop_index_mixed2_coll" }'),
            ('backward', '{ "find": "ordered_saop_index_coll", "sort": { "a": -1 } }')
        ) AS plans(plan_name, command_fields)
    LOOP
        SELECT bson_dollar_add_fields(query_spec_text::bson, command_fields_text::bson)::text
        INTO index_query_spec_text;

        SELECT bool_or(line LIKE '%scanType: ordered%') INTO uses_ordered_scan
        FROM documentdb_test_helpers.run_explain_and_trim(format(
            'EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
             SELECT document FROM bson_aggregation_find(
                 ''ordered_saop_scan_test'', %L::bson)',
            index_query_spec_text)) AS plan(line);

        IF NOT COALESCE(uses_ordered_scan, false) THEN
            RAISE EXCEPTION 'case % did not use an ordered % scan',
                case_name, plan_name;
        END IF;
    END LOOP;

    SELECT count(*) INTO result_count
    FROM ordered_saop_scan_test.validate_index_runtime_equivalence(query_spec_text::bson);

    SELECT bson_dollar_add_fields(
        query_spec_text::bson,
        '{ "find": "ordered_saop_index_mixed2_coll" }')::text
    INTO index_query_spec_text;

    SET client_min_messages TO warning;
    DROP TABLE IF EXISTS matrix_mixed2_results;
    RESET client_min_messages;

    CREATE TEMP TABLE matrix_mixed2_results AS
    SELECT document
    FROM bson_aggregation_find('ordered_saop_scan_test', index_query_spec_text::bson);

    IF EXISTS (
        SELECT * FROM runtime_results
        EXCEPT
        SELECT * FROM matrix_mixed2_results
    ) OR EXISTS (
        SELECT * FROM matrix_mixed2_results
        EXCEPT
        SELECT * FROM runtime_results
    ) THEN
        RAISE EXCEPTION 'case % differs for the second mixed-direction index',
            case_name;
    END IF;

    IF result_count <> expected_count THEN
        RAISE EXCEPTION 'case % expected % matching documents, found %',
            case_name, expected_count, result_count;
    END IF;

    RAISE NOTICE 'ordered SAOP case % matched runtime results for all 5 ordered scans: % documents (expected %)',
        case_name, result_count, expected_count;
END LOOP;
END;
$$ LANGUAGE plpgsql;

RESET enable_seqscan;

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 1, 2, 3 ] }, "b": { "$in": [ 1, 4, 7 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 4, 11, 3 ] }, "b": { "$in": [ 7, 1, 9 ] } } }'::bson
);

SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 4, 11, 3 ] }, "b": { "$in": [ 17, -1, 9 ] } } }'::bson
);

-- now form an incredibly large query to handle the $in scenarios of cross-product in a path
TRUNCATE documentdb_data.documents_1201;
TRUNCATE documentdb_data.documents_1202;
TRUNCATE documentdb_data.documents_1203;
TRUNCATE documentdb_data.documents_1204;
TRUNCATE documentdb_data.documents_1205;

SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_scan_coll', bson_build_document('_id', i, 'a', 'avalue' || i, 'b', 'bvalue' || i))) FROM generate_series(1, 10000) AS i;

INSERT INTO documentdb_data.documents_1202 SELECT 1202, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1203 SELECT 1203, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1204 SELECT 1204, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1205 SELECT 1205, object_id, document FROM documentdb_data.documents_1201;

-- now form a large $in query.
WITH raw_values AS (SELECT ARRAY_AGG( 'avalue' || i ) as a_values, ARRAY_AGG( 'bvalue' || i ) as b_values FROM generate_series(1, 5000) AS i)
SELECT bson_build_document('filter', bson_build_document('a', bson_build_document('$in', a_values), 'b', bson_build_document('$in', b_values)))::bson AS query_spec FROM raw_values \gset
WITH r1 AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    :'query_spec'
)) SELECT COUNT(*) FROM r1;

TRUNCATE documentdb_data.documents_1201;
TRUNCATE documentdb_data.documents_1202;
TRUNCATE documentdb_data.documents_1203;
TRUNCATE documentdb_data.documents_1204;
TRUNCATE documentdb_data.documents_1205;

-- drop the indexes and recreate them with 3 paths
CALL documentdb_api.drop_indexes('ordered_saop_scan_test', '{ "dropIndexes": "ordered_saop_index_coll", "index": "a_1_b_1" }');
CALL documentdb_api.drop_indexes('ordered_saop_scan_test', '{ "dropIndexes": "ordered_saop_index_reverse_coll", "index": "a_-1_b_-1" }');
CALL documentdb_api.drop_indexes('ordered_saop_scan_test', '{ "dropIndexes": "ordered_saop_index_mixed_coll", "index": "a_-1_b_1" }');
CALL documentdb_api.drop_indexes('ordered_saop_scan_test', '{ "dropIndexes": "ordered_saop_index_mixed2_coll", "index": "a_1_b_-1" }');

-- create 3 path indexes
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_coll", "indexes": [ { "key": { "a": 1, "b": 1, "c": 1 }, "name": "a_1_b_1_c_1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_reverse_coll", "indexes": [ { "key": { "a": -1, "b": -1, "c": -1 }, "name": "a_-1_b_-1_c_-1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_mixed_coll", "indexes": [ { "key": { "a": -1, "b": 1, "c": -1 }, "name": "a_-1_b_1_c_-1" } ] }'::bson, TRUE);
SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_index_mixed2_coll", "indexes": [ { "key": { "a": 1, "b": -1, "c": -1 }, "name": "a_1_b_-1_c_-1" } ] }'::bson, TRUE);

-- generate the permutation of a: [ 1 - 10], b: [ 1 - 10 ], c: [ 1 - 10 ] for a total of 1000 documents to test the SAOP scan with more paths in the index
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_scan_coll', bson_build_document('_id', i + (j - 1) * 10 + (k - 1) * 100, 'a', i, 'b', j, 'c', k))) FROM generate_series(1, 10) AS i, generate_series(1, 10) AS j, generate_series(1, 10) AS k;

INSERT INTO documentdb_data.documents_1202 SELECT 1202, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1203 SELECT 1203, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1204 SELECT 1204, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1205 SELECT 1205, object_id, document FROM documentdb_data.documents_1201;

-- test the combo of skip scan && $SAOP scans ($lt)
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$lt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$lt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$lt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$lt": 5 } } }'::bson);
$cmd$);

WITH r1 AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$lt": 5 } } }'
)) SELECT COUNT(*) FROM r1;

-- test the combo of skip scan && $SAOP scans ($gt)
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 5 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 5 } } }'::bson);
$cmd$);

WITH r1 AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 5 } } }'
)) SELECT COUNT(*) FROM r1;


-- test the combo of skip scan && $SAOP scans ($gt with $gt not matching anything)
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 15 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_reverse_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 15 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 15 } } }'::bson);
$cmd$);

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_index_mixed2_coll", "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 15 } } }'::bson);
$cmd$);

WITH r1 AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    '{ "filter": { "a": { "$in": [ 2, 9 ] }, "c": { "$gt": 15 } } }'
)) SELECT COUNT(*) FROM r1;

-- ===== Forced ordered scan on a root wildcard index with a simple filter =====
-- A root wildcard ("$**") index forced into an ordered scan by the low
-- max_non_ordered_term_scan_threshold. A simple single-path filter should
-- push down to the wildcard root index.
SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_wildcard_root_coll',
    bson_build_document('_id', i, 'a', i, 'b', i * 2, 'c', i * 3))) FROM generate_series(1, 100) i;

SELECT documentdb_api_internal.create_indexes_non_concurrently('ordered_saop_scan_test',
    '{ "createIndexes": "ordered_saop_wildcard_root_coll", "indexes": [ { "key": { "$**": 1 }, "name": "wc_1", "enableOrderedIndex": true } ] }'::bson, TRUE);

set enable_seqscan to off;

SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 5, 16, 42, 77 ] } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 5, 16, 42, 77 ] } } }'::bson);

-- Same $in semantics on field "b" (b = i * 2).
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "b": { "$in": [ 10, 32, 84, 154 ] } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "b": { "$in": [ 10, 32, 84, 154 ] } } }'::bson);

-- Same $in semantics on field "c" (c = i * 3).
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "c": { "$in": [ 15, 48, 126, 231 ] } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "c": { "$in": [ 15, 48, 126, 231 ] } } }'::bson);

-- Multiple filters against the wildcard index: a single ordered walk can only
-- drive one wildcard path, so the index bounds consider one path and the
-- remaining filter is applied via runtime recheck. { a: $in [5,16,42,77] }
-- yields a=5,16,42,77 (b=10,32,84,154); the b > 20 recheck keeps a=16,42,77.
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 5, 16, 42, 77 ] }, "b": { "$gt": 20 } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 5, 16, 42, 77 ] }, "b": { "$gt": 20 } } }'::bson);

-- Multiple bounds on the SAME wildcard path form a range that is pushed into
-- the single ordered walk (lower and upper bound combined), so no runtime
-- recheck is needed for the range. { a: { $gt: 3, $lt: 6 } } yields a=4,5.
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$gt": 3, "$lt": 6 } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$gt": 3, "$lt": 6 } } }'::bson);

-- $in combined with a range bound on the SAME wildcard path: the $in discrete
-- bounds are constrained by the > 6 lower bound within the single walk.
-- { a: { $in: [1,4,5,9], $gt: 6 } } keeps only a=9.
SELECT documentdb_test_helpers.run_explain_and_trim( $cmd$
EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF)
    SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
        '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 1, 4, 5, 9 ], "$gt": 6 } } }'::bson);
$cmd$);

SELECT document FROM bson_aggregation_find('ordered_saop_scan_test',
    '{ "find": "ordered_saop_wildcard_root_coll", "filter": { "a": { "$in": [ 1, 4, 5, 9 ], "$gt": 6 } } }'::bson);

reset enable_seqscan;

-- A large $all on multi-key "a" with $in on "b" exceeds the default threshold and falls back to an ordered scan.
RESET documentdb.max_non_ordered_term_scan_threshold;
TRUNCATE documentdb_data.documents_1201;
TRUNCATE documentdb_data.documents_1202;
TRUNCATE documentdb_data.documents_1203;
TRUNCATE documentdb_data.documents_1204;
TRUNCATE documentdb_data.documents_1205;

SELECT COUNT(documentdb_api.insert_one('ordered_saop_scan_test', 'ordered_saop_scan_coll',
    bson_build_document('_id', i, 'a', ARRAY(SELECT generate_series(i % 4, i % 4 + 120)), 'b', i % 20, 'c', i)))
FROM generate_series(1, 200) AS i;

INSERT INTO documentdb_data.documents_1202 SELECT 1202, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1203 SELECT 1203, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1204 SELECT 1204, object_id, document FROM documentdb_data.documents_1201;
INSERT INTO documentdb_data.documents_1205 SELECT 1205, object_id, document FROM documentdb_data.documents_1201;

SELECT bson_build_document('filter', bson_build_document(
    'a', bson_build_document('$all', ARRAY(SELECT generate_series(1, 120))),
    'b', bson_build_document('$in', ARRAY(SELECT generate_series(1, 10))))) AS multikey_query_spec \gset

set enable_seqscan to off;

SELECT BOOL_OR(explain_line LIKE '%scanType: ordered%') AS uses_ordered_scan
FROM documentdb_test_helpers.run_explain_and_trim(FORMAT(
    'EXPLAIN (ANALYZE ON, COSTS OFF, BUFFERS OFF, SUMMARY OFF, TIMING OFF) SELECT document FROM bson_aggregation_find(%L, %L::bson)',
    'ordered_saop_scan_test',
    bson_dollar_add_fields(:'multikey_query_spec'::bson, '{ "find": "ordered_saop_index_coll" }')::text)) explain_line;

WITH r1 AS (SELECT ordered_saop_scan_test.validate_index_runtime_equivalence(
    :'multikey_query_spec'
)) SELECT COUNT(*) FROM r1;

reset enable_seqscan;