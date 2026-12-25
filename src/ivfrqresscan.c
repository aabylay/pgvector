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
#include "ivfrqres.h"
#include "ivfrqresinclude.h"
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

#define IVFRQRES_SORT_MEMORY (64 * 1024)

#define GetScanList(ptr) pairingheap_container(IvfrqresScanList, ph_node, ptr)
#define GetScanListConst(ptr) pairingheap_const_container(IvfrqresScanList, ph_node, ptr)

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
	if (float8_lt(((const IvfrqresScanList *) a)->distance, ((const IvfrqresScanList *) b)->distance))
		return -1;

	if (float8_gt(((const IvfrqresScanList *) a)->distance, ((const IvfrqresScanList *) b)->distance))
		return 1;

	return 0;
}

static int
CompareListsMaxHeap(const pairingheap_node *a, const pairingheap_node *b, void *arg)
{
	return CompareLists(GetScanListConst(a), GetScanListConst(b));
}

static void
BinaryHeapInit(IvfrqresBinaryHeap *heap, int capacity)
{
	heap->nodes = palloc_array_checked(IvfrqresBinaryNode, capacity);
	heap->length = 0;
	heap->capacity = capacity;
}

static void
BinaryHeapAddUnordered(IvfrqresBinaryHeap *heap, IvfrqresBinaryNode node)
{
	if (heap->length >= heap->capacity)
		elog(ERROR, "heap full");

	heap->nodes[heap->length++] = node;
}

static void
BinaryHeapGrow(IvfrqresBinaryHeap *heap, int newCapacity)
{
	if (newCapacity > heap->capacity)
	{
		heap->nodes = repalloc_array_checked(heap->nodes, IvfrqresBinaryNode, newCapacity);
		heap->capacity = newCapacity;
	}
}

static void
BinaryHeapSiftDown(IvfrqresBinaryHeap *heap, int offset)
{
	IvfrqresBinaryNode node = heap->nodes[offset];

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
BinaryHeapBuild(IvfrqresBinaryHeap *heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		BinaryHeapSiftDown(heap, i);
}

static void
BinaryHeapPush(IvfrqresBinaryHeap *heap, IvfrqresBinaryNode node)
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

static IvfrqresBinaryNode
BinaryHeapRemoveFirst(IvfrqresBinaryHeap *heap)
{
	IvfrqresBinaryNode node;

	if (heap->length < 1)
		elog(ERROR, "heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		BinaryHeapSiftDown(heap, 0);
	return node;
}

static void
BinaryHeapReset(IvfrqresBinaryHeap *heap)
{
	heap->length = 0;
}

static void
CandHeapSiftDown(IvfrqresCandHeap *heap, int offset)
{
	IvfrqresCandNode node = heap->nodes[offset];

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
CandHeapBuild(IvfrqresCandHeap *heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		CandHeapSiftDown(heap, i);
}

static inline IvfrqresCandNode
CandHeapRemoveFirst(IvfrqresCandHeap *heap)
{
	IvfrqresCandNode node;

	if (heap->length < 1)
		elog(ERROR, "candidate heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	if (heap->length > 0)
		CandHeapSiftDown(heap, 0);
	return node;
}

static void
CandHeapPush(IvfrqresScanOpaque so, IvfrqresCandNode node)
{
	IvfrqresCandHeap *heap = &so->candHeap;
	int			offset;

	if (heap->length >= heap->capacity)
	{
		MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);
		int			newCap = heap->capacity > 0 ? heap->capacity * 2 : 4096;

		if (heap->nodes == NULL)
			heap->nodes = palloc_array_checked(IvfrqresCandNode, newCap);
		else
			heap->nodes = repalloc_array_checked(heap->nodes, IvfrqresCandNode, newCap);
		heap->capacity = newCap;
		MemoryContextSwitchTo(oldCtx);
	}

	offset = heap->length++;
	while (offset > 0)
	{
		int			parent = (offset - 1) >> 1;

		if (heap->nodes[parent].lb <= node.lb)
			break;

		heap->nodes[offset] = heap->nodes[parent];
		offset = parent;
	}
	heap->nodes[offset] = node;
}

#ifdef IVFRQRES_BENCH
static void
EmitBenchStats(IvfrqresScanOpaque so)
{
	elog(INFO, "ivfrqres_bench: rotate=%.3f ms lists=%.3f ms chains=%.3f ms sketch=%.3f ms heap=%.3f ms rerank=%.3f ms candidates=" INT64_FORMAT " exact=" INT64_FORMAT " sketch_on=%d",
		 INSTR_TIME_GET_MILLISEC(so->benchRotate),
		 INSTR_TIME_GET_MILLISEC(so->benchLists),
		 INSTR_TIME_GET_MILLISEC(so->benchChains),
		 INSTR_TIME_GET_MILLISEC(so->benchSketch),
		 INSTR_TIME_GET_MILLISEC(so->benchHeap),
		 INSTR_TIME_GET_MILLISEC(so->benchRerank),
		 so->sketchCandidates,
		 so->exactDistances,
		 (so->sketchKind == IVFRQRES_SKETCH_RABITQ && ivfrqres_sketch) ? 1 : 0);
}

static void
ResetBenchStats(IvfrqresScanOpaque so)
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
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	BlockNumber nextblkno = IVFRQRES_HEAD_BLKNO;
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
			IvfrqresListData *list = (IvfrqresListData *) PageGetItem(cpage, PageGetItemId(cpage, offno));
			IvfrqresScanList *scanlist = NULL;
			double		distance;

			if (isNull)
				distance = 0.0;
			else
			{
				Vector	   *center = IvfrqresListGetCenter(list, so->includeCount);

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

		nextblkno = IvfrqresPageGetOpaque(cpage)->nextblkno;
		UnlockReleaseBuffer(cbuf);
	}

	Assert(so->listsCount == so->maxProbes);

	qsort(so->lists, so->listsCount, sizeof(IvfrqresScanList), CompareLists);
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
InitScanSortState(IvfrqresScanOpaque so)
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

	so->sortstate = tuplesort_begin_heap(so->tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, IVFRQRES_SORT_MEMORY / 1024, NULL, TUPLESORT_NONE);

	so->vslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsVirtual);
	so->mslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsMinimalTuple);

	MemoryContextSwitchTo(oldCtx);
}

static inline void
AddSortItem(IvfrqresScanOpaque so, double distance, ItemPointer heaptid)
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
AddScanItem(IvfrqresScanOpaque so, double distance, ItemPointer heaptid)
{
	IvfrqresBinaryHeap *heap = &so->itemsHeap;

	if (so->useHeap)
	{
		if (heap->length < heap->capacity)
		{
			IvfrqresBinaryNode node = {*heaptid, distance};

			BinaryHeapAddUnordered(heap, node);
		}
		else if (heap->capacity < so->maxHeapItems)
		{
			IvfrqresBinaryNode node = {*heaptid, distance};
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

			ereport(DEBUG1, (errmsg("ivfrqres scan no longer fits into work_mem after %d tuples", heap->length)));
		}
	}
	else
		AddSortItem(so, distance, heaptid);
}

static inline double
ComputeExactDistance(IvfrqresScanOpaque so, Datum vecDatum, Datum queryDatum)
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
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		IndexTuple	itup;
		Datum		datum;
		bool		isnull;
		double		distance;

		if (checkSet && !PassHas(set, IvfrqresEntryGetId(item)))
			continue;

		itup = IvfrqresEntryGetTuple(item);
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
		searchPage = IvfrqresPageGetOpaque(page)->nextblkno;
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
			IvfrqresVectorDirEntry *ent = (IvfrqresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			pages++;
			if (ent->live_items > 0 &&
				PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				hits++;
		}

		dirBlk = IvfrqresPageGetOpaque(page)->nextblkno;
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
			IvfrqresVectorDirEntry *ent = (IvfrqresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));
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

		dirBlk = IvfrqresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

static void
CopyListHeader(Relation index, IvfrqresScanList *ref, int includeCount, int dimensions,
			   IvfrqresListData *header, IvfrqresIncludeChain *chains, float *centerOut)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	IvfrqresListData *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (IvfrqresListData *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(IvfrqresListData));

	if (includeCount > 0 && chains != NULL)
		memcpy(chains, IvfrqresListGetChains(list), includeCount * sizeof(IvfrqresIncludeChain));

	if (centerOut != NULL)
	{
		Vector	   *center = IvfrqresListGetCenter(list, includeCount);

		memcpy(centerOut, center->x, mul_size((Size) dimensions, sizeof(float)));
	}

	UnlockReleaseBuffer(buf);
}

typedef struct IncludeEval
{
	IndexScanDesc scan;
	IvfrqresIncludeFilter *filter;
	IvfrqresIncludeChain *chains;
	uint32		hwm;
	PassSet    *proto;
}			IncludeEval;

static bool
EvalIncludeLeaf(IncludeEval *ev, IvfrqresIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	IvfrqresIncludeColumn *col = &ev->filter->columns[node->chainIndex];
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
			uint32		entry_id = IvfrqresEntryGetId(item);
			Datum		datum;
			bool		isnull;

			if (entry_id >= ev->hwm)
				continue;
			if (cand != NULL && !PassHas(cand, entry_id))
				continue;
			if (PassHas(out, entry_id) || (done != NULL && PassHas(done, entry_id)))
				continue;

			datum = index_getattr(IvfrqresEntryGetTuple(item), 1, col->tupdesc, &isnull);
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

		searchPage = IvfrqresPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}

	return true;
}

static bool
EvalIncludeNode(IncludeEval *ev, IvfrqresIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	PassSet    *cur;
	int			last;
	bool		ok = true;

	check_stack_depth();

	if (PassIsEmpty(cand))
		return true;

	if (node->kind == IVFRQRES_INCLUDE_LEAF)
		return EvalIncludeLeaf(ev, node, cand, done, out);

	if (node->kind == IVFRQRES_INCLUDE_OR)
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
BuildListPassingSet(IndexScanDesc scan, IvfrqresListData *header,
					IvfrqresIncludeChain *chains)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	IvfrqresIncludeFilter *filter = so->includeFilter;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;
	bool		evalOk = false;
#ifdef IVFRQRES_BENCH
	instr_time	tStart,
				tEnd;

	INSTR_TIME_SET_CURRENT(tStart);
#endif

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = chains;
	ev.hwm = header->entry_hwm;

	set = PassCreate(header->entry_hwm, header->live_count, IvfrqresIncludeMemBudget(), &fallback);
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

#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchChains, tEnd, tStart);
#endif

	return set;
}

/* ---------- n-probes attribute-first -> residual -> RaBitQ -> exact search (L2 & Cosine) ---------- */

static bool RerankTopCandidate(IndexScanDesc scan, IvfrqresScanOpaque so);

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
	IvfrqresResidualItem *items;
	float	   *center;			/* rotated center, allocated if useSketch */
	bool		qpReady;
	uint64	   *planes;			/* 4 * sketchWords, lazily allocated in batchCtx */
	IvfrqresListQuery qp;
}			ResidualList;

typedef struct ResidualBatchState
{
	int			nlists;
	bool		useSketch;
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
	const IvfrqresResidualItem *ia = (const IvfrqresResidualItem *) a;
	const IvfrqresResidualItem *ib = (const IvfrqresResidualItem *) b;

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

static bool
ResidualExactDistanceDirect(IndexScanDesc scan, const IvfrqresResidualItem *it,
							Datum query, double *distOut, ItemPointerData *tidOut)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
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

		if (IvfrqresEntryGetId(item) == it->entry_id)
			foundItup = IvfrqresEntryGetTuple(item);
	}

	if (foundItup == NULL)
	{
		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Item		item = PageGetItem(page, PageGetItemId(page, offno));

			if (IvfrqresEntryGetId(item) == it->entry_id)
			{
				foundItup = IvfrqresEntryGetTuple(item);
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
			*distOut = ComputeExactDistance(so, datum, query);
			*tidOut = foundItup->t_tid;
			so->exactDistances++;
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
 *   3. Initialize per-list two-pointer cursor around d_i and seed batch resHeap.
 *      RaBitQ list query preparation is deferred lazily to first pop per list.
 */
static void
LoadNextResidualBatch(IndexScanDesc scan)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	ResidualBatchState *st;
	int			remaining = so->listsCount - so->listsVisited;
	int			maxBatch = Min(so->probes, remaining);
	int			batchProbes = 0;
	int			activeLists = 0;
	bool		useInclude = (so->includeFilter != NULL && so->includeFilter->root != NULL);
	bool		useSketch = (so->sketchKind == IVFRQRES_SKETCH_RABITQ && ivfrqres_sketch && !so->isNullQuery);
	IvfrqresIncludeChain *chains = NULL;
	MemoryContext oldCtx;

	MemoryContextReset(so->batchCtx);
	so->candHeap.length = 0;
	BinaryHeapReset(&so->resultHeap);
	so->residualState = NULL;

	if (maxBatch <= 0)
		return;

	if (useInclude && !ivfrqres_include_filter)
	{
		if (so->includeFilter->fallbackReason == NULL)
			so->includeFilter->fallbackReason = "disabled";
		useInclude = false;
	}

	oldCtx = MemoryContextSwitchTo(so->batchCtx);

	st = palloc0_object(ResidualBatchState);
	st->useSketch = useSketch;
	st->lists = palloc0_array_checked(ResidualList, maxBatch);
	st->gh = palloc_array_checked(ResidualHeapNode, maxBatch);
	st->ghlen = 0;

	if (so->includeCount > 0)
		chains = palloc0_array_checked(IvfrqresIncludeChain, so->includeCount);

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		IvfrqresScanList *scanlist = &so->lists[so->listsVisited++];
		IvfrqresListData header;
		PassSet    *set = NULL;
		BlockNumber searchPage;
		IvfrqresResidualItem *items;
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

		CopyListHeader(scan->indexRelation, scanlist, so->includeCount, so->dimensions,
					   &header, chains, so->centerScratch);

		if (header.live_count == 0 || !BlockNumberIsValid(header.residualStartPage))
			continue;

		/* Step 1: Attribute filter FIRST */
		if (useInclude)
		{
			set = BuildListPassingSet(scan, &header, chains);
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
		d = sqrt((double) VectorL2SquaredDistance(so->dimensions, so->qRot, so->centerScratch));

		if (set != NULL)
			capacity = Max((int) set->members, 1);
		else
			capacity = Max((int) header.live_count, 1);
		items = palloc_array_checked(IvfrqresResidualItem, capacity);

		searchPage = header.residualStartPage;
		while (BlockNumberIsValid(searchPage))
		{
			Buffer		buf = ReadBuffer(scan->indexRelation, searchPage);
			Page		page;
			IvfrqresPageOpaque opaque;
			OffsetNumber maxoffno;

			CHECK_FOR_INTERRUPTS();

			LockBuffer(buf, BUFFER_LOCK_SHARE);
			page = BufferGetPage(buf);
			opaque = IvfrqresPageGetOpaque(page);

			if (opaque->live_items > 0 &&
				(set == NULL || PassRange(set, opaque->min_entry_id, opaque->max_entry_id, opaque->live_items)))
			{
				maxoffno = PageGetMaxOffsetNumber(page);
				for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
				{
					const IvfrqresResidualItem *src =
						(const IvfrqresResidualItem *) PageGetItem(page, PageGetItemId(page, offno));

					if (set != NULL && !PassHas(set, src->entry_id))
						continue;

					if (n >= capacity)
					{
						capacity = Max(capacity * 2, 16);
						items = repalloc_array_checked(items, IvfrqresResidualItem, capacity);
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
			qsort(items, n, sizeof(IvfrqresResidualItem), CompareResidualScanItems);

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
		rl->qpReady = false;
		rl->planes = NULL;
		if (useSketch)
		{
			rl->center = palloc_array_checked(float, so->dimensions);
			memcpy(rl->center, so->centerScratch, mul_size((Size) so->dimensions, sizeof(float)));
		}
		else
			rl->center = NULL;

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

/*
 * Step 3: Pop top residual candidate(s) and evaluate RaBitQ sketch LB into candHeap.
 * Keeps the current sketch page pinned while the same list remains the global minimum
 * on the same sketch block, avoiding redundant buffer pin/unpin churn.
 */
static void
ExpandResidualToSketch(IndexScanDesc scan, ResidualBatchState *st)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	ResidualHeapNode c = ResidualHeapPopLB(st);
	ResidualList *rl = &st->lists[c.listno];
	const IvfrqresResidualItem *it = &rl->items[c.itemno];
	BlockNumber curSketchBlk = it->sketchBlkno;
	Buffer		buf;
	Page		page;
	OffsetNumber maxoffno;
#ifdef IVFRQRES_BENCH
	instr_time	tStart,
				tEnd;

	INSTR_TIME_SET_CURRENT(tStart);
#endif

	if (!rl->qpReady)
	{
		MemoryContext oldCtx = MemoryContextSwitchTo(so->batchCtx);

		rl->planes = palloc_array_checked(uint64, mul_size(4, Max(so->sketchWords, 1)));
		MemoryContextSwitchTo(oldCtx);

		IvfrqresPrepareListQuery(so->dimensions, so->sketchWords, so->isL2,
								 ivfrqres_epsilon, so->qRot, rl->center,
								 so->qCenterScratch, rl->planes, &rl->qp);
		rl->qpReady = true;
	}

	buf = ReadBuffer(scan->indexRelation, curSketchBlk);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	maxoffno = PageGetMaxOffsetNumber(page);

	for (;;)
	{
		const IvfrqresSketchItem *sitem = NULL;
		int			nextIdx;
		double		nextLb;

		if (it->sketchOffno != InvalidOffsetNumber && it->sketchOffno <= maxoffno)
		{
			const IvfrqresSketchItem *cand =
				(const IvfrqresSketchItem *) PageGetItem(page, PageGetItemId(page, it->sketchOffno));

			if (cand->entry_id == it->entry_id)
				sitem = cand;
		}

		if (sitem == NULL)
		{
			for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
			{
				const IvfrqresSketchItem *cand =
					(const IvfrqresSketchItem *) PageGetItem(page, PageGetItemId(page, offno));

				if (cand->entry_id == it->entry_id)
				{
					sitem = cand;
					break;
				}
			}
		}

		if (sitem != NULL)
		{
			float4		rq_lb = IvfrqresEvalOneSketch(sitem, &rl->qp);
			double		comb_lb = (c.lb > (double) rq_lb) ? c.lb : (double) rq_lb;
			IvfrqresCandNode cnode;

			cnode.lb = (float4) comb_lb;
			cnode.vecBlkno = it->blkno;
			cnode.entry_id = it->entry_id;
			cnode.vecOffno = it->offno;
			cnode.tid = it->tid;

			so->sketchCandidates++;
			CandHeapPush(so, cnode);
		}

		if (!ResidualListNext(rl, so->isL2, &nextIdx, &nextLb))
			break;

		/* Stay pinned on this sketch page only if this list remains the strict global min */
		if (rl->items[nextIdx].sketchBlkno == curSketchBlk &&
			(st->ghlen == 0 || nextLb <= st->gh[0].lb) &&
			(so->candHeap.length == 0 || nextLb <= (double) so->candHeap.nodes[0].lb) &&
			(so->resultHeap.length == 0 || float8_lt(nextLb, so->resultHeap.nodes[0].distance)))
		{
			c.lb = nextLb;
			c.itemno = nextIdx;
			it = &rl->items[nextIdx];
			continue;
		}

		{
			ResidualHeapNode nxt = {nextLb, c.listno, nextIdx};

			ResidualHeapPushLB(st, nxt);
		}
		break;
	}

	UnlockReleaseBuffer(buf);

#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchSketch, tEnd, tStart);
#endif
}

static bool
ResidualGetTuple(IndexScanDesc scan, ItemPointerData *heaptid)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;

	for (;;)
	{
		ResidualBatchState *st = (ResidualBatchState *) so->residualState;
		double		resMin;
		double		candMin;
		double		bestLB;

		CHECK_FOR_INTERRUPTS();

		if (st == NULL)
		{
			if (so->listsVisited >= so->listsCount)
				return false;
			LoadNextResidualBatch(scan);
			continue;
		}

		resMin = (st->ghlen > 0) ? st->gh[0].lb : DBL_MAX;
		candMin = (st->useSketch && so->candHeap.length > 0) ?
			(double) so->candHeap.nodes[0].lb : DBL_MAX;
		bestLB = (resMin < candMin) ? resMin : candMin;

		if (so->resultHeap.length > 0 &&
			float8_le(so->resultHeap.nodes[0].distance, bestLB))
		{
			*heaptid = BinaryHeapRemoveFirst(&so->resultHeap).heaptid;
			return true;
		}

		if (st->useSketch)
		{
			if (st->ghlen > 0 && resMin <= candMin)
			{
				ExpandResidualToSketch(scan, st);
				continue;
			}

			if (so->candHeap.length > 0)
			{
#ifdef IVFRQRES_BENCH
				instr_time	tRStart,
							tREnd;

				INSTR_TIME_SET_CURRENT(tRStart);
#endif
				RerankTopCandidate(scan, so);
#ifdef IVFRQRES_BENCH
				INSTR_TIME_SET_CURRENT(tREnd);
				INSTR_TIME_ACCUM_DIFF(so->benchRerank, tREnd, tRStart);
#endif
				continue;
			}
		}
		else if (st->ghlen > 0)
		{
			ResidualHeapNode c = ResidualHeapPopLB(st);
			ResidualList *rl = &st->lists[c.listno];
			const IvfrqresResidualItem *it = &rl->items[c.itemno];
			double		dist;
			ItemPointerData tid;
			int			nextIdx;
			double		nextLb;

			if (ResidualExactDistanceDirect(scan, it, so->value, &dist, &tid))
			{
				MemoryContext oldCtx = MemoryContextSwitchTo(so->tmpCtx);
				IvfrqresBinaryNode node = {tid, dist};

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

static void
ScanIncludedListExact(IndexScanDesc scan, IvfrqresScanList *ref, Datum value)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	IvfrqresListData header;
	IvfrqresIncludeChain *chains;
	PassSet    *set;

	chains = (so->includeCount > 0) ? palloc0_array_checked(IvfrqresIncludeChain, so->includeCount) : NULL;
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
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	int			batchProbes = 0;
#ifdef IVFRQRES_BENCH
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
		IvfrqresScanList *scanlist = &so->lists[so->listsVisited++];

		if (useInclude)
			ScanIncludedListExact(scan, scanlist, value);
		else
			ScanVectorChain(scan, scanlist->startPage, value, NULL, false);
	}

#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tHeapStart);
#endif
	if (so->useHeap)
		BinaryHeapBuild(&so->itemsHeap);
	else
		tuplesort_performsort(so->sortstate);
#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tHeapEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchHeap, tHeapEnd, tHeapStart);
#endif
}

static bool
ScanBatchSketch(IndexScanDesc scan, bool useInclude)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	int			batchProbes = 0;
	Size		workBudget = mul_size((Size) work_mem, 1024);
	int			maxCands = (int) Min(workBudget / sizeof(IvfrqresCandNode), (Size) INT_MAX);
	IvfrqresIncludeChain *chains = NULL;
	bool		ok = true;
#ifdef IVFRQRES_BENCH
	instr_time	tHeapStart,
				tHeapEnd;
#endif

	if (maxCands < 1)
		return false;

	so->candHeap.length = 0;
	BinaryHeapReset(&so->resultHeap);

	if (useInclude && so->includeCount > 0)
		chains = palloc0_array_checked(IvfrqresIncludeChain, so->includeCount);

	while (so->listsVisited < so->listsCount && batchProbes++ < so->probes)
	{
		IvfrqresScanList *scanlist = &so->lists[so->listsVisited++];
		IvfrqresListData header;
		PassSet    *set = NULL;
		BlockNumber searchPage;
		IvfrqresListQuery qp;
#ifdef IVFRQRES_BENCH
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

#ifdef IVFRQRES_BENCH
		INSTR_TIME_SET_CURRENT(tSkStart);
#endif

		IvfrqresPrepareListQuery(so->dimensions, so->sketchWords, so->isL2,
									 ivfrqres_epsilon, so->qRot, so->centerScratch,
									 so->qCenterScratch, so->planesScratch, &qp);

		while (BlockNumberIsValid(searchPage))
		{
			Buffer		buf;
			Page		page;
			IvfrqresPageOpaque opaque;

			CHECK_FOR_INTERRUPTS();

			buf = ReadBuffer(scan->indexRelation, searchPage);
			LockBuffer(buf, BUFFER_LOCK_SHARE);
			page = BufferGetPage(buf);
			opaque = IvfrqresPageGetOpaque(page);

			if (opaque->live_items > 0 &&
				(set == NULL || PassRange(set, opaque->min_entry_id, opaque->max_entry_id, opaque->live_items)))
			{
				if (set == NULL || set->kind == PASS_ALL)
				{
					ok = IvfrqresScanSketchPage(page, header.entry_hwm,
													NULL, 0, &qp,
													&so->candHeap, maxCands,
													&so->sketchCandidates);
				}
				else if (set->kind == PASS_BITMAP)
				{
					ok = IvfrqresScanSketchPage(page, header.entry_hwm,
													set->bits, set->hwm, &qp,
													&so->candHeap, maxCands,
													&so->sketchCandidates);
				}
				else
				{
					const IvfrqresSketchItem *batchItems[MaxOffsetNumber];
					OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
					int			nbatch = 0;

					for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
					{
						const IvfrqresSketchItem *item =
							(const IvfrqresSketchItem *) PageGetItem(page, PageGetItemId(page, offno));

						if (item->entry_id >= header.entry_hwm)
							continue;
						if (!PassHas(set, item->entry_id))
							continue;
						batchItems[nbatch++] = item;
					}

					if (nbatch > 0)
						ok = IvfrqresEvalSketchBatch(batchItems, nbatch, &qp,
														 &so->candHeap, maxCands,
														 &so->sketchCandidates);
				}
			}

			searchPage = opaque->nextblkno;
			UnlockReleaseBuffer(buf);

			if (!ok)
				break;
		}

#ifdef IVFRQRES_BENCH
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

#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tHeapStart);
#endif
	CandHeapBuild(&so->candHeap);
#ifdef IVFRQRES_BENCH
	INSTR_TIME_SET_CURRENT(tHeapEnd);
	INSTR_TIME_ACCUM_DIFF(so->benchHeap, tHeapEnd, tHeapStart);
#endif

	so->batchIsSketch = true;
	return true;
}

static void
GetScanItems(IndexScanDesc scan, Datum value)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
	bool		useInclude = so->includeFilter != NULL && so->includeFilter->root != NULL;
	bool		useSketch = (so->sketchKind == IVFRQRES_SKETCH_RABITQ && ivfrqres_sketch && !so->isNullQuery);
	int			batchStart = so->listsVisited;

	if (useInclude && !ivfrqres_include_filter)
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
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;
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

			value = IvfrqresNormValue(so->typeInfo, so->collation, value);
			MemoryContextSwitchTo(oldCtx);
		}

		IvfrqresCheckDim(so->dimensions, so->typeInfo, so->collation, value);
	}

	return value;
}

static int
ComputeMaxHeapItems(Size memory)
{
	Size		maxItems;

	if (memory < IVFRQRES_SORT_MEMORY)
		return 1;

	maxItems = Min(memory - IVFRQRES_SORT_MEMORY, MaxAllocSize) / sizeof(IvfrqresBinaryNode);

	if (maxItems < 1)
		return 1;

	return Min(maxItems, INT_MAX);
}

static inline bool
NextExactScanItem(IvfrqresScanOpaque so, ItemPointerData *heaptid)
{
	if (so->useHeap)
	{
		IvfrqresBinaryHeap *heap = &so->itemsHeap;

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
ivfrqresbeginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	IvfrqresScanOpaque so;
	IvfrqresAmCache *cache;
	int			lists;
	int			dimensions;
	int			probes;
	int			maxProbes;
	MemoryContext oldCtx;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	cache = IvfrqresGetAmCache(index);
	lists = cache->meta.lists;
	dimensions = cache->meta.dimensions;

	probes = IvfrqresGetProbes(lists);

	if (probes < 1)
		elog(ERROR, "no probes");

	if (ivfrqres_iterative_scan != IVFRQRES_ITERATIVE_SCAN_OFF)
		maxProbes = Max(ivfrqres_max_probes, probes);
	else
		maxProbes = probes;

	if (probes > lists)
		probes = lists;

	if (maxProbes > lists)
		maxProbes = lists;

	so = palloc0_object(IvfrqresScanOpaqueData);
	so->typeInfo = IvfrqresGetTypeInfo(index);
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
	so->residualState = NULL;

	so->procinfo = index_getprocinfo(index, 1, IVFRQRES_DISTANCE_PROC);
	so->normprocinfo = IvfrqresOptionalProcInfo(index, IVFRQRES_NORM_PROC);
	so->collation = index->rd_indcollation[0];
	so->useResidual = (so->isL2 || so->normprocinfo != NULL);

	so->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
									   "Ivfrqres scan temporary context",
									   ALLOCSET_DEFAULT_SIZES);
	so->batchCtx = AllocSetContextCreate(so->tmpCtx,
										 "Ivfrqres batch context",
										 ALLOCSET_DEFAULT_SIZES);
	so->rerankCtx = AllocSetContextCreate(so->tmpCtx,
										  "Ivfrqres rerank context",
										  ALLOCSET_DEFAULT_SIZES);

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->qRot = palloc_array_checked(float, dimensions);
	so->qCenterScratch = palloc_array_checked(float, dimensions);
	so->centerScratch = palloc_array_checked(float, dimensions);
	so->planesScratch = palloc_array_checked(uint64, mul_size(4, Max(so->sketchWords, 1)));

	so->lists = palloc_array_checked(IvfrqresScanList, maxProbes);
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

#ifdef IVFRQRES_BENCH
	ResetBenchStats(so);
#endif

	scan->opaque = so;

	return scan;
}

void
ivfrqresrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;

#ifdef IVFRQRES_BENCH
	if (!so->first)
		EmitBenchStats(so);
	ResetBenchStats(so);
#endif

	so->first = true;
	so->residualState = NULL;
	MemoryContextReset(so->batchCtx);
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
RerankTopCandidate(IndexScanDesc scan, IvfrqresScanOpaque so)
{
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	IvfrqresCandNode cand = CandHeapRemoveFirst(&so->candHeap);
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

	if (cand.vecOffno != InvalidOffsetNumber && cand.vecOffno <= maxoffno)
	{
		Item		item = PageGetItem(page, PageGetItemId(page, cand.vecOffno));

		if (IvfrqresEntryGetId(item) == cand.entry_id)
			foundItup = IvfrqresEntryGetTuple(item);
	}

	if (foundItup == NULL)
	{
		for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
		{
			Item		item = PageGetItem(page, PageGetItemId(page, offno));

			if (IvfrqresEntryGetId(item) == cand.entry_id)
			{
				foundItup = IvfrqresEntryGetTuple(item);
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
		IvfrqresBinaryNode node = {heaptid, distance};

		BinaryHeapPush(&so->resultHeap, node);
		MemoryContextSwitchTo(oldCtx);
	}

	return scored;
}

bool
ivfrqresgettuple(IndexScanDesc scan, ScanDirection dir)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;

	Assert(ScanDirectionIsForward(dir));

	if (so->first)
	{
		Datum		value;
#ifdef IVFRQRES_BENCH
		instr_time	tStart,
					tEnd;
#endif

		pgstat_count_index_scan(scan->indexRelation);
#if PG_VERSION_NUM >= 180000
		if (scan->instrument)
			scan->instrument->nsearches++;
#endif

		if (scan->orderByData == NULL)
			elog(ERROR, "cannot scan ivfrqres index without order");

		if (!IsMVCCSnapshot(scan->xs_snapshot))
			elog(ERROR, "non-MVCC snapshots are not supported with ivfrqres");

		value = GetScanValue(scan);
		so->value = value;

		if (!so->isNullQuery)
		{
#ifdef IVFRQRES_BENCH
			INSTR_TIME_SET_CURRENT(tStart);
#endif
			IvfrqresRotateVector(so->dimensions, so->amcache->rotation,
									 ((Vector *) DatumGetPointer(value))->x, so->qRot);
#ifdef IVFRQRES_BENCH
			INSTR_TIME_SET_CURRENT(tEnd);
			INSTR_TIME_ACCUM_DIFF(so->benchRotate, tEnd, tStart);
#endif
		}

#ifdef IVFRQRES_BENCH
		INSTR_TIME_SET_CURRENT(tStart);
#endif
		GetScanLists(scan);
#ifdef IVFRQRES_BENCH
		INSTR_TIME_SET_CURRENT(tEnd);
		INSTR_TIME_ACCUM_DIFF(so->benchLists, tEnd, tStart);
#endif

		if (so->useResidual && !so->isNullQuery)
			LoadNextResidualBatch(scan);
		else
			GetScanItems(scan, value);
		so->first = false;
	}

	if (so->useResidual && !so->isNullQuery)
	{
		if (!ResidualGetTuple(scan, &scan->xs_heaptid))
			return false;
		scan->xs_recheck = false;
		scan->xs_recheckorderby = false;
		return true;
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
#ifdef IVFRQRES_BENCH
				instr_time	tRStart,
							tREnd;

				INSTR_TIME_SET_CURRENT(tRStart);
#endif
				RerankTopCandidate(scan, so);
#ifdef IVFRQRES_BENCH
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
IvfrqresScanSetIncludeFilter(IndexScanDesc scan, IvfrqresIncludeFilter *filter)
{
	IvfrqresScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfrqresbeginscan)
		elog(ERROR, "cannot set include filter on non-ivfrqres scan");

	so = (IvfrqresScanOpaque) scan->opaque;
	so->includeFilter = filter;
}

void
IvfrqresScanGetStats(IndexScanDesc scan, int64 *sketchCandidates, int64 *exactDistances, const char **sketchFallback)
{
	IvfrqresScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfrqresbeginscan)
	{
		*sketchCandidates = 0;
		*exactDistances = 0;
		*sketchFallback = NULL;
		return;
	}

	so = (IvfrqresScanOpaque) scan->opaque;
	*sketchCandidates = so->sketchCandidates;
	*exactDistances = so->exactDistances;
	*sketchFallback = so->sketchFallbackReason;
}

void
ivfrqresendscan(IndexScanDesc scan)
{
	IvfrqresScanOpaque so = (IvfrqresScanOpaque) scan->opaque;

#ifdef IVFRQRES_BENCH
	if (!so->first)
		EmitBenchStats(so);
#endif

	if (so->sortstate != NULL)
		tuplesort_end(so->sortstate);

	MemoryContextDelete(so->tmpCtx);

	pfree(so);
	scan->opaque = NULL;
}
