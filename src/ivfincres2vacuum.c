#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "commands/vacuum.h"
#include "common/hashfn.h"
#include "ivfincres2.h"
#include "storage/bufmgr.h"
#include "utils/relcache.h"

#if PG_VERSION_NUM >= 200000
#include "commands/progress.h"
#include "utils/backend_progress.h"
#endif

#if PG_VERSION_NUM >= 180000
#define vacuum_delay_point() vacuum_delay_point(false)
#endif

typedef struct DelSetEntry
{
	uint32		key;
	char		status;
}			DelSetEntry;

static inline uint32
DelSetHashKey(uint32 key)
{
	return murmurhash32(key);
}

#define SH_PREFIX delset
#define SH_ELEMENT_TYPE DelSetEntry
#define SH_KEY_TYPE uint32
#define SH_KEY key
#define SH_HASH_KEY(tb, key) DelSetHashKey(key)
#define SH_EQUAL(tb, a, b) ((a) == (b))
#define SH_SCOPE static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

typedef struct VacList
{
	OffsetNumber offno;
	BlockNumber startPage;
	BlockNumber dirStartPage;
	BlockNumber residualStartPage;
	BlockNumber residualDirStartPage;
	uint32		live_count;
	BlockNumber vectorInsert;
	BlockNumber residualInsert;
	BlockNumber chainStart[IVFINCRES2_MAX_INCLUDE_COLS];
	BlockNumber chainInsert[IVFINCRES2_MAX_INCLUDE_COLS];
	BlockNumber chainDirStart[IVFINCRES2_MAX_INCLUDE_COLS];
	uint32		removed;
	float4		min_residual;
	float4		max_residual;
	bool		has_residual_bounds;
}			VacList;

static inline void
UpdateProgress(int64 scannedBlocks, BlockNumber totalBlocks)
{
#if PG_VERSION_NUM >= 200000
	pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_DONE, Min(scannedBlocks, totalBlocks));
#else
	if (scannedBlocks == totalBlocks || (scannedBlocks % 1000000 == 0 && scannedBlocks < totalBlocks))
		ereport(DEBUG1, (errmsg("ivfincres2 vacuum progress: %.1f%%", 100.0 * Min(scannedBlocks, totalBlocks) / totalBlocks)));
#endif
}

static void
UpdateStandardDirEntry(Relation index, BlockNumber dirStart, BlockNumber targetBlk,
					   uint32 min_entry_id, uint32 max_entry_id, uint16 live_items)
{
	BlockNumber blk = dirStart;

	if (!BlockNumberIsValid(dirStart))
		return;

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;
		BlockNumber next;
		bool		updated = false;

		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Ivfincres2VectorDirEntry *ent = (Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == targetBlk)
			{
				GenericXLogState *state = GenericXLogStart(index);
				Page		image = GenericXLogRegisterBuffer(state, buf, 0);
				Ivfincres2VectorDirEntry *slot = (Ivfincres2VectorDirEntry *) PageGetItem(image, PageGetItemId(image, offno));

				slot->min_entry_id = min_entry_id;
				slot->max_entry_id = max_entry_id;
				slot->live_items = live_items;
				GenericXLogFinish(state);
				updated = true;
				break;
			}
		}

		next = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);

		if (updated)
			return;

		blk = next;
	}
}

static void
UpdateResDirEntry(Relation index, BlockNumber dirStart, BlockNumber targetBlk,
				  uint32 min_entry_id, uint32 max_entry_id,
				  float4 min_residual, float4 max_residual, uint16 live_items)
{
	BlockNumber blk = dirStart;

	if (!BlockNumberIsValid(dirStart))
		return;

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;
		BlockNumber next;
		bool		updated = false;

		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Ivfincres2ResDirEntry *ent = (Ivfincres2ResDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == targetBlk)
			{
				GenericXLogState *state = GenericXLogStart(index);
				Page		image = GenericXLogRegisterBuffer(state, buf, 0);
				Ivfincres2ResDirEntry *slot = (Ivfincres2ResDirEntry *) PageGetItem(image, PageGetItemId(image, offno));

				slot->min_entry_id = min_entry_id;
				slot->max_entry_id = max_entry_id;
				slot->min_residual = min_residual;
				slot->max_residual = max_residual;
				slot->live_items = live_items;
				GenericXLogFinish(state);
				updated = true;
				break;
			}
		}

		next = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);

		if (updated)
			return;

		blk = next;
	}
}

static void
VacuumOneListV2(Relation index, VacList *info, int includeCount,
				IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback,
				void *callback_state, BufferAccessStrategy bas,
				bool reportProgress, BlockNumber totalBlocks, int64 *scannedBlocks)
{
	delset_hash *dead = delset_create(CurrentMemoryContext, 128, NULL);
	BlockNumber searchPage = info->startPage;
	BlockNumber chainPage;

	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf;
		Page		page;
		GenericXLogState *state;
		OffsetNumber maxoffno;
		OffsetNumber deletable[MaxOffsetNumber];
		int			ndeletable;
		BlockNumber vectorBlk = searchPage;

		vacuum_delay_point();

		buf = ReadBufferExtended(index, MAIN_FORKNUM, searchPage, RBM_NORMAL, bas);
		LockBufferForCleanup(buf);

		state = GenericXLogStart(index);
		page = GenericXLogRegisterBuffer(state, buf, 0);
		maxoffno = PageGetMaxOffsetNumber(page);
		ndeletable = 0;

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Item		item = PageGetItem(page, PageGetItemId(page, offno));
			IndexTuple	itup = Ivfincres2EntryGetTuple(item);
			uint32		entry_id = Ivfincres2EntryGetId(item);

			if (callback(&itup->t_tid, callback_state))
			{
				bool		found;

				deletable[ndeletable++] = offno;
				delset_insert(dead, entry_id, &found);
				stats->tuples_removed++;
				info->removed++;
			}
			else
				stats->num_index_tuples++;
		}

		if (!BlockNumberIsValid(info->vectorInsert) &&
			(ndeletable > 0 || maxoffno < FirstOffsetNumber ||
			 PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
			info->vectorInsert = searchPage;

		searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (ndeletable > 0)
		{
			uint32		min_entry_id;
			uint32		max_entry_id;
			uint16		live_items;

			PageIndexMultiDelete(page, deletable, ndeletable);
			Ivfincres2PageOpaqueRecompute(page);

			min_entry_id = Ivfincres2PageGetOpaqueV2(page)->min_entry_id;
			max_entry_id = Ivfincres2PageGetOpaqueV2(page)->max_entry_id;
			live_items = Ivfincres2PageGetOpaqueV2(page)->live_items;

			GenericXLogFinish(state);
			UnlockReleaseBuffer(buf);

			UpdateStandardDirEntry(index, info->dirStartPage, vectorBlk,
								   min_entry_id, max_entry_id, live_items);
		}
		else
		{
			GenericXLogAbort(state);
			UnlockReleaseBuffer(buf);
		}

		if (reportProgress)
			UpdateProgress(++(*scannedBlocks), totalBlocks);
	}

	for (int c = 0; c < includeCount; c++)
	{
		searchPage = info->chainStart[c];
		chainPage = InvalidBlockNumber;

		while (BlockNumberIsValid(searchPage))
		{
			Buffer		buf;
			Page		page;
			GenericXLogState *state;
			OffsetNumber maxoffno;
			OffsetNumber deletable[MaxOffsetNumber];
			int			ndeletable;
			BlockNumber colBlk = searchPage;

			vacuum_delay_point();

			buf = ReadBufferExtended(index, MAIN_FORKNUM, searchPage, RBM_NORMAL, bas);
			LockBufferForCleanup(buf);

			state = GenericXLogStart(index);
			page = GenericXLogRegisterBuffer(state, buf, 0);
			maxoffno = PageGetMaxOffsetNumber(page);
			ndeletable = 0;

			for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
			{
				Item		item = PageGetItem(page, PageGetItemId(page, offno));
				uint32		entry_id = Ivfincres2EntryGetId(item);

				if (delset_lookup(dead, entry_id) != NULL)
					deletable[ndeletable++] = offno;
			}

			if (!BlockNumberIsValid(chainPage) &&
				(ndeletable > 0 || maxoffno < FirstOffsetNumber ||
				 PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
				chainPage = searchPage;

			searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;

			if (ndeletable > 0)
			{
				uint32		min_entry_id;
				uint32		max_entry_id;
				uint16		live_items;

				PageIndexMultiDelete(page, deletable, ndeletable);
				Ivfincres2PageOpaqueRecompute(page);

				min_entry_id = Ivfincres2PageGetOpaqueV2(page)->min_entry_id;
				max_entry_id = Ivfincres2PageGetOpaqueV2(page)->max_entry_id;
				live_items = Ivfincres2PageGetOpaqueV2(page)->live_items;

				GenericXLogFinish(state);
				UnlockReleaseBuffer(buf);

				UpdateStandardDirEntry(index, info->chainDirStart[c], colBlk,
									   min_entry_id, max_entry_id, live_items);
			}
			else
			{
				GenericXLogAbort(state);
				UnlockReleaseBuffer(buf);
			}

			if (reportProgress)
				UpdateProgress(++(*scannedBlocks), totalBlocks);
		}

		info->chainInsert[c] = chainPage;
	}

	searchPage = info->residualStartPage;
	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf;
		Page		page;
		GenericXLogState *state;
		OffsetNumber maxoffno;
		OffsetNumber deletable[MaxOffsetNumber];
		int			ndeletable;
		BlockNumber resBlk = searchPage;
		float4		pgMin = 0.0f;
		float4		pgMax = 0.0f;
		bool		hasPg = false;

		vacuum_delay_point();

		buf = ReadBufferExtended(index, MAIN_FORKNUM, searchPage, RBM_NORMAL, bas);
		LockBufferForCleanup(buf);

		state = GenericXLogStart(index);
		page = GenericXLogRegisterBuffer(state, buf, 0);
		maxoffno = PageGetMaxOffsetNumber(page);
		ndeletable = 0;

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			const Ivfincres2ResidualItem *rit =
				(const Ivfincres2ResidualItem *) PageGetItem(page, PageGetItemId(page, offno));

			if (delset_lookup(dead, rit->entry_id) != NULL)
				deletable[ndeletable++] = offno;
			else
			{
				if (!hasPg)
				{
					pgMin = rit->residual;
					pgMax = rit->residual;
					hasPg = true;
				}
				else
				{
					if (rit->residual < pgMin)
						pgMin = rit->residual;
					if (rit->residual > pgMax)
						pgMax = rit->residual;
				}
			}
		}

		if (hasPg)
		{
			if (!info->has_residual_bounds)
			{
				info->min_residual = pgMin;
				info->max_residual = pgMax;
				info->has_residual_bounds = true;
			}
			else
			{
				if (pgMin < info->min_residual)
					info->min_residual = pgMin;
				if (pgMax > info->max_residual)
					info->max_residual = pgMax;
			}
		}

		if (!BlockNumberIsValid(info->residualInsert) &&
			(ndeletable > 0 || maxoffno < FirstOffsetNumber ||
			 PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
			info->residualInsert = searchPage;

		searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (ndeletable > 0)
		{
			uint32		min_entry_id;
			uint32		max_entry_id;
			uint16		live_items;

			PageIndexMultiDelete(page, deletable, ndeletable);
			Ivfincres2PageOpaqueRecompute(page);

			min_entry_id = Ivfincres2PageGetOpaqueV2(page)->min_entry_id;
			max_entry_id = Ivfincres2PageGetOpaqueV2(page)->max_entry_id;
			live_items = Ivfincres2PageGetOpaqueV2(page)->live_items;

			GenericXLogFinish(state);
			UnlockReleaseBuffer(buf);

			UpdateResDirEntry(index, info->residualDirStartPage, resBlk,
							  min_entry_id, max_entry_id, pgMin, pgMax, live_items);
		}
		else
		{
			GenericXLogAbort(state);
			UnlockReleaseBuffer(buf);
		}

		if (reportProgress)
			UpdateProgress(++(*scannedBlocks), totalBlocks);
	}

	delset_destroy(dead);
}

static IndexBulkDeleteResult *
ivfincres2bulkdelete_v2(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
					   IndexBulkDeleteCallback callback, void *callback_state,
					   int includeCount, bool reportProgress,
					   BlockNumber totalBlocks, int64 scannedBlocks)
{
	Relation	index = info->index;
	BlockNumber blkno = IVFINCRES2_HEAD_BLKNO;
	BufferAccessStrategy bas = info->strategy;

	while (BlockNumberIsValid(blkno))
	{
		Buffer		cbuf;
		Page		cpage;
		OffsetNumber cmaxoffno;
		BlockNumber nextblkno;
		VacList    *lists;
		GenericXLogState *state;

		cbuf = ReadBuffer(index, blkno);
		LockBuffer(cbuf, BUFFER_LOCK_EXCLUSIVE);
		cpage = BufferGetPage(cbuf);
		cmaxoffno = PageGetMaxOffsetNumber(cpage);
		nextblkno = Ivfincres2PageGetOpaque(cpage)->nextblkno;

		lists = palloc0_array_checked(VacList, cmaxoffno);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(cpage, PageGetItemId(cpage, coffno));
			Ivfincres2IncludeChain *chains = Ivfincres2ListGetChains(list);
			VacList    *slot = &lists[coffno - FirstOffsetNumber];

			slot->offno = coffno;
			slot->startPage = list->startPage;
			slot->dirStartPage = list->dirStartPage;
			slot->residualStartPage = list->residualStartPage;
			slot->residualDirStartPage = list->residualDirStartPage;
			slot->live_count = list->live_count;
			slot->vectorInsert = InvalidBlockNumber;
			slot->residualInsert = InvalidBlockNumber;

			for (int c = 0; c < includeCount; c++)
			{
				slot->chainStart[c] = chains[c].startPage;
				slot->chainInsert[c] = InvalidBlockNumber;
				slot->chainDirStart[c] = chains[c].dirStartPage;
			}
		}

		if (reportProgress)
			UpdateProgress(++scannedBlocks, totalBlocks);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
			VacuumOneListV2(index, &lists[coffno - FirstOffsetNumber], includeCount,
							stats, callback, callback_state, bas,
							reportProgress, totalBlocks, &scannedBlocks);

		state = GenericXLogStart(index);
		cpage = GenericXLogRegisterBuffer(state, cbuf, 0);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			VacList    *slot = &lists[coffno - FirstOffsetNumber];
			Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(cpage, PageGetItemId(cpage, slot->offno));
			Ivfincres2IncludeChain *chains = Ivfincres2ListGetChains(list);

			if (slot->removed > 0)
			{
				if (list->live_count >= slot->removed)
					list->live_count -= slot->removed;
				else
					list->live_count = 0;
			}

			if (slot->has_residual_bounds)
			{
				list->min_residual = slot->min_residual;
				list->max_residual = slot->max_residual;
			}
			else
			{
				list->min_residual = 0.0f;
				list->max_residual = 0.0f;
			}

			if (BlockNumberIsValid(slot->vectorInsert))
				list->insertPage = slot->vectorInsert;
			if (BlockNumberIsValid(slot->residualInsert))
				list->residualInsertPage = slot->residualInsert;

			for (int c = 0; c < includeCount; c++)
			{
				if (BlockNumberIsValid(slot->chainInsert[c]))
					chains[c].insertPage = slot->chainInsert[c];
			}
		}

		GenericXLogFinish(state);
		UnlockReleaseBuffer(cbuf);
		pfree(lists);

		blkno = nextblkno;
	}

	if (reportProgress && scannedBlocks < totalBlocks)
		UpdateProgress(totalBlocks, totalBlocks);

	return stats;
}

IndexBulkDeleteResult *
ivfincres2bulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
					 IndexBulkDeleteCallback callback, void *callback_state)
{
	Relation	index = info->index;
	Ivfincres2MetaInfo meta;
	BlockNumber blkno = IVFINCRES2_HEAD_BLKNO;
	BufferAccessStrategy bas = info->strategy;
	BlockNumber totalBlocks = InvalidBlockNumber;
	int64		scannedBlocks = IVFINCRES2_HEAD_BLKNO;
#if PG_VERSION_NUM >= 200000
	bool		reportProgress = info->report_progress;
#else
	bool		reportProgress = message_level_is_interesting(DEBUG1);
#endif

	if (stats == NULL)
		stats = palloc0_object(IndexBulkDeleteResult);

	if (reportProgress)
	{
		totalBlocks = RelationGetNumberOfBlocks(index);
#if PG_VERSION_NUM >= 200000
		pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_TOTAL, totalBlocks);
#endif
	}

	Ivfincres2ReadMeta(index, &meta);

	if (meta.version == IVFINCRES2_VERSION_INCLUDE)
		return ivfincres2bulkdelete_v2(info, stats, callback, callback_state,
									   meta.includeCount, reportProgress,
									   totalBlocks, scannedBlocks);

	while (BlockNumberIsValid(blkno))
	{
		Buffer		cbuf;
		Page		cpage;
		OffsetNumber coffno;
		OffsetNumber cmaxoffno;
		BlockNumber listPages[MaxOffsetNumber];
		Ivfincres2ListInfo listInfo;

		cbuf = ReadBuffer(index, blkno);
		LockBuffer(cbuf, BUFFER_LOCK_SHARE);
		cpage = BufferGetPage(cbuf);
		cmaxoffno = PageGetMaxOffsetNumber(cpage);

		for (coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			Ivfincres2List list = (Ivfincres2List) PageGetItem(cpage, PageGetItemId(cpage, coffno));

			listPages[coffno - FirstOffsetNumber] = list->startPage;
		}

		listInfo.blkno = blkno;
		blkno = Ivfincres2PageGetOpaque(cpage)->nextblkno;

		UnlockReleaseBuffer(cbuf);

		if (reportProgress)
			UpdateProgress(++scannedBlocks, totalBlocks);

		for (coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			BlockNumber searchPage = listPages[coffno - FirstOffsetNumber];
			BlockNumber insertPage = InvalidBlockNumber;

			while (BlockNumberIsValid(searchPage))
			{
				Buffer		buf;
				Page		page;
				GenericXLogState *state;
				OffsetNumber offno;
				OffsetNumber maxoffno;
				OffsetNumber deletable[MaxOffsetNumber];
				int			ndeletable;

				vacuum_delay_point();

				buf = ReadBufferExtended(index, MAIN_FORKNUM, searchPage, RBM_NORMAL, bas);
				LockBufferForCleanup(buf);

				state = GenericXLogStart(index);
				page = GenericXLogRegisterBuffer(state, buf, 0);

				maxoffno = PageGetMaxOffsetNumber(page);
				ndeletable = 0;

				for (offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
				{
					IndexTuple	itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, offno));
					ItemPointer htup = &(itup->t_tid);

					if (callback(htup, callback_state))
					{
						deletable[ndeletable++] = offno;
						stats->tuples_removed++;
					}
					else
						stats->num_index_tuples++;
				}

				if (!BlockNumberIsValid(insertPage) && (ndeletable > 0 || maxoffno < FirstOffsetNumber || PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
					insertPage = searchPage;

				searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;

				if (ndeletable > 0)
				{
					PageIndexMultiDelete(page, deletable, ndeletable);
					GenericXLogFinish(state);
				}
				else
					GenericXLogAbort(state);

				UnlockReleaseBuffer(buf);

				if (reportProgress)
					UpdateProgress(++scannedBlocks, totalBlocks);
			}

			if (BlockNumberIsValid(insertPage))
			{
				listInfo.offno = coffno;
				Ivfincres2UpdateList(index, listInfo, insertPage, InvalidBlockNumber, InvalidBlockNumber, MAIN_FORKNUM);
			}
		}
	}

	return stats;
}

IndexBulkDeleteResult *
ivfincres2vacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
	Relation	rel = info->index;

	if (info->analyze_only)
		return stats;

	if (stats == NULL)
		return NULL;

	stats->num_pages = RelationGetNumberOfBlocks(rel);

	return stats;
}
