-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.shard_key_qual_support(internal)
 RETURNS internal
 LANGUAGE C
 IMMUTABLE PARALLEL SAFE STRICT
AS 'MODULE_PATHNAME', $function$shard_key_qual_support$function$;

-- Planner metadata, not a filter: document and the source shard-value column
-- let support match BSON and native index paths to the same restriction.
CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.shard_key_qual(document __CORE_SCHEMA__.bson, shard_key __CORE_SCHEMA__.bson, shard_key_value int8)
 RETURNS boolean
 LANGUAGE C
 IMMUTABLE PARALLEL SAFE
 SUPPORT __API_SCHEMA_INTERNAL_V2__.shard_key_qual_support
AS 'MODULE_PATHNAME', $function$shard_key_qual$function$;
