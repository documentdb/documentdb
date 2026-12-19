/*-------------------------------------------------------------------------
 *
 * rumutil.c
 *	  utilities routines for the postgres inverted index access method.
 *
 * Portions Copyright (c) Microsoft Corporation.  All rights reserved.
 * Portions Copyright (c) 2015-2022, Postgres Professional
 * Portions Copyright (c) 1996-2016, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "access/reloptions.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_type.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "storage/indexfsm.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "commands/progress.h"
#include "commands/vacuum.h"

#include "pg_documentdb_rum.h"

/* Kind of relation optioms for rum index */
static relopt_kind rum_relopt_kind;

RMGR_PG_FUNCTION_INFO_V1(documentdb_rumhandler);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_get_index_stats);
static char * rumbuildphasename(int64 phasenum);
#ifdef DOCUMENTDB_HAVE_AMCOMPAREDATUMS
static bool rumcomparedatums(Relation index, IndexInfo *indexInfo, int attnum,
							 Oid typid, int16 typlen, bool typbyval,
							 Datum oldValue, Datum newValue);
#endif


/*
 * RUM handler function: return IndexAmRoutine with access method parameters
 * and callbacks.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rumhandler)
{
	IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

	amroutine->amstrategies = 0;
	amroutine->amsupport = RUMNProcs;
	amroutine->amcanorder = false;
	amroutine->amcanorderbyop = true;
	amroutine->amcanbackward = false;
	amroutine->amcanunique = false;
	amroutine->amcanmulticol = true;
	amroutine->amoptionalkey = true;
	amroutine->amsearcharray = false;
	amroutine->amsearchnulls = false;
	amroutine->amstorage = true;
	amroutine->amclusterable = false;
	amroutine->ampredlocks = true;

	/* Since not every rum index can support this
	 * Set this to false. Specific indexes can override
	 * it in the planner as needed.
	 * TODO: After more confidence is built up, we can enable this more
	 * globally.
	 */
	amroutine->amcanparallel = false;

#if PG_VERSION_NUM >= 170000
	amroutine->amcanbuildparallel = true;
#endif
	amroutine->amkeytype = InvalidOid;
	amroutine->amusemaintenanceworkmem = true;
	amroutine->amparallelvacuumoptions =
		VACUUM_OPTION_PARALLEL_BULKDEL | VACUUM_OPTION_PARALLEL_CLEANUP;
	amroutine->ambuild = rumbuild;
	amroutine->ambuildempty = rumbuildempty;
	amroutine->aminsert = ruminsert;
	amroutine->ambulkdelete = rumbulkdelete;
	amroutine->amvacuumcleanup = rumvacuumcleanup;
	amroutine->amcanreturn = NULL;
	amroutine->amcostestimate = documentdb_rum_costestimate;
	amroutine->amoptions = documentdb_rumoptions;
	amroutine->amproperty = rumproperty;
	amroutine->amvalidate = rumvalidate;
	amroutine->ambeginscan = rumbeginscan;
	amroutine->amrescan = rumrescan;
	amroutine->amgettuple = rumgettuple;
	amroutine->amgetbitmap = rumgetbitmap;
	amroutine->amendscan = rumendscan;
	amroutine->ambuildphasename = rumbuildphasename;
	amroutine->ammarkpos = NULL;
	amroutine->amrestrpos = NULL;
	amroutine->amestimateparallelscan = rumestimateparallelscan;
	amroutine->aminitparallelscan = ruminitparallelscan;
	amroutine->amparallelrescan = rumparallelrescan;

	/* Allow operator classes to define custom opclass-options */
	amroutine->amoptsprocnum = RUM_INDEX_CONFIG_PROC;

#ifdef DOCUMENTDB_HAVE_AMCOMPAREDATUMS
	amroutine->amcomparedatums = rumcomparedatums;
#endif

	PG_RETURN_POINTER(amroutine);
}


#ifdef DOCUMENTDB_HAVE_AMCOMPAREDATUMS

/*
 * rumcomparedatums -- would newValue give the same index entries as oldValue?
 *
 * PostgreSQL calls this during UPDATE, for an index column whose value
 * changed, to decide whether the update can be heap-only (HOT): if every
 * index says its entries would be the same, none gets new entries and the
 * new row version is reached through the old ones.  Returning false is
 * always safe.
 *
 * A RUM index stores, for each row, the keys the operator class extracts
 * from the value, and scans see the row only through them, so the entries
 * are the same if the keys are the same as RUM compares them (keys equal
 * under the compare function share one entry).  For DocumentDB, the keys
 * are the terms for the paths the index covers, so an update that leaves
 * those paths alone gives the same keys.  That holds for DocumentDB's
 * index-only scans too: they rebuild the document from the stored key,
 * which rows whose keys compare equal already share.
 *
 * The entries depend only on the value, so typid, typlen and typbyval are
 * not needed: the operator class reads the value itself.
 *
 * Be conservative where a RUM entry holds more than its key: per-item
 * additional information (text indexes store positions), and columns
 * attached to or added to other columns.  And an update must not set
 * opclass metadata bits (such as a composite index's multi-key paths) that
 * insertion would have recorded in the metapage: the old value's insertion
 * recorded its own bits, so the new value's bits must be among them.
 *
 * An exclusion constraint's index (DocumentDB's unique indexes) is answered
 * like any other: the answer is only about the entries.  With the form of
 * the API this is built for (see Makefile.global), the server itself checks
 * an immediate constraint against the new values after an update that
 * keeps its index's entries, and does not ask about a deferrable one's.
 */
static bool
rumcomparedatums(Relation index, IndexInfo *indexInfo, int attnum,
				 Oid typid, int16 typlen, bool typbyval,
				 Datum oldValue, Datum newValue)
{
	RumState *rumstate = (RumState *) indexInfo->ii_AmCache;
	Datum *oldEntries, *newEntries;
	RumNullCategory *oldCategories, *newCategories;
	Datum *oldAddInfo, *newAddInfo;
	bool *oldAddInfoIsNull, *newAddInfoIsNull;
	int32 noldEntries = 0, nnewEntries = 0;
	uint64_t oldMetadata = 0, newMetadata = 0;

	/* The same cache ruminsert() builds, for the same statement */
	if (rumstate == NULL)
	{
		MemoryContext oldCtx;

		rumValidateIndexVersion(index);
		oldCtx = MemoryContextSwitchTo(indexInfo->ii_Context);
		rumstate = palloc_object(RumState);
		initRumState(rumstate, index);
		indexInfo->ii_AmCache = rumstate;
		MemoryContextSwitchTo(oldCtx);
	}

	if (AttributeNumberIsValid(rumstate->attrnAttachColumn) ||
		AttributeNumberIsValid(rumstate->attrnAddToColumn) ||
		OidIsValid(rumstate->rumConfig[attnum - 1].addInfoTypeOid))
	{
		return false;
	}

	oldEntries = rumExtractEntries(rumstate, (OffsetNumber) attnum,
								   oldValue, false, &noldEntries,
								   &oldCategories, &oldAddInfo,
								   &oldAddInfoIsNull, &oldMetadata);
	newEntries = rumExtractEntries(rumstate, (OffsetNumber) attnum,
								   newValue, false, &nnewEntries,
								   &newCategories, &newAddInfo,
								   &newAddInfoIsNull, &newMetadata);

	if ((newMetadata & ~oldMetadata) != 0 || noldEntries != nnewEntries)
	{
		return false;
	}

	for (int32 i = 0; i < noldEntries; i++)
	{
		if (rumCompareEntries(rumstate, (OffsetNumber) attnum,
							  oldEntries[i], oldCategories[i],
							  newEntries[i], newCategories[i]) != 0)
		{
			return false;
		}
	}

	return true;
}


#endif


/*
 * initRumState: fill in an empty RumState struct to describe the index
 *
 * Note: assorted subsidiary data is allocated in the CurrentMemoryContext.
 */
void
initRumState(RumState *state, Relation index)
{
	TupleDesc origTupdesc = RelationGetDescr(index);
	int i;

	MemSet(state, 0, sizeof(RumState));

	state->index = index;
	state->isBuild = false;
	state->oneCol = (origTupdesc->natts == 1) ? true : false;
	state->origTupdesc = origTupdesc;

	state->attrnAttachColumn = InvalidAttrNumber;
	state->attrnAddToColumn = InvalidAttrNumber;
	state->fillFactor = RumDefaultPageFillFactor;
	state->enableOpClassMetadataStorage = false;
	if (index->rd_options)
	{
		RumOptions *options = (RumOptions *) index->rd_options;

		if (options->attachColumn > 0)
		{
			char *colname = (char *) options + options->attachColumn;
			AttrNumber attrnOrderByHeapColumn;

			attrnOrderByHeapColumn = get_attnum(index->rd_index->indrelid, colname);

			if (!AttributeNumberIsValid(attrnOrderByHeapColumn))
			{
				elog(ERROR, "attribute \"%s\" is not found in table", colname);
			}

			state->attrnAttachColumn = get_attnum(index->rd_id, colname);

			if (!AttributeNumberIsValid(state->attrnAttachColumn))
			{
				elog(ERROR, "attribute \"%s\" is not found in index", colname);
			}
		}

		if (options->addToColumn > 0)
		{
			char *colname = (char *) options + options->addToColumn;
			AttrNumber attrnAddToHeapColumn;

			attrnAddToHeapColumn = get_attnum(index->rd_index->indrelid, colname);

			if (!AttributeNumberIsValid(attrnAddToHeapColumn))
			{
				elog(ERROR, "attribute \"%s\" is not found in table", colname);
			}

			state->attrnAddToColumn = get_attnum(index->rd_id, colname);

			if (!AttributeNumberIsValid(state->attrnAddToColumn))
			{
				elog(ERROR, "attribute \"%s\" is not found in index", colname);
			}

			if (state->attrnAddToColumn == state->attrnAttachColumn)
			{
				elog(ERROR, "column \"%s\" and attached column cannot be the same",
					 colname);
			}
		}

		if (AttributeNumberIsValid(state->attrnAttachColumn) ||
			AttributeNumberIsValid(state->attrnAddToColumn))
		{
			if (!(AttributeNumberIsValid(state->attrnAttachColumn) &&
				  AttributeNumberIsValid(state->attrnAddToColumn)))
			{
				elog(ERROR, "AddTo and OrderBy columns should be defined both");
			}
		}

		if (options->useAlternativeOrder)
		{
			if (!(AttributeNumberIsValid(state->attrnAttachColumn) &&
				  AttributeNumberIsValid(state->attrnAddToColumn)))
			{
				elog(ERROR,
					 "to use alternative ordering AddTo and OrderBy should be defined");
			}

			state->useAlternativeOrder = true;
		}

		if (RumEnablePageFillFactor)
		{
			/* If rd_options is set, always use the fill factor from the options */
			state->fillFactor = options->fillFactor;
		}
	}

	for (i = 0; i < origTupdesc->natts; i++)
	{
		RumConfig *rumConfig = state->rumConfig + i;
		Form_pg_attribute origAttr = RumTupleDescAttr(origTupdesc, i);

		rumConfig->addInfoTypeOid = InvalidOid;
		rumConfig->skipGenerateEmptyEntries = false;
		rumConfig->compareFunctionHasRecheck = false;
		rumConfig->enableOpClassMetadataStorage = false;

		if (index_getprocid(index, i + 1, RUM_CONFIG_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->configFn[i]),
						   index_getprocinfo(index, i + 1, RUM_CONFIG_PROC),
						   CurrentMemoryContext);

			FunctionCall1(&state->configFn[i], PointerGetDatum(rumConfig));
		}

		if (rumConfig->enableOpClassMetadataStorage)
		{
			if (state->enableOpClassMetadataStorage)
			{
				elog(ERROR, "only one opclass can have metadata storage enabled");
			}

			state->enableOpClassMetadataStorage = true;
		}

		if (state->attrnAddToColumn == i + 1)
		{
			Form_pg_attribute origAddAttr = RumTupleDescAttr(origTupdesc,
															 state->attrnAttachColumn -
															 1);

			if (OidIsValid(rumConfig->addInfoTypeOid))
			{
				elog(ERROR, "AddTo could should not have AddInfo");
			}

			if (state->useAlternativeOrder && origAddAttr->attbyval == false)
			{
				elog(ERROR, "doesn't support order index over pass-by-reference column");
			}

			rumConfig->addInfoTypeOid = origAddAttr->atttypid;
		}

		if (state->oneCol)
		{
			state->tupdesc[i] = CreateTemplateTupleDesc(
#if PG_VERSION_NUM >= 120000
				OidIsValid(rumConfig->addInfoTypeOid) ? 2 : 1);
#else
				OidIsValid(rumConfig->addInfoTypeOid) ? 2 : 1, false);
#endif
			TupleDescInitEntry(state->tupdesc[i], (AttrNumber) 1, NULL,
							   origAttr->atttypid,
							   origAttr->atttypmod,
							   origAttr->attndims);
			TupleDescInitEntryCollation(state->tupdesc[i], (AttrNumber) 1,
										origAttr->attcollation);
			if (OidIsValid(rumConfig->addInfoTypeOid))
			{
				TupleDescInitEntry(state->tupdesc[i], (AttrNumber) 2, NULL,
								   rumConfig->addInfoTypeOid, -1, 0);
				state->addAttrs[i] = RumTupleDescAttr(state->tupdesc[i], 1);
			}
			else
			{
				state->addAttrs[i] = NULL;
			}
		}
		else
		{
			state->tupdesc[i] = CreateTemplateTupleDesc(
#if PG_VERSION_NUM >= 120000
				OidIsValid(rumConfig->addInfoTypeOid) ? 3 : 2);
#else
				OidIsValid(rumConfig->addInfoTypeOid) ? 3 : 2, false);
#endif
			TupleDescInitEntry(state->tupdesc[i], (AttrNumber) 1, NULL,
							   INT2OID, -1, 0);
			TupleDescInitEntry(state->tupdesc[i], (AttrNumber) 2, NULL,
							   origAttr->atttypid,
							   origAttr->atttypmod,
							   origAttr->attndims);
			TupleDescInitEntryCollation(state->tupdesc[i], (AttrNumber) 2,
										origAttr->attcollation);
			if (OidIsValid(rumConfig->addInfoTypeOid))
			{
				TupleDescInitEntry(state->tupdesc[i], (AttrNumber) 3, NULL,
								   rumConfig->addInfoTypeOid, -1, 0);
				state->addAttrs[i] = RumTupleDescAttr(state->tupdesc[i], 2);
			}
			else
			{
				state->addAttrs[i] = NULL;
			}
		}
#if PG_VERSION_NUM >= 190000
		TupleDescFinalize(state->tupdesc[i]);
#endif

		/*
		 * If the compare proc isn't specified in the opclass definition, look
		 * up the index key type's default btree comparator.
		 */
		if (index_getprocid(index, i + 1, GIN_COMPARE_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->compareFn[i]),
						   index_getprocinfo(index, i + 1, GIN_COMPARE_PROC),
						   CurrentMemoryContext);
		}
		else
		{
			TypeCacheEntry *typentry;

#if PG_VERSION_NUM < 100000
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("array indexing is only available on PostgreSQL 10+")));
#endif

			typentry = lookup_type_cache(origAttr->atttypid,
										 TYPECACHE_CMP_PROC_FINFO);
			if (!OidIsValid(typentry->cmp_proc_finfo.fn_oid))
			{
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_FUNCTION),
						 errmsg("could not identify a comparison function for type %s",
								format_type_be(origAttr->atttypid))));
			}
			fmgr_info_copy(&(state->compareFn[i]),
						   &(typentry->cmp_proc_finfo),
						   CurrentMemoryContext);
		}

		fmgr_info_copy(&(state->extractValueFn[i]),
					   index_getprocinfo(index, i + 1, GIN_EXTRACTVALUE_PROC),
					   CurrentMemoryContext);
		fmgr_info_copy(&(state->extractQueryFn[i]),
					   index_getprocinfo(index, i + 1, GIN_EXTRACTQUERY_PROC),
					   CurrentMemoryContext);
		fmgr_info_copy(&(state->consistentFn[i]),
					   index_getprocinfo(index, i + 1, GIN_CONSISTENT_PROC),
					   CurrentMemoryContext);

		/*
		 * Check opclass capability to do partial match.
		 */
		if (index_getprocid(index, i + 1, GIN_COMPARE_PARTIAL_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->comparePartialFn[i]),
						   index_getprocinfo(index, i + 1, GIN_COMPARE_PARTIAL_PROC),
						   CurrentMemoryContext);
			state->canPartialMatch[i] = true;
		}
		else
		{
			state->canPartialMatch[i] = false;
		}

		/*
		 * Check opclass capability to do pre consistent check.
		 */
		if (index_getprocid(index, i + 1, RUM_PRE_CONSISTENT_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->preConsistentFn[i]),
						   index_getprocinfo(index, i + 1, RUM_PRE_CONSISTENT_PROC),
						   CurrentMemoryContext);
			state->canPreConsistent[i] = true;
		}
		else
		{
			state->canPreConsistent[i] = false;
		}

		if (index_getprocid(index, i + 1, RUM_CAN_PRE_CONSISTENT_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->canPreConsistentFn[i]),
						   index_getprocinfo(index, i + 1, RUM_CAN_PRE_CONSISTENT_PROC),
						   CurrentMemoryContext);
			state->hasCanPreConsistentFn[i] = true;
		}
		else
		{
			state->hasCanPreConsistentFn[i] = false;
		}

		/*
		 * Check opclass capability to do order by.
		 */
		if (index_getprocid(index, i + 1, RUM_ORDERING_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->orderingFn[i]),
						   index_getprocinfo(index, i + 1, RUM_ORDERING_PROC),
						   CurrentMemoryContext);
			state->canOrdering[i] = true;
		}
		else
		{
			state->canOrdering[i] = false;
		}

		if (index_getprocid(index, i + 1, RUM_OUTER_ORDERING_PROC) != InvalidOid)
		{
			fmgr_info_copy(&(state->outerOrderingFn[i]),
						   index_getprocinfo(index, i + 1, RUM_OUTER_ORDERING_PROC),
						   CurrentMemoryContext);
			state->canOuterOrdering[i] = true;
		}
		else
		{
			state->canOuterOrdering[i] = false;
		}

		if (index_getprocid(index, i + 1, RUM_ADDINFO_JOIN) != InvalidOid)
		{
			fmgr_info_copy(&(state->joinAddInfoFn[i]),
						   index_getprocinfo(index, i + 1, RUM_ADDINFO_JOIN),
						   CurrentMemoryContext);
			state->canJoinAddInfo[i] = true;
		}
		else
		{
			state->canJoinAddInfo[i] = false;
		}

		/*
		 * If the index column has a specified collation, we should honor that
		 * while doing comparisons.  However, we may have a collatable storage
		 * type for a noncollatable indexed data type (for instance, hstore
		 * uses text index entries).  If there's no index collation then
		 * specify default collation in case the support functions need
		 * collation.  This is harmless if the support functions don't care
		 * about collation, so we just do it unconditionally.  (We could
		 * alternatively call get_typcollation, but that seems like expensive
		 * overkill --- there aren't going to be any cases where a RUM storage
		 * type has a nondefault collation.)
		 */
		if (OidIsValid(index->rd_indcollation[i]))
		{
			state->supportCollation[i] = index->rd_indcollation[i];
		}
		else
		{
			state->supportCollation[i] = DEFAULT_COLLATION_OID;
		}
	}
}


/*
 * Extract attribute (column) number of stored entry from RUM tuple
 */
OffsetNumber
rumtuple_get_attrnum(RumState *rumstate, IndexTuple tuple)
{
	OffsetNumber colN;

	if (rumstate->oneCol)
	{
		/* column number is not stored explicitly */
		colN = FirstOffsetNumber;
	}
	else
	{
		Datum res;
		bool isnull;

		/*
		 * First attribute is always int16, so we can safely use any tuple
		 * descriptor to obtain first attribute of tuple
		 */
		res = index_getattr(tuple, FirstOffsetNumber, rumstate->tupdesc[0],
							&isnull);
		Assert(!isnull);

		colN = DatumGetUInt16(res);
		Assert(colN >= FirstOffsetNumber && colN <= rumstate->origTupdesc->natts);
	}

	return colN;
}


/*
 * Extract stored datum (and possible null category) from RUM tuple
 */
Datum
rumtuple_get_key(RumState *rumstate, IndexTuple tuple,
				 RumNullCategory *category)
{
	Datum res;
	bool isnull;

	if (rumstate->oneCol)
	{
		/*
		 * Single column index doesn't store attribute numbers in tuples
		 */
		res = index_getattr(tuple, FirstOffsetNumber, rumstate->origTupdesc,
							&isnull);
	}
	else
	{
		/*
		 * Since the datum type depends on which index column it's from, we
		 * must be careful to use the right tuple descriptor here.
		 */
		OffsetNumber colN = rumtuple_get_attrnum(rumstate, tuple);

		res = index_getattr(tuple, OffsetNumberNext(FirstOffsetNumber),
							rumstate->tupdesc[colN - 1],
							&isnull);
	}

	if (isnull)
	{
		*category = RumGetNullCategory(tuple);
	}
	else
	{
		*category = RUM_CAT_NORM_KEY;
	}

	return res;
}


/*
 * Allocate a new page (either by recycling, or by extending the index file)
 * The returned buffer is already pinned and exclusive-locked
 * Caller is responsible for initializing the page by calling RumInitBuffer
 *
 * Outside of an index build, the caller must WAL-log the page as a full image
 * (GENERIC_XLOG_FULL_IMAGE), never as a delta: a page that was just extended is
 * all-zero on disk, and redo skips a delta against it, which with
 * full_page_writes = off leaves an all-zero page in the tree after crash
 * recovery.
 */
Buffer
RumNewBuffer(Relation index)
{
	Buffer buffer;
	bool needLock;

	/* First, try to get a page from FSM */
	for (;;)
	{
		BlockNumber blkno = GetFreeIndexPage(index);

		if (blkno == InvalidBlockNumber)
		{
			break;
		}

		buffer = ReadBuffer(index, blkno);

		/*
		 * We have to guard against the possibility that someone else already
		 * recycled this page; the buffer may be locked if so.
		 */
		if (ConditionalLockBuffer(buffer))
		{
			Page page = BufferGetPage(buffer);

			if (PageIsNew(page))
			{
				return buffer;  /* OK to use, if never initialized */
			}
			if (RumPageIsDeleted(page))
			{
				/*
				 * TODO: Make the reuse-page WAL conflict record mandatory for
				 * logged relations before page deletion is enabled by default.
				 * Without it, a streaming standby can retain a stale physical
				 * reference when this block is overwritten for reuse.
				 */
				if (RelationNeedsWAL(index) && RumEnableEmitReusePageOnRecycle &&
					XLogStandbyInfoActive())
				{
					RumLogReusePage(index, buffer);
				}

				return buffer;  /* OK to use */
			}
			LockBuffer(buffer, RUM_UNLOCK);
		}

		/* Can't use it, so release buffer and try again */
		ReleaseBuffer(buffer);
	}

	/* Must extend the file */
	needLock = !RELATION_IS_LOCAL(index);
	if (needLock)
	{
		LockRelationForExtension(index, ExclusiveLock);
	}

	buffer = ReadBuffer(index, P_NEW);
	LockBuffer(buffer, RUM_EXCLUSIVE);

	if (needLock)
	{
		UnlockRelationForExtension(index, ExclusiveLock);
	}

	return buffer;
}


void
RumInitPage(Page page, uint32 f, Size pageSize)
{
	RumPageOpaque opaque;

	PageInit(page, pageSize, sizeof(RumPageOpaqueData));

	opaque = RumPageGetOpaque(page);
	memset(opaque, 0, sizeof(RumPageOpaqueData));
	opaque->flags = f;
	opaque->leftlink = InvalidBlockNumber;
	opaque->rightlink = InvalidBlockNumber;
	RumItemSetMin(RumDataPageGetRightBound(page));
}


void
RumInitBuffer(GenericXLogState *state, Buffer buffer, uint32 flags,
			  bool isBuild)
{
	Page page;

	if (isBuild)
	{
		page = BufferGetPage(buffer);
	}
	else
	{
		page = GenericXLogRegisterBuffer(state, buffer,
										 GENERIC_XLOG_FULL_IMAGE);
	}

	RumInitPage(page, flags, BufferGetPageSize(buffer));
}


void
RumInitMetabuffer(GenericXLogState *state, Buffer metaBuffer, bool isBuild)
{
	Page metaPage;
	RumMetaPageData *metadata;

	/* Initialize contents of meta page */
	if (isBuild)
	{
		metaPage = BufferGetPage(metaBuffer);
	}
	else
	{
		metaPage = GenericXLogRegisterBuffer(state, metaBuffer,
											 GENERIC_XLOG_FULL_IMAGE);
	}

	RumInitPage(metaPage, RUM_META, BufferGetPageSize(metaBuffer));
	metadata = RumPageGetMeta(metaPage);
	memset(metadata, 0, sizeof(RumMetaPageData));

	metadata->head = metadata->tail = InvalidBlockNumber;
	metadata->tailFreeSize = 0;
	metadata->nPendingPages = 0;
	metadata->nPendingHeapTuples = 0;
	metadata->nTotalPages = 0;
	metadata->nEntryPages = 0;
	metadata->nDataPages = 0;
	metadata->nEntries = 0;
	metadata->rumVersion = RUM_CURRENT_VERSION;

	((PageHeader) metaPage)->pd_lower += sizeof(RumMetaPageData);
}


/*
 * Compare two keys of the same index column
 */
int
rumCompareEntries(RumState *rumstate, OffsetNumber attnum,
				  Datum a, RumNullCategory categorya,
				  Datum b, RumNullCategory categoryb)
{
	/* if not of same null category, sort by that first */
	if (categorya != categoryb)
	{
		return (categorya < categoryb) ? -1 : 1;
	}

	/* all null items in same category are equal */
	if (categorya != RUM_CAT_NORM_KEY)
	{
		return 0;
	}

	/* both not null, so safe to call the compareFn */
	return DatumGetInt32(FunctionCall2Coll(&rumstate->compareFn[attnum - 1],
										   rumstate->supportCollation[attnum - 1],
										   a, b));
}


/*
 * Compare two keys of possibly different index columns
 */
int
rumCompareAttEntries(RumState *rumstate,
					 OffsetNumber attnuma, Datum a, RumNullCategory categorya,
					 OffsetNumber attnumb, Datum b, RumNullCategory categoryb)
{
	/* attribute number is the first sort key */
	if (attnuma != attnumb)
	{
		return (attnuma < attnumb) ? -1 : 1;
	}

	return rumCompareEntries(rumstate, attnuma, a, categorya, b, categoryb);
}


/*
 * Support for sorting key datums in rumExtractEntries
 *
 * Note: we only have to worry about null and not-null keys here;
 * rumExtractEntries never generates more than one placeholder null,
 * so it doesn't have to sort those.
 */
typedef struct
{
	Datum datum;
	Datum addInfo;
	bool isnull;
	bool addInfoIsNull;
} keyEntryData;

typedef struct
{
	FmgrInfo *cmpDatumFunc;
	Oid collation;
	bool haveDups;
} cmpEntriesArg;

static int
cmpEntries(const void *a, const void *b, void *arg)
{
	const keyEntryData *aa = (const keyEntryData *) a;
	const keyEntryData *bb = (const keyEntryData *) b;
	cmpEntriesArg *data = (cmpEntriesArg *) arg;
	int res;

	if (aa->isnull)
	{
		if (bb->isnull)
		{
			res = 0;            /* NULL "=" NULL */
		}
		else
		{
			res = 1;            /* NULL ">" not-NULL */
		}
	}
	else if (bb->isnull)
	{
		res = -1;               /* not-NULL "<" NULL */
	}
	else
	{
		res = DatumGetInt32(FunctionCall2Coll(data->cmpDatumFunc,
											  data->collation,
											  aa->datum, bb->datum));
	}

	/*
	 * Detect if we have any duplicates.  If there are equal keys, qsort must
	 * compare them at some point, else it wouldn't know whether one should go
	 * before or after the other.
	 */
	if (res == 0)
	{
		data->haveDups = true;
	}

	return res;
}


/*
 * Extract the index key values from an indexable item
 *
 * The resulting key values are sorted, and any duplicates are removed.
 * This avoids generating redundant index entries.
 */
Datum *
rumExtractEntries(RumState *rumstate, OffsetNumber attnum,
				  Datum value, bool isNull,
				  int32 *nentries, RumNullCategory **categories,
				  Datum **addInfo, bool **addInfoIsNull,
				  uint64_t *opClassMetadata)
{
	Datum *entries;
	bool *nullFlags;
	int32 i;

	/*
	 * We don't call the extractValueFn on a null item.  Instead generate a
	 * placeholder.
	 */
	if (isNull)
	{
		*nentries = 1;
		entries = (Datum *) palloc(sizeof(Datum));
		entries[0] = (Datum) 0;
		*addInfo = (Datum *) palloc(sizeof(Datum));
		(*addInfo)[0] = (Datum) 0;
		*addInfoIsNull = (bool *) palloc(sizeof(bool));
		(*addInfoIsNull)[0] = true;
		*categories = (RumNullCategory *) palloc(sizeof(RumNullCategory));
		(*categories)[0] = RUM_CAT_NULL_ITEM;
		return entries;
	}

	/* OK, call the opclass's extractValueFn */
	nullFlags = NULL;           /* in case extractValue doesn't set it */
	*addInfo = NULL;
	*addInfoIsNull = NULL;
	entries = (Datum *)
			  DatumGetPointer(FunctionCall6Coll(&rumstate->extractValueFn[attnum - 1],
												rumstate->supportCollation[attnum - 1],
												value,
												PointerGetDatum(nentries),
												PointerGetDatum(&nullFlags),
												PointerGetDatum(addInfo),
												PointerGetDatum(addInfoIsNull),
												PointerGetDatum(opClassMetadata)
												));

	/*
	 * Generate a placeholder if the item contained no keys.
	 */
	if (entries == NULL || *nentries <= 0)
	{
		if (rumstate->rumConfig[attnum - 1].skipGenerateEmptyEntries)
		{
			*nentries = 0;
			*categories = NULL;
			*addInfo = NULL;
			*addInfoIsNull = NULL;
			return NULL;
		}

		*nentries = 1;
		entries = (Datum *) palloc(sizeof(Datum));
		entries[0] = (Datum) 0;
		*addInfo = (Datum *) palloc(sizeof(Datum));
		(*addInfo)[0] = (Datum) 0;
		*addInfoIsNull = (bool *) palloc(sizeof(bool));
		(*addInfoIsNull)[0] = true;
		*categories = (RumNullCategory *) palloc(sizeof(RumNullCategory));
		(*categories)[0] = RUM_CAT_EMPTY_ITEM;
		return entries;
	}

	if (!(*addInfo))
	{
		(*addInfo) = (Datum *) palloc(sizeof(Datum) * *nentries);
		for (i = 0; i < *nentries; i++)
		{
			(*addInfo)[i] = (Datum) 0;
		}
	}
	if (!(*addInfoIsNull))
	{
		(*addInfoIsNull) = (bool *) palloc(sizeof(bool) * *nentries);
		for (i = 0; i < *nentries; i++)
		{
			(*addInfoIsNull)[i] = true;
		}
	}

	/*
	 * If the extractValueFn didn't create a nullFlags array, create one,
	 * assuming that everything's non-null.  Otherwise, run through the array
	 * and make sure each value is exactly 0 or 1; this ensures binary
	 * compatibility with the RumNullCategory representation.
	 */
	if (nullFlags == NULL)
	{
		nullFlags = (bool *) palloc0(*nentries * sizeof(bool));
	}
	else
	{
		for (i = 0; i < *nentries; i++)
		{
			nullFlags[i] = (nullFlags[i] ? true : false);
		}
	}

	/* now we can use the nullFlags as category codes */
	*categories = (RumNullCategory *) nullFlags;

	/*
	 * If there's more than one key, sort and unique-ify.
	 *
	 * XXX Using qsort here is notationally painful, and the overhead is
	 * pretty bad too.  For small numbers of keys it'd likely be better to use
	 * a simple insertion sort.
	 */
	if (*nentries > 1)
	{
		keyEntryData *keydata;
		cmpEntriesArg arg;

		keydata = (keyEntryData *) palloc(*nentries * sizeof(keyEntryData));
		for (i = 0; i < *nentries; i++)
		{
			keydata[i].datum = entries[i];
			keydata[i].isnull = nullFlags[i];
			keydata[i].addInfo = (*addInfo)[i];
			keydata[i].addInfoIsNull = (*addInfoIsNull)[i];
		}

		arg.cmpDatumFunc = &rumstate->compareFn[attnum - 1];
		arg.collation = rumstate->supportCollation[attnum - 1];
		arg.haveDups = false;
		qsort_arg(keydata, *nentries, sizeof(keyEntryData),
				  cmpEntries, (void *) &arg);

		if (arg.haveDups)
		{
			/* there are duplicates, must get rid of 'em */
			int32 j;

			entries[0] = keydata[0].datum;
			nullFlags[0] = keydata[0].isnull;
			(*addInfo)[0] = keydata[0].addInfo;
			(*addInfoIsNull)[0] = keydata[0].addInfoIsNull;
			j = 1;
			for (i = 1; i < *nentries; i++)
			{
				if (cmpEntries(&keydata[i - 1], &keydata[i], &arg) != 0)
				{
					entries[j] = keydata[i].datum;
					nullFlags[j] = keydata[i].isnull;
					(*addInfo)[j] = keydata[i].addInfo;
					(*addInfoIsNull)[j] = keydata[i].addInfoIsNull;
					j++;
				}
			}
			*nentries = j;
		}
		else
		{
			/* easy, no duplicates */
			for (i = 0; i < *nentries; i++)
			{
				entries[i] = keydata[i].datum;
				nullFlags[i] = keydata[i].isnull;
				(*addInfo)[i] = keydata[i].addInfo;
				(*addInfoIsNull)[i] = keydata[i].addInfoIsNull;
			}
		}

		pfree(keydata);
	}

	return entries;
}


bool
rumproperty(Oid index_oid, int attno,
			IndexAMProperty prop, const char *propname,
			bool *res, bool *isnull)
{
	HeapTuple tuple;
	Form_pg_index rd_index PG_USED_FOR_ASSERTS_ONLY;
	Form_pg_opclass rd_opclass;
	Datum datum;
	bool disnull;
	oidvector *indclass;
	Oid opclass,
		opfamily,
		opcintype;
	int16 procno;

	/* Only answer column-level inquiries */
	if (attno == 0)
	{
		return false;
	}

	switch (prop)
	{
		case AMPROP_DISTANCE_ORDERABLE:
		{
			procno = RUM_ORDERING_PROC;
			break;
		}

		default:
			return false;
	}

	/* First we need to know the column's opclass. */

	tuple = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(index_oid));
	if (!HeapTupleIsValid(tuple))
	{
		*isnull = true;
		return true;
	}
	rd_index = (Form_pg_index) GETSTRUCT(tuple);

	/* caller is supposed to guarantee this */
	Assert(attno > 0 && attno <= rd_index->indnatts);

	datum = SysCacheGetAttr(INDEXRELID, tuple,
							Anum_pg_index_indclass, &disnull);
	Assert(!disnull);

	indclass = ((oidvector *) DatumGetPointer(datum));
	opclass = indclass->values[attno - 1];

	ReleaseSysCache(tuple);

	/* Now look up the opclass family and input datatype. */

	tuple = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclass));
	if (!HeapTupleIsValid(tuple))
	{
		*isnull = true;
		return true;
	}
	rd_opclass = (Form_pg_opclass) GETSTRUCT(tuple);

	opfamily = rd_opclass->opcfamily;
	opcintype = rd_opclass->opcintype;

	ReleaseSysCache(tuple);

	/* And now we can check whether the function is provided. */

	*res = SearchSysCacheExists4(AMPROCNUM,
								 ObjectIdGetDatum(opfamily),
								 ObjectIdGetDatum(opcintype),
								 ObjectIdGetDatum(opcintype),
								 Int16GetDatum(procno));
	return true;
}


/*
 * Fetch index's statistical data into *stats
 *
 * Note: in the result, nPendingPages can be trusted to be up-to-date,
 * as can rumVersion; but the other fields are as of the last VACUUM.
 */
void
rumGetStats(Relation index, RumStatsData *stats)
{
	Buffer metabuffer;
	Page metapage;
	RumMetaPageData *metadata;

	metabuffer = ReadBuffer(index, RUM_METAPAGE_BLKNO);
	LockBuffer(metabuffer, RUM_SHARE);
	metapage = BufferGetPage(metabuffer);
	metadata = RumPageGetMeta(metapage);

	stats->nPendingPages = metadata->nPendingPages;
	stats->nTotalPages = metadata->nTotalPages;
	stats->nEntryPages = metadata->nEntryPages;
	stats->nDataPages = metadata->nDataPages;
	stats->nEntries = metadata->nEntries;
	stats->ginVersion = metadata->rumVersion;

	if (stats->ginVersion != RUM_CURRENT_VERSION)
	{
		elog(ERROR, "unexpected RUM index version. Reindex");
	}

	UnlockReleaseBuffer(metabuffer);
}


uint64_t
rumGetOpclassMetadata(Relation index)
{
	Buffer metabuffer;
	Page metapage;
	RumMetaPageData *metadata;
	uint64_t opClassMetadata;

	metabuffer = ReadBuffer(index, RUM_METAPAGE_BLKNO);
	LockBuffer(metabuffer, RUM_SHARE);
	metapage = BufferGetPage(metabuffer);
	metadata = RumPageGetMeta(metapage);
	if (metadata->rumVersion != RUM_CURRENT_VERSION)
	{
		elog(ERROR, "unexpected RUM index version. Reindex");
	}
	opClassMetadata = (uint64) metadata->nPendingHeapTuples;

	UnlockReleaseBuffer(metabuffer);
	return opClassMetadata;
}


void
rumValidateIndexVersion(Relation index)
{
	Buffer metabuffer;
	Page metapage;
	RumMetaPageData *metadata;
	uint32_t rumVersion;

	metabuffer = ReadBuffer(index, RUM_METAPAGE_BLKNO);
	LockBuffer(metabuffer, RUM_SHARE);
	metapage = BufferGetPage(metabuffer);
	metadata = RumPageGetMeta(metapage);
	rumVersion = metadata->rumVersion;
	UnlockReleaseBuffer(metabuffer);

	if (rumVersion != RUM_CURRENT_VERSION)
	{
		elog(ERROR, "unexpected RUM index version. Reindex");
	}
}


/*
 * Write the given statistics to the index's metapage
 *
 * Note: nPendingPages and rumVersion are *not* copied over
 */
void
rumUpdateStats(Relation index, const RumStatsData *stats, bool isBuild)
{
	Buffer metaBuffer;
	Page metapage;
	RumMetaPageData *metadata;
	GenericXLogState *state;

	metaBuffer = ReadBuffer(index, RUM_METAPAGE_BLKNO);
	LockBuffer(metaBuffer, RUM_EXCLUSIVE);
	if (isBuild)
	{
		metapage = BufferGetPage(metaBuffer);
		START_CRIT_SECTION();
	}
	else
	{
		state = GenericXLogStart(index);
		metapage = GenericXLogRegisterBuffer(state, metaBuffer, 0);
	}
	metadata = RumPageGetMeta(metapage);

	metadata->nTotalPages = stats->nTotalPages;
	metadata->nEntryPages = stats->nEntryPages;
	metadata->nDataPages = stats->nDataPages;
	metadata->nEntries = stats->nEntries;

	if (isBuild)
	{
		MarkBufferDirty(metaBuffer);
	}
	else
	{
		GenericXLogFinish(state);
	}

	UnlockReleaseBuffer(metaBuffer);

	if (isBuild)
	{
		END_CRIT_SECTION();
	}
}


extern void
rumUpdateOpclassMetadataInMetapage(Relation index, uint64_t opClassMetadata,
								   bool isBuild)
{
	Buffer metaBuffer;
	Page metapage;
	RumMetaPageData *metadata;
	GenericXLogState *state;
	uint64_t originalMetadata = 0;

	metaBuffer = ReadBuffer(index, RUM_METAPAGE_BLKNO);
	LockBuffer(metaBuffer, RUM_EXCLUSIVE);

	/* Check if we even need to write anything out */
	if (isBuild)
	{
		metapage = BufferGetPage(metaBuffer);
		START_CRIT_SECTION();
	}
	else
	{
		state = GenericXLogStart(index);
		metapage = GenericXLogRegisterBuffer(state, metaBuffer, 0);
	}
	metadata = RumPageGetMeta(metapage);

	if (isBuild)
	{
		metadata->nPendingHeapTuples = opClassMetadata;
	}
	else
	{
		originalMetadata = metadata->nPendingHeapTuples;
		metadata->nPendingHeapTuples |= opClassMetadata;
	}


	if (isBuild)
	{
		MarkBufferDirty(metaBuffer);
	}
	else if (originalMetadata == metadata->nPendingHeapTuples)
	{
		/* No changes were made to the field - skip writing WAL */
		GenericXLogAbort(state);
	}
	else
	{
		GenericXLogFinish(state);
	}

	UnlockReleaseBuffer(metaBuffer);

	if (isBuild)
	{
		END_CRIT_SECTION();
	}
}


/*
 * Sets or clears the index level multi-key flag on the meta page.
 * The caller must hold an exclusive lock on the meta page buffer.
 */
extern void
rumWriteMultiKeyStatusInMetapage(Relation index, Buffer metaBuffer, bool isMultiKey)
{
	GenericXLogState *state = GenericXLogStart(index);
	Page metapage = GenericXLogRegisterBuffer(state, metaBuffer, 0);
	RumMetaPageData *metadata = RumPageGetMeta(metapage);

	if (isMultiKey)
	{
		metadata->nPendingHeapTuples |= 1;
	}
	else
	{
		metadata->nPendingHeapTuples &= ~((int64) 1);
	}

	GenericXLogFinish(state);
}


Datum
FunctionCall10Coll(FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2,
				   Datum arg3, Datum arg4, Datum arg5,
				   Datum arg6, Datum arg7, Datum arg8,
				   Datum arg9, Datum arg10)
{
	Datum result;
#if PG_VERSION_NUM >= 120000
	LOCAL_FCINFO(fcinfo, 10);

	InitFunctionCallInfoData(*fcinfo, flinfo, 10, collation, NULL, NULL);

	fcinfo->args[0].value = arg1;
	fcinfo->args[0].isnull = false;
	fcinfo->args[1].value = arg2;
	fcinfo->args[1].isnull = false;
	fcinfo->args[2].value = arg3;
	fcinfo->args[2].isnull = false;
	fcinfo->args[3].value = arg4;
	fcinfo->args[3].isnull = false;
	fcinfo->args[4].value = arg5;
	fcinfo->args[4].isnull = false;
	fcinfo->args[5].value = arg6;
	fcinfo->args[5].isnull = false;
	fcinfo->args[6].value = arg7;
	fcinfo->args[6].isnull = false;
	fcinfo->args[7].value = arg8;
	fcinfo->args[7].isnull = false;
	fcinfo->args[8].value = arg9;
	fcinfo->args[8].isnull = false;
	fcinfo->args[9].value = arg10;
	fcinfo->args[9].isnull = false;

	result = FunctionCallInvoke(fcinfo);

	/* Check for null result, since caller is clearly not expecting one */
	if (fcinfo->isnull)
	{
		elog(ERROR, "function %u returned NULL", fcinfo->flinfo->fn_oid);
	}
#else
	FunctionCallInfoData fcinfo;

	InitFunctionCallInfoData(fcinfo, flinfo, 10, collation, NULL, NULL);

	fcinfo.arg[0] = arg1;
	fcinfo.arg[1] = arg2;
	fcinfo.arg[2] = arg3;
	fcinfo.arg[3] = arg4;
	fcinfo.arg[4] = arg5;
	fcinfo.arg[5] = arg6;
	fcinfo.arg[6] = arg7;
	fcinfo.arg[7] = arg8;
	fcinfo.arg[8] = arg9;
	fcinfo.arg[9] = arg10;
	fcinfo.argnull[0] = false;
	fcinfo.argnull[1] = false;
	fcinfo.argnull[2] = false;
	fcinfo.argnull[3] = false;
	fcinfo.argnull[4] = false;
	fcinfo.argnull[5] = false;
	fcinfo.argnull[6] = false;
	fcinfo.argnull[7] = false;
	fcinfo.argnull[8] = false;
	fcinfo.argnull[9] = false;

	result = FunctionCallInvoke(&fcinfo);

	/* Check for null result, since caller is clearly not expecting one */
	if (fcinfo.isnull)
	{
		elog(ERROR, "function %u returned NULL", fcinfo.flinfo->fn_oid);
	}
#endif

	return result;
}


static char *
rumbuildphasename(int64 phasenum)
{
	switch (phasenum)
	{
		case PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE:
		{
			return "initializing";
		}

		case PROGRESS_RUM_PHASE_INDEXBUILD_TABLESCAN:
		{
			return "scanning table";
		}

		case PROGRESS_RUM_PHASE_PERFORMSORT_1:
		{
			return "sorting tuples (workers)";
		}

		case PROGRESS_RUM_PHASE_MERGE_1:
		{
			return "merging tuples (workers)";
		}

		case PROGRESS_RUM_PHASE_PERFORMSORT_2:
		{
			return "sorting tuples";
		}

		case PROGRESS_RUM_PHASE_MERGE_2:
		{
			return "merging tuples";
		}

		case PROGRESS_RUM_PHASE_WRITE_WAL:
		{
			return "writing WAL files";
		}

		case PROGRESS_RUM_PHASE_POST_WRITE_WAL:
		{
			return "finalizing index";
		}

		default:
			return NULL;
	}
}


void
initialize_rumoptions(void)
{
	rum_relopt_kind = add_reloption_kind();

	add_string_reloption(rum_relopt_kind, "attach",
						 "Column name to attach as additional info",
						 NULL, NULL, AccessExclusiveLock);
	add_string_reloption(rum_relopt_kind, "to",
						 "Column name to add a order by column",
						 NULL, NULL, AccessExclusiveLock);
	add_bool_reloption(rum_relopt_kind, "order_by_attach",
					   "Use (addinfo, itempointer) order instead of just itempointer",
					   false, AccessExclusiveLock);
	add_int_reloption(rum_relopt_kind, "fill_factor",
					  "Page fill factor for RUM index",
					  RUM_DEFAULT_FILL_FACTOR, 10, 100,
					  AccessExclusiveLock);
}


bytea *
documentdb_rumoptions(Datum reloptions, bool validate)
{
#if PG_VERSION_NUM >= 180000 && PG_VERSION_NUM < 190000
	static const int offsetIfDefault = -1;
	static const relopt_parse_elt tab[] = {
		{ "attach", RELOPT_TYPE_STRING, offsetof(RumOptions, attachColumn),
		  offsetIfDefault },
		{ "to", RELOPT_TYPE_STRING, offsetof(RumOptions, addToColumn), offsetIfDefault },
		{ "order_by_attach", RELOPT_TYPE_BOOL, offsetof(RumOptions, useAlternativeOrder),
		  offsetIfDefault },
		{ "fill_factor", RELOPT_TYPE_INT, offsetof(RumOptions, fillFactor),
		  offsetIfDefault }
	};
#else
	static const relopt_parse_elt tab[] = {
		{ "attach", RELOPT_TYPE_STRING, offsetof(RumOptions, attachColumn) },
		{ "to", RELOPT_TYPE_STRING, offsetof(RumOptions, addToColumn) },
		{ "order_by_attach", RELOPT_TYPE_BOOL, offsetof(RumOptions,
														useAlternativeOrder) },
		{ "fill_factor", RELOPT_TYPE_INT, offsetof(RumOptions, fillFactor) }
	};
#endif

	return (bytea *) build_reloptions(reloptions, validate, rum_relopt_kind,
									  sizeof(RumOptions), tab, lengthof(tab));
}


RMGR_PG_FUNCTION_DEF(documentdb_rum_get_index_stats)
{
	Relation indexRel = (Relation) PG_GETARG_POINTER(0);
	RumStatsData stats = { 0 };
	rumGetStats(indexRel, &stats);

	List *indexStats = NIL;

	indexStats = lappend(indexStats, makeString("nEntries"));
	indexStats = lappend(indexStats,
						 makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
								   Int64GetDatum(stats.nEntries), false, true));
	indexStats = lappend(indexStats, makeString("nEntryPages"));
	indexStats = lappend(indexStats,
						 makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
								   Int64GetDatum(stats.nEntryPages), false, true));
	indexStats = lappend(indexStats, makeString("nDataPages"));
	indexStats = lappend(indexStats,
						 makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
								   Int64GetDatum(stats.nDataPages), false, true));
	PG_RETURN_POINTER(indexStats);
}
