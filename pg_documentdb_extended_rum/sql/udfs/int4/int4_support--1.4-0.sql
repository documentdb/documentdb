-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

CREATE FUNCTION __API_OPCLASS_SCHEMA__.int4_extract_value(int4, internal)
RETURNS internal AS 'MODULE_PATHNAME', 'documentdb_extended_rum_int4_extract_value'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION __API_OPCLASS_SCHEMA__.int4_extract_query(int4, internal, int2, internal, internal)
RETURNS internal AS 'MODULE_PATHNAME', 'documentdb_extended_rum_int4_extract_query'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION __API_OPCLASS_SCHEMA__.int4_consistent(internal, int2, internal, int4, internal, internal)
RETURNS boolean AS 'MODULE_PATHNAME', 'documentdb_extended_rum_int4_consistent'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION __API_OPCLASS_SCHEMA__.int4_compare_partial(int4, int4, int2, internal)
RETURNS int4 AS 'MODULE_PATHNAME', 'documentdb_extended_rum_int4_compare_partial'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
