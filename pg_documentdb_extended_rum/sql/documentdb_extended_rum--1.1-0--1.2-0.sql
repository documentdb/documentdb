-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.


ALTER OPERATOR FAMILY documentdb_extended_rum_catalog.bson_extended_rum_unique_shard_path_ops USING documentdb_extended_rum
    ADD FUNCTION 6 (__CORE_SCHEMA__.bson) __API_SCHEMA_INTERNAL_V2__.gin_bson_unique_shard_rum_config(internal);