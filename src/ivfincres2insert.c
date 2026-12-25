#include "postgres.h"

#include <float.h>
#include <math.h>

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "fmgr.h"
#include "ivfincres2.h"
#include "nodes/execnodes.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "vecutils.h"

static void
FindInsertPage(Relation index, Datum *values, int version, int includeCount, int dimensions,
			   BlockNumber *insertPage, Ivfincres2ListInfo *listInfo, float4 *residualOut)
{
	double		minDistance = DBL_MAX;
	BlockNumber nextblkno = IVFINCRES2_HEAD_BLKNO;
	bool		chosen = false;
	FmgrInfo   *procinfo;
	Oid			collation;
	float4		bestResidual = 0.0f;

	listInfo->blkno = nextblkno;
	listInfo->offno = FirstOffsetNumber;

	procinfo = index_getprocinfo(index, 1, IVFINCRES2_DISTANCE_PROC);
	collation = index->rd_indcollation[0];

	while (BlockNumberIsValid(nextblkno))
	{
		Buffer		cbuf;
		Page		cpage;
		OffsetNumber maxoffno;

		cbuf = ReadBuffer(index, nextblkno);
		LockBuffer(cbuf, BUFFER_LOCK_SHARE);
		cpage = BufferGetPage(cbuf);
		maxoffno = PageGetMaxOffsetNumber(cpage);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Ivfincres2List list;
			double		distance;
			Pointer		center;

			list = (Ivfincres2List) PageGetItem(cpage, PageGetItemId(cpage, offno));

			if (version == IVFINCRES2_VERSION_INCLUDE)
				center = (Pointer) Ivfincres2ListGetCenter((Ivfincres2ListDataV2 *) list, includeCount);
			else
				center = (Pointer) &list->center;

			distance = DatumGetFloat8(FunctionCall2Coll(procinfo, collation, values[0], PointerGetDatum(center)));

			if (!chosen || distance < minDistance)
			{
				*insertPage = list->insertPage;
				listInfo->blkno = nextblkno;
				listInfo->offno = offno;
				minDistance = distance;
				chosen = true;

				if (version == IVFINCRES2_VERSION_INCLUDE)
				{
					Vector	   *v = (Vector *) DatumGetPointer(values[0]);
					Vector	   *c = (Vector *) center;

					bestResidual = (float4) sqrt((double) VectorL2SquaredDistance(dimensions, v->x, c->x));
				}
			}
		}

		nextblkno = Ivfincres2PageGetOpaque(cpage)->nextblkno;
		UnlockReleaseBuffer(cbuf);
	}

	if (residualOut != NULL)
		*residualOut = bestResidual;
}

static void
InsertTuple(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid)
{
	const		Ivfincres2TypeInfo *typeInfo = Ivfincres2GetTypeInfo(index);
	Oid			collation = index->rd_indcollation[0];
	int			dimensions;
	IndexTuple	itup;
	Datum		value;
	FmgrInfo   *normprocinfo;
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Size		itemsz;
	BlockNumber insertPage = InvalidBlockNumber;
	Ivfincres2ListInfo listInfo;
	BlockNumber originalInsertPage;

	value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_NORM_PROC);
	if (normprocinfo != NULL)
	{
		if (!Ivfincres2CheckNorm(normprocinfo, collation, value))
			return;

		value = Ivfincres2NormValue(typeInfo, collation, value);
	}

	Ivfincres2GetMetaPageInfo(index, NULL, &dimensions);
	Ivfincres2CheckDim(dimensions, typeInfo, collation, value);

	FindInsertPage(index, &value, IVFINCRES2_VERSION, 0, dimensions, &insertPage, &listInfo, NULL);
	Assert(BlockNumberIsValid(insertPage));
	originalInsertPage = insertPage;

	itup = index_form_tuple(RelationGetDescr(index), &value, isnull);
	itup->t_tid = *heap_tid;

	itemsz = MAXALIGN(IndexTupleSize(itup));
	Assert(itemsz <= BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - MAXALIGN(sizeof(Ivfincres2PageOpaqueData)) - sizeof(ItemIdData));

	for (;;)
	{
		buf = ReadBuffer(index, insertPage);
		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);

		state = GenericXLogStart(index);
		page = GenericXLogRegisterBuffer(state, buf, 0);

		if (PageGetFreeSpace(page) >= itemsz)
			break;

		insertPage = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (BlockNumberIsValid(insertPage))
		{
			GenericXLogAbort(state);
			UnlockReleaseBuffer(buf);
		}
		else
		{
			Buffer		newbuf;
			Page		newpage;

			LockRelationForExtension(index, ExclusiveLock);
			newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			newpage = GenericXLogRegisterBuffer(state, newbuf, GENERIC_XLOG_FULL_IMAGE);
			Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION);

			insertPage = BufferGetBlockNumber(newbuf);
			Ivfincres2PageGetOpaque(page)->nextblkno = insertPage;

			GenericXLogFinish(state);
			UnlockReleaseBuffer(buf);

			state = GenericXLogStart(index);
			buf = newbuf;
			page = GenericXLogRegisterBuffer(state, buf, 0);
			break;
		}
	}

	if (PageAddItem(page, (Item) itup, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	Ivfincres2CommitBuffer(buf, state);

	if (insertPage != originalInsertPage)
		Ivfincres2UpdateList(index, listInfo, insertPage, originalInsertPage, InvalidBlockNumber, MAIN_FORKNUM);
}

typedef struct InsertWal
{
	GenericXLogState *state;
	Buffer		extra[MAX_GENERIC_XLOG_PAGES];
	int			nextra;
}			InsertWal;

static void
InsertWalInit(InsertWal *wal, Relation index)
{
	wal->state = GenericXLogStart(index);
	wal->nextra = 0;
}

static Page
InsertWalRegister(InsertWal *wal, Buffer buf, int flags)
{
	int			i;

	for (i = 0; i < wal->nextra; i++)
	{
		if (wal->extra[i] == buf)
			break;
	}

	if (i == wal->nextra)
	{
		if (wal->nextra >= MAX_GENERIC_XLOG_PAGES)
			elog(ERROR, "too many ivfincres2 pages in one insert");
		wal->extra[wal->nextra++] = buf;
	}

	return GenericXLogRegisterBuffer(wal->state, buf, flags);
}

static void
InsertWalFinish(InsertWal *wal)
{
	GenericXLogFinish(wal->state);
	wal->state = NULL;

	for (int i = 0; i < wal->nextra; i++)
		UnlockReleaseBuffer(wal->extra[i]);

	wal->nextra = 0;
}

static void
PatchListHwmAndBounds(Relation index, Buffer listbuf, OffsetNumber offno,
					  uint32 entry_id, float4 residual)
{
	GenericXLogState *state = GenericXLogStart(index);
	Page		page = GenericXLogRegisterBuffer(state, listbuf, 0);
	Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(page, PageGetItemId(page, offno));

	if (list->live_count == 0)
	{
		list->min_residual = residual;
		list->max_residual = residual;
	}
	else
	{
		if (residual < list->min_residual)
			list->min_residual = residual;
		if (residual > list->max_residual)
			list->max_residual = residual;
	}

	if (entry_id > 0 && (residual < list->max_residual || list->live_count < entry_id))
		list->residual_sorted = 0;

	list->entry_hwm = entry_id + 1;
	list->live_count++;
	GenericXLogFinish(state);
}

typedef enum ChainKind
{
	CHAIN_VECTOR = 0,
	CHAIN_COLUMN = 1,
	CHAIN_RESIDUAL = 2
}			ChainKind;

static void
PatchChainPointer(Relation index, Buffer listbuf, OffsetNumber offno, int chainIndex,
				  ChainKind kind, BlockNumber startPage, bool updateStart,
				  BlockNumber insertPage, BlockNumber originalInsert)
{
	GenericXLogState *state = GenericXLogStart(index);
	Page		page = GenericXLogRegisterBuffer(state, listbuf, 0);
	Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(page, PageGetItemId(page, offno));
	BlockNumber *startp;
	BlockNumber *insertp;
	bool		changed = false;

	if (kind == CHAIN_VECTOR)
	{
		startp = &list->startPage;
		insertp = &list->insertPage;
	}
	else if (kind == CHAIN_RESIDUAL)
	{
		startp = &list->residualStartPage;
		insertp = &list->residualInsertPage;
	}
	else
	{
		Ivfincres2IncludeChain *chain = &Ivfincres2ListGetChains(list)[chainIndex];

		startp = &chain->startPage;
		insertp = &chain->insertPage;
	}

	if (updateStart && *startp != startPage)
	{
		*startp = startPage;
		changed = true;
	}

	if (BlockNumberIsValid(insertPage) && *insertp != insertPage &&
		(!BlockNumberIsValid(originalInsert) || insertPage >= originalInsert))
	{
		*insertp = insertPage;
		changed = true;
	}

	if (changed)
		GenericXLogFinish(state);
	else
		GenericXLogAbort(state);
}

static bool
FindStandardDirEntry(Relation index, BlockNumber dirStart, BlockNumber targetBlk,
					 Buffer *bufOut, OffsetNumber *offOut, bool *lastHasSpace, Size entrySize)
{
	BlockNumber blk = dirStart;

	*bufOut = InvalidBuffer;
	*offOut = InvalidOffsetNumber;
	*lastHasSpace = false;

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;
		BlockNumber next;

		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Ivfincres2VectorDirEntry *ent = (Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == targetBlk)
			{
				*bufOut = buf;
				*offOut = offno;
				return true;
			}
		}

		next = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (!BlockNumberIsValid(next))
		{
			*bufOut = buf;
			*lastHasSpace = PageGetFreeSpace(page) >= entrySize;
			return false;
		}

		UnlockReleaseBuffer(buf);
		blk = next;
	}

	return false;
}

static void
DirBumpEntry(Ivfincres2VectorDirEntry *ent, uint32 entry_id)
{
	if (ent->live_items == 0)
	{
		ent->min_entry_id = entry_id;
		ent->max_entry_id = entry_id;
		ent->live_items = 1;
		return;
	}

	if (entry_id < ent->min_entry_id)
		ent->min_entry_id = entry_id;
	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	ent->live_items++;
}

static void
ResDirBumpEntry(Ivfincres2ResDirEntry *ent, uint32 entry_id, float4 residual)
{
	if (ent->live_items == 0)
	{
		ent->min_entry_id = entry_id;
		ent->max_entry_id = entry_id;
		ent->min_residual = residual;
		ent->max_residual = residual;
		ent->live_items = 1;
		return;
	}

	if (entry_id < ent->min_entry_id)
		ent->min_entry_id = entry_id;
	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	if (residual < ent->min_residual)
		ent->min_residual = residual;
	if (residual > ent->max_residual)
		ent->max_residual = residual;
	ent->live_items++;
}

static void
AttachStandardDirectory(Relation index, InsertWal *wal, Buffer listbuf, OffsetNumber listoff,
						ChainKind kind, int chainIndex,
						BlockNumber targetBlk, uint32 entry_id)
{
	Page		lpage = BufferGetPage(listbuf);
	Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(lpage, PageGetItemId(lpage, listoff));
	BlockNumber dirStart = (kind == CHAIN_VECTOR) ? list->dirStartPage :
		Ivfincres2ListGetChains(list)[chainIndex].dirStartPage;
	Ivfincres2VectorDirEntry ent;
	Size		entSize = MAXALIGN(sizeof(ent));

	ent.blkno = targetBlk;
	ent.min_entry_id = entry_id;
	ent.max_entry_id = entry_id;
	ent.live_items = 1;
	ent.unused = 0;

	if (BlockNumberIsValid(dirStart))
	{
		Buffer		dbuf;
		OffsetNumber offno;
		bool		lastHasSpace;
		bool		found;

		found = FindStandardDirEntry(index, dirStart, targetBlk, &dbuf, &offno, &lastHasSpace, entSize);

		if (found)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);
			Ivfincres2VectorDirEntry *slot = (Ivfincres2VectorDirEntry *) PageGetItem(dpage, PageGetItemId(dpage, offno));

			DirBumpEntry(slot, entry_id);
			return;
		}

		if (lastHasSpace)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);

			if (PageAddItem(dpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}

		{
			Buffer		newbuf;
			Page		newpage;
			Page		oldpage;

			LockRelationForExtension(index, ExclusiveLock);
			newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			oldpage = InsertWalRegister(wal, dbuf, 0);
			newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
			Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION_INCLUDE);
			Ivfincres2PageGetOpaque(oldpage)->nextblkno = BufferGetBlockNumber(newbuf);

			if (PageAddItem(newpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}
	}

	{
		Buffer		newbuf;
		Page		newpage;
		Page		patched;
		Ivfincres2ListDataV2 *patchedList;

		LockRelationForExtension(index, ExclusiveLock);
		newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
		UnlockRelationForExtension(index, ExclusiveLock);

		newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
		Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION_INCLUDE);

		if (PageAddItem(newpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		patched = GenericXLogRegisterBuffer(wal->state, listbuf, 0);
		patchedList = (Ivfincres2ListDataV2 *) PageGetItem(patched, PageGetItemId(patched, listoff));
		if (kind == CHAIN_VECTOR)
			patchedList->dirStartPage = BufferGetBlockNumber(newbuf);
		else
		{
			Ivfincres2IncludeChain *chain = &Ivfincres2ListGetChains(patchedList)[chainIndex];

			chain->dirStartPage = BufferGetBlockNumber(newbuf);
			chain->dirInsertPage = BufferGetBlockNumber(newbuf);
		}
	}
}

static bool
FindResDirEntry(Relation index, BlockNumber dirStart, BlockNumber targetBlk,
				Buffer *bufOut, OffsetNumber *offOut, bool *lastHasSpace, Size entrySize)
{
	BlockNumber blk = dirStart;

	*bufOut = InvalidBuffer;
	*offOut = InvalidOffsetNumber;
	*lastHasSpace = false;

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;
		BlockNumber next;

		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Ivfincres2ResDirEntry *ent = (Ivfincres2ResDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == targetBlk)
			{
				*bufOut = buf;
				*offOut = offno;
				return true;
			}
		}

		next = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (!BlockNumberIsValid(next))
		{
			*bufOut = buf;
			*lastHasSpace = PageGetFreeSpace(page) >= entrySize;
			return false;
		}

		UnlockReleaseBuffer(buf);
		blk = next;
	}

	return false;
}

static void
AttachResidualDirectory(Relation index, InsertWal *wal, Buffer listbuf, OffsetNumber listoff,
						  BlockNumber targetBlk, uint32 entry_id, float4 residual)
{
	Page		lpage = BufferGetPage(listbuf);
	Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(lpage, PageGetItemId(lpage, listoff));
	BlockNumber dirStart = list->residualDirStartPage;
	Ivfincres2ResDirEntry ent;
	Size		entSize = MAXALIGN(sizeof(ent));

	ent.blkno = targetBlk;
	ent.min_entry_id = entry_id;
	ent.max_entry_id = entry_id;
	ent.min_residual = residual;
	ent.max_residual = residual;
	ent.live_items = 1;
	ent.unused = 0;

	if (BlockNumberIsValid(dirStart))
	{
		Buffer		dbuf;
		OffsetNumber offno;
		bool		lastHasSpace;
		bool		found;

		found = FindResDirEntry(index, dirStart, targetBlk, &dbuf, &offno, &lastHasSpace, entSize);

		if (found)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);
			Ivfincres2ResDirEntry *slot = (Ivfincres2ResDirEntry *) PageGetItem(dpage, PageGetItemId(dpage, offno));

			ResDirBumpEntry(slot, entry_id, residual);
			return;
		}

		if (lastHasSpace)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);

			if (PageAddItem(dpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}

		{
			Buffer		newbuf;
			Page		newpage;
			Page		oldpage;

			LockRelationForExtension(index, ExclusiveLock);
			newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			oldpage = InsertWalRegister(wal, dbuf, 0);
			newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
			Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION_INCLUDE);
			Ivfincres2PageGetOpaque(oldpage)->nextblkno = BufferGetBlockNumber(newbuf);

			if (PageAddItem(newpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}
	}

	{
		Buffer		newbuf;
		Page		newpage;
		Page		patched;
		Ivfincres2ListDataV2 *patchedList;

		LockRelationForExtension(index, ExclusiveLock);
		newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
		UnlockRelationForExtension(index, ExclusiveLock);

		newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
		Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION_INCLUDE);

		if (PageAddItem(newpage, (Item) &ent, entSize, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		patched = GenericXLogRegisterBuffer(wal->state, listbuf, 0);
		patchedList = (Ivfincres2ListDataV2 *) PageGetItem(patched, PageGetItemId(patched, listoff));
		patchedList->residualDirStartPage = BufferGetBlockNumber(newbuf);
	}
}

static void
WriteEntryOnChain(Relation index, Buffer listbuf, OffsetNumber listoff, int chainIndex,
				  ChainKind kind, Item item, Size itemsz, uint32 entry_id, float4 residual,
				  BlockNumber *blkOut, OffsetNumber *offOut)
{
	Page		raw = BufferGetPage(listbuf);
	Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) PageGetItem(raw, PageGetItemId(raw, listoff));
	BlockNumber startPage;
	BlockNumber insertPage;
	BlockNumber originalInsert;
	bool		updateStart = false;
	InsertWal	wal;
	Buffer		buf;
	Page		page;
	OffsetNumber offno;

	if (kind == CHAIN_VECTOR)
	{
		startPage = list->startPage;
		insertPage = list->insertPage;
	}
	else if (kind == CHAIN_RESIDUAL)
	{
		startPage = list->residualStartPage;
		insertPage = list->residualInsertPage;
	}
	else
	{
		Ivfincres2IncludeChain *chain = &Ivfincres2ListGetChains(list)[chainIndex];

		startPage = chain->startPage;
		insertPage = chain->insertPage;
	}

	originalInsert = insertPage;

	if (!BlockNumberIsValid(insertPage))
	{
		Page		patched;
		Ivfincres2ListDataV2 *patchedList;

		LockRelationForExtension(index, ExclusiveLock);
		buf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
		UnlockRelationForExtension(index, ExclusiveLock);

		InsertWalInit(&wal, index);
		page = InsertWalRegister(&wal, buf, GENERIC_XLOG_FULL_IMAGE);
		Ivfincres2InitPage(buf, page, IVFINCRES2_VERSION_INCLUDE);
		insertPage = BufferGetBlockNumber(buf);
		startPage = insertPage;

		offno = PageAddItem(page, item, itemsz, InvalidOffsetNumber, false, false);
		if (offno == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		Ivfincres2PageOpaqueAdd(page, entry_id);

		patched = GenericXLogRegisterBuffer(wal.state, listbuf, 0);
		patchedList = (Ivfincres2ListDataV2 *) PageGetItem(patched, PageGetItemId(patched, listoff));

		if (kind == CHAIN_VECTOR)
		{
			patchedList->startPage = startPage;
			patchedList->insertPage = insertPage;
		}
		else if (kind == CHAIN_RESIDUAL)
		{
			patchedList->residualStartPage = startPage;
			patchedList->residualInsertPage = insertPage;
		}
		else
		{
			Ivfincres2IncludeChain *chain = &Ivfincres2ListGetChains(patchedList)[chainIndex];

			chain->startPage = startPage;
			chain->insertPage = insertPage;
		}

		if (kind == CHAIN_RESIDUAL)
			AttachResidualDirectory(index, &wal, listbuf, listoff, insertPage, entry_id, residual);
		else
			AttachStandardDirectory(index, &wal, listbuf, listoff, kind, chainIndex, insertPage, entry_id);

		InsertWalFinish(&wal);

		if (blkOut != NULL)
			*blkOut = insertPage;
		if (offOut != NULL)
			*offOut = offno;
		return;
	}

	for (;;)
	{
		buf = ReadBuffer(index, insertPage);
		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		InsertWalInit(&wal, index);
		page = GenericXLogRegisterBuffer(wal.state, buf, 0);

		if (PageGetFreeSpace(page) >= itemsz)
			break;

		insertPage = Ivfincres2PageGetOpaque(page)->nextblkno;

		if (BlockNumberIsValid(insertPage))
		{
			GenericXLogAbort(wal.state);
			UnlockReleaseBuffer(buf);
		}
		else
		{
			Buffer		newbuf;
			Page		newpage;

			LockRelationForExtension(index, ExclusiveLock);
			newbuf = Ivfincres2NewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			newpage = GenericXLogRegisterBuffer(wal.state, newbuf, GENERIC_XLOG_FULL_IMAGE);
			Ivfincres2InitPage(newbuf, newpage, IVFINCRES2_VERSION_INCLUDE);
			insertPage = BufferGetBlockNumber(newbuf);
			Ivfincres2PageGetOpaque(page)->nextblkno = insertPage;

			GenericXLogFinish(wal.state);
			UnlockReleaseBuffer(buf);

			InsertWalInit(&wal, index);
			buf = newbuf;
			page = GenericXLogRegisterBuffer(wal.state, buf, 0);
			break;
		}
	}

	offno = PageAddItem(page, item, itemsz, InvalidOffsetNumber, false, false);
	if (offno == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	Ivfincres2PageOpaqueAdd(page, entry_id);

	if (kind == CHAIN_RESIDUAL)
		AttachResidualDirectory(index, &wal, listbuf, listoff, insertPage, entry_id, residual);
	else
		AttachStandardDirectory(index, &wal, listbuf, listoff, kind, chainIndex, insertPage, entry_id);

	GenericXLogFinish(wal.state);
	UnlockReleaseBuffer(buf);

	for (int i = 0; i < wal.nextra; i++)
		UnlockReleaseBuffer(wal.extra[i]);
	wal.nextra = 0;

	if (updateStart || insertPage != originalInsert)
		PatchChainPointer(index, listbuf, listoff, chainIndex, kind,
						  startPage, updateStart, insertPage, originalInsert);

	if (blkOut != NULL)
		*blkOut = insertPage;
	if (offOut != NULL)
		*offOut = offno;
}

static void
InsertTupleV2(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid,
			  Ivfincres2MetaInfo *meta)
{
	const		Ivfincres2TypeInfo *typeInfo = Ivfincres2GetTypeInfo(index);
	FmgrInfo   *normprocinfo;
	Datum		value;
	int			includeCount = meta->includeCount;
	TupleDesc	vectorDesc;
	TupleDesc  *colDesc;
	IndexTuple	vectorTup;
	IndexTuple *colTups;
	BlockNumber insertPage = InvalidBlockNumber;
	Ivfincres2ListInfo listInfo;
	Buffer		listbuf;
	Page		lpage;
	Ivfincres2ListDataV2 *list;
	uint32		entry_id;
	float4		residual = 0.0f;
	BlockNumber vecBlk = InvalidBlockNumber;
	OffsetNumber vecOff = InvalidOffsetNumber;
	Oid			collation = index->rd_indcollation[0];

	value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_NORM_PROC);
	if (normprocinfo != NULL)
	{
		if (!Ivfincres2CheckNorm(normprocinfo, collation, value))
			return;

		value = Ivfincres2NormValue(typeInfo, collation, value);
	}

	Ivfincres2CheckDim(meta->dimensions, typeInfo, collation, value);

	colDesc = palloc_array_checked(TupleDesc, includeCount);
	colTups = palloc_array_checked(IndexTuple, includeCount);

	for (int c = 0; c < includeCount; c++)
	{
		Form_pg_attribute att = TupleDescAttr(RelationGetDescr(index), c + 1);
		bool		colnull = isnull[c + 1];
		Datum		colval = Ivfincres2PrepareIncludeDatum(att, values[c + 1], colnull);

		colDesc[c] = Ivfincres2OneColumnDesc(index, (AttrNumber) (c + 2));
		colTups[c] = Ivfincres2FormColumnTuple(colDesc[c], colval, colnull, heap_tid);
	}

	vectorDesc = Ivfincres2OneColumnDesc(index, 1);
	vectorTup = Ivfincres2FormColumnTuple(vectorDesc, value, false, heap_tid);

	FindInsertPage(index, &value, IVFINCRES2_VERSION_INCLUDE, includeCount, meta->dimensions,
				   &insertPage, &listInfo, &residual);

	listbuf = ReadBuffer(index, listInfo.blkno);
	LockBuffer(listbuf, BUFFER_LOCK_EXCLUSIVE);
	lpage = BufferGetPage(listbuf);
	list = (Ivfincres2ListDataV2 *) PageGetItem(lpage, PageGetItemId(lpage, listInfo.offno));
	entry_id = list->entry_hwm;

	PatchListHwmAndBounds(index, listbuf, listInfo.offno, entry_id, residual);

	for (int c = 0; c < includeCount; c++)
	{
		Size		itemsz;
		char	   *item = Ivfincres2FormEntryItem(entry_id, colTups[c], &itemsz);

		WriteEntryOnChain(index, listbuf, listInfo.offno, c, CHAIN_COLUMN,
						  (Item) item, itemsz, entry_id, residual, NULL, NULL);
		pfree(item);
		pfree(colTups[c]);
		FreeTupleDesc(colDesc[c]);
	}

	{
		Size		itemsz;
		char	   *item = Ivfincres2FormEntryItem(entry_id, vectorTup, &itemsz);

		WriteEntryOnChain(index, listbuf, listInfo.offno, 0, CHAIN_VECTOR,
						  (Item) item, itemsz, entry_id, residual, &vecBlk, &vecOff);
		pfree(item);
	}

	{
		Ivfincres2ResidualItem ritem;

		memset(&ritem, 0, sizeof(ritem));
		ritem.residual = residual;
		ritem.entry_id = entry_id;
		ritem.blkno = vecBlk;
		ritem.offno = vecOff;
		ritem.tid = *heap_tid;
		WriteEntryOnChain(index, listbuf, listInfo.offno, 0, CHAIN_RESIDUAL,
						  (Item) &ritem, MAXALIGN(sizeof(ritem)), entry_id, residual, NULL, NULL);
	}

	UnlockReleaseBuffer(listbuf);

	pfree(vectorTup);
	FreeTupleDesc(vectorDesc);
	pfree(colTups);
	pfree(colDesc);
}

bool
ivfincres2insert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid,
				 Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo)
{
	MemoryContext oldCtx;
	MemoryContext insertCtx;

	if (isnull[0])
		return false;

	insertCtx = AllocSetContextCreate(CurrentMemoryContext,
									  "Ivfincres2 insert temporary context",
									  ALLOCSET_DEFAULT_SIZES);
	oldCtx = MemoryContextSwitchTo(insertCtx);

	{
		Ivfincres2MetaInfo meta;

		Ivfincres2ReadMeta(index, &meta);
		if (meta.version == IVFINCRES2_VERSION_INCLUDE)
			InsertTupleV2(index, values, isnull, heap_tid, &meta);
		else
			InsertTuple(index, values, isnull, heap_tid);
	}

	MemoryContextSwitchTo(oldCtx);
	MemoryContextDelete(insertCtx);

	return false;
}
