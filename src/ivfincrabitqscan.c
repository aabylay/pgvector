#include "postgres.h"

#include <float.h>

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
#include "ivfincrabitq.h"
#include "ivfincrabitqinclude.h"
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

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#define IVFINCRABITQ_SORT_MEMORY (64 * 1024)

#define GetScanList(ptr) pairingheap_container(IvfincrabitqScanList, ph_node, ptr)
#define GetScanListConst(ptr) pairingheap_const_container(IvfincrabitqScanList, ph_node, ptr)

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
	if (float8_lt(((const IvfincrabitqScanList *) a)->distance, ((const IvfincrabitqScanList *) b)->distance))
		return -1;

	if (float8_gt(((const IvfincrabitqScanList *) a)->distance, ((const IvfincrabitqScanList *) b)->distance))
		return 1;

	return 0;
}

static int
CompareListsMaxHeap(const pairingheap_node *a, const pairingheap_node *b, void *arg)
{
	return CompareLists(GetScanListConst(a), GetScanListConst(b));
}

static void
BinaryHeapInit(IvfincrabitqBinaryHeap *heap, int capacity)
{
	heap->nodes = palloc_array_checked(IvfincrabitqBinaryNode, capacity);
	heap->length = 0;
	heap->capacity = capacity;
}

static void
BinaryHeapAddUnordered(IvfincrabitqBinaryHeap *heap, IvfincrabitqBinaryNode node)
{
	if (heap->length >= heap->capacity)
		elog(ERROR, "heap full");

	heap->nodes[heap->length++] = node;
}

static void
BinaryHeapGrow(IvfincrabitqBinaryHeap *heap, int newCapacity)
{
	if (newCapacity > heap->capacity)
	{
		heap->nodes = repalloc_array_checked(heap->nodes, IvfincrabitqBinaryNode, newCapacity);
		heap->capacity = newCapacity;
	}
}

static void
BinaryHeapSiftDown(IvfincrabitqBinaryHeap *heap, int offset)
{
	IvfincrabitqBinaryNode node = heap->nodes[offset];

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
BinaryHeapBuild(IvfincrabitqBinaryHeap *heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		BinaryHeapSiftDown(heap, i);
}

static void
BinaryHeapPush(IvfincrabitqBinaryHeap *heap, IvfincrabitqBinaryNode node)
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

static IvfincrabitqBinaryNode
BinaryHeapRemoveFirst(IvfincrabitqBinaryHeap *heap)
{
	IvfincrabitqBinaryNode node;

	if (heap->length < 1)
		elog(ERROR, "heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		BinaryHeapSiftDown(heap, 0);
	return node;
}

static void
BinaryHeapReset(IvfincrabitqBinaryHeap *heap)
{
	heap->length = 0;
}

static void
CandHeapSiftDown(IvfincrabitqCandHeap *heap, int offset)
{
	IvfincrabitqCandNode node = heap->nodes[offset];

	for (;;)
	{
		int			left = 2 * offset + 1;
		int			right = 2 * offset + 2;
		int			swap = left;

		if (right < heap->length && heap->nodes[left].lb >= heap->nodes[right].lb)
			swap = right;

		if (left >= heap->length || node.lb < heap->nodes[swap].lb)
			break;

		heap->nodes[offset] = heap->nodes[swap];
		offset = swap;
	}

	heap->nodes[offset] = node;
}

static void
CandHeapBuild(IvfincrabitqCandHeap *heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		CandHeapSiftDown(heap, i);
}

static inline IvfincrabitqCandNode
CandHeapRemoveFirst(IvfincrabitqCandHeap *heap)
{
	IvfincrabitqCandNode node;

	if (heap->length < 1)
		elog(ERROR, "candidate heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		CandHeapSiftDown(heap, 0);
	return node;
}

#ifdef IVFINCRABITQ_BENCH
static void
EmitBenchStats(IvfincrabitqScanOpaque so)
{
	elog(INFO, "ivfincrabitq_bench: rotate=%.3f ms lists=%.3f ms chains=%.3f ms sketch=%.3f ms heap=%.3f ms rerank=%.3f ms candidates=" INT64_FORMAT " exact=" INT64_FORMAT " sketch_on=%d",
		 INSTR_TIME_GET_MILLISEC(so->benchRotate),
		 INSTR_TIME_GET_MILLISEC(so->benchLists),
		 INSTR_TIME_GET_MILLISEC(so->benchChains),
		 INSTR_TIME_GET_MILLISEC(so->benchSketch),
		 INSTR_TIME_GET_MILLISEC(so->benchHeap),
		 INSTR_TIME_GET_MILLISEC(so->benchRerank),
		 so->sketchCandidates,
		 so->exactDistances,
		 (so->sketchKind == IVFINCRABITQ_SKETCH_RABITQ && ivfincrabitq_sketch) ? 1 : 0);
}

static void
ResetBenchStats(IvfincrabitqScanOpaque so)
{
	INSTR_TIME_SET_ZERO(so->benchRotate);
	INSTR_TIME_SET_ZERO(so->benchLists);
	INSTR_TIME_SET_ZERO(so->benchChains);
	INSTR_TIME_SET_ZERO(so->benchSketch);
	INSTR_TIME_SET_ZERO(so->benchHeap);
	INSTR_TIME_SET_ZERO(so->benchRerank);
}
#endif

static void
GetScanLists(IndexScanDesc scan)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	BlockNumber nextblkno = IVFINCRABITQ_HEAD_BLKNO;
	double		maxDistance = DBL_MAX;
	int			dimensions = so->dimensions;
	bool		isL2 = so->isL2;
	bool		isNull = so->isNullQuery;
	const float *qRot = so->qRot;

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
			IvfincrabitqListData *list = (IvfincrabitqListData *) PageGetItem(cpage, PageGetItemId(cpage, offno));
			IvfincrabitqScanList *scanlist = NULL;
			double		distance;

			if (isNull)
				distance = 0.0;
			else
			{
				Vector	   *center = IvfincrabitqListGetCenter(list, so->includeCount);

				if (isL2)
					distance = (double) VectorL2SquaredDistance(dimensions, center->x, (float *) qRot);
				else
					distance = (double) -VectorInnerProduct(dimensions, center->x, (float *) qRot);
			}

			if (so->listsCount < so->maxProbes)
			{
				scanlist = &so->lists[so->listsCount++];
				scanlist->startPage = list->startPage;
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
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;
				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}
		}

		nextblkno = IvfincrabitqPageGetOpaque(cpage)->nextblkno;
		UnlockReleaseBuffer(cbuf);
	}

	Assert(so->listsCount == so->maxProbes);

	qsort(so->lists, so->listsCount, sizeof(IvfincrabitqScanList), CompareLists);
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

static bool
PassIsEmpty(PassSet *set)
{
	if (set == NULL || set->kind == PASS_ALL)
		return false;

	return set->kind == PASS_NONE || set->members == 0;
}

static void
InitScanSortState(IvfincrabitqScanOpaque so)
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

	so->sortstate = tuplesort_begin_heap(so->tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, IVFINCRABITQ_SORT_MEMORY / 1024, NULL, TUPLESORT_NONE);

	so->vslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsVirtual);
	so->mslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsMinimalTuple);

	MemoryContextSwitchTo(oldCtx);
}

static inline void
AddSortItem(IvfincrabitqScanOpaque so, double distance, ItemPointer heaptid)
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
AddScanItem(IvfincrabitqScanOpaque so, double distance, ItemPointer heaptid)
{
	IvfincrabitqBinaryHeap *heap = &so->itemsHeap;

	if (so->useHeap)
	{
		if (heap->length < heap->capacity)
		{
			IvfincrabitqBinaryNode node = {*heaptid, distance};

			BinaryHeapAddUnordered(heap, node);
		}
		else if (heap->capacity < so->maxHeapItems)
		{
			IvfincrabitqBinaryNode node = {*heaptid, distance};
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

			ereport(DEBUG1, (errmsg("ivfincrabitq scan no longer fits into work_mem after %d tuples", heap->length)));
		}
	}
	else
		AddSortItem(so, distance, heaptid);
}

static inline double
ComputeExactDistance(IvfincrabitqScanOpaque so, Datum vecDatum, Datum queryDatum)
{
	if (so->isNullQuery)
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
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		IndexTuple	itup;
		Datum		datum;
		bool		isnull;
		double		distance;

		if (checkSet && !PassHas(set, IvfincrabitqEntryGetId(item)))
			continue;

		itup = IvfincrabitqEntryGetTuple(item);
		datum = index_getattr(itup, 1, tupdesc, &isnull);

		if (isnull)
			continue;

		distance = ComputeExactDistance(so, datum, value);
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
		searchPage = IvfincrabitqPageGetOpaque(page)->nextblkno;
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
			IvfincrabitqVectorDirEntry *ent = (IvfincrabitqVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			pages++;
			if (ent->live_items > 0 &&
				PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				hits++;
		}

		dirBlk = IvfincrabitqPageGetOpaque(page)->nextblkno;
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
			IvfincrabitqVectorDirEntry *ent = (IvfincrabitqVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));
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

		dirBlk = IvfincrabitqPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

static void
CopyListHeader(Relation index, IvfincrabitqScanList *ref, int includeCount, int dimensions,
			   IvfincrabitqListData *header, IvfincrabitqIncludeChain *chains, float *centerOut)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	IvfincrabitqListData *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (IvfincrabitqListData *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(IvfincrabitqListData));

	if (includeCount > 0 && chains != NULL)
		memcpy(chains, IvfincrabitqListGetChains(list), includeCount * sizeof(IvfincrabitqIncludeChain));

	if (centerOut != NULL)
	{
		Vector	   *center = IvfincrabitqListGetCenter(list, includeCount);

		memcpy(centerOut, center->x, mul_size((Size) dimensions, sizeof(float)));
	}

	UnlockReleaseBuffer(buf);
}

typedef struct IncludeEval
{
	IndexScanDesc scan;
	IvfincrabitqIncludeFilter *filter;
	IvfincrabitqIncludeChain *chains;
	uint32		hwm;
	PassSet    *proto;
}			IncludeEval;

static bool
EvalIncludeLeaf(IncludeEval *ev, IvfincrabitqIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	IvfincrabitqIncludeColumn *col = &ev->filter->columns[node->chainIndex];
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
			uint32		entry_id = IvfincrabitqEntryGetId(item);
			Datum		datum;
			bool		isnull;

			if (entry_id >= ev->hwm)
				continue;
			if (cand != NULL && !PassHas(cand, entry_id))
				continue;
			if (PassHas(out, entry_id) || (done != NULL && PassHas(done, entry_id)))
				continue;

			datum = index_getattr(IvfincrabitqEntryGetTuple(item), 1, col->tupdesc, &isnull);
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

		searchPage = IvfincrabitqPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	return true;
}

static bool
EvalIncludeNode(IncludeEval *ev, IvfincrabitqIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	PassSet    *cur;
	int			last;
	bool		ok = true;

	check_stack_depth();

	if (PassIsEmpty(cand))
		return true;

	if (node->kind == IVFINCRABITQ_INCLUDE_LEAF)
		return EvalIncludeLeaf(ev, node, cand, done, out);

	if (node->kind == IVFINCRABITQ_INCLUDE_OR)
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

static PassSet *
BuildListPassingSet(IndexScanDesc scan, IvfincrabitqListData *header,
					IvfincrabitqIncludeChain *chains)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	IvfincrabitqIncludeFilter *filter = so->includeFilter;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;
	bool		evalOk = false;
#ifdef IVFINCRABITQ_BENCH
	instr_time	tStart,
				tEnd;

	INSTR_TIME_SET_CURRENT(tStart);
#endif

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = chains;
	ev.hwm = header->entry_hwm;

	set = PassCreate(header->entry_hwm, header->live_count, IvfincrabitqIncludeMemBudget(), &fallback);
	ev.proto = set;

	if (fallback != NULL && filter->fallbackReason == NULL)
		filter->fallbackReason = fallback;

	if (set->kind != PASS_ALL && set->kind != PASS_NONE)
	{
		evalOk = EvalIncludeNode(&ev, filter->root, NULL, NULL, set);
		if (!evalOk)
		{
			if (filter->fallbackReason == NULL)
				filter->fallbackReason = "memory";
			PassFree(set);
			set = palloc0_object(PassSet);
			set->kind = PASS_ALL;
			set->hwm = header->entry_hwm;
		}
	}

#ifdef IVFINCRABITQ_BENCH
	INSTR_TIME_SET_CURRENT(tEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchChains, tEnd, tStart);
#endif

	return set;
}

static void
ScanIncludedListExact(IndexScanDesc scan, IvfincrabitqScanList *ref, Datum value)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	IvfincrabitqListData header;
	IvfincrabitqIncludeChain *chains;
	PassSet    *set;

	chains = (so->includeCount > 0) ? palloc0_array_checked(IvfincrabitqIncludeChain, so->includeCount) : NULL;
	CopyListHeader(scan->indexRelation, ref, so->includeCount, so->dimensions, &header, chains, NULL);

	set = BuildListPassingSet(scan, &header, chains);

	if (set->kind == PASS_ALL)
		ScanVectorChain(scan, header.startPage, value, NULL, false);
	else if (set->kind != PASS_NONE)
		ScanVectorsUsingDirectory(scan, header.startPage, header.dirStartPage, set, value);

	PassFree(set);
	if (chains != NULL)
		pfree(chains);
}

static void
ScanBatchExact(IndexScanDesc scan, Datum value, bool useInclude)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	int			batchProbes = 0;
#ifdef IVFINCRABITQ_BENCH
	instr_time	tHeapStart,
				tHeapEnd;
#endif

	so->batchIsSketch = false;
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
		IvfincrabitqScanList *scanlist = &so->lists[so->listsVisited++];

		if (useInclude)
			ScanIncludedListExact(scan, scanlist, value);
		else
			ScanVectorChain(scan, scanlist->startPage, value, NULL, false);
	}

#ifdef IVFINCRABITQ_BENCH
	INSTR_TIME_SET_CURRENT(tHeapStart);
#endif
	if (so->useHeap)
		BinaryHeapBuild(&so->itemsHeap);
	else
		tuplesort_performsort(so->sortstate);
#ifdef IVFINCRABITQ_BENCH
	INSTR_TIME_SET_CURRENT(tHeapEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchHeap, tHeapEnd, tHeapStart);
#endif
}

static bool
ScanBatchSketch(IndexScanDesc scan, bool useInclude)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	int			batchProbes = 0;
	Size		workBudget = mul_size((Size) work_mem, 1024);
	int			maxCands = (int) Min(workBudget / sizeof(IvfincrabitqCandNode), (Size) INT_MAX);
	IvfincrabitqIncludeChain *chains = NULL;
	bool		ok = true;
#ifdef IVFINCRABITQ_BENCH
	instr_time	tHeapStart,
				tHeapEnd;
#endif

	if (maxCands < 1)
		return false;

	so->candHeap.length = 0;
	BinaryHeapReset(&so->resultHeap);

	if (useInclude && so->includeCount > 0)
		chains = palloc0_array_checked(IvfincrabitqIncludeChain, so->includeCount);

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		IvfincrabitqScanList *scanlist = &so->lists[so->listsVisited++];
		IvfincrabitqListData header;
		PassSet    *set = NULL;
		BlockNumber searchPage;
		IvfincrabitqListQuery qp;
#ifdef IVFINCRABITQ_BENCH
		instr_time	tSkStart,
					tSkEnd;
#endif

		CopyListHeader(scan->indexRelation, scanlist, so->includeCount, so->dimensions,
					   &header, chains, so->centerScratch);

		if (useInclude)
		{
			set = BuildListPassingSet(scan, &header, chains);
			if (PassIsEmpty(set))
			{
				PassFree(set);
				continue;
			}
		}

		searchPage = header.sketchChain.startPage;
		if (!BlockNumberIsValid(searchPage) || header.entry_hwm == 0)
		{
			PassFree(set);
			continue;
		}

#ifdef IVFINCRABITQ_BENCH
		INSTR_TIME_SET_CURRENT(tSkStart);
#endif

		IvfincrabitqPrepareListQuery(so->dimensions, so->sketchWords, so->isL2,
									 ivfincrabitq_epsilon, so->qRot, so->centerScratch,
									 so->qCenterScratch, so->planesScratch, &qp);

		while (BlockNumberIsValid(searchPage))
		{
			Buffer		buf;
			Page		page;
			IvfincrabitqPageOpaque opaque;

			CHECK_FOR_INTERRUPTS();

			buf = ReadBuffer(scan->indexRelation, searchPage);
			LockBuffer(buf, BUFFER_LOCK_SHARE);
			page = BufferGetPage(buf);
			opaque = IvfincrabitqPageGetOpaque(page);

			if (opaque->live_items > 0 &&
				(set == NULL || PassRange(set, opaque->min_entry_id, opaque->max_entry_id, opaque->live_items)))
			{
				if (set == NULL || set->kind == PASS_ALL)
				{
					ok = IvfincrabitqScanSketchPage(page, header.entry_hwm,
													NULL, 0, &qp,
													&so->candHeap, maxCands,
													&so->sketchCandidates);
				}
				else if (set->kind == PASS_BITMAP)
				{
					ok = IvfincrabitqScanSketchPage(page, header.entry_hwm,
													set->bits, set->hwm, &qp,
													&so->candHeap, maxCands,
													&so->sketchCandidates);
				}
				else
				{
					const IvfincrabitqSketchItem *batchItems[MaxOffsetNumber];
					OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
					int			nbatch = 0;

					for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
					{
						const IvfincrabitqSketchItem *item =
							(const IvfincrabitqSketchItem *) PageGetItem(page, PageGetItemId(page, offno));

						if (item->entry_id >= header.entry_hwm)
							continue;
						if (!PassHas(set, item->entry_id))
							continue;
						batchItems[nbatch++] = item;
					}

					if (nbatch > 0)
						ok = IvfincrabitqEvalSketchBatch(batchItems, nbatch, &qp,
														 &so->candHeap, maxCands,
														 &so->sketchCandidates);
				}
			}

			searchPage = opaque->nextblkno;
			UnlockReleaseBuffer(buf);

			if (!ok)
				break;
		}

#ifdef IVFINCRABITQ_BENCH
		INSTR_TIME_SET_CURRENT(tSkEnd);
		INSTR_TIME_ACCUM_DIFF(so->benchSketch, tSkEnd, tSkStart);
#endif

		PassFree(set);
		if (!ok)
			break;
	}

	if (chains != NULL)
		pfree(chains);

	if (!ok)
	{
		so->candHeap.length = 0;
		return false;
	}

#ifdef IVFINCRABITQ_BENCH
	INSTR_TIME_SET_CURRENT(tHeapStart);
#endif
	CandHeapBuild(&so->candHeap);
#ifdef IVFINCRABITQ_BENCH
	INSTR_TIME_SET_CURRENT(tHeapEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchHeap, tHeapEnd, tHeapStart);
#endif

	so->batchIsSketch = true;
	return true;
}

static void
GetScanItems(IndexScanDesc scan, Datum value)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	bool		useInclude = so->includeFilter != NULL && so->includeFilter->root != NULL;
	bool		useSketch = (so->sketchKind == IVFINCRABITQ_SKETCH_RABITQ && ivfincrabitq_sketch && !so->isNullQuery);
	int			batchStart = so->listsVisited;

	if (useInclude && !ivfincrabitq_include_filter)
	{
		if (so->includeFilter->fallbackReason == NULL)
			so->includeFilter->fallbackReason = "disabled";
		useInclude = false;
	}

	if (useSketch)
	{
		if (ScanBatchSketch(scan, useInclude))
			return;

		/* Candidate array exceeded work_mem: fall back to exact path for this batch */
		so->sketchFallbackReason = "memory";
		so->listsVisited = batchStart;
	}

	ScanBatchExact(scan, value, useInclude);
}

static Datum
ZeroDistance(FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2)
{
	return Float8GetDatum(0.0);
}

static Datum
GetScanValue(IndexScanDesc scan)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;
	Datum		value;

	if (scan->orderByData->sk_flags & SK_ISNULL)
	{
		value = PointerGetDatum(NULL);
		so->isNullQuery = true;
		so->distfunc = ZeroDistance;
	}
	else
	{
		value = scan->orderByData->sk_argument;
		so->isNullQuery = false;
		so->distfunc = FunctionCall2Coll;

		Assert(!VARATT_IS_COMPRESSED(DatumGetPointer(value)));
		Assert(!VARATT_IS_EXTENDED(DatumGetPointer(value)));

		if (so->normprocinfo != NULL)
		{
			MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);

			value = IvfincrabitqNormValue(so->typeInfo, so->collation, value);
			MemoryContextSwitchTo(oldCtx);
		}

		IvfincrabitqCheckDim(so->dimensions, so->typeInfo, so->collation, value);
	}

	return value;
}

static int
ComputeMaxHeapItems(Size memory)
{
	Size		maxItems;

	if (memory < IVFINCRABITQ_SORT_MEMORY)
		return 1;

	maxItems = Min(memory - IVFINCRABITQ_SORT_MEMORY, MaxAllocSize) / sizeof(IvfincrabitqBinaryNode);

	if (maxItems < 1)
		return 1;

	return Min(maxItems, INT_MAX);
}

static inline bool
NextExactScanItem(IvfincrabitqScanOpaque so, ItemPointerData *heaptid)
{
	if (so->useHeap)
	{
		IvfincrabitqBinaryHeap *heap = &so->itemsHeap;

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
ivfincrabitqbeginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	IvfincrabitqScanOpaque so;
	IvfincrabitqAmCache *cache;
	int			lists;
	int			dimensions;
	int			probes;
	int			maxProbes;
	MemoryContext oldCtx;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	cache = IvfincrabitqGetAmCache(index);
	lists = cache->meta.lists;
	dimensions = cache->meta.dimensions;

	probes = IvfincrabitqGetProbes(lists);

	if (probes < 1)
		elog(ERROR, "no probes");

	if (ivfincrabitq_iterative_scan != IVFINCRABITQ_ITERATIVE_SCAN_OFF)
		maxProbes = Max(ivfincrabitq_max_probes, probes);
	else
		maxProbes = probes;

	if (probes > lists)
		probes = lists;

	if (maxProbes > lists)
		maxProbes = lists;

	so = palloc0_object(IvfincrabitqScanOpaqueData);
	so->typeInfo = IvfincrabitqGetTypeInfo(index);
	so->amcache = cache;
	so->first = true;
	so->probes = probes;
	so->maxProbes = maxProbes;
	so->dimensions = dimensions;
	so->version = cache->meta.version;
	so->includeCount = cache->meta.includeCount;
	so->sketchKind = cache->meta.sketchKind;
	so->sketchDims = cache->meta.sketchDims;
	so->sketchWords = cache->meta.sketchWords;
	so->isL2 = cache->isL2;
	so->value = PointerGetDatum(NULL);
	so->includeFilter = NULL;

	so->procinfo = index_getprocinfo(index, 1, IVFINCRABITQ_DISTANCE_PROC);
	so->normprocinfo = IvfincrabitqOptionalProcInfo(index, IVFINCRABITQ_NORM_PROC);
	so->collation = index->rd_indcollation[0];

	so->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
									   "Ivfincrabitq scan temporary context",
									   ALLOCSET_DEFAULT_SIZES);
	so->rerankCtx = AllocSetContextCreate(so->tmpCtx,
										  "Ivfincrabitq rerank context",
										  ALLOCSET_DEFAULT_SIZES);

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->qRot = palloc_array_checked(float, dimensions);
	so->qCenterScratch = palloc_array_checked(float, dimensions);
	so->centerScratch = palloc_array_checked(float, dimensions);
	so->planesScratch = palloc_array_checked(uint64, mul_size(4, Max(so->sketchWords, 1)));

	so->lists = palloc_array_checked(IvfincrabitqScanList, maxProbes);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->listsHeap = pairingheap_allocate(CompareListsMaxHeap, NULL);

	so->useHeap = true;
	so->maxHeapItems = ComputeMaxHeapItems(mul_size(work_mem, 1024));
	BinaryHeapInit(&so->itemsHeap, Min(32 * 1024, so->maxHeapItems));
	BinaryHeapInit(&so->resultHeap, 1024);
	so->candHeap.nodes = NULL;
	so->candHeap.length = 0;
	so->candHeap.capacity = 0;
	so->sortstate = NULL;

	MemoryContextSwitchTo(oldCtx);

#ifdef IVFINCRABITQ_BENCH
	ResetBenchStats(so);
#endif

	scan->opaque = so;

	return scan;
}

void
ivfincrabitqrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;

#ifdef IVFINCRABITQ_BENCH
	if (!so->first)
		EmitBenchStats(so);
	ResetBenchStats(so);
#endif

	so->first = true;
	pairingheap_reset(so->listsHeap);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->candHeap.length = 0;
	BinaryHeapReset(&so->resultHeap);
	BinaryHeapReset(&so->itemsHeap);
	so->batchIsSketch = false;
	so->sketchCandidates = 0;
	so->exactDistances = 0;
	so->sketchFallbackReason = NULL;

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

static bool
RerankTopCandidate(IndexScanDesc scan, IvfincrabitqScanOpaque so)
{
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	IvfincrabitqCandNode cand = CandHeapRemoveFirst(&so->candHeap);
	Buffer		buf;
	Page		page;
	OffsetNumber maxoffno;
	IndexTuple	foundItup = NULL;
	ItemPointerData heaptid;
	double		distance = 0.0;
	bool		scored = false;

	buf = ReadBuffer(scan->indexRelation, cand.vecBlkno);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	maxoffno = PageGetMaxOffsetNumber(page);

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));

		if (IvfincrabitqEntryGetId(item) == cand.entry_id)
		{
			foundItup = IvfincrabitqEntryGetTuple(item);
			break;
		}
	}

	if (foundItup != NULL)
	{
		Datum		datum;
		bool		isnull;

		datum = index_getattr(foundItup, 1, tupdesc, &isnull);
		if (!isnull)
		{
			distance = ComputeExactDistance(so, datum, so->value);
			heaptid = foundItup->t_tid;
			so->exactDistances++;
			scored = true;
		}
	}

	UnlockReleaseBuffer(buf);

	if (scored)
	{
		MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);
		IvfincrabitqBinaryNode node = {heaptid, distance};

		BinaryHeapPush(&so->resultHeap, node);
		MemoryContextSwitchTo(oldCtx);
	}

	return scored;
}

bool
ivfincrabitqgettuple(IndexScanDesc scan, ScanDirection dir)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;

	Assert(ScanDirectionIsForward(dir));

	if (so->first)
	{
		Datum		value;
#ifdef IVFINCRABITQ_BENCH
		instr_time	tStart,
					tEnd;
#endif

		pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
		if (scan->instrument)
			scan->instrument->nsearches++;
#endif

		if (scan->orderByData == NULL)
			elog(ERROR, "cannot scan ivfincrabitq index without order");

		if (!IsMVCCSnapshot(scan->xs_snapshot))
			elog(ERROR, "non-MVCC snapshots are not supported with ivfincrabitq");

		value = GetScanValue(scan);
		so->value = value;

		if (!so->isNullQuery)
		{
#ifdef IVFINCRABITQ_BENCH
			INSTR_TIME_SET_CURRENT(tStart);
#endif
			IvfincrabitqRotateVector(so->dimensions, so->amcache->rotation,
									 ((Vector *) DatumGetPointer(value))->x, so->qRot);
#ifdef IVFINCRABITQ_BENCH
			INSTR_TIME_SET_CURRENT(tEnd);
			INSTR_TIME_ACCUM_DIFF(so->benchRotate, tEnd, tStart);
#endif
		}

#ifdef IVFINCRABITQ_BENCH
		INSTR_TIME_SET_CURRENT(tStart);
#endif
		GetScanLists(scan);
#ifdef IVFINCRABITQ_BENCH
		INSTR_TIME_SET_CURRENT(tEnd);
		INSTR_TIME_ACCUM_DIFF(so->benchLists, tEnd, tStart);
#endif
		GetScanItems(scan, value);
		so->first = false;
	}

	for (;;)
	{
		CHECK_FOR_INTERRUPTS();

		if (so->batchIsSketch)
		{
			if (so->resultHeap.length > 0 &&
				(so->candHeap.length == 0 ||
				 float8_le(so->resultHeap.nodes[0].distance, (double) so->candHeap.nodes[0].lb)))
			{
				scan->xs_heaptid = BinaryHeapRemoveFirst(&so->resultHeap).heaptid;
				scan->xs_recheck = false;
				scan->xs_recheckorderby = false;
				return true;
			}

			if (so->candHeap.length > 0)
			{
#ifdef IVFINCRABITQ_BENCH
				instr_time	tRStart,
							tREnd;

				INSTR_TIME_SET_CURRENT(tRStart);
#endif
				RerankTopCandidate(scan, so);
#ifdef IVFINCRABITQ_BENCH
				INSTR_TIME_SET_CURRENT(tREnd);
				INSTR_TIME_ACCUM_DIFF(so->benchRerank, tREnd, tRStart);
#endif
				continue;
			}
		}
		else
		{
			if (NextExactScanItem(so, &scan->xs_heaptid))
			{
				scan->xs_recheck = false;
				scan->xs_recheckorderby = false;
				return true;
			}
		}

		if (so->listsVisited == so->listsCount)
			return false;

		GetScanItems(scan, so->value);
	}
}

void
IvfincrabitqScanSetIncludeFilter(IndexScanDesc scan, IvfincrabitqIncludeFilter *filter)
{
	IvfincrabitqScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincrabitqbeginscan)
		elog(ERROR, "cannot set include filter on non-ivfincrabitq scan");

	so = (IvfincrabitqScanOpaque) scan->opaque;
	so->includeFilter = filter;
}

void
IvfincrabitqScanGetStats(IndexScanDesc scan, int64 *sketchCandidates, int64 *exactDistances, const char **sketchFallback)
{
	IvfincrabitqScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfincrabitqbeginscan)
	{
		*sketchCandidates = 0;
		*exactDistances = 0;
		*sketchFallback = NULL;
		return;
	}

	so = (IvfincrabitqScanOpaque) scan->opaque;
	*sketchCandidates = so->sketchCandidates;
	*exactDistances = so->exactDistances;
	*sketchFallback = so->sketchFallbackReason;
}

void
ivfincrabitqendscan(IndexScanDesc scan)
{
	IvfincrabitqScanOpaque so = (IvfincrabitqScanOpaque) scan->opaque;

#ifdef IVFINCRABITQ_BENCH
	if (!so->first)
		EmitBenchStats(so);
#endif

	if (so->sortstate != NULL)
		tuplesort_end(so->sortstate);

	MemoryContextDelete(so->tmpCtx);

	pfree(so);
	scan->opaque = NULL;
}
