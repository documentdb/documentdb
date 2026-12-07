# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.
# SPDX-License-Identifier: MIT

setup
{
    SET documentdb.next_collection_id TO 26710400;
    SET documentdb.next_collection_index_id TO 26710400;
    SELECT documentdb_api.insert_one('update_one_lock', 'items',
        documentdb_core.bson_build_document('_id', 1, 'ready', true, 'value', 10));
    SELECT documentdb_api.insert_one('update_one_lock', 'items',
        documentdb_core.bson_build_document('_id', 2, 'ready', true, 'value', 20));
}

teardown
{
    SELECT documentdb_api.drop_database('update_one_lock');
}

session "writer"
step "change-first"
{
    BEGIN;
    SELECT documentdb_api.update('update_one_lock', documentdb_core.bson_build_document(
        'update', 'items'::text, 'updates', ARRAY[documentdb_core.bson_build_document(
            'q', documentdb_core.bson_build_document('_id', 1),
            'u', documentdb_core.bson_build_document(
                '$set', documentdb_core.bson_build_document('ready', false)))]));
}
step "delete-first"
{
    BEGIN;
    SELECT documentdb_api.delete('update_one_lock', documentdb_core.bson_build_document(
        'delete', 'items'::text, 'deletes', ARRAY[documentdb_core.bson_build_document(
            'q', documentdb_core.bson_build_document('_id', 1), 'limit', 1)]));
}
step "increment-first"
{
    BEGIN;
    SELECT documentdb_api.update('update_one_lock', documentdb_core.bson_build_document(
        'update', 'items'::text, 'updates', ARRAY[documentdb_core.bson_build_document(
            'q', documentdb_core.bson_build_document('_id', 1),
            'u', documentdb_core.bson_build_document(
                '$inc', documentdb_core.bson_build_document('value', 1)))]));
}
step "commit-writer" { COMMIT; }

session "client"
step "legacy" { SET documentdb.enable_update_query_ast TO OFF; }
step "native" { SET documentdb.enable_update_query_ast TO ON; }
step "update-first"
{
    SELECT documentdb_api.find_and_modify('update_one_lock', documentdb_core.bson_build_document(
        'findAndModify', 'items'::text, 'query', documentdb_core.bson_build_document('ready', true),
        'sort', documentdb_core.bson_build_document('_id', 1),
        'update', documentdb_core.bson_build_document(
            '$inc', documentdb_core.bson_build_document('value', 5)), 'new', true));
}
step "check-documents"
{
    SELECT document FROM documentdb_api.collection('update_one_lock', 'items')
    ORDER BY object_id;
}

# LockRows must wait and recheck before LIMIT or transformation selects a row.
permutation "legacy" "change-first" "update-first" "commit-writer" "check-documents"
permutation "native" "change-first" "update-first" "commit-writer" "check-documents"
permutation "legacy" "delete-first" "update-first" "commit-writer" "check-documents"
permutation "native" "delete-first" "update-first" "commit-writer" "check-documents"
permutation "legacy" "increment-first" "update-first" "commit-writer" "check-documents"
permutation "native" "increment-first" "update-first" "commit-writer" "check-documents"
