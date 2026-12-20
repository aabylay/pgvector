#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "commands/vacuum.h"
#include "common/hashfn.h"
#include "ivfincrabitq.h"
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
	BlockNumber sketchStartPage;
	uint32		live_count;
	BlockNumber vectorInsert;
	BlockNumber sketchInsert;
	BlockNumber chainStart[IVFINCRABITQ_MAX_INCLUDE_COLS];
	BlockNumber chainInsert[IVFINCRABITQ_MAX_INCLUDE_COLS];
	uint32		removed;
}			VacList;

static inline void
UpdateProgress(int64 scannedBlocks, BlockNumber totalBlocks)
{
#if PG_VERSION_NUM >= 200000
	pgstat_progress_update_param(PROGRESS_SCAN_BLOCKS_DONE, Min(scannedBlocks, totalBlocks));
#else
	if (scannedBlocks == totalBlocks || (scannedBlocks % 1000000 == 0 && scannedBlocks < totalBlocks))
		ereport(DEBUG1, (errmsg("ivfincrabitq vacuum progress: %.1f%%", 100.0 * Min(scannedBlocks, totalBlocks) / totalBlocks)));
#endif
}

static void
UpdateDirectoryEntry(Relation index, BlockNumber dirStart, BlockNumber vectorBlk,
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
			IvfincrabitqVectorDirEntry *ent = (IvfincrabitqVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == vectorBlk)
			{
				GenericXLogState *state = GenericXLogStart(index);
				Page		image = GenericXLogRegisterBuffer(state, buf, 0);
				IvfincrabitqVectorDirEntry *slot = (IvfincrabitqVectorDirEntry *) PageGetItem(image, PageGetItemId(image, offno));

				slot->min_entry_id = min_entry_id;
				slot->max_entry_id = max_entry_id;
				slot->live_items = live_items;
				GenericXLogFinish(state);
				updated = true;
				break;
			}
		}

		next = IvfincrabitqPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);

		if (updated)
			return;

		blk = next;
	}
}

static void
VacuumOneList(Relation index, VacList *info, int includeCount,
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
			IndexTuple	itup = IvfincrabitqEntryGetTuple(item);
			uint32		entry_id = IvfincrabitqEntryGetId(item);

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

		searchPage = IvfincrabitqPageGetOpaque(page)->nextblkno;

		if (ndeletable > 0)
		{
			uint32		min_entry_id;
			uint32		max_entry_id;
			uint16		live_items;

			PageIndexMultiDelete(page, deletable, ndeletable);
			IvfincrabitqPageOpaqueRecompute(page);

			min_entry_id = IvfincrabitqPageGetOpaque(page)->min_entry_id;
			max_entry_id = IvfincrabitqPageGetOpaque(page)->max_entry_id;
			live_items = IvfincrabitqPageGetOpaque(page)->live_items;

			GenericXLogFinish(state);
			UnlockReleaseBuffer(buf);

			UpdateDirectoryEntry(index, info->dirStartPage, vectorBlk,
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
				uint32		entry_id = IvfincrabitqEntryGetId(item);

				if (delset_lookup(dead, entry_id) != NULL)
					deletable[ndeletable++] = offno;
			}

			if (!BlockNumberIsValid(chainPage) &&
				(ndeletable > 0 || maxoffno < FirstOffsetNumber ||
				 PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
				chainPage = searchPage;

			searchPage = IvfincrabitqPageGetOpaque(page)->nextblkno;

			if (ndeletable > 0)
			{
				PageIndexMultiDelete(page, deletable, ndeletable);
				IvfincrabitqPageOpaqueRecompute(page);
				GenericXLogFinish(state);
			}
			else
				GenericXLogAbort(state);

			UnlockReleaseBuffer(buf);

			if (reportProgress)
				UpdateProgress(++(*scannedBlocks), totalBlocks);
		}

		info->chainInsert[c] = chainPage;
	}

	/* Pass 3: remove deleted entry_ids from sketch chain (§8) */
	searchPage = info->sketchStartPage;
	chainPage = InvalidBlockNumber;

	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf;
		Page		page;
		GenericXLogState *state;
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

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			IvfincrabitqSketchItem *item = (IvfincrabitqSketchItem *) PageGetItem(page, PageGetItemId(page, offno));

			if (delset_lookup(dead, item->entry_id) != NULL)
				deletable[ndeletable++] = offno;
		}

		if (!BlockNumberIsValid(chainPage) &&
			(ndeletable > 0 || maxoffno < FirstOffsetNumber ||
			 PageGetFreeSpace(page) >= ItemIdGetLength(PageGetItemId(page, FirstOffsetNumber))))
			chainPage = searchPage;

		searchPage = IvfincrabitqPageGetOpaque(page)->nextblkno;

		if (ndeletable > 0)
		{
			PageIndexMultiDelete(page, deletable, ndeletable);
			IvfincrabitqPageOpaqueRecompute(page);
			GenericXLogFinish(state);
		}
		else
			GenericXLogAbort(state);

		UnlockReleaseBuffer(buf);

		if (reportProgress)
			UpdateProgress(++(*scannedBlocks), totalBlocks);
	}

	info->sketchInsert = chainPage;

	delset_destroy(dead);
}

IndexBulkDeleteResult *
ivfincrabitqbulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats,
					   IndexBulkDeleteCallback callback, void *callback_state)
{
	Relation	index = info->index;
	IvfincrabitqMetaInfo meta;
	BlockNumber blkno = IVFINCRABITQ_HEAD_BLKNO;
	BufferAccessStrategy bas = info->strategy;
	BlockNumber totalBlocks = InvalidBlockNumber;
	int64		scannedBlocks = IVFINCRABITQ_HEAD_BLKNO;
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

	IvfincrabitqReadMeta(index, &meta);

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
		nextblkno = IvfincrabitqPageGetOpaque(cpage)->nextblkno;

		lists = palloc0_array_checked(VacList, cmaxoffno);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			IvfincrabitqListData *list = (IvfincrabitqListData *) PageGetItem(cpage, PageGetItemId(cpage, coffno));
			IvfincrabitqIncludeChain *chains = IvfincrabitqListGetChains(list);
			VacList    *slot = &lists[coffno - FirstOffsetNumber];

			slot->offno = coffno;
			slot->startPage = list->startPage;
			slot->dirStartPage = list->dirStartPage;
			slot->sketchStartPage = list->sketchChain.startPage;
			slot->live_count = list->live_count;
			slot->vectorInsert = InvalidBlockNumber;
			slot->sketchInsert = InvalidBlockNumber;

			for (int c = 0; c < meta.includeCount; c++)
			{
				slot->chainStart[c] = chains[c].startPage;
				slot->chainInsert[c] = InvalidBlockNumber;
			}
		}

		if (reportProgress)
			UpdateProgress(++scannedBlocks, totalBlocks);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
			VacuumOneList(index, &lists[coffno - FirstOffsetNumber], meta.includeCount,
						  stats, callback, callback_state, bas,
						  reportProgress, totalBlocks, &scannedBlocks);

		state = GenericXLogStart(index);
		cpage = GenericXLogRegisterBuffer(state, cbuf, 0);

		for (OffsetNumber coffno = FirstOffsetNumber; coffno <= cmaxoffno; coffno = OffsetNumberNext(coffno))
		{
			VacList    *slot = &lists[coffno - FirstOffsetNumber];
			IvfincrabitqListData *list = (IvfincrabitqListData *) PageGetItem(cpage, PageGetItemId(cpage, slot->offno));
			IvfincrabitqIncludeChain *chains = IvfincrabitqListGetChains(list);

			if (slot->removed > 0)
			{
				if (list->live_count >= slot->removed)
					list->live_count -= slot->removed;
				else
					list->live_count = 0;
			}

			if (BlockNumberIsValid(slot->vectorInsert))
				list->insertPage = slot->vectorInsert;

			if (BlockNumberIsValid(slot->sketchInsert))
				list->sketchChain.insertPage = slot->sketchInsert;

			for (int c = 0; c < meta.includeCount; c++)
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
ivfincrabitqvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats)
{
	Relation	rel = info->index;

	if (info->analyze_only)
		return stats;

	if (stats == NULL)
		return NULL;

	stats->num_pages = RelationGetNumberOfBlocks(rel);

	return stats;
}
