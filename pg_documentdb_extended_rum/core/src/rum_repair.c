/*-------------------------------------------------------------------------
 *
 * rum_repair.c
 *	  utilities routines for the repairing a rum index.
 *
 * Portions Copyright (c) Microsoft Corporation.
 * Licensed under the MIT License
 * Portions Copyright (c) 2015-2022, Postgres Professional
 * Portions Copyright (c) 1996-2016, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * These functions are supposed to be used standalone for repairing rum indexes
 *
 *-------------------------------------------------------------------------
 */


#include "postgres.h"

#include "access/htup_details.h"
#include "access/xact.h"
#include "miscadmin.h"
#include "storage/indexfsm.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "utils/jsonb.h"
#include "utils/numeric.h"
#include "funcapi.h"

#include "pg_documentdb_rum.h"


RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_prune_empty_entries_on_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_repair_incomplete_split_on_index);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_repair_revive_all_pages_and_tuples);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_repair_unset_multi_key_status);
RMGR_PG_FUNCTION_INFO_V1(documentdb_rum_test_set_incomplete_split_on_page);


static void rumRepairLostPathOnIndex(Relation index, bool trackDataPages, bool
									 dryrunMode);
static void MarkIncompleteSplitOnPage(RumState *rumState,
									  Buffer targetBuffer,
									  BlockNumber targetRightBlockNo);
static bool IncompleteSplitChainReachesTarget(Relation index,
											  BlockNumber startBlockNo,
											  BlockNumber targetRightBlockNo);
static void CheckTreeAtLevel(RumState *rumState, BlockNumber blockNumber, int level,
							 bool trackDataPages, bool dryrunMode);
static void RumReviveAllPagesAndTuplesOnIndex(Relation rel, bool dryrunMode);


RMGR_PG_FUNCTION_DEF(documentdb_rum_test_set_incomplete_split_on_page)
{
	Oid indexRelId = PG_GETARG_OID(0);
	BlockNumber blockNumber = PG_GETARG_UINT32(1);
	bool setIncompleteSplit = PG_GETARG_BOOL(2);
	Relation index = index_open(indexRelId, RowExclusiveLock);
	Buffer buffer;
	GenericXLogState *state;
	Page page;

	if (blockNumber >= RelationGetNumberOfBlocks(index))
	{
		index_close(index, RowExclusiveLock);
		ereport(ERROR, (errmsg("block number %u is outside the index", blockNumber)));
	}

	buffer = ReadBuffer(index, blockNumber);
	LockBuffer(buffer, RUM_EXCLUSIVE);
	state = GenericXLogStart(index);
	page = GenericXLogRegisterBuffer(state, buffer, 0);

	if (setIncompleteSplit)
	{
		RumPageGetOpaque(page)->flags |= RUM_INCOMPLETE_SPLIT;
	}
	else
	{
		RumPageGetOpaque(page)->flags &= ~RUM_INCOMPLETE_SPLIT;
	}

	GenericXLogFinish(state);
	UnlockReleaseBuffer(buffer);
	index_close(index, RowExclusiveLock);

	PG_RETURN_VOID();
}


/*
 * Given an index specified by the indexRelId, crawls all the leaf
 * entries of the index and prunes any empty entries on the index.
 * If the prune_empty_pages is also set, then it'll mark the pages
 * as pruned for subsequent deletion/reuse.
 * This is to be used as a one-off when regular vacuum is insufficient
 * or there's an existing index that needs this change.
 * Note that it does not do the bulk deletion of pruning dead rows.
 * That is still delegated to vacuum.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rum_prune_empty_entries_on_index)
{
	Relation indrel;
	Oid indexRelId = PG_GETARG_OID(0);

	indrel = index_open(indexRelId, RowExclusiveLock);
	if (indrel->rd_index->indisready)
	{
		RumStatsData statsData;

		/* This call at least validates the meta page state */
		rumGetStats(indrel, &statsData);
		rumVacuumPruneEmptyEntries(indrel);
	}

	index_close(indrel, RowExclusiveLock);
	PG_RETURN_VOID();
}


/* Given an index, walks the leaf pages and checks if it needs to
 * Revive any pages based on the LP_DEAD hints being set and revives
 * all the pages and flushes to wal.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rum_repair_revive_all_pages_and_tuples)
{
	Relation indrel;
	Oid indexRelId = PG_GETARG_OID(0);
	bool dryrunMode = PG_GETARG_BOOL(1);

	indrel = index_open(indexRelId, RowExclusiveLock);
	if (indrel->rd_index->indisready)
	{
		RumStatsData statsData;

		/* This call at least validates the meta page state */
		rumGetStats(indrel, &statsData);

		elog(INFO, "Reviving all pages in index with dryRunMode %d",
			 dryrunMode);
		RumReviveAllPagesAndTuplesOnIndex(indrel, dryrunMode);
	}

	index_close(indrel, RowExclusiveLock);
	PG_RETURN_VOID();
}


/*
 * Given an index specified by the indexRelId, clears the index level multi-key
 * flag on the meta page. Returns true if the flag was cleared.
 * This is an emergency tool for indexes that were marked multi-key only because
 * of empty arrays: the caller must ensure the index has no values that would mark
 * it multi-key under the current setting (arrays, or empty arrays while empty array
 * marking is on), since clearing the flag otherwise returns wrong query results.
 * Indexes that track multi-key status in the opclass metadata on the meta page
 * are rejected since the flag shares storage with that metadata, as are indexes
 * that are not ready or not valid.
 * The meta page change is not undone on rollback, so the array removal must be
 * committed first: calls inside a transaction block or subtransaction, or in a
 * transaction that has already written data (e.g. a DO block or function that
 * removes the arrays and then calls this), are rejected.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rum_repair_unset_multi_key_status)
{
	Oid indexRelId = PG_GETARG_OID(0);
	bool cleared = false;

	if (IsTransactionBlock() || IsSubTransaction() ||
		GetTopTransactionIdIfAny() != InvalidTransactionId)
	{
		ereport(ERROR, (errmsg("clearing the multi-key status must run in its own "
							   "transaction, after the array removal is committed")));
	}

	/* ShareLock blocks concurrent inserts from setting the flag while we clear it */
	Relation indrel = index_open(indexRelId, ShareLock);
	if (!indrel->rd_index->indisready || !indrel->rd_index->indisvalid)
	{
		ereport(ERROR, (errmsg("index \"%s\" is not ready or not valid; reindex instead",
							   RelationGetRelationName(indrel))));
	}

	RumStatsData statsData;

	/* This call at least validates the meta page state */
	rumGetStats(indrel, &statsData);

	Buffer metaBuffer = ReadBuffer(indrel, RUM_METAPAGE_BLKNO);
	LockBuffer(metaBuffer, RUM_EXCLUSIVE);

	RumMetaPageData *metadata = RumPageGetMeta(BufferGetPage(metaBuffer));
	uint64 multiKeyStatus = (uint64) metadata->nPendingHeapTuples;
	if (multiKeyStatus > 1)
	{
		UnlockReleaseBuffer(metaBuffer);
		index_close(indrel, ShareLock);
		ereport(ERROR, (errmsg("index tracks multi-key status in opclass "
							   "metadata (%lu); reindex instead",
							   (unsigned long) multiKeyStatus)));
	}

	if (multiKeyStatus == 1)
	{
		rumWriteMultiKeyStatusInMetapage(indrel, metaBuffer, false);
		cleared = true;
	}

	UnlockReleaseBuffer(metaBuffer);
	index_close(indrel, ShareLock);
	PG_RETURN_BOOL(cleared);
}


/*
 * Given an index specified by the indexRelId argument,
 * walks the index at each level, and tracks incomplete splits.
 * If a split is encountered and dryRunMode is set to false, then
 * marks the left page of the split as INCOMPLETE_SPLIT. This ensures
 * that subsequent inserts will repair the tree and leave it in a
 * consistent state.
 */
RMGR_PG_FUNCTION_DEF(documentdb_rum_repair_incomplete_split_on_index)
{
	Relation indrel;
	Oid indexRelId = PG_GETARG_OID(0);
	bool trackDataPages = PG_GETARG_BOOL(1);
	bool dryrunMode = PG_GETARG_BOOL(2);

	indrel = index_open(indexRelId, RowExclusiveLock);
	if (indrel->rd_index->indisready)
	{
		RumStatsData statsData;

		/* This call at least validates the meta page state */
		rumGetStats(indrel, &statsData);

		elog(INFO, "Repairing index with dryRunMode %d, and trackDataPages %d",
			 dryrunMode, trackDataPages);
		rumRepairLostPathOnIndex(indrel, trackDataPages, dryrunMode);
	}

	index_close(indrel, RowExclusiveLock);
	PG_RETURN_VOID();
}


static void
CheckLeafEntryPageForSplits(RumState *rumState, Buffer buffer, bool dryrunMode)
{
	Page page = BufferGetPage(buffer);
	OffsetNumber off;

	List *postingTreeList = NIL;
	ListCell *cell;

	/* Now walk all the entries at this level */
	for (off = FirstOffsetNumber; off <= PageGetMaxOffsetNumber(page); off++)
	{
		IndexTuple pageTuple = (IndexTuple) PageGetItem(page, PageGetItemId(page, off));
		if (RumIsPostingTree(pageTuple))
		{
			postingTreeList = lappend_oid(postingTreeList, RumGetDownlink(pageTuple));
		}
	}

	/* Now unlock buffer the entry page: Don't release it so vacuum can't prune the page */
	LockBuffer(buffer, RUM_UNLOCK);
	foreach(cell, postingTreeList)
	{
		BlockNumber postingTreeRoot = (BlockNumber) lfirst_oid(cell);
		bool trackDataPages = true;
		int level = 0;
		CheckTreeAtLevel(rumState, postingTreeRoot, level, trackDataPages,
						 dryrunMode);
	}

	list_free(postingTreeList);

	/* Release the entry page buffer */
	ReleaseBuffer(buffer);
}


inline static OffsetNumber
GetMaxOffsetNumberForPage(Page page)
{
	return RumPageIsData(page) ? RumDataPageMaxOff(page) : PageGetMaxOffsetNumber(
		page);
}


inline static BlockNumber
GetChildBlockNumberForPage(Page page, OffsetNumber off)
{
	if (RumPageIsData(page))
	{
		RumPostingItem *pitem = (RumPostingItem *) RumDataPageGetItem(page, off);
		return PostingItemGetBlockNumber(pitem);
	}
	else
	{
		IndexTuple pageTuple = (IndexTuple) PageGetItem(page, PageGetItemId(page, off));
		return RumGetDownlink(pageTuple);
	}
}


static void
CheckPageAtLevel(RumState *rumState, BlockNumber blockNumber, int level,
				 bool trackDataPages, bool dryrunMode,
				 BlockNumber *leftMostChild, BlockNumber *rightSibling,
				 bool *isNextLevelIntermediate)
{
	Buffer buffer, childBuffer = InvalidBuffer;
	Page page;
	BlockNumber childRightBlock = InvalidBlockNumber;
	bool childBufferHasIncompleteSplit = false;
	OffsetNumber off;

	*leftMostChild = InvalidBlockNumber;
	*isNextLevelIntermediate = false;
	elog(LOG, "Starting check at level %d", level);

	CHECK_FOR_INTERRUPTS();
	buffer = ReadBufferExtended(rumState->index, MAIN_FORKNUM, blockNumber,
								RBM_NORMAL, NULL);
	LockBuffer(buffer, RUM_SHARE);

	page = BufferGetPage(buffer);
	*rightSibling = RumPageGetOpaque(page)->rightlink;
	if (RumPageIsLeaf(page))
	{
		/* We reached a leaf level - we're done */
		if (trackDataPages && !RumPageIsData(page))
		{
			/* Releases the buffer after reading */
			CheckLeafEntryPageForSplits(rumState, buffer, dryrunMode);
		}
		else
		{
			UnlockReleaseBuffer(buffer);
		}

		return;
	}

	/* Now walk all the entries at this level */
	for (off = FirstOffsetNumber; off <= GetMaxOffsetNumberForPage(page); off++)
	{
		BlockNumber childBlock = GetChildBlockNumberForPage(page, off);
		bool isRightMost = off == GetMaxOffsetNumberForPage(page);
		BlockNumber nextSibling;
		bool shouldFixPage = false;
		bool canCheckRightLink = true;
		if (!isRightMost)
		{
			nextSibling = GetChildBlockNumberForPage(page, off + 1);
		}
		else if (RumPageGetOpaque(page)->rightlink != InvalidBlockNumber)
		{
			/* This page goes off to the next intermediate page - we need to ensure that the link
			 * is correct across pages.
			 */
			Page rightPage;
			OffsetNumber rightMaxOffset;
			Buffer rightBuffer = ReadBufferExtended(rumState->index, MAIN_FORKNUM,
													RumPageGetOpaque(page)->rightlink,
													RBM_NORMAL, NULL);
			LockBuffer(rightBuffer, RUM_SHARE);
			rightPage = BufferGetPage(rightBuffer);
			rightMaxOffset = GetMaxOffsetNumberForPage(rightPage);
			if (!RumPageIsDeleted(rightPage) && rightMaxOffset > InvalidOffsetNumber)
			{
				nextSibling = GetChildBlockNumberForPage(rightPage, FirstOffsetNumber);
			}
			else
			{
				/* This is technically possible for JUST deleted pages during posting tree cleanup */
				nextSibling = InvalidBlockNumber;
				canCheckRightLink = false;
				elog(WARNING, "Next sibling is invalid for page %u", blockNumber);
			}

			UnlockReleaseBuffer(rightBuffer);
		}
		else
		{
			nextSibling = InvalidBlockNumber;
		}

		if (*leftMostChild == InvalidBlockNumber)
		{
			*leftMostChild = childBlock;
		}

		/* Check that the right link of this page is the next entry of the tree */
		childBuffer = ReadBufferExtended(rumState->index, MAIN_FORKNUM, childBlock,
										 RBM_NORMAL, NULL);
		LockBuffer(childBuffer, RUM_SHARE);
		childRightBlock = RumPageGetOpaque(BufferGetPage(childBuffer))->rightlink;
		childBufferHasIncompleteSplit = RumPageIsIncompleteSplit(BufferGetPage(
																	 childBuffer));
		*isNextLevelIntermediate = *isNextLevelIntermediate ||
								   !RumPageIsLeaf(BufferGetPage(childBuffer));

		/* Don't yet release pin since we may need to relock it */
		LockBuffer(childBuffer, RUM_UNLOCK);

		if (canCheckRightLink && childRightBlock != nextSibling)
		{
			if (childBufferHasIncompleteSplit)
			{
				if (message_level_is_interesting(NOTICE))
				{
					elog(INFO, "Rum tree is in an incomplete split state. "
							   "parentPage %u has child %u with rightLink %u, but parent right link is %u",
						 blockNumber, childBlock, childRightBlock, nextSibling);
				}
				else
				{
					elog(WARNING, "Rum tree is in an incomplete split state.");
				}

				shouldFixPage = false;
			}
			else
			{
				shouldFixPage = !dryrunMode;
				if (message_level_is_interesting(NOTICE))
				{
					elog(INFO, "Rum tree is in an inconsistent state. "
							   "parentPage %u has child %u with rightLink %u, but parent right link is %u."
							   " will be fixed: %d",
						 blockNumber, childBlock, childRightBlock, nextSibling,
						 shouldFixPage);
				}
				else
				{
					elog(WARNING, "Rum tree is in an inconsistent state.");
				}
			}
		}

		if (shouldFixPage)
		{
			/* Mark incomplete will release the buffer */
			LockBuffer(childBuffer, RUM_EXCLUSIVE);
			MarkIncompleteSplitOnPage(rumState, childBuffer, nextSibling);
		}
		else
		{
			ReleaseBuffer(childBuffer);
		}
	}

	UnlockReleaseBuffer(buffer);
}


static void
CheckTreeAtLevel(RumState *rumState, BlockNumber blockNumber, int level,
				 bool trackDataPages, bool dryrunMode)
{
	BlockNumber leftMostChild = InvalidBlockNumber;
	check_stack_depth();
	while (blockNumber != InvalidBlockNumber)
	{
		BlockNumber pageLeftMostChild = InvalidBlockNumber;
		BlockNumber rightSibling = InvalidBlockNumber;
		bool isNextLevelIntermediate = false;

		CHECK_FOR_INTERRUPTS();
		CheckPageAtLevel(rumState, blockNumber, level, trackDataPages, dryrunMode,
						 &pageLeftMostChild, &rightSibling, &isNextLevelIntermediate);
		if (leftMostChild == InvalidBlockNumber &&
			(isNextLevelIntermediate || trackDataPages))
		{
			leftMostChild = pageLeftMostChild;
		}

		blockNumber = rightSibling;
	}

	if (leftMostChild != InvalidBlockNumber)
	{
		CheckTreeAtLevel(rumState, leftMostChild, level + 1, trackDataPages, dryrunMode);
	}
}


static void
MarkIncompleteSplitOnPage(RumState *rumState, Buffer targetBuffer,
						  BlockNumber targetRightBlockNo)
{
	BlockNumber currentBlockNo = BufferGetBlockNumber(targetBuffer);
	BlockNumber numberOfBlocks = RelationGetNumberOfBlocks(rumState->index);
	bool reachedTarget = false;
	int32_t numBuffersSet = 0;

	UnlockReleaseBuffer(targetBuffer);

	if (!IncompleteSplitChainReachesTarget(rumState->index, currentBlockNo,
										   targetRightBlockNo))
	{
		elog(WARNING, "Could not follow the incomplete split chain from block %u "
					  "to block %u",
			 currentBlockNo, targetRightBlockNo);
		return;
	}

	for (BlockNumber visitedBlocks = 0;
		 visitedBlocks < numberOfBlocks;
		 visitedBlocks++)
	{
		Buffer currentBuffer =
			ReadBufferExtended(rumState->index, MAIN_FORKNUM, currentBlockNo,
							   RBM_NORMAL, NULL);
		GenericXLogState *state;
		Page page;
		BlockNumber nextBlockNo;

		CHECK_FOR_INTERRUPTS();
		LockBuffer(currentBuffer, RUM_EXCLUSIVE);
		nextBlockNo = RumPageGetOpaque(BufferGetPage(currentBuffer))->rightlink;

		/*
		 * The target already has a parent downlink. Marking its left sibling
		 * would cause split completion to insert a duplicate downlink.
		 */
		if (nextBlockNo == targetRightBlockNo)
		{
			UnlockReleaseBuffer(currentBuffer);
			reachedTarget = true;
			break;
		}

		if (nextBlockNo == InvalidBlockNumber ||
			nextBlockNo >= numberOfBlocks)
		{
			UnlockReleaseBuffer(currentBuffer);
			ereport(ERROR, (errmsg(
								"incomplete split chain changed while marking block %u",
								currentBlockNo)));
		}

		state = GenericXLogStart(rumState->index);
		page = GenericXLogRegisterBuffer(state, currentBuffer, 0);
		RumPageGetOpaque(page)->flags |= RUM_INCOMPLETE_SPLIT;
		numBuffersSet++;

		GenericXLogFinish(state);
		UnlockReleaseBuffer(currentBuffer);
		currentBlockNo = nextBlockNo;
	}

	if (!reachedTarget)
	{
		ereport(ERROR, (errmsg(
							"incomplete split chain changed while marking block %u",
							currentBlockNo)));
	}

	elog(LOG, "Set %d buffers as incomplete split", numBuffersSet);
}


static bool
IncompleteSplitChainReachesTarget(Relation index, BlockNumber startBlockNo,
								  BlockNumber targetRightBlockNo)
{
	BlockNumber currentBlockNo = startBlockNo;
	BlockNumber numberOfBlocks = RelationGetNumberOfBlocks(index);

	if (targetRightBlockNo != InvalidBlockNumber &&
		targetRightBlockNo >= numberOfBlocks)
	{
		return false;
	}

	for (BlockNumber visitedBlocks = 0;
		 visitedBlocks < numberOfBlocks;
		 visitedBlocks++)
	{
		Buffer buffer;
		BlockNumber nextBlockNo;

		CHECK_FOR_INTERRUPTS();
		if (currentBlockNo == InvalidBlockNumber ||
			currentBlockNo >= numberOfBlocks)
		{
			return false;
		}

		buffer = ReadBufferExtended(index, MAIN_FORKNUM, currentBlockNo,
									RBM_NORMAL, NULL);
		LockBuffer(buffer, RUM_SHARE);
		nextBlockNo = RumPageGetOpaque(BufferGetPage(buffer))->rightlink;
		UnlockReleaseBuffer(buffer);

		if (nextBlockNo == targetRightBlockNo)
		{
			return true;
		}

		currentBlockNo = nextBlockNo;
	}

	return false;
}


static void
rumRepairLostPathOnIndex(Relation index, bool trackDataPages, bool dryrunMode)
{
	RumState rumState;
	int level = 0;
	initRumState(&rumState, index);
	CheckTreeAtLevel(&rumState, RUM_ROOT_BLKNO, level, trackDataPages, dryrunMode);
}


static void
RumRevivePage(Relation index, BlockNumber blockNumber, bool dryrunMode)
{
	Buffer buffer;
	Page page;
	GenericXLogState *state;

	OffsetNumber i, maxoff;
	bool hasChanges = false;
	Page tmppage;

	/* Check for interrupts before getting any buffer locks */
	CHECK_FOR_INTERRUPTS();
	buffer = ReadBufferExtended(index, MAIN_FORKNUM, blockNumber,
								RBM_NORMAL, NULL);
	LockBuffer(buffer, RUM_SHARE);

	page = BufferGetPage(buffer);

	if (PageIsNew(page))
	{
		UnlockReleaseBuffer(buffer);
		return;
	}

	if (!RumPageIsLeaf(page))
	{
		UnlockReleaseBuffer(buffer);
		return;
	}

	if (RumPageIsData(page))
	{
		if (RumDataPageEntryIsDead(page))
		{
			elog(dryrunMode ? NOTICE : DEBUG1,
				 "modifying block %u with updates for revive", blockNumber);
			if (!dryrunMode)
			{
				LockBuffer(buffer, RUM_UNLOCK);
				LockBuffer(buffer, RUM_EXCLUSIVE);
				state = GenericXLogStart(index);
				page = GenericXLogRegisterBuffer(state, buffer, 0);
				RumDataPageEntryRevive(page);
				GenericXLogFinish(state);
			}
		}

		UnlockReleaseBuffer(buffer);
		return;
	}

	/* Leaf entry page - need to walk tuples */
	/* First pass - walk with share lock to ensure we need to do something */
	maxoff = PageGetMaxOffsetNumber(page);
	for (i = FirstOffsetNumber; i <= maxoff; i++)
	{
		ItemId itemId = PageGetItemId(page, i);
		if (RumIndexEntryIsDead(itemId))
		{
			hasChanges = true;
			break;
		}
	}

	if (!hasChanges)
	{
		UnlockReleaseBuffer(buffer);
		return;
	}

	/* Relock it with exclusive lock and walk it */
	LockBuffer(buffer, RUM_UNLOCK);
	LockBuffer(buffer, RUM_EXCLUSIVE);
	page = BufferGetPage(buffer);
	tmppage = page;

	maxoff = PageGetMaxOffsetNumber(page);
	for (i = FirstOffsetNumber; i <= maxoff; i++)
	{
		ItemId itemId = PageGetItemId(tmppage, i);
		if (RumIndexEntryIsDead(itemId))
		{
			if (dryrunMode)
			{
				elog(NOTICE, "Would revive entry at offset %d on block %u", i,
					 blockNumber);
			}
			else
			{
				if (tmppage == page)
				{
					tmppage = PageGetTempPageCopy(page);
					itemId = PageGetItemId(tmppage, i);
				}

				RumIndexEntryRevive(itemId);
			}
		}
	}

	if (tmppage != page)
	{
		elog(dryrunMode ? NOTICE : DEBUG1, "modifying block %u with updates for revive",
			 blockNumber);
		if (!dryrunMode)
		{
			state = GenericXLogStart(index);
			page = GenericXLogRegisterBuffer(state, buffer, 0);
			PageRestoreTempPage(tmppage, page);
			GenericXLogFinish(state);
		}
	}

	UnlockReleaseBuffer(buffer);
}


static void
RumReviveAllPagesAndTuplesOnIndex(Relation rel, bool dryrunMode)
{
	BlockNumber scanblkno = RUM_ROOT_BLKNO;
	for (;;)
	{
		BlockNumber num_pages = 0;

		/* Get the current relation length */
		LockRelationForExtension(rel, ExclusiveLock);
		num_pages = RelationGetNumberOfBlocks(rel);
		UnlockRelationForExtension(rel, ExclusiveLock);

		/* Quit if we've scanned the whole relation */
		if (scanblkno >= num_pages)
		{
			break;
		}

		/* Iterate over pages, then loop back to recheck length */
		for (; scanblkno < num_pages; scanblkno++)
		{
			RumRevivePage(rel, scanblkno, dryrunMode);
		}
	}
}
