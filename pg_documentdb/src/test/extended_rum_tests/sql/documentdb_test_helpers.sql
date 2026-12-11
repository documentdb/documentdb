-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

\i ../regress/sql/documentdb_test_helpers.sql

CREATE OR REPLACE FUNCTION documentdb_api_internal.rum_prune_empty_entries_on_index(index_relid regclass)
RETURNS void
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_prune_empty_entries_on_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.rum_repair_incomplete_split_on_index(index_relid regclass, track_data_pages boolean, dry_run_mode boolean)
RETURNS void
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_repair_incomplete_split_on_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_stats(page bytea)
RETURNS jsonb
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_stats';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_get_meta_page_info(page bytea)
RETURNS jsonb
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_get_meta_page_info';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_entries(page bytea, indexRelId Oid)
RETURNS SETOF jsonb
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_entries';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_data_items(page bytea)
RETURNS SETOF jsonb
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_data_items';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_repair_revive_all_pages_and_tuples(index_oid oid, dry_run bool)
RETURNS void
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_repair_revive_all_pages_and_tuples';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_repair_unset_multi_key_status(index_relid regclass)
RETURNS bool
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_repair_unset_multi_key_status';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_test_set_incomplete_split_on_page(index_relid regclass, block_number integer, set_incomplete_split boolean)
RETURNS void
LANGUAGE c
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_test_set_incomplete_split_on_page';

-- Turn off cron jobs to avoid flakiness in tests.
UPDATE cron.job set active = false;
CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_get_meta_page_info_index(index_relid regclass)
RETURNS jsonb
LANGUAGE c STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_get_meta_page_info_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_stats_index(index_relid regclass, block_number integer)
RETURNS jsonb
LANGUAGE c STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_stats_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_entries_index(index_relid regclass, block_number integer)
RETURNS SETOF jsonb
LANGUAGE c STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_entries_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_data_items_index(index_relid regclass, block_number integer)
RETURNS SETOF jsonb
LANGUAGE c STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_data_items_index';

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_item_indexes(raw_page bytea)
RETURNS SETOF jsonb
LANGUAGE C STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_item_indexes';
REVOKE ALL ON FUNCTION documentdb_api_internal.documentdb_rum_page_get_item_indexes(bytea) FROM PUBLIC;

CREATE OR REPLACE FUNCTION documentdb_api_internal.documentdb_rum_page_get_item_indexes_index(index_relid regclass, block_number integer)
RETURNS SETOF jsonb
LANGUAGE C STRICT
AS '$libdir/pg_documentdb_extended_rum', 'documentdb_extended_rum_page_get_item_indexes_index';
REVOKE ALL ON FUNCTION documentdb_api_internal.documentdb_rum_page_get_item_indexes_index(regclass, integer) FROM PUBLIC;
