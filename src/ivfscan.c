/*
 * Binary heap based on Postgres implementation
 */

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
#include "ivfflat.h"
#include "ivfinclude.h"
#include "miscadmin.h"
#include "optimizer/optimizer.h"
#include "pgstat.h"
#include "storage/bufmgr.h"
#include "utils/float.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/tuplesort.h"

#ifdef IVFFLAT_USE_READ_STREAM
#include "storage/read_stream.h"
#endif

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#define IVFFLAT_SORT_MEMORY (64 * 1024)

#define GetScanList(ptr) pairingheap_container(IvfflatScanList, ph_node, ptr)
#define GetScanListConst(ptr) pairingheap_const_container(IvfflatScanList, ph_node, ptr)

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
	if (float8_lt(((const IvfflatScanList *) a)->distance, ((const IvfflatScanList *) b)->distance))
		return -1;

	if (float8_gt(((const IvfflatScanList *) a)->distance, ((const IvfflatScanList *) b)->distance))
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
BinaryHeapInit(IvfflatBinaryHeap * heap, int capacity)
{
	heap->nodes = palloc_array_checked(IvfflatBinaryNode, capacity);
	heap->length = 0;
	heap->capacity = capacity;
}

/*
 * Add unordered - O(1)
 */
static void
BinaryHeapAddUnordered(IvfflatBinaryHeap * heap, IvfflatBinaryNode node)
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
BinaryHeapGrow(IvfflatBinaryHeap * heap, int newCapacity)
{
	if (newCapacity > heap->capacity)
	{
		heap->nodes = repalloc_array_checked(heap->nodes, IvfflatBinaryNode, newCapacity);
		heap->capacity = newCapacity;
	}
}

/*
 * Sift down - O(log n)
 */
static void
BinaryHeapSiftDown(IvfflatBinaryHeap * heap, int offset)
{
	IvfflatBinaryNode node = heap->nodes[offset];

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
BinaryHeapBuild(IvfflatBinaryHeap * heap)
{
	for (int i = heap->length / 2 - 1; i >= 0; i--)
		BinaryHeapSiftDown(heap, i);
}

/*
 * Remove first from binary heap - O(log n)
 */
static IvfflatBinaryNode
BinaryHeapRemoveFirst(IvfflatBinaryHeap * heap)
{
	IvfflatBinaryNode node;

	/* Safety check */
	if (heap->length < 1)
		elog(ERROR, "heap empty");

	node = heap->nodes[0];
	heap->nodes[0] = heap->nodes[--heap->length];
	BinaryHeapSiftDown(heap, 0);
	return node;
}

/*
 * Reset binary heap
 */
static void
BinaryHeapReset(IvfflatBinaryHeap * heap)
{
	heap->length = 0;
}

/*
 * Get lists and sort by distance
 */
static void
GetScanLists(IndexScanDesc scan, Datum value)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;
	BlockNumber nextblkno = IVFFLAT_HEAD_BLKNO;
	double		maxDistance = DBL_MAX;
	IvfflatScanList *prevscanlist = NULL;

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
			IvfflatList list = (IvfflatList) PageGetItem(cpage, PageGetItemId(cpage, offno));
			IvfflatScanList *scanlist = NULL;
			Pointer		center;
			double		distance;

			if (so->version == IVFFLAT_VERSION_INCLUDE)
				center = (Pointer) IvfflatListGetCenter((IvfflatListDataV2 *) list, so->includeCount);
			else
				center = (Pointer) &list->center;

			/* Use procinfo from the index instead of scan key for performance */
			distance = DatumGetFloat8(so->distfunc(so->procinfo, so->collation, PointerGetDatum(center), value));

			/*
			 * Version-2 lists interleave vector, column, and directory pages
			 * and leave empty lists with InvalidBlockNumber, so only version-1
			 * lists have contiguous startPage ranges.
			 */
			if (prevscanlist != NULL && so->version != IVFFLAT_VERSION_INCLUDE)
				prevscanlist->lastContiguousPage = list->startPage - 1;

			if (so->listsCount < so->maxProbes)
			{
				scanlist = &so->lists[so->listsCount++];
				scanlist->startPage = list->startPage;
				scanlist->lastContiguousPage = (so->version == IVFFLAT_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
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
				scanlist->lastContiguousPage = (so->version == IVFFLAT_VERSION_INCLUDE) ? InvalidBlockNumber : list->startPage;
				scanlist->listBlkno = listBlk;
				scanlist->listOffno = offno;
				scanlist->distance = distance;
				pairingheap_add(so->listsHeap, &scanlist->ph_node);

				/* Update max distance */
				maxDistance = GetScanList(pairingheap_first(so->listsHeap))->distance;
			}

			prevscanlist = scanlist;
		}

		nextblkno = IvfflatPageGetOpaque(cpage)->nextblkno;

		UnlockReleaseBuffer(cbuf);
	}

	Assert(so->listsCount == so->maxProbes);

	qsort(so->lists, so->listsCount, sizeof(IvfflatScanList), CompareLists);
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
InitScanSortState(IvfflatScanOpaque so)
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
	so->sortstate = tuplesort_begin_heap(so->tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, IVFFLAT_SORT_MEMORY / 1024, NULL, TUPLESORT_NONE);

	/* Need separate slots for puttuple and gettuple */
	so->vslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsVirtual);
	so->mslot = MakeSingleTupleTableSlot(so->tupdesc, &TTSOpsMinimalTuple);

	MemoryContextSwitchTo(oldCtx);
}

/*
 * Add sort item
 */
static inline void
AddSortItem(IvfflatScanOpaque so, double distance, ItemPointer heaptid)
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
AddScanItem(IvfflatScanOpaque so, double distance, ItemPointer heaptid)
{
	IvfflatBinaryHeap *heap = &so->itemsHeap;

	if (so->useHeap)
	{
		if (heap->length < heap->capacity)
		{
			IvfflatBinaryNode node = {*heaptid, distance};

			BinaryHeapAddUnordered(heap, node);
		}
		else if (heap->capacity < so->maxHeapItems)
		{
			IvfflatBinaryNode node = {*heaptid, distance};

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

			ereport(DEBUG1, (errmsg("ivfflat scan no longer fits into work_mem after %d tuples", heap->length)));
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
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;
	TupleDesc	tupdesc = RelationGetDescr(scan->indexRelation);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
	bool		version2 = so->version == IVFFLAT_VERSION_INCLUDE;

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		IndexTuple	itup;
		Datum		datum;
		bool		isnull;
		double		distance;

		if (version2)
		{
			if (checkSet && !PassHas(set, IvfflatEntryGetId(item)))
				continue;

			itup = IvfflatEntryGetTuple(item);
		}
		else
			itup = (IndexTuple) item;

		if (so->prefilter != NULL &&
			!IvfflatPrefilterContains(so->prefilter, &itup->t_tid))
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
		searchPage = IvfflatPageGetOpaque(page)->nextblkno;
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
			IvfflatVectorDirEntry *ent = (IvfflatVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

			pages++;
			if (ent->live_items > 0 &&
				PassRange(set, ent->min_entry_id, ent->max_entry_id, ent->live_items))
				hits++;
		}

		dirBlk = IvfflatPageGetOpaque(page)->nextblkno;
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
			IvfflatVectorDirEntry *ent = (IvfflatVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));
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

		dirBlk = IvfflatPageGetOpaque(page)->nextblkno;
		UnlockReleaseBuffer(buf);
	}
}

static void
CopyListHeaderV2(Relation index, IvfflatScanList *ref, int includeCount,
				 IvfflatListDataV2 *header, IvfflatIncludeChain *chains)
{
	Buffer		buf = ReadBuffer(index, ref->listBlkno);
	Page		page;
	IvfflatListDataV2 *list;

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	list = (IvfflatListDataV2 *) PageGetItem(page, PageGetItemId(page, ref->listOffno));
	memcpy(header, list, sizeof(IvfflatListDataV2));

	if (includeCount > 0)
		memcpy(chains, IvfflatListGetChains(list), includeCount * sizeof(IvfflatIncludeChain));

	UnlockReleaseBuffer(buf);
}

/* Chain walk state for one list */
typedef struct IncludeEval
{
	IndexScanDesc scan;
	IvfflatIncludeFilter *filter;
	IvfflatIncludeChain *chains;
	uint32		hwm;
	PassSet    *proto;			/* kind and capacity of scratch sets */
}			IncludeEval;

/*
 * Walk the leaf's chain and add to out each id in cand (every id when NULL)
 * whose value passes the leaf quals. Ids in out or done are skipped. False
 * when out is over budget.
 */
static bool
EvalIncludeLeaf(IncludeEval *ev, IvfflatIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	IvfflatIncludeColumn *col = &ev->filter->columns[node->chainIndex];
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
			uint32		entry_id = IvfflatEntryGetId(item);
			Datum		datum;
			bool		isnull;

			if (entry_id >= ev->hwm)
				continue;
			if (cand != NULL && !PassHas(cand, entry_id))
				continue;
			if (PassHas(out, entry_id) || (done != NULL && PassHas(done, entry_id)))
				continue;

			datum = index_getattr(IvfflatEntryGetTuple(item), 1, col->tupdesc, &isnull);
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

		searchPage = IvfflatPageGetOpaque(page)->nextblkno;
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
EvalIncludeNode(IncludeEval *ev, IvfflatIncludeNode *node, PassSet *cand,
				PassSet *done, PassSet *out)
{
	PassSet    *cur;
	int			last;
	bool		ok = true;

	check_stack_depth();

	if (PassIsEmpty(cand))
		return true;

	if (node->kind == IVF_INCLUDE_LEAF)
		return EvalIncludeLeaf(ev, node, cand, done, out);

	if (node->kind == IVF_INCLUDE_OR)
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
ScanIncludedList(IndexScanDesc scan, IvfflatScanList *ref, Datum value)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;
	IvfflatIncludeFilter *filter = so->includeFilter;
	IvfflatListDataV2 header;
	IncludeEval ev;
	PassSet    *set;
	const char *fallback = NULL;

	ev.scan = scan;
	ev.filter = filter;
	ev.chains = palloc0_array_checked(IvfflatIncludeChain, so->includeCount);
	CopyListHeaderV2(scan->indexRelation, ref, so->includeCount, &header, ev.chains);
	ev.hwm = header.entry_hwm;

	set = PassCreate(header.entry_hwm, header.live_count, IvfflatIncludeMemBudget(), &fallback);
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

/*
 * Get items
 */
static void
GetScanItems(IndexScanDesc scan, Datum value)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;
	int			batchProbes = 0;
	bool		useInclude = so->includeFilter != NULL && so->includeFilter->root != NULL;

	if (useInclude && !ivfflat_include_filter)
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
		IvfflatScanList *scanlist = &so->lists[so->listsVisited++];

		if (so->version == IVFFLAT_VERSION_INCLUDE)
		{
			if (useInclude)
				ScanIncludedList(scan, scanlist, value);
			else
				ScanVectorChain(scan, scanlist->startPage, value, NULL, false);
		}
		else
		{
			BlockNumber searchPage;

#ifdef IVFFLAT_USE_READ_STREAM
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
					searchPage = IvfflatPageGetOpaque(page)->nextblkno;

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

#if defined(IVFFLAT_MEMORY)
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
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;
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

			value = IvfflatNormValue(so->typeInfo, so->collation, value);

			MemoryContextSwitchTo(oldCtx);
		}

		/* Check dimensions match index */
		IvfflatCheckDim(so->dimensions, so->typeInfo, so->collation, value);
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

	if (memory < IVFFLAT_SORT_MEMORY)
		return 1;

	maxItems = Min(memory - IVFFLAT_SORT_MEMORY, MaxAllocSize) / sizeof(IvfflatBinaryNode);

	if (maxItems < 1)
		return 1;

	return Min(maxItems, INT_MAX);
}

#ifdef IVFFLAT_USE_READ_STREAM
/*
 * Get next block number for read stream
 */
static BlockNumber
IvfflatReadStreamNextBlock(ReadStream *stream, void *callback_private_data, void *per_buffer_data)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) callback_private_data;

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
IvfflatNextScanItem(IvfflatScanOpaque so, ItemPointerData *heaptid)
{
	if (so->useHeap)
	{
		IvfflatBinaryHeap *heap = &so->itemsHeap;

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
ivfflatbeginscan(Relation index, int nkeys, int norderbys)
{
	IndexScanDesc scan;
	IvfflatScanOpaque so;
	int			lists;
	int			dimensions;
	int			probes;
	int			maxProbes;
	MemoryContext oldCtx;
	IvfflatMetaInfo meta;

	scan = RelationGetIndexScan(index, nkeys, norderbys);

	/* Get lists and dimensions from metapage */
	IvfflatReadMeta(index, &meta);
	lists = meta.lists;
	dimensions = meta.dimensions;

	probes = IvfflatGetProbes(lists);

	/* Safety check */
	if (probes < 1)
		elog(ERROR, "no probes");

	if (ivfflat_iterative_scan != IVFFLAT_ITERATIVE_SCAN_OFF)
		maxProbes = Max(ivfflat_max_probes, probes);
	else
		maxProbes = probes;

	if (probes > lists)
		probes = lists;

	if (maxProbes > lists)
		maxProbes = lists;

	so = palloc_object(IvfflatScanOpaqueData);
	so->typeInfo = IvfflatGetTypeInfo(index);
	so->first = true;
	so->probes = probes;
	so->maxProbes = maxProbes;
	so->dimensions = dimensions;
	so->version = meta.version;
	so->includeCount = meta.includeCount;
	so->value = PointerGetDatum(NULL);

	/*
	 * Owned and managed exclusively by IvfPrefilterScan / IvfIncludeScan;
	 * nothing else in the AM (including ivfflatrescan) writes them.
	 */
	so->prefilter = NULL;
	so->includeFilter = NULL;

	/* Set support functions */
	so->procinfo = index_getprocinfo(index, 1, IVFFLAT_DISTANCE_PROC);
	so->normprocinfo = IvfflatOptionalProcInfo(index, IVFFLAT_NORM_PROC);
	so->collation = index->rd_indcollation[0];

	so->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
									   "Ivfflat scan temporary context",
									   ALLOCSET_DEFAULT_SIZES);

	oldCtx = MemoryContextSwitchTo(so->tmpCtx);

	so->lists = palloc_array_checked(IvfflatScanList, maxProbes);
	so->listsCount = 0;
	so->listsVisited = 0;
	so->listsHeap = pairingheap_allocate(CompareListsMaxHeap, NULL);

	so->useHeap = true;
	so->maxHeapItems = ComputeMaxHeapItems(mul_size(work_mem, 1024));
	BinaryHeapInit(&so->itemsHeap, Min(32 * 1024, so->maxHeapItems));
	so->sortstate = NULL;

#ifdef IVFFLAT_USE_READ_STREAM
	if (so->version != IVFFLAT_VERSION_INCLUDE)
		so->stream = read_stream_begin_relation(READ_STREAM_DEFAULT, NULL, index, MAIN_FORKNUM, IvfflatReadStreamNextBlock, so, 0);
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
ivfflatrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;

	so->first = true;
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
ivfflatgettuple(IndexScanDesc scan, ScanDirection dir)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;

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
			elog(ERROR, "cannot scan ivfflat index without order");

		/* Requires MVCC-compliant snapshot as not able to pin during sorting */
		/* https://www.postgresql.org/docs/current/index-locking.html */
		if (!IsMVCCSnapshot(scan->xs_snapshot))
			elog(ERROR, "non-MVCC snapshots are not supported with ivfflat");

		value = GetScanValue(scan);
		IvfflatBench("GetScanLists", GetScanLists(scan, value));
		IvfflatBench("GetScanItems", GetScanItems(scan, value));
		so->first = false;
		so->value = value;
	}

	while (!IvfflatNextScanItem(so, &scan->xs_heaptid))
	{
		if (so->listsVisited == so->listsCount)
			return false;

		IvfflatBench("GetScanItems", GetScanItems(scan, so->value));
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
IvfflatScanSetPrefilter(IndexScanDesc scan, IvfflatPrefilter * pf)
{
	IvfflatScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfflatbeginscan)
		elog(ERROR, "cannot set prefilter on non-ivfflat scan");

	so = (IvfflatScanOpaque) scan->opaque;
	so->prefilter = pf;
}

/*
 * Install the included-column filter for this scan. Only the include custom
 * scan writes this pointer. NULL clears it.
 */
void
IvfflatScanSetIncludeFilter(IndexScanDesc scan, IvfflatIncludeFilter *filter)
{
	IvfflatScanOpaque so;

	if (scan == NULL || scan->indexRelation == NULL ||
		scan->indexRelation->rd_indam == NULL ||
		scan->indexRelation->rd_indam->ambeginscan != ivfflatbeginscan)
		elog(ERROR, "cannot set include filter on non-ivfflat scan");

	so = (IvfflatScanOpaque) scan->opaque;
	so->includeFilter = filter;
}

/*
 * End a scan and release resources
 */
void
ivfflatendscan(IndexScanDesc scan)
{
	IvfflatScanOpaque so = (IvfflatScanOpaque) scan->opaque;

	/* Free any temporary files */
	if (so->sortstate != NULL)
		tuplesort_end(so->sortstate);

#ifdef IVFFLAT_USE_READ_STREAM
	if (so->stream != NULL)
		read_stream_end(so->stream);
#endif

	MemoryContextDelete(so->tmpCtx);

	pfree(so);
	scan->opaque = NULL;
}
