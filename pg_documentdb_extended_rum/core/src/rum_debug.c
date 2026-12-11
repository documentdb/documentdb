/*-------------------------------------------------------------------------
 *
 * rumdebug.c
 *	  utilities routines for the postgres inverted index access method.
 *
 * Portions Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 * Portions Copyright (c) 2015-2022, Postgres Professional
 * Portions Copyright (c) 1996-2016, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * These functions are supposed to be used in tandem with pageinspect to
 * be able to introspect and debug RUM index pages
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "access/rmgr.h"
#include "access/xlog.h"
#include "access/xlog_internal.h"
#include "access/xlogreader.h"
#include "access/xlogrecovery.h"
#include "access/xlogutils.h"
#include "miscadmin.h"
#include "storage/indexfsm.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/array.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "utils/jsonb.h"
#include "utils/numeric.h"
#include "utils/pg_lsn.h"
#include "funcapi.h"

#include "pg_documentdb_rum.h"
#include "pg_documentdb_rum_xlogprivate.h"

typedef struct RumPageGetEntriesContext
{
	RumState rumState;
	Page page;
} RumPageGetEntriesContext;

#if PG_VERSION_NUM >= 190000
typedef JsonbInState RumJsonbBuildState;
#else
typedef JsonbParseState *RumJsonbBuildState;
#endif

static Jsonb * GetResultJsonB(int count, char **keys, JsonbValue *values);
static JsonbValue * RumPushJsonbValue(RumJsonbBuildState *state,
									  JsonbIteratorToken token, JsonbValue *value);
static Page get_page_from_raw(bytea *raw_page);
static Jsonb * RumPrintEntryToJsonB(RumPageGetEntriesContext *context, uint64 counter);
static Jsonb * RumPrintDataPageLineToJsonB(Page page, uint64 counter);
static Datum documentdb_rum_get_meta_page_info_core(PG_FUNCTION_ARGS, Page meta_page);
static Datum documentdb_rum_page_get_stats_core(PG_FUNCTION_ARGS, Page page);
static Datum documentdb_rum_page_get_entries_core(PG_FUNCTION_ARGS, Oid indexOid,
												  Page (*getPageFunc)(FunctionCallInfo));
static Datum documentdb_rum_page_get_data_items_core(PG_FUNCTION_ARGS,
													 Page (*getPageFunc)(
														 FunctionCallInfo));
static Datum documentdb_rum_page_get_item_indexes_core(PG_FUNCTION_ARGS,
													   Page (*getPageFunc)(
														   FunctionCallInfo));

RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_get_meta_page_info);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_stats);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_entries);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_data_items);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_item_indexes);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_item_indexes_index);

RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_get_meta_page_info_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_stats_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_entries_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_page_get_data_items_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_get_wal_insert_descriptions);


/*
 * TODO: Replace this test-only WAL inspection helper with pg_walinspect when
 * it is available in the recovery test environment.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rum_get_wal_insert_descriptions)
{
	if (!superuser())
	{
		ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
						errmsg("must be superuser to inspect RUM WAL")));
	}

	XLogRecPtr startLsn = PG_GETARG_LSN(0);
	XLogRecPtr endLsn = PG_GETARG_LSN(1);
	XLogRecPtr availableLsn = RecoveryInProgress() ?
							  GetXLogReplayRecPtr(NULL) : GetFlushRecPtr(NULL);
	if (startLsn < XLOG_BLCKSZ || startLsn >= endLsn || endLsn > availableLsn)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("invalid WAL LSN range"),
						errdetail(
							"The range must be nonempty and within available WAL.")));
	}

#ifdef RUM_BUILT_IN_RMGR_MODE
	RmgrId rmgrId = RM_GIN_ID;
#else
	RmgrId rmgrId = RM_EXPERIMENTAL_ID;
#endif
	ArrayBuildState *descriptions = initArrayResult(TEXTOID, CurrentMemoryContext,
													false);
	StringInfoData description;
	initStringInfo(&description);

	ReadLocalXLogPageNoWaitPrivate privateData = { 0 };
	XLogReaderState *reader = XLogReaderAllocate(wal_segment_size, NULL,
												 XL_ROUTINE(
													 .page_read =
														 read_local_xlog_page_no_wait,
													 .segment_open = wal_segment_open,
													 .segment_close = wal_segment_close),
												 &privateData);
	if (reader == NULL)
	{
		ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
						errmsg("could not allocate a WAL reader")));
	}

	PG_TRY();
	{
		char *findErrorMessage = NULL;
#if PG_VERSION_NUM >= 190000
		XLogRecPtr nextRecord = XLogFindNextRecord(reader, startLsn, &findErrorMessage);
#else
		XLogRecPtr nextRecord = XLogFindNextRecord(reader, startLsn);
#endif
		if (XLogRecPtrIsInvalid(nextRecord))
		{
			ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
							errmsg("could not find a WAL record at or after %X/%X",
								   LSN_FORMAT_ARGS(startLsn)),
							findErrorMessage != NULL ?
							errdetail_internal("%s", findErrorMessage) : 0));
		}

		while (reader->EndRecPtr < endLsn)
		{
			char *errorMessage = NULL;
			CHECK_FOR_INTERRUPTS();
			if (XLogReadRecord(reader, &errorMessage) == NULL)
			{
				ereport(ERROR, (errcode(ERRCODE_DATA_CORRUPTED),
								errmsg("could not read WAL at %X/%X",
									   LSN_FORMAT_ARGS(reader->EndRecPtr)),
								errdetail_internal("%s", errorMessage != NULL ?
												   errorMessage :
												   "reached the end of available WAL")));
			}
			if (reader->EndRecPtr > endLsn)
			{
				break;
			}
			if (XLogRecGetRmid(reader) != rmgrId ||
				(XLogRecGetInfo(reader) & ~XLR_INFO_MASK) != XLOG_GIN_INSERT)
			{
				continue;
			}

			resetStringInfo(&description);
			GetRmgr(rmgrId).rm_desc(&description, reader);
			text *value = cstring_to_text(description.data);
			(void) accumArrayResult(descriptions, PointerGetDatum(value), false,
									TEXTOID, CurrentMemoryContext);
			pfree(value);
		}
	}
	PG_FINALLY();
	{
		XLogReaderFree(reader);
	}
	PG_END_TRY();

	pfree(description.data);
	PG_RETURN_DATUM(makeArrayResult(descriptions, CurrentMemoryContext));
}


static Page
LoadPageFromIndex(Oid indexOid, BlockNumber blkno)
{
	Relation indrel = index_open(indexOid, AccessShareLock);
	Buffer buffer = ReadBufferExtended(indrel, MAIN_FORKNUM, blkno,
									   RBM_NORMAL, NULL);
	LockBuffer(buffer, RUM_SHARE);
	Page meta_page = BufferGetPage(buffer);
	Page pageCopy = PageGetTempPageCopy(meta_page);

	UnlockReleaseBuffer(buffer);
	index_close(indrel, AccessShareLock);
	return pageCopy;
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_get_meta_page_info_index)
{
	Oid indexOid = PG_GETARG_OID(0);
	Page meta_page = LoadPageFromIndex(indexOid, RUM_METAPAGE_BLKNO);

	return documentdb_rum_get_meta_page_info_core(fcinfo, meta_page);
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_get_meta_page_info)
{
	bytea *page = PG_GETARG_BYTEA_P(0);

	Page meta_page = get_page_from_raw(page);
	return documentdb_rum_get_meta_page_info_core(fcinfo, meta_page);
}


static Datum
documentdb_rum_get_meta_page_info_core(PG_FUNCTION_ARGS, Page meta_page)
{
	RumMetaPageData *pageData = RumPageGetMeta(meta_page);
	int nargs = 6;
	char *args[6] = { 0 };
	JsonbValue values[6] = { 0 };

	if (pageData->rumVersion != RUM_CURRENT_VERSION)
	{
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("Invalid RUM version in metadata page"),
				 errdetail("Expected version %u, got %u.",
						   RUM_CURRENT_VERSION, pageData->rumVersion)));
	}

	args[0] = "totalPages";
	values[0].type = jbvNumeric;
	values[0].val.numeric = int64_to_numeric(pageData->nTotalPages);

	args[1] = "entryPages";
	values[1].type = jbvNumeric;
	values[1].val.numeric = int64_to_numeric(pageData->nEntryPages);

	args[2] = "dataPages";
	values[2].type = jbvNumeric;
	values[2].val.numeric = int64_to_numeric(pageData->nDataPages);

	args[3] = "entries";
	values[3].type = jbvNumeric;
	values[3].val.numeric = int64_to_numeric(pageData->nEntries);

	args[4] = "pendingHeapTuples";
	values[4].type = jbvNumeric;
	values[4].val.numeric = int64_to_numeric(pageData->nPendingHeapTuples);

	args[5] = "pendingHeapTuplesHex";
	if (pageData->nPendingHeapTuples != 0)
	{
		values[5].type = jbvString;
		values[5].val.string.len = snprintf(NULL, 0, "0x%lx", (unsigned
															   long) pageData->
											nPendingHeapTuples);
		values[5].val.string.val = palloc(values[5].val.string.len + 1);
		snprintf(values[5].val.string.val, values[5].val.string.len + 1, "0x%lx",
				 (unsigned long) pageData->nPendingHeapTuples);
	}
	else
	{
		values[5].type = jbvNull;
	}

	PG_RETURN_POINTER(GetResultJsonB(nargs, args, values));
}


inline static char *
RumPageFlagsToString(Page page)
{
	StringInfo flagsStr = makeStringInfo();
	char *separator = "";

	if (RumPageIsLeaf(page))
	{
		appendStringInfo(flagsStr, "%sLEAF", separator);
		separator = "|";
	}

	if (RumPageIsData(page))
	{
		appendStringInfo(flagsStr, "%sDATA", separator);
		separator = "|";
	}

	if (RumPageIsDeleted(page))
	{
		appendStringInfo(flagsStr, "%sDELETED", separator);
		separator = "|";
	}

	if (RumPageIsHalfDead(page))
	{
		appendStringInfo(flagsStr, "%sHALFDEAD", separator);
		separator = "|";
	}

	if (RumPageIsIncompleteSplit(page))
	{
		appendStringInfo(flagsStr, "%sINCOMPLETE_SPLIT", separator);
		separator = "|";
	}

	if (RumDataPageEntryIsDead(page))
	{
		appendStringInfo(flagsStr, "%sDATA_PAGE_ENTRY_DEAD", separator);
		separator = "|";
	}

	return flagsStr->data;
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_stats)
{
	bytea *raw_page = PG_GETARG_BYTEA_P(0);
	Page page = get_page_from_raw(raw_page);

	return documentdb_rum_page_get_stats_core(fcinfo, page);
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_stats_index)
{
	Oid indexOid = PG_GETARG_OID(0);
	uint32_t blkno = PG_GETARG_UINT32(1);
	Page statsPage = LoadPageFromIndex(indexOid, blkno);

	return documentdb_rum_page_get_stats_core(fcinfo, statsPage);
}


static Datum
documentdb_rum_page_get_stats_core(PG_FUNCTION_ARGS, Page page)
{
	char *flagsStr;
	int nargs = 6;
	char *args[6] = { 0 };
	JsonbValue values[6] = { 0 };

	if (PageIsNew(page))
	{
		/* If it's a void page, just treat it as a deleted page */
		RumInitPage(page, RUM_DELETED, BLCKSZ);
	}

	args[0] = "flags";
	values[0].type = jbvNumeric;
	values[0].val.numeric = int64_to_numeric(RumPageGetOpaque(page)->flags);


	flagsStr = RumPageFlagsToString(page);
	args[1] = "flagsStr";
	values[1].type = jbvString;
	values[1].val.string.len = strlen(flagsStr);
	values[1].val.string.val = flagsStr;

	args[2] = "leftLink";
	if (RumPageGetOpaque(page)->leftlink == InvalidBlockNumber)
	{
		values[2].type = jbvNull;
	}
	else
	{
		values[2].type = jbvNumeric;
		values[2].val.numeric = int64_to_numeric(RumPageGetOpaque(page)->leftlink);
	}

	args[3] = "rightLink";
	if (RumPageGetOpaque(page)->rightlink == InvalidBlockNumber)
	{
		values[3].type = jbvNull;
	}
	else
	{
		values[3].type = jbvNumeric;
		values[3].val.numeric = int64_to_numeric(RumPageGetOpaque(page)->rightlink);
	}

	if (RumPageIsData(page))
	{
		args[4] = "nEntries";
		values[4].type = jbvNumeric;
		values[4].val.numeric = int64_to_numeric(RumDataPageMaxOff(page));
	}
	else
	{
		args[4] = "nEntries";
		values[4].type = jbvNumeric;
		values[4].val.numeric = int64_to_numeric(PageGetMaxOffsetNumber(page));
	}

	args[5] = "cycleId";
	values[5].type = jbvNumeric;
	values[5].val.numeric = int64_to_numeric(RumPageGetOpaque(
												 page)->cycleId);

	PG_RETURN_POINTER(GetResultJsonB(nargs, args, values));
}


static Page
get_page_from_args(FunctionCallInfo fcinfo)
{
	return get_page_from_raw(PG_GETARG_BYTEA_P(0));
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_entries)
{
	Oid indexOid = PG_GETARG_OID(1);
	return documentdb_rum_page_get_entries_core(fcinfo, indexOid, get_page_from_args);
}


static Page
get_page_from_index_args(FunctionCallInfo fcinfo)
{
	Oid indexOid = PG_GETARG_OID(0);
	uint32_t blockNumber = PG_GETARG_UINT32(1);
	return LoadPageFromIndex(indexOid, blockNumber);
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_entries_index)
{
	Oid indexOid = PG_GETARG_OID(0);
	return documentdb_rum_page_get_entries_core(fcinfo, indexOid,
												get_page_from_index_args);
}


static Datum
documentdb_rum_page_get_entries_core(PG_FUNCTION_ARGS, Oid indexOid, Page (*getPageFunc)(
										 FunctionCallInfo))
{
	FuncCallContext *fctx;
	RumPageGetEntriesContext *context;
	if (SRF_IS_FIRSTCALL())
	{
		Relation indexRelation;
		MemoryContext mctx;

		fctx = SRF_FIRSTCALL_INIT();

		mctx = MemoryContextSwitchTo(fctx->multi_call_memory_ctx);
		context = palloc0(sizeof(RumPageGetEntriesContext));
		context->page = getPageFunc(fcinfo);
		indexRelation = index_open(indexOid, AccessShareLock);
		initRumState(&context->rumState, indexRelation);
		RelationClose(indexRelation);
		MemoryContextSwitchTo(mctx);

		if (RumPageIsData(context->page) || RumPageIsDeleted(context->page))
		{
			ereport(WARNING, (errmsg("Cannot yet enumerate data or deleted pages")));
			PG_RETURN_NULL();
		}

		fctx->max_calls = PageGetMaxOffsetNumber(context->page);
		fctx->user_fctx = context;
	}

	fctx = SRF_PERCALL_SETUP();
	context = (RumPageGetEntriesContext *) fctx->user_fctx;
	if (fctx->call_cntr < fctx->max_calls)
	{
		Jsonb *result = RumPrintEntryToJsonB(context, fctx->call_cntr);
		SRF_RETURN_NEXT(fctx, PointerGetDatum(result));
	}

	SRF_RETURN_DONE(fctx);

	PG_RETURN_NULL();
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_data_items_index)
{
	return documentdb_rum_page_get_data_items_core(fcinfo, get_page_from_index_args);
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_data_items)
{
	return documentdb_rum_page_get_data_items_core(fcinfo, get_page_from_args);
}

static Datum
documentdb_rum_page_get_data_items_core(PG_FUNCTION_ARGS, Page (*getPageFunc)(
											FunctionCallInfo))
{
	FuncCallContext *fctx;
	Page page;
	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext mctx;

		fctx = SRF_FIRSTCALL_INIT();

		mctx = MemoryContextSwitchTo(fctx->multi_call_memory_ctx);
		page = getPageFunc(fcinfo);
		MemoryContextSwitchTo(mctx);

		if (!RumPageIsData(page) || RumPageIsDeleted(page))
		{
			ereport(WARNING, (errmsg("Cannot yet enumerate deleted pages")));
			PG_RETURN_NULL();
		}

		/* data pages use offset 0 to print the right bound */
		fctx->max_calls = RumDataPageMaxOff(page) + 1;
		fctx->user_fctx = page;
	}

	fctx = SRF_PERCALL_SETUP();
	page = (Page) fctx->user_fctx;
	if (fctx->call_cntr < fctx->max_calls)
	{
		Jsonb *result = RumPrintDataPageLineToJsonB(page, fctx->call_cntr);
		SRF_RETURN_NEXT(fctx, PointerGetDatum(result));
	}

	SRF_RETURN_DONE(fctx);
	PG_RETURN_NULL();
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_item_indexes)
{
	return documentdb_rum_page_get_item_indexes_core(fcinfo, get_page_from_args);
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_page_get_item_indexes_index)
{
	/* ReadBufferExtended interprets InvalidBlockNumber as a request to extend. */
	if (PG_GETARG_INT32(1) < 0)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("checkpoint block number must not be negative")));
	}

	return documentdb_rum_page_get_item_indexes_core(fcinfo, get_page_from_index_args);
}


static Datum
documentdb_rum_page_get_item_indexes_core(PG_FUNCTION_ARGS,
										  Page (*getPageFunc)(FunctionCallInfo))
{
	FuncCallContext *fctx;
	if (SRF_IS_FIRSTCALL())
	{
		fctx = SRF_FIRSTCALL_INIT();
		MemoryContext oldContext = MemoryContextSwitchTo(fctx->multi_call_memory_ctx);
		Page page = getPageFunc(fcinfo);
		MemoryContextSwitchTo(oldContext);
		PageHeader header = (PageHeader) page;

		if (PageIsNew(page) ||
			header->pd_special != BLCKSZ - MAXALIGN(sizeof(RumPageOpaqueData)) ||
			header->pd_lower < SizeOfPageHeaderData ||
			header->pd_lower > header->pd_upper ||
			header->pd_upper > header->pd_special)
		{
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("invalid RUM page header")));
		}

		if (!RumPageIsData(page) || !RumPageIsLeaf(page) || RumPageIsDeleted(page))
		{
			ereport(WARNING,
					(errmsg(
						 "checkpoint inspection requires a live posting-tree leaf page")));
			SRF_RETURN_DONE(fctx);
		}

		fctx->user_fctx = page;
		fctx->max_calls = RumDataLeafIndexCount;
	}

	fctx = SRF_PERCALL_SETUP();
	if (fctx->call_cntr < fctx->max_calls)
	{
		Page page = (Page) fctx->user_fctx;
		RumDataLeafItemIndex *entry = RumPageGetIndexes(page) + fctx->call_cntr;
		bool valid = entry->offsetNumer != InvalidOffsetNumber;
		char *keys[] = {
			"checkpoint", "valid", "predecessorTid", "offsetNumber",
			"pageOffset"
		};
		JsonbValue values[5] = { 0 };
		char predecessor[64];

		values[0].type = jbvNumeric;
		values[0].val.numeric = int64_to_numeric(fctx->call_cntr + 1);
		values[1].type = jbvBool;
		values[1].val.boolean = valid;
		values[2].type = jbvNull;
		values[3].type = jbvNumeric;
		values[3].val.numeric = int64_to_numeric(entry->offsetNumer);
		values[4].type = jbvNull;
		if (valid)
		{
			/* Report the stored iptr, including alternative-order flag bits. */
			snprintf(predecessor, sizeof(predecessor), "(%u,%u)",
					 RumItemPointerGetBlockNumber(&entry->iptr),
					 RumItemPointerGetOffsetNumber(&entry->iptr));
			values[2].type = jbvString;
			values[2].val.string.val = predecessor;
			values[2].val.string.len = strlen(predecessor);
			values[4].type = jbvNumeric;
			values[4].val.numeric = int64_to_numeric(entry->pageOffset);
		}

		SRF_RETURN_NEXT(fctx, PointerGetDatum(GetResultJsonB(5, keys, values)));
	}

	SRF_RETURN_DONE(fctx);
}


static Jsonb *
GetResultJsonB(int count, char **keys, JsonbValue *values)
{
	int i = 0;
	RumJsonbBuildState state = { 0 };
	JsonbValue *res;

	(void) RumPushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);

	for (i = 0; i < count; i++)
	{
		JsonbValue key;
		key.type = jbvString;
		key.val.string.val = keys[i];
		key.val.string.len = strlen(keys[i]);
		(void) RumPushJsonbValue(&state, WJB_KEY, &key);
		(void) RumPushJsonbValue(&state, WJB_VALUE, &values[i]);
	}

	res = RumPushJsonbValue(&state, WJB_END_OBJECT, NULL);

	return JsonbValueToJsonb(res);
}


static JsonbValue *
RumPushJsonbValue(RumJsonbBuildState *state, JsonbIteratorToken token,
				  JsonbValue *value)
{
#if PG_VERSION_NUM >= 190000
	pushJsonbValue(state, token, value);
	return state->result;
#else
	return pushJsonbValue(state, token, value);
#endif
}


static Page
get_page_from_raw(bytea *raw_page)
{
	Page page;
	int raw_page_size;

	raw_page_size = VARSIZE_ANY_EXHDR(raw_page);

	if (raw_page_size != BLCKSZ)
	{
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid page size"),
				 errdetail("Expected %d bytes, got %d.",
						   BLCKSZ, raw_page_size)));
	}

	page = palloc(raw_page_size);

	memcpy(page, VARDATA_ANY(raw_page), raw_page_size);
	return page;
}


static Jsonb *
RumPrintEntryToJsonB(RumPageGetEntriesContext *context, uint64 counter)
{
	OffsetNumber offset = (OffsetNumber) (counter + 1);
	int nargs = 10;
	char *args[10] = { 0 };
	JsonbValue values[10] = { 0 };
	IndexTuple tuple;
	Datum indexDatum, entryCstringDatum;
	RumNullCategory category;
	int entryAttrNumber;
	Page page = context->page;

	char *ptr, *dump, *datacstring, *firstEntryCString;
	Size dlen;
	int off;
	Oid typeOutputFunction;
	bool typIsVarlena;
	char itemPointerToString[128] = { 0 };
	Assert(counter < PageGetMaxOffsetNumber(page));

	ItemId itemId = PageGetItemId(page, offset);
	tuple = (IndexTuple) PageGetItem(page, PageGetItemId(page, offset));

	args[0] = "offset";
	values[0].type = jbvNumeric;
	values[0].val.numeric = int64_to_numeric(offset);

	sprintf(itemPointerToString, "(%u,%d)",
			((uint32_t) tuple->t_tid.ip_blkid.bi_hi << 16) | tuple->t_tid.ip_blkid.bi_lo,
			tuple->t_tid.ip_posid);
	args[1] = "tupleTid";
	values[1].type = jbvString;
	values[1].val.string.len = strlen(itemPointerToString);
	values[1].val.string.val = itemPointerToString;

	args[2] = "entryType";
	values[2].type = jbvString;
	if (RumPageIsLeaf(page))
	{
		values[2].val.string.val = RumIsPostingTree(tuple) ? "postingTree" :
								   "postingList";
		values[2].val.string.len = strlen(values[2].val.string.val);
	}
	else
	{
		values[2].val.string.val = "internal";
		values[2].val.string.len = strlen(values[2].val.string.val);
	}

	args[3] = "numPostings";
	values[3].type = jbvNumeric;

	if (RumIsPostingTree(tuple))
	{
		values[3].val.numeric = int64_to_numeric(-1);
	}
	else
	{
		values[3].val.numeric = int64_to_numeric(RumGetNPosting(tuple));
	}

	ptr = (char *) tuple + IndexInfoFindDataOffset(tuple->t_info);
	dlen = IndexTupleSize(tuple) - IndexInfoFindDataOffset(tuple->t_info);

	args[4] = "data";
	values[4].type = jbvString;

	dump = palloc0(dlen * 3 + 1);
	datacstring = dump;
	for (off = 0; off < dlen; off++)
	{
		sprintf(dump, "%02x", *(ptr + off) & 0xff);
		dump += 2;
	}

	entryAttrNumber = rumtuple_get_attrnum(&context->rumState, tuple);
	indexDatum = rumtuple_get_key(&context->rumState, tuple, &category);

	if (category == RUM_CAT_NORM_KEY)
	{
		getTypeOutputInfo(TupleDescAttr(context->rumState.origTupdesc,
										entryAttrNumber - 1)->atttypid,
						  &typeOutputFunction, &typIsVarlena);
		entryCstringDatum = OidFunctionCall1(typeOutputFunction, indexDatum);
		firstEntryCString = DatumGetCString(entryCstringDatum);
	}
	else
	{
		firstEntryCString = "";
	}

	values[4].val.string.len = dlen * 2;
	values[4].val.string.val = datacstring;

	args[5] = "firstTids";
	values[5].type = jbvNull;
	if (!RumIsPostingTree(tuple) && RumGetNPosting(tuple) > 0)
	{
		RumItem item;
		StringInfo s = makeStringInfo();
		ptr = RumGetPosting(tuple);

		ItemPointerSetMin(&item.iptr);
		for (off = 0; off < RumGetNPosting(tuple) && off < 5; off++)
		{
			ptr = rumDataPageLeafReadItemPointer(ptr, &item.iptr, &item.addInfoIsNull);
			appendStringInfo(s, "(%u,%d),",
							 ((uint32_t) item.iptr.ip_blkid.bi_hi << 16) |
							 item.iptr.ip_blkid.bi_lo,
							 item.iptr.ip_posid);
		}
		values[5].type = jbvString;
		values[5].val.string.len = strlen(s->data);
		values[5].val.string.val = s->data;
	}

	args[6] = "firstEntry";
	values[6].type = jbvString;
	values[6].val.string.len = strlen(firstEntryCString);
	values[6].val.string.val = firstEntryCString;

	args[7] = "entryFlags";
	values[7].type = jbvNumeric;
	values[7].val.numeric = int64_to_numeric(itemId->lp_flags);

	args[8] = "attrNumber";
	values[8].type = jbvNumeric;
	values[8].val.numeric = int64_to_numeric(entryAttrNumber);

	if (!RumPageIsLeaf(page))
	{
		args[9] = "childBlock";
		values[9].type = jbvNumeric;
		values[9].val.numeric = int64_to_numeric(RumGetDownlink(tuple));
	}
	else
	{
		args[9] = "childBlock";
		values[9].type = jbvNull;
	}

	return GetResultJsonB(nargs, args, values);
}


static Jsonb *
RumPrintDataPageLineToJsonB(Page page, uint64 counter)
{
	OffsetNumber offset = (OffsetNumber) counter;
	int nargs = 2;
	char *args[6] = { 0 };
	JsonbValue values[6] = { 0 };
	RumItem item;
	BlockNumber childBlock = InvalidBlockNumber;

	int off;
	char itemPointerToString[128] = { 0 };

	args[0] = "offset";
	values[0].type = jbvNumeric;
	values[0].val.numeric = int64_to_numeric(offset);

	if (offset == 0)
	{
		item = *RumDataPageGetRightBound(page);
	}
	else if (RumPageIsLeaf(page))
	{
		char *ptr = RumDataPageGetData(page);
		RumItemSetMin(&item);

		/* Enumerate until the requested offset */
		for (off = FirstOffsetNumber; off <= offset; off++)
		{
			ptr = rumDataPageLeafReadItemPointer(ptr, &item.iptr,
												 &item.addInfoIsNull);
		}
	}
	else
	{
		/* Intermediate data page */
		RumPostingItem *pitem = (RumPostingItem *) RumDataPageGetItem(page, offset);
		item = pitem->item;
		childBlock = BlockIdGetBlockNumber(&pitem->child_blkno);
	}

	args[1] = "itemTid";
	sprintf(itemPointerToString, "(%u,%d)",
			((uint32_t) item.iptr.ip_blkid.bi_hi << 16) | item.iptr.ip_blkid.bi_lo,
			item.iptr.ip_posid);
	values[1].type = jbvString;
	values[1].val.string.len = strlen(itemPointerToString);
	values[1].val.string.val = itemPointerToString;

	if (childBlock != InvalidBlockNumber)
	{
		args[2] = "childBlock";
		values[2].type = jbvNumeric;
		values[2].val.numeric = int64_to_numeric(childBlock);
		nargs++;
	}

	return GetResultJsonB(nargs, args, values);
}
