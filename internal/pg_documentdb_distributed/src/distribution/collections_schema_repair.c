/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 *
 * src/distribution/collections_schema_repair.c
 *
 * Repairs a reference table whose column layout has drifted away
 * from the local reference table shard.
 *
 * A node that joins a cluster which was initialized at an older extension
 * version keeps the collections table its own schema scripts created, while
 * the reference table shard replicated onto that node carries the column
 * layout the coordinator actually uses. Version-gated cluster setup actions
 * only run inside the (lastUpgradeVersion, installedVersion] window, so once
 * the window has moved past them the drift is never corrected and the two
 * relations disagree on both the column set and the column order.
 *
 * The shard is the authoritative copy, so the repair rebuilds the catalog
 * table from it and repoints the shard metadata at the rebuilt table.
 *-------------------------------------------------------------------------
 */
#include <postgres.h>
#include <fmgr.h>
#include <miscadmin.h>
#include <lib/stringinfo.h>
#include <utils/array.h>
#include <utils/builtins.h>
#include <utils/lsyscache.h>
#include <catalog/namespace.h>
#include <nodes/makefuncs.h>
#include <storage/lockdefs.h>
#include <storage/proc.h>
#include <utils/varlena.h>

#include "io/bson_core.h"
#include "metadata/metadata_cache.h"
#include "utils/type_cache.h"
#include "utils/query_utils.h"
#include "utils/guc_utils.h"

/* Lock wait limit applied when the caller has not set lock_timeout. */
#define REPAIR_LOCK_TIMEOUT_MS 1000

/*
 * Names shared by all repair steps. Qualified names are quoted SQL identifiers,
 * not string literals; catalog queries must quote them as literals separately.
 */
typedef struct TableSchemaRepair
{
	/* Unquoted schema containing the logical table and its local shard. */
	const char *schemaName;

	/* Unquoted logical table name, reused by the replacement after the swap. */
	const char *tableName;

	/* Unquoted staging table name with the _copy suffix. */
	const char *copyTableName;

	/* Unquoted name with the _orig suffix for retaining the drifted table. */
	const char *originalTableName;

	/* Schema-qualified logical table name, resolving to the replacement after swap. */
	const char *qualifiedTableName;

	/* Schema-qualified staging table built from the shard's layout. */
	const char *qualifiedCopyName;

	/* Schema-qualified retained table used to restore ownership and metadata. */
	const char *qualifiedOriginalName;

	/* Schema-qualified local shard providing the authoritative layout. */
	const char *qualifiedShardName;
} TableSchemaRepair;

static void RepairTableSchema(const char *schemaName, const char *tableName);
static int64 GetLocalReferenceTableShardId(const char *qualifiedRelationName);
static pgbson * GetTableSchemaComparison(const char *qualifiedRelationName,
										 bool *shardFound, bool *isConsistent);
static void CreateTableCopyFromShard(const TableSchemaRepair *repair);
static void CopyShardTriggersToTableCopy(const TableSchemaRepair *repair, int64 shardId);
static void SwapTables(const TableSchemaRepair *repair);
static void RepointRowTypeFunctions(const TableSchemaRepair *repair);
static void RepointFunctionType(Oid retainedTypeId, Oid replacementTypeId);
static void RepointShardMetadata(const TableSchemaRepair *repair, int64 shardId);
static List * GetIndexRenameCommands(const char *qualifiedTableName,
									 const char *oldPrefix, const char *newPrefix);
static void SwapTableIndexNames(const TableSchemaRepair *repair);
static void CopyTableOwnerAndGrants(const TableSchemaRepair *repair);
static void TransferExtensionMembership(const TableSchemaRepair *repair);
static List * RunTextArrayQuery(const char *query);
static void EnsureRelationAbsent(const char *schemaName, const char *relationName);
static void EnsureNoUnsupportedDependents(const TableSchemaRepair *repair);

PG_FUNCTION_INFO_V1(command_repair_collections_table_schema);
PG_FUNCTION_INFO_V1(command_repair_table_schema);
PG_FUNCTION_INFO_V1(command_is_table_schema_consistent);


/*
 * Rebuilds the collections catalog table from the local reference table shard
 * when the two have drifted apart, and repoints the shard metadata at the
 * rebuilt table.
 *
 * Exposed as a procedure so that the surrounding CALL supplies the transaction
 * that makes the rename and catalog updates atomic. The whole repair must run
 * in a single top level transaction; callers must not commit part way through
 * it, or the table would be left renamed with the shard metadata still
 * pointing elsewhere. The repair is local to the node it runs on; distributed
 * DDL propagation is disabled throughout so that a single drifted node can be
 * repaired without touching its peers.
 */
Datum
command_repair_collections_table_schema(PG_FUNCTION_ARGS)
{
	RepairTableSchema(ApiCatalogSchemaName, "collections");
	PG_RETURN_VOID();
}


Datum
command_repair_table_schema(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0))
	{
		ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						errmsg("table name must not be NULL")));
	}

	char *tableName = text_to_cstring(PG_GETARG_TEXT_PP(0));
	List *names = NIL;
	if (!SplitIdentifierString(tableName, '.', &names) || list_length(names) != 2)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("table name must be schema-qualified")));
	}

	RepairTableSchema(linitial(names), lsecond(names));
	PG_RETURN_VOID();
}


static void
RepairTableSchema(const char *schemaName, const char *tableName)
{
	TableSchemaRepair repair = { 0 };
	repair.schemaName = schemaName;
	repair.tableName = tableName;
	repair.copyTableName = psprintf("%s_copy", tableName);
	repair.originalTableName = psprintf("%s_orig", tableName);
	repair.qualifiedTableName = quote_qualified_identifier(repair.schemaName,
														   tableName);
	repair.qualifiedCopyName = quote_qualified_identifier(repair.schemaName,
														  repair.copyTableName);
	repair.qualifiedOriginalName = quote_qualified_identifier(repair.schemaName,
															  repair.originalTableName);

	/*
	 * Shards are hidden from catalog lookups for most application names, and
	 * the repair has to address the shard directly. DDL propagation is
	 * disabled so the rebuild stays local to this node. The search path is
	 * pinned so that generated definitions always schema qualify their
	 * relations, regardless of what the caller had configured.
	 */
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("citus.show_shards_for_app_name_prefixes", "*");
	SetGUCLocally("citus.enable_ddl_propagation", "off");
	SetGUCLocally("search_path", "pg_catalog");

	/*
	 * A queued exclusive lock on a catalog table blocks every reader that
	 * arrives behind it, so unless the caller chose a lock_timeout, the lock
	 * waits of the repair are bounded and a busy table fails the call instead.
	 */
	if (LockTimeout == 0)
	{
		SetGUCLocally("lock_timeout", CppAsString2(REPAIR_LOCK_TIMEOUT_MS));
	}

	/*
	 * The swap takes this lock anyway; taking it before the layout comparison
	 * keeps concurrent DDL from changing either layout, or attaching new
	 * dependents, between the checks below and the swap. It is held until the
	 * end of the transaction, including when no repair is needed.
	 */
	RangeVar *tableRangeVar = makeRangeVar(pstrdup(schemaName), pstrdup(tableName), -1);
	RangeVarGetRelid(tableRangeVar, AccessExclusiveLock, false);

	int64 shardId = GetLocalReferenceTableShardId(repair.qualifiedTableName);
	repair.qualifiedShardName = quote_qualified_identifier(schemaName,
														   psprintf("%s_" INT64_FORMAT,
																	tableName, shardId));

	bool shardFound = false;
	bool isConsistent = false;
	GetTableSchemaComparison(repair.qualifiedTableName,
							 &shardFound, &isConsistent);

	/*
	 * Shard metadata reaches a node before the shard itself is replicated onto
	 * it, so a node can advertise a shard it does not yet hold. There is
	 * nothing to rebuild from in that window, and reporting it here is clearer
	 * than failing several steps later on a missing relation.
	 */
	if (!shardFound)
	{
		ereport(ERROR,
				(errmsg("%s shard " INT64_FORMAT " is not present on this node",
						repair.qualifiedTableName, shardId)));
	}

	if (isConsistent)
	{
		ereport(INFO,
				(errmsg("%s already matches shard " INT64_FORMAT
						", skipping repair",
						repair.qualifiedTableName, shardId)));
		RollbackGUCChange(savedGUCLevel);
		return;
	}

	/*
	 * A leftover table from an earlier repair would be silently overwritten by
	 * the rename below, so refuse rather than destroy it.
	 */
	EnsureRelationAbsent(repair.schemaName, repair.originalTableName);
	EnsureRelationAbsent(repair.schemaName, repair.copyTableName);

	/*
	 * The swap only carries over what the steps below rebuild, so anything else
	 * still attached to the drifted table would silently stay behind on it.
	 */
	EnsureNoUnsupportedDependents(&repair);

	/*
	 * Each step announces itself before it runs, so that a client watching the
	 * session can see how far a repair got if one of them fails.
	 */
	ereport(INFO, (errmsg("repairing %s from shard " INT64_FORMAT,
						  repair.qualifiedTableName, shardId)));

	ereport(INFO, (errmsg("step 1/8: building the replacement table from the"
						  " shard layout")));
	CreateTableCopyFromShard(&repair);

	ereport(INFO, (errmsg("step 2/8: recreating the shard's triggers on the"
						  " replacement table")));
	CopyShardTriggersToTableCopy(&repair, shardId);

	ereport(INFO, (errmsg("step 3/8: retaining the current table as %s and"
						  " moving the replacement table into its place",
						  repair.qualifiedOriginalName)));
	SwapTables(&repair);

	ereport(INFO, (errmsg("step 4/8: repointing functions typed on the table's"
						  " row type at the replacement table")));
	RepointRowTypeFunctions(&repair);

	ereport(INFO, (errmsg("step 5/8: repointing the shard metadata at the"
						  " replacement table")));
	RepointShardMetadata(&repair, shardId);

	ereport(INFO, (errmsg("step 6/8: restoring the index names")));
	SwapTableIndexNames(&repair);

	ereport(INFO, (errmsg("step 7/8: restoring the owner and grants")));
	CopyTableOwnerAndGrants(&repair);

	ereport(INFO, (errmsg("step 8/8: restoring the extension membership")));
	TransferExtensionMembership(&repair);

	ereport(INFO,
			(errmsg("repaired %s from shard " INT64_FORMAT
					"; previous table retained as %s",
					repair.qualifiedTableName, shardId,
					repair.qualifiedOriginalName)));

	RollbackGUCChange(savedGUCLevel);
}


/*
 * Reports whether a table still matches the column layout of the reference
 * table shard this node holds for it.
 *
 * Takes the relation so that the same check serves every reference table the
 * extension creates rather than needing one entry point per table. Returns NULL
 * when this node holds no shard for the relation, which distinguishes "nothing
 * to compare against" from a genuine mismatch. This only reads catalogs; the
 * repair itself is a separate call.
 */
Datum
command_is_table_schema_consistent(PG_FUNCTION_ARGS)
{
	/*
	 * A regclass argument is not validated on input and the oid of a relation
	 * dropped after the caller read it stays castable, so the name lookup below
	 * can be handed an oid with no catalog row. That is reported as unknown
	 * rather than treated as a mismatch.
	 */
	if (PG_ARGISNULL(0))
	{
		PG_RETURN_NULL();
	}

	Oid relationId = PG_GETARG_OID(0);
	char *relationName = OidIsValid(relationId) ? get_rel_name(relationId) : NULL;

	if (relationName == NULL)
	{
		PG_RETURN_NULL();
	}

	char *schemaName = get_namespace_name(get_rel_namespace(relationId));

	if (schemaName == NULL)
	{
		PG_RETURN_NULL();
	}

	/*
	 * Shards are hidden from catalog lookups for most application names, and
	 * the comparison has to resolve the shard by name.
	 */
	int savedGUCLevel = NewGUCNestLevel();
	SetGUCLocally("citus.show_shards_for_app_name_prefixes", "*");
	SetGUCLocally("search_path", "pg_catalog");

	bool shardFound = false;
	bool isConsistent = false;
	pgbson *comparison = GetTableSchemaComparison(
		quote_qualified_identifier(schemaName, relationName), &shardFound,
		&isConsistent);

	RollbackGUCChange(savedGUCLevel);

	if (!shardFound)
	{
		PG_RETURN_NULL();
	}

	PG_RETURN_POINTER(comparison);
}


/*
 * Rejects non-reference tables before resolving their single shard.
 */
static int64
GetLocalReferenceTableShardId(const char *qualifiedRelationName)
{
	bool isNull = false;
	bool readOnly = true;

	const char *query = FormatSqlQuery(
		"SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_dist_partition"
		" WHERE logicalrelid = %s::regclass AND partmethod = 'n' AND repmodel = 't')",
		quote_literal_cstr(qualifiedRelationName));
	Datum isReferenceTable = ExtensionExecuteQueryViaSPI(query, readOnly,
														 SPI_OK_SELECT, &isNull);
	if (isNull || !DatumGetBool(isReferenceTable))
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("%s is not a reference table",
							   qualifiedRelationName)));
	}

	query = FormatSqlQuery(
		"SELECT shardid FROM pg_dist_shard WHERE logicalrelid = %s::regclass",
		quote_literal_cstr(qualifiedRelationName));

	Datum shardIdDatum = ExtensionExecuteQueryViaSPI(query, readOnly, SPI_OK_SELECT,
													 &isNull);

	if (isNull)
	{
		ereport(ERROR,
				(errmsg("%s has no shard metadata on this node",
						qualifiedRelationName),
				 errdetail_log(
					 "Run this repair on a node that is part of an initialized cluster.")));
	}

	return DatumGetInt64(shardIdDatum);
}


/*
 * Compares the column layout of a table against the reference table shard this
 * node holds for it, setting shardFound to whether such a shard exists and
 * isConsistent to whether the two layouts agree.
 *
 * Returns a document describing the comparison column by column, or NULL when
 * this node holds no shard for the relation. Column order is compared as well
 * as the column set, because a node can end up with the right columns at the
 * wrong positions.
 */
static pgbson *
GetTableSchemaComparison(const char *qualifiedRelationName, bool *shardFound,
						 bool *isConsistent)
{
	/* Positions of the values the comparison query below selects. */
	int shardFoundIndex = 0;
	int consistentIndex = 1;
	int documentIndex = 2;
	int nProjections = 3;

	Datum values[3];
	bool isNull[3];
	bool readOnly = true;

	/*
	 * The shard is located by joining the shard metadata back to the relation,
	 * because a shard table is named after its logical table and lives in the
	 * same schema. Resolving it here rather than from a caller supplied name
	 * keeps this usable for any reference table.
	 *
	 * Each side is reduced to one row per live column, then the two are paired
	 * by column name so that a column present on only one side still appears,
	 * carrying only the position it has on the side that has it. The position
	 * is the ordinal among live columns rather than the raw attribute number,
	 * because a dropped column leaves a permanent gap in the numbering on one
	 * side only and a rebuilt table numbers its columns contiguously. Comparing
	 * raw numbers would report such a pair as drift forever, including
	 * immediately after a successful repair.
	 *
	 * A column matches when its position, type and nullability all agree, so
	 * the aggregated verdict covers the column set, their types and their order
	 * at once. Ordering the columns by shard position reports them in the layout
	 * the shard defines, with columns missing from the shard collected at the
	 * end.
	 *
	 * The document is assembled by the document builders rather than in C, so
	 * the paired rows are turned into the reported columns directly and a
	 * position that is absent on one side is simply left out of that column.
	 *
	 * The format string is kept literal so that the compiler can verify the
	 * argument list, and no percent signs reach the printf style expansion.
	 */
	const char *query = FormatSqlQuery(
		"WITH shard_relation AS ("
		" SELECT shard_class.oid AS shard_oid"
		" FROM pg_dist_shard shard_entry"
		" JOIN pg_catalog.pg_class logical_class"
		"  ON logical_class.oid = shard_entry.logicalrelid"
		" JOIN pg_catalog.pg_class shard_class"
		"  ON shard_class.relnamespace = logical_class.relnamespace"
		"  AND shard_class.relname ="
		"   logical_class.relname || '_' || shard_entry.shardid"
		" WHERE shard_entry.logicalrelid = %s::regclass"
		"), shard_column AS ("
		" SELECT attname,"
		" (row_number() OVER (ORDER BY attnum))::int AS position,"
		" format_type(atttypid, atttypmod) AS type_name, attnotnull"
		" FROM pg_catalog.pg_attribute"
		" WHERE attrelid = (SELECT shard_oid FROM shard_relation)"
		"  AND attnum > 0 AND NOT attisdropped"
		"), table_column AS ("
		" SELECT attname,"
		" (row_number() OVER (ORDER BY attnum))::int AS position,"
		" format_type(atttypid, atttypmod) AS type_name, attnotnull"
		" FROM pg_catalog.pg_attribute"
		" WHERE attrelid = %s::regclass AND attnum > 0 AND NOT attisdropped"
		"), paired_column AS ("
		" SELECT coalesce(shard_column.attname, table_column.attname)::text AS name,"
		" shard_column.position AS \"shardPosition\","
		" table_column.position AS \"tablePosition\","
		" (shard_column.position IS NOT DISTINCT FROM table_column.position"
		"  AND shard_column.type_name IS NOT DISTINCT FROM table_column.type_name"
		"  AND shard_column.attnotnull IS NOT DISTINCT FROM table_column.attnotnull"
		" ) AS matches"
		" FROM shard_column FULL OUTER JOIN table_column"
		"  ON table_column.attname = shard_column.attname"
		"), verdict AS ("
		" SELECT coalesce(bool_and(matches), false) AS consistent FROM paired_column"
		")"
		" SELECT (SELECT count(*) FROM shard_relation) > 0, verdict.consistent,"
		" %s.bson_dollar_merge_documents("
		"  %s.bson_build_document('table'::text, %s::text,"
		"   'consistent'::text, verdict.consistent),"
		"  (SELECT %s.bson_array_agg(%s.row_get_bson(reported_column), 'columns'"
		"    ORDER BY reported_column.\"shardPosition\" NULLS LAST,"
		"     reported_column.\"tablePosition\" NULLS LAST, reported_column.name)"
		"   FROM (SELECT name, \"shardPosition\", \"tablePosition\""
		"    FROM paired_column) reported_column),"
		"  false)"
		" FROM verdict",
		quote_literal_cstr(qualifiedRelationName),
		quote_literal_cstr(qualifiedRelationName),
		quote_identifier(ApiInternalSchemaNameV2),
		quote_identifier(CoreSchemaName),
		quote_literal_cstr(qualifiedRelationName),
		quote_identifier(ApiCatalogSchemaName),
		quote_identifier(CoreSchemaName));

	ExtensionExecuteMultiValueQueryViaSPI(query, readOnly, SPI_OK_SELECT, values,
										  isNull, nProjections);

	*shardFound = !isNull[shardFoundIndex] && DatumGetBool(values[shardFoundIndex]);
	*isConsistent = !isNull[consistentIndex] && DatumGetBool(values[consistentIndex]);

	if (!*shardFound || isNull[documentIndex])
	{
		return NULL;
	}

	return DatumGetPgBson(values[documentIndex]);
}


/*
 * Builds the replacement table from the shard. LIKE copies the columns,
 * defaults, constraints and indexes but never the triggers, which are restored
 * separately.
 */
static void
CreateTableCopyFromShard(const TableSchemaRepair *repair)
{
	bool isNull = false;
	bool readOnly = false;

	const char *query = FormatSqlQuery(
		"CREATE TABLE %s (LIKE %s INCLUDING ALL)",
		repair->qualifiedCopyName, repair->qualifiedShardName);

	ExtensionExecuteQueryViaSPI(query, readOnly, SPI_OK_UTILITY, &isNull);
}


/*
 * Recreates the shard's triggers on the replacement table.
 *
 * Shard-level trigger names usually carry the shard id as a suffix, so both the
 * trigger name and the target relation in the generated definition are
 * rewritten back to their unsuffixed forms. A name that does not end in the
 * suffix is left alone rather than blindly truncated, and the name is matched
 * as the generated definition spells it so that a name needing quoting is still
 * rewritten.
 */
static void
CopyShardTriggersToTableCopy(const TableSchemaRepair *repair, int64 shardId)
{
	const char *shardRelationName = repair->qualifiedShardName;
	const char *shardSuffix = psprintf("_" INT64_FORMAT, shardId);
	int suffixLength = (int) strlen(shardSuffix);

	/*
	 * pg_get_triggerdef reproduces the whole CREATE TRIGGER, still naming the
	 * shard as its target, so the inner query redirects it at the staging table
	 * before the outer query strips the shard id from the trigger's own name.
	 * Internal triggers are excluded because the distribution layer maintains
	 * those itself.
	 */
	const char *query = FormatSqlQuery(
		"SELECT array_agg("
		" CASE WHEN length(shard_trigger.tgname) > %d"
		"  AND right(shard_trigger.tgname, %d) = %s"
		" THEN replace(shard_trigger.definition,"
		"  'CREATE TRIGGER ' || quote_ident(shard_trigger.tgname) || ' ',"
		"  'CREATE TRIGGER ' || quote_ident(left(shard_trigger.tgname,"
		"   length(shard_trigger.tgname) - %d)) || ' ')"
		" ELSE shard_trigger.definition END"
		" ORDER BY shard_trigger.tgname)"
		" FROM ("
		" SELECT trigger_entry.tgname,"
		"  replace(pg_get_triggerdef(trigger_entry.oid),"
		"   ' ON ' || %s || ' ', ' ON ' || %s || ' ') AS definition"
		" FROM pg_catalog.pg_trigger trigger_entry"
		" WHERE trigger_entry.tgrelid = %s::regclass"
		" AND NOT trigger_entry.tgisinternal) shard_trigger",
		suffixLength,
		suffixLength,
		quote_literal_cstr(shardSuffix),
		suffixLength,
		quote_literal_cstr(shardRelationName),
		quote_literal_cstr(repair->qualifiedCopyName),
		quote_literal_cstr(shardRelationName));

	List *triggerDefinitions = RunTextArrayQuery(query);

	ListCell *definitionCell;
	foreach(definitionCell, triggerDefinitions)
	{
		bool isNull = false;
		bool readOnly = false;
		char *triggerDefinition = (char *) lfirst(definitionCell);

		ExtensionExecuteQueryViaSPI(triggerDefinition, readOnly, SPI_OK_UTILITY,
									&isNull);
	}
}


/*
 * Renames the drifted table out of the way and moves the replacement table
 * into its place.
 */
static void
SwapTables(const TableSchemaRepair *repair)
{
	bool isNull = false;
	bool readOnly = false;

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery("ALTER TABLE %s RENAME TO %s",
					   repair->qualifiedTableName,
					   quote_identifier(repair->originalTableName)),
		readOnly, SPI_OK_UTILITY, &isNull);

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery("ALTER TABLE %s RENAME TO %s",
					   repair->qualifiedCopyName,
					   quote_identifier(repair->tableName)),
		readOnly, SPI_OK_UTILITY, &isNull);
}


/*
 * Moves functions that take or return the table's row type, or an array of it,
 * over to the replacement table's row type.
 *
 * A table's row type is owned by the relation, so the rename carries it, and
 * every function declared against it, along to the retained table. A function
 * such as one returning a catalog row would then describe its result with the
 * drifted column list while reading rows in the replacement's layout. The
 * types are rewritten in place rather than through CREATE OR REPLACE, which
 * cannot change a function's result type, so the function oids, owners,
 * grants and extension membership all stay as they were. Functions whose body
 * is bound to the relation itself cannot be rewritten this way and are
 * rejected before the repair starts.
 */
static void
RepointRowTypeFunctions(const TableSchemaRepair *repair)
{
	Oid namespaceId = get_namespace_oid(repair->schemaName, false);
	Oid retainedRowTypeId = get_rel_type_id(
		get_relname_relid(repair->originalTableName, namespaceId));
	Oid replacementRowTypeId = get_rel_type_id(
		get_relname_relid(repair->tableName, namespaceId));

	if (!OidIsValid(retainedRowTypeId) || !OidIsValid(replacementRowTypeId))
	{
		ereport(ERROR,
				(errmsg("could not resolve the row types of %s and %s",
						repair->qualifiedOriginalName, repair->qualifiedTableName)));
	}

	RepointFunctionType(retainedRowTypeId, replacementRowTypeId);
	RepointFunctionType(get_array_type(retainedRowTypeId),
						get_array_type(replacementRowTypeId));
}


/*
 * Rewrites every function argument and result declared as retainedTypeId to
 * replacementTypeId, along with the dependencies that record them.
 */
static void
RepointFunctionType(Oid retainedTypeId, Oid replacementTypeId)
{
	if (!OidIsValid(retainedTypeId) || !OidIsValid(replacementTypeId))
	{
		return;
	}

	bool isNull = false;
	bool readOnly = false;

	/*
	 * proargtypes is an oidvector, which has no cast back from oid[], so the
	 * replaced array is rebuilt through its text form. Functions that list the
	 * type in proallargtypes are rejected before the repair starts, so that
	 * column never needs rewriting here.
	 */
	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery(
			"UPDATE pg_catalog.pg_proc SET"
			" prorettype = CASE WHEN prorettype = '%u'::pg_catalog.oid"
			"  THEN '%u'::pg_catalog.oid ELSE prorettype END,"
			" proargtypes = pg_catalog.array_to_string(pg_catalog.array_replace("
			"  proargtypes::pg_catalog.oid[], '%u'::pg_catalog.oid,"
			"  '%u'::pg_catalog.oid), ' ')::pg_catalog.oidvector"
			" WHERE prorettype = '%u'::pg_catalog.oid"
			" OR '%u'::pg_catalog.oid = ANY (proargtypes::pg_catalog.oid[])",
			retainedTypeId, replacementTypeId,
			retainedTypeId, replacementTypeId,
			retainedTypeId, retainedTypeId),
		readOnly, SPI_OK_UPDATE, &isNull);

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery(
			"UPDATE pg_catalog.pg_depend SET refobjid = '%u'::pg_catalog.oid"
			" WHERE classid = 'pg_catalog.pg_proc'::pg_catalog.regclass"
			" AND refclassid = 'pg_catalog.pg_type'::pg_catalog.regclass"
			" AND refobjid = '%u'::pg_catalog.oid",
			replacementTypeId, retainedTypeId),
		readOnly, SPI_OK_UPDATE, &isNull);
}


/*
 * Points the shard and partition metadata at the replacement table.
 *
 * The rename leaves both entries referencing the retained table, because a
 * rename does not change the relation oid that the metadata stores.
 */
static void
RepointShardMetadata(const TableSchemaRepair *repair, int64 shardId)
{
	bool isNull = false;
	bool readOnly = false;

	const char *tableName =
		quote_literal_cstr(repair->qualifiedTableName);
	const char *retainedName =
		quote_literal_cstr(repair->qualifiedOriginalName);

	/*
	 * The shard row is addressed by shard id rather than by relation oid,
	 * because the placement is what identifies it; the partition row has no
	 * such key and is matched on the retained table instead.
	 */
	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery(
			"UPDATE pg_dist_shard SET logicalrelid = %s::regclass"
			" WHERE shardid = " INT64_FORMAT, tableName, shardId),
		readOnly, SPI_OK_UPDATE, &isNull);

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery(
			"UPDATE pg_dist_partition SET logicalrelid = %s::regclass"
			" WHERE logicalrelid = %s::regclass", tableName, retainedName),
		readOnly, SPI_OK_UPDATE, &isNull);
}


/*
 * Returns the ALTER INDEX commands that re-prefix every index on the given
 * table from oldPrefix to newPrefix.
 */
static List *
GetIndexRenameCommands(const char *qualifiedTableName, const char *oldPrefix,
					   const char *newPrefix)
{
	/*
	 * Each row rebuilds one command as: ALTER INDEX <oid resolved name> RENAME
	 * TO <newPrefix + the part of the old name after oldPrefix>. The index is
	 * addressed through its oid rather than by name so that the command stays
	 * correct no matter which schema the index lives in, and substr starts one
	 * character past the prefix because SQL string positions are one based.
	 * Only indexes whose leading characters match oldPrefix are considered, so
	 * an index that was never named after the table is left alone.
	 */
	const char *query = FormatSqlQuery(
		"SELECT array_agg("
		" 'ALTER INDEX ' || index_class.oid::regclass::text ||"
		" ' RENAME TO ' || quote_ident(%s || substr(index_class.relname, %d))"
		" ORDER BY index_class.relname)"
		" FROM pg_catalog.pg_index index_entry"
		" JOIN pg_catalog.pg_class index_class"
		" ON index_class.oid = index_entry.indexrelid"
		" WHERE index_entry.indrelid = %s::regclass"
		" AND left(index_class.relname, %d) = %s",
		quote_literal_cstr(newPrefix),
		(int) strlen(oldPrefix) + 1,
		quote_literal_cstr(qualifiedTableName),
		(int) strlen(oldPrefix),
		quote_literal_cstr(oldPrefix));

	return RunTextArrayQuery(query);
}


/*
 * Gives the replacement table's indexes the names the drifted table used.
 *
 * LIKE derives index names from the staging table name, so every index on the
 * replacement table is still named after it. The retained table's indexes are
 * moved aside first to free up the canonical names. Index renames carry the
 * backing constraint name along with them.
 */
static void
SwapTableIndexNames(const TableSchemaRepair *repair)
{
	List *renameCommands = GetIndexRenameCommands(
		repair->qualifiedOriginalName,
		psprintf("%s_", repair->tableName),
		psprintf("%s_", repair->originalTableName));

	renameCommands = list_concat(renameCommands, GetIndexRenameCommands(
									 repair->qualifiedTableName,
									 psprintf("%s_", repair->copyTableName),
									 psprintf("%s_", repair->tableName)));

	ListCell *renameCell;
	foreach(renameCell, renameCommands)
	{
		bool isNull = false;
		bool readOnly = false;
		char *renameCommand = (char *) lfirst(renameCell);

		ExtensionExecuteQueryViaSPI(renameCommand, readOnly, SPI_OK_UTILITY, &isNull);
	}
}


/*
 * Reapplies the retained table's owner and privileges to the replacement table.
 *
 * LIKE reproduces the column layout, indexes and constraints but never the
 * ownership or the access control list. Without this the replacement table
 * would be reachable only by whoever ran the repair, and every role the
 * extension grants access to would silently lose it.
 */
static void
CopyTableOwnerAndGrants(const TableSchemaRepair *repair)
{
	const char *targetName = quote_literal_cstr(
		repair->qualifiedTableName);
	const char *sourceName = quote_literal_cstr(
		repair->qualifiedOriginalName);

	/*
	 * The statements are built from the retained table's catalog entries and
	 * applied to the replacement table. aclexplode turns the packed access
	 * control list into one row per grantee and privilege, a grantee of zero
	 * being the pseudo role PUBLIC. The ordering column keeps the ALTER TABLE
	 * ahead of the grants because changing the owner rewrites the owner's
	 * implicit entries, so replaying the grants first would lose them again.
	 */
	const char *query = FormatSqlQuery(
		"SELECT array_agg(statement ORDER BY sortOrder, statement)"
		" FROM ("
		" SELECT 0 AS sortOrder, 'ALTER TABLE ' || %s || ' OWNER TO ' ||"
		" quote_ident(pg_catalog.pg_get_userbyid(relation.relowner)) AS statement"
		" FROM pg_catalog.pg_class relation WHERE relation.oid = %s::regclass"
		" UNION ALL"
		" SELECT 1, 'GRANT ' || acl.privilege_type || ' ON TABLE ' || %s || ' TO ' ||"
		" CASE WHEN acl.grantee = 0 THEN 'PUBLIC'"
		" ELSE quote_ident(pg_catalog.pg_get_userbyid(acl.grantee)) END ||"
		" CASE WHEN acl.is_grantable THEN ' WITH GRANT OPTION' ELSE '' END"
		" FROM pg_catalog.pg_class relation,"
		" pg_catalog.aclexplode(relation.relacl) acl"
		" WHERE relation.oid = %s::regclass"
		") statements",
		targetName, sourceName, targetName, sourceName);

	List *grantCommands = RunTextArrayQuery(query);

	ListCell *grantCell;
	foreach(grantCell, grantCommands)
	{
		bool isNull = false;
		bool readOnly = false;
		char *grantCommand = (char *) lfirst(grantCell);

		ExtensionExecuteQueryViaSPI(grantCommand, readOnly, SPI_OK_UTILITY, &isNull);
	}
}


/*
 * Moves the extension membership from the retained table onto the replacement
 * table.
 *
 * The drifted table was created by the extension, so it carries an extension
 * dependency that the replacement table does not. Leaving it behind would make
 * dropping the extension, and dumping it, follow the retained table instead of
 * the live one.
 */
static void
TransferExtensionMembership(const TableSchemaRepair *repair)
{
	bool isNull = false;
	bool readOnly = false;

	/*
	 * An extension member is an entry in pg_depend whose dependency type is 'e'
	 * and whose referenced object is the extension, so the join reads back the
	 * name of the extension that owns the retained table. A table with no such
	 * entry yields no row, and is then left alone rather than being adopted.
	 */
	Datum extensionNameDatum = ExtensionExecuteQueryViaSPI(
		FormatSqlQuery(
			"SELECT extension.extname::text FROM pg_catalog.pg_depend dependency"
			" JOIN pg_catalog.pg_extension extension ON extension.oid = dependency.refobjid"
			" WHERE dependency.classid = 'pg_catalog.pg_class'::regclass"
			" AND dependency.refclassid = 'pg_catalog.pg_extension'::regclass"
			" AND dependency.deptype = 'e'"
			" AND dependency.objid = %s::regclass",
			quote_literal_cstr(repair->qualifiedOriginalName)),
		readOnly, SPI_OK_SELECT, &isNull);

	if (isNull)
	{
		return;
	}

	const char *extensionName = quote_identifier(TextDatumGetCString(
													 extensionNameDatum));
	bool executeReadOnly = false;

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery("ALTER EXTENSION %s DROP TABLE %s", extensionName,
					   repair->qualifiedOriginalName),
		executeReadOnly, SPI_OK_UTILITY, &isNull);

	ExtensionExecuteQueryViaSPI(
		FormatSqlQuery("ALTER EXTENSION %s ADD TABLE %s", extensionName,
					   repair->qualifiedTableName),
		executeReadOnly, SPI_OK_UTILITY, &isNull);
}


/*
 * Runs a query returning a single text[] and returns its elements as a list of
 * strings. An empty result yields an empty list.
 */
static List *
RunTextArrayQuery(const char *query)
{
	bool isNull = false;

	/*
	 * These queries inspect relations that earlier steps created or renamed in
	 * this same transaction, so they must run with a fresh snapshot rather than
	 * the caller's.
	 */
	bool readOnly = false;

	Datum resultDatum = ExtensionExecuteQueryViaSPI(query, readOnly, SPI_OK_SELECT,
													&isNull);

	if (isNull)
	{
		return NIL;
	}

	ArrayType *resultArray = DatumGetArrayTypeP(resultDatum);

	Datum *elements = NULL;
	bool *elementNulls = NULL;
	int elementCount = 0;
	deconstruct_array(resultArray, TEXTOID, -1, false, TYPALIGN_INT,
					  &elements, &elementNulls, &elementCount);

	List *results = NIL;
	for (int elementIndex = 0; elementIndex < elementCount; elementIndex++)
	{
		if (elementNulls[elementIndex])
		{
			continue;
		}

		results = lappend(results, TextDatumGetCString(elements[elementIndex]));
	}

	return results;
}


/*
 * Errors if a relation the repair intends to create already exists.
 */
static void
EnsureRelationAbsent(const char *schemaName, const char *relationName)
{
	Oid namespaceOid = get_namespace_oid(schemaName, false);

	if (OidIsValid(get_relname_relid(relationName, namespaceOid)))
	{
		ereport(ERROR,
				(errmsg("relation %s.%s already exists",
						schemaName, relationName),
				 errdetail_log("Drop it once the previous repair has been verified.")));
	}
}


/*
 * Errors if the table has dependents that the repair would leave attached to
 * the retained table, or features that the replacement would silently lose.
 *
 * Views, rules and functions with a SQL standard body bind to the relation
 * oid, so they keep reading the retained table after the swap. Functions that
 * merely take or return the row type are repointed by the repair, but anything
 * else built on the row type, such as a column, domain or aggregate state, is
 * not. Neither are functions that list the row type among their output or
 * table columns, which no extension function does. Foreign keys in either
 * direction and row security are not reproduced by LIKE. Triggers are
 * recreated from their definitions, which do not record whether a trigger is
 * disabled or fires only in replica mode, and the extension only creates
 * triggers on these tables that always fire, so any other trigger state is
 * rejected rather than silently enabled. Rejecting all of these up front leaves
 * the table untouched rather than half migrated.
 */
static void
EnsureNoUnsupportedDependents(const TableSchemaRepair *repair)
{
	const char *query = FormatSqlQuery(
		"WITH target AS (SELECT %s::regclass AS oid,"
		"  %s::regclass AS shard_oid)"
		" SELECT array_agg(description ORDER BY description) FROM ("
		" SELECT pg_catalog.pg_describe_object(dependency.classid,"
		"  dependency.objid, 0) AS description"
		" FROM pg_catalog.pg_depend dependency, target"
		" WHERE dependency.refclassid = 'pg_catalog.pg_class'::regclass"
		" AND dependency.refobjid = target.oid"
		" AND dependency.classid IN ('pg_catalog.pg_rewrite'::regclass,"
		"  'pg_catalog.pg_proc'::regclass)"
		" UNION"
		" SELECT pg_catalog.pg_describe_object(dependency.classid,"
		"  dependency.objid, dependency.objsubid)"
		" FROM pg_catalog.pg_depend dependency"
		" JOIN pg_catalog.pg_type row_type"
		"  ON dependency.refobjid IN (row_type.oid, row_type.typarray), target"
		" WHERE row_type.typrelid = target.oid"
		" AND dependency.refclassid = 'pg_catalog.pg_type'::regclass"
		" AND NOT (dependency.classid = 'pg_catalog.pg_type'::regclass"
		"  AND dependency.objid = row_type.typarray)"
		" AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_proc proc_entry"
		"  WHERE dependency.classid = 'pg_catalog.pg_proc'::regclass"
		"  AND proc_entry.oid = dependency.objid"
		"  AND proc_entry.prokind IN ('f', 'p', 'w'))"
		" UNION"
		" SELECT pg_catalog.pg_describe_object('pg_catalog.pg_constraint'::regclass,"
		"  constraint_entry.oid, 0)"
		" FROM pg_catalog.pg_constraint constraint_entry, target"
		" WHERE constraint_entry.contype = 'f'"
		" AND target.oid IN (constraint_entry.conrelid, constraint_entry.confrelid)"
		" UNION"
		" SELECT pg_catalog.pg_describe_object('pg_catalog.pg_policy'::regclass,"
		"  policy.oid, 0)"
		" FROM pg_catalog.pg_policy policy, target"
		" WHERE policy.polrelid = target.oid"
		" UNION"
		" SELECT 'row level security on table ' || target.oid::regclass::text"
		" FROM pg_catalog.pg_class relation, target"
		" WHERE relation.oid = target.oid"
		" AND (relation.relrowsecurity OR relation.relforcerowsecurity)"
		" UNION"
		" SELECT pg_catalog.pg_describe_object('pg_catalog.pg_proc'::regclass,"
		"  proc_entry.oid, 0) || ' with the row type among its output columns'"
		" FROM pg_catalog.pg_proc proc_entry"
		" JOIN pg_catalog.pg_type row_type"
		"  ON proc_entry.proallargtypes && ARRAY[row_type.oid, row_type.typarray],"
		"  target"
		" WHERE row_type.typrelid = target.oid"
		" UNION"
		" SELECT pg_catalog.pg_describe_object('pg_catalog.pg_trigger'::regclass,"
		"  trigger_entry.oid, 0) || CASE trigger_entry.tgenabled"
		"  WHEN 'D' THEN ' (disabled)' WHEN 'R' THEN ' (enabled for replica only)'"
		"  ELSE ' (enabled always)' END"
		" FROM pg_catalog.pg_trigger trigger_entry, target"
		" WHERE trigger_entry.tgrelid IN (target.oid, target.shard_oid)"
		" AND NOT trigger_entry.tgisinternal"
		" AND trigger_entry.tgenabled <> 'O'"
		") dependent",
		quote_literal_cstr(repair->qualifiedTableName),
		quote_literal_cstr(repair->qualifiedShardName));

	List *dependents = RunTextArrayQuery(query);

	if (dependents == NIL)
	{
		return;
	}

	StringInfoData detail;
	initStringInfo(&detail);

	ListCell *dependentCell;
	foreach(dependentCell, dependents)
	{
		appendStringInfo(&detail, "%s%s", detail.len > 0 ? "\n" : "",
						 (char *) lfirst(dependentCell));
	}

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("cannot repair %s because the repair would not carry over"
					" objects attached to it", repair->qualifiedTableName),
			 errdetail("Remove these objects, repair the table, then recreate them:\n%s",
					   detail.data)));
}
