/* Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 */

#include <postgres.h>
#include <fmgr.h>

#include "api_hooks.h"
#include "io/bson_core.h"
#include "io/bsonvalue_utils.h"
#include "commands/diagnostic_commands.h"
#include "commands/parse_error.h"
#include "utils/documentdb_errors.h"
#include "utils/timestamp.h"
#include "utils/version_utils.h"

typedef struct ServerStatusIdentityField
{
	const char *name;
	bson_type_t type;
} ServerStatusIdentityField;

typedef struct ServerStatusSection
{
	const char *name;
	void (*write)(pgbson_writer *writer);
	bool enabledByDefault;
} ServerStatusSection;

static int CompareIdentityFieldNames(const void *key, const void *entry);
static int CompareSectionNames(const void *key, const void *entry);
static void WriteAsserts(pgbson_writer *writer);
static void WriteConnections(pgbson_writer *writer);
static void WriteDocumentDB(pgbson_writer *writer);
static void WriteExtraInfo(pgbson_writer *writer);
static void WriteGlobalLock(pgbson_writer *writer);
static void WriteLogicalSessionRecordCache(pgbson_writer *writer);
static void WriteMem(pgbson_writer *writer);
static void WriteNetwork(pgbson_writer *writer);
static void WriteOpCounters(pgbson_writer *writer);
static void WriteStorageEngine(pgbson_writer *writer);
static void WriteTransactions(pgbson_writer *writer);
static void WriteCatalogStats(pgbson_writer *writer);

/* Gateway-owned identity fields, sorted by name for bsearch. */
static const ServerStatusIdentityField IdentityFields[] = {
	{ "host", BSON_TYPE_UTF8 },
	{ "pid", BSON_TYPE_INT64 },
	{ "uptime", BSON_TYPE_DOUBLE },
	{ "uptimeEstimate", BSON_TYPE_INT64 },
	{ "uptimeMillis", BSON_TYPE_INT64 },
	{ "version", BSON_TYPE_UTF8 },
};

/* Keep sorted by name for bsearch. */
static const ServerStatusSection Sections[] = {
	{ "asserts", WriteAsserts, true },
	{ "catalogStats", WriteCatalogStats, true },
	{ "connections", WriteConnections, true },
	{ "documentdb", WriteDocumentDB, false },
	{ "extra_info", WriteExtraInfo, true },
	{ "globalLock", WriteGlobalLock, true },
	{ "locks", NULL, true },
	{ "logicalSessionRecordCache", WriteLogicalSessionRecordCache, true },
	{ "mem", WriteMem, true },
	{ "metrics", NULL, true },
	{ "mirroredReads", NULL, false },
	{ "network", WriteNetwork, true },
	{ "opcounters", WriteOpCounters, true },
	{ "opcountersRepl", WriteOpCounters, true },
	{ "storageEngine", WriteStorageEngine, true },
	{ "transactions", WriteTransactions, true },
};

PG_FUNCTION_INFO_V1(command_server_status);

Datum
command_server_status(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
	{
		ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
						errmsg(
							"serverStatus requires a specification and additionalInfo")));
	}

	pgbson *spec = PG_GETARG_PGBSON(0);
	pgbson *additionalInfo = PG_GETARG_PGBSON(1);
	bson_value_t identity[lengthof(IdentityFields)] = { 0 };
	bson_iter_t iter;
	PgbsonInitIterator(additionalInfo, &iter);
	while (bson_iter_next(&iter))
	{
		const char *name = bson_iter_key(&iter);
		const ServerStatusIdentityField *field = bsearch(
			name, IdentityFields, lengthof(IdentityFields), sizeof(IdentityFields[0]),
			CompareIdentityFieldNames);
		if (field == NULL)
		{
			continue;
		}

		size_t fieldIndex = field - IdentityFields;
		EnsureTopLevelFieldType(name, &iter, field->type);
		if (identity[fieldIndex].value_type != BSON_TYPE_EOD)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("additionalInfo field '%s' must occur only once",
								   name)));
		}
		identity[fieldIndex] = *bson_iter_value(&iter);
	}

	pgbson_writer writer;
	PgbsonWriterInit(&writer);
	for (uint32 i = 0; i < lengthof(IdentityFields); i++)
	{
		if (identity[i].value_type == BSON_TYPE_EOD)
		{
			ereport(ERROR, (errcode(ERRCODE_DOCUMENTDB_BADVALUE),
							errmsg("additionalInfo requires field '%s'",
								   IdentityFields[i].name)));
		}
		PgbsonWriterAppendValue(&writer, IdentityFields[i].name, -1, &identity[i]);
	}
	PgbsonWriterAppendUtf8(&writer, "process", -1, "mongod");

	/* Report execution time rather than a timestamp captured before dispatch. */
	PgbsonWriterAppendDateTime(&writer, "localTime", -1, GetCurrentTimestamp());

	bool sectionEnabled[lengthof(Sections)];
	for (uint32 i = 0; i < lengthof(Sections); i++)
	{
		sectionEnabled[i] = Sections[i].enabledByDefault;
	}

	PgbsonInitIterator(spec, &iter);
	while (bson_iter_next(&iter))
	{
		const char *name = bson_iter_key(&iter);
		bool enabled = BsonValueAsBool(bson_iter_value(&iter));
		const ServerStatusSection *section = bsearch(
			name, Sections, lengthof(Sections), sizeof(Sections[0]), CompareSectionNames);
		if (section == NULL)
		{
			continue;
		}

		size_t sectionIndex = section - Sections;

		/* Default-on sections honor any exclusion; opt-ins use the last toggle. */
		sectionEnabled[sectionIndex] = section->enabledByDefault ?
									   sectionEnabled[sectionIndex] && enabled :
									   enabled;
	}

	for (uint32 i = 0; i < lengthof(Sections); i++)
	{
		if (!sectionEnabled[i])
		{
			continue;
		}

		pgbson_writer sectionWriter;
		PgbsonWriterStartDocument(&writer, Sections[i].name, -1, &sectionWriter);
		if (Sections[i].write != NULL)
		{
			Sections[i].write(&sectionWriter);
		}
		PgbsonWriterEndDocument(&writer, &sectionWriter);
	}
	PgbsonWriterAppendDouble(&writer, "ok", 2, 1.0);
	PG_RETURN_POINTER(PgbsonWriterGetPgbson(&writer));
}


static int
CompareIdentityFieldNames(const void *key, const void *entry)
{
	const char *name = key;
	const ServerStatusIdentityField *field = entry;
	return strcmp(name, field->name);
}


static int
CompareSectionNames(const void *key, const void *entry)
{
	const char *name = key;
	const ServerStatusSection *section = entry;
	return strcmp(name, section->name);
}


static void
WriteAsserts(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "regular", -1, 0);
	PgbsonWriterAppendInt64(writer, "warning", -1, 0);
	PgbsonWriterAppendInt64(writer, "msg", -1, 0);
	PgbsonWriterAppendInt64(writer, "user", -1, 0);
	PgbsonWriterAppendInt64(writer, "rollovers", -1, 0);
}


static void
WriteConnections(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "current", -1, 1);
	PgbsonWriterAppendInt64(writer, "available", -1, 1000000);
	PgbsonWriterAppendInt64(writer, "totalCreated", -1, 1);
	PgbsonWriterAppendInt64(writer, "active", -1, 1);
}


static void
WriteDocumentDB(pgbson_writer *writer)
{
	PgbsonWriterAppendUtf8(writer, "binaryVersion", -1, GetDocumentDBBinaryVersion());
	AppendDocumentDBServerStatus(writer);
}


static void
WriteExtraInfo(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "page_faults", -1, 0);
}


static void
WriteGlobalLock(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "totalTime", -1, 0);

	pgbson_writer currentQueueWriter;
	PgbsonWriterStartDocument(writer, "currentQueue", -1, &currentQueueWriter);
	PgbsonWriterAppendInt64(&currentQueueWriter, "total", -1, 0);
	PgbsonWriterAppendInt64(&currentQueueWriter, "readers", -1, 0);
	PgbsonWriterAppendInt64(&currentQueueWriter, "writers", -1, 0);
	PgbsonWriterEndDocument(writer, &currentQueueWriter);

	pgbson_writer activeClientsWriter;
	PgbsonWriterStartDocument(writer, "activeClients", -1, &activeClientsWriter);
	PgbsonWriterAppendInt64(&activeClientsWriter, "total", -1, 0);
	PgbsonWriterAppendInt64(&activeClientsWriter, "readers", -1, 0);
	PgbsonWriterAppendInt64(&activeClientsWriter, "writers", -1, 0);
	PgbsonWriterEndDocument(writer, &activeClientsWriter);
}


static void
WriteLogicalSessionRecordCache(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "activeSessionsCount", -1, 0);
	PgbsonWriterAppendInt64(writer, "sessionsCollectionJobCount", -1, 0);
}


static void
WriteMem(pgbson_writer *writer)
{
	const bool supported = true;
	PgbsonWriterAppendInt64(writer, "bits", -1, 64);
	PgbsonWriterAppendInt64(writer, "resident", -1, 1);
	PgbsonWriterAppendInt64(writer, "virtual", -1, 1);
	PgbsonWriterAppendBool(writer, "supported", -1, supported);
}


static void
WriteNetwork(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "bytesIn", -1, 0);
	PgbsonWriterAppendInt64(writer, "bytesOut", -1, 0);
	PgbsonWriterAppendInt64(writer, "numRequests", -1, 0);
}


static void
WriteOpCounters(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "insert", -1, 0);
	PgbsonWriterAppendInt64(writer, "query", -1, 0);
	PgbsonWriterAppendInt64(writer, "update", -1, 0);
	PgbsonWriterAppendInt64(writer, "delete", -1, 0);
	PgbsonWriterAppendInt64(writer, "getmore", -1, 0);
	PgbsonWriterAppendInt64(writer, "command", -1, 0);
}


static void
WriteStorageEngine(pgbson_writer *writer)
{
	const bool persistent = true;
	const bool supportsCommittedReads = true;
	PgbsonWriterAppendUtf8(writer, "name", -1, "documentdb");
	PgbsonWriterAppendBool(writer, "persistent", -1, persistent);
	PgbsonWriterAppendBool(writer, "supportsCommittedReads", -1, supportsCommittedReads);
}


static void
WriteTransactions(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "retriedCommandsCount", -1, 0);
	PgbsonWriterAppendInt64(writer, "retriedStatementsCount", -1, 0);
	PgbsonWriterAppendInt64(writer, "transactionsCollectionWriteCount", -1, 0);
}


static void
WriteCatalogStats(pgbson_writer *writer)
{
	PgbsonWriterAppendInt64(writer, "collections", -1, 0);
	PgbsonWriterAppendInt64(writer, "capped", -1, 0);
	PgbsonWriterAppendInt64(writer, "views", -1, 0);
	PgbsonWriterAppendInt64(writer, "timeseries", -1, 0);
	PgbsonWriterAppendInt64(writer, "internalCollections", -1, 0);
	PgbsonWriterAppendInt64(writer, "internalViews", -1, 0);
}
