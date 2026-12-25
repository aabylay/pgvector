/*
 * Residual-first -> INCLUDE-filter-second -> top-k search engine for ivfincres2.
 */

#include "postgres.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>

#include "access/genam.h"
#include "access/itup.h"
#include "access/relscan.h"
#include "access/tupdesc.h"
#include "access/visibilitymap.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_type_d.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "lib/pairingheap.h"
#include "ivfincres2.h"
#include "ivfincres2include.h"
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

#ifdef IVFINCRES2_USE_READ_STREAM
#include "storage/read_stream.h"
#endif

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#define IVFINCRES2_SORT_MEMORY (64 * 1024)

#define GetScanList(ptr) pairingheap_container(Ivfincres2ScanList, ph_node, ptr)
#define GetScanListConst(ptr) pairingheap_const_container(Ivfincres2ScanList, ph_node, ptr)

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

static int
CompareLists(const void *a, const void *b)
{
	if (float8_lt(((const Ivfincres2ScanList *) a)->distance, ((const Ivfincres2ScanList *) b)->distance))
		return -1;

	if (float8_gt(((const Ivfincres2ScanList *) a)->distance, ((const Ivfincres2ScanList *) b)->distance))
		return 1;

	return 0;
}

static int
CompareListsMaxHeap(const pairingheap_node *a, const pairingheap_node *b, void *arg)
{
	return CompareLists(GetScanListConst(a), GetScanListConst(b));
}

static int
CompareNodesAsc(const void *a, const void *b)
{
	const Ivfincres2BinaryNode *na = (const Ivfincres2BinaryNode *) a;
	const Ivfincres2BinaryNode *nb = (const Ivfincres2BinaryNode *) b;

	if (float8_lt(na->distance, nb->distance))
		return -1;
	if (float8_gt(na->distance, nb->distance))
		return 1;
	return 0;
}

static void
BinaryHeapInit(Ivfincres2BinaryHeap *heap, int capacity)
{
	heap->nodes = palloc_array_checked(Ivfincres2BinaryNode, capacity);
	heap->length = 0;
	heap->capacity = capacity;
}

static void
BinaryHeapAddUnordered(Ivfincres2BinaryHeap *heap, Ivfincres2BinaryNode node)
{
	if (heap->length >= heap->capacity)
		elog(ERROR, "heap full");

	heap->nodes[heap->length++] = node;
}

static void
BinaryHeapGrow(Ivfincres2BinaryHeap *heap, int newCapacity)
{
	if (newCapacity > heap->capacity)
	{
		heap->nodes = repalloc_array_checked(heap->nodes, Ivfincres2BinaryNode, newCapacity);
		heap->capacity = newCapacity;
	}
}

static void
BinaryHeapSiftDown(Ivfincres2BinaryHeap *heap, int offset)
{
	Ivfincres2BinaryNode node = heap->nodes[offset];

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

static void
BinaryHeapBuild(Ivfincres2BinaryHeap *heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		BinaryHeapSiftDown(heap, i);
}

static Ivfincres2BinaryNode
BinaryHeapRemoveFirst(Ivfincres2BinaryHeap *heap)
{
	Ivfincres2BinaryNode node;

	if (heap->length < 1)
		elog(ERROR, "heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		BinaryHeapSiftDown(heap, 0);
	return node;
}

static void
BinaryHeapReset(Ivfincres2BinaryHeap *heap)
{
	heap->length = 0;
}

/* Max-heap operations for top-k maintenance (root = farthest distance in top-k) */
static void
MaxHeapPush(Ivfincres2BinaryHeap *heap, ItemPointerData tid, double distance)
{
	int			offset;
	Ivfincres2BinaryNode node = {tid, distance};

	if (heap->length >= heap->capacity)
	{
		int			newCap = heap->capacity > 0 ? heap->capacity * 2 : 64;

		BinaryHeapGrow(heap, newCap);
	}

	offset = heap->length++;
	while (offset > 0)
	{
		int			parent = (offset - 1) >> 1;

		if (float8_ge(heap->nodes[parent].distance, node.distance))
			break;

		heap->nodes[offset] = heap->nodes[parent];
		offset = parent;
	}
	heap->nodes[offset] = node;
}

static void
MaxHeapReplaceRoot(Ivfincres2BinaryHeap *heap, ItemPointerData tid, double distance)
{
	int			offset = 0;
	Ivfincres2BinaryNode node = {tid, distance};

	for (;;)
	{
		int			left = 2 * offset + 1;
		int			right = 2 * offset + 2;
		int			swap = left;

		if (left >= heap->length)
			break;

		if (right < heap->length && float8_gt(heap->nodes[right].distance, heap->nodes[left].distance))
			swap = right;

		if (float8_ge(node.distance, heap->nodes[swap].distance))
			break;

		heap->nodes[offset] = heap->nodes[swap];
		offset = swap;
	}

	heap->nodes[offset] = node;
}

static void
GetScanLists(IndexScanDesc scan, Datum value)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	BlockNumber nextblkno = IVFINCRES2_HEAD_BLKNO;
	double		maxDistance = DBL_MAX;
	Ivfincres2ScanList *prevscanlist = NULL;

	so->listsCount = 0;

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
			Ivfincres2List list = (Ivfincres2List) PageGetItem(cpage, PageGetItemId(cpage, offno));
			Ivfincres2ScanList *scanlist = NULL;
			Pointer		center;
			double		distance;

			if (so->version == IVFINCRES2_VERSION_INCLUDE)
				center = (Pointer) Ivfincres2ListGetCenter((Ivfincres2ListDataV2 *) list, so->includeCount);
			else
				center = (Pointer) &list->center;

			distance = DatumGetFloat8(so->distfunc(so->procinfo, so->collation, PointerGetDatum(center), value));

			if (prevscanlist != NULL && so->version != IVFINCRES2_VERSION_INCLUDE)
				prevscanlist->lastContiguousPage = list->startPage - 1;

			if (so->listsCount < so->maxProbes)
			{
				scanlist = &so->lists[so->listsCount++];
				scanlist->startPage = list->startPage;
				scanlist->lastContiguousPage = (so->version == IVFINCRES2_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;

				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				if (so->listsCount == so->maxProbes)
					maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}
			else if (float8_lt(distance, maxDistance))
			{
				scanlist = GetScanList(pairingheap_remove_first(so->listsHeap));

				scanlist->startPage = list->startPage;
				scanlist->lastContiguousPage = (so->version == IVFINCRES2_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;
				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}

			prevscanlist = scanlist;
		}

		nextblkno = Ivfincres2PageGetOpaque(cpage)->nextblkno;
		UnlockReleaseBuffer(cbuf);
	}

	Assert(so->listsCount == so->maxProbes);
	qsort(so->lists, so->listsCount, sizeof(Ivfincres2ScanList), CompareLists);
}

/* ---------- Unbounded / fallback PassSet helpers (used when !hasLimitK) ---------- */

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

static bool
PassIsEmpty(PassSet *set)
{
	if (set == NULL || set->kind == PASS_ALL)
		return false;

	return set->kind == PASS_NONE || set->members == 0;
}

static void
InitScanSortState(Ivfincres2ScanOpaque so)
{
	AttrNumber	attNums[] = {1};
	Oid			sortOperators[] = {Float8LessOperator};
	Oid			sortCollations[] = {InvalidOid};
	bool		nullsFirstFlags[] = {false};
	MemoryContext oldCtx;

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->tupdesc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(so->tupdesc, (AttrNumber) 1, "distance", FLOAT8OID, -1, 0);
	TupleDescInitEntry(so->tupdesc, (AttrNumber) 2, "heaptid", TIDOID, -1, 0);
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(so->tupdesc);
#endif

	so->sortstate = tuplesort_begin_heap(so->tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, IVFINCRES2_SORT_MEMORY / 1024, NULL, TUPLESORT_NONE);

	so->vslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsVirtual);
	so->mslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsMinimalTuple);

	MemoryContextSwitchTo(oldCtx);
}

static inline void
AddSortItem(Ivfincres2ScanOpaque so, double distance, ItemPointer heaptid)
{
	TupleTableSlot *slot = so->vslot;

	ExecClearTuple(slot);
	slot->tts_values[0] = Float8GetDatum(distance);
	slot->tts_isnull[0] = false;
	slot->tts_values[1] = PointerGetDatum(heaptid);
	slot->tts_isnull[1] = false;
	ExecStoreVirtualTuple(slot);

	tuplesort_puttupleslot(so->sortstate, slot);
}

static void
AddScanItem(Ivfincres2ScanOpaque so, double distance, ItemPointer heaptid)
{
	Ivfincres2BinaryHeap *heap = &so->itemsHeap;

	if (so->useHeap)
	{
		if (heap->length < heap->capacity)
		{
			Ivfincres2BinaryNode node = {*heaptid, distance};

			BinaryHeapAddUnordered(heap, node);
		}
		else if (heap->capacity < so->maxHeapItems)
		{
			Ivfincres2BinaryNode node = {*heaptid, distance};
			int			newCapacity = heap->capacity < so->maxHeapItems / 2 ? heap->capacity * 2 : so->maxHeapItems;

			BinaryHeapGrow(heap, newCapacity);
			BinaryHeapAddUnordered(heap, node);
		}
		else
		{
			if (so->sortstate == NULL)
				InitScanSortState(so);

			for (int i = 0; i < heap->length; i++)
				AddSortItem(so, heap->nodes[i].distance, &heap->nodes[i].heaptid);

			AddSortItem(so, distance, heaptid);
			so->useHeap = false;

			ereport(DEBUG1, (errmsg("ivfincres2 scan no longer fits into work_mem after %d tuples", heap->length)));
		}
	}
	else
		AddSortItem(so, distance, heaptid);
}

static inline double
ComputeExactDistanceFast(Ivfincres2ScanOpaque so, Datum vecDatum, Datum queryDatum)
{
	if (DatumGetPointer(queryDatum) == NULL)
		return 0.0;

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

static void
ScoreVectorPage(IndexScanDesc scan, Page page, Datum value, PassSet *set, bool checkSet)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
	bool		version2 = so->version == IVFINCRES2_VERSION_INCLUDE;

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		IndexTuple	itup;
		Datum		datum;
		bool		isnull;
		double		distance;

		if (version2)
		{
			if (checkSet && !PassHas(set, Ivfincres2EntryGetId(item)))
				continue;

			itup = Ivfincres2EntryGetTuple(item);
		}
		else
			itup = (IndexTuple) item;

		if (so->prefilter != NULL &&
			!Ivfincres2PrefilterContains(so->prefilter, &itup->t_tid))
			continue;

		datum = index_getattr(itup, 1, tupdesc, &isnull);
		if (isnull)
			continue;

		distance = ComputeExactDistanceFast(so, datum, value);
		so->exactDistances++;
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
		searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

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
			Ivfincres2VectorDirEntry *ent = (Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			pages++;
			if (ent->live_items > 0 &&
				PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				hits++;
		}

		dirBlk = Ivfincres2PageGetOpaque(page)->nextblkno;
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
			Ivfincres2VectorDirEntry *ent = (Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));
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

		dirBlk = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

static void
CopyListHeaderV2(Relation index, Ivfincres2ScanList *ref, int includeCount,
				 Ivfincres2ListDataV2 *header, Ivfincres2IncludeChain *chains)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	Ivfincres2ListDataV2 *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (Ivfincres2ListDataV2 *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(Ivfincres2ListDataV2));

	if (includeCount > 0 && chains != NULL)
		memcpy(chains, Ivfincres2ListGetChains(list), includeCount * sizeof(Ivfincres2IncludeChain));

	UnlockReleaseBuffer(buf);
}

typedef struct IncludeEval
{
	IndexScanDesc scan;
	Ivfincres2IncludeFilter *filter;
	Ivfincres2IncludeChain *chains;
	uint32		hwm;
	PassSet    *proto;
}			IncludeEval;

static bool
EvalIncludeLeaf(IncludeEval *ev, Ivfincres2IncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	Ivfincres2IncludeColumn *col = &ev->filter->columns[node->chainIndex];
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
			uint32		entry_id = Ivfincres2EntryGetId(item);
			Datum		datum;
			bool		isnull;

			if (entry_id >= ev->hwm)
				continue;
			if (cand != NULL && !PassHas(cand, entry_id))
				continue;
			if (PassHas(out, entry_id) || (done != NULL && PassHas(done, entry_id)))
				continue;

			datum = index_getattr(Ivfincres2EntryGetTuple(item), 1, col->tupdesc, &isnull);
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

		searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	return true;
}

static bool
EvalIncludeNode(IncludeEval *ev, Ivfincres2IncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	PassSet    *cur;
	int			last;
	bool		ok = true;

	check_stack_depth();

	if (PassIsEmpty(cand))
		return true;

	if (node->kind == IVFINCRES2_INCLUDE_LEAF)
		return EvalIncludeLeaf(ev, node, cand, done, out);

	if (node->kind == IVFINCRES2_INCLUDE_OR)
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

static void
ScanIncludedList(IndexScanDesc scan, Ivfincres2ScanList *ref, Datum value)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	Ivfincres2IncludeFilter *filter = so->includeFilter;
	Ivfincres2ListDataV2 header;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = palloc0_array_checked(Ivfincres2IncludeChain, so->includeCount);
	CopyListHeaderV2(scan->indexRelation, ref, so->includeCount, &header, ev.chains);
	ev.hwm = header.entry_hwm;

	set = PassCreate(header.entry_hwm, header.live_count, Ivfincres2IncludeMemBudget(), &fallback);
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

/* ---------- Residual-first -> INCLUDE-filter-second -> top-k search ---------- */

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
CopyBlockPage(Relation index, BlockNumber blkno, char *dstPage)
{
	Buffer		buf = ReadBuffer(index, blkno);
	Page		page;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	memcpy(dstPage, page, BLCKSZ);
	UnlockReleaseBuffer(buf);
}

typedef struct ColDirCache
{
	bool		loaded;
	Ivfincres2VectorDirEntry *entries;
	int			nentries;
	BlockNumber slotBlk[2];
	Buffer		slotBuf[2];
	uint32		slotMinId[2];
	uint32		slotMaxId[2];
	OffsetNumber slotHintOff[2];
	int			nextSlot;
	char		valScratch[MAXALIGN(IVFINCRES2_MAX_INCLUDE_WIDTH)];
}			ColDirCache;

typedef struct BatchPinTracker
{
	MemoryContextCallback cb;
	Buffer		vecBuf;
	BlockNumber vecBlk;
	int			nCols;
	ColDirCache *cols;
}			BatchPinTracker;

static void
BatchPinCleanup(void *arg)
{
	BatchPinTracker *pt = (BatchPinTracker *) arg;

	if (BufferIsValid(pt->vecBuf))
	{
		ReleaseBuffer(pt->vecBuf);
		pt->vecBuf = InvalidBuffer;
		pt->vecBlk = InvalidBlockNumber;
	}

	if (pt->cols != NULL)
	{
		for (int c = 0; c < pt->nCols; c++)
		{
			for (int s = 0; s < 2; s++)
			{
				if (BufferIsValid(pt->cols[c].slotBuf[s]))
				{
					ReleaseBuffer(pt->cols[c].slotBuf[s]);
					pt->cols[c].slotBuf[s] = InvalidBuffer;
					pt->cols[c].slotBlk[s] = InvalidBlockNumber;
				}
			}
		}
	}
}

static inline void
ReleaseColPins(ColDirCache *cols, int nCols)
{
	for (int c = 0; c < nCols; c++)
	{
		for (int s = 0; s < 2; s++)
		{
			if (BufferIsValid(cols[c].slotBuf[s]))
			{
				ReleaseBuffer(cols[c].slotBuf[s]);
				cols[c].slotBuf[s] = InvalidBuffer;
				cols[c].slotBlk[s] = InvalidBlockNumber;
			}
		}
	}
}

typedef struct EntryFilterCtx
{
	Relation	index;
	Ivfincres2IncludeFilter *filter;
	Ivfincres2IncludeChain *chains;
	ColDirCache *cols;
	bool		residualSorted;
	int			evalCount;
}			EntryFilterCtx;

static void
LoadColDir(Relation index, BlockNumber dirStart, ColDirCache *cd)
{
	int			cap = 16;
	int			n = 0;
	BlockNumber blk = dirStart;

	cd->entries = palloc_array_checked(Ivfincres2VectorDirEntry, cap);

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;

		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			const Ivfincres2VectorDirEntry *ent =
				(const Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->live_items == 0)
				continue;

			if (n >= cap)
			{
				cap *= 2;
				cd->entries = repalloc_array_checked(cd->entries, Ivfincres2VectorDirEntry, cap);
			}
			cd->entries[n++] = *ent;
		}

		blk = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	cd->nentries = n;
	cd->loaded = true;
}

static IndexTuple
SearchPageForEntryIdHint(Page page, uint32 entry_id, bool sorted, OffsetNumber *hintOff)
{
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);

	if (maxoffno < FirstOffsetNumber)
		return NULL;

	if (sorted)
	{
		int			lo = (int) FirstOffsetNumber;
		int			hi = (int) maxoffno;

		if (hintOff != NULL && *hintOff >= FirstOffsetNumber && *hintOff <= maxoffno)
		{
			OffsetNumber h = *hintOff;
			Item		item = PageGetItem(page, PageGetItemId(page, h));
			uint32		hid = Ivfincres2EntryGetId(item);

			if (hid == entry_id)
				return Ivfincres2EntryGetTuple(item);
			if (hid < entry_id)
			{
				if (h < maxoffno)
				{
					OffsetNumber nxt = OffsetNumberNext(h);
					Item		nitem = PageGetItem(page, PageGetItemId(page, nxt));
					uint32		nid = Ivfincres2EntryGetId(nitem);

					if (nid == entry_id)
					{
						*hintOff = nxt;
						return Ivfincres2EntryGetTuple(nitem);
					}
					if (nid > entry_id)
						return NULL;
					lo = (int) OffsetNumberNext(nxt);
				}
				else
					return NULL;
			}
			else
			{
				if (h > FirstOffsetNumber)
				{
					OffsetNumber prv = OffsetNumberPrev(h);
					Item		pitem = PageGetItem(page, PageGetItemId(page, prv));
					uint32		pid = Ivfincres2EntryGetId(pitem);

					if (pid == entry_id)
					{
						*hintOff = prv;
						return Ivfincres2EntryGetTuple(pitem);
					}
					if (pid < entry_id)
						return NULL;
					hi = (int) OffsetNumberPrev(prv);
				}
				else
					return NULL;
			}
		}

		while (lo <= hi)
		{
			int			mid = lo + ((hi - lo) >> 1);
			Item		item = PageGetItem(page, PageGetItemId(page, (OffsetNumber) mid));
			uint32		mid_id = Ivfincres2EntryGetId(item);

			if (mid_id == entry_id)
			{
				if (hintOff != NULL)
					*hintOff = (OffsetNumber) mid;
				return Ivfincres2EntryGetTuple(item);
			}
			if (mid_id < entry_id)
				lo = mid + 1;
			else
				hi = mid - 1;
		}

		return NULL;
	}

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));

		if (Ivfincres2EntryGetId(item) == entry_id)
			return Ivfincres2EntryGetTuple(item);
	}

	return NULL;
}

static bool
EvalColumnPageSlot(ColDirCache *cd, int s, Ivfincres2IncludeColumn *col,
				   uint32 entry_id, bool sorted,
				   Datum *datumOut, bool *isnullOut)
{
	Page		page;
	IndexTuple	itup;

	LockBuffer(cd->slotBuf[s], BUFFER_LOCK_SHARE);
	page = BufferGetPage(cd->slotBuf[s]);
	itup = SearchPageForEntryIdHint(page, entry_id, sorted, &cd->slotHintOff[s]);
	if (itup == NULL)
	{
		LockBuffer(cd->slotBuf[s], BUFFER_LOCK_UNLOCK);
		return false;
	}

	*datumOut = index_getattr(itup, 1, col->tupdesc, isnullOut);
	if (!*isnullOut)
	{
		Form_pg_attribute att = TupleDescAttr(col->tupdesc, 0);

		if (!att->attbyval)
		{
			Size		sz = (att->attlen > 0) ?
				(Size) att->attlen :
				(Size) VARSIZE_ANY(DatumGetPointer(*datumOut));

			Assert(sz <= sizeof(cd->valScratch));
			memcpy(cd->valScratch, DatumGetPointer(*datumOut), sz);
			*datumOut = PointerGetDatum(cd->valScratch);
		}
	}
	LockBuffer(cd->slotBuf[s], BUFFER_LOCK_UNLOCK);
	return true;
}

static bool
LookupColumnDatum(EntryFilterCtx *ctx, int chainIndex, uint32 entry_id,
				  Ivfincres2IncludeColumn *col, Datum *datumOut, bool *isnullOut)
{
	ColDirCache *cd = &ctx->cols[chainIndex];
	BlockNumber targetBlk = InvalidBlockNumber;
	uint32		targetMin = 0;
	uint32		targetMax = 0;
	int			s;

	/* Check 2-slot pinned page cache first */
	for (s = 0; s < 2; s++)
	{
		if (BufferIsValid(cd->slotBuf[s]) &&
			entry_id >= cd->slotMinId[s] && entry_id <= cd->slotMaxId[s])
		{
			if (EvalColumnPageSlot(cd, s, col, entry_id, ctx->residualSorted, datumOut, isnullOut))
				return true;
			if (ctx->residualSorted)
				return false;
		}
	}

	if (!cd->loaded)
		LoadColDir(ctx->index, ctx->chains[chainIndex].dirStartPage, cd);

	if (cd->nentries == 0)
		return false;

	if (ctx->residualSorted)
	{
		int			lo = 0;
		int			hi = cd->nentries - 1;

		while (lo <= hi)
		{
			int			mid = lo + ((hi - lo) >> 1);

			if (cd->entries[mid].max_entry_id < entry_id)
				lo = mid + 1;
			else if (cd->entries[mid].min_entry_id > entry_id)
				hi = mid - 1;
			else
			{
				targetBlk = cd->entries[mid].blkno;
				targetMin = cd->entries[mid].min_entry_id;
				targetMax = cd->entries[mid].max_entry_id;
				break;
			}
		}

		if (!BlockNumberIsValid(targetBlk))
			return false;

		if (!BufferIsValid(cd->slotBuf[0]))
			s = 0;
		else if (!BufferIsValid(cd->slotBuf[1]))
			s = 1;
		else
		{
			s = cd->nextSlot;
			cd->nextSlot ^= 1;
			ReleaseBuffer(cd->slotBuf[s]);
			cd->slotBuf[s] = InvalidBuffer;
		}

		cd->slotBuf[s] = ReadBuffer(ctx->index, targetBlk);
		cd->slotBlk[s] = targetBlk;
		cd->slotMinId[s] = targetMin;
		cd->slotMaxId[s] = targetMax;
		cd->slotHintOff[s] = InvalidOffsetNumber;

		return EvalColumnPageSlot(cd, s, col, entry_id, true, datumOut, isnullOut);
	}

	/* Unsorted post-INSERT fallback: scan matching directory pages */
	for (int i = 0; i < cd->nentries; i++)
	{
		if (entry_id < cd->entries[i].min_entry_id || entry_id > cd->entries[i].max_entry_id)
			continue;

		targetBlk = cd->entries[i].blkno;
		s = cd->nextSlot;
		cd->nextSlot ^= 1;
		if (BufferIsValid(cd->slotBuf[s]))
		{
			ReleaseBuffer(cd->slotBuf[s]);
			cd->slotBuf[s] = InvalidBuffer;
		}
		cd->slotBuf[s] = ReadBuffer(ctx->index, targetBlk);
		cd->slotBlk[s] = targetBlk;
		cd->slotMinId[s] = cd->entries[i].min_entry_id;
		cd->slotMaxId[s] = cd->entries[i].max_entry_id;
		cd->slotHintOff[s] = InvalidOffsetNumber;

		if (EvalColumnPageSlot(cd, s, col, entry_id, false, datumOut, isnullOut))
			return true;
	}

	return false;
}

static bool
EvalIncludeForEntry(EntryFilterCtx *ctx, Ivfincres2IncludeNode *node, uint32 entry_id)
{
	check_stack_depth();

	if (node->kind == IVFINCRES2_INCLUDE_LEAF)
	{
		Ivfincres2IncludeColumn *col = &ctx->filter->columns[node->chainIndex];
		ExprContext *econtext = ctx->filter->econtext;
		Datum		datum;
		bool		isnull;

		if (!LookupColumnDatum(ctx, node->chainIndex, entry_id, col, &datum, &isnull))
			return false;

		if ((++ctx->evalCount & 63) == 0)
			ResetExprContext(econtext);

		ExecClearTuple(col->slot);
		col->slot->tts_values[0] = datum;
		col->slot->tts_isnull[0] = isnull;
		ExecStoreVirtualTuple(col->slot);
		econtext->ecxt_scantuple = col->slot;

		return ExecQual(node->qual, econtext);
	}

	if (node->kind == IVFINCRES2_INCLUDE_AND)
	{
		for (int i = 0; i < node->nchildren; i++)
		{
			if (!EvalIncludeForEntry(ctx, &node->children[i], entry_id))
				return false;
		}
		return true;
	}

	for (int i = 0; i < node->nchildren; i++)
	{
		if (EvalIncludeForEntry(ctx, &node->children[i], entry_id))
			return true;
	}
	return false;
}

static bool
ResidualExactDistancePinned(IndexScanDesc scan, const Ivfincres2ResidualItem *it,
							Datum query, bool sorted, BatchPinTracker *pt,
							double *distOut, ItemPointerData *tidOut)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	Page		page;
	OffsetNumber maxoffno;
	IndexTuple	foundItup = NULL;
	bool		scored = false;

	if (pt->vecBlk != it->blkno)
	{
		if (BufferIsValid(pt->vecBuf))
			ReleaseBuffer(pt->vecBuf);
		pt->vecBuf = ReadBuffer(scan->indexRelation, it->blkno);
		pt->vecBlk = it->blkno;
	}

	LockBuffer(pt->vecBuf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(pt->vecBuf);
	maxoffno = PageGetMaxOffsetNumber(page);

	if (it->offno != InvalidOffsetNumber && it->offno <= maxoffno)
	{
		Item		item = PageGetItem(page, PageGetItemId(page, it->offno));

		if (Ivfincres2EntryGetId(item) == it->entry_id)
			foundItup = Ivfincres2EntryGetTuple(item);
	}

	if (foundItup == NULL)
		foundItup = SearchPageForEntryIdHint(page, it->entry_id, sorted, NULL);

	if (foundItup != NULL)
	{
		Datum		datum;
		bool		isnull;

		datum = index_getattr(foundItup, 1, tupdesc, &isnull);
		if (!isnull)
		{
			*distOut = ComputeExactDistanceFast(so, datum, query);
			*tidOut = foundItup->t_tid;
			so->exactDistances++;
			scored = true;
		}
	}

	LockBuffer(pt->vecBuf, BUFFER_LOCK_UNLOCK);
	return scored;
}

static bool
CheckHeapCandidate(Ivfincres2ScanOpaque so, ItemPointerData *tid)
{
	ItemPointerData fetchTid;
	bool		call_again = false;

	if (so->heapRel == NULL || so->heapFetch == NULL)
		return true;

	/* Fast path: if all WHERE clauses were pushed to INCLUDE and page is all-visible, no heap fetch */
	if (so->heapQual == NULL &&
		VM_ALL_VISIBLE(so->heapRel, ItemPointerGetBlockNumber(tid), &so->vmbuffer))
		return true;

	so->heapChecks++;
	fetchTid = *tid;

	do
	{
		if (table_index_fetch_tuple(so->heapFetch, &fetchTid, so->snapshot,
									so->heapSlot, &call_again, NULL))
		{
			if (so->heapQual == NULL)
			{
				ExecClearTuple(so->heapSlot);
				return true;
			}

			ResetExprContext(so->heapEcontext);
			so->heapEcontext->ecxt_scantuple = so->heapSlot;
			if (ExecQual(so->heapQual, so->heapEcontext))
			{
				ExecClearTuple(so->heapSlot);
				return true;
			}
		}
	} while (call_again);

	ExecClearTuple(so->heapSlot);
	return false;
}

static int
CompareResidualScanItems(const void *a, const void *b)
{
	const Ivfincres2ResidualItem *ia = (const Ivfincres2ResidualItem *) a;
	const Ivfincres2ResidualItem *ib = (const Ivfincres2ResidualItem *) b;

	if (ia->residual < ib->residual)
		return -1;
	if (ia->residual > ib->residual)
		return 1;
	return 0;
}

static Ivfincres2ResDirEntry *
LoadResDir(Relation index, BlockNumber dirStart, int *nOut)
{
	int			cap = 16;
	int			n = 0;
	Ivfincres2ResDirEntry *entries = palloc_array_checked(Ivfincres2ResDirEntry, cap);
	BlockNumber blk = dirStart;

	while (BlockNumberIsValid(blk))
	{
		Buffer		buf = ReadBuffer(index, blk);
		Page		page;
		OffsetNumber maxoffno;

		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			const Ivfincres2ResDirEntry *ent =
				(const Ivfincres2ResDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			if (ent->live_items == 0)
				continue;

			if (n >= cap)
			{
				cap *= 2;
				entries = repalloc_array_checked(entries, Ivfincres2ResDirEntry, cap);
			}
			entries[n++] = *ent;
		}

		blk = Ivfincres2PageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	*nOut = n;
	return entries;
}

static void
ProcessUnsortedResidualList(IndexScanDesc scan, Ivfincres2ScanOpaque so,
							const Ivfincres2ListDataV2 *header,
							EntryFilterCtx *ev, double d,
							BatchPinTracker *pt,
							int targetK, bool *hasThreshold, double *tauMetric)
{
	int			cap = Max((int) header->live_count, 16);
	int			n = 0;
	Ivfincres2ResidualItem *items = palloc_array_checked(Ivfincres2ResidualItem, cap);
	BlockNumber searchPage = header->residualStartPage;
	int			lo,
				hi,
				left,
				right;

	while (BlockNumberIsValid(searchPage))
	{
		Buffer		buf = ReadBuffer(scan->indexRelation, searchPage);
		Page		page;
		Ivfincres2PageOpaqueDataV2 *opaque;
		OffsetNumber maxoffno;

		CHECK_FOR_INTERRUPTS();

		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		opaque = Ivfincres2PageGetOpaqueV2(page);
		maxoffno = PageGetMaxOffsetNumber(page);

		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			const Ivfincres2ResidualItem *src =
				(const Ivfincres2ResidualItem *) PageGetItem(page, PageGetItemId(page, offno));

			if (n >= cap)
			{
				cap *= 2;
				items = repalloc_array_checked(items, Ivfincres2ResidualItem, cap);
			}
			items[n++] = *src;
		}

		searchPage = opaque->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	if (n == 0)
	{
		pfree(items);
		return;
	}

	qsort(items, n, sizeof(Ivfincres2ResidualItem), CompareResidualScanItems);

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

	left = lo - 1;
	right = lo;

	for (;;)
	{
		double		lb_l = (left >= 0) ? ResidualMetricLB(d, items[left].residual, so->isL2) : DBL_MAX;
		double		lb_r = (right < n) ? ResidualMetricLB(d, items[right].residual, so->isL2) : DBL_MAX;
		bool		leftValid = (left >= 0) && (!*hasThreshold || lb_l <= *tauMetric);
		bool		rightValid = (right < n) && (!*hasThreshold || lb_r <= *tauMetric);
		const Ivfincres2ResidualItem *it;
		double		dist;
		ItemPointerData tid;

		if (!leftValid && !rightValid)
		{
			if (left >= 0 || right < n)
				so->boundVisited++;
			break;
		}

		so->boundVisited++;

		if (leftValid && (!rightValid || lb_l <= lb_r))
			it = &items[left--];
		else
			it = &items[right++];

		so->filterEvals++;
		if (!EvalIncludeForEntry(ev, so->includeFilter->root, it->entry_id))
			continue;

		so->filterPassed++;
		if (!ResidualExactDistancePinned(scan, it, so->value, false,
										 pt, &dist, &tid))
			continue;

		if (!*hasThreshold)
		{
			if (!CheckHeapCandidate(so, &tid))
				continue;
			MaxHeapPush(&so->topHeap, tid, dist);
			if (so->topHeap.length >= targetK)
			{
				*hasThreshold = true;
				*tauMetric = so->topHeap.nodes[0].distance;
			}
		}
		else if (float8_lt(dist, *tauMetric))
		{
			if (!CheckHeapCandidate(so, &tid))
				continue;
			MaxHeapReplaceRoot(&so->topHeap, tid, dist);
			*tauMetric = so->topHeap.nodes[0].distance;
		}
	}

	pfree(items);
}

/*
 * Scan the next batch of up to so->probes lists using residual-first ->
 * INCLUDE-filter-second -> exact-distance -> top-k pruning.
 */
static void
ScanBatchResidualTopK(IndexScanDesc scan)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	int			remaining = so->listsCount - so->listsVisited;
	int			maxBatch = Min(so->probes, remaining);
	int			batchProbes = 0;
	int			targetK = so->remainingK;
	bool		hasThreshold = false;
	double		tauMetric = DBL_MAX;
	Ivfincres2IncludeChain *chains = NULL;
	ColDirCache *cols = NULL;
	BatchPinTracker *pt;
	char	   *resLeftPage;
	char	   *resRightPage;
	char	   *resLeftPtr;
	MemoryContext oldCtx;

	MemoryContextReset(so->batchCtx);
	BinaryHeapReset(&so->topHeap);
	so->emitIdx = 0;
	so->emitLen = 0;

	if (maxBatch <= 0 || targetK <= 0)
		return;

	oldCtx = MemoryContextSwitchTo(so->batchCtx);

	chains = palloc0_array_checked(Ivfincres2IncludeChain, so->includeCount);
	cols = palloc0_array_checked(ColDirCache, so->includeCount);
	for (int c = 0; c < so->includeCount; c++)
	{
		cols[c].slotBlk[0] = InvalidBlockNumber;
		cols[c].slotBlk[1] = InvalidBlockNumber;
		cols[c].slotBuf[0] = InvalidBuffer;
		cols[c].slotBuf[1] = InvalidBuffer;
	}

	pt = palloc0_object(BatchPinTracker);
	pt->vecBuf = InvalidBuffer;
	pt->vecBlk = InvalidBlockNumber;
	pt->nCols = so->includeCount;
	pt->cols = cols;
	pt->cb.func = BatchPinCleanup;
	pt->cb.arg = pt;
	MemoryContextRegisterResetCallback(so->batchCtx, &pt->cb);

	resLeftPage = (char *) palloc(BLCKSZ);
	resRightPage = (char *) palloc(BLCKSZ);

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		Ivfincres2ScanList *scanlist = &so->lists[so->listsVisited++];
		Ivfincres2ListDataV2 header;
		double		d;
		int			nRes = 0;
		Ivfincres2ResDirEntry *resDir;
		int			splitPg;
		int			lo,
					hi;
		OffsetNumber maxoffno;
		bool		leftValid = false;
		bool		rightValid = false;
		int			leftPg = 0;
		int			rightPg = 0;
		OffsetNumber leftOff = InvalidOffsetNumber;
		OffsetNumber rightOff = InvalidOffsetNumber;
		Ivfincres2ResidualItem leftItem;
		Ivfincres2ResidualItem rightItem;
		EntryFilterCtx ev;

		CHECK_FOR_INTERRUPTS();

		/* Compute Euclidean query-to-center distance directly from GetScanLists distance */
		d = so->isL2 ?
			sqrt(Max(scanlist->distance, 0.0)) :
			sqrt(Max(2.0 * (1.0 + scanlist->distance), 0.0));

		CopyListHeaderV2(scan->indexRelation, scanlist, so->includeCount, &header, chains);

		if (header.live_count == 0 || !BlockNumberIsValid(header.residualStartPage))
			continue;

		/* List-level residual range pruning (0 extra page reads!) */
		if (hasThreshold && header.residual_sorted)
		{
			if (d < (double) header.min_residual &&
				ResidualMetricLB(d, header.min_residual, so->isL2) > tauMetric)
				continue;
			if (d > (double) header.max_residual &&
				ResidualMetricLB(d, header.max_residual, so->isL2) > tauMetric)
				continue;
		}

		for (int c = 0; c < so->includeCount; c++)
		{
			cols[c].loaded = false;
			cols[c].entries = NULL;
			cols[c].nentries = 0;
			cols[c].slotBlk[0] = InvalidBlockNumber;
			cols[c].slotBlk[1] = InvalidBlockNumber;
			cols[c].slotBuf[0] = InvalidBuffer;
			cols[c].slotBuf[1] = InvalidBuffer;
			cols[c].nextSlot = 0;
		}

		ev.index = scan->indexRelation;
		ev.filter = so->includeFilter;
		ev.chains = chains;
		ev.cols = cols;
		ev.residualSorted = (header.residual_sorted != 0);
		ev.evalCount = 0;
		ResetExprContext(so->includeFilter->econtext);

		if (!header.residual_sorted || !BlockNumberIsValid(header.residualDirStartPage))
		{
			ProcessUnsortedResidualList(scan, so, &header, &ev, d, pt,
										targetK, &hasThreshold, &tauMetric);
			ReleaseColPins(cols, so->includeCount);
			continue;
		}

		resDir = LoadResDir(scan->indexRelation, header.residualDirStartPage, &nRes);
		if (nRes == 0)
			continue;

		/* Binary search resDir for first page whose max_residual >= d */
		lo = 0;
		hi = nRes - 1;
		while (lo < hi)
		{
			int			mid = lo + ((hi - lo) >> 1);

			if ((double) resDir[mid].max_residual < d)
				lo = mid + 1;
			else
				hi = mid;
		}
		splitPg = lo;

		/* Read splitPg into resRightPage and binary search for first item with residual >= d */
		CopyBlockPage(scan->indexRelation, resDir[splitPg].blkno, resRightPage);
		maxoffno = PageGetMaxOffsetNumber((Page) resRightPage);
		resLeftPtr = resLeftPage;

		lo = (int) FirstOffsetNumber;
		hi = (int) maxoffno + 1;
		while (lo < hi)
		{
			int			mid = lo + ((hi - lo) >> 1);
			const Ivfincres2ResidualItem *cand =
				(const Ivfincres2ResidualItem *) PageGetItem((Page) resRightPage,
															 PageGetItemId((Page) resRightPage, (OffsetNumber) mid));

			if ((double) cand->residual < d)
				lo = mid + 1;
			else
				hi = mid;
		}

		if (lo <= (int) maxoffno)
		{
			rightValid = true;
			rightPg = splitPg;
			rightOff = (OffsetNumber) lo;
			rightItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resRightPage,
																	   PageGetItemId((Page) resRightPage, rightOff));
		}

		if (lo > (int) FirstOffsetNumber)
		{
			leftValid = true;
			leftPg = splitPg;
			leftOff = OffsetNumberPrev((OffsetNumber) lo);
			/* Share resRightPage without memcpy until rightPg advances off splitPg */
			resLeftPtr = resRightPage;
			leftItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resLeftPtr,
																	  PageGetItemId((Page) resLeftPtr, leftOff));
		}
		else if (splitPg > 0)
		{
			int			prevPg = splitPg - 1;

			if (!hasThreshold || (double) resDir[prevPg].max_residual >= d ||
				ResidualMetricLB(d, resDir[prevPg].max_residual, so->isL2) <= tauMetric)
			{
				CopyBlockPage(scan->indexRelation, resDir[prevPg].blkno, resLeftPage);
				resLeftPtr = resLeftPage;
				leftPg = prevPg;
				leftOff = PageGetMaxOffsetNumber((Page) resLeftPtr);
				if (leftOff >= FirstOffsetNumber)
				{
					leftValid = true;
					leftItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resLeftPtr,
																			  PageGetItemId((Page) resLeftPtr, leftOff));
				}
			}
		}

		for (;;)
		{
			double		lb_l;
			double		lb_r;
			Ivfincres2ResidualItem curItem;
			double		dist;
			ItemPointerData tid;

			if (leftValid)
			{
				lb_l = ResidualMetricLB(d, leftItem.residual, so->isL2);
				if (hasThreshold && lb_l > tauMetric)
					leftValid = false;
			}
			else
				lb_l = DBL_MAX;

			if (rightValid)
			{
				lb_r = ResidualMetricLB(d, rightItem.residual, so->isL2);
				if (hasThreshold && lb_r > tauMetric)
					rightValid = false;
			}
			else
				lb_r = DBL_MAX;

			if (!leftValid && !rightValid)
				break;

			so->boundVisited++;

			if (leftValid && (!rightValid || lb_l <= lb_r))
			{
				curItem = leftItem;

				/* Advance left cursor */
				if (leftOff > FirstOffsetNumber)
				{
					leftOff = OffsetNumberPrev(leftOff);
					leftItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resLeftPtr,
																			  PageGetItemId((Page) resLeftPtr, leftOff));
				}
				else if (leftPg > 0)
				{
					leftPg--;
					if (hasThreshold && (double) resDir[leftPg].max_residual < d &&
						ResidualMetricLB(d, resDir[leftPg].max_residual, so->isL2) > tauMetric)
					{
						leftValid = false;
					}
					else
					{
						CopyBlockPage(scan->indexRelation, resDir[leftPg].blkno, resLeftPage);
						resLeftPtr = resLeftPage;
						leftOff = PageGetMaxOffsetNumber((Page) resLeftPtr);
						if (leftOff >= FirstOffsetNumber)
							leftItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resLeftPtr,
																					  PageGetItemId((Page) resLeftPtr, leftOff));
						else
							leftValid = false;
					}
				}
				else
					leftValid = false;
			}
			else
			{
				OffsetNumber rmax = PageGetMaxOffsetNumber((Page) resRightPage);

				curItem = rightItem;

				/* Advance right cursor */
				if (rightOff < rmax)
				{
					rightOff = OffsetNumberNext(rightOff);
					rightItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resRightPage,
																			   PageGetItemId((Page) resRightPage, rightOff));
				}
				else if (rightPg + 1 < nRes)
				{
					rightPg++;
					if (hasThreshold && (double) resDir[rightPg].min_residual > d &&
						ResidualMetricLB(d, resDir[rightPg].min_residual, so->isL2) > tauMetric)
					{
						rightValid = false;
					}
					else
					{
						if (leftValid && resLeftPtr == resRightPage)
						{
							memcpy(resLeftPage, resRightPage, BLCKSZ);
							resLeftPtr = resLeftPage;
						}
						CopyBlockPage(scan->indexRelation, resDir[rightPg].blkno, resRightPage);
						if (PageGetMaxOffsetNumber((Page) resRightPage) >= FirstOffsetNumber)
						{
							rightOff = FirstOffsetNumber;
							rightItem = *(const Ivfincres2ResidualItem *) PageGetItem((Page) resRightPage,
																					   PageGetItemId((Page) resRightPage, rightOff));
						}
						else
							rightValid = false;
					}
				}
				else
					rightValid = false;
			}

			/* Step 2: Check INCLUDE filter ONLY after residual bound passes */
			so->filterEvals++;
			if (!EvalIncludeForEntry(&ev, so->includeFilter->root, curItem.entry_id))
				continue;

			/* Step 3: Score exact vector */
			so->filterPassed++;
			if (!ResidualExactDistancePinned(scan, &curItem, so->value, true,
											 pt, &dist, &tid))
				continue;

			/* Step 4: Update top-k (checking heap visibility / unpushed quals only when needed) */
			if (!hasThreshold)
			{
				if (!CheckHeapCandidate(so, &tid))
					continue;

				MaxHeapPush(&so->topHeap, tid, dist);
				if (so->topHeap.length >= targetK)
				{
					hasThreshold = true;
					tauMetric = so->topHeap.nodes[0].distance;
				}
			}
			else if (float8_lt(dist, tauMetric))
			{
				if (!CheckHeapCandidate(so, &tid))
					continue;

				MaxHeapReplaceRoot(&so->topHeap, tid, dist);
				tauMetric = so->topHeap.nodes[0].distance;
			}
		}

		ReleaseColPins(cols, so->includeCount);
	}

	if (BufferIsValid(pt->vecBuf))
	{
		ReleaseBuffer(pt->vecBuf);
		pt->vecBuf = InvalidBuffer;
		pt->vecBlk = InvalidBlockNumber;
	}

	MemoryContextSwitchTo(oldCtx);

	if (so->topHeap.length > 1)
		qsort(so->topHeap.nodes, so->topHeap.length, sizeof(Ivfincres2BinaryNode), CompareNodesAsc);

	so->emitIdx = 0;
	so->emitLen = so->topHeap.length;
}

static bool
ResidualTopKGetTuple(IndexScanDesc scan, ItemPointerData *heaptid)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;

	for (;;)
	{
		CHECK_FOR_INTERRUPTS();

		if (so->hasLimitK && so->emittedCount >= so->targetK)
			return false;

		if (so->emitIdx < so->emitLen)
		{
			*heaptid = so->topHeap.nodes[so->emitIdx++].heaptid;
			so->emittedCount++;
			return true;
		}

		if (so->listsVisited >= so->listsCount)
			return false;

		so->remainingK = so->targetK - so->emittedCount;
		if (so->remainingK <= 0)
			return false;

		ScanBatchResidualTopK(scan);
	}
}

/* ---------- Fallback / unfiltered GetScanItems ---------- */

static void
GetScanItems(IndexScanDesc scan, Datum value)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
	int			batchProbes = 0;
	bool		useInclude = so->includeFilter != NULL && so->includeFilter->root != NULL;

	if (useInclude && !ivfincres2_include_filter)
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

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		Ivfincres2ScanList *scanlist = &so->lists[so->listsVisited++];

		if (so->version == IVFINCRES2_VERSION_INCLUDE)
		{
			if (useInclude)
				ScanIncludedList(scan, scanlist, value);
			else
				ScanVectorChain(scan, scanlist->startPage, value, NULL, false);
		}
		else
		{
			BlockNumber searchPage;

#ifdef IVFINCRES2_USE_READ_STREAM
			searchPage = InvalidBlockNumber;
			so->searchPage = scanlist->startPage;
			so->lastContiguousPage = scanlist->lastContiguousPage;
#if PG_VERSION_NUM >= 190000
			read_stream_resume(so->stream);
#else
			read_stream_reset(so->stream);
#endif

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
					searchPage = Ivfincres2PageGetOpaque(page)->nextblkno;

				UnlockReleaseBuffer(buf);
			}
#else
			searchPage = scanlist->startPage;
#endif

			ScanVectorChain(scan, searchPage, value, NULL, false);
		}
	}

	if (so->useHeap)
		BinaryHeapBuild(&so->itemsHeap);
	else
		tuplesort_performsort(so->sortstate);
}

static Datum
ZeroDistance(FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2)
{
	return Float8GetDatum(0.0);
}

static Datum
GetScanValue(IndexScanDesc scan)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;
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

		Assert(!VARATT_IS_COMPRESSED(DatumGetPointer(value)));
		Assert(!VARATT_IS_EXTENDED(DatumGetPointer(value)));

		if (so->normprocinfo != NULL)
		{
			MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);

			value = Ivfincres2NormValue(so->typeInfo, so->collation, value);
			MemoryContextSwitchTo(oldCtx);
		}

		Ivfincres2CheckDim(so->dimensions, so->typeInfo, so->collation, value);
	}

	return value;
}

static int
ComputeMaxHeapItems(Size memory)
{
	Size		maxItems;

	if (memory < IVFINCRES2_SORT_MEMORY)
		return 1;

	maxItems = Min(memory - IVFINCRES2_SORT_MEMORY, MaxAllocSize) / sizeof(Ivfincres2BinaryNode);

	if (maxItems < 1)
		return 1;

	return Min(maxItems, INT_MAX);
}

#ifdef IVFINCRES2_USE_READ_STREAM
static BlockNumber
Ivfincres2ReadStreamNextBlock(ReadStream *stream, void *callback_private_data, void *per_buffer_data)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) callback_private_data;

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

static inline bool
Ivfincres2NextScanItem(Ivfincres2ScanOpaque so, ItemPointerData *heaptid)
{
	if (so->useHeap)
	{
		Ivfincres2BinaryHeap *heap = &so->itemsHeap;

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

IndexScanDesc
ivfincres2beginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	Ivfincres2ScanOpaque so;
	int			lists;
	int			dimensions;
	int			probes;
	int			maxProbes;
	MemoryContext oldCtx;
	Ivfincres2MetaInfo meta;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	Ivfincres2ReadMeta(index, &meta);
	lists = meta.lists;
	dimensions = meta.dimensions;

	probes = Ivfincres2GetProbes(lists);
	if (probes < 1)
		elog(ERROR, "no probes");

	if (ivfincres2_iterative_scan != IVFINCRES2_ITERATIVE_SCAN_OFF)
		maxProbes = Max(ivfincres2_max_probes, probes);
	else
		maxProbes = probes;

	if (probes > lists)
		probes = lists;

	if (maxProbes > lists)
		maxProbes = lists;

	so = palloc0_object(Ivfincres2ScanOpaqueData);
	so->typeInfo = Ivfincres2GetTypeInfo(index);
	so->first = true;
	so->probes = probes;
	so->maxProbes = maxProbes;
	so->dimensions = dimensions;
	so->version = meta.version;
	so->includeCount = meta.includeCount;
	so->value = PointerGetDatum(NULL);

	so->prefilter = NULL;
	so->includeFilter = NULL;

	so->procinfo = index_getprocinfo(index, 1, IVFINCRES2_DISTANCE_PROC);
	so->normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_NORM_PROC);
	so->collation = index->rd_indcollation[0];
	so->isL2 = Ivfincres2IsL2Opclass(index);
	so->vmbuffer = InvalidBuffer;

	so->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
									   "Ivfincres2 scan temporary context",
									   ALLOCSET_DEFAULT_SIZES);
	so->batchCtx = AllocSetContextCreate(so->tmpCtx,
										 "Ivfincres2 batch context",
										 ALLOCSET_DEFAULT_SIZES);
	so->rerankCtx = AllocSetContextCreate(so->tmpCtx,
										  "Ivfincres2 rerank context",
										  ALLOCSET_DEFAULT_SIZES);

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->lists = palloc_array_checked(Ivfincres2ScanList, maxProbes);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->listsHeap = pairingheap_allocate(CompareListsMaxHeap, NULL);

	so->useHeap = true;
	so->maxHeapItems = ComputeMaxHeapItems(mul_size(work_mem, 1024));
	BinaryHeapInit(&so->itemsHeap, Min(32 * 1024, so->maxHeapItems));
	BinaryHeapInit(&so->topHeap, 64);
	so->sortstate = NULL;

#ifdef IVFINCRES2_USE_READ_STREAM
	if (so->version != IVFINCRES2_VERSION_INCLUDE)
		so->stream = read_stream_begin_relation(READ_STREAM_DEFAULT, NULL, index, MAIN_FORKNUM, Ivfincres2ReadStreamNextBlock, so, 0);
	else
		so->stream = NULL;
#endif

	MemoryContextSwitchTo(oldCtx);

	scan->opaque = so;
	return scan;
}

void
ivfincres2rescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;

	so->first = true;
	so->useResidualTopK = false;
	so->remainingK = so->targetK;
	so->emittedCount = 0;
	so->emitIdx = 0;
	so->emitLen = 0;
	MemoryContextReset(so->batchCtx);
	BinaryHeapReset(&so->topHeap);
	BinaryHeapReset(&so->itemsHeap);
	pairingheap_reset(so->listsHeap);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->boundVisited = 0;
	so->filterEvals = 0;
	so->filterPassed = 0;
	so->exactDistances = 0;
	so->heapChecks = 0;

	if (BufferIsValid(so->vmbuffer))
	{
		ReleaseBuffer(so->vmbuffer);
		so->vmbuffer = InvalidBuffer;
	}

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

bool
ivfincres2gettuple(IndexScanDesc scan, ScanDirection dir)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;

	Assert(ScanDirectionIsForward(dir));

	if (so->first)
	{
		Datum		value;
		bool		hasInclude;

		pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
		if (scan->instrument)
			scan->instrument->nsearches++;
#endif

		if (scan->orderByData == NULL)
			elog(ERROR, "cannot scan ivfincres2 index without order");

		if (!IsMVCCSnapshot(scan->xs_snapshot))
			elog(ERROR, "non-MVCC snapshots are not supported with ivfincres2");

		value = GetScanValue(scan);
		so->value = value;

		hasInclude = (so->includeFilter != NULL && so->includeFilter->root != NULL);
		if (hasInclude && !ivfincres2_include_filter)
		{
			if (so->includeFilter->fallbackReason == NULL)
				so->includeFilter->fallbackReason = "disabled";
			hasInclude = false;
		}

		so->useResidualTopK = (so->version == IVFINCRES2_VERSION_INCLUDE &&
							   (so->isL2 || so->normprocinfo != NULL) &&
							   DatumGetPointer(value) != NULL &&
							   hasInclude &&
							   so->hasLimitK);
		so->remainingK = so->targetK;
		so->emittedCount = 0;
		so->first = false;

		if (so->useResidualTopK && so->targetK == 0)
			return false;

		Ivfincres2Bench("GetScanLists", GetScanLists(scan, value));

		if (so->useResidualTopK)
			ScanBatchResidualTopK(scan);
		else
			Ivfincres2Bench("GetScanItems", GetScanItems(scan, value));
	}

	if (so->useResidualTopK)
	{
		if (!ResidualTopKGetTuple(scan, &scan->xs_heaptid))
			return false;
		scan->xs_recheck = false;
		scan->xs_recheckorderby = false;
		return true;
	}

	while (!Ivfincres2NextScanItem(so, &scan->xs_heaptid))
	{
		if (so->listsVisited == so->listsCount)
			return false;

		Ivfincres2Bench("GetScanItems", GetScanItems(scan, so->value));
	}

	scan->xs_recheck = false;
	scan->xs_recheckorderby = false;
	return true;
}

void
Ivfincres2ScanSetPrefilter(IndexScanDesc scan, Ivfincres2Prefilter *pf)
{
	Ivfincres2ScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincres2beginscan)
		elog(ERROR, "cannot set prefilter on non-ivfincres2 scan");

	so = (Ivfincres2ScanOpaque) scan->opaque;
	so->prefilter = pf;
}

void
Ivfincres2ScanSetIncludeFilter(IndexScanDesc scan, Ivfincres2IncludeFilter *filter)
{
	Ivfincres2ScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincres2beginscan)
		elog(ERROR, "cannot set include filter on non-ivfincres2 scan");

	so = (Ivfincres2ScanOpaque) scan->opaque;
	so->includeFilter = filter;
}

void
Ivfincres2ScanSetTopK(IndexScanDesc scan, bool hasLimitK, int targetK)
{
	Ivfincres2ScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincres2beginscan)
		elog(ERROR, "cannot set top-k on non-ivfincres2 scan");

	so = (Ivfincres2ScanOpaque) scan->opaque;
	so->hasLimitK = hasLimitK;
	so->targetK = targetK;
	so->remainingK = targetK;
}

void
Ivfincres2ScanSetHeapContext(IndexScanDesc scan, Relation heapRel, Snapshot snapshot,
							 struct IndexFetchTableData *heapFetch, TupleTableSlot *heapSlot,
							 ExprState *heapQual, ExprContext *heapEcontext)
{
	Ivfincres2ScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincres2beginscan)
		elog(ERROR, "cannot set heap context on non-ivfincres2 scan");

	so = (Ivfincres2ScanOpaque) scan->opaque;
	so->heapRel = heapRel;
	so->snapshot = snapshot;
	so->heapFetch = heapFetch;
	so->heapSlot = heapSlot;
	so->heapQual = heapQual;
	so->heapEcontext = heapEcontext;
}

void
Ivfincres2ScanGetStats(IndexScanDesc scan, int64 *boundVisited, int64 *filterEvals,
					   int64 *filterPassed, int64 *exactDistances, int64 *heapChecks)
{
	Ivfincres2ScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincres2beginscan)
	{
		*boundVisited = 0;
		*filterEvals = 0;
		*filterPassed = 0;
		*exactDistances = 0;
		*heapChecks = 0;
		return;
	}

	so = (Ivfincres2ScanOpaque) scan->opaque;
	*boundVisited = so->boundVisited;
	*filterEvals = so->filterEvals;
	*filterPassed = so->filterPassed;
	*exactDistances = so->exactDistances;
	*heapChecks = so->heapChecks;
}

void
ivfincres2endscan(IndexScanDesc scan)
{
	Ivfincres2ScanOpaque so = (Ivfincres2ScanOpaque) scan->opaque;

	if (BufferIsValid(so->vmbuffer))
	{
		ReleaseBuffer(so->vmbuffer);
		so->vmbuffer = InvalidBuffer;
	}

	if (so->sortstate != NULL)
		tuplesort_end(so->sortstate);

#ifdef IVFINCRES2_USE_READ_STREAM
	if (so->stream != NULL)
		read_stream_end(so->stream);
#endif

	MemoryContextDelete(so->tmpCtx);

	pfree(so);
	scan->opaque = NULL;
}
