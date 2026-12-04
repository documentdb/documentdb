-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Reuse the regular distributed cases with every shard on a remote worker.
SELECT shouldhaveshards AS coordinator_had_shards
FROM pg_dist_node WHERE groupid = 0 \gset
SELECT citus_set_node_property(nodename, nodeport, 'shouldhaveshards', false)
FROM pg_dist_node WHERE groupid = 0;

\i sql/dynamic_cursor_shard_key_equality_tests.sql

SELECT citus_set_node_property(nodename, nodeport, 'shouldhaveshards', :'coordinator_had_shards'::boolean)
FROM pg_dist_node WHERE groupid = 0;
