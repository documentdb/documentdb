-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET citus.next_shard_id TO 95400000;
SET documentdb.next_collection_id TO 95400;
SET documentdb.next_collection_index_id TO 95400;

\i sql/bson_collation_operators_tests_dist_core.sql
