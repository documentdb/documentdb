/* Copyright (c) Microsoft Corporation. All rights reserved.
 * Licensed under the MIT License. SPDX-License-Identifier: MIT
 */
CREATE TYPE __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate;

CREATE FUNCTION __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_in(cstring)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bsonfirstlastnstate_in';

CREATE FUNCTION __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_out(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate)
RETURNS cstring
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bsonfirstlastnstate_out';

CREATE FUNCTION __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_send(__API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate)
RETURNS bytea
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bsonfirstlastnstate_send';

CREATE FUNCTION __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_recv(internal)
RETURNS __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate
LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
AS 'MODULE_PATHNAME', 'bsonfirstlastnstate_recv';

CREATE TYPE __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate (
    input = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_in,
    output = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_out,
    send = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_send,
    receive = __API_SCHEMA_INTERNAL_V2__.bsonfirstlastnstate_recv,
    alignment = double,
    storage = plain
);