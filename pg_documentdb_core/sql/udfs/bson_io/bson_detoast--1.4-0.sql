-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

CREATE OR REPLACE FUNCTION __CORE_SCHEMA__.bson_detoast(__CORE_SCHEMA__.bson)
 RETURNS __CORE_SCHEMA__.bson
 LANGUAGE c
 IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', $function$BsonDetoast$function$;
