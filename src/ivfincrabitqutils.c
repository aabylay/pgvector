#include "postgres.h"

#include <math.h>

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "access/tupdesc.h"
#include "fmgr.h"
#include "ivfincrabitq.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/relcache.h"
#include "vector.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

/*
 * Allocate a vector array
 */
IvfincrabitqVectorArray
IvfincrabitqVectorArrayInit(int capacity, Size itemsize)
{
	IvfincrabitqVectorArray res;

	if (capacity < 1 || itemsize == 0)
		elog(ERROR, "cannot create vector array");

	itemsize = MAXALIGN(itemsize);

	res = palloc_object(IvfincrabitqVectorArrayData);
	res->length = 0;
	res->capacity = capacity;
	res->itemsize = itemsize;
	res->items = palloc_extended(mul_size(capacity, itemsize), MCXT_ALLOC_ZERO | MCXT_ALLOC_HUGE);
	return res;
}

/*
 * Free a vector array
 */
void
IvfincrabitqVectorArrayFree(IvfincrabitqVectorArray arr)
{
	pfree(arr->items);
	pfree(arr);
}

/*
 * Get the number of lists in the index
 */
int
IvfincrabitqGetLists(Relation index)
{
	IvfincrabitqOptions *opts = (IvfincrabitqOptions *) index->rd_options;

	if (opts)
		return opts->lists;

	return IVFINCRABITQ_DEFAULT_LISTS;
}

/*
 * Get the number of probes
 */
int
IvfincrabitqGetProbes(int lists)
{
	int			probes = ivfincrabitq_probes;

	if (probes == -1)
		return round(sqrt(lists));

	return probes;
}

/*
 * Get proc
 */
FmgrInfo *
IvfincrabitqOptionalProcInfo(Relation index, uint16 procnum)
{
	if (!OidIsValid(index_getprocid(index, 1, procnum)))
		return NULL;

	return index_getprocinfo(index, 1, procnum);
}

/*
 * Check opclass distance metric (true = L2, false = IP/cosine)
 */
bool
IvfincrabitqIsL2Opclass(Relation index)
{
	FmgrInfo   *procinfo = index_getprocinfo(index, 1, IVFINCRABITQ_DISTANCE_PROC);

	if (procinfo->fn_addr == vector_l2_squared_distance)
		return true;
	if (procinfo->fn_addr == vector_negative_inner_product)
		return false;

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("operator class is not supported for ivfincrabitq index")));
	return false;
}

/*
 * Normalize value
 */
Datum
IvfincrabitqNormValue(const IvfincrabitqTypeInfo *typeInfo, Oid collation, Datum value)
{
	return DirectFunctionCall1Coll(typeInfo->normalize, collation, value);
}

/*
 * Check if non-zero norm
 */
bool
IvfincrabitqCheckNorm(FmgrInfo *procinfo, Oid collation, Datum value)
{
	return DatumGetFloat8(FunctionCall1Coll(procinfo, collation, value)) > 0;
}

/*
 * Normalize vectors
 */
void
IvfincrabitqNormVectors(const IvfincrabitqTypeInfo *typeInfo, Oid collation, IvfincrabitqVectorArray arr, int dimensions, MemoryContext tmpCtx)
{
	MemoryContext oldCtx = MemoryContextSwitchTo(tmpCtx);

	for (int i = 0; i < arr->length; i++)
	{
		Datum		value = PointerGetDatum(IvfincrabitqVectorArrayGet(arr, i));
		Datum		newValue = IvfincrabitqNormValue(typeInfo, collation, value);

		IvfincrabitqCheckDim(dimensions, typeInfo, collation, newValue);

		IvfincrabitqVectorArraySet(arr, i, DatumGetPointer(newValue));
		MemoryContextReset(tmpCtx);
	}

	MemoryContextSwitchTo(oldCtx);
}

/*
 * Check memory usage
 */
void
IvfincrabitqCheckMemoryUsage(Size totalSize)
{
	if (totalSize / 1024 > (Size) maintenance_work_mem)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("memory required is %zu MB, maintenance_work_mem is %d MB",
						totalSize / (1024 * 1024) + 1, maintenance_work_mem / 1024)));
}

/*
 * New buffer
 */
Buffer
IvfincrabitqNewBuffer(Relation index, ForkNumber forkNum)
{
#if PG_VERSION_NUM >= 160000
	return ExtendBufferedRel(BMR_REL(index), forkNum, NULL, EB_LOCK_FIRST | EB_SKIP_EXTENSION_LOCK);
#else
	Buffer		buf = ReadBufferExtended(index, forkNum, P_NEW, RBM_NORMAL, NULL);

	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	return buf;
#endif
}

/*
 * Init page
 */
void
IvfincrabitqInitPage(Buffer buf, Page page)
{
	IvfincrabitqPageOpaque opaque;

	PageInit(page, BufferGetPageSize(buf), sizeof(IvfincrabitqPageOpaqueData));
	opaque = IvfincrabitqPageGetOpaque(page);
	opaque->nextblkno = InvalidBlockNumber;
	opaque->min_entry_id = 0;
	opaque->max_entry_id = 0;
	opaque->live_items = 0;
	opaque->page_id = IVFINCRABITQ_PAGE_ID;
}

/*
 * Init and register page
 */
void
IvfincrabitqInitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state)
{
	*state = GenericXLogStart(index);
	*page = GenericXLogRegisterBuffer(*state, *buf, GENERIC_XLOG_FULL_IMAGE);
	IvfincrabitqInitPage(*buf, *page);
}

/*
 * Commit buffer
 */
void
IvfincrabitqCommitBuffer(Buffer buf, GenericXLogState *state)
{
	GenericXLogFinish(state);
	UnlockReleaseBuffer(buf);
}

/*
 * Add a new page
 */
void
IvfincrabitqAppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum)
{
	Buffer		newbuf = IvfincrabitqNewBuffer(index, forkNum);
	Page		newpage = GenericXLogRegisterBuffer(*state, newbuf, GENERIC_XLOG_FULL_IMAGE);

	IvfincrabitqPageGetOpaque(*page)->nextblkno = BufferGetBlockNumber(newbuf);

	IvfincrabitqInitPage(newbuf, newpage);

	GenericXLogFinish(*state);
	UnlockReleaseBuffer(*buf);

	*state = GenericXLogStart(index);
	*page = GenericXLogRegisterBuffer(*state, newbuf, GENERIC_XLOG_FULL_IMAGE);
	*buf = newbuf;
}

/*
 * Largest maxaligned item that fits on one page
 */
Size
IvfincrabitqMaxItemSize(void)
{
	Size		usable;

	usable = (Size) BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - MAXALIGN(sizeof(IvfincrabitqPageOpaqueData));
	if (usable <= sizeof(ItemIdData))
		return 0;

	usable -= sizeof(ItemIdData);

	return usable - (usable % MAXIMUM_ALIGNOF);
}

/*
 * Read the metapage
 */
void
IvfincrabitqReadMeta(Relation index, IvfincrabitqMetaInfo *meta)
{
	Buffer		buf;
	Page		page;
	IvfincrabitqMetaPage metap;

	buf = ReadBuffer(index, IVFINCRABITQ_METAPAGE_BLKNO);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	metap = IvfincrabitqPageGetMeta(page);

	if (unlikely(metap->magicNumber != IVFINCRABITQ_MAGIC_NUMBER))
		elog(ERROR, "ivfincrabitq index is not valid");

	if (unlikely(metap->version != IVFINCRABITQ_VERSION))
		elog(ERROR, "ivfincrabitq index has unsupported version %u", metap->version);

	if (unlikely(metap->includeCount > IVFINCRABITQ_MAX_INCLUDE_COLS))
		elog(ERROR, "ivfincrabitq index is not valid");

	memset(meta, 0, sizeof(IvfincrabitqMetaInfo));
	meta->version = metap->version;
	meta->lists = metap->lists;
	meta->dimensions = metap->dimensions;
	meta->includeCount = metap->includeCount;
	meta->sketchKind = metap->sketchKind;
	meta->sketchDims = metap->sketchDims;
	meta->sketchWords = metap->sketchWords;
	meta->rotationStartPage = metap->rotationStartPage;
	meta->centroidStartPage = metap->centroidStartPage;
	if (meta->includeCount > 0)
		memcpy(meta->includeWidth, metap->includeWidth, sizeof(uint16) * meta->includeCount);

	UnlockReleaseBuffer(buf);
}

/*
 * Load metapage (and rotation matrix if present) into rd_amcache
 */
IvfincrabitqAmCache *
IvfincrabitqGetAmCache(Relation index)
{
	IvfincrabitqAmCache *cache;
	IvfincrabitqMetaInfo meta;
	Size		rotFloats = 0;
	Size		totalSize;
	IvfincrabitqAmCache *tmp;

	if (index->rd_amcache != NULL)
		return (IvfincrabitqAmCache *) index->rd_amcache;

	IvfincrabitqReadMeta(index, &meta);

	if (BlockNumberIsValid(meta.rotationStartPage))
		rotFloats = mul_size((Size) meta.dimensions, (Size) meta.dimensions);

	totalSize = add_size(offsetof(IvfincrabitqAmCache, rotation),
						 mul_size(rotFloats, sizeof(float)));

	tmp = (IvfincrabitqAmCache *) palloc0(totalSize);
	tmp->meta = meta;
	tmp->isL2 = IvfincrabitqIsL2Opclass(index);

	if (BlockNumberIsValid(meta.rotationStartPage))
	{
		BlockNumber blkno = meta.rotationStartPage;
		Size		offset = 0;

		while (BlockNumberIsValid(blkno))
		{
			Buffer		buf = ReadBuffer(index, blkno);
			Page		page;
			OffsetNumber maxoffno;

			LockBuffer(buf, BUFFER_LOCK_SHARE);
			page = BufferGetPage(buf);
			maxoffno = PageGetMaxOffsetNumber(page);

			for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
			{
				ItemId		itemid = PageGetItemId(page, offno);
				Size		len = ItemIdGetLength(itemid);
				Size		nfloats = len / sizeof(float);

				if (offset + nfloats > rotFloats)
					elog(ERROR, "ivfincrabitq rotation matrix exceeds expected size");

				memcpy(tmp->rotation + offset, PageGetItem(page, itemid), nfloats * sizeof(float));
				offset += nfloats;
			}

			blkno = IvfincrabitqPageGetOpaque(page)->nextblkno;
			UnlockReleaseBuffer(buf);
		}

		if (offset != rotFloats)
			elog(ERROR, "ivfincrabitq rotation matrix is incomplete (%zu vs %zu)", offset, rotFloats);
	}

	cache = (IvfincrabitqAmCache *) MemoryContextAlloc(CacheMemoryContext, totalSize);
	memcpy(cache, tmp, totalSize);
	pfree(tmp);

	index->rd_amcache = (void *) cache;
	return cache;
}

/*
 * Record one entry on a page opaque
 */
void
IvfincrabitqPageOpaqueAdd(Page page, uint32 entry_id)
{
	IvfincrabitqPageOpaque opaque = IvfincrabitqPageGetOpaque(page);

	if (opaque->live_items == 0)
	{
		opaque->min_entry_id = entry_id;
		opaque->max_entry_id = entry_id;
		opaque->live_items = 1;
	}
	else
	{
		if (entry_id < opaque->min_entry_id)
			opaque->min_entry_id = entry_id;
		if (entry_id > opaque->max_entry_id)
			opaque->max_entry_id = entry_id;
		opaque->live_items++;
	}
}

/*
 * Recompute min, max, and live count from the items still on the page
 */
void
IvfincrabitqPageOpaqueRecompute(Page page)
{
	IvfincrabitqPageOpaque opaque = IvfincrabitqPageGetOpaque(page);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
	uint32		min = 0;
	uint32		max = 0;
	uint16		live = 0;

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		uint32		entry_id = IvfincrabitqEntryGetId(item);

		if (live == 0 || entry_id < min)
			min = entry_id;
		if (live == 0 || entry_id > max)
			max = entry_id;
		live++;
	}

	opaque->min_entry_id = min;
	opaque->max_entry_id = max;
	opaque->live_items = live;
}

/*
 * Replace the list header after a build of one list
 */
void
IvfincrabitqWriteList(Relation index, IvfincrabitqListInfo listInfo, int includeCount,
					  BlockNumber startPage, BlockNumber insertPage, BlockNumber dirStartPage,
					  BlockNumber sketchStartPage, BlockNumber sketchInsertPage,
					  uint32 entry_hwm, uint32 live_count,
					  IvfincrabitqIncludeChain *chains, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	IvfincrabitqListData *list;

	buf = ReadBufferExtended(index, forkNum, listInfo.blkno, RBM_NORMAL, NULL);
	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	state = GenericXLogStart(index);
	page = GenericXLogRegisterBuffer(state, buf, 0);
	list = (IvfincrabitqListData *) PageGetItem(page, PageGetItemId(page, listInfo.offno));

	list->startPage = startPage;
	list->insertPage = insertPage;
	list->dirStartPage = dirStartPage;
	list->sketchChain.startPage = sketchStartPage;
	list->sketchChain.insertPage = sketchInsertPage;
	list->entry_hwm = entry_hwm;
	list->live_count = live_count;

	if (includeCount > 0 && chains != NULL)
		memcpy(IvfincrabitqListGetChains(list), chains, includeCount * sizeof(IvfincrabitqIncludeChain));

	IvfincrabitqCommitBuffer(buf, state);
}

/*
 * Detoast an included value and reject anything past the width cap
 */
Datum
IvfincrabitqPrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull)
{
	if (isnull)
		return (Datum) 0;

	if (att->attlen < 0)
	{
		Datum		detoasted = PointerGetDatum(PG_DETOAST_DATUM(value));

		if (VARSIZE_ANY(DatumGetPointer(detoasted)) > IVFINCRABITQ_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("included column value is too large"),
					 errdetail("Included values must be at most %d bytes.", IVFINCRABITQ_MAX_INCLUDE_WIDTH)));

		return detoasted;
	}

	return value;
}

/*
 * One-attribute tuple descriptor copied from an index column
 */
TupleDesc
IvfincrabitqOneColumnDesc(Relation index, AttrNumber attnum)
{
	TupleDesc	src = RelationGetDescr(index);
	Form_pg_attribute att = TupleDescAttr(src, attnum - 1);
	TupleDesc	desc = CreateTemplateTupleDesc(1);

	TupleDescInitEntry(desc, 1, NameStr(att->attname), att->atttypid, att->atttypmod, att->attndims);
	TupleDescInitEntryCollation(desc, 1, att->attcollation);
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(desc);
#endif

	return desc;
}

/*
 * One-attribute index tuple carrying the heap TID
 */
IndexTuple
IvfincrabitqFormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid)
{
	IndexTuple	itup = index_form_tuple(desc, &value, &isnull);

	itup->t_tid = *tid;

	return itup;
}

/*
 * Item: entry_id followed immediately by the index tuple
 */
char *
IvfincrabitqFormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz)
{
	Size		tlen = IndexTupleSize(itup);
	Size		size = MAXALIGN(sizeof(uint32) + tlen);
	char	   *item = (char *) palloc0(size);

	memcpy(item, &entry_id, sizeof(uint32));
	memcpy(item + sizeof(uint32), itup, tlen);
	*itemsz = size;

	return item;
}

/*
 * Get the metapage info
 */
void
IvfincrabitqGetMetaPageInfo(Relation index, int *lists, int *dimensions)
{
	Buffer		buf;
	Page		page;
	IvfincrabitqMetaPage metap;

	buf = ReadBuffer(index, IVFINCRABITQ_METAPAGE_BLKNO);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	metap = IvfincrabitqPageGetMeta(page);

	if (unlikely(metap->magicNumber != IVFINCRABITQ_MAGIC_NUMBER))
		elog(ERROR, "ivfincrabitq index is not valid");

	if (lists != NULL)
		*lists = metap->lists;

	if (dimensions != NULL)
		*dimensions = metap->dimensions;

	UnlockReleaseBuffer(buf);
}

static void
IvfincrabitqCheckExpectedDim(int expected, int32 dim)
{
	if (dim != expected)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_EXCEPTION),
				 errmsg("expected %d dimensions, not %d", expected, dim)));
}

/*
 * Check dimensions match index
 */
void
IvfincrabitqCheckDim(int expected, const IvfincrabitqTypeInfo *typeInfo, Oid collation, Datum value)
{
	int32		dim = DatumGetInt32(DirectFunctionCall1Coll(typeInfo->dimensions, collation, value));

	IvfincrabitqCheckExpectedDim(expected, dim);
}

PGDLLEXPORT Datum vector_dims(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum l2_normalize(PG_FUNCTION_ARGS);

static Size
VectorItemSize(int dimensions)
{
	return VECTOR_SIZE(dimensions);
}

static void
VectorUpdateCenter(Pointer v, int dimensions, float *x)
{
	Vector	   *vec = (Vector *) v;

	SET_VARSIZE(vec, VECTOR_SIZE(dimensions));
	vec->dim = dimensions;

	for (int i = 0; i < dimensions; i++)
		vec->x[i] = x[i];
}

static void
VectorSumCenter(Pointer v, int dimensions, float *x)
{
	Vector	   *vec = (Vector *) v;

	IvfincrabitqCheckExpectedDim(dimensions, vec->dim);

	for (int i = 0; i < dimensions; i++)
		x[i] += vec->x[i];
}

/*
 * Get type info (vector only)
 */
const IvfincrabitqTypeInfo *
IvfincrabitqGetTypeInfo(Relation index)
{
	static const IvfincrabitqTypeInfo typeInfo = {
		.typeName = "vector",
		.maxDimensions = IVFINCRABITQ_MAX_DIM,
		.dimensions = vector_dims,
		.normalize = l2_normalize,
		.itemSize = VectorItemSize,
		.updateCenter = VectorUpdateCenter,
		.sumCenter = VectorSumCenter
	};

	(void) index;
	return &typeInfo;
}
