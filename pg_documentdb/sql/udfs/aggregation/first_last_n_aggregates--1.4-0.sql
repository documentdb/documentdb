/* Copyright (c) Microsoft Corporation. All rights reserved.
 * Licensed under the MIT License. SPDX-License-Identifier: MIT
 */
CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_transition(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate /* state */, __CORE_SCHEMA__.bson /* document */, bigint /* n */, __CORE_SCHEMA__.bson /* expressionSpec */, __CORE_SCHEMA__.bson /* variableSpec */, text /* collation */)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c STABLE PARALLEL RESTRICTED
AS 'MODULE_PATHNAME', 'bson_firstn_with_expr_transition';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_transition(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate /* state */, __CORE_SCHEMA__.bson /* document */, bigint /* n */, __CORE_SCHEMA__.bson /* expressionSpec */, __CORE_SCHEMA__.bson /* variableSpec */, text /* collation */)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c STABLE PARALLEL RESTRICTED
AS 'MODULE_PATHNAME', 'bson_lastn_with_expr_transition';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_combine(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate, __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c STABLE PARALLEL RESTRICTED
AS 'MODULE_PATHNAME', 'bson_firstn_with_expr_combine';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_combine(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate, __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c STABLE PARALLEL RESTRICTED
AS 'MODULE_PATHNAME', 'bson_lastn_with_expr_combine';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate)
RETURNS __CORE_SCHEMA__.bson
LANGUAGE c STABLE PARALLEL RESTRICTED
AS 'MODULE_PATHNAME', 'bson_firstn_lastn_with_expr_final';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_transition_internal(internal /* state */, __CORE_SCHEMA__.bson /* document */, bigint /* n */, __CORE_SCHEMA__.bson /* expressionSpec */, __CORE_SCHEMA__.bson /* variableSpec */, text /* collation */)
RETURNS internal
LANGUAGE c STABLE PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_firstn_with_expr_transition';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_transition_internal(internal /* state */, __CORE_SCHEMA__.bson /* document */, bigint /* n */, __CORE_SCHEMA__.bson /* expressionSpec */, __CORE_SCHEMA__.bson /* variableSpec */, text /* collation */)
RETURNS internal
LANGUAGE c STABLE PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_lastn_with_expr_transition';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_combine_internal(internal, internal)
RETURNS internal
LANGUAGE c STABLE PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_firstn_with_expr_combine';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_combine_internal(internal, internal)
RETURNS internal
LANGUAGE c STABLE PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_lastn_with_expr_combine';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final_internal(internal)
RETURNS __CORE_SCHEMA__.bson
LANGUAGE c STABLE PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_firstn_lastn_with_expr_final';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_serialize(internal)
RETURNS bytea
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_firstn_lastn_serialize';

CREATE OR REPLACE FUNCTION __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_deserialize(bytea, internal)
RETURNS internal
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bson_firstn_lastn_deserialize';

/* WITHEXPR supports type-I/O-based distributed partial aggregation, whose
 * transport does not accept internal states. It is PARALLEL RESTRICTED because
 * PostgreSQL parallel aggregation would copy the named state's embedded pointers.
 * WITHEXPRINTERNAL uses aggregate serialize/deserialize hooks for PARALLEL SAFE
 * execution. Both variants share the same C implementation.
 */
/* No MSFUNC/MINVFUNC/MFINALFUNC: removing frame rows can require documents
 * discarded beyond the retained N, so general inversion needs extra storage.
 * Unsorted combine preserves each partial state's order, not a global sort.
 */
CREATE OR REPLACE AGGREGATE __API_SCHEMA_INTERNAL_V2__.BSONFIRSTNWITHEXPR(document __CORE_SCHEMA__.bson, n bigint, expressionSpec __CORE_SCHEMA__.bson, variableSpec __CORE_SCHEMA__.bson, collationString text)
(
    SFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_transition,
    STYPE = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate,
    COMBINEFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_combine,
    FINALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final,
    PARALLEL = RESTRICTED
);

CREATE OR REPLACE AGGREGATE __API_SCHEMA_INTERNAL_V2__.BSONLASTNWITHEXPR(document __CORE_SCHEMA__.bson, n bigint, expressionSpec __CORE_SCHEMA__.bson, variableSpec __CORE_SCHEMA__.bson, collationString text)
(
    SFUNC = __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_transition,
    STYPE = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate,
    COMBINEFUNC = __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_combine,
    FINALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final,
    PARALLEL = RESTRICTED
);

CREATE OR REPLACE AGGREGATE __API_SCHEMA_INTERNAL_V2__.BSONFIRSTNWITHEXPRINTERNAL(document __CORE_SCHEMA__.bson, n bigint, expressionSpec __CORE_SCHEMA__.bson, variableSpec __CORE_SCHEMA__.bson, collationString text)
(
    SFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_transition_internal,
    STYPE = internal,
    /* Preserve legacy bytea costing: 32 bytes plus two pointers (48 on 64-bit).
     * The 8 KiB internal default for STYPE can favor sorting over HashAggregate: grouping
     * 100k documents into 100 groups with N=10 switched to Sort + GroupAggregate
     * and roughly doubled firstN runtime. This is a planner hint, not state size.
     * PostgreSQL's get_agg_clause_costs() uses ALLOCSET_DEFAULT_INITSIZE:
     * https://github.com/postgres/postgres/blob/REL_17_6/src/backend/optimizer/prep/prepagg.c#L651-L664
     */
    SSPACE = 48,
    COMBINEFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_with_expr_combine_internal,
    SERIALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_serialize,
    DESERIALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_deserialize,
    FINALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final_internal,
    PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE __API_SCHEMA_INTERNAL_V2__.BSONLASTNWITHEXPRINTERNAL(document __CORE_SCHEMA__.bson, n bigint, expressionSpec __CORE_SCHEMA__.bson, variableSpec __CORE_SCHEMA__.bson, collationString text)
(
    SFUNC = __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_transition_internal,
    STYPE = internal,
    /* Preserve legacy bytea costing: 32 bytes plus two pointers (48 on 64-bit).
     * The 8 KiB internal default for STYPE can favor sorting over HashAggregate: grouping
     * 100k documents into 100 groups with N=10 switched to Sort + GroupAggregate
     * and roughly doubled firstN runtime. This is a planner hint, not state size.
     * PostgreSQL's get_agg_clause_costs() uses ALLOCSET_DEFAULT_INITSIZE:
     * https://github.com/postgres/postgres/blob/REL_17_6/src/backend/optimizer/prep/prepagg.c#L651-L664
     */
    SSPACE = 48,
    COMBINEFUNC = __API_SCHEMA_INTERNAL_V2__.bson_lastn_with_expr_combine_internal,
    SERIALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_serialize,
    DESERIALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_deserialize,
    FINALFUNC = __API_SCHEMA_INTERNAL_V2__.bson_firstn_lastn_with_expr_final_internal,
    PARALLEL = SAFE
);