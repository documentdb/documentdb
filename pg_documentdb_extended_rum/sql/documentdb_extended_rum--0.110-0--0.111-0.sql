-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

ALTER OPERATOR FAMILY documentdb_extended_rum_catalog.bson_extended_rum_composite_path_ops USING documentdb_extended_rum ADD OPERATOR 37 documentdb_api_internal.|<>(documentdb_core.bson, documentdb_core.bson) FOR ORDER BY documentdb_api_internal.bsonindexterm_btree_ops;
