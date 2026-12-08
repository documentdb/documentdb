-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

/* API that renames a collection given a database and a collection to the specified target name. */
DROP FUNCTION IF EXISTS __API_SCHEMA_V2__.rename_collection(text, text, text, bool);
CREATE OR REPLACE FUNCTION __API_SCHEMA_V2__.rename_collection(
    p_database_name text,
    p_collection_name text,
    p_target_name text,
    p_drop_target bool default false)
RETURNS void
LANGUAGE c
VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $function$command_rename_collection$function$;
COMMENT ON FUNCTION __API_SCHEMA_V2__.rename_collection(text, text, text, bool)
    IS 'rename a collection';

/* with BSON */
CREATE OR REPLACE FUNCTION __API_SCHEMA_V2__.rename_collection(
    p_commandspec __CORE_SCHEMA_V2__.bson)
RETURNS __CORE_SCHEMA_V2__.bson
LANGUAGE c
VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $function$command_rename_collection_by_bson_spec$function$;
COMMENT ON FUNCTION __API_SCHEMA_V2__.rename_collection(__CORE_SCHEMA_V2__.bson)
    IS 'rename a collection';

#ifdef __RBAC_SCHEMA_ENABLED__
/* API that renames a collection given a database and a collection to the specified target name. */
DROP FUNCTION IF EXISTS documentdb_api_v2.rename_collection(text, text, text, bool);
CREATE OR REPLACE FUNCTION documentdb_api_v2.rename_collection(
    p_database_name text,
    p_collection_name text,
    p_target_name text,
    p_drop_target bool default false)
RETURNS void
LANGUAGE c
VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $function$command_rename_collection$function$;
COMMENT ON FUNCTION documentdb_api_v2.rename_collection(text, text, text, bool)
    IS 'rename a collection';

CREATE OR REPLACE FUNCTION documentdb_api_v2.rename_collection(
    p_commandspec __CORE_SCHEMA_V2__.bson)
RETURNS __CORE_SCHEMA_V2__.bson
LANGUAGE c
VOLATILE PARALLEL UNSAFE
AS 'MODULE_PATHNAME', $function$command_rename_collection_by_bson_spec$function$;
COMMENT ON FUNCTION documentdb_api_v2.rename_collection(__CORE_SCHEMA_V2__.bson)
    IS 'rename a collection';
#endif