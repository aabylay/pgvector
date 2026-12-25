/*
 * Binary heap based on Postgres implementation
 */

#include "postgres.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>

#include "access/genam.h"
#include "access/itup.h"
#include "access/relscan.h"
#include "access/tupdesc.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_type_d.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "lib/pairingheap.h"
#include "ivfincres.h"
#include "ivfincresinclude.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "utils/float.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/tuplesort.h"
#include "vecutils.h"

#ifdef IVFINCRES_USE_READ_STREAM
#include "storage/read_stream.h"
#endif

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#define IVFINCRES_SORT_MEMORY (64 * 1024)

#define GetScanList(ptr) pairingheap_container(IvfincresScanList, ph_node, ptr)
#define GetScanListConst(ptr) pairingheap_const_container(IvfincresScanList, ph_node, ptr)

/*
 * Passing entry ids for one list. A bitmap is used when it fits and the list
 * is not mostly holes; otherwise a hash of the ids that passed, until that
 * exceeds the budget and the scan stops filtering.
 */
typedef struct IdHashEntry
{
	uint32		key;
	char		status;
}			IdHashEntry;

static inline uint32
IdHashKey(uint32 key)
{
	return murmurhash32(key);
}

#define SH_PREFIX idset
#define SH_ELEMENT_TYPE IdHashEntry
#define SH_KEY_TYPE uint32
#define SH_KEY key
#define SH_HASH_KEY(tb, key) IdHashKey(key)
#define SH_EQUAL(tb, a, b) ((a) == (b))
#define SH_SCOPE static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

typedef enum PassKind
{
	PASS_NONE = 0,
	PASS_BITMAP,
	PASS_HASH,
	PASS_ALL
}			PassKind;

typedef struct PassSet
{
	PassKind	kind;
	uint32		hwm;
	uint32		maxEntries;
	uint32		members;
	unsigned char *bits;
	idset_hash *hash;
}			PassSet;

/*
 * Compare list distances
 */
static int
CompareLists(const void *a, const void *b)
{
	if (float8_lt(((const IvfincresScanList *) a)->distance, ((const IvfincresScanList *) b)->distance))
		return -1;

	if (float8_gt(((const IvfincresScanList *) a)->distance, ((const IvfincresScanList *) b)->distance))
		return 1;

	return 0;
}

/*
 * Compare list distances for max-heap
 */
static int
CompareListsMaxHeap(const pairingheap_node *a, const pairingheap_node *b, void *arg)
{
	return CompareLists(GetScanListConst(a), GetScanListConst(b));
}

/*
 * Initialize binary heap
 */
static void
BinaryHeapInit(IvfincresBinaryHeap * heap, int capacity)
{
	heap->nodes = palloc_array_checked(IvfincresBinaryNode, capacity);
	heap->length = 0;
	heap->capacity = capacity;
}

/*
 * Add unordered - O(1)
 */
static void
BinaryHeapAddUnordered(IvfincresBinaryHeap * heap, IvfincresBinaryNode node)
{
	/* Safety check */
	if (heap->length >= heap->capacity)
		elog(ERROR, "heap full");

	heap->nodes[heap->length++] = node;
}

/*
 * Grow binary heap
 */
static void
BinaryHeapGrow(IvfincresBinaryHeap * heap, int newCapacity)
{
	if (newCapacity > heap->capacity)
	{
		heap->nodes = repalloc_array_checked(heap->nodes, IvfincresBinaryNode, newCapacity);
		heap->capacity = newCapacity;
	}
}

/*
 * Sift down - O(log n)
 */
static void
BinaryHeapSiftDown(IvfincresBinaryHeap * heap, int offset)
{
	IvfincresBinaryNode node = heap->nodes[offset];

	for (;;)
	{
		int			left = 2 * offset + 1;
		int			right = 2 * offset + 2;
		int			swap = left;

		if (right < heap->length && float8_ge(heap->nodes[left].distance, heap->nodes[right].distance))
			swap = right;

		if (left >= heap->length || float8_lt(node.distance, heap->nodes[swap].distance))
			break;

		heap->nodes[offset] = heap->nodes[swap];
		offset = swap;
	}

	heap->nodes[offset] = node;
}

/*
 * Build binary heap - O(n)
 */
static void
BinaryHeapBuild(IvfincresBinaryHeap * heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		BinaryHeapSiftDown(heap, i);
}

/*
 * Push to binary heap - O(log n)
 */
static void
BinaryHeapPush(IvfincresBinaryHeap * heap, IvfincresBinaryNode node)
{
	int			offset;

	if (heap->length >= heap->capacity)
	{
		int			newCap = heap->capacity > 0 ? heap->capacity * 2 : 1024;

		BinaryHeapGrow(heap, newCap);
	}

	offset = heap->length++;
	while (offset > 0)
	{
		int			parent = (offset - 1) >> 1;

		if (float8_le(heap->nodes[parent].distance, node.distance))
			break;

		heap->nodes[offset] = heap->nodes[parent];
		offset = parent;
	}
	heap->nodes[offset] = node;
}

/*
 * Remove first from binary heap - O(log n)
 */
static IvfincresBinaryNode
BinaryHeapRemoveFirst(IvfincresBinaryHeap * heap)
{
	IvfincresBinaryNode node;

	/* Safety check */
	if (heap->length < 1)
		elog(ERROR, "heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		BinaryHeapSiftDown(heap, 0);
	return node;
}

/*
 * Reset binary heap
 */
static void
BinaryHeapReset(IvfincresBinaryHeap * heap)
{
	heap->length = 0;
}

/*
 * Get lists and sort by distance
 */
static void
GetScanLists(IndexScanDesc scan, Datum value)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	BlockNumber nextblkno = IVFINCRES_HEAD_BLKNO;
	double		maxDistance = DBL_MAX;
	IvfincresScanList *prevscanlist = NULL;

	so->listsCount = 0;

	/* Search all list pages */
	while (BlockNumberIsValid(nextblkno))
	{
		Buffer		cbuf;
		Page		cpage;
		OffsetNumber maxoffno;
		BlockNumber listBlk = nextblkno;

		cbuf = ReadBuffer(scan->indexRelation, nextblkno);
		LockBuffer(cbuf, BUFFER_LOCK_SHARE);
		cpage = BufferGetPage(cbuf);

		maxoffno = PageGetMaxOffsetNumber(cpage);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			IvfincresList list = (IvfincresList) PageGetItem(cpage, PageGetItemId(cpage, offno));
			IvfincresScanList *scanlist = NULL;
			Pointer		center;
			double		distance;

			if (so->version == IVFINCRES_VERSION_INCLUDE)
				center = (Pointer) IvfincresListGetCenter((IvfincresListDataV2 *) list, so->includeCount);
			else
				center = (Pointer) &list->center;

			/* Use procinfo from the index instead of scan key for performance */
			distance = DatumGetFloat8(so->distfunc(so->procinfo, so->collation, PointerGetDatum(center), value));

			/*
			 * Version-2 lists interleave vector, column, and directory pages
			 * and leave empty lists with InvalidBlockNumber, so only version-1
			 * lists have contiguous startPage ranges.
			 */
			if (prevscanlist != NULL && so->version != IVFINCRES_VERSION_INCLUDE)
				prevscanlist->lastContiguousPage = list->startPage - 1;

			if (so->listsCount < so->maxProbes)
			{
				scanlist = &so->lists[so->listsCount++];
				scanlist->startPage = list->startPage;
				scanlist->lastContiguousPage = (so->version == IVFINCRES_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;

				/* Add to heap */
				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				/* Calculate max distance */
				if (so->listsCount == so->maxProbes)
					maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}
			else if (float8_lt(distance, maxDistance))
			{
				/* Remove */
				scanlist = GetScanList(pairingheap_remove_first(so->listsHeap));

				/* Reuse */
				scanlist->startPage = list->startPage;
				scanlist->lastContiguousPage = (so->version == IVFINCRES_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;
				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				/* Update max distance */
				maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}

			prevscanlist = scanlist;
		}

		nextblkno = IvfincresPageGetOpaque(cpage)->nextblkno;

		UnlockReleaseBuffer(cbuf);
	}

	Assert(so->listsCount == so->maxProbes);

	qsort(so->lists, so->listsCount, sizeof(IvfincresScanList), CompareLists);
}

static PassSet *
PassCreate(uint32 hwm, uint32 live, Size budget, const char **fallback)
{
	PassSet    *set = palloc0_object(PassSet);
	Size		bytes;

	set->hwm = hwm;

	if (hwm == 0)
	{
		set->kind = PASS_NONE;
		return set;
	}

	bytes = ((Size) hwm + 7) / 8;

	if (bytes <= budget && (uint64) hwm <= 4ull * (uint64) live)
	{
		set->kind = PASS_BITMAP;
		set->bits = palloc0(bytes);
		return set;
	}

	set->maxEntries = (uint32) (budget / 16);

	if (set->maxEntries == 0)
	{
		set->kind = PASS_ALL;
		*fallback = "memory";
		return set;
	}

	set->kind = PASS_HASH;
	set->hash = idset_create(CurrentMemoryContext, 128, NULL);
	return set;
}

static PassSet *
PassEmptyLike(PassSet *src)
{
	PassSet    *set = palloc0_object(PassSet);

	set->kind = src->kind;
	set->hwm = src->hwm;
	set->maxEntries = src->maxEntries;

	if (set->kind == PASS_BITMAP)
		set->bits = palloc0(((Size) set->hwm + 7) / 8);
	else if (set->kind == PASS_HASH)
		set->hash = idset_create(CurrentMemoryContext, 128, NULL);

	return set;
}

static void
PassFree(PassSet *set)
{
	if (set == NULL)
		return;

	if (set->bits != NULL)
		pfree(set->bits);
	if (set->hash != NULL)
		idset_destroy(set->hash);
	pfree(set);
}

static bool
PassAdd(PassSet *set, uint32 id)
{
	if (set->kind == PASS_BITMAP)
	{
		if (id < set->hwm)
		{
			unsigned char mask = (unsigned char) (1u << (id & 7));

			if ((set->bits[id >> 3] & mask) == 0)
			{
				set->bits[id >> 3] |= mask;
				set->members++;
			}
		}
		return true;
	}

	if (set->kind == PASS_HASH)
	{
		bool		found;

		if (set->members >= set->maxEntries)
		{
			if (idset_lookup(set->hash, id) != NULL)
				return true;
			return false;
		}

		idset_insert(set->hash, id, &found);
		if (!found)
			set->members++;
		return true;
	}

	return true;
}

static bool
PassHas(PassSet *set, uint32 id)
{
	if (set == NULL || set->kind == PASS_ALL)
		return true;
	if (set->kind == PASS_NONE || set->members == 0 || id >= set->hwm)
		return false;
	if (set->kind == PASS_BITMAP)
		return (set->bits[id >> 3] & (1u << (id & 7))) != 0;

	return idset_lookup(set->hash, id) != NULL;
}

static bool
PassRange(PassSet *set, uint32 minid, uint32 maxid, uint16 live)
{
	if (live == 0)
		return false;
	if (set == NULL || set->kind == PASS_ALL)
		return true;
	if (set->kind == PASS_NONE || set->members == 0 || minid > maxid)
		return false;

	if (set->kind == PASS_BITMAP)
	{
		uint32		id;

		if (minid >= set->hwm)
			return false;
		if (maxid >= set->hwm)
			maxid = set->hwm - 1;

		for (id = minid; id <= maxid; id++)
		{
			if (PassHas(set, id))
				return true;
		}

		return false;
	}

	{
		idset_iterator iter;
		IdHashEntry *ent;

		idset_start_iterate(set->hash, &iter);
		while ((ent = idset_iterate(set->hash, &iter)) != NULL)
		{
			if (ent->key >= minid && ent->key <= maxid)
				return true;
		}
	}

	return false;
}

/* True when the set passes no id. NULL means no restriction. */
static bool
PassIsEmpty(PassSet *set)
{
	if (set == NULL || set->kind == PASS_ALL)
		return false;

	return set->kind == PASS_NONE || set->members == 0;
}

/*
 * Initialize scan sort state
 */
static void
InitScanSortState(IvfincresScanOpaque so)
{
	AttrNumber	attNums[] = {1};
	Oid			sortOperators[] = {Float8LessOperator};
	Oid			sortCollations[] = {InvalidOid};
	bool		nullsFirstFlags[] = {false};
	MemoryContext oldCtx;

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	/* Create tuple description for sorting */
	so->tupdesc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(so->tupdesc, (AttrNumber) 1, "distance", FLOAT8OID, -1, 0);
	TupleDescInitEntry(so->tupdesc, (AttrNumber) 2, "heaptid", TIDOID, -1, 0);
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(so->tupdesc);
#endif

	/* Prep sort */
	so->sortstate = tuplesort_begin_heap(so->tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, IVFINCRES_SORT_MEMORY / 1024, NULL, TUPLESORT_NONE);

	/* Need separate slots for puttuple and gettuple */
	so->vslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsVirtual);
	so->mslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsMinimalTuple);

	MemoryContextSwitchTo(oldCtx);
}

/*
 * Add sort item
 */
static inline void
AddSortItem(IvfincresScanOpaque so, double distance, ItemPointer heaptid)
{
	TupleTableSlot *slot = so->vslot;

	/* Add virtual tuple */
	ExecClearTuple(slot);
	slot->tts_values[0] = Float8GetDatum(distance);
	slot->tts_isnull[0] = false;
	slot->tts_values[1] = PointerGetDatum(heaptid);
	slot->tts_isnull[1] = false;
	ExecStoreVirtualTuple(slot);

	tuplesort_puttupleslot(so->sortstate, slot);
}

/*
 * Add scan item
 */
static void
AddScanItem(IvfincresScanOpaque so, double distance, ItemPointer heaptid)
{
	IvfincresBinaryHeap *heap = &so->itemsHeap;

	if (so->useHeap)
	{
		if (heap->length < heap->capacity)
		{
			IvfincresBinaryNode node = {*heaptid, distance};

			BinaryHeapAddUnordered(heap, node);
		}
		else if (heap->capacity < so->maxHeapItems)
		{
			IvfincresBinaryNode node = {*heaptid, distance};

			/* Avoid overflow */
			int			newCapacity = heap->capacity < so->maxHeapItems / 2 ? heap->capacity * 2 : so->maxHeapItems;

			BinaryHeapGrow(heap, newCapacity);
			BinaryHeapAddUnordered(heap, node);
		}
		else
		{
			if (so->sortstate == NULL)
				InitScanSortState(so);

			/* Move items to sort */
			for (int i = 0; i < heap->length; i++)
				AddSortItem(so, heap->nodes[i].distance, &heap->nodes[i].heaptid);

			AddSortItem(so, distance, heaptid);
			so->useHeap = false;

			ereport(DEBUG1, (errmsg("ivfincres scan no longer fits into work_mem after %d tuples", heap->length)));
		}
	}
	else
		AddSortItem(so, distance, heaptid);
}

/*
 * Score the entries on one vector page. Version-2 items are unwrapped first.
 * checkSet skips ids the column chains rejected. The TID prefilter is
 * independent and still applies.
 */
static void
ScoreVectorPage(IndexScanDesc scan, Page page, Datum value, PassSet *set, bool checkSet)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
	bool		version2 = so->version == IVFINCRES_VERSION_INCLUDE;

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		IndexTuple	itup;
		Datum		datum;
		bool		isnull;
		double		distance;

		if (version2)
		{
			if (checkSet && !PassHas(set, IvfincresEntryGetId(item)))
				continue;

			itup = IvfincresEntryGetTuple(item);
		}
		else
			itup = (IndexTuple) item;

		if (so->prefilter != NULL &&
			!IvfincresPrefilterContains(so->prefilter, &itup->t_tid))
			continue;

		datum = index_getattr(itup, 1, tupdesc, &isnull);

		if (isnull)
			continue;

		/* Use procinfo from the index instead of scan key for performance */
		distance = DatumGetFloat8(so->distfunc(so->procinfo, so->collation, datum, value));

		AddScanItem(so, distance, &itup->t_tid);
	}
}

static void
ScanVectorChain(IndexScanDesc scan, BlockNumber searchPage, Datum value, PassSet *set, bool checkSet)
{
	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf;
		Page		page;

		buf = ReadBuffer(scan->indexRelation, searchPage);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		ScoreVectorPage(scan, page, value, set, checkSet);
		searchPage = IvfincresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

/*
 * Count directory hits, then either walk the vector chain or read the
 * surviving pages.
 */
static void
ScanVectorsUsingDirectory(IndexScanDesc scan, BlockNumber startPage, BlockNumber dirStart,
						  PassSet *set, Datum value)
{
	double		seqCost = seq_page_cost;
	double		localCost = seq_page_cost + 0.5 * (random_page_cost - seq_page_cost);
	double		pages = 0;
	double		hits = 0;
	BlockNumber dirBlk = dirStart;

	if (!BlockNumberIsValid(dirStart))
		return;
	if (PassIsEmpty(set))
		return;

	while (BlockNumberIsValid(dirBlk))
	{
		Buffer		buf;
		Page		page;
		OffsetNumber maxoffno;

		buf = ReadBuffer(scan->indexRelation, dirBlk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			IvfincresVectorDirEntry *ent = (IvfincresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			pages++;
			if (ent->live_items > 0 &&
				PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				hits++;
		}

		dirBlk = IvfincresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	if (pages == 0)
		return;

	if (hits * localCost >= pages * seqCost)
	{
		ScanVectorChain(scan, startPage, value, set, true);
		return;
	}

	dirBlk = dirStart;

	while (BlockNumberIsValid(dirBlk))
	{
		Buffer		buf;
		Page		page;
		OffsetNumber maxoffno;

		buf = ReadBuffer(scan->indexRelation, dirBlk);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			IvfincresVectorDirEntry *ent = (IvfincresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));
			Buffer		vbuf;
			Page		vpage;

			if (ent->live_items == 0 ||
				!PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				continue;

			vbuf = ReadBuffer(scan->indexRelation, ent->blkno);
			LockBuffer(vbuf, BUFFER_LOCK_SHARE);
			vpage = BufferGetPage(vbuf);
			ScoreVectorPage(scan, vpage, value, set, true);
			UnlockReleaseBuffer(vbuf);
		}

		dirBlk = IvfincresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

static void
CopyListHeaderV2(Relation index, IvfincresScanList *ref, int includeCount,
				 IvfincresListDataV2 *header, IvfincresIncludeChain *chains)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	IvfincresListDataV2 *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (IvfincresListDataV2 *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(IvfincresListDataV2));

	if (includeCount > 0 && chains != NULL)
		memcpy(chains, IvfincresListGetChains(list), includeCount * sizeof(IvfincresIncludeChain));

	UnlockReleaseBuffer(buf);
}

static void
CopyListHeaderAndCenterV2(Relation index, IvfincresScanList *ref, int includeCount,
						  int dimensions, IvfincresListDataV2 *header,
						  IvfincresIncludeChain *chains, float *centerOut)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	IvfincresListDataV2 *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (IvfincresListDataV2 *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(IvfincresListDataV2));

	if (includeCount > 0 && chains != NULL)
		memcpy(chains, IvfincresListGetChains(list), includeCount * sizeof(IvfincresIncludeChain));

	if (centerOut != NULL)
	{
		Vector	   *center = IvfincresListGetCenter(list, includeCount);

		memcpy(centerOut, center->x, mul_size((Size) dimensions, sizeof(float)));
	}

	UnlockReleaseBuffer(buf);
}

/* Chain walk state for one list */
typedef struct IncludeEval
{
	IndexScanDesc scan;
	IvfincresIncludeFilter *filter;
	IvfincresIncludeChain *chains;
	uint32		hwm;
	PassSet    *proto;			/* kind and capacity of scratch sets */
}			IncludeEval;

/*
 * Walk the leaf's chain and add to out each id in cand (every id when NULL)
 * whose value passes the leaf quals. Ids in out or done are skipped. False
 * when out is over budget.
 */
static bool
EvalIncludeLeaf(IncludeEval *ev, IvfincresIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	IvfincresIncludeColumn *col = &ev->filter->columns[node->chainIndex];
	ExprContext *econtext = ev->filter->econtext;
	BlockNumber searchPage = ev->chains[node->chainIndex].startPage;

	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf;
		Page		page;
		OffsetNumber maxoffno;

		CHECK_FOR_INTERRUPTS();

		buf = ReadBuffer(ev->scan->indexRelation, searchPage);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);
		ResetExprContext(econtext);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Item		item = PageGetItem(page, PageGetItemId(page, offno));
			uint32		entry_id = IvfincresEntryGetId(item);
			Datum		datum;
			bool		isnull;

			if (entry_id >= ev->hwm)
				continue;
			if (cand != NULL && !PassHas(cand, entry_id))
				continue;
			if (PassHas(out, entry_id) || (done != NULL && PassHas(done, entry_id)))
				continue;

			datum = index_getattr(IvfincresEntryGetTuple(item), 1, col->tupdesc, &isnull);
			ExecClearTuple(col->slot);
			col->slot->tts_values[0] = datum;
			col->slot->tts_isnull[0] = isnull;
			ExecStoreVirtualTuple(col->slot);
			econtext->ecxt_scantuple = col->slot;

			if (!ExecQual(node->qual, econtext))
				continue;

			if (!PassAdd(out, entry_id))
			{
				UnlockReleaseBuffer(buf);
				return false;
			}
		}

		searchPage = IvfincresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	return true;
}

/*
 * Add to out each id in cand (every id when NULL) that passes node. Ids in
 * done are already accepted higher up and are skipped. An AND narrows a
 * scratch set child by child and its last child writes to out. False when a
 * set is over budget.
 */
static bool
EvalIncludeNode(IncludeEval *ev, IvfincresIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	PassSet    *cur;
	int			last;
	bool		ok = true;

	check_stack_depth();

	if (PassIsEmpty(cand))
		return true;

	if (node->kind == IVFINCRES_INCLUDE_LEAF)
		return EvalIncludeLeaf(ev, node, cand, done, out);

	if (node->kind == IVFINCRES_INCLUDE_OR)
	{
		for (int i = 0; i < node->nchildren; i++)
		{
			if (!EvalIncludeNode(ev, &node->children[i], cand, done, out))
				return false;
		}

		return true;
	}

	cur = cand;
	last = node->nchildren - 1;

	for (int i = 0; i < last && ok && !PassIsEmpty(cur); i++)
	{
		PassSet    *next = PassEmptyLike(ev->proto);

		/* Ids already in out need no more work at this level */
		ok = EvalIncludeNode(ev, &node->children[i], cur, out, next);
		if (cur != cand)
			PassFree(cur);
		cur = next;
	}

	if (ok && !PassIsEmpty(cur))
		ok = EvalIncludeNode(ev, &node->children[last], cur, done, out);

	if (cur != cand)
		PassFree(cur);

	return ok;
}

/*
 * Build the passing set for one list and score the vectors that survive.
 * A budget miss scores every vector in the list and lets the child Filter
 * reject them.
 */
static void
ScanIncludedList(IndexScanDesc scan, IvfincresScanList *ref, Datum value)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	IvfincresIncludeFilter *filter = so->includeFilter;
	IvfincresListDataV2 header;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = palloc0_array_checked(IvfincresIncludeChain, so->includeCount);
	CopyListHeaderV2(scan->indexRelation, ref, so->includeCount, &header, ev.chains);
	ev.hwm = header.entry_hwm;

	set = PassCreate(header.entry_hwm, header.live_count, IvfincresIncludeMemBudget(), &fallback);
	ev.proto = set;

	if (fallback != NULL && filter->fallbackReason == NULL)
		filter->fallbackReason = fallback;

	if (set->kind == PASS_ALL)
		ScanVectorChain(scan, header.startPage, value, NULL, false);
	else if (set->kind != PASS_NONE)
	{
		if (EvalIncludeNode(&ev, filter->root, NULL, NULL, set))
			ScanVectorsUsingDirectory(scan, header.startPage, header.dirStartPage, set, value);
		else
		{
			if (filter->fallbackReason == NULL)
				filter->fallbackReason = "memory";
			ScanVectorChain(scan, header.startPage, value, NULL, false);
		}
	}

	PassFree(set);
	pfree(ev.chains);
}

/* ---------- n-probes attribute-first residual search (L2 & Cosine INCLUDE) ---------- */

typedef struct ResidualHeapNode
{
	double		lb;
	int			listno;
	int			itemno;
}			ResidualHeapNode;

typedef struct ResidualList
{
	double		d;
	int			n;
	int			left;
	int			right;
	IvfincresResidualItem *items;
}			ResidualList;

typedef struct ResidualBatchState
{
	int			nlists;
	ResidualList *lists;
	ResidualHeapNode *gh;		/* min-heap by metric-aligned residual lb */
	int			ghlen;
}			ResidualBatchState;

static inline double
ResidualMetricLB(double d, float4 r, bool isL2)
{
	double		diff = fabs(d - (double) r);
	double		eps = 5e-5 * (1.0 + d + (double) r);
	double		delta = (diff > eps) ? (diff - eps) : 0.0;
	double		sq = delta * delta;

	return isL2 ? sq : (0.5 * sq - 1.0 - 1e-5);
}

static void
ResidualHeapPushLB(ResidualBatchState *st, ResidualHeapNode c)
{
	int			i = st->ghlen++;

	st->gh[i] = c;
	while (i > 0)
	{
		int			p = (i - 1) / 2;

		if (st->gh[p].lb <= st->gh[i].lb)
			break;
		{
			ResidualHeapNode tmp = st->gh[p];

			st->gh[p] = st->gh[i];
			st->gh[i] = tmp;
		}
		i = p;
	}
}

static ResidualHeapNode
ResidualHeapPopLB(ResidualBatchState *st)
{
	ResidualHeapNode top = st->gh[0];
	int			i = 0;

	st->gh[0] = st->gh[--st->ghlen];
	for (;;)
	{
		int			l = 2 * i + 1;
		int			r = l + 1;
		int			s = i;

		if (l < st->ghlen && st->gh[l].lb < st->gh[s].lb)
			s = l;
		if (r < st->ghlen && st->gh[r].lb < st->gh[s].lb)
			s = r;
		if (s == i)
			break;
		{
			ResidualHeapNode tmp = st->gh[i];

			st->gh[i] = st->gh[s];
			st->gh[s] = tmp;
		}
		i = s;
	}
	return top;
}

static int
CompareResidualScanItems(const void *a, const void *b)
{
	const IvfincresResidualItem *ia = (const IvfincresResidualItem *) a;
	const IvfincresResidualItem *ib = (const IvfincresResidualItem *) b;

	if (ia->residual < ib->residual)
		return -1;
	if (ia->residual > ib->residual)
		return 1;
	return 0;
}

static bool
ResidualListNext(ResidualList *rl, bool isL2, int *itemno, double *lb)
{
	int			idx;
	bool		takeLeft = false;

	if (rl->left < 0 && rl->right >= rl->n)
		return false;

	if (rl->left >= 0 && rl->right < rl->n)
	{
		double		lbl = ResidualMetricLB(rl->d, rl->items[rl->left].residual, isL2);
		double		lbr = ResidualMetricLB(rl->d, rl->items[rl->right].residual, isL2);

		if (lbl <= lbr)
		{
			idx = rl->left--;
			*itemno = idx;
			*lb = lbl;
			return true;
		}
		else
		{
			idx = rl->right++;
			*itemno = idx;
			*lb = lbr;
			return true;
		}
	}
	else if (rl->left >= 0)
		takeLeft = true;

	idx = takeLeft ? rl->left-- : rl->right++;
	*itemno = idx;
	*lb = ResidualMetricLB(rl->d, rl->items[idx].residual, isL2);
	return true;
}

static PassSet *
BuildListPassingSetV2(IndexScanDesc scan, IvfincresListDataV2 *header,
					  IvfincresIncludeChain *chains)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	IvfincresIncludeFilter *filter = so->includeFilter;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = chains;
	ev.hwm = header->entry_hwm;

	set = PassCreate(header->entry_hwm, header->live_count, IvfincresIncludeMemBudget(), &fallback);
	ev.proto = set;

	if (fallback != NULL && filter->fallbackReason == NULL)
		filter->fallbackReason = fallback;

	if (set->kind != PASS_ALL && set->kind != PASS_NONE)
	{
		if (!EvalIncludeNode(&ev, filter->root, NULL, NULL, set))
		{
			if (filter->fallbackReason == NULL)
				filter->fallbackReason = "memory";
			PassFree(set);
			set = palloc0_object(PassSet);
			set->kind = PASS_ALL;
			set->hwm = header->entry_hwm;
		}
	}

	return set;
}

static inline double
ComputeExactDistanceFast(IvfincresScanOpaque so, Datum vecDatum, Datum queryDatum)
{
	if (!VARATT_IS_EXTENDED(DatumGetPointer(vecDatum)) &&
		!VARATT_IS_EXTENDED(DatumGetPointer(queryDatum)))
	{
		Vector	   *v = (Vector *) DatumGetPointer(vecDatum);
		Vector	   *q = (Vector *) DatumGetPointer(queryDatum);

		return so->isL2 ?
			(double) VectorL2SquaredDistance(so->dimensions, v->x, q->x) :
			(double) -VectorInnerProduct(so->dimensions, v->x, q->x);
	}
	else
	{
		MemoryContext oldCtx = MemoryContextSwitchTo(so->rerankCtx);
		double		dist = DatumGetFloat8(so->distfunc(so->procinfo, so->collation, vecDatum, queryDatum));

		MemoryContextSwitchTo(oldCtx);
		MemoryContextReset(so->rerankCtx);
		return dist;
	}
}

static bool
ResidualExactDistance(IndexScanDesc scan, const IvfincresResidualItem *it,
					  Datum query, double *distOut, ItemPointerData *tidOut)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	Buffer		buf = ReadBuffer(scan->indexRelation, it->blkno);
	Page		page;
	OffsetNumber maxoffno;
	IndexTuple	foundItup = NULL;
	bool		scored = false;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	maxoffno = PageGetMaxOffsetNumber(page);

	if (it->offno != InvalidOffsetNumber && it->offno <= maxoffno)
	{
		Item		item = PageGetItem(page, PageGetItemId(page, it->offno));

		if (IvfincresEntryGetId(item) == it->entry_id)
			foundItup = IvfincresEntryGetTuple(item);
	}

	if (foundItup == NULL)
	{
		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Item		item = PageGetItem(page, PageGetItemId(page, offno));

			if (IvfincresEntryGetId(item) == it->entry_id)
			{
				foundItup = IvfincresEntryGetTuple(item);
				break;
			}
		}
	}

	if (foundItup != NULL)
	{
		Datum		datum;
		bool		isnull;

		datum = index_getattr(foundItup, 1, tupdesc, &isnull);
		if (!isnull)
		{
			*distOut = ComputeExactDistanceFast(so, datum, query);
			*tidOut = foundItup->t_tid;
			scored = true;
		}
	}

	UnlockReleaseBuffer(buf);
	return scored;
}

/*
 * Load the next batch of up to so->probes lists:
 *   1. Apply INCLUDE attribute filter FIRST per list; skip lists with 0 matches.
 *   2. Read residual chain ONLY for surviving lists, keeping only passing items.
 *   3. Initialize per-list two-pointer cursor around d_i and seed batch min-heap.
 */
static void
LoadNextResidualBatch(IndexScanDesc scan)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	ResidualBatchState *st;
	int			remaining = so->listsCount - so->listsVisited;
	int			maxBatch = Min(so->probes, remaining);
	int			batchProbes = 0;
	int			activeLists = 0;
	bool		useInclude = (so->includeFilter != NULL && so->includeFilter->root != NULL);
	IvfincresIncludeChain *chains = NULL;
	Vector	   *query;
	MemoryContext oldCtx;

	MemoryContextReset(so->batchCtx);
	BinaryHeapReset(&so->resultHeap);
	so->residualState = NULL;

	if (maxBatch <= 0)
		return;

	if (useInclude && !ivfincres_include_filter)
	{
		if (so->includeFilter->fallbackReason == NULL)
			so->includeFilter->fallbackReason = "disabled";
		useInclude = false;
	}

	oldCtx = MemoryContextSwitchTo(so->batchCtx);

	st = palloc0_object(ResidualBatchState);
	st->lists = palloc0_array_checked(ResidualList, maxBatch);
	st->gh = palloc_array_checked(ResidualHeapNode, maxBatch);
	st->ghlen = 0;

	if (so->includeCount > 0)
		chains = palloc0_array_checked(IvfincresIncludeChain, so->includeCount);

	query = (Vector *) PG_DETOAST_DATUM(so->value);

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		IvfincresScanList *scanlist = &so->lists[so->listsVisited++];
		IvfincresListDataV2 header;
		PassSet    *set = NULL;
		BlockNumber searchPage;
		IvfincresResidualItem *items;
		int			capacity;
		int			n = 0;
		bool		sorted = true;
		double		d;
		ResidualList *rl;
		int			lo,
					hi;
		int			itemno;
		double		lb;

		CHECK_FOR_INTERRUPTS();

		CopyListHeaderAndCenterV2(scan->indexRelation, scanlist, so->includeCount,
								  so->dimensions, &header, chains, so->centerScratch);

		if (header.live_count == 0 || !BlockNumberIsValid(header.residualStartPage))
			continue;

		/* Step 1: Attribute filter FIRST */
		if (useInclude)
		{
			set = BuildListPassingSetV2(scan, &header, chains);
			if (PassIsEmpty(set))
			{
				PassFree(set);
				continue;
			}
			if (set->kind == PASS_ALL)
			{
				PassFree(set);
				set = NULL;
			}
		}

		/* Step 2: Residual chain SECOND (only for qualifying lists & items) */
		d = sqrt((double) VectorL2SquaredDistance(so->dimensions, query->x, so->centerScratch));

		if (set != NULL)
			capacity = Max((int) set->members, 1);
		else
			capacity = Max((int) header.live_count, 1);
		items = palloc_array_checked(IvfincresResidualItem, capacity);

		searchPage = header.residualStartPage;
		while (BlockNumberIsValid(searchPage))
		{
			Buffer		buf = ReadBuffer(scan->indexRelation, searchPage);
			Page		page;
			IvfincresPageOpaqueDataV2 *opaque;
			OffsetNumber maxoffno;

			CHECK_FOR_INTERRUPTS();

			LockBuffer(buf, BUFFER_LOCK_SHARE);
			page = BufferGetPage(buf);
			opaque = IvfincresPageGetOpaqueV2(page);

			if (opaque->live_items > 0 &&
				(set == NULL || PassRange(set, opaque->min_entry_id, opaque->max_entry_id, opaque->live_items)))
			{
				maxoffno = PageGetMaxOffsetNumber(page);
				for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
				{
					IvfincresResidualItem *src =
						(IvfincresResidualItem *) PageGetItem(page, PageGetItemId(page, offno));

					if (set != NULL && !PassHas(set, src->entry_id))
						continue;
					if (so->prefilter != NULL && !IvfincresPrefilterContains(so->prefilter, &src->tid))
						continue;

					if (n >= capacity)
					{
						capacity = Max(capacity * 2, 16);
						items = repalloc_array_checked(items, IvfincresResidualItem, capacity);
					}
					if (n > 0 && src->residual < items[n - 1].residual)
						sorted = false;
					items[n++] = *src;
				}
			}

			searchPage = opaque->nextblkno;
			UnlockReleaseBuffer(buf);
		}

		PassFree(set);

		if (n == 0)
		{
			pfree(items);
			continue;
		}

		if (!sorted && n > 1)
			qsort(items, n, sizeof(IvfincresResidualItem), CompareResidualScanItems);

		/* Binary search split point around d */
		lo = 0;
		hi = n;
		while (lo < hi)
		{
			int			mid = lo + ((hi - lo) >> 1);

			if ((double) items[mid].residual < d)
				lo = mid + 1;
			else
				hi = mid;
		}

		rl = &st->lists[activeLists];
		rl->d = d;
		rl->n = n;
		rl->left = lo - 1;
		rl->right = lo;
		rl->items = items;

		if (ResidualListNext(rl, so->isL2, &itemno, &lb))
		{
			ResidualHeapNode node = {lb, activeLists, itemno};

			ResidualHeapPushLB(st, node);
		}

		activeLists++;
	}

	if (chains != NULL)
		pfree(chains);

	st->nlists = activeLists;
	so->residualState = st;
	MemoryContextSwitchTo(oldCtx);
}

static bool
ResidualGetTuple(IndexScanDesc scan, ItemPointerData *heaptid)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;

	for (;;)
	{
		ResidualBatchState *st = (ResidualBatchState *) so->residualState;
		double		minlb;

		CHECK_FOR_INTERRUPTS();

		if (st == NULL)
		{
			if (so->listsVisited >= so->listsCount)
				return false;
			LoadNextResidualBatch(scan);
			continue;
		}

		minlb = (st->ghlen > 0) ? st->gh[0].lb : DBL_MAX;

		if (so->resultHeap.length > 0 &&
			float8_le(so->resultHeap.nodes[0].distance, minlb))
		{
			*heaptid = BinaryHeapRemoveFirst(&so->resultHeap).heaptid;
			return true;
		}

		if (st->ghlen > 0)
		{
			ResidualHeapNode c = ResidualHeapPopLB(st);
			ResidualList *rl = &st->lists[c.listno];
			const IvfincresResidualItem *it = &rl->items[c.itemno];
			double		dist;
			ItemPointerData tid;
			int			nextIdx;
			double		nextLb;

			if (ResidualExactDistance(scan, it, so->value, &dist, &tid))
			{
				MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);
				IvfincresBinaryNode node = {tid, dist};

				BinaryHeapPush(&so->resultHeap, node);
				MemoryContextSwitchTo(oldCtx);
			}

			if (ResidualListNext(rl, so->isL2, &nextIdx, &nextLb))
			{
				ResidualHeapNode nxt = {nextLb, c.listno, nextIdx};

				ResidualHeapPushLB(st, nxt);
			}
			continue;
		}

		if (so->resultHeap.length > 0)
		{
			*heaptid = BinaryHeapRemoveFirst(&so->resultHeap).heaptid;
			return true;
		}

		so->residualState = NULL;
		if (so->listsVisited >= so->listsCount)
			return false;
		LoadNextResidualBatch(scan);
	}
}

/*
 * Get items
 */
static void
GetScanItems(IndexScanDesc scan, Datum value)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	int			batchProbes = 0;
	bool		useInclude = so->includeFilter != NULL && so->includeFilter->root != NULL;

	if (useInclude && !ivfincres_include_filter)
	{
		if (so->includeFilter->fallbackReason == NULL)
			so->includeFilter->fallbackReason = "disabled";
		useInclude = false;
	}

	so->useHeap = true;
	BinaryHeapReset(&so->itemsHeap);
	if (so->sortstate != NULL)
	{
#if PG_VERSION_NUM >= 200000
		tuplesort_reset(so->sortstate, false);
#else
		tuplesort_reset(so->sortstate);
#endif
	}

	/* Search closest probes lists */
	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		IvfincresScanList *scanlist = &so->lists[so->listsVisited++];

		if (so->version == IVFINCRES_VERSION_INCLUDE)
		{
			if (useInclude)
				ScanIncludedList(scan, scanlist, value);
			else
				ScanVectorChain(scan, scanlist->startPage, value, NULL, false);
		}
		else
		{
			BlockNumber searchPage;

#ifdef IVFINCRES_USE_READ_STREAM
			searchPage = InvalidBlockNumber;
			so->searchPage = scanlist->startPage;
			so->lastContiguousPage = scanlist->lastContiguousPage;
#if PG_VERSION_NUM >= 190000
			read_stream_resume(so->stream);
#else
			read_stream_reset(so->stream);
#endif

			/* Search contiguous entry pages for list */
			for (;;)
			{
				Buffer		buf;
				Page		page;

				buf = read_stream_next_buffer(so->stream, NULL);
				if (!BufferIsValid(buf))
					break;

				LockBuffer(buf, BUFFER_LOCK_SHARE);
				page = BufferGetPage(buf);

				ScoreVectorPage(scan, page, value, NULL, false);

				if (BufferGetBlockNumber(buf) == scanlist->lastContiguousPage)
					searchPage = IvfincresPageGetOpaque(page)->nextblkno;

				UnlockReleaseBuffer(buf);
			}
#else
			searchPage = scanlist->startPage;
#endif

			/* Search remaining entry pages for list */
			ScanVectorChain(scan, searchPage, value, NULL, false);
		}
	}

	if (so->useHeap)
		BinaryHeapBuild(&so->itemsHeap);
	else
		tuplesort_performsort(so->sortstate);

#if defined(IVFINCRES_MEMORY)
	elog(INFO, "memory: %zu MB", MemoryContextMemAllocated(CurrentMemoryContext, true) / (1024 * 1024));
#endif
}

/*
 * Zero distance
 */
static Datum
ZeroDistance(FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2)
{
	return Float8GetDatum(0.0);
}

/*
 * Get scan value
 */
static Datum
GetScanValue(IndexScanDesc scan)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;
	Datum		value;

	if (scan->orderByData->sk_flags & SK_ISNULL)
	{
		value = PointerGetDatum(NULL);
		so->distfunc = ZeroDistance;
	}
	else
	{
		value = scan->orderByData->sk_argument;
		so->distfunc = FunctionCall2Coll;

		/* Value should not be compressed or toasted */
		Assert(!VARATT_IS_COMPRESSED(DatumGetPointer(value)));
		Assert(!VARATT_IS_EXTENDED(DatumGetPointer(value)));

		/* Normalize if needed */
		if (so->normprocinfo != NULL)
		{
			MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);

			value = IvfincresNormValue(so->typeInfo, so->collation, value);

			MemoryContextSwitchTo(oldCtx);
		}

		/* Check dimensions match index */
		IvfincresCheckDim(so->dimensions, so->typeInfo, so->collation, value);
	}

	return value;
}

/*
 * Compute max heap items
 */
static int
ComputeMaxHeapItems(Size memory)
{
	Size		maxItems;

	if (memory < IVFINCRES_SORT_MEMORY)
		return 1;

	maxItems = Min(memory - IVFINCRES_SORT_MEMORY, MaxAllocSize) / sizeof(IvfincresBinaryNode);

	if (maxItems < 1)
		return 1;

	return Min(maxItems, INT_MAX);
}

#ifdef IVFINCRES_USE_READ_STREAM
/*
 * Get next block number for read stream
 */
static BlockNumber
IvfincresReadStreamNextBlock(ReadStream *stream, void *callback_private_data, void *per_buffer_data)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) callback_private_data;

	if (so->searchPage > so->lastContiguousPage)
	{
#if PG_VERSION_NUM >= 190000
		return read_stream_pause(stream);
#else
		return InvalidBlockNumber;
#endif
	}

	return so->searchPage++;
}
#endif

/*
 * Get next scan item
 */
static inline bool
IvfincresNextScanItem(IvfincresScanOpaque so, ItemPointerData *heaptid)
{
	if (so->useHeap)
	{
		IvfincresBinaryHeap *heap = &so->itemsHeap;

		if (heap->length < 1)
			return false;

		*heaptid = BinaryHeapRemoveFirst(heap).heaptid;
		return true;
	}
	else
	{
		bool		isnull;

		if (!tuplesort_gettupleslot(so->sortstate, true, false, so->mslot, NULL))
			return false;

		*heaptid = *((ItemPointer) DatumGetPointer(slot_getattr(so->mslot, 2, &isnull)));
		return true;
	}
}

/*
 * Prepare for an index scan
 */
IndexScanDesc
ivfincresbeginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	IvfincresScanOpaque so;
	int			lists;
	int			dimensions;
	int			probes;
	int			maxProbes;
	MemoryContext oldCtx;
	IvfincresMetaInfo meta;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	/* Get lists and dimensions from metapage */
	IvfincresReadMeta(index, &meta);
	lists = meta.lists;
	dimensions = meta.dimensions;

	probes = IvfincresGetProbes(lists);

	/* Safety check */
	if (probes < 1)
		elog(ERROR, "no probes");

	if (ivfincres_iterative_scan != IVFINCRES_ITERATIVE_SCAN_OFF)
		maxProbes = Max(ivfincres_max_probes, probes);
	else
		maxProbes = probes;

	if (probes > lists)
		probes = lists;

	if (maxProbes > lists)
		maxProbes = lists;

	so = palloc_object(IvfincresScanOpaqueData);
	so->typeInfo = IvfincresGetTypeInfo(index);
	so->first = true;
	so->probes = probes;
	so->maxProbes = maxProbes;
	so->dimensions = dimensions;
	so->version = meta.version;
	so->includeCount = meta.includeCount;
	so->value = PointerGetDatum(NULL);

	/*
	 * Owned and managed exclusively by IvfPrefilterScan / IvfincresIncludeScan;
	 * nothing else in the AM (including ivfincresrescan) writes them.
	 */
	so->prefilter = NULL;
	so->includeFilter = NULL;

	/* Set support functions */
	so->procinfo = index_getprocinfo(index, 1, IVFINCRES_DISTANCE_PROC);
	so->normprocinfo = IvfincresOptionalProcInfo(index, IVFINCRES_NORM_PROC);
	so->collation = index->rd_indcollation[0];
	so->isL2 = IvfincresIsL2Opclass(index);
	so->useResidual = (meta.version == IVFINCRES_VERSION_INCLUDE &&
					   (so->isL2 || so->normprocinfo != NULL));
	so->residualState = NULL;

	so->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
									   "Ivfincres scan temporary context",
									   ALLOCSET_DEFAULT_SIZES);
	so->batchCtx = AllocSetContextCreate(so->tmpCtx,
										 "Ivfincres batch context",
										 ALLOCSET_DEFAULT_SIZES);
	so->rerankCtx = AllocSetContextCreate(so->tmpCtx,
										  "Ivfincres rerank context",
										  ALLOCSET_DEFAULT_SIZES);

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->centerScratch = palloc_array_checked(float, dimensions);
	so->lists = palloc_array_checked(IvfincresScanList, maxProbes);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->listsHeap = pairingheap_allocate(CompareListsMaxHeap, NULL);

	so->useHeap = true;
	so->maxHeapItems = ComputeMaxHeapItems(mul_size(work_mem, 1024));
	BinaryHeapInit(&so->itemsHeap, Min(32 * 1024, so->maxHeapItems));
	BinaryHeapInit(&so->resultHeap, 1024);
	so->sortstate = NULL;

#ifdef IVFINCRES_USE_READ_STREAM
	if (so->version != IVFINCRES_VERSION_INCLUDE)
		so->stream = read_stream_begin_relation(READ_STREAM_DEFAULT, NULL, index, MAIN_FORKNUM, IvfincresReadStreamNextBlock, so, 0);
	else
		so->stream = NULL;
#endif

	MemoryContextSwitchTo(oldCtx);

	scan->opaque = so;

	return scan;
}

/*
 * Start or restart an index scan
 */
void
ivfincresrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;

	so->first = true;
	so->residualState = NULL;
	MemoryContextReset(so->batchCtx);
	BinaryHeapReset(&so->resultHeap);
	BinaryHeapReset(&so->itemsHeap);
	pairingheap_reset(so->listsHeap);
	so->listsCount = 0;
	so->listsVisited = 0;

	if (so->normprocinfo != NULL && DatumGetPointer(so->value) != NULL)
	{
		pfree(DatumGetPointer(so->value));
		so->value = PointerGetDatum(NULL);
	}

	if (keys && scan->numberOfKeys > 0)
		memmove(scan->keyData, keys, scan->numberOfKeys * sizeof(ScanKeyData));

	if (orderbys && scan->numberOfOrderBys > 0)
		memmove(scan->orderByData, orderbys, scan->numberOfOrderBys * sizeof(ScanKeyData));
}

/*
 * Fetch the next tuple in the given scan
 */
bool
ivfincresgettuple(IndexScanDesc scan, ScanDirection dir)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;

	/*
	 * Index can be used to scan backward, but Postgres doesn't support
	 * backward scan on operators
	 */
	Assert(ScanDirectionIsForward(dir));

	if (so->first)
	{
		Datum		value;

		/* Count index scan for stats */
		pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
		if (scan->instrument)
			scan->instrument->nsearches++;
#endif

		/* Safety check */
		if (scan->orderByData == NULL)
			elog(ERROR, "cannot scan ivfincres index without order");

		/* Requires MVCC-compliant snapshot as not able to pin during sorting */
		/* https://www.postgresql.org/docs/current/index-locking.html */
		if (!IsMVCCSnapshot(scan->xs_snapshot))
			elog(ERROR, "non-MVCC snapshots are not supported with ivfincres");

		value = GetScanValue(scan);
		so->value = value;
		IvfincresBench("GetScanLists", GetScanLists(scan, value));
		if (so->useResidual && DatumGetPointer(value) != NULL)
			LoadNextResidualBatch(scan);
		else
			IvfincresBench("GetScanItems", GetScanItems(scan, value));
		so->first = false;
	}

	if (so->useResidual && DatumGetPointer(so->value) != NULL)
	{
		if (!ResidualGetTuple(scan, &scan->xs_heaptid))
			return false;
		scan->xs_recheck = false;
		scan->xs_recheckorderby = false;
		return true;
	}

	while (!IvfincresNextScanItem(so, &scan->xs_heaptid))
	{
		if (so->listsVisited == so->listsCount)
			return false;

		IvfincresBench("GetScanItems", GetScanItems(scan, so->value));
	}

	scan->xs_recheck = false;
	scan->xs_recheckorderby = false;
	return true;
}

/*
 * Install (or clear) a prefilter TID set for a scan
 *
 * Used only by the IvfPrefilterScan custom node; a failure here would be a
 * pgvector bug, not a user error
 */
void
IvfincresScanSetPrefilter(IndexScanDesc scan, IvfincresPrefilter * pf)
{
	IvfincresScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincresbeginscan)
		elog(ERROR, "cannot set prefilter on non-ivfincres scan");

	so = (IvfincresScanOpaque) scan->opaque;
	so->prefilter = pf;
}

/*
 * Install the included-column filter for this scan. Only the include custom
 * scan writes this pointer. NULL clears it.
 */
void
IvfincresScanSetIncludeFilter(IndexScanDesc scan, IvfincresIncludeFilter *filter)
{
	IvfincresScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincresbeginscan)
		elog(ERROR, "cannot set include filter on non-ivfincres scan");

	so = (IvfincresScanOpaque) scan->opaque;
	so->includeFilter = filter;
}

/*
 * End a scan and release resources
 */
void
ivfincresendscan(IndexScanDesc scan)
{
	IvfincresScanOpaque so = (IvfincresScanOpaque) scan->opaque;

	/* Free any temporary files */
	if (so->sortstate != NULL)
		tuplesort_end(so->sortstate);

#ifdef IVFINCRES_USE_READ_STREAM
	if (so->stream != NULL)
		read_stream_end(so->stream);
#endif

	MemoryContextDelete(so->tmpCtx);

	pfree(so);
	scan->opaque = NULL;
}
