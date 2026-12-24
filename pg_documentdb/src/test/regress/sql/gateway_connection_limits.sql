-- Copyright (c) DocumentDB. All rights reserved.
-- SPDX-License-Identifier: MIT
SET documentdb.next_collection_id TO 9821000;
SET documentdb.next_collection_index_id TO 9821000;

-- The gateway reads these through pg_settings; the defaults must match the gateway's.
SELECT name, boot_val, min_val, context
FROM pg_settings
WHERE name LIKE 'documentdb.gateway\_max\_client\_connection%'
ORDER BY name COLLATE "C";

-- They are server-wide, so a session cannot override them.
SET documentdb.gateway_max_client_connections TO 1;
SET documentdb.gateway_max_client_connection_per_second TO 1;
