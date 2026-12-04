-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET search_path TO documentdb_api, documentdb_core, documentdb_api_catalog,
    public;
SET documentdb.next_collection_id TO 30124000;
SET documentdb.next_collection_index_id TO 30124000;
SET citus.next_shard_id TO 301240000;
SET documentdb.enableDynamicCursors TO on;
SET documentdb.defaultUseCompositeOpClass TO on;
SET documentdb.alternate_index_handler_name TO 'extended_rum';
SET documentdb.useFileBasedPersistedCursors TO on;
SET documentdb.use_file_based_persisted_dynamic_cursors TO on;
SET documentdb.enable_dynamic_cursor_with_skiplimit TO on;
SET documentdb.enablePerCollectionPlannerStatistics TO on;
SET documentdb.enableCompositeIndexPlanner TO on;
SET documentdb.enablePlannerStatisticsNewCollections TO on;

SELECT create_collection('shard_eq_cursor_db', 'docs');
SELECT shard_collection('shard_eq_cursor_db', 'docs', '{"a":"hashed"}', false);
SELECT COUNT(insert_one('shard_eq_cursor_db', 'docs',
    FORMAT('{"_id":%s,"a":%s,"b":%s,"c":%s,"s":"item%s"}',
        i, 1 + (i - 1) / 12, 12 - mod(i - 1, 12),
        1 + mod(i - 1, 12), 12 - mod(i - 1, 12))::bson))
FROM generate_series(1, 36) i;
SET documentdb_core.enableCollation TO on;
SET documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_eq_cursor_db', '{"createIndexes":"docs","indexes":[
        {"key":{"a":1,"b":1},"name":"ab","enableOrderedIndex":true},
        {"key":{"a":1,"s":1},"name":"as_numeric","enableOrderedIndex":true,
         "collation":{"locale":"en","numericOrdering":true}}
    ]}', true);
SELECT documentdb_api.compact('{"compact":"docs","$db":"shard_eq_cursor_db","mode":"updateStats"}');

SELECT COUNT(insert_one('shard_eq_cursor_db', 'refs',
    FORMAT('{"_id":%s,"a":%s}', 100 + i, i)::bson))
FROM generate_series(1, 2) i;
SELECT create_collection('shard_eq_cursor_db', 'compound_docs');
SELECT shard_collection('shard_eq_cursor_db', 'compound_docs',
    '{"a":"hashed","z":"hashed"}', false);
SELECT COUNT(insert_one('shard_eq_cursor_db', 'compound_docs',
    FORMAT('{"_id":%s,"a":1,"z":%s,"b":%s}', i, 1 + (i - 1) / 6, 13 - i)::bson))
FROM generate_series(1, 12) i;
SELECT documentdb_api_internal.create_indexes_non_concurrently(
    'shard_eq_cursor_db', '{"createIndexes":"compound_docs","indexes":[
        {"key":{"a":1,"z":1,"b":1},"name":"azb","enableOrderedIndex":true}
    ]}', true);
SELECT documentdb_api.compact('{"compact":"compound_docs","$db":"shard_eq_cursor_db","mode":"updateStats"}');

SET search_path TO documentdb_api, documentdb_core, documentdb_api_catalog,
    documentdb_api_internal, public;

-- The multinode wrapper keeps all data shards on workers.
DO $$
BEGIN
    IF EXISTS (SELECT FROM pg_dist_node WHERE groupid <> 0) AND (EXISTS (
        SELECT FROM pg_dist_shard s JOIN pg_dist_placement p USING (shardid)
        WHERE s.logicalrelid = 'documentdb_data.documents_30124000'::regclass
          AND p.groupid = 0
    ) OR NOT EXISTS (
        SELECT FROM pg_dist_shard s JOIN pg_dist_placement p USING (shardid)
        WHERE s.logicalrelid = 'documentdb_data.documents_30124000'::regclass
          AND p.groupid <> 0
    )) THEN
        RAISE EXCEPTION 'expected all data shards on a remote worker';
    END IF;
END;
$$;

SET citus.max_adaptive_executor_pool_size TO 1;
SET enable_seqscan TO off;

-- Configure the cached worker connections used by remote cursor execution.
DO $$
BEGIN
    PERFORM set_config('documentdb_core.enableCollation', 'on', false),
            set_config('documentdb.enableCollationWithNonUniqueOrderedIndexes', 'on', false)
    FROM collection('shard_eq_cursor_db', 'docs');
END;
$$;

-- The ordered index supplies the requested order.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL enable_seqscan TO off;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db',
    '{"find":"docs","filter":{"a":1},"sort":{"b":1}}');
$query$);
ROLLBACK;

-- An unindexed sort remains explicit.
BEGIN;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db',
    '{"find":"docs","filter":{"a":1},"sort":{"c":1}}');
$query$);
ROLLBACK;

-- Matching numeric collation retains index ordering.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL enable_seqscan TO off;
SET LOCAL documentdb_core.enableCollation TO on;
SET LOCAL documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db',
    '{"find":"docs","filter":{"a":1},"sort":{"s":1},"collation":{"locale":"en","numericOrdering":true}}');
$query$);
ROLLBACK;

-- An incompatible collation requires an explicit sort.
BEGIN;
SET LOCAL documentdb_core.enableCollation TO on;
SET LOCAL documentdb.enableCollationWithNonUniqueOrderedIndexes TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db',
    '{"find":"docs","filter":{"a":1},"sort":{"s":1},"collation":{"locale":"en","numericOrdering":false}}');
$query$);
ROLLBACK;

DO $$
DECLARE
    test_case record;
    command_spec jsonb;
    cursor_page bson;
    cursor_continuation bson;
    get_more_spec bson;
    invalid_continuation jsonb;
    token jsonb;
    first_shard_hash jsonb;
    first_worker_table text;
    cursor_mode text;
    holds_portal bool;
    batch jsonb;
    batch_ids int[];
    ids int[];
    compared_ids int[];
    pages int;
    batch_size int;
    collection_name text;
BEGIN
    FOR test_case IN
        SELECT *, true AS primary_enabled FROM (VALUES
            ('flag_off_sorted', false, '{"filter":{"a":{"$eq":1}},"sort":{"b":1},"hint":"ab"}'::jsonb,
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('flag_off_unsorted', false, '{"filter":{"a":1}}',
                'streaming', ARRAY(SELECT generate_series(1,12)), false),
            ('implicit_equality_sorted', true, '{"filter":{"a":1},"sort":{"b":1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('explicit_equality_sorted', true, '{"filter":{"a":{"$eq":1}},"sort":{"b":1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('equality_reverse_sort', true, '{"filter":{"a":1},"sort":{"b":-1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(1,12)), true),
            ('another_shard_key', true, '{"filter":{"a":2},"sort":{"b":1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(24,13,-1)), true),
            ('conjunction_equality', true, '{"filter":{"$and":[{"a":{"$eq":1}},{"b":{"$gt":3}}]},"sort":{"b":1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(9,1,-1)), true),
            ('equality_unsorted', true, '{"filter":{"a":1}}',
                'remote_streaming', ARRAY(SELECT generate_series(1,12)), false),
            ('unindexed_sort', true, '{"filter":{"a":{"$eq":1}},"sort":{"c":1}}',
                'remote_file', ARRAY(SELECT generate_series(1,12)), true),
            ('streaming_flag_changes', true, '{"filter":{"a":1},"sort":{"b":1},"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('file_flag_changes', true, '{"filter":{"a":1},"sort":{"c":1}}',
                'remote_file', ARRAY(SELECT generate_series(1,12)), true),
            ('equality_limit', true, '{"filter":{"a":1},"limit":7,"hint":{"$natural":1}}',
                'remote_file', ARRAY(SELECT generate_series(1,7)), false),
            ('indexed_sort_limit', true, '{"filter":{"a":{"$eq":1}},"sort":{"b":1},"limit":7,"hint":"ab"}',
                'remote_file', ARRAY(SELECT generate_series(12,6,-1)), true),
            ('unindexed_sort_limit', true, '{"filter":{"a":1},"sort":{"c":1},"limit":7}',
                'remote_file', ARRAY(SELECT generate_series(1,7)), true),
            ('equality_skip', true, '{"filter":{"a":1},"skip":3,"hint":{"$natural":1}}',
                'remote_file', ARRAY(SELECT generate_series(4,12)), false),
            ('indexed_sort_skip', true, '{"filter":{"a":1},"sort":{"b":1},"skip":3,"hint":"ab"}',
                'remote_file', ARRAY(SELECT generate_series(9,1,-1)), true),
            ('unindexed_sort_skip', true, '{"filter":{"a":1},"sort":{"c":1},"skip":3}',
                'remote_file', ARRAY(SELECT generate_series(4,12)), true),
            ('equality_skip_limit', true, '{"filter":{"a":1},"skip":3,"limit":7,"hint":{"$natural":1}}',
                'remote_file', ARRAY(SELECT generate_series(4,10)), false),
            ('indexed_sort_skip_limit', true, '{"filter":{"a":1},"sort":{"b":1},"skip":3,"limit":7,"hint":"ab"}',
                'remote_file', ARRAY(SELECT generate_series(9,3,-1)), true),
            ('reverse_sort_skip_limit', true, '{"filter":{"a":1},"sort":{"b":-1},"skip":3,"limit":7,"hint":"ab"}',
                'remote_file', ARRAY(SELECT generate_series(4,10)), true),
            ('unindexed_sort_skip_limit', true, '{"filter":{"a":1},"sort":{"c":1},"skip":3,"limit":7}',
                'remote_file', ARRAY(SELECT generate_series(4,10)), true),
            ('matching_collation_skip_limit', true, '{"filter":{"a":1},"sort":{"s":1},"skip":3,"limit":7,"hint":"as_numeric","collation":{"locale":"en","numericOrdering":true}}',
                'remote_file', ARRAY(SELECT generate_series(9,3,-1)), true),
            ('incompatible_collation_skip_limit', true, '{"filter":{"a":1},"sort":{"s":1},"skip":3,"limit":7,"collation":{"locale":"en","numericOrdering":false}}',
                'remote_file', ARRAY[1,11,10,9,8,7,6], true),
            ('range_unsorted', true, '{"filter":{"a":{"$gte":1}}}',
                'streaming', ARRAY(SELECT generate_series(1,36)), false),
            ('range_sorted', true, '{"filter":{"a":{"$gte":1}},"sort":{"b":1,"_id":1}}',
                'persistent', ARRAY(SELECT i FROM generate_series(1,36) i ORDER BY mod(i-1,12) DESC,i), true),
            ('in_unsorted', true, '{"filter":{"a":{"$in":[1,2]}},"hint":{"$natural":1}}',
                'streaming', ARRAY(SELECT generate_series(1,24)), false),
            ('in_sorted', true, '{"filter":{"a":{"$in":[1,2]}},"sort":{"b":1,"_id":1}}',
                'persistent', ARRAY(SELECT i FROM generate_series(1,24) i ORDER BY mod(i-1,12) DESC,i), true),
            ('missing_shard_key_unsorted', true, '{}',
                'streaming', ARRAY(SELECT generate_series(1,36)), false),
            ('empty_filter_unsorted', true, '{"filter":{}}',
                'streaming', ARRAY(SELECT generate_series(1,36)), false),
            ('non_shard_equality_sorted', true, '{"filter":{"b":1},"sort":{"c":1,"_id":1}}',
                'persistent', ARRAY[12,24,36], true),
            ('matching_collation', true, '{"filter":{"a":1},"sort":{"s":1},"hint":"as_numeric","collation":{"locale":"en","numericOrdering":true}}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('incompatible_collation', true, '{"filter":{"a":1},"sort":{"s":1},"collation":{"locale":"en","numericOrdering":false}}',
                'remote_file', ARRAY[12,3,2,1,11,10,9,8,7,6,5,4], true),
            ('aggregate_flag_off', false, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}}],"hint":"ab"}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_match', true, '{"pipeline":[{"$match":{"a":1}}],"hint":{"$natural":1}}',
                'remote_streaming', ARRAY(SELECT generate_series(1,12)), false),
            ('aggregate_indexed_sort', true, '{"pipeline":[{"$match":{"a":{"$eq":1}}},{"$sort":{"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_reverse_sort', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":-1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(1,12)), true),
            ('aggregate_consecutive_matches', true, '{"pipeline":[{"$match":{"b":{"$gt":3}}},{"$match":{"a":1}},{"$sort":{"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(9,1,-1)), true),
            ('aggregate_empty_leading_match', true, '{"pipeline":[{"$match":{}},{"$match":{"a":1}},{"$sort":{"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_conjunction', true, '{"pipeline":[{"$match":{"$and":[{"a":1},{"b":{"$gt":3}}]}},{"$sort":{"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(9,1,-1)), true),
            ('aggregate_project_after_equality', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}},{"$project":{"_id":1,"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_project_rewrites_shard_key', true, '{"pipeline":[{"$match":{"a":1}},{"$project":{"a":{"$literal":2},"c":1}},{"$match":{"a":2}},{"$sort":{"c":1}}]}',
                'remote_file', ARRAY(SELECT generate_series(1,12)), true),
            ('aggregate_unindexed_sort', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"c":1}}]}',
                'remote_file', ARRAY(SELECT generate_series(1,12)), true),
            ('aggregate_skip', true, '{"pipeline":[{"$match":{"a":1}},{"$skip":3}],"hint":{"$natural":1}}',
                'remote_file', ARRAY(SELECT generate_series(4,12)), false),
            ('aggregate_limit', true, '{"pipeline":[{"$match":{"a":1}},{"$limit":7}],"hint":{"$natural":1}}',
                'remote_file', ARRAY(SELECT generate_series(1,7)), false),
            ('aggregate_indexed_skip_limit', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}},{"$skip":3},{"$limit":7}],"hint":"ab"}',
                'remote_file', ARRAY(SELECT generate_series(9,3,-1)), true),
            ('aggregate_unindexed_skip_limit', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"c":1}},{"$skip":3},{"$limit":7}]}',
                'remote_file', ARRAY(SELECT generate_series(4,10)), true),
            ('aggregate_matching_collation', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"s":1}}],"hint":"as_numeric","collation":{"locale":"en","numericOrdering":true}}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_incompatible_collation', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"s":1}}],"collation":{"locale":"en","numericOrdering":false}}',
                'remote_file', ARRAY[12,3,2,1,11,10,9,8,7,6,5,4], true),
            ('aggregate_streaming_flag_changes', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}}],"hint":"ab"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_file_flag_changes', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"c":1}}]}',
                'remote_file', ARRAY(SELECT generate_series(1,12)), true),
            ('aggregate_empty_pipeline', true, '{"pipeline":[],"hint":{"$natural":1}}',
                'streaming', ARRAY(SELECT generate_series(1,36)), false),
            ('aggregate_range', true, '{"pipeline":[{"$match":{"a":{"$gte":1}}},{"$sort":{"_id":1}}]}',
                'persistent', ARRAY(SELECT generate_series(1,36)), true),
            ('aggregate_in', true, '{"pipeline":[{"$match":{"a":{"$in":[1,2]}}},{"$sort":{"_id":1}}]}',
                'persistent', ARRAY(SELECT generate_series(1,24)), true),
            ('aggregate_first_stage_not_match', true, '{"pipeline":[{"$sort":{"b":1}},{"$match":{"a":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_equality_after_project', true, '{"pipeline":[{"$match":{}},{"$project":{"a":"$b"}},{"$match":{"a":1}},{"$sort":{"_id":1}}]}',
                'persistent', ARRAY[12,24,36], true),
            ('aggregate_equality_after_skip', true, '{"pipeline":[{"$match":{}},{"$skip":0},{"$match":{"a":1}},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_equality_after_limit', true, '{"pipeline":[{"$match":{}},{"$limit":36},{"$match":{"a":1}},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_equality_after_sort', true, '{"pipeline":[{"$match":{}},{"$sort":{"b":1}},{"$match":{"a":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_lookup', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}},{"$lookup":{"from":"refs","localField":"a","foreignField":"a","as":"related"}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_union', true, '{"pipeline":[{"$match":{"a":1}},{"$unionWith":{"coll":"refs","pipeline":[{"$match":{"a":2}}]}},{"$sort":{"_id":1}}]}',
                'persistent', ARRAY(SELECT generate_series(1,12)) || ARRAY[102], true),
            ('aggregate_graph_lookup', true, '{"pipeline":[{"$match":{"a":1}},{"$graphLookup":{"from":"refs","startWith":"$a","connectFromField":"a","connectToField":"a","as":"related","maxDepth":0}},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_nested_lookup', true, '{"pipeline":[{"$match":{"a":1}},{"$facet":{"rows":[{"$lookup":{"from":"refs","localField":"a","foreignField":"a","as":"related"}}]}},{"$unwind":"$rows"},{"$replaceWith":"$rows"},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_compound_split_matches', true, '{"aggregate":"compound_docs","pipeline":[{"$match":{"a":1}},{"$match":{"z":2}},{"$sort":{"b":1}}],"hint":"azb"}',
                'remote_streaming', ARRAY(SELECT generate_series(12,7,-1)), true),
            ('aggregate_compound_incomplete', true, '{"aggregate":"compound_docs","pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true),
            ('aggregate_compound_equality_after_project', true, '{"aggregate":"compound_docs","pipeline":[{"$match":{"a":1}},{"$project":{"_id":1,"a":1,"z":1,"b":1}},{"$match":{"z":2}},{"$sort":{"b":1}}]}',
                'persistent', ARRAY(SELECT generate_series(12,7,-1)), true)
        ) cases(label, enabled, spec, expected_mode, expected_ids, ordered)
        UNION ALL
        SELECT * FROM (VALUES
            ('primary_off_find_sorted', true, '{"filter":{"a":1},"sort":{"b":1},"hint":"ab"}'::jsonb,
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true, false),
            ('primary_off_find_unsorted', true, '{"filter":{"a":1}}',
                'streaming', ARRAY(SELECT generate_series(1,12)), false, false),
            ('primary_off_aggregate_sorted', true, '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}}],"hint":"ab"}',
                'persistent', ARRAY(SELECT generate_series(12,1,-1)), true, false),
            ('primary_off_aggregate_unsorted', true, '{"pipeline":[{"$match":{"a":1}}],"hint":{"$natural":1}}',
                'streaming', ARRAY(SELECT generate_series(1,12)), false, false)
        ) primary_cases(label, enabled, spec, expected_mode, expected_ids, ordered, primary_enabled)
    LOOP
        PERFORM set_config('documentdb.enableDynamicCursors',
            test_case.primary_enabled::text, true);
        PERFORM set_config('documentdb.enable_dynamic_cursors_on_shard_key_equals',
            test_case.enabled::text, true);
        command_spec := CASE WHEN test_case.spec ? 'pipeline'
            THEN '{"aggregate":"docs","cursor":{"batchSize":2}}'::jsonb
            ELSE '{"find":"docs","batchSize":2}'::jsonb END || test_case.spec;
        collection_name := COALESCE(command_spec ->> 'aggregate', command_spec ->> 'find');
        get_more_spec := jsonb_build_object('getMore', jsonb_build_object('$numberLong', '741'),
            'collection', collection_name, 'batchSize', 3)::text::bson;
        ids := '{}';
        pages := 0;
        batch_size := 2;
        first_shard_hash := NULL;
        first_worker_table := NULL;

        IF command_spec ? 'aggregate' THEN
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection
            INTO cursor_page, cursor_continuation, holds_portal
            FROM aggregate_cursor_first_page('shard_eq_cursor_db', command_spec::text::bson, 741) fp;
        ELSE
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection
            INTO cursor_page, cursor_continuation, holds_portal
            FROM find_cursor_first_page('shard_eq_cursor_db', command_spec::text::bson, 741) fp;
        END IF;
        IF cursor_continuation IS NULL THEN
            RAISE EXCEPTION '%: expected multiple pages', test_case.label;
        END IF;

        -- Existing cursors must retain their mode when the dispatch GUC changes.
        IF test_case.label IN ('streaming_flag_changes', 'file_flag_changes',
            'aggregate_streaming_flag_changes', 'aggregate_file_flag_changes') THEN
            PERFORM set_config('documentdb.enable_dynamic_cursors_on_shard_key_equals', 'off', true);
        END IF;

        IF test_case.label IN ('implicit_equality_sorted', 'unindexed_sort',
            'aggregate_indexed_sort', 'aggregate_unindexed_sort') THEN
            token := cursor_continuation::text::jsonb;
            FOREACH invalid_continuation IN ARRAY ARRAY[
                jsonb_set(token, '{sh}', jsonb_build_object('$numberLong',
                    ((token #>> '{sh,$numberLong}')::bigint # 1)::text)),
                CASE WHEN command_spec ? 'aggregate' THEN
                    jsonb_set(token, '{qr,pipeline}', (token #> '{qr,pipeline}') ||
                        '[{"$lookup":{"from":"refs","localField":"a","foreignField":"a","as":"related"}}]'::jsonb)
                ELSE
                    jsonb_set(token, '{qr,filter}', '{"a":{"$gte":1}}'::jsonb)
                END]
            LOOP
                BEGIN
                    PERFORM cursor_get_more('shard_eq_cursor_db', get_more_spec,
                        invalid_continuation::text::bson);
                    RAISE EXCEPTION '%: accepted changed shard routing', test_case.label;
                EXCEPTION WHEN SQLSTATE 'M00FE' THEN
                    NULL;
                END;
            END LOOP;
            RAISE NOTICE '%: rejected changed shard hash and ineligible continuation',
                test_case.label;
        END IF;

        LOOP
            pages := pages + 1;
            IF pages > 40 THEN
                RAISE EXCEPTION '%: cursor did not terminate', test_case.label;
            END IF;
            batch := COALESCE(cursor_page::text::jsonb #> '{cursor,firstBatch}',
                cursor_page::text::jsonb #> '{cursor,nextBatch}');
            IF batch IS NULL OR jsonb_array_length(batch) > batch_size THEN
                RAISE EXCEPTION '%: missing or oversized batch', test_case.label;
            END IF;
            SELECT array_agg((doc -> '_id' ->> '$numberInt')::int ORDER BY position)
            INTO batch_ids
            FROM jsonb_array_elements(batch) WITH ORDINALITY AS docs(doc, position);
            ids := ids || COALESCE(batch_ids, '{}');
            EXIT WHEN cursor_continuation IS NULL;

            token := cursor_continuation::text::jsonb;
            cursor_mode := CASE
                WHEN token ? 'qr' AND token #> '{wc,dc,type}' IS NOT NULL THEN 'remote_streaming'
                WHEN token ? 'qr' AND token #> '{wc,qf}' IS NOT NULL THEN 'remote_file'
                WHEN token ? 'qc' THEN 'streaming'
                WHEN token ? 'qn' THEN 'persistent'
                ELSE 'unknown'
            END;
            IF cursor_mode <> test_case.expected_mode THEN
                RAISE EXCEPTION '%: expected %, got %: %',
                    test_case.label, test_case.expected_mode, cursor_mode, token;
            END IF;
            IF cursor_mode IN ('remote_streaming', 'remote_file') THEN
                IF holds_portal OR token #> '{sh,$numberLong}' IS NULL THEN
                    RAISE EXCEPTION '%: expected portable shard routing without a coordinator portal',
                        test_case.label;
                END IF;
                IF pages = 1 THEN
                    first_shard_hash := token -> 'sh';
                    first_worker_table := token #>> '{wc,dc,tbl}';
                ELSIF token -> 'sh' IS DISTINCT FROM first_shard_hash THEN
                    RAISE EXCEPTION '%: GetMore changed shard routing', test_case.label;
                END IF;
                IF cursor_mode = 'remote_streaming' AND test_case.ordered THEN
                    IF first_worker_table IS NULL OR
                       token #>> '{wc,dc,type,$numberInt}' IS DISTINCT FROM '3' OR
                       token #>> '{wc,dc,tbl}' IS DISTINCT FROM first_worker_table THEN
                        RAISE EXCEPTION '%: expected an ordered secondary-index scan on the same worker shard',
                            test_case.label;
                    END IF;
                END IF;
            ELSIF token ? 'sh' OR token ? 'qr' THEN
                RAISE EXCEPTION '%: fallback unexpectedly dispatched a remote dynamic cursor', test_case.label;
            END IF;

            batch_size := 3;
            SELECT gm.cursorPage, gm.continuation INTO cursor_page, cursor_continuation
            FROM cursor_get_more('shard_eq_cursor_db', get_more_spec,
                cursor_continuation) gm;
        END LOOP;

        IF test_case.ordered THEN
            compared_ids := ids;
        ELSE
            SELECT array_agg(id ORDER BY id) INTO compared_ids FROM unnest(ids) id;
        END IF;
        IF compared_ids IS DISTINCT FROM test_case.expected_ids OR pages < 2 OR
           (SELECT count(DISTINCT id) FROM unnest(ids) id) <> cardinality(ids) OR
           cursor_page::text::jsonb #>> '{cursor,id,$numberLong}' IS DISTINCT FROM '0' THEN
            RAISE EXCEPTION '%: wrong results, ordering, or exhaustion: %', test_case.label, ids;
        END IF;
        RAISE NOTICE '%: %, % ordered=%, unique documents, exhausted',
            test_case.label, test_case.expected_mode, cardinality(ids), test_case.ordered;
    END LOOP;
END;
$$;
DO $$
DECLARE
    test_case record;
    command_spec jsonb;
    expected_batch jsonb;
    page bson;
    continuation bson;
    holds_portal bool;
    cursor_id bigint;
BEGIN
    PERFORM set_config('documentdb.enable_dynamic_cursors_on_shard_key_equals', 'on', true);
    FOR test_case IN
        SELECT * FROM (VALUES
            ('find_single_batch_streaming',
                '{"filter":{"a":1},"sort":{"b":1},"hint":"ab","projection":{"_id":1},"singleBatch":true}'::jsonb,
                '[{"_id":12},{"_id":11}]'::jsonb),
            ('find_single_batch_file',
                '{"filter":{"a":1},"sort":{"c":1},"projection":{"_id":1},"singleBatch":true}',
                '[{"_id":1},{"_id":2}]'),
            ('find_empty',
                '{"filter":{"a":99},"sort":{"b":1},"hint":"ab"}', '[]'),
            ('aggregate_single_batch_streaming',
                '{"pipeline":[{"$match":{"a":1}},{"$sort":{"b":1}},{"$project":{"_id":1}}],"hint":"ab","cursor":{"batchSize":2,"singleBatch":true}}',
                '[{"_id":12},{"_id":11}]'),
            ('aggregate_single_batch_file',
                '{"pipeline":[{"$match":{"a":1}},{"$sort":{"c":1}},{"$project":{"_id":1}}],"cursor":{"batchSize":2,"singleBatch":true}}',
                '[{"_id":1},{"_id":2}]'),
            ('aggregate_empty_shard',
                '{"pipeline":[{"$match":{"a":99}},{"$sort":{"b":1}}]}', '[]'),
            ('aggregate_contradictory_matches',
                '{"pipeline":[{"$match":{"a":1}},{"$match":{"a":2}},{"$sort":{"b":1}}]}', '[]')
        ) cases(label, spec, expected_batch)
    LOOP
        command_spec := CASE WHEN test_case.spec ? 'pipeline'
            THEN '{"aggregate":"docs","cursor":{"batchSize":2}}'::jsonb
            ELSE '{"find":"docs","batchSize":2}'::jsonb END || test_case.spec;
        expected_batch := (jsonb_build_object('batch', test_case.expected_batch)::text::bson)::text::jsonb -> 'batch';
        IF command_spec ? 'aggregate' THEN
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection, fp.cursorId
            INTO page, continuation, holds_portal, cursor_id
            FROM aggregate_cursor_first_page('shard_eq_cursor_db', command_spec::text::bson, 742) fp;
        ELSE
            SELECT fp.cursorPage, fp.continuation, fp.persistConnection, fp.cursorId
            INTO page, continuation, holds_portal, cursor_id
            FROM find_cursor_first_page('shard_eq_cursor_db', command_spec::text::bson, 742) fp;
        END IF;
        IF continuation IS NOT NULL OR holds_portal IS DISTINCT FROM false OR
           cursor_id IS DISTINCT FROM 0 OR
           page::text::jsonb #>> '{cursor,id,$numberLong}' IS DISTINCT FROM '0' OR
           page::text::jsonb #> '{cursor,firstBatch}' IS DISTINCT FROM expected_batch THEN
            RAISE EXCEPTION '%: wrong first batch or cursor not closed: %',
                test_case.label, page;
        END IF;
        RAISE NOTICE '%: exact first batch, no continuation, cursor ID zero, no pinned connection',
            test_case.label;
    END LOOP;
END;
$$;
-- Compare rewrite-enabled EXPLAIN with the dynamic scans used by first-page dispatch.
-- Omit runtime scan hints from EXPLAIN to avoid nested catalog lookups on workers.
SELECT '{"find":"docs","filter":{"a":1},"projection":{"_id":1,"b":1},"hint":{"$natural":1},"batchSize":5}' AS explain_find,
       '{"find":"docs","filter":{"a":1},"sort":{"b":1},"projection":{"_id":1,"b":1},"hint":"ab","batchSize":5}' AS explain_ordered_find,
       '{"find":"docs","filter":{"a":1},"sort":{"b":1},"projection":{"_id":0,"a":1,"b":1},"hint":"ab","batchSize":5}' AS explain_index_only_find
\gset

-- Worker scan types 2, 3, and 7 identify the corresponding dynamic cursor scans.
PREPARE drain_explain_find(bson) AS
WITH RECURSIVE pages AS (
    SELECT fp.cursorPage, fp.continuation, 1 AS page
    FROM find_cursor_first_page('shard_eq_cursor_db', $1, 743) fp
    UNION ALL
    SELECT gm.cursorPage, gm.continuation, pages.page + 1
    FROM pages,
         cursor_get_more('shard_eq_cursor_db',
             '{"getMore":{"$numberLong":"743"},"collection":"docs","batchSize":5}',
             pages.continuation) gm
    WHERE pages.continuation IS NOT NULL AND pages.page < 10
)
SELECT page,
       bson_dollar_project(cursorPage, '{"cursor.firstBatch":1,"cursor.nextBatch":1}') AS batch,
       continuation::text::jsonb #>> '{wc,dc,type,$numberInt}' AS worker_scan_type,
       continuation IS NOT NULL AS has_more
FROM pages ORDER BY page;

-- Dynamic primary-key scan.
-- A primary-key bound selects its path without changing this fixture's matches.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL documentdb.enableCursorsOnAggregationQueryRewrite TO on;
SET LOCAL documentdb.enable_dynamic_cursors_on_shard_key_equals TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(format($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db', %L);
$query$, jsonb_set(:'explain_find'::jsonb - 'hint',
    '{filter,_id}', '{"$gte":1}'::jsonb)::text));
ROLLBACK;

-- Dynamic ordered secondary-index scan.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL enable_seqscan TO off;
SET LOCAL documentdb.enableCursorsOnAggregationQueryRewrite TO on;
SET LOCAL documentdb.enable_dynamic_cursors_on_shard_key_equals TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(format($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db', %L);
$query$, (:'explain_ordered_find'::jsonb - 'hint')::text));
ROLLBACK;

-- Dynamic ordered index-only scan with a covered projection.
BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL enable_seqscan TO off;
SET LOCAL documentdb.enableCursorsOnAggregationQueryRewrite TO on;
SET LOCAL documentdb.enable_dynamic_cursors_on_shard_key_equals TO on;
SET LOCAL documentdb.enableIndexOnlyScanForFindProject TO on;
SELECT documentdb_distributed_test_helpers.run_explain_and_trim(format($query$
EXPLAIN (VERBOSE ON, COSTS OFF) SELECT document
FROM bson_aggregation_find('shard_eq_cursor_db', %L);
$query$, (:'explain_index_only_find'::jsonb - 'hint')::text));
ROLLBACK;

BEGIN;
SET LOCAL citus.propagate_set_commands TO 'local';
SET LOCAL documentdb.enable_dynamic_cursors_on_shard_key_equals TO on;
SET LOCAL documentdb.enableIndexOnlyScanForFindProject TO on;
EXECUTE drain_explain_find(:'explain_find');
EXECUTE drain_explain_find(:'explain_ordered_find');
EXECUTE drain_explain_find(:'explain_index_only_find');
ROLLBACK;
DEALLOCATE drain_explain_find;

SELECT drop_collection('shard_eq_cursor_db', 'docs');
SELECT drop_collection('shard_eq_cursor_db', 'refs');
SELECT drop_collection('shard_eq_cursor_db', 'compound_docs');
RESET documentdb.enableDynamicCursors;
RESET documentdb.defaultUseCompositeOpClass;
RESET documentdb.alternate_index_handler_name;
RESET documentdb_core.enableCollation;
RESET documentdb.enableCollationWithNonUniqueOrderedIndexes;
RESET documentdb.useFileBasedPersistedCursors;
RESET documentdb.use_file_based_persisted_dynamic_cursors;
RESET documentdb.enable_dynamic_cursor_with_skiplimit;
RESET documentdb.enablePerCollectionPlannerStatistics;
RESET documentdb.enableCompositeIndexPlanner;
RESET documentdb.enablePlannerStatisticsNewCollections;
RESET citus.max_adaptive_executor_pool_size;
RESET enable_seqscan;
