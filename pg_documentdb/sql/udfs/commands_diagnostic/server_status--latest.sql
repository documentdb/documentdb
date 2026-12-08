-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

CREATE OR REPLACE FUNCTION __API_SCHEMA_V2__.server_status(
    p_spec __CORE_SCHEMA__.bson,
    p_additional_info __CORE_SCHEMA__.bson)
RETURNS __CORE_SCHEMA__.bson
LANGUAGE C
VOLATILE PARALLEL SAFE
AS 'MODULE_PATHNAME', $function$command_server_status$function$;
