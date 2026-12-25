#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "access/tupdesc.h"
#include "fmgr.h"
#include "halfutils.h"
#include "halfvec.h"
#include "ivfincres2.h"
#include "miscadmin.h"
#include "storage/bufmgr.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/relcache.h"
#include "utils/varbit.h"
#include "vector.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

Ivfincres2VectorArray
Ivfincres2VectorArrayInit(int capacity, Size itemsize)
{
	Ivfincres2VectorArray res;

	if (capacity < 1 || itemsize == 0)
		elog(ERROR, "cannot create vector array");

	itemsize = MAXALIGN(itemsize);

	res = palloc_object(Ivfincres2VectorArrayData);
	res->length = 0;
	res->capacity = capacity;
	res->itemsize = itemsize;
	res->items = palloc_extended(mul_size(capacity, itemsize), MCXT_ALLOC_ZERO | MCXT_ALLOC_HUGE);
	return res;
}

void
Ivfincres2VectorArrayFree(Ivfincres2VectorArray arr)
{
	pfree(arr->items);
	pfree(arr);
}

int
Ivfincres2GetLists(Relation index)
{
	Ivfincres2Options *opts = (Ivfincres2Options *) index->rd_options;

	if (opts)
		return opts->lists;

	return IVFINCRES2_DEFAULT_LISTS;
}

int
Ivfincres2GetProbes(int lists)
{
	int			probes = ivfincres2_probes;

	if (probes == -1)
		return round(sqrt(lists));

	return probes;
}

FmgrInfo *
Ivfincres2OptionalProcInfo(Relation index, uint16 procnum)
{
	if (!OidIsValid(index_getprocid(index, 1, procnum)))
		return NULL;

	return index_getprocinfo(index, 1, procnum);
}

Datum
Ivfincres2NormValue(const Ivfincres2TypeInfo *typeInfo, Oid collation, Datum value)
{
	return DirectFunctionCall1Coll(typeInfo->normalize, collation, value);
}

bool
Ivfincres2CheckNorm(FmgrInfo *procinfo, Oid collation, Datum value)
{
	return DatumGetFloat8(FunctionCall1Coll(procinfo, collation, value)) > 0;
}

void
Ivfincres2NormVectors(const Ivfincres2TypeInfo *typeInfo, Oid collation, Ivfincres2VectorArray arr, int dimensions, MemoryContext tmpCtx)
{
	MemoryContext oldCtx = MemoryContextSwitchTo(tmpCtx);

	for (int i = 0; i < arr->length; i++)
	{
		Datum		value = PointerGetDatum(Ivfincres2VectorArrayGet(arr, i));
		Datum		newValue = Ivfincres2NormValue(typeInfo, collation, value);

		Ivfincres2CheckDim(dimensions, typeInfo, collation, newValue);
		Ivfincres2VectorArraySet(arr, i, DatumGetPointer(newValue));
		MemoryContextReset(tmpCtx);
	}

	MemoryContextSwitchTo(oldCtx);
}

void
Ivfincres2CheckMemoryUsage(Size totalSize)
{
	if (totalSize / 1024 > (Size) maintenance_work_mem)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("memory required is %zu MB, maintenance_work_mem is %d MB",
						totalSize / (1024 * 1024) + 1, maintenance_work_mem / 1024)));
}

Buffer
Ivfincres2NewBuffer(Relation index, ForkNumber forkNum)
{
#if PG_VERSION_NUM >= 160000
	return ExtendBufferedRel(BMR_REL(index), forkNum, NULL, EB_LOCK_FIRST | EB_SKIP_EXTENSION_LOCK);
#else
	Buffer		buf = ReadBufferExtended(index, forkNum, P_NEW, RBM_NORMAL, NULL);

	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	return buf;
#endif
}

void
Ivfincres2InitPage(Buffer buf, Page page, int version)
{
	if (version == IVFINCRES2_VERSION_INCLUDE)
	{
		Ivfincres2PageOpaqueDataV2 *opaque;

		PageInit(page, BufferGetPageSize(buf), sizeof(Ivfincres2PageOpaqueDataV2));
		opaque = Ivfincres2PageGetOpaqueV2(page);
		opaque->nextblkno = InvalidBlockNumber;
		opaque->min_entry_id = 0;
		opaque->max_entry_id = 0;
		opaque->live_items = 0;
		opaque->page_id = IVFINCRES2_PAGE_ID;
	}
	else
	{
		PageInit(page, BufferGetPageSize(buf), sizeof(Ivfincres2PageOpaqueData));
		Ivfincres2PageGetOpaque(page)->nextblkno = InvalidBlockNumber;
		Ivfincres2PageGetOpaque(page)->page_id = IVFINCRES2_PAGE_ID;
	}
}

void
Ivfincres2InitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, int version)
{
	*state = GenericXLogStart(index);
	*page = GenericXLogRegisterBuffer(*state, *buf, GENERIC_XLOG_FULL_IMAGE);
	Ivfincres2InitPage(*buf, *page, version);
}

void
Ivfincres2CommitBuffer(Buffer buf, GenericXLogState *state)
{
	GenericXLogFinish(state);
	UnlockReleaseBuffer(buf);
}

void
Ivfincres2AppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum, int version)
{
	Buffer		newbuf = Ivfincres2NewBuffer(index, forkNum);
	Page		newpage = GenericXLogRegisterBuffer(*state, newbuf, GENERIC_XLOG_FULL_IMAGE);

	Ivfincres2PageGetOpaque(*page)->nextblkno = BufferGetBlockNumber(newbuf);
	Ivfincres2InitPage(newbuf, newpage, version);

	GenericXLogFinish(*state);
	UnlockReleaseBuffer(*buf);

	*state = GenericXLogStart(index);
	*page = GenericXLogRegisterBuffer(*state, newbuf, GENERIC_XLOG_FULL_IMAGE);
	*buf = newbuf;
}

Size
Ivfincres2MaxItemSize(int version)
{
	Size		special = (version == IVFINCRES2_VERSION_INCLUDE) ? sizeof(Ivfincres2PageOpaqueDataV2) : sizeof(Ivfincres2PageOpaqueData);
	Size		usable;

	usable = (Size) BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - MAXALIGN(special);
	if (usable <= sizeof(ItemIdData))
		return 0;

	usable -= sizeof(ItemIdData);

	return usable - (usable % MAXIMUM_ALIGNOF);
}

void
Ivfincres2ReadMeta(Relation index, Ivfincres2MetaInfo *meta)
{
	Buffer		buf;
	Page		page;
	Ivfincres2MetaPage metap;

	buf = ReadBuffer(index, IVFINCRES2_METAPAGE_BLKNO);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	metap = Ivfincres2PageGetMeta(page);

	if (unlikely(metap->magicNumber != IVFINCRES2_MAGIC_NUMBER))
		elog(ERROR, "ivfincres2 index is not valid");

	memset(meta, 0, sizeof(Ivfincres2MetaInfo));
	meta->version = metap->version;
	meta->lists = metap->lists;
	meta->dimensions = metap->dimensions;

	if (meta->version == IVFINCRES2_VERSION_INCLUDE)
	{
		Ivfincres2MetaPageDataV2 *v2 = (Ivfincres2MetaPageDataV2 *) PageGetContents(page);

		if (v2->includeCount < 1 || v2->includeCount > IVFINCRES2_MAX_INCLUDE_COLS)
			elog(ERROR, "ivfincres2 index is not valid");

		meta->includeCount = v2->includeCount;
		memcpy(meta->includeWidth, v2->includeWidth, sizeof(uint16) * v2->includeCount);
	}
	else if (meta->version != IVFINCRES2_VERSION)
		elog(ERROR, "ivfincres2 index has unsupported version %u", meta->version);

	UnlockReleaseBuffer(buf);
}

void
Ivfincres2PageOpaqueAdd(Page page, uint32 entry_id)
{
	Ivfincres2PageOpaqueDataV2 *opaque = Ivfincres2PageGetOpaqueV2(page);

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

void
Ivfincres2PageOpaqueRecompute(Page page)
{
	Ivfincres2PageOpaqueDataV2 *opaque = Ivfincres2PageGetOpaqueV2(page);
	OffsetNumber maxoffno = PageGetMaxOffsetNumber(page);
	uint32		min = 0;
	uint32		max = 0;
	uint16		live = 0;

	for (OffsetNumber offno = FirstOffsetNumber; offno <= maxoffno; offno = OffsetNumberNext(offno))
	{
		Item		item = PageGetItem(page, PageGetItemId(page, offno));
		uint32		entry_id = Ivfincres2EntryGetId(item);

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

void
Ivfincres2WriteListV2(Relation index, Ivfincres2ListInfo listInfo, int includeCount,
					BlockNumber startPage, BlockNumber insertPage,
					BlockNumber dirStartPage,
					BlockNumber residualStartPage, BlockNumber residualInsertPage,
					BlockNumber residualDirStartPage,
					uint32 entry_hwm, uint32 live_count,
					float4 min_residual, float4 max_residual, uint8 residual_sorted,
					Ivfincres2IncludeChain *chains, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Ivfincres2ListDataV2 *list;

	buf = ReadBufferExtended(index, forkNum, listInfo.blkno, RBM_NORMAL, NULL);
	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	state = GenericXLogStart(index);
	page = GenericXLogRegisterBuffer(state, buf, 0);
	list = (Ivfincres2ListDataV2 *) PageGetItem(page, PageGetItemId(page, listInfo.offno));

	list->startPage = startPage;
	list->insertPage = insertPage;
	list->dirStartPage = dirStartPage;
	list->residualStartPage = residualStartPage;
	list->residualInsertPage = residualInsertPage;
	list->residualDirStartPage = residualDirStartPage;
	list->entry_hwm = entry_hwm;
	list->live_count = live_count;
	list->min_residual = min_residual;
	list->max_residual = max_residual;
	list->residual_sorted = residual_sorted;

	if (includeCount > 0)
		memcpy(Ivfincres2ListGetChains(list), chains, includeCount * sizeof(Ivfincres2IncludeChain));

	Ivfincres2CommitBuffer(buf, state);
}

bool
Ivfincres2IsL2Opclass(Relation index)
{
	FmgrInfo   *procinfo = index_getprocinfo(index, 1, IVFINCRES2_DISTANCE_PROC);

	return procinfo->fn_addr == vector_l2_squared_distance;
}

Datum
Ivfincres2PrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull)
{
	if (isnull)
		return (Datum) 0;

	if (att->attlen < 0)
	{
		Datum		detoasted = PointerGetDatum(PG_DETOAST_DATUM(value));

		if (VARSIZE_ANY(DatumGetPointer(detoasted)) > IVFINCRES2_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("included column value is too large"),
					 errdetail("Included values must be at most %d bytes.", IVFINCRES2_MAX_INCLUDE_WIDTH)));

		return detoasted;
	}

	return value;
}

TupleDesc
Ivfincres2OneColumnDesc(Relation index, AttrNumber attnum)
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

IndexTuple
Ivfincres2FormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid)
{
	IndexTuple	itup = index_form_tuple(desc, &value, &isnull);

	itup->t_tid = *tid;

	return itup;
}

char *
Ivfincres2FormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz)
{
	Size		tlen = IndexTupleSize(itup);
	Size		size = MAXALIGN(sizeof(uint32) + tlen);
	char	   *item = (char *) palloc0(size);

	memcpy(item, &entry_id, sizeof(uint32));
	memcpy(item + sizeof(uint32), itup, tlen);
	*itemsz = size;

	return item;
}

void
Ivfincres2GetMetaPageInfo(Relation index, int *lists, int *dimensions)
{
	Buffer		buf;
	Page		page;
	Ivfincres2MetaPage metap;

	buf = ReadBuffer(index, IVFINCRES2_METAPAGE_BLKNO);
	LockBuffer(buf, BUFFER_LOCK_SHARE);
	page = BufferGetPage(buf);
	metap = Ivfincres2PageGetMeta(page);

	if (unlikely(metap->magicNumber != IVFINCRES2_MAGIC_NUMBER))
		elog(ERROR, "ivfincres2 index is not valid");

	if (lists != NULL)
		*lists = metap->lists;

	if (dimensions != NULL)
		*dimensions = metap->dimensions;

	UnlockReleaseBuffer(buf);
}

void
Ivfincres2UpdateList(Relation index, Ivfincres2ListInfo listInfo,
					 BlockNumber insertPage, BlockNumber originalInsertPage,
					 BlockNumber startPage, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Ivfincres2List list;
	bool		changed = false;

	buf = ReadBufferExtended(index, forkNum, listInfo.blkno, RBM_NORMAL, NULL);
	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	state = GenericXLogStart(index);
	page = GenericXLogRegisterBuffer(state, buf, 0);
	list = (Ivfincres2List) PageGetItem(page, PageGetItemId(page, listInfo.offno));

	if (BlockNumberIsValid(insertPage) && insertPage != list->insertPage)
	{
		if (!BlockNumberIsValid(originalInsertPage) || list->insertPage >= originalInsertPage)
		{
			list->insertPage = insertPage;
			changed = true;
		}
	}

	if (BlockNumberIsValid(startPage) && startPage != list->startPage)
	{
		list->startPage = startPage;
		changed = true;
	}

	if (changed)
		Ivfincres2CommitBuffer(buf, state);
	else
	{
		GenericXLogAbort(state);
		UnlockReleaseBuffer(buf);
	}
}

static void
Ivfincres2CheckExpectedDim(int expected, int32 dim)
{
	if (dim != expected)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_EXCEPTION),
				 errmsg("expected %d dimensions, not %d", expected, dim)));
}

void
Ivfincres2CheckDim(int expected, const Ivfincres2TypeInfo *typeInfo, Oid collation, Datum value)
{
	int32		dim = DatumGetInt32(DirectFunctionCall1Coll(typeInfo->dimensions, collation, value));

	Ivfincres2CheckExpectedDim(expected, dim);
}

PGDLLEXPORT Datum vector_dims(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum halfvec_vector_dims(PG_FUNCTION_ARGS);

PGDLLEXPORT Datum l2_normalize(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum halfvec_l2_normalize(PG_FUNCTION_ARGS);

static Size
VectorItemSize(int dimensions)
{
	return VECTOR_SIZE(dimensions);
}

static Size
HalfvecItemSize(int dimensions)
{
	return HALFVEC_SIZE(dimensions);
}

static Size
BitItemSize(int dimensions)
{
	return VARBITTOTALLEN(dimensions);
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
HalfvecUpdateCenter(Pointer v, int dimensions, float *x)
{
	HalfVector *vec = (HalfVector *) v;

	SET_VARSIZE(vec, HALFVEC_SIZE(dimensions));
	vec->dim = dimensions;

	for (int i = 0; i < dimensions; i++)
	{
		float		value = x[i];

		if (value > HALF_MAX)
			value = HALF_MAX;
		else if (value < -HALF_MAX)
			value = -HALF_MAX;

		vec->x[i] = Float4ToHalfUnchecked(value);
	}
}

static void
BitUpdateCenter(Pointer v, int dimensions, float *x)
{
	VarBit	   *vec = (VarBit *) v;
	unsigned char *nx = VARBITS(vec);

	SET_VARSIZE(vec, VARBITTOTALLEN(dimensions));
	VARBITLEN(vec) = dimensions;

	for (uint32 i = 0; i < VARBITBYTES(vec); i++)
		nx[i] = 0;

	for (int i = 0; i < dimensions; i++)
		nx[i / 8] |= (x[i] > 0.5 ? 1 : 0) << (7 - (i % 8));
}

static void
VectorSumCenter(Pointer v, int dimensions, float *x)
{
	Vector	   *vec = (Vector *) v;

	Ivfincres2CheckExpectedDim(dimensions, vec->dim);

	for (int i = 0; i < dimensions; i++)
		x[i] += vec->x[i];
}

static void
HalfvecSumCenter(Pointer v, int dimensions, float *x)
{
	HalfVector *vec = (HalfVector *) v;

	Ivfincres2CheckExpectedDim(dimensions, vec->dim);

	for (int i = 0; i < dimensions; i++)
		x[i] += HalfToFloat4(vec->x[i]);
}

static void
BitSumCenter(Pointer v, int dimensions, float *x)
{
	VarBit	   *vec = (VarBit *) v;

	Ivfincres2CheckExpectedDim(dimensions, VARBITLEN(vec));

	for (int i = 0; i < dimensions; i++)
		x[i] += (float) (((VARBITS(vec)[i / 8]) >> (7 - (i % 8))) & 0x01);
}

const Ivfincres2TypeInfo *
Ivfincres2GetTypeInfo(Relation index)
{
	FmgrInfo   *procinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_TYPE_INFO_PROC);

	if (procinfo == NULL)
	{
		static const Ivfincres2TypeInfo typeInfo = {
			.typeName = "vector",
			.maxDimensions = IVFINCRES2_MAX_DIM,
			.dimensions = vector_dims,
			.normalize = l2_normalize,
			.itemSize = VectorItemSize,
			.updateCenter = VectorUpdateCenter,
			.sumCenter = VectorSumCenter
		};

		return (&typeInfo);
	}
	else
		return (const Ivfincres2TypeInfo *) DatumGetPointer(FunctionCall0Coll(procinfo, InvalidOid));
}

FUNCTION_PREFIX PG_FUNCTION_INFO_V1(ivfincres2_halfvec_support);
Datum
ivfincres2_halfvec_support(PG_FUNCTION_ARGS)
{
	static const Ivfincres2TypeInfo typeInfo = {
		.typeName = "halfvec",
		.maxDimensions = IVFINCRES2_MAX_DIM * 2,
		.dimensions = halfvec_vector_dims,
		.normalize = halfvec_l2_normalize,
		.itemSize = HalfvecItemSize,
		.updateCenter = HalfvecUpdateCenter,
		.sumCenter = HalfvecSumCenter
	};

	PG_RETURN_POINTER(&typeInfo);
}

FUNCTION_PREFIX PG_FUNCTION_INFO_V1(ivfincres2_bit_support);
Datum
ivfincres2_bit_support(PG_FUNCTION_ARGS)
{
	static const Ivfincres2TypeInfo typeInfo = {
		.typeName = "bit",
		.maxDimensions = IVFINCRES2_MAX_DIM * 32,
		.dimensions = bitlength,
		.normalize = NULL,
		.itemSize = BitItemSize,
		.updateCenter = BitUpdateCenter,
		.sumCenter = BitSumCenter
	};

	PG_RETURN_POINTER(&typeInfo);
}
