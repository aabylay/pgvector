#include "postgres.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>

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
#include "ivfincres2.h"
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

#define PARALLEL_KEY_IVFINCRES2_SHARED		UINT64CONST(0xC000000000000001)
#define PARALLEL_KEY_TUPLESORT				UINT64CONST(0xC000000000000002)
#define PARALLEL_KEY_IVFINCRES2_CENTERS		UINT64CONST(0xC000000000000003)
#define PARALLEL_KEY_QUERY_TEXT				UINT64CONST(0xC000000000000004)
#define PARALLEL_KEY_WAL_USAGE				UINT64CONST(0xC000000000000005)
#define PARALLEL_KEY_BUFFER_USAGE			UINT64CONST(0xC000000000000006)

static void
AddSample(Datum *values, Ivfincres2BuildState *buildstate)
{
	Ivfincres2VectorArray samples = buildstate->samples;
	int			targsamples = samples->capacity;
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	Ivfincres2CheckDim(buildstate->dimensions, buildstate->typeInfo, buildstate->collation, value);

	if (buildstate->kmeansnormprocinfo != NULL)
	{
		if (!Ivfincres2CheckNorm(buildstate->kmeansnormprocinfo, buildstate->collation, value))
			return;
	}

	if (samples->length < targsamples)
		Ivfincres2VectorArrayAdd(samples, DatumGetPointer(value));
	else
	{
		if (buildstate->rowstoskip < 0)
			buildstate->rowstoskip = reservoir_get_next_S(&buildstate->rstate, buildstate->samplerows, targsamples);

		if (buildstate->rowstoskip <= 0)
		{
			int			k = (int) (targsamples * sampler_random_fract(&buildstate->rstate.randstate));

			Assert(k >= 0 && k < targsamples);
			Ivfincres2VectorArraySet(samples, k, DatumGetPointer(value));
		}

		buildstate->rowstoskip -= 1;
	}

	buildstate->samplerows += 1;
}

static void
SampleCallback(Relation index, ItemPointer tid, Datum *values,
			   bool *isnull, bool tupleIsAlive, void *state)
{
	Ivfincres2BuildState *buildstate = (Ivfincres2BuildState *) state;
	MemoryContext oldCtx;

	if (isnull[0])
		return;

	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);
	AddSample(values, buildstate);
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

static void
SampleRows(Ivfincres2BuildState *buildstate)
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
		Ivfincres2NormVectors(buildstate->typeInfo, buildstate->collation, buildstate->samples, buildstate->dimensions, buildstate->tmpCtx);
}

static void
AddTupleToSort(ItemPointer tid, Datum *values, bool *isnull, Ivfincres2BuildState *buildstate)
{
	double		distance;
	double		minDistance = DBL_MAX;
	int			closestCenter = 0;
	Ivfincres2VectorArray centers = buildstate->centers;
	TupleTableSlot *slot = buildstate->slot;
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	if (buildstate->normprocinfo != NULL)
	{
		if (!Ivfincres2CheckNorm(buildstate->normprocinfo, buildstate->collation, value))
			return;

		value = Ivfincres2NormValue(buildstate->typeInfo, buildstate->collation, value);
	}

	Ivfincres2CheckDim(buildstate->dimensions, buildstate->typeInfo, buildstate->collation, value);

	for (int i = 0; i < centers->length; i++)
	{
		distance = DatumGetFloat8(FunctionCall2Coll(buildstate->procinfo, buildstate->collation, value, PointerGetDatum(Ivfincres2VectorArrayGet(centers, i))));

		if (distance < minDistance)
		{
			minDistance = distance;
			closestCenter = i;
		}
	}

	{
		Vector	   *vec = (Vector *) DatumGetPointer(value);
		Vector	   *cvec = (Vector *) Ivfincres2VectorArrayGet(centers, closestCenter);
		double		residual = sqrt((double) VectorL2SquaredDistance(buildstate->dimensions, vec->x, cvec->x));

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
			slot->tts_values[3 + i] = Ivfincres2PrepareIncludeDatum(att, values[i + 1], isnull[i + 1]);
		}

		slot->tts_isnull[3 + buildstate->includeCount] = false;
		slot->tts_values[3 + buildstate->includeCount] = Float8GetDatum(residual);

		ExecStoreVirtualTuple(slot);
	}

	tuplesort_puttupleslot(buildstate->sortstate, slot);
	buildstate->indtuples++;
}

static void
BuildCallback(Relation index, ItemPointer tid, Datum *values,
			  bool *isnull, bool tupleIsAlive, void *state)
{
	Ivfincres2BuildState *buildstate = (Ivfincres2BuildState *) state;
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

	Ivfincres2CommitBuffer(chain->buf, chain->state);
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
		chain->buf = Ivfincres2NewBuffer(index, forkNum);
		Ivfincres2InitRegisterPage(index, &chain->buf, &chain->page, &chain->state, IVFINCRES2_VERSION_INCLUDE);
		chain->startPage = chain->insertPage = BufferGetBlockNumber(chain->buf);
		chain->active = true;
		return;
	}

	if (PageGetFreeSpace(chain->page) < itemsz)
	{
		Ivfincres2AppendPage(index, &chain->buf, &chain->page, &chain->state, forkNum, IVFINCRES2_VERSION_INCLUDE);
		chain->insertPage = BufferGetBlockNumber(chain->buf);
	}
}

static OffsetNumber
BuildChainAddEntry(Relation index, BuildChain *chain, ForkNumber forkNum, char *item, Size itemsz, uint32 entry_id)
{
	OffsetNumber offno;

	BuildChainEnsure(index, chain, forkNum, itemsz);

	offno = PageAddItem(chain->page, (Item) item, itemsz, InvalidOffsetNumber, false, false);
	if (offno == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	Ivfincres2PageOpaqueAdd(chain->page, entry_id);
	return offno;
}

static OffsetNumber
BuildDirAppend(Relation index, BuildChain *dir, ForkNumber forkNum, BlockNumber blkno, uint32 entry_id)
{
	Ivfincres2VectorDirEntry ent;
	OffsetNumber offno;

	ent.blkno = blkno;
	ent.min_entry_id = entry_id;
	ent.max_entry_id = entry_id;
	ent.live_items = 1;
	ent.unused = 0;

	BuildChainEnsure(index, dir, forkNum, MAXALIGN(sizeof(ent)));
	offno = PageAddItem(dir->page, (Item) &ent, MAXALIGN(sizeof(ent)), InvalidOffsetNumber, false, false);
	if (offno == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	return offno;
}

static void
BuildDirBump(Page page, OffsetNumber offno, uint32 entry_id)
{
	Ivfincres2VectorDirEntry *ent;

	ent = (Ivfincres2VectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

	if (entry_id < ent->min_entry_id)
		ent->min_entry_id = entry_id;
	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	ent->live_items++;
}

static OffsetNumber
BuildResDirAppend(Relation index, BuildChain *dir, ForkNumber forkNum, BlockNumber blkno, uint32 entry_id, float4 residual)
{
	Ivfincres2ResDirEntry ent;
	OffsetNumber offno;

	ent.blkno = blkno;
	ent.min_entry_id = entry_id;
	ent.max_entry_id = entry_id;
	ent.min_residual = residual;
	ent.max_residual = residual;
	ent.live_items = 1;
	ent.unused = 0;

	BuildChainEnsure(index, dir, forkNum, MAXALIGN(sizeof(ent)));
	offno = PageAddItem(dir->page, (Item) &ent, MAXALIGN(sizeof(ent)), InvalidOffsetNumber, false, false);
	if (offno == InvalidOffsetNumber)
		elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

	return offno;
}

static void
BuildResDirBump(Page page, OffsetNumber offno, uint32 entry_id, float4 residual)
{
	Ivfincres2ResDirEntry *ent;

	ent = (Ivfincres2ResDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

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

/*
 * Version-2 build: all chains (columns, vector, residual) are ordered by
 * residual distance (entry_id = 0, 1, ...), with per-page directories for
 * vector, each included column, and residual chain.
 */
static void
InsertTuplesV2(Relation index, Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	int			list;
	IndexTuple	itup = NULL;
	int64		inserted = 0;
	int			includeCount = buildstate->includeCount;
	TupleTableSlot *slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsMinimalTuple);
	BuildChain *columns;
	BuildChain *colDirs;
	BlockNumber *colBlk;
	OffsetNumber *colDirOff;
	BuildChain	vector;
	BuildChain	dir;
	BuildChain	residual;
	BuildChain	resDir;
	Size		resItemSize = MAXALIGN(sizeof(Ivfincres2ResidualItem));

	columns = palloc_array_checked(BuildChain, includeCount);
	colDirs = palloc_array_checked(BuildChain, includeCount);
	colBlk = palloc_array_checked(BlockNumber, includeCount);
	colDirOff = palloc_array_checked(OffsetNumber, includeCount);

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES2_PHASE_LOAD);
	pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_TOTAL, buildstate->indtuples);

	GetNextTuple(buildstate->sortstate, buildstate->vectorDesc, slot, &itup, &list);

	for (int i = 0; i < buildstate->centers->length; i++)
	{
		uint32		entry_id = 0;
		BlockNumber vecBlk = InvalidBlockNumber;
		OffsetNumber dirOff = InvalidOffsetNumber;
		BlockNumber resBlk = InvalidBlockNumber;
		OffsetNumber resDirOff = InvalidOffsetNumber;
		float4		minRes = 0.0f;
		float4		maxRes = 0.0f;

		CHECK_FOR_INTERRUPTS();

		for (int c = 0; c < includeCount; c++)
		{
			BuildChainReset(&columns[c]);
			BuildChainReset(&colDirs[c]);
			colBlk[c] = InvalidBlockNumber;
			colDirOff[c] = InvalidOffsetNumber;
		}
		BuildChainReset(&vector);
		BuildChainReset(&dir);
		BuildChainReset(&residual);
		BuildChainReset(&resDir);

		while (list == i)
		{
			ItemPointer tid;
			bool		tidnull;
			bool		resnull;
			BlockNumber now;
			OffsetNumber vecOff;
			BlockNumber nowRes;
			float4		rval;
			Ivfincres2ResidualItem ritem;

			tid = (ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &tidnull));
			rval = (float4) DatumGetFloat8(slot_getattr(slot, (AttrNumber) (4 + includeCount), &resnull));

			if (entry_id == 0 || rval < minRes)
				minRes = rval;
			if (entry_id == 0 || rval > maxRes)
				maxRes = rval;

			for (int c = 0; c < includeCount; c++)
			{
				bool		isnull;
				Datum		value = slot_getattr(slot, (AttrNumber) (4 + c), &isnull);
				IndexTuple	coltup = Ivfincres2FormColumnTuple(buildstate->includeDescs[c], value, isnull, tid);
				Size		itemsz;
				char	   *item = Ivfincres2FormEntryItem(entry_id, coltup, &itemsz);
				BlockNumber nowCol;

				BuildChainAddEntry(index, &columns[c], forkNum, item, itemsz, entry_id);
				nowCol = BufferGetBlockNumber(columns[c].buf);
				if (nowCol != colBlk[c])
				{
					colDirOff[c] = BuildDirAppend(index, &colDirs[c], forkNum, nowCol, entry_id);
					colBlk[c] = nowCol;
				}
				else
					BuildDirBump(colDirs[c].page, colDirOff[c], entry_id);

				pfree(item);
				pfree(coltup);
			}

			{
				Size		itemsz;
				char	   *item = Ivfincres2FormEntryItem(entry_id, itup, &itemsz);

				vecOff = BuildChainAddEntry(index, &vector, forkNum, item, itemsz, entry_id);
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

			memset(&ritem, 0, sizeof(ritem));
			ritem.residual = rval;
			ritem.entry_id = entry_id;
			ritem.blkno = now;
			ritem.offno = vecOff;
			ritem.tid = *tid;
			BuildChainAddEntry(index, &residual, forkNum, (char *) &ritem, resItemSize, entry_id);

			nowRes = BufferGetBlockNumber(residual.buf);
			if (nowRes != resBlk)
			{
				resDirOff = BuildResDirAppend(index, &resDir, forkNum, nowRes, entry_id, rval);
				resBlk = nowRes;
			}
			else
				BuildResDirBump(resDir.page, resDirOff, entry_id, rval);

			pfree(itup);

			pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++inserted);
			entry_id++;

			GetNextTuple(buildstate->sortstate, buildstate->vectorDesc, slot, &itup, &list);
		}

		for (int c = 0; c < includeCount; c++)
		{
			BuildChainFinish(&columns[c]);
			BuildChainFinish(&colDirs[c]);
		}
		BuildChainFinish(&vector);
		BuildChainFinish(&dir);
		BuildChainFinish(&residual);
		BuildChainFinish(&resDir);

		if (entry_id > 0)
		{
			Ivfincres2IncludeChain *chains = palloc_array_checked(Ivfincres2IncludeChain, includeCount);

			for (int c = 0; c < includeCount; c++)
			{
				chains[c].startPage = columns[c].startPage;
				chains[c].insertPage = columns[c].insertPage;
				chains[c].dirStartPage = colDirs[c].startPage;
				chains[c].dirInsertPage = colDirs[c].insertPage;
			}

			Ivfincres2WriteListV2(index, buildstate->listInfo[i], includeCount,
								 vector.startPage, vector.insertPage, dir.startPage,
								 residual.startPage, residual.insertPage, resDir.startPage,
								 entry_id, entry_id, minRes, maxRes, 1, chains, forkNum);
			pfree(chains);
		}
	}

	pfree(columns);
	pfree(colDirs);
	pfree(colBlk);
	pfree(colDirOff);
	ExecDropSingleTupleTableSlot(slot);
}

static void
InsertTuples(Relation index, Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	int			list;
	IndexTuple	itup = NULL;
	int64		inserted = 0;
	TupleTableSlot *slot;
	TupleDesc	tupdesc;

	if (buildstate->version == IVFINCRES2_VERSION_INCLUDE)
	{
		InsertTuplesV2(index, buildstate, forkNum);
		return;
	}

	slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsMinimalTuple);
	tupdesc = buildstate->tupdesc;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES2_PHASE_LOAD);
	pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_TOTAL, buildstate->indtuples);

	GetNextTuple(buildstate->sortstate, tupdesc, slot, &itup, &list);

	for (int i = 0; i < buildstate->centers->length; i++)
	{
		Buffer		buf;
		Page		page;
		GenericXLogState *state;
		BlockNumber startPage;
		BlockNumber insertPage;

		CHECK_FOR_INTERRUPTS();

		buf = Ivfincres2NewBuffer(index, forkNum);
		Ivfincres2InitRegisterPage(index, &buf, &page, &state, buildstate->version);

		startPage = BufferGetBlockNumber(buf);

		while (list == i)
		{
			Size		itemsz = MAXALIGN(IndexTupleSize(itup));

			if (PageGetFreeSpace(page) < itemsz)
				Ivfincres2AppendPage(index, &buf, &page, &state, forkNum, buildstate->version);

			if (PageAddItem(page, (Item) itup, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

			pfree(itup);

			pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++inserted);

			GetNextTuple(buildstate->sortstate, tupdesc, slot, &itup, &list);
		}

		insertPage = BufferGetBlockNumber(buf);
		Ivfincres2CommitBuffer(buf, state);
		Ivfincres2UpdateList(index, buildstate->listInfo[i], insertPage, InvalidBlockNumber, startPage, forkNum);
	}
}

static uint16
IncludeColumnBound(Form_pg_attribute att)
{
	if (att->attlen > 0)
	{
		if (att->attlen > IVFINCRES2_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincres2 index"),
					 errdetail("Fixed-length included columns must be at most %d bytes.",
							   IVFINCRES2_MAX_INCLUDE_WIDTH)));

		return (uint16) att->attlen;
	}

	if ((att->atttypid == VARCHAROID || att->atttypid == BPCHAROID) &&
		att->atttypmod >= (int32) VARHDRSZ)
	{
		int			maxlen = att->atttypmod - VARHDRSZ;

		if (maxlen > IVFINCRES2_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincres2 index"),
					 errdetail("varchar and char included columns must be at most %d characters.",
							   IVFINCRES2_MAX_INCLUDE_WIDTH)));

		return IVFINCRES2_MAX_INCLUDE_WIDTH;
	}

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("included column type is not supported for ivfincres2 index"),
			 errdetail("Included columns must be fixed-length, varchar(n), or char(n), with n at most %d.",
					   IVFINCRES2_MAX_INCLUDE_WIDTH)));

	return 0;
}

static void
CheckIncludedColumns(Ivfincres2BuildState *buildstate)
{
	IndexInfo  *indexInfo = buildstate->indexInfo;
	TupleDesc	tupdesc = buildstate->tupdesc;
	int			nkeys;
	int			natts;
	Size		listBytes;

	buildstate->includeCount = 0;
	buildstate->version = IVFINCRES2_VERSION;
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
				 errmsg("ivfincres2 indexes support only one key column")));

	if (natts <= nkeys)
		return;

	buildstate->includeCount = natts - nkeys;

	if (buildstate->includeCount > IVFINCRES2_MAX_INCLUDE_COLS)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincres2 list page"),
				 errdetail("An ivfincres2 index supports at most %d included columns.",
						   IVFINCRES2_MAX_INCLUDE_COLS)));

	for (int i = 0; i < buildstate->includeCount; i++)
		buildstate->includeWidth[i] = IncludeColumnBound(TupleDescAttr(tupdesc, i + 1));

	listBytes = Ivfincres2ListHeaderBytes(buildstate->includeCount) + buildstate->typeInfo->itemSize(buildstate->dimensions);
	if (MAXALIGN(listBytes) > Ivfincres2MaxItemSize(IVFINCRES2_VERSION_INCLUDE))
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincres2 list page"),
				 errdetail("The list item for %d dimensions and %d included columns is larger than a page.",
						   buildstate->dimensions, buildstate->includeCount)));

	buildstate->version = IVFINCRES2_VERSION_INCLUDE;
}

static void
InitBuildState(Ivfincres2BuildState *buildstate, Relation heap, Relation index, IndexInfo *indexInfo)
{
	buildstate->heap = heap;
	buildstate->index = index;
	buildstate->indexInfo = indexInfo;
	buildstate->typeInfo = Ivfincres2GetTypeInfo(index);
	buildstate->tupdesc = RelationGetDescr(index);

	buildstate->lists = Ivfincres2GetLists(index);
	buildstate->dimensions = TupleDescAttr(index->rd_att, 0)->atttypmod;

	if (TupleDescAttr(index->rd_att, 0)->atttypid == VARBITOID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("type not supported for ivfincres2 index")));

	if (buildstate->dimensions < 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("column does not have dimensions")));

	if (buildstate->dimensions > buildstate->typeInfo->maxDimensions)
	{
		char	   *hint = NULL;

		if (buildstate->dimensions <= IVFINCRES2_MAX_DIM * 2)
			hint = "Use halfvec or binary quantization.";
		else if (buildstate->dimensions <= IVFINCRES2_MAX_DIM * 32)
			hint = "Use binary quantization if possible.";

		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("%s column cannot have more than %d dimensions for ivfincres2 index", buildstate->typeInfo->typeName, buildstate->typeInfo->maxDimensions),
				 (hint != NULL ? errhint("%s", hint) : 0)));
	}

	buildstate->reltuples = 0;
	buildstate->indtuples = 0;

	buildstate->procinfo = index_getprocinfo(index, 1, IVFINCRES2_DISTANCE_PROC);
	buildstate->normprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_NORM_PROC);
	buildstate->kmeansnormprocinfo = Ivfincres2OptionalProcInfo(index, IVFINCRES2_KMEANS_NORM_PROC);
	buildstate->collation = index->rd_indcollation[0];

	if (buildstate->kmeansnormprocinfo != NULL && buildstate->dimensions == 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("dimensions must be greater than one for this opclass")));

	CheckIncludedColumns(buildstate);

	buildstate->sortdesc = CreateTemplateTupleDesc(4 + buildstate->includeCount);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 1, "list", INT4OID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 2, "tid", TIDOID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 3, "vector", TupleDescAttr(buildstate->tupdesc, 0)->atttypid, -1, 0);

	if (buildstate->includeCount > 0)
	{
		buildstate->vectorDesc = Ivfincres2OneColumnDesc(index, 1);
		buildstate->includeDescs = palloc_array_checked(TupleDesc, buildstate->includeCount);

		for (int i = 0; i < buildstate->includeCount; i++)
		{
			Form_pg_attribute att = TupleDescAttr(buildstate->tupdesc, i + 1);

			TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + i), NameStr(att->attname),
							   att->atttypid, att->atttypmod, att->attndims);
			TupleDescInitEntryCollation(buildstate->sortdesc, (AttrNumber) (4 + i), att->attcollation);
			buildstate->includeDescs[i] = Ivfincres2OneColumnDesc(index, (AttrNumber) (i + 2));
		}
	}

	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + buildstate->includeCount), "residual", FLOAT8OID, -1, 0);

#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(buildstate->sortdesc);
#endif

	buildstate->slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsVirtual);

	buildstate->memoryUsed = 0;
	buildstate->itemsize = buildstate->typeInfo->itemSize(buildstate->dimensions);

	buildstate->memoryUsed = add_size(buildstate->memoryUsed, IVFINCRES2_VECTOR_ARRAY_SIZE(buildstate->lists, buildstate->itemsize));
	Ivfincres2CheckMemoryUsage(buildstate->memoryUsed);
	buildstate->centers = Ivfincres2VectorArrayInit(buildstate->lists, buildstate->itemsize);

	buildstate->listInfo = palloc_array_checked(Ivfincres2ListInfo, buildstate->lists);

	buildstate->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
												"Ivfincres2 build temporary context",
												ALLOCSET_DEFAULT_SIZES);

	buildstate->ivfleader = NULL;
}

static void
FreeBuildState(Ivfincres2BuildState *buildstate)
{
	Ivfincres2VectorArrayFree(buildstate->centers);
	pfree(buildstate->listInfo);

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
ComputeCenters(Ivfincres2BuildState *buildstate)
{
	int			numSamples;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES2_PHASE_KMEANS);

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

	buildstate->memoryUsed = add_size(buildstate->memoryUsed, IVFINCRES2_VECTOR_ARRAY_SIZE(numSamples, buildstate->itemsize));
	Ivfincres2CheckMemoryUsage(buildstate->memoryUsed);
	buildstate->samples = Ivfincres2VectorArrayInit(numSamples, buildstate->itemsize);
	if (buildstate->heap != NULL)
	{
		Ivfincres2Bench("sample rows", SampleRows(buildstate));

		if (buildstate->samples->length < buildstate->lists)
		{
			ereport(NOTICE,
					(errmsg("ivfincres2 index created with little data"),
					 errdetail("This will cause low recall."),
					 errhint("Drop the index until the table has more data.")));
		}
	}

	Ivfincres2Bench("k-means", Ivfincres2Kmeans(buildstate->index, buildstate->samples, buildstate->centers, buildstate->dimensions, buildstate->typeInfo, buildstate->memoryUsed));

	Ivfincres2VectorArrayFree(buildstate->samples);
}

static void
CreateMetaPage(Relation index, Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Ivfincres2MetaPage metap;

	buf = Ivfincres2NewBuffer(index, forkNum);
	Ivfincres2InitRegisterPage(index, &buf, &page, &state, buildstate->version);

	metap = Ivfincres2PageGetMeta(page);
	metap->magicNumber = IVFINCRES2_MAGIC_NUMBER;
	metap->dimensions = buildstate->dimensions;
	metap->lists = buildstate->lists;

	if (buildstate->version == IVFINCRES2_VERSION_INCLUDE)
	{
		Ivfincres2MetaPageDataV2 *metap2 = (Ivfincres2MetaPageDataV2 *) PageGetContents(page);

		metap->version = IVFINCRES2_VERSION_INCLUDE;
		metap2->includeCount = buildstate->includeCount;
		memset(metap2->includeWidth, 0, sizeof(metap2->includeWidth));
		memcpy(metap2->includeWidth, buildstate->includeWidth,
			   sizeof(uint16) * buildstate->includeCount);
		((PageHeader) page)->pd_lower =
			((char *) metap2 + sizeof(Ivfincres2MetaPageDataV2)) - (char *) page;
	}
	else
	{
		metap->version = IVFINCRES2_VERSION;
		((PageHeader) page)->pd_lower =
			((char *) metap + sizeof(Ivfincres2MetaPageData)) - (char *) page;
	}

	Ivfincres2CommitBuffer(buf, state);
}

static void
CreateListPages(Relation index, Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Size		listSize;
	Ivfincres2VectorArray centers = buildstate->centers;
	int			lists = buildstate->lists;
	int			version = buildstate->version;
	int			includeCount = buildstate->includeCount;
	char	   *storage;

	if (version == IVFINCRES2_VERSION_INCLUDE)
		listSize = MAXALIGN(Ivfincres2ListHeaderBytes(includeCount) + centers->itemsize);
	else
		listSize = MAXALIGN(IVFINCRES2_LIST_SIZE(centers->itemsize));

	storage = palloc0(listSize);

	buf = Ivfincres2NewBuffer(index, forkNum);
	Ivfincres2InitRegisterPage(index, &buf, &page, &state, version);

	for (int i = 0; i < lists; i++)
	{
		OffsetNumber offno;

		memset(storage, 0, listSize);

		if (version == IVFINCRES2_VERSION_INCLUDE)
		{
			Ivfincres2ListDataV2 *list = (Ivfincres2ListDataV2 *) storage;
			Ivfincres2IncludeChain *chains = Ivfincres2ListGetChains(list);

			list->startPage = InvalidBlockNumber;
			list->insertPage = InvalidBlockNumber;
			list->dirStartPage = InvalidBlockNumber;
			list->residualStartPage = InvalidBlockNumber;
			list->residualInsertPage = InvalidBlockNumber;
			list->residualDirStartPage = InvalidBlockNumber;
			list->entry_hwm = 0;
			list->live_count = 0;
			list->min_residual = 0.0f;
			list->max_residual = 0.0f;
			list->residual_sorted = 1;

			for (int c = 0; c < includeCount; c++)
			{
				chains[c].startPage = InvalidBlockNumber;
				chains[c].insertPage = InvalidBlockNumber;
				chains[c].dirStartPage = InvalidBlockNumber;
				chains[c].dirInsertPage = InvalidBlockNumber;
			}

			memcpy(Ivfincres2ListGetCenter(list, includeCount), Ivfincres2VectorArrayGet(centers, i),
				   VARSIZE_ANY(Ivfincres2VectorArrayGet(centers, i)));
		}
		else
		{
			Ivfincres2List list = (Ivfincres2List) storage;

			list->startPage = InvalidBlockNumber;
			list->insertPage = InvalidBlockNumber;
			memcpy(&list->center, Ivfincres2VectorArrayGet(centers, i), VARSIZE_ANY(Ivfincres2VectorArrayGet(centers, i)));
		}

		if (PageGetFreeSpace(page) < listSize)
			Ivfincres2AppendPage(index, &buf, &page, &state, forkNum, version);

		offno = PageAddItem(page, (Item) storage, listSize, InvalidOffsetNumber, false, false);
		if (offno == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		buildstate->listInfo[i].blkno = BufferGetBlockNumber(buf);
		buildstate->listInfo[i].offno = offno;
	}

	Ivfincres2CommitBuffer(buf, state);

	pfree(storage);
}

static Tuplesortstate *
InitBuildSortState(TupleDesc tupdesc, int memory, SortCoordinate coordinate)
{
	AttrNumber	attNums[] = {1, (AttrNumber) tupdesc->natts};
	Oid			sortOperators[] = {Int4LessOperator, Float8LessOperator};
	Oid			sortCollations[] = {InvalidOid, InvalidOid};
	bool		nullsFirstFlags[] = {false, false};

	return tuplesort_begin_heap(tupdesc, 2, attNums, sortOperators, sortCollations, nullsFirstFlags, memory, coordinate, TUPLESORT_NONE);
}

static double
ParallelHeapScan(Ivfincres2BuildState *buildstate, bool *brokenhotchain)
{
	Ivfincres2Shared *ivfshared = buildstate->ivfleader->ivfshared;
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
Ivfincres2ParallelScanAndSort(Ivfincres2Spool *ivfspool, Ivfincres2Shared *ivfshared, Sharedsort *sharedsort, char *ivfcenters, int sortmem, bool progress)
{
	SortCoordinate coordinate;
	Ivfincres2BuildState buildstate;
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
	ivfspool->sortstate = InitBuildSortState(buildstate.sortdesc, sortmem, coordinate);
	buildstate.sortstate = ivfspool->sortstate;
	scan = table_beginscan_parallel(ivfspool->heap,
									ParallelTableScanFromIvfincres2Shared(ivfshared)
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
Ivfincres2ParallelBuildMain(dsm_segment *seg, shm_toc *toc)
{
	char	   *sharedquery;
	Ivfincres2Spool *ivfspool;
	Ivfincres2Shared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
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

	ivfshared = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRES2_SHARED, false);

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

	ivfspool = palloc0_object(Ivfincres2Spool);
	ivfspool->heap = heapRel;
	ivfspool->index = indexRel;

	sharedsort = shm_toc_lookup(toc, PARALLEL_KEY_TUPLESORT, false);
	tuplesort_attach_shared(sharedsort, seg);

	ivfcenters = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRES2_CENTERS, false);

	InstrStartParallelQuery();

	sortmem = maintenance_work_mem / ivfshared->scantuplesortstates;
	Ivfincres2ParallelScanAndSort(ivfspool, ivfshared, sharedsort, ivfcenters, sortmem, false);

	bufferusage = shm_toc_lookup(toc, PARALLEL_KEY_BUFFER_USAGE, false);
	walusage = shm_toc_lookup(toc, PARALLEL_KEY_WAL_USAGE, false);
	InstrEndParallelQuery(&bufferusage[ParallelWorkerNumber], &walusage[ParallelWorkerNumber]);

	index_close(indexRel, indexLockmode);
	table_close(heapRel, heapLockmode);
}

static void
Ivfincres2EndParallel(Ivfincres2Leader *ivfleader)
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
	return add_size(BUFFERALIGN(sizeof(Ivfincres2Shared)), table_parallelscan_estimate(heap, snapshot));
}

static void
Ivfincres2LeaderParticipateAsWorker(Ivfincres2BuildState *buildstate)
{
	Ivfincres2Leader *ivfleader = buildstate->ivfleader;
	Ivfincres2Spool *leaderworker;
	int			sortmem;

	leaderworker = palloc0_object(Ivfincres2Spool);
	leaderworker->heap = buildstate->heap;
	leaderworker->index = buildstate->index;

	sortmem = maintenance_work_mem / ivfleader->nparticipanttuplesorts;
	Ivfincres2ParallelScanAndSort(leaderworker, ivfleader->ivfshared,
								  ivfleader->sharedsort, ivfleader->ivfcenters,
								  sortmem, true);
}

static void
Ivfincres2BeginParallel(Ivfincres2BuildState *buildstate, bool isconcurrent, int request)
{
	ParallelContext *pcxt;
	int			scantuplesortstates;
	Snapshot	snapshot;
	Size		estivfshared;
	Size		estsort;
	Size		estcenters;
	Ivfincres2Shared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
	Ivfincres2Leader *ivfleader = palloc0_object(Ivfincres2Leader);
	WalUsage   *walusage;
	BufferUsage *bufferusage;
	bool		leaderparticipates = true;
	Size		querylen;

	EnterParallelMode();
	Assert(request > 0);
	pcxt = CreateParallelContext("vector", "Ivfincres2ParallelBuildMain", request);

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
	shm_toc_estimate_keys(&pcxt->estimator, 3);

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

	ivfshared = (Ivfincres2Shared *) shm_toc_allocate(pcxt->toc, estivfshared);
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
								  ParallelTableScanFromIvfincres2Shared(ivfshared),
								  snapshot);

	sharedsort = (Sharedsort *) shm_toc_allocate(pcxt->toc, estsort);
	tuplesort_initialize_shared(sharedsort, scantuplesortstates, pcxt->seg);

	ivfcenters = shm_toc_allocate(pcxt->toc, estcenters);
	memcpy(ivfcenters, buildstate->centers->items, estcenters);

	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRES2_SHARED, ivfshared);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_TUPLESORT, sharedsort);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRES2_CENTERS, ivfcenters);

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
	ivfleader->walusage = walusage;
	ivfleader->bufferusage = bufferusage;

	if (pcxt->nworkers_launched == 0)
	{
		Ivfincres2EndParallel(ivfleader);
		return;
	}

	ereport(DEBUG1, (errmsg("using %d parallel workers", pcxt->nworkers_launched)));

	buildstate->ivfleader = ivfleader;

	if (leaderparticipates)
		Ivfincres2LeaderParticipateAsWorker(buildstate);

	WaitForParallelWorkersToAttach(pcxt);
}

static void
AssignTuples(Ivfincres2BuildState *buildstate)
{
	int			parallel_workers = 0;
	SortCoordinate coordinate = NULL;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES2_PHASE_ASSIGN);

	if (buildstate->heap != NULL)
		parallel_workers = plan_create_index_workers(RelationGetRelid(buildstate->heap), RelationGetRelid(buildstate->index));

	if (parallel_workers > 0)
		Ivfincres2BeginParallel(buildstate, buildstate->indexInfo->ii_Concurrent, parallel_workers);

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
CreateEntryPages(Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	Ivfincres2Bench("assign tuples", AssignTuples(buildstate));
	Ivfincres2Bench("sort tuples", tuplesort_performsort(buildstate->sortstate));
	Ivfincres2Bench("load tuples", InsertTuples(buildstate->index, buildstate, forkNum));
	tuplesort_end(buildstate->sortstate);

	if (buildstate->ivfleader)
		Ivfincres2EndParallel(buildstate->ivfleader);
}

static void
BuildIndex(Relation heap, Relation index, IndexInfo *indexInfo,
		   Ivfincres2BuildState *buildstate, ForkNumber forkNum)
{
	InitBuildState(buildstate, heap, index, indexInfo);
	ComputeCenters(buildstate);

	CreateMetaPage(index, buildstate, forkNum);
	CreateListPages(index, buildstate, forkNum);
	CreateEntryPages(buildstate, forkNum);

	if (forkNum == INIT_FORKNUM)
		log_newpage_range(index, forkNum, 0, RelationGetNumberOfBlocksInFork(index, forkNum), true);

	FreeBuildState(buildstate);
}

IndexBuildResult *
ivfincres2build(Relation heap, Relation index, IndexInfo *indexInfo)
{
	IndexBuildResult *result;
	Ivfincres2BuildState buildstate;

	BuildIndex(heap, index, indexInfo, &buildstate, MAIN_FORKNUM);

	result = palloc_object(IndexBuildResult);
	result->heap_tuples = buildstate.reltuples;
	result->index_tuples = buildstate.indtuples;

	return result;
}

void
ivfincres2buildempty(Relation index)
{
	IndexInfo  *indexInfo = BuildIndexInfo(index);
	Ivfincres2BuildState buildstate;

	BuildIndex(NULL, index, indexInfo, &buildstate, INIT_FORKNUM);
}
