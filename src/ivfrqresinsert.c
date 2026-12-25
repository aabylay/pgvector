#include "postgres.h"

#include <float.h>

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "fmgr.h"
#include "ivfrqres.h"
#include "nodes/execnodes.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "vecutils.h"

typedef enum ChainKind
{
	CHAIN_VECTOR = 0,
	CHAIN_INCLUDE = 1,
	CHAIN_SKETCH = 2
}			ChainKind;

static void
FindInsertPage(Relation index, int dimensions, bool isL2, float *vRot,
			   int includeCount, IvfrqresListInfo *listInfo, float *cRotOut)
{
	double		minDistance = DBL_MAX;
	BlockNumber nextblkno = IVFRQRES_HEAD_BLKNO;
	bool		chosen = false;

	listInfo->blkno = nextblkno;
	listInfo->offno = FirstOffsetNumber;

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
			IvfrqresListData *list = (IvfrqresListData *) PageGetItem(cpage, PageGetItemId(cpage, offno));
			Vector	   *center = IvfrqresListGetCenter(list, includeCount);
			double		distance;

			if (isL2)
				distance = (double) VectorL2SquaredDistance(dimensions, vRot, center->x);
			else
				distance = (double) -VectorInnerProduct(dimensions, vRot, center->x);

			if (!chosen || distance < minDistance)
			{
				listInfo->blkno = nextblkno;
				listInfo->offno = offno;
				minDistance = distance;
				chosen = true;
				memcpy(cRotOut, center->x, mul_size((Size) dimensions, sizeof(float)));
			}
		}

		nextblkno = IvfrqresPageGetOpaque(cpage)->nextblkno;
		UnlockReleaseBuffer(cbuf);
	}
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
			elog(ERROR, "too many ivfrqres pages in one insert");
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
PatchListHwm(Relation index, Buffer listbuf, OffsetNumber offno, uint32 entry_id)
{
	GenericXLogState *state = GenericXLogStart(index);
	Page		page = GenericXLogRegisterBuffer(state, listbuf, 0);
	IvfrqresListData *list = (IvfrqresListData *) PageGetItem(page, PageGetItemId(page, offno));

	list->entry_hwm = entry_id + 1;
	list->live_count++;
	GenericXLogFinish(state);
}

static void
PatchChainPointer(Relation index, Buffer listbuf, OffsetNumber offno, int chainIndex,
				  ChainKind kind, BlockNumber startPage, bool updateStart,
				  BlockNumber insertPage, BlockNumber originalInsert)
{
	GenericXLogState *state = GenericXLogStart(index);
	Page		page = GenericXLogRegisterBuffer(state, listbuf, 0);
	IvfrqresListData *list = (IvfrqresListData *) PageGetItem(page, PageGetItemId(page, offno));
	BlockNumber *startp;
	BlockNumber *insertp;
	bool		changed = false;

	if (kind == CHAIN_VECTOR)
	{
		startp = &list->startPage;
		insertp = &list->insertPage;
	}
	else if (kind == CHAIN_SKETCH)
	{
		startp = &list->sketchChain.startPage;
		insertp = &list->sketchChain.insertPage;
	}
	else
	{
		IvfrqresIncludeChain *chain = &IvfrqresListGetChains(list)[chainIndex];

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
FindDirEntry(Relation index, BlockNumber dirStart, BlockNumber vectorBlk,
			 Buffer *bufOut, OffsetNumber *offOut, bool *lastHasSpace)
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
			IvfrqresVectorDirEntry *ent = (IvfrqresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->blkno == vectorBlk)
			{
				*bufOut = buf;
				*offOut = offno;
				return true;
			}
		}

		next = IvfrqresPageGetOpaque(page)->nextblkno;

		if (!BlockNumberIsValid(next))
		{
			*bufOut = buf;
			*lastHasSpace = PageGetFreeSpace(page) >= sizeof(IvfrqresVectorDirEntry);
			return false;
		}

		UnlockReleaseBuffer(buf);
		blk = next;
	}

	return false;
}

static void
DirBumpEntry(IvfrqresVectorDirEntry *ent, uint32 entry_id)
{
	if (ent->live_items == 0)
	{
		ent->min_entry_id = entry_id;
		ent->max_entry_id = entry_id;
		ent->live_items = 1;
		return;
	}

	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	ent->live_items++;
}

static void
AttachDirectory(Relation index, InsertWal *wal, Buffer listbuf, OffsetNumber listoff,
				BlockNumber vectorBlk, uint32 entry_id)
{
	Page		lpage = BufferGetPage(listbuf);
	IvfrqresListData *list = (IvfrqresListData *) PageGetItem(lpage, PageGetItemId(lpage, listoff));
	BlockNumber dirStart = list->dirStartPage;
	IvfrqresVectorDirEntry ent;

	ent.blkno = vectorBlk;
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

		found = FindDirEntry(index, dirStart, vectorBlk, &dbuf, &offno, &lastHasSpace);

		if (found)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);
			IvfrqresVectorDirEntry *slot = (IvfrqresVectorDirEntry *) PageGetItem(dpage, PageGetItemId(dpage, offno));

			DirBumpEntry(slot, entry_id);
			return;
		}

		if (lastHasSpace)
		{
			Page		dpage = InsertWalRegister(wal, dbuf, 0);

			if (PageAddItem(dpage, (Item) &ent, sizeof(ent), InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}

		{
			Buffer		newbuf;
			Page		newpage;
			Page		oldpage;

			LockRelationForExtension(index, ExclusiveLock);
			newbuf = IvfrqresNewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			oldpage = InsertWalRegister(wal, dbuf, 0);
			newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
			IvfrqresInitPage(newbuf, newpage);
			IvfrqresPageGetOpaque(oldpage)->nextblkno = BufferGetBlockNumber(newbuf);

			if (PageAddItem(newpage, (Item) &ent, sizeof(ent), InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));
			return;
		}
	}

	{
		Buffer		newbuf;
		Page		newpage;
		Page		patched;
		IvfrqresListData *patchedList;

		LockRelationForExtension(index, ExclusiveLock);
		newbuf = IvfrqresNewBuffer(index, MAIN_FORKNUM);
		UnlockRelationForExtension(index, ExclusiveLock);

		newpage = InsertWalRegister(wal, newbuf, GENERIC_XLOG_FULL_IMAGE);
		IvfrqresInitPage(newbuf, newpage);

		if (PageAddItem(newpage, (Item) &ent, sizeof(ent), InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		patched = GenericXLogRegisterBuffer(wal->state, listbuf, 0);
		patchedList = (IvfrqresListData *) PageGetItem(patched, PageGetItemId(patched, listoff));
		patchedList->dirStartPage = BufferGetBlockNumber(newbuf);
	}
}

static void
WriteEntryOnChain(Relation index, Buffer listbuf, OffsetNumber listoff, int chainIndex,
				  ChainKind kind, bool withDirectory, Item item, Size itemsz,
				  uint32 entry_id, BlockNumber *writtenBlknoOut)
{
	Page		raw = BufferGetPage(listbuf);
	IvfrqresListData *list = (IvfrqresListData *) PageGetItem(raw, PageGetItemId(raw, listoff));
	BlockNumber startPage;
	BlockNumber insertPage;
	BlockNumber originalInsert;
	bool		updateStart = false;
	InsertWal	wal;
	Buffer		buf;
	Page		page;

	if (kind == CHAIN_VECTOR)
	{
		startPage = list->startPage;
		insertPage = list->insertPage;
	}
	else if (kind == CHAIN_SKETCH)
	{
		startPage = list->sketchChain.startPage;
		insertPage = list->sketchChain.insertPage;
	}
	else
	{
		IvfrqresIncludeChain *chain = &IvfrqresListGetChains(list)[chainIndex];

		startPage = chain->startPage;
		insertPage = chain->insertPage;
	}

	originalInsert = insertPage;

	if (!BlockNumberIsValid(insertPage))
	{
		Page		patched;
		IvfrqresListData *patchedList;

		LockRelationForExtension(index, ExclusiveLock);
		buf = IvfrqresNewBuffer(index, MAIN_FORKNUM);
		UnlockRelationForExtension(index, ExclusiveLock);

		InsertWalInit(&wal, index);
		page = InsertWalRegister(&wal, buf, GENERIC_XLOG_FULL_IMAGE);
		IvfrqresInitPage(buf, page);
		insertPage = BufferGetBlockNumber(buf);
		startPage = insertPage;

		if (PageAddItem(page, item, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		IvfrqresPageOpaqueAdd(page, entry_id);

		patched = GenericXLogRegisterBuffer(wal.state, listbuf, 0);
		patchedList = (IvfrqresListData *) PageGetItem(patched, PageGetItemId(patched, listoff));

		if (kind == CHAIN_VECTOR)
		{
			patchedList->startPage = startPage;
			patchedList->insertPage = insertPage;
		}
		else if (kind == CHAIN_SKETCH)
		{
			patchedList->sketchChain.startPage = startPage;
			patchedList->sketchChain.insertPage = insertPage;
		}
		else
		{
			IvfrqresIncludeChain *chain = &IvfrqresListGetChains(patchedList)[chainIndex];

			chain->startPage = startPage;
			chain->insertPage = insertPage;
		}

		if (withDirectory)
			AttachDirectory(index, &wal, listbuf, listoff, insertPage, entry_id);

		InsertWalFinish(&wal);
		if (writtenBlknoOut != NULL)
			*writtenBlknoOut = insertPage;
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

		insertPage = IvfrqresPageGetOpaque(page)->nextblkno;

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
			newbuf = IvfrqresNewBuffer(index, MAIN_FORKNUM);
			UnlockRelationForExtension(index, ExclusiveLock);

			newpage = GenericXLogRegisterBuffer(wal.state, newbuf, GENERIC_XLOG_FULL_IMAGE);
			IvfrqresInitPage(newbuf, newpage);
			insertPage = BufferGetBlockNumber(newbuf);
			IvfrqresPageGetOpaque(page)->nextblkno = insertPage;

			GenericXLogFinish(wal.state);
			UnlockReleaseBuffer(buf);

			InsertWalInit(&wal, index);
			buf = newbuf;
			page = GenericXLogRegisterBuffer(wal.state, buf, 0);
			break;
		}
	}

	if (PageAddItem(page, item, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	IvfrqresPageOpaqueAdd(page, entry_id);

	if (withDirectory)
		AttachDirectory(index, &wal, listbuf, listoff, insertPage, entry_id);

	GenericXLogFinish(wal.state);
	UnlockReleaseBuffer(buf);

	for (int i = 0; i < wal.nextra; i++)
		UnlockReleaseBuffer(wal.extra[i]);
	wal.nextra = 0;

	if (updateStart || insertPage != originalInsert)
		PatchChainPointer(index, listbuf, listoff, chainIndex, kind,
						  startPage, updateStart, insertPage, originalInsert);

	if (writtenBlknoOut != NULL)
		*writtenBlknoOut = insertPage;
}

static void
InsertTuple(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid,
			IvfrqresAmCache *cache)
{
	IvfrqresMetaInfo *meta = &cache->meta;
	const IvfrqresTypeInfo *typeInfo = IvfrqresGetTypeInfo(index);
	FmgrInfo   *normprocinfo;
	Datum		value;
	int			dimensions = meta->dimensions;
	int			includeCount = meta->includeCount;
	TupleDesc	vectorDesc;
	TupleDesc  *colDesc = NULL;
	IndexTuple	vectorTup;
	IndexTuple *colTups = NULL;
	IvfrqresListInfo listInfo;
	Buffer		listbuf;
	Page		lpage;
	IvfrqresListData *list;
	uint32		entry_id;
	BlockNumber vecBlkno = InvalidBlockNumber;
	Oid			collation = index->rd_indcollation[0];
	float	   *vRot;
	float	   *cRot;
	Size		sketchItemSize = IvfrqresSketchItemSize(meta->sketchWords);
	char	   *sketchItemBuf;
	IvfrqresSketchItem *sitem;

	value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	normprocinfo = IvfrqresOptionalProcInfo(index, IVFRQRES_NORM_PROC);
	if (normprocinfo != NULL)
	{
		if (!IvfrqresCheckNorm(normprocinfo, collation, value))
			return;

		value = IvfrqresNormValue(typeInfo, collation, value);
	}

	IvfrqresCheckDim(dimensions, typeInfo, collation, value);

	if (includeCount > 0)
	{
		colDesc = palloc_array_checked(TupleDesc, includeCount);
		colTups = palloc_array_checked(IndexTuple, includeCount);

		for (int c = 0; c < includeCount; c++)
		{
			Form_pg_attribute att = TupleDescAttr(RelationGetDescr(index), c + 1);
			bool		colnull = isnull[c + 1];
			Datum		colval = IvfrqresPrepareIncludeDatum(att, values[c + 1], colnull);

			colDesc[c] = IvfrqresOneColumnDesc(index, (AttrNumber) (c + 2));
			colTups[c] = IvfrqresFormColumnTuple(colDesc[c], colval, colnull, heap_tid);
		}
	}

	vectorDesc = IvfrqresOneColumnDesc(index, 1);
	vectorTup = IvfrqresFormColumnTuple(vectorDesc, value, false, heap_tid);

	vRot = palloc_array_checked(float, dimensions);
	cRot = palloc_array_checked(float, dimensions);
	IvfrqresRotateVector(dimensions, cache->rotation, ((Vector *) DatumGetPointer(value))->x, vRot);

	FindInsertPage(index, dimensions, cache->isL2, vRot, includeCount, &listInfo, cRot);

	sketchItemBuf = (char *) palloc0(sketchItemSize);
	IvfrqresEncodeSketch(dimensions, meta->sketchWords, cache->isL2,
							 vRot, cRot, sketchItemBuf + offsetof(IvfrqresSketchItem, fAdd));
	sitem = (IvfrqresSketchItem *) sketchItemBuf;

	listbuf = ReadBuffer(index, listInfo.blkno);
	LockBuffer(listbuf, BUFFER_LOCK_EXCLUSIVE);
	lpage = BufferGetPage(listbuf);
	list = (IvfrqresListData *) PageGetItem(lpage, PageGetItemId(lpage, listInfo.offno));
	entry_id = list->entry_hwm;

	PatchListHwm(index, listbuf, listInfo.offno, entry_id);

	for (int c = 0; c < includeCount; c++)
	{
		Size		itemsz;
		char	   *item = IvfrqresFormEntryItem(entry_id, colTups[c], &itemsz);

		WriteEntryOnChain(index, listbuf, listInfo.offno, c, CHAIN_INCLUDE, false,
						  (Item) item, itemsz, entry_id, NULL);
		pfree(item);
		pfree(colTups[c]);
		FreeTupleDesc(colDesc[c]);
	}

	{
		Size		itemsz;
		char	   *item = IvfrqresFormEntryItem(entry_id, vectorTup, &itemsz);

		WriteEntryOnChain(index, listbuf, listInfo.offno, 0, CHAIN_VECTOR, true,
						  (Item) item, itemsz, entry_id, &vecBlkno);
		pfree(item);
	}

	Assert(BlockNumberIsValid(vecBlkno));
	sitem->entry_id = entry_id;
	sitem->vecBlkno = vecBlkno;
	Assert(sitem->errTail == 0.0f);

	WriteEntryOnChain(index, listbuf, listInfo.offno, 0, CHAIN_SKETCH, false,
					  (Item) sketchItemBuf, sketchItemSize, entry_id, NULL);

	UnlockReleaseBuffer(listbuf);

	pfree(sketchItemBuf);
	pfree(cRot);
	pfree(vRot);
	pfree(vectorTup);
	FreeTupleDesc(vectorDesc);
	if (colTups != NULL)
		pfree(colTups);
	if (colDesc != NULL)
		pfree(colDesc);
}

bool
ivfrqresinsert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid,
				   Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo)
{
	MemoryContext oldCtx;
	MemoryContext insertCtx;
	IvfrqresAmCache *cache;

	if (isnull[0])
		return false;

	insertCtx = AllocSetContextCreate(CurrentMemoryContext,
									  "Ivfrqres insert temporary context",
									  ALLOCSET_DEFAULT_SIZES);
	oldCtx = MemoryContextSwitchTo(insertCtx);

	cache = IvfrqresGetAmCache(index);
	InsertTuple(index, values, isnull, heap_tid, cache);

	MemoryContextSwitchTo(oldCtx);
	MemoryContextDelete(insertCtx);

	return false;
}
