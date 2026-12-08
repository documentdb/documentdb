-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

/*
 * __API_SCHEMA_V2__.create_collection_view processes a wire protocol create command.
 */
CREATE OR REPLACE FUNCTION __API_SCHEMA_V2__.create_collection_view(dbname text, createSpec __CORE_SCHEMA_V2__.bson)
 RETURNS __CORE_SCHEMA_V2__.bson
 LANGUAGE c
 VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $$command_create_collection_view$$;

#ifdef __RBAC_SCHEMA_ENABLED__
/*
 * documentdb_api_v2.create_collection_view processes a wire protocol create command.
 */
CREATE OR REPLACE FUNCTION documentdb_api_v2.create_collection_view(dbname text, createSpec __CORE_SCHEMA_V2__.bson)
 RETURNS __CORE_SCHEMA_V2__.bson
 LANGUAGE c
 VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $$command_create_collection_view$$;
#endif