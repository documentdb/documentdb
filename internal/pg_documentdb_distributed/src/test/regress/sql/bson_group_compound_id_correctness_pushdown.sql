-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

-- Compound document group-key correctness.
SET search_path TO documentdb_core,documentdb_api,documentdb_api_catalog,documentdb_api_internal;
SET citus.next_shard_id TO 862000;
SET documentdb.next_collection_id TO 8620;
SET documentdb.next_collection_index_id TO 8620;

\i sql/bson_group_compound_id_correctness_core.sql
