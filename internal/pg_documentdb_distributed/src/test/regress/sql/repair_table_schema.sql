-- Copyright (c) Microsoft Corporation.
-- Licensed under the MIT License.

SET client_min_messages TO WARNING;
SET documentdb.next_collection_id TO 98768000;
SET documentdb.next_collection_index_id TO 98768000;
SET citus.next_shard_id TO 987680000;
CREATE SCHEMA "repair schema";
CREATE TABLE "repair schema".local_table (id int);
CREATE TABLE "repair schema".distributed_table (id int);
SELECT create_distributed_table('"repair schema".distributed_table', 'id', shard_count => 1);

-- Invalid inputs must fail before attempting any repair.
CALL documentdb_api_distributed.repair_table_schema(NULL);
CALL documentdb_api_distributed.repair_table_schema('local_table');
CALL documentdb_api_distributed.repair_table_schema('"repair schema".missing_table');
CALL documentdb_api_distributed.repair_table_schema('"repair schema".local_table');
CALL documentdb_api_distributed.repair_table_schema('"repair schema".distributed_table');

BEGIN;
CREATE TABLE "repair schema"."Reference Table" (id int PRIMARY KEY, value text NOT NULL);
SELECT create_reference_table('"repair schema"."Reference Table"');
INSERT INTO "repair schema"."Reference Table" VALUES (1, 'preserved');
CREATE FUNCTION "repair schema".reference_trigger() RETURNS trigger LANGUAGE plpgsql
    AS $$ BEGIN RETURN NEW; END $$;
SET LOCAL citus.enable_unsafe_triggers TO on;
CREATE TRIGGER reference_trigger BEFORE UPDATE ON "repair schema"."Reference Table"
    FOR EACH ROW EXECUTE FUNCTION "repair schema".reference_trigger();
SET LOCAL citus.enable_ddl_propagation TO off;

-- The owner, grants and extension membership must follow the table through a repair.
ALTER TABLE "repair schema"."Reference Table" OWNER TO documentdb_readwrite_role;
GRANT SELECT ON "repair schema"."Reference Table" TO documentdb_readonly_role;
ALTER EXTENSION citus ADD TABLE "repair schema"."Reference Table";

-- No-op, then repair a deliberately drifted logical table in a non-default schema.
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ALTER TABLE "repair schema"."Reference Table" ADD COLUMN drift int;
SELECT documentdb_api_distributed.is_table_schema_consistent('"repair schema"."Reference Table"');

-- Dependents that a swap would leave behind on the retained table are rejected.
SAVEPOINT dependents;
CREATE VIEW "repair schema".reference_view AS SELECT id FROM "repair schema"."Reference Table";
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
CREATE TABLE "repair schema".referencing_table (id int REFERENCES "repair schema"."Reference Table" (id));
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
ALTER TABLE "repair schema"."Reference Table" ENABLE ROW LEVEL SECURITY;
CREATE POLICY reference_policy ON "repair schema"."Reference Table" USING (true);
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
CREATE FUNCTION "repair schema".reference_row_count() RETURNS bigint LANGUAGE sql
    BEGIN ATOMIC SELECT count(*) FROM "repair schema"."Reference Table"; END;
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
CREATE TABLE "repair schema".row_holder (r "repair schema"."Reference Table");
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
CREATE FUNCTION "repair schema".all_reference_rows()
    RETURNS TABLE (entry "repair schema"."Reference Table")
    LANGUAGE sql AS $$ SELECT r FROM "repair schema"."Reference Table" r $$;
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;
ALTER TABLE "repair schema"."Reference Table_987680001" DISABLE TRIGGER reference_trigger_987680001;
ALTER TABLE "repair schema"."Reference Table" ENABLE REPLICA TRIGGER reference_trigger;
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK TO SAVEPOINT dependents;

-- Functions typed on the row type, or an array of it, follow the replacement table.
CREATE FUNCTION "repair schema".first_reference_row() RETURNS "repair schema"."Reference Table"
    LANGUAGE sql AS $$ SELECT * FROM "repair schema"."Reference Table" ORDER BY id LIMIT 1 $$;
CREATE FUNCTION "repair schema".count_reference_rows(entries "repair schema"."Reference Table"[])
    RETURNS int LANGUAGE sql AS $$ SELECT cardinality(entries) $$;

CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
SELECT documentdb_api_distributed.is_table_schema_consistent('"repair schema"."Reference Table"');
SELECT oid::regprocedure AS function, pg_get_function_result(oid) AS result FROM pg_proc
    WHERE pronamespace = '"repair schema"'::regnamespace
    AND proname IN ('first_reference_row', 'count_reference_rows') ORDER BY proname;
SELECT refobjid::regtype AS referenced_type FROM pg_depend
    WHERE classid = 'pg_proc'::regclass AND refclassid = 'pg_type'::regclass
    AND objid IN ('"repair schema".first_reference_row()'::regprocedure,
                  '"repair schema".count_reference_rows("repair schema"."Reference Table"[])'::regprocedure)
    ORDER BY 1;
SELECT * FROM "repair schema".first_reference_row();
SELECT "repair schema".count_reference_rows(ARRAY[ROW(2, 'two')::"repair schema"."Reference Table"]);
SELECT * FROM "repair schema"."Reference Table";
SELECT to_regclass('"repair schema"."Reference Table_orig"') IS NOT NULL AS retained,
       to_regclass('"repair schema"."Reference Table_pkey"') IS NOT NULL AS index_restored;
SELECT logicalrelid::regclass FROM pg_dist_shard WHERE shardid = 987680001;
-- Only the shard's trigger fires for DML on a reference table, so the recreated
-- trigger is checked by its definition rather than by its effect.
SELECT pg_get_triggerdef(oid) FROM pg_trigger
    WHERE tgrelid = '"repair schema"."Reference Table"'::regclass AND NOT tgisinternal;
SELECT pg_get_userbyid(relowner) AS owner,
       has_table_privilege('documentdb_readonly_role', oid, 'SELECT') AS readonly_select
    FROM pg_class WHERE oid = '"repair schema"."Reference Table"'::regclass;
SELECT objid::regclass AS member FROM pg_depend
    WHERE classid = 'pg_class'::regclass AND deptype = 'e'
    AND objid IN ('"repair schema"."Reference Table"'::regclass,
                  '"repair schema"."Reference Table_orig"'::regclass);
CALL documentdb_api_distributed.repair_table_schema('"repair schema"."Reference Table"');
ROLLBACK;

-- The original collections entry point uses the same core.
BEGIN;
SET LOCAL citus.enable_ddl_propagation TO off;
ALTER TABLE documentdb_api_catalog.collections ADD COLUMN repair_drift int;
CALL documentdb_api_distributed.repair_collections_table_schema();
SELECT documentdb_core.bson_get_value_text(
    documentdb_api_distributed.is_table_schema_consistent('documentdb_api_catalog.collections'),
    'consistent') AS consistent;
SELECT count(*) AS functions_on_retained_row_type FROM pg_proc
    WHERE prorettype = 'documentdb_api_catalog.collections_orig'::regtype
    OR 'documentdb_api_catalog.collections_orig'::regtype = ANY (proargtypes::oid[]);
ROLLBACK;

DROP SCHEMA "repair schema" CASCADE;
RESET client_min_messages;
