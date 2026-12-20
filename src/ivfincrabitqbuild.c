#include "postgres.h"

#include <float.h>

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/itup.h"
#include "access/relscan.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/tupdesc.h"
#include "access/parallel.h"
#include "access/xact.h"
#include "access/xloginsert.h"
#include "catalog/index.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_type_d.h"
#include "commands/progress.h"
#include "executor/instrument.h"
#include "fmgr.h"
#include "ivfincrabitq.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "optimizer/optimizer.h"
#include "storage/bufmgr.h"
#include "storage/condition_variable.h"
#include "tcop/tcopprot.h"
#include "utils/backend_progress.h"
#include "utils/backend_status.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/sampling.h"
#include "utils/snapmgr.h"
#include "utils/tuplesort.h"
#include "utils/wait_event.h"
#include "vecutils.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#define PARALLEL_KEY_IVFINCRABITQ_SHARED	UINT64CONST(0xB000000000000001)
#define PARALLEL_KEY_TUPLESORT				UINT64CONST(0xB000000000000002)
#define PARALLEL_KEY_IVFINCRABITQ_CENTERS	UINT64CONST(0xB000000000000003)
#define PARALLEL_KEY_QUERY_TEXT				UINT64CONST(0xB000000000000004)
#define PARALLEL_KEY_WAL_USAGE				UINT64CONST(0xB000000000000005)
#define PARALLEL_KEY_BUFFER_USAGE			UINT64CONST(0xB000000000000006)
#define PARALLEL_KEY_IVFINCRABITQ_ROTATION	UINT64CONST(0xB000000000000007)

static void
AddSample(Datum *values, IvfincrabitqBuildState *buildstate)
{
	IvfincrabitqVectorArray samples = buildstate->samples;
	int			targsamples = samples->capacity;
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	IvfincrabitqCheckDim(buildstate->dimensions, buildstate->typeInfo, buildstate->collation, value);

	if (buildstate->kmeansnormprocinfo != NULL)
	{
		if (!IvfincrabitqCheckNorm(buildstate->kmeansnormprocinfo, buildstate->collation, value))
			return;
	}

	if (samples->length < targsamples)
		IvfincrabitqVectorArrayAdd(samples, DatumGetPointer(value));
	else
	{
		if (buildstate->rowstoskip < 0)
			buildstate->rowstoskip = reservoir_get_next_S(&buildstate->rstate, buildstate->samplerows, targsamples);

		if (buildstate->rowstoskip <= 0)
		{
			int			k = (int) (targsamples * sampler_random_fract(&buildstate->rstate.randstate));

			Assert(k >= 0 && k < targsamples);
			IvfincrabitqVectorArraySet(samples, k, DatumGetPointer(value));
		}

		buildstate->rowstoskip -= 1;
	}

	buildstate->samplerows += 1;
}

static void
SampleCallback(Relation index, ItemPointer tid, Datum *values,
			   bool *isnull, bool tupleIsAlive, void *state)
{
	IvfincrabitqBuildState *buildstate = (IvfincrabitqBuildState *) state;
	MemoryContext oldCtx;

	if (isnull[0])
		return;

	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);
	AddSample(values, buildstate);
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

static void
SampleRows(IvfincrabitqBuildState *buildstate)
{
	int			targsamples = buildstate->samples->capacity;
	BlockNumber totalblocks = RelationGetNumberOfBlocks(buildstate->heap);

	buildstate->samplerows = 0;
	buildstate->rowstoskip = -1;

	BlockSampler_Init(&buildstate->bs, totalblocks, targsamples, pg_prng_uint32(&pg_global_prng_state));

	reservoir_init_selection_state(&buildstate->rstate, targsamples);
	while (BlockSampler_HasMore(&buildstate->bs))
	{
		BlockNumber targblock = BlockSampler_Next(&buildstate->bs);

		table_index_build_range_scan(buildstate->heap, buildstate->index, buildstate->indexInfo,
									 false, false, false, targblock, 1, SampleCallback, (void *) buildstate, NULL);
	}

	if (buildstate->kmeansnormprocinfo != NULL)
		IvfincrabitqNormVectors(buildstate->typeInfo, buildstate->collation, buildstate->samples, buildstate->dimensions, buildstate->tmpCtx);
}

static void
AddTupleToSort(ItemPointer tid, Datum *values, bool *isnull, IvfincrabitqBuildState *buildstate)
{
	double		minDistance = DBL_MAX;
	int			closestCenter = 0;
	IvfincrabitqVectorArray centers = buildstate->centers;
	TupleTableSlot *slot = buildstate->slot;
	int			dimensions = buildstate->dimensions;
	float	   *vRot = buildstate->rotScratch;
	Size		payloadBytes = IvfincrabitqSketchPayloadSize(buildstate->sketchWords);
	bytea	   *sketchPayload;
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));
	Vector	   *vec;
	Vector	   *closestVec;

	if (buildstate->normprocinfo != NULL)
	{
		if (!IvfincrabitqCheckNorm(buildstate->normprocinfo, buildstate->collation, value))
			return;

		value = IvfincrabitqNormValue(buildstate->typeInfo, buildstate->collation, value);
	}

	IvfincrabitqCheckDim(dimensions, buildstate->typeInfo, buildstate->collation, value);

	vec = (Vector *) DatumGetPointer(value);
	IvfincrabitqRotateVector(dimensions, buildstate->rotation, vec->x, vRot);

	for (int i = 0; i < centers->length; i++)
	{
		Vector	   *c = (Vector *) IvfincrabitqVectorArrayGet(centers, i);
		double		distance;

		if (buildstate->isL2)
			distance = (double) VectorL2SquaredDistance(dimensions, vRot, c->x);
		else
			distance = (double) -VectorInnerProduct(dimensions, vRot, c->x);

		if (distance < minDistance)
		{
			minDistance = distance;
			closestCenter = i;
		}
	}

	closestVec = (Vector *) IvfincrabitqVectorArrayGet(centers, closestCenter);
	sketchPayload = (bytea *) palloc(VARHDRSZ + payloadBytes);
	SET_VARSIZE(sketchPayload, VARHDRSZ + payloadBytes);
	IvfincrabitqEncodeSketch(dimensions, buildstate->sketchWords, buildstate->isL2,
							 vRot, closestVec->x, VARDATA(sketchPayload));

	ExecClearTuple(slot);
	slot->tts_values[0] = Int32GetDatum(closestCenter);
	slot->tts_isnull[0] = false;
	slot->tts_values[1] = PointerGetDatum(tid);
	slot->tts_isnull[1] = false;
	slot->tts_values[2] = value;
	slot->tts_isnull[2] = false;

	for (int i = 0; i < buildstate->includeCount; i++)
	{
		Form_pg_attribute att = TupleDescAttr(buildstate->tupdesc, i + 1);

		slot->tts_isnull[3 + i] = isnull[i + 1];
		slot->tts_values[3 + i] = IvfincrabitqPrepareIncludeDatum(att, values[i + 1], isnull[i + 1]);
	}

	slot->tts_isnull[3 + buildstate->includeCount] = false;
	slot->tts_values[3 + buildstate->includeCount] = PointerGetDatum(sketchPayload);

	ExecStoreVirtualTuple(slot);
	tuplesort_puttupleslot(buildstate->sortstate, slot);
	buildstate->indtuples++;
}

static void
BuildCallback(Relation index, ItemPointer tid, Datum *values,
			  bool *isnull, bool tupleIsAlive, void *state)
{
	IvfincrabitqBuildState *buildstate = (IvfincrabitqBuildState *) state;
	MemoryContext oldCtx;

	if (isnull[0])
		return;

	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);
	AddTupleToSort(tid, values, isnull, buildstate);
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

static inline void
GetNextTuple(Tuplesortstate *sortstate, TupleDesc tupdesc, TupleTableSlot *slot, IndexTuple *itup, int *list)
{
	if (tuplesort_gettupleslot(sortstate, true, false, slot, NULL))
	{
		Datum		value;
		bool		isnull;

		*list = DatumGetInt32(slot_getattr(slot, 1, &isnull));
		value = slot_getattr(slot, 3, &isnull);

		*itup = index_form_tuple(tupdesc, &value, &isnull);
		(*itup)->t_tid = *((ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &isnull)));
	}
	else
		*list = -1;
}

typedef struct BuildChain
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	BlockNumber startPage;
	BlockNumber insertPage;
	bool		active;
}			BuildChain;

static void
BuildChainReset(BuildChain *chain)
{
	chain->buf = InvalidBuffer;
	chain->page = NULL;
	chain->state = NULL;
	chain->startPage = InvalidBlockNumber;
	chain->insertPage = InvalidBlockNumber;
	chain->active = false;
}

static void
BuildChainFinish(BuildChain *chain)
{
	if (!chain->active)
		return;

	IvfincrabitqCommitBuffer(chain->buf, chain->state);
	chain->active = false;
	chain->buf = InvalidBuffer;
	chain->page = NULL;
	chain->state = NULL;
}

static void
BuildChainEnsure(Relation index, BuildChain *chain, ForkNumber forkNum, Size itemsz)
{
	if (!chain->active)
	{
		chain->buf = IvfincrabitqNewBuffer(index, forkNum);
		IvfincrabitqInitRegisterPage(index, &chain->buf, &chain->page, &chain->state);
		chain->startPage = chain->insertPage = BufferGetBlockNumber(chain->buf);
		chain->active = true;
		return;
	}

	if (PageGetFreeSpace(chain->page) < itemsz)
	{
		IvfincrabitqAppendPage(index, &chain->buf, &chain->page, &chain->state, forkNum);
		chain->insertPage = BufferGetBlockNumber(chain->buf);
	}
}

static void
BuildChainAddEntry(Relation index, BuildChain *chain, ForkNumber forkNum, char *item, Size itemsz, uint32 entry_id)
{
	BuildChainEnsure(index, chain, forkNum, itemsz);

	if (PageAddItem(chain->page, (Item) item, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	IvfincrabitqPageOpaqueAdd(chain->page, entry_id);
}

static OffsetNumber
BuildDirAppend(Relation index, BuildChain *dir, ForkNumber forkNum, BlockNumber blkno, uint32 entry_id)
{
	IvfincrabitqVectorDirEntry ent;
	OffsetNumber offno;

	ent.blkno = blkno;
	ent.min_entry_id = entry_id;
	ent.max_entry_id = entry_id;
	ent.live_items = 1;
	ent.unused = 0;

	BuildChainEnsure(index, dir, forkNum, sizeof(ent));
	offno = PageAddItem(dir->page, (Item) &ent, sizeof(ent), InvalidOffsetNumber, false, false);
	if (offno == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	return offno;
}

static void
BuildDirBump(Page page, OffsetNumber offno, uint32 entry_id)
{
	IvfincrabitqVectorDirEntry *ent;

	ent = (IvfincrabitqVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

	if (entry_id < ent->min_entry_id)
		ent->min_entry_id = entry_id;
	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	ent->live_items++;
}

static void
InsertTuples(Relation index, IvfincrabitqBuildState *buildstate, ForkNumber forkNum)
{
	int			list;
	IndexTuple	itup = NULL;
	int64		inserted = 0;
	int			includeCount = buildstate->includeCount;
	Size		payloadBytes = IvfincrabitqSketchPayloadSize(buildstate->sketchWords);
	Size		sketchItemSize = IvfincrabitqSketchItemSize(buildstate->sketchWords);
	char	   *sketchItemBuf = (char *) palloc0(sketchItemSize);
	TupleTableSlot *slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsMinimalTuple);
	BuildChain *columns = NULL;
	BuildChain	vector;
	BuildChain	dir;
	BuildChain	sketch;

	if (includeCount > 0)
		columns = palloc_array_checked(BuildChain, includeCount);

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRABITQ_PHASE_LOAD);
	pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_TOTAL, buildstate->indtuples);

	GetNextTuple(buildstate->sortstate, buildstate->vectorDesc, slot, &itup, &list);

	for (int i = 0; i < buildstate->centers->length; i++)
	{
		uint32		entry_id = 0;
		BlockNumber vecBlk = InvalidBlockNumber;
		OffsetNumber dirOff = InvalidOffsetNumber;

		CHECK_FOR_INTERRUPTS();

		for (int c = 0; c < includeCount; c++)
			BuildChainReset(&columns[c]);
		BuildChainReset(&vector);
		BuildChainReset(&dir);
		BuildChainReset(&sketch);

		while (list == i)
		{
			ItemPointer tid;
			bool		tidnull;
			bool		sknull;
			Datum		skdatum;
			bytea	   *skbytea;
			BlockNumber now;
			IvfincrabitqSketchItem *sitem;

			tid = (ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &tidnull));

			for (int c = 0; c < includeCount; c++)
			{
				bool		isnull;
				Datum		value = slot_getattr(slot, (AttrNumber) (4 + c), &isnull);
				IndexTuple	coltup = IvfincrabitqFormColumnTuple(buildstate->includeDescs[c], value, isnull, tid);
				Size		itemsz;
				char	   *item = IvfincrabitqFormEntryItem(entry_id, coltup, &itemsz);

				BuildChainAddEntry(index, &columns[c], forkNum, item, itemsz, entry_id);
				pfree(item);
				pfree(coltup);
			}

			{
				Size		itemsz;
				char	   *item = IvfincrabitqFormEntryItem(entry_id, itup, &itemsz);

				BuildChainAddEntry(index, &vector, forkNum, item, itemsz, entry_id);
				pfree(item);
			}

			now = BufferGetBlockNumber(vector.buf);
			if (now != vecBlk)
			{
				dirOff = BuildDirAppend(index, &dir, forkNum, now, entry_id);
				vecBlk = now;
			}
			else
				BuildDirBump(dir.page, dirOff, entry_id);

			skdatum = slot_getattr(slot, (AttrNumber) (4 + includeCount), &sknull);
			Assert(!sknull);
			skbytea = DatumGetByteaPP(skdatum);
			Assert(VARSIZE_ANY_EXHDR(skbytea) == payloadBytes);

			sitem = (IvfincrabitqSketchItem *) sketchItemBuf;
			sitem->entry_id = entry_id;
			sitem->vecBlkno = now;
			memcpy(sketchItemBuf + offsetof(IvfincrabitqSketchItem, fAdd),
				   VARDATA_ANY(skbytea), payloadBytes);
			Assert(sitem->errTail == 0.0f);

			if ((Pointer) skbytea != DatumGetPointer(skdatum))
				pfree(skbytea);

			BuildChainAddEntry(index, &sketch, forkNum, sketchItemBuf, sketchItemSize, entry_id);

			pfree(itup);

			pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++inserted);
			entry_id++;

			GetNextTuple(buildstate->sortstate, buildstate->vectorDesc, slot, &itup, &list);
		}

		for (int c = 0; c < includeCount; c++)
			BuildChainFinish(&columns[c]);
		BuildChainFinish(&vector);
		BuildChainFinish(&dir);
		BuildChainFinish(&sketch);

		if (entry_id > 0)
		{
			IvfincrabitqIncludeChain *chains = NULL;

			if (includeCount > 0)
			{
				chains = palloc_array_checked(IvfincrabitqIncludeChain, includeCount);
				for (int c = 0; c < includeCount; c++)
				{
					chains[c].startPage = columns[c].startPage;
					chains[c].insertPage = columns[c].insertPage;
				}
			}

			IvfincrabitqWriteList(index, buildstate->listInfo[i], includeCount,
								  vector.startPage, vector.insertPage, dir.startPage,
								  sketch.startPage, sketch.insertPage,
								  entry_id, entry_id, chains, forkNum);
			if (chains != NULL)
				pfree(chains);
		}
	}

	pfree(sketchItemBuf);
	if (columns != NULL)
		pfree(columns);
	ExecDropSingleTupleTableSlot(slot);
}

static uint16
IncludeColumnBound(Form_pg_attribute att)
{
	if (att->attlen > 0)
	{
		if (att->attlen > IVFINCRABITQ_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincrabitq index"),
					 errdetail("Fixed-length included columns must be at most %d bytes.",
							   IVFINCRABITQ_MAX_INCLUDE_WIDTH)));

		return (uint16) att->attlen;
	}

	if ((att->atttypid == VARCHAROID || att->atttypid == BPCHAROID) &&
		att->atttypmod >= (int32) VARHDRSZ)
	{
		int			maxlen = att->atttypmod - VARHDRSZ;

		if (maxlen > IVFINCRABITQ_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincrabitq index"),
					 errdetail("varchar and char included columns must be at most %d characters.",
							   IVFINCRABITQ_MAX_INCLUDE_WIDTH)));

		return IVFINCRABITQ_MAX_INCLUDE_WIDTH;
	}

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("included column type is not supported for ivfincrabitq index"),
			 errdetail("Included columns must be fixed-length, varchar(n), or char(n), with n at most %d.",
					   IVFINCRABITQ_MAX_INCLUDE_WIDTH)));

	return 0;
}

static void
CheckIncludedColumns(IvfincrabitqBuildState *buildstate)
{
	IndexInfo  *indexInfo = buildstate->indexInfo;
	TupleDesc	tupdesc = buildstate->tupdesc;
	int			nkeys;
	int			natts;
	Size		listBytes;

	buildstate->includeCount = 0;
	buildstate->vectorDesc = NULL;
	buildstate->includeDescs = NULL;
	memset(buildstate->includeWidth, 0, sizeof(buildstate->includeWidth));

	if (indexInfo == NULL)
		return;

	nkeys = indexInfo->ii_NumIndexKeyAttrs;
	natts = indexInfo->ii_NumIndexAttrs;

	if (nkeys != 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("ivfincrabitq indexes support only one key column")));

	if (natts > nkeys)
		buildstate->includeCount = natts - nkeys;

	if (buildstate->includeCount > IVFINCRABITQ_MAX_INCLUDE_COLS)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincrabitq list page"),
				 errdetail("An ivfincrabitq index supports at most %d included columns.",
						   IVFINCRABITQ_MAX_INCLUDE_COLS)));

	for (int i = 0; i < buildstate->includeCount; i++)
		buildstate->includeWidth[i] = IncludeColumnBound(TupleDescAttr(tupdesc, i + 1));

	listBytes = IvfincrabitqListHeaderBytes(buildstate->includeCount) +
		buildstate->typeInfo->itemSize(buildstate->dimensions);
	if (MAXALIGN(listBytes) > IvfincrabitqMaxItemSize())
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincrabitq list page"),
				 errdetail("The list item for %d dimensions and %d included columns is larger than a page.",
						   buildstate->dimensions, buildstate->includeCount)));
}

static void
InitBuildState(IvfincrabitqBuildState *buildstate, Relation heap, Relation index, IndexInfo *indexInfo)
{
	buildstate->heap = heap;
	buildstate->index = index;
	buildstate->indexInfo = indexInfo;
	buildstate->typeInfo = IvfincrabitqGetTypeInfo(index);
	buildstate->tupdesc = RelationGetDescr(index);

	buildstate->isL2 = IvfincrabitqIsL2Opclass(index);

	buildstate->lists = IvfincrabitqGetLists(index);
	buildstate->dimensions = TupleDescAttr(index->rd_att, 0)->atttypmod;

	if (buildstate->dimensions < 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("column does not have dimensions")));

	if (buildstate->dimensions > buildstate->typeInfo->maxDimensions)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("%s column cannot have more than %d dimensions for ivfincrabitq index",
						buildstate->typeInfo->typeName, buildstate->typeInfo->maxDimensions)));

	buildstate->reltuples = 0;
	buildstate->indtuples = 0;

	buildstate->procinfo = index_getprocinfo(index, 1, IVFINCRABITQ_DISTANCE_PROC);
	buildstate->normprocinfo = IvfincrabitqOptionalProcInfo(index, IVFINCRABITQ_NORM_PROC);
	buildstate->kmeansnormprocinfo = IvfincrabitqOptionalProcInfo(index, IVFINCRABITQ_KMEANS_NORM_PROC);
	buildstate->collation = index->rd_indcollation[0];

	if (buildstate->kmeansnormprocinfo != NULL && buildstate->dimensions == 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("dimensions must be greater than one for this opclass")));

	CheckIncludedColumns(buildstate);

	buildstate->sketchKind = IVFINCRABITQ_SKETCH_RABITQ;
	buildstate->sketchDims = buildstate->dimensions;
	buildstate->sketchWords = (uint16) ((buildstate->dimensions + 63) / 64);

	buildstate->sortdesc = CreateTemplateTupleDesc(4 + buildstate->includeCount);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 1, "list", INT4OID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 2, "tid", TIDOID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 3, "vector", TupleDescAttr(buildstate->tupdesc, 0)->atttypid, -1, 0);

	buildstate->vectorDesc = IvfincrabitqOneColumnDesc(index, 1);

	if (buildstate->includeCount > 0)
	{
		buildstate->includeDescs = palloc_array_checked(TupleDesc, buildstate->includeCount);

		for (int i = 0; i < buildstate->includeCount; i++)
		{
			Form_pg_attribute att = TupleDescAttr(buildstate->tupdesc, i + 1);

			TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + i), NameStr(att->attname),
							   att->atttypid, att->atttypmod, att->attndims);
			TupleDescInitEntryCollation(buildstate->sortdesc, (AttrNumber) (4 + i), att->attcollation);
			buildstate->includeDescs[i] = IvfincrabitqOneColumnDesc(index, (AttrNumber) (i + 2));
		}
	}

	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + buildstate->includeCount), "sketch", BYTEAOID, -1, 0);

#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(buildstate->sortdesc);
#endif

	buildstate->slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsVirtual);

	buildstate->memoryUsed = 0;
	buildstate->itemsize = buildstate->typeInfo->itemSize(buildstate->dimensions);

	buildstate->memoryUsed = add_size(buildstate->memoryUsed, IVFINCRABITQ_VECTOR_ARRAY_SIZE(buildstate->lists, buildstate->itemsize));
	IvfincrabitqCheckMemoryUsage(buildstate->memoryUsed);
	buildstate->centers = IvfincrabitqVectorArrayInit(buildstate->lists, buildstate->itemsize);

	buildstate->listInfo = palloc_array_checked(IvfincrabitqListInfo, buildstate->lists);
	buildstate->rotation = NULL;
	buildstate->rotScratch = palloc_array_checked(float, buildstate->dimensions);

	buildstate->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
											   "Ivfincrabitq build temporary context",
											   ALLOCSET_DEFAULT_SIZES);
	buildstate->ivfleader = NULL;
}

static void
FreeBuildState(IvfincrabitqBuildState *buildstate)
{
	IvfincrabitqVectorArrayFree(buildstate->centers);
	pfree(buildstate->listInfo);
	if (buildstate->rotScratch != NULL)
		pfree(buildstate->rotScratch);

	if (buildstate->vectorDesc != NULL)
		FreeTupleDesc(buildstate->vectorDesc);

	if (buildstate->includeDescs != NULL)
	{
		for (int i = 0; i < buildstate->includeCount; i++)
			FreeTupleDesc(buildstate->includeDescs[i]);
		pfree(buildstate->includeDescs);
	}

	MemoryContextDelete(buildstate->tmpCtx);
}

static void
ComputeCenters(IvfincrabitqBuildState *buildstate)
{
	int			numSamples;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRABITQ_PHASE_KMEANS);

	if (buildstate->heap == NULL)
		numSamples = 1;
	else
	{
		int64		maxTuples = (int64) RelationGetNumberOfBlocks(buildstate->heap) * MaxHeapTuplesPerPage;

		numSamples = buildstate->lists * 50;
		if (numSamples < 10000)
			numSamples = 10000;

		numSamples = Max(Min(numSamples, maxTuples), 1);
	}

	buildstate->memoryUsed = add_size(buildstate->memoryUsed, IVFINCRABITQ_VECTOR_ARRAY_SIZE(numSamples, buildstate->itemsize));
	IvfincrabitqCheckMemoryUsage(buildstate->memoryUsed);
	buildstate->samples = IvfincrabitqVectorArrayInit(numSamples, buildstate->itemsize);
	if (buildstate->heap != NULL)
	{
		IvfincrabitqBench("sample rows", SampleRows(buildstate));

		if (buildstate->samples->length < buildstate->lists)
		{
			ereport(NOTICE,
					(errmsg("ivfincrabitq index created with little data"),
					 errdetail("This will cause low recall."),
					 errhint("Drop the index until the table has more data.")));
		}
	}

	IvfincrabitqBench("k-means", IvfincrabitqKmeans(buildstate->index, buildstate->samples, buildstate->centers, buildstate->dimensions, buildstate->typeInfo, buildstate->memoryUsed));

	IvfincrabitqVectorArrayFree(buildstate->samples);
}

static void
CreateMetaPage(Relation index, IvfincrabitqBuildState *buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	IvfincrabitqMetaPage metap;

	buf = IvfincrabitqNewBuffer(index, forkNum);
	IvfincrabitqInitRegisterPage(index, &buf, &page, &state);

	metap = IvfincrabitqPageGetMeta(page);
	metap->magicNumber = IVFINCRABITQ_MAGIC_NUMBER;
	metap->version = IVFINCRABITQ_VERSION;
	metap->dimensions = buildstate->dimensions;
	metap->lists = buildstate->lists;
	metap->includeCount = buildstate->includeCount;
	metap->sketchKind = buildstate->sketchKind;
	metap->sketchDims = buildstate->sketchDims;
	metap->sketchWords = buildstate->sketchWords;
	metap->rotationStartPage = InvalidBlockNumber;
	metap->centroidStartPage = InvalidBlockNumber;
	memset(metap->includeWidth, 0, sizeof(metap->includeWidth));
	if (buildstate->includeCount > 0)
		memcpy(metap->includeWidth, buildstate->includeWidth,
			   sizeof(uint16) * buildstate->includeCount);

	((PageHeader) page)->pd_lower =
		((char *) metap + sizeof(IvfincrabitqMetaPageData)) - (char *) page;

	IvfincrabitqCommitBuffer(buf, state);
}

static void
PatchMetaRotationStartPage(Relation index, BlockNumber rotationStartPage, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	IvfincrabitqMetaPage metap;

	buf = ReadBufferExtended(index, forkNum, IVFINCRABITQ_METAPAGE_BLKNO, RBM_NORMAL, NULL);
	LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
	state = GenericXLogStart(index);
	page = GenericXLogRegisterBuffer(state, buf, 0);
	metap = IvfincrabitqPageGetMeta(page);
	metap->rotationStartPage = rotationStartPage;
	IvfincrabitqCommitBuffer(buf, state);
}

static void
CreateListPages(Relation index, IvfincrabitqBuildState *buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Size		listSize;
	IvfincrabitqVectorArray centers = buildstate->centers;
	int			lists = buildstate->lists;
	int			includeCount = buildstate->includeCount;
	char	   *storage;

	listSize = MAXALIGN(IvfincrabitqListHeaderBytes(includeCount) + centers->itemsize);
	storage = palloc0(listSize);

	buf = IvfincrabitqNewBuffer(index, forkNum);
	IvfincrabitqInitRegisterPage(index, &buf, &page, &state);

	for (int i = 0; i < lists; i++)
	{
		OffsetNumber offno;
		IvfincrabitqListData *list = (IvfincrabitqListData *) storage;
		IvfincrabitqIncludeChain *chains = IvfincrabitqListGetChains(list);

		memset(storage, 0, listSize);

		list->startPage = InvalidBlockNumber;
		list->insertPage = InvalidBlockNumber;
		list->dirStartPage = InvalidBlockNumber;
		list->sketchChain.startPage = InvalidBlockNumber;
		list->sketchChain.insertPage = InvalidBlockNumber;
		list->entry_hwm = 0;
		list->live_count = 0;

		for (int c = 0; c < includeCount; c++)
		{
			chains[c].startPage = InvalidBlockNumber;
			chains[c].insertPage = InvalidBlockNumber;
		}

		memcpy(IvfincrabitqListGetCenter(list, includeCount), IvfincrabitqVectorArrayGet(centers, i),
			   VARSIZE_ANY(IvfincrabitqVectorArrayGet(centers, i)));

		if (PageGetFreeSpace(page) < listSize)
			IvfincrabitqAppendPage(index, &buf, &page, &state, forkNum);

		offno = PageAddItem(page, (Item) storage, listSize, InvalidOffsetNumber, false, false);
		if (offno == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		buildstate->listInfo[i].blkno = BufferGetBlockNumber(buf);
		buildstate->listInfo[i].offno = offno;
	}

	IvfincrabitqCommitBuffer(buf, state);
	pfree(storage);
}

static Tuplesortstate *
InitBuildSortState(TupleDesc tupdesc, int memory, SortCoordinate coordinate)
{
	AttrNumber	attNums[] = {1};
	Oid			sortOperators[] = {Int4LessOperator};
	Oid			sortCollations[] = {InvalidOid};
	bool		nullsFirstFlags[] = {false};

	return tuplesort_begin_heap(tupdesc, 1, attNums, sortOperators, sortCollations, nullsFirstFlags, memory, coordinate, TUPLESORT_NONE);
}

static double
ParallelHeapScan(IvfincrabitqBuildState *buildstate, bool *brokenhotchain)
{
	IvfincrabitqShared *ivfshared = buildstate->ivfleader->ivfshared;
	int			nparticipanttuplesorts;
	double		reltuples;

	nparticipanttuplesorts = buildstate->ivfleader->nparticipanttuplesorts;
	for (;;)
	{
		SpinLockAcquire(&ivfshared->mutex);
		if (ivfshared->nparticipantsdone == nparticipanttuplesorts)
		{
			buildstate->indtuples = ivfshared->indtuples;
			reltuples = ivfshared->reltuples;
			*brokenhotchain = ivfshared->brokenhotchain;
			SpinLockRelease(&ivfshared->mutex);
			break;
		}
		SpinLockRelease(&ivfshared->mutex);

		ConditionVariableSleep(&ivfshared->workersdonecv,
							   WAIT_EVENT_PARALLEL_CREATE_INDEX_SCAN);
	}

	ConditionVariableCancelSleep();

	return reltuples;
}

static void
IvfincrabitqParallelScanAndSort(IvfincrabitqSpool *ivfspool, IvfincrabitqShared *ivfshared,
								Sharedsort *sharedsort, char *ivfcenters, float *ivfrotation,
								int sortmem, bool progress)
{
	SortCoordinate coordinate;
	IvfincrabitqBuildState buildstate;
	TableScanDesc scan;
	double		reltuples;
	IndexInfo  *indexInfo;

	coordinate = palloc0_object(SortCoordinateData);
	coordinate->isWorker = true;
	coordinate->nParticipants = -1;
	coordinate->sharedsort = sharedsort;

	indexInfo = BuildIndexInfo(ivfspool->index);
	indexInfo->ii_Concurrent = ivfshared->isconcurrent;
	InitBuildState(&buildstate, ivfspool->heap, ivfspool->index, indexInfo);
	memcpy(buildstate.centers->items, ivfcenters, mul_size(buildstate.centers->itemsize, buildstate.centers->capacity));
	buildstate.centers->length = buildstate.centers->capacity;
	buildstate.rotation = ivfrotation;
	ivfspool->sortstate = InitBuildSortState(buildstate.sortdesc, sortmem, coordinate);
	buildstate.sortstate = ivfspool->sortstate;
	scan = table_beginscan_parallel(ivfspool->heap,
									ParallelTableScanFromIvfincrabitqShared(ivfshared)
#if PG_VERSION_NUM >= 190000
									,SO_NONE
#endif
		);
	reltuples = table_index_build_scan(ivfspool->heap, ivfspool->index, indexInfo,
									   true, progress, BuildCallback,
									   (void *) &buildstate, scan);

	tuplesort_performsort(ivfspool->sortstate);

	SpinLockAcquire(&ivfshared->mutex);
	ivfshared->nparticipantsdone++;
	ivfshared->reltuples += reltuples;
	ivfshared->indtuples += buildstate.indtuples;
	if (indexInfo->ii_BrokenHotChain)
		ivfshared->brokenhotchain = true;
	SpinLockRelease(&ivfshared->mutex);

	if (progress)
		ereport(DEBUG1, (errmsg("leader processed " INT64_FORMAT " tuples", (int64) reltuples)));
	else
		ereport(DEBUG1, (errmsg("worker processed " INT64_FORMAT " tuples", (int64) reltuples)));

	ConditionVariableSignal(&ivfshared->workersdonecv);
	tuplesort_end(ivfspool->sortstate);
	FreeBuildState(&buildstate);
}

void
IvfincrabitqParallelBuildMain(dsm_segment *seg, shm_toc *toc)
{
	char	   *sharedquery;
	IvfincrabitqSpool *ivfspool;
	IvfincrabitqShared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
	float	   *ivfrotation;
	Relation	heapRel;
	Relation	indexRel;
	LOCKMODE	heapLockmode;
	LOCKMODE	indexLockmode;
	int			sortmem;
	WalUsage   *walusage;
	BufferUsage *bufferusage;

	sharedquery = shm_toc_lookup(toc, PARALLEL_KEY_QUERY_TEXT, true);
	debug_query_string = sharedquery;
	pgstat_report_activity(STATE_RUNNING, debug_query_string);

	ivfshared = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRABITQ_SHARED, false);

	if (!ivfshared->isconcurrent)
	{
		heapLockmode = ShareLock;
		indexLockmode = AccessExclusiveLock;
	}
	else
	{
		heapLockmode = ShareUpdateExclusiveLock;
		indexLockmode = RowExclusiveLock;
	}

	pgstat_report_query_id(ivfshared->queryid, false);

	heapRel = table_open(ivfshared->heaprelid, heapLockmode);
	indexRel = index_open(ivfshared->indexrelid, indexLockmode);

	ivfspool = palloc0_object(IvfincrabitqSpool);
	ivfspool->heap = heapRel;
	ivfspool->index = indexRel;

	sharedsort = shm_toc_lookup(toc, PARALLEL_KEY_TUPLESORT, false);
	tuplesort_attach_shared(sharedsort, seg);

	ivfcenters = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRABITQ_CENTERS, false);
	ivfrotation = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRABITQ_ROTATION, false);

	InstrStartParallelQuery();

	sortmem = maintenance_work_mem / ivfshared->scantuplesortstates;
	IvfincrabitqParallelScanAndSort(ivfspool, ivfshared, sharedsort, ivfcenters, ivfrotation, sortmem, false);

	bufferusage = shm_toc_lookup(toc, PARALLEL_KEY_BUFFER_USAGE, false);
	walusage = shm_toc_lookup(toc, PARALLEL_KEY_WAL_USAGE, false);
	InstrEndParallelQuery(&bufferusage[ParallelWorkerNumber], &walusage[ParallelWorkerNumber]);

	index_close(indexRel, indexLockmode);
	table_close(heapRel, heapLockmode);
}

static void
IvfincrabitqEndParallel(IvfincrabitqLeader *ivfleader)
{
	WaitForParallelWorkersToFinish(ivfleader->pcxt);

	for (int i = 0; i < ivfleader->pcxt->nworkers_launched; i++)
		InstrAccumParallelQuery(&ivfleader->bufferusage[i], &ivfleader->walusage[i]);

	if (IsMVCCSnapshot(ivfleader->snapshot))
		UnregisterSnapshot(ivfleader->snapshot);
	DestroyParallelContext(ivfleader->pcxt);
	ExitParallelMode();
}

static Size
ParallelEstimateShared(Relation heap, Snapshot snapshot)
{
	return add_size(BUFFERALIGN(sizeof(IvfincrabitqShared)), table_parallelscan_estimate(heap, snapshot));
}

static void
IvfincrabitqLeaderParticipateAsWorker(IvfincrabitqBuildState *buildstate)
{
	IvfincrabitqLeader *ivfleader = buildstate->ivfleader;
	IvfincrabitqSpool *leaderworker;
	int			sortmem;

	leaderworker = palloc0_object(IvfincrabitqSpool);
	leaderworker->heap = buildstate->heap;
	leaderworker->index = buildstate->index;

	sortmem = maintenance_work_mem / ivfleader->nparticipanttuplesorts;
	IvfincrabitqParallelScanAndSort(leaderworker, ivfleader->ivfshared,
									ivfleader->sharedsort, ivfleader->ivfcenters,
									ivfleader->rotation, sortmem, true);
}

static void
IvfincrabitqBeginParallel(IvfincrabitqBuildState *buildstate, bool isconcurrent, int request)
{
	ParallelContext *pcxt;
	int			scantuplesortstates;
	Snapshot	snapshot;
	Size		estivfshared;
	Size		estsort;
	Size		estcenters;
	Size		estrotation;
	IvfincrabitqShared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
	float	   *ivfrotation;
	IvfincrabitqLeader *ivfleader = palloc0_object(IvfincrabitqLeader);
	WalUsage   *walusage;
	BufferUsage *bufferusage;
	bool		leaderparticipates = true;
	Size		querylen;

#ifdef DISABLE_LEADER_PARTICIPATION
	leaderparticipates = false;
#endif

	EnterParallelMode();
	Assert(request > 0);
	pcxt = CreateParallelContext("vector", "IvfincrabitqParallelBuildMain", request);

	scantuplesortstates = leaderparticipates ? request + 1 : request;

	if (!isconcurrent)
		snapshot = SnapshotAny;
	else
		snapshot = RegisterSnapshot(GetTransactionSnapshot());

	estivfshared = ParallelEstimateShared(buildstate->heap, snapshot);
	shm_toc_estimate_chunk(&pcxt->estimator, estivfshared);
	estsort = tuplesort_estimate_shared(scantuplesortstates);
	shm_toc_estimate_chunk(&pcxt->estimator, estsort);
	estcenters = mul_size(buildstate->centers->itemsize, buildstate->centers->capacity);
	shm_toc_estimate_chunk(&pcxt->estimator, estcenters);
	estrotation = mul_size(mul_size((Size) buildstate->dimensions, (Size) buildstate->dimensions), sizeof(float));
	shm_toc_estimate_chunk(&pcxt->estimator, estrotation);
	shm_toc_estimate_keys(&pcxt->estimator, 4);

	shm_toc_estimate_chunk(&pcxt->estimator, mul_size(sizeof(WalUsage), pcxt->nworkers));
	shm_toc_estimate_keys(&pcxt->estimator, 1);
	shm_toc_estimate_chunk(&pcxt->estimator, mul_size(sizeof(BufferUsage), pcxt->nworkers));
	shm_toc_estimate_keys(&pcxt->estimator, 1);

	if (debug_query_string)
	{
		querylen = strlen(debug_query_string);
		shm_toc_estimate_chunk(&pcxt->estimator, querylen + 1);
		shm_toc_estimate_keys(&pcxt->estimator, 1);
	}
	else
		querylen = 0;

	InitializeParallelDSM(pcxt);

	if (pcxt->seg == NULL)
	{
		if (IsMVCCSnapshot(snapshot))
			UnregisterSnapshot(snapshot);
		DestroyParallelContext(pcxt);
		ExitParallelMode();
		return;
	}

	ivfshared = (IvfincrabitqShared *) shm_toc_allocate(pcxt->toc, estivfshared);
	ivfshared->heaprelid = RelationGetRelid(buildstate->heap);
	ivfshared->indexrelid = RelationGetRelid(buildstate->index);
	ivfshared->isconcurrent = isconcurrent;
	ivfshared->scantuplesortstates = scantuplesortstates;
	ivfshared->queryid = pgstat_get_my_query_id();
	ConditionVariableInit(&ivfshared->workersdonecv);
	SpinLockInit(&ivfshared->mutex);
	ivfshared->nparticipantsdone = 0;
	ivfshared->reltuples = 0;
	ivfshared->indtuples = 0;
	ivfshared->brokenhotchain = false;
	table_parallelscan_initialize(buildstate->heap,
								  ParallelTableScanFromIvfincrabitqShared(ivfshared),
								  snapshot);

	sharedsort = (Sharedsort *) shm_toc_allocate(pcxt->toc, estsort);
	tuplesort_initialize_shared(sharedsort, scantuplesortstates, pcxt->seg);

	ivfcenters = shm_toc_allocate(pcxt->toc, estcenters);
	memcpy(ivfcenters, buildstate->centers->items, estcenters);

	ivfrotation = (float *) shm_toc_allocate(pcxt->toc, estrotation);
	memcpy(ivfrotation, buildstate->rotation, estrotation);

	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRABITQ_SHARED, ivfshared);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_TUPLESORT, sharedsort);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRABITQ_CENTERS, ivfcenters);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRABITQ_ROTATION, ivfrotation);

	if (debug_query_string)
	{
		char	   *sharedquery;

		sharedquery = (char *) shm_toc_allocate(pcxt->toc, querylen + 1);
		memcpy(sharedquery, debug_query_string, querylen + 1);
		shm_toc_insert(pcxt->toc, PARALLEL_KEY_QUERY_TEXT, sharedquery);
	}

	walusage = shm_toc_allocate(pcxt->toc, mul_size(sizeof(WalUsage), pcxt->nworkers));
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_WAL_USAGE, walusage);
	bufferusage = shm_toc_allocate(pcxt->toc, mul_size(sizeof(BufferUsage), pcxt->nworkers));
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_BUFFER_USAGE, bufferusage);

	LaunchParallelWorkers(pcxt);
	ivfleader->pcxt = pcxt;
	ivfleader->nparticipanttuplesorts = pcxt->nworkers_launched;
	if (leaderparticipates)
		ivfleader->nparticipanttuplesorts++;
	ivfleader->ivfshared = ivfshared;
	ivfleader->sharedsort = sharedsort;
	ivfleader->snapshot = snapshot;
	ivfleader->ivfcenters = ivfcenters;
	ivfleader->rotation = ivfrotation;
	ivfleader->walusage = walusage;
	ivfleader->bufferusage = bufferusage;

	if (pcxt->nworkers_launched == 0)
	{
		IvfincrabitqEndParallel(ivfleader);
		return;
	}

	ereport(DEBUG1, (errmsg("using %d parallel workers", pcxt->nworkers_launched)));

	buildstate->ivfleader = ivfleader;

	if (leaderparticipates)
		IvfincrabitqLeaderParticipateAsWorker(buildstate);

	WaitForParallelWorkersToAttach(pcxt);
}

static void
AssignTuples(IvfincrabitqBuildState *buildstate)
{
	int			parallel_workers = 0;
	SortCoordinate coordinate = NULL;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRABITQ_PHASE_ASSIGN);

	if (buildstate->heap != NULL)
		parallel_workers = plan_create_index_workers(RelationGetRelid(buildstate->heap), RelationGetRelid(buildstate->index));

	if (parallel_workers > 0)
		IvfincrabitqBeginParallel(buildstate, buildstate->indexInfo->ii_Concurrent, parallel_workers);

	if (buildstate->ivfleader)
	{
		coordinate = palloc0_object(SortCoordinateData);
		coordinate->isWorker = false;
		coordinate->nParticipants = buildstate->ivfleader->nparticipanttuplesorts;
		coordinate->sharedsort = buildstate->ivfleader->sharedsort;
	}

	buildstate->sortstate = InitBuildSortState(buildstate->sortdesc, maintenance_work_mem, coordinate);

	if (buildstate->heap != NULL)
	{
		if (buildstate->ivfleader)
			buildstate->reltuples = ParallelHeapScan(buildstate, &buildstate->indexInfo->ii_BrokenHotChain);
		else
			buildstate->reltuples = table_index_build_scan(buildstate->heap, buildstate->index, buildstate->indexInfo,
														   true, true, BuildCallback, (void *) buildstate, NULL);
	}
}

static void
CreateEntryPages(IvfincrabitqBuildState *buildstate, ForkNumber forkNum)
{
	IvfincrabitqBench("assign tuples", AssignTuples(buildstate));
	IvfincrabitqBench("sort tuples", tuplesort_performsort(buildstate->sortstate));
	IvfincrabitqBench("load tuples", InsertTuples(buildstate->index, buildstate, forkNum));

	tuplesort_end(buildstate->sortstate);

	if (buildstate->ivfleader)
		IvfincrabitqEndParallel(buildstate->ivfleader);
}

static void
BuildIndex(Relation heap, Relation index, IndexInfo *indexInfo,
		   IvfincrabitqBuildState *buildstate, ForkNumber forkNum)
{
	BlockNumber rotStart;

	InitBuildState(buildstate, heap, index, indexInfo);

	ComputeCenters(buildstate);

	IvfincrabitqBench("rotation", buildstate->rotation = IvfincrabitqGenerateRotation(buildstate->dimensions));
	IvfincrabitqRotateCenters(buildstate->dimensions, buildstate->rotation, buildstate->centers, buildstate->rotScratch);

	CreateMetaPage(index, buildstate, forkNum);
	CreateListPages(index, buildstate, forkNum);
	rotStart = IvfincrabitqWriteRotationPages(index, buildstate->dimensions, buildstate->rotation, forkNum);
	PatchMetaRotationStartPage(index, rotStart, forkNum);

	CreateEntryPages(buildstate, forkNum);

	if (forkNum == INIT_FORKNUM)
		log_newpage_range(index, forkNum, 0, RelationGetNumberOfBlocksInFork(index, forkNum), true);

	if (buildstate->rotation != NULL)
	{
		pfree(buildstate->rotation);
		buildstate->rotation = NULL;
	}

	FreeBuildState(buildstate);
}

IndexBuildResult *
ivfincrabitqbuild(Relation heap, Relation index, IndexInfo *indexInfo)
{
	IndexBuildResult *result;
	IvfincrabitqBuildState buildstate;

#ifdef IVFINCRABITQ_BENCH
	pg_prng_seed(&pg_global_prng_state, 42);
#endif

	BuildIndex(heap, index, indexInfo, &buildstate, MAIN_FORKNUM);

	result = palloc_object(IndexBuildResult);
	result->heap_tuples = buildstate.reltuples;
	result->index_tuples = buildstate.indtuples;

	return result;
}

void
ivfincrabitqbuildempty(Relation index)
{
	IndexInfo  *indexInfo = BuildIndexInfo(index);
	IvfincrabitqBuildState buildstate;

	BuildIndex(NULL, index, indexInfo, &buildstate, INIT_FORKNUM);
}
