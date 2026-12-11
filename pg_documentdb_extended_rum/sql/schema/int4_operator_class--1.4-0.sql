-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

CREATE OPERATOR CLASS __API_OPCLASS_SCHEMA__.int4_ops
DEFAULT FOR TYPE int4 USING documentdb_extended_rum AS
    OPERATOR 1 pg_catalog.< (int4, int4),
    OPERATOR 2 pg_catalog.<= (int4, int4),
    OPERATOR 3 pg_catalog.= (int4, int4),
    OPERATOR 4 pg_catalog.>= (int4, int4),
    OPERATOR 5 pg_catalog.> (int4, int4),
    FUNCTION 1 pg_catalog.btint4cmp(int4, int4),
    FUNCTION 2 __API_OPCLASS_SCHEMA__.int4_extract_value(int4, internal),
    FUNCTION 3 __API_OPCLASS_SCHEMA__.int4_extract_query(int4, internal, int2, internal, internal),
    FUNCTION 4 __API_OPCLASS_SCHEMA__.int4_consistent(internal, int2, internal, int4, internal, internal),
    FUNCTION 5 __API_OPCLASS_SCHEMA__.int4_compare_partial(int4, int4, int2, internal);
