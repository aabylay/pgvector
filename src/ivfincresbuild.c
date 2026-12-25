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
#include "ivfincres.h"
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

#define PARALLEL_KEY_IVFINCRES_SHARED		UINT64CONST(0xA000000000000001)
#define PARALLEL_KEY_TUPLESORT			UINT64CONST(0xA000000000000002)
#define PARALLEL_KEY_IVFINCRES_CENTERS	UINT64CONST(0xA000000000000003)
#define PARALLEL_KEY_QUERY_TEXT			UINT64CONST(0xA000000000000004)
#define PARALLEL_KEY_WAL_USAGE			UINT64CONST(0xA000000000000005)
#define PARALLEL_KEY_BUFFER_USAGE		UINT64CONST(0xA000000000000006)

/*
 * Add sample
 */
static void
AddSample(Datum *values, IvfincresBuildState * buildstate)
{
	VectorArray samples = buildstate->samples;
	int			targsamples = samples->capacity;

	/* Detoast once for all calls */
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	/* Check dimensions match index */
	IvfincresCheckDim(buildstate->dimensions, buildstate->typeInfo, buildstate->collation, value);

	/*
	 * Check with KMEANS_NORM_PROC that the value can be normalized since
	 * spherical distance function expects unit vectors
	 */
	if (buildstate->kmeansnormprocinfo != NULL)
	{
		if (!IvfincresCheckNorm(buildstate->kmeansnormprocinfo, buildstate->collation, value))
			return;
	}

	if (samples->length < targsamples)
		VectorArrayAdd(samples, DatumGetPointer(value));
	else
	{
		if (buildstate->rowstoskip < 0)
			buildstate->rowstoskip = reservoir_get_next_S(&buildstate->rstate, buildstate->samplerows, targsamples);

		if (buildstate->rowstoskip <= 0)
		{
			int			k = (int) (targsamples * sampler_random_fract(&buildstate->rstate.randstate));

			Assert(k >= 0 && k < targsamples);
			VectorArraySet(samples, k, DatumGetPointer(value));
		}

		buildstate->rowstoskip -= 1;
	}

	/* Increment after reservoir_get_next_S */
	buildstate->samplerows += 1;
}

/*
 * Callback for sampling
 */
static void
SampleCallback(Relation index, ItemPointer tid, Datum *values,
			   bool *isnull, bool tupleIsAlive, void *state)
{
	IvfincresBuildState *buildstate = (IvfincresBuildState *) state;
	MemoryContext oldCtx;

	/* Skip nulls */
	if (isnull[0])
		return;

	/* Use memory context since detoast can allocate */
	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);

	/* Add sample */
	AddSample(values, buildstate);

	/* Reset memory context */
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

/*
 * Sample rows with same logic as ANALYZE
 */
static void
SampleRows(IvfincresBuildState * buildstate)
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

		/* Set anyvisible to false like table_index_build_scan */
		table_index_build_range_scan(buildstate->heap, buildstate->index, buildstate->indexInfo,
									 false, false, false, targblock, 1, SampleCallback, (void *) buildstate, NULL);
	}

	/* Normalize if needed */
	if (buildstate->kmeansnormprocinfo != NULL)
		IvfincresNormVectors(buildstate->typeInfo, buildstate->collation, buildstate->samples, buildstate->dimensions, buildstate->tmpCtx);
}

/*
 * Add tuple to sort
 */
static void
AddTupleToSort(ItemPointer tid, Datum *values, bool *isnull, IvfincresBuildState * buildstate)
{
	double		distance;
	double		minDistance = DBL_MAX;
	int			closestCenter = 0;
	VectorArray centers = buildstate->centers;
	TupleTableSlot *slot = buildstate->slot;

	/* Detoast once for all calls */
	Datum		value = PointerGetDatum(PG_DETOAST_DATUM(values[0]));

	/* Normalize if needed */
	if (buildstate->normprocinfo != NULL)
	{
		if (!IvfincresCheckNorm(buildstate->normprocinfo, buildstate->collation, value))
			return;

		value = IvfincresNormValue(buildstate->typeInfo, buildstate->collation, value);
	}

	/* Check dimensions match index */
	IvfincresCheckDim(buildstate->dimensions, buildstate->typeInfo, buildstate->collation, value);

	/* Find the list that minimizes the distance */
	for (int i = 0; i < centers->length; i++)
	{
		distance = DatumGetFloat8(FunctionCall2Coll(buildstate->procinfo, buildstate->collation, value, PointerGetDatum(VectorArrayGet(centers, i))));

		if (distance < minDistance)
		{
			minDistance = distance;
			closestCenter = i;
		}
	}

#ifdef IVFINCRES_KMEANS_DEBUG
	buildstate->inertia += minDistance;
	buildstate->listSums[closestCenter] += minDistance;
	buildstate->listCounts[closestCenter]++;
#endif

	/* Create a virtual tuple */
	{
		Vector	   *vec = (Vector *) DatumGetPointer(value);
		Vector	   *cvec = (Vector *) VectorArrayGet(centers, closestCenter);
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
			slot->tts_values[3 + i] = IvfincresPrepareIncludeDatum(att, values[i + 1], isnull[i + 1]);
		}

		slot->tts_isnull[3 + buildstate->includeCount] = false;
		slot->tts_values[3 + buildstate->includeCount] = Float8GetDatum(residual);

		ExecStoreVirtualTuple(slot);
	}

	/*
	 * Add tuple to sort
	 *
	 * tuplesort_puttupleslot comment: Input data is always copied; the caller
	 * need not save it.
	 */
	tuplesort_puttupleslot(buildstate->sortstate, slot);

	buildstate->indtuples++;
}

/*
 * Callback for table_index_build_scan
 */
static void
BuildCallback(Relation index, ItemPointer tid, Datum *values,
			  bool *isnull, bool tupleIsAlive, void *state)
{
	IvfincresBuildState *buildstate = (IvfincresBuildState *) state;
	MemoryContext oldCtx;

	/* Skip nulls */
	if (isnull[0])
		return;

	/* Use memory context since detoast can allocate */
	oldCtx = MemoryContextSwitchTo(buildstate->tmpCtx);

	/* Add tuple to sort */
	AddTupleToSort(tid, values, isnull, buildstate);

	/* Reset memory context */
	MemoryContextSwitchTo(oldCtx);
	MemoryContextReset(buildstate->tmpCtx);
}

/*
 * Get index tuple from sort state
 */
static inline void
GetNextTuple(Tuplesortstate *sortstate, TupleDesc tupdesc, TupleTableSlot *slot, IndexTuple *itup, int *list)
{
	if (tuplesort_gettupleslot(sortstate, true, false, slot, NULL))
	{
		Datum		value;
		bool		isnull;

		*list = DatumGetInt32(slot_getattr(slot, 1, &isnull));
		value = slot_getattr(slot, 3, &isnull);

		/* Form the index tuple */
		*itup = index_form_tuple(tupdesc, &value, &isnull);
		(*itup)->t_tid = *((ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &isnull)));
	}
	else
		*list = -1;
}

/*
 * One open page chain during a version-2 build
 */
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

	IvfincresCommitBuffer(chain->buf, chain->state);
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
		chain->buf = IvfincresNewBuffer(index, forkNum);
		IvfincresInitRegisterPage(index, &chain->buf, &chain->page, &chain->state, IVFINCRES_VERSION_INCLUDE);
		chain->startPage = chain->insertPage = BufferGetBlockNumber(chain->buf);
		chain->active = true;
		return;
	}

	if (PageGetFreeSpace(chain->page) < itemsz)
	{
		IvfincresAppendPage(index, &chain->buf, &chain->page, &chain->state, forkNum, IVFINCRES_VERSION_INCLUDE);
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

	IvfincresPageOpaqueAdd(chain->page, entry_id);
	return offno;
}

static OffsetNumber
BuildDirAppend(Relation index, BuildChain *dir, ForkNumber forkNum, BlockNumber blkno, uint32 entry_id)
{
	IvfincresVectorDirEntry ent;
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
	IvfincresVectorDirEntry *ent;

	ent = (IvfincresVectorDirEntry *) PageGetItem(page, PageGetItemId(page, offno));

	if (entry_id < ent->min_entry_id)
		ent->min_entry_id = entry_id;
	if (entry_id > ent->max_entry_id)
		ent->max_entry_id = entry_id;
	ent->live_items++;
}

/*
 * Version-2 entry pages: one item per included column, then the vector item
 */
static void
InsertTuplesV2(Relation index, IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	int			list;
	IndexTuple	itup = NULL;
	int64		inserted = 0;
	int			includeCount = buildstate->includeCount;
	TupleTableSlot *slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsMinimalTuple);
	BuildChain *columns;
	BuildChain	vector;
	BuildChain	dir;
	BuildChain	residual;
	Size		resItemSize = MAXALIGN(sizeof(IvfincresResidualItem));

	columns = palloc_array_checked(BuildChain, includeCount);

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES_PHASE_LOAD);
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
		BuildChainReset(&residual);

		while (list == i)
		{
			ItemPointer tid;
			bool		tidnull;
			bool		resnull;
			BlockNumber now;
			OffsetNumber vecOff;
			IvfincresResidualItem ritem;

			tid = (ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &tidnull));

			for (int c = 0; c < includeCount; c++)
			{
				bool		isnull;
				Datum		value = slot_getattr(slot, (AttrNumber) (4 + c), &isnull);
				IndexTuple	coltup = IvfincresFormColumnTuple(buildstate->includeDescs[c], value, isnull, tid);
				Size		itemsz;
				char	   *item = IvfincresFormEntryItem(entry_id, coltup, &itemsz);

				BuildChainAddEntry(index, &columns[c], forkNum, item, itemsz, entry_id);
				pfree(item);
				pfree(coltup);
			}

			{
				Size		itemsz;
				char	   *item = IvfincresFormEntryItem(entry_id, itup, &itemsz);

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
			ritem.residual = (float4) DatumGetFloat8(slot_getattr(slot, (AttrNumber) (4 + includeCount), &resnull));
			ritem.entry_id = entry_id;
			ritem.blkno = now;
			ritem.offno = vecOff;
			ritem.tid = *tid;
			BuildChainAddEntry(index, &residual, forkNum, (char *) &ritem, resItemSize, entry_id);

			pfree(itup);

			pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++inserted);
			entry_id++;

			GetNextTuple(buildstate->sortstate, buildstate->vectorDesc, slot, &itup, &list);
		}

		for (int c = 0; c < includeCount; c++)
			BuildChainFinish(&columns[c]);
		BuildChainFinish(&vector);
		BuildChainFinish(&dir);
		BuildChainFinish(&residual);

		if (entry_id > 0)
		{
			IvfincresIncludeChain *chains = palloc_array_checked(IvfincresIncludeChain, includeCount);

			for (int c = 0; c < includeCount; c++)
			{
				chains[c].startPage = columns[c].startPage;
				chains[c].insertPage = columns[c].insertPage;
			}

			IvfincresWriteListV2(index, buildstate->listInfo[i], includeCount,
							   vector.startPage, vector.insertPage, dir.startPage,
							   residual.startPage, residual.insertPage,
							   entry_id, entry_id, chains, forkNum);
			pfree(chains);
		}
	}

	pfree(columns);
	ExecDropSingleTupleTableSlot(slot);
}

/*
 * Create initial entry pages
 */
static void
InsertTuples(Relation index, IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	int			list;
	IndexTuple	itup = NULL;	/* silence compiler warning */
	int64		inserted = 0;
	TupleTableSlot *slot;
	TupleDesc	tupdesc;

	if (buildstate->version == IVFINCRES_VERSION_INCLUDE)
	{
		InsertTuplesV2(index, buildstate, forkNum);
		return;
	}

	slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsMinimalTuple);
	tupdesc = buildstate->tupdesc;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES_PHASE_LOAD);

	pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_TOTAL, buildstate->indtuples);

	GetNextTuple(buildstate->sortstate, tupdesc, slot, &itup, &list);

	for (int i = 0; i < buildstate->centers->length; i++)
	{
		Buffer		buf;
		Page		page;
		GenericXLogState *state;
		BlockNumber startPage;
		BlockNumber insertPage;

		/* Can take a while, so ensure we can interrupt */
		/* Needs to be called when no buffer locks are held */
		CHECK_FOR_INTERRUPTS();

		buf = IvfincresNewBuffer(index, forkNum);
		IvfincresInitRegisterPage(index, &buf, &page, &state, buildstate->version);

		startPage = BufferGetBlockNumber(buf);

		/* Get all tuples for list */
		while (list == i)
		{
			/* Check for free space */
			Size		itemsz = MAXALIGN(IndexTupleSize(itup));

			if (PageGetFreeSpace(page) < itemsz)
				IvfincresAppendPage(index, &buf, &page, &state, forkNum, buildstate->version);

			/* Add the item */
			if (PageAddItem(page, (Item) itup, itemsz, InvalidOffsetNumber, false, false) == InvalidOffsetNumber)
				elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

			pfree(itup);

			pgstat_progress_update_param(PROGRESS_CREATEIDX_TUPLES_DONE, ++inserted);

			GetNextTuple(buildstate->sortstate, tupdesc, slot, &itup, &list);
		}

		insertPage = BufferGetBlockNumber(buf);

		IvfincresCommitBuffer(buf, state);

		/* Set the start and insert pages */
		IvfincresUpdateList(index, buildstate->listInfo[i], insertPage, InvalidBlockNumber, startPage, forkNum);
	}
}

/*
 * Acceptance bound for one included column, or an error if the type cannot
 * live in a column chain
 */
static uint16
IncludeColumnBound(Form_pg_attribute att)
{
	if (att->attlen > 0)
	{
		if (att->attlen > IVFINCRES_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincres index"),
					 errdetail("Fixed-length included columns must be at most %d bytes.",
							   IVFINCRES_MAX_INCLUDE_WIDTH)));

		return (uint16) att->attlen;
	}

	if ((att->atttypid == VARCHAROID || att->atttypid == BPCHAROID) &&
		att->atttypmod >= (int32) VARHDRSZ)
	{
		int			maxlen = att->atttypmod - VARHDRSZ;

		if (maxlen > IVFINCRES_MAX_INCLUDE_WIDTH)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("included column type is not supported for ivfincres index"),
					 errdetail("varchar and char included columns must be at most %d characters.",
							   IVFINCRES_MAX_INCLUDE_WIDTH)));

		return IVFINCRES_MAX_INCLUDE_WIDTH;
	}

	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("included column type is not supported for ivfincres index"),
			 errdetail("Included columns must be fixed-length, varchar(n), or char(n), with n at most %d.",
					   IVFINCRES_MAX_INCLUDE_WIDTH)));

	return 0;
}

/*
 * Version-2 indexes are exactly the ones with included columns
 */
static void
CheckIncludedColumns(IvfincresBuildState * buildstate)
{
	IndexInfo  *indexInfo = buildstate->indexInfo;
	TupleDesc	tupdesc = buildstate->tupdesc;
	int			nkeys;
	int			natts;
	Size		listBytes;

	buildstate->includeCount = 0;
	buildstate->version = IVFINCRES_VERSION;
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
				 errmsg("ivfincres indexes support only one key column")));

	if (natts <= nkeys)
		return;

	buildstate->includeCount = natts - nkeys;

	if (buildstate->includeCount > IVFINCRES_MAX_INCLUDE_COLS)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincres list page"),
				 errdetail("An ivfincres index supports at most %d included columns.",
						   IVFINCRES_MAX_INCLUDE_COLS)));

	for (int i = 0; i < buildstate->includeCount; i++)
		buildstate->includeWidth[i] = IncludeColumnBound(TupleDescAttr(tupdesc, i + 1));

	listBytes = IvfincresListHeaderBytes(buildstate->includeCount) + buildstate->typeInfo->itemSize(buildstate->dimensions);
	if (MAXALIGN(listBytes) > IvfincresMaxItemSize(IVFINCRES_VERSION_INCLUDE))
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("included columns do not fit on an ivfincres list page"),
				 errdetail("The list item for %d dimensions and %d included columns is larger than a page.",
						   buildstate->dimensions, buildstate->includeCount)));

	buildstate->version = IVFINCRES_VERSION_INCLUDE;
}

/*
 * Initialize the build state
 */
static void
InitBuildState(IvfincresBuildState * buildstate, Relation heap, Relation index, IndexInfo *indexInfo)
{
	buildstate->heap = heap;
	buildstate->index = index;
	buildstate->indexInfo = indexInfo;
	buildstate->typeInfo = IvfincresGetTypeInfo(index);
	buildstate->tupdesc = RelationGetDescr(index);

	buildstate->lists = IvfincresGetLists(index);
	buildstate->dimensions = TupleDescAttr(index->rd_att, 0)->atttypmod;

	/* Disallow varbit since require fixed dimensions */
	if (TupleDescAttr(index->rd_att, 0)->atttypid == VARBITOID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("type not supported for ivfincres index")));

	/* Require column to have dimensions to be indexed */
	if (buildstate->dimensions < 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("column does not have dimensions")));

	if (buildstate->dimensions > buildstate->typeInfo->maxDimensions)
	{
		char	   *hint = NULL;

		if (buildstate->dimensions <= IVFINCRES_MAX_DIM * 2)
			hint = "Use halfvec or binary quantization.";
		else if (buildstate->dimensions <= IVFINCRES_MAX_DIM * 32)
			hint = "Use binary quantization if possible.";

		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("%s column cannot have more than %d dimensions for ivfincres index", buildstate->typeInfo->typeName, buildstate->typeInfo->maxDimensions),
				 (hint != NULL ? errhint("%s", hint) : 0)));
	}

	buildstate->reltuples = 0;
	buildstate->indtuples = 0;

	/* Get support functions */
	buildstate->procinfo = index_getprocinfo(index, 1, IVFINCRES_DISTANCE_PROC);
	buildstate->normprocinfo = IvfincresOptionalProcInfo(index, IVFINCRES_NORM_PROC);
	buildstate->kmeansnormprocinfo = IvfincresOptionalProcInfo(index, IVFINCRES_KMEANS_NORM_PROC);
	buildstate->collation = index->rd_indcollation[0];

	/* Require more than one dimension for spherical k-means */
	if (buildstate->kmeansnormprocinfo != NULL && buildstate->dimensions == 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("dimensions must be greater than one for this opclass")));

	CheckIncludedColumns(buildstate);

	/* Create tuple description for sorting */
	buildstate->sortdesc = CreateTemplateTupleDesc(4 + buildstate->includeCount);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 1, "list", INT4OID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 2, "tid", TIDOID, -1, 0);
	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) 3, "vector", TupleDescAttr(buildstate->tupdesc, 0)->atttypid, -1, 0);

	if (buildstate->includeCount > 0)
	{
		buildstate->vectorDesc = IvfincresOneColumnDesc(index, 1);
		buildstate->includeDescs = palloc_array_checked(TupleDesc, buildstate->includeCount);

		for (int i = 0; i < buildstate->includeCount; i++)
		{
			Form_pg_attribute att = TupleDescAttr(buildstate->tupdesc, i + 1);

			TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + i), NameStr(att->attname),
							   att->atttypid, att->atttypmod, att->attndims);
			TupleDescInitEntryCollation(buildstate->sortdesc, (AttrNumber) (4 + i), att->attcollation);
			buildstate->includeDescs[i] = IvfincresOneColumnDesc(index, (AttrNumber) (i + 2));
		}
	}

	TupleDescInitEntry(buildstate->sortdesc, (AttrNumber) (4 + buildstate->includeCount), "residual", FLOAT8OID, -1, 0);

#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(buildstate->sortdesc);
#endif

	buildstate->slot = MakeSingleTupleTableSlot(buildstate->sortdesc, &TTSOpsVirtual);

	buildstate->memoryUsed = 0;
	buildstate->itemsize = buildstate->typeInfo->itemSize(buildstate->dimensions);

	buildstate->memoryUsed = add_size(buildstate->memoryUsed, VECTOR_ARRAY_SIZE(buildstate->lists, buildstate->itemsize));
	IvfincresCheckMemoryUsage(buildstate->memoryUsed);
	buildstate->centers = IvfincresVectorArrayInit(buildstate->lists, buildstate->itemsize);

	/* TODO Move allocation to page creation */
	buildstate->listInfo = palloc_array_checked(ListInfo, buildstate->lists);

	buildstate->tmpCtx = AllocSetContextCreate(CurrentMemoryContext,
											   "Ivfincres build temporary context",
											   ALLOCSET_DEFAULT_SIZES);

#ifdef IVFINCRES_KMEANS_DEBUG
	buildstate->inertia = 0;
	buildstate->listSums = palloc0_array_checked(double, buildstate->lists);
	buildstate->listCounts = palloc0_array_checked(int, buildstate->lists);
#endif

	buildstate->ivfleader = NULL;
}

/*
 * Free resources
 */
static void
FreeBuildState(IvfincresBuildState * buildstate)
{
	IvfincresVectorArrayFree(buildstate->centers);
	pfree(buildstate->listInfo);

	if (buildstate->vectorDesc != NULL)
		FreeTupleDesc(buildstate->vectorDesc);

	if (buildstate->includeDescs != NULL)
	{
		for (int i = 0; i < buildstate->includeCount; i++)
			FreeTupleDesc(buildstate->includeDescs[i]);
		pfree(buildstate->includeDescs);
	}

#ifdef IVFINCRES_KMEANS_DEBUG
	pfree(buildstate->listSums);
	pfree(buildstate->listCounts);
#endif

	MemoryContextDelete(buildstate->tmpCtx);
}

/*
 * Compute centers
 */
static void
ComputeCenters(IvfincresBuildState * buildstate)
{
	int			numSamples;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES_PHASE_KMEANS);

	/* Skip samples for unlogged table */
	if (buildstate->heap == NULL)
		numSamples = 1;
	else
	{
		int64		maxTuples = (int64) RelationGetNumberOfBlocks(buildstate->heap) * MaxHeapTuplesPerPage;

		/* Target 50 samples per list, with at least 10000 samples */
		/* The number of samples has a large effect on index build time */
		numSamples = buildstate->lists * 50;
		if (numSamples < 10000)
			numSamples = 10000;

		/* Save memory since will not have more than max tuples */
		numSamples = Max(Min(numSamples, maxTuples), 1);
	}

	/* Sample rows */
	buildstate->memoryUsed = add_size(buildstate->memoryUsed, VECTOR_ARRAY_SIZE(numSamples, buildstate->itemsize));
	IvfincresCheckMemoryUsage(buildstate->memoryUsed);
	buildstate->samples = IvfincresVectorArrayInit(numSamples, buildstate->itemsize);
	if (buildstate->heap != NULL)
	{
		IvfincresBench("sample rows", SampleRows(buildstate));

		if (buildstate->samples->length < buildstate->lists)
		{
			ereport(NOTICE,
					(errmsg("ivfincres index created with little data"),
					 errdetail("This will cause low recall."),
					 errhint("Drop the index until the table has more data.")));
		}
	}

	/* Calculate centers */
	IvfincresBench("k-means", IvfincresKmeans(buildstate->index, buildstate->samples, buildstate->centers, buildstate->dimensions, buildstate->typeInfo, buildstate->memoryUsed));

	/* Free samples before we allocate more memory */
	IvfincresVectorArrayFree(buildstate->samples);
}

/*
 * Create the metapage
 */
static void
CreateMetaPage(Relation index, IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	IvfincresMetaPage metap;

	buf = IvfincresNewBuffer(index, forkNum);
	IvfincresInitRegisterPage(index, &buf, &page, &state, buildstate->version);

	/* Set metapage data */
	metap = IvfincresPageGetMeta(page);
	metap->magicNumber = IVFINCRES_MAGIC_NUMBER;
	metap->dimensions = buildstate->dimensions;
	metap->lists = buildstate->lists;

	if (buildstate->version == IVFINCRES_VERSION_INCLUDE)
	{
		IvfincresMetaPageDataV2 *metap2 = (IvfincresMetaPageDataV2 *) PageGetContents(page);

		metap->version = IVFINCRES_VERSION_INCLUDE;
		metap2->includeCount = buildstate->includeCount;
		memset(metap2->includeWidth, 0, sizeof(metap2->includeWidth));
		memcpy(metap2->includeWidth, buildstate->includeWidth,
			   sizeof(uint16) * buildstate->includeCount);
		((PageHeader) page)->pd_lower =
			((char *) metap2 + sizeof(IvfincresMetaPageDataV2)) - (char *) page;
	}
	else
	{
		metap->version = IVFINCRES_VERSION;
		((PageHeader) page)->pd_lower =
			((char *) metap + sizeof(IvfincresMetaPageData)) - (char *) page;
	}

	IvfincresCommitBuffer(buf, state);
}

/*
 * Create list pages
 */
static void
CreateListPages(Relation index, IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	Buffer		buf;
	Page		page;
	GenericXLogState *state;
	Size		listSize;
	VectorArray centers = buildstate->centers;
	int			lists = buildstate->lists;
	int			version = buildstate->version;
	int			includeCount = buildstate->includeCount;
	char	   *storage;

	if (version == IVFINCRES_VERSION_INCLUDE)
		listSize = MAXALIGN(IvfincresListHeaderBytes(includeCount) + centers->itemsize);
	else
		listSize = MAXALIGN(IVFINCRES_LIST_SIZE(centers->itemsize));

	storage = palloc0(listSize);

	buf = IvfincresNewBuffer(index, forkNum);
	IvfincresInitRegisterPage(index, &buf, &page, &state, version);

	for (int i = 0; i < lists; i++)
	{
		OffsetNumber offno;

		/* Zero memory for each list */
		memset(storage, 0, listSize);

		if (version == IVFINCRES_VERSION_INCLUDE)
		{
			IvfincresListDataV2 *list = (IvfincresListDataV2 *) storage;
			IvfincresIncludeChain *chains = IvfincresListGetChains(list);

			list->startPage = InvalidBlockNumber;
			list->insertPage = InvalidBlockNumber;
			list->dirStartPage = InvalidBlockNumber;
			list->residualStartPage = InvalidBlockNumber;
			list->residualInsertPage = InvalidBlockNumber;
			list->entry_hwm = 0;
			list->live_count = 0;

			for (int c = 0; c < includeCount; c++)
			{
				chains[c].startPage = InvalidBlockNumber;
				chains[c].insertPage = InvalidBlockNumber;
			}

			memcpy(IvfincresListGetCenter(list, includeCount), VectorArrayGet(centers, i),
				   VARSIZE_ANY(VectorArrayGet(centers, i)));
		}
		else
		{
			IvfincresList list = (IvfincresList) storage;

			list->startPage = InvalidBlockNumber;
			list->insertPage = InvalidBlockNumber;
			memcpy(&list->center, VectorArrayGet(centers, i), VARSIZE_ANY(VectorArrayGet(centers, i)));
		}

		/* Ensure free space */
		if (PageGetFreeSpace(page) < listSize)
			IvfincresAppendPage(index, &buf, &page, &state, forkNum, version);

		/* Add the item */
		offno = PageAddItem(page, (Item) storage, listSize, InvalidOffsetNumber, false, false);
		if (offno == InvalidOffsetNumber)
			elog(ERROR, "failed to add index item to \"%s\"", RelationGetRelationName(index));

		/* Save location info */
		buildstate->listInfo[i].blkno = BufferGetBlockNumber(buf);
		buildstate->listInfo[i].offno = offno;
	}

	IvfincresCommitBuffer(buf, state);

	pfree(storage);
}

#ifdef IVFINCRES_KMEANS_DEBUG
/*
 * Print k-means metrics
 */
static void
PrintKmeansMetrics(IvfincresBuildState * buildstate)
{
	elog(INFO, "inertia: %.3e", buildstate->inertia);

	/* Calculate Davies-Bouldin index */
	if (buildstate->lists > 1 && !buildstate->ivfleader)
	{
		double		db = 0.0;

		/* Calculate average distance */
		for (int i = 0; i < buildstate->lists; i++)
		{
			if (buildstate->listCounts[i] > 0)
				buildstate->listSums[i] /= buildstate->listCounts[i];
		}

		for (int i = 0; i < buildstate->lists; i++)
		{
			double		max = 0.0;
			double		distance;

			for (int j = 0; j < buildstate->lists; j++)
			{
				if (j == i)
					continue;

				distance = DatumGetFloat8(FunctionCall2Coll(buildstate->procinfo, buildstate->collation, PointerGetDatum(VectorArrayGet(buildstate->centers, i)), PointerGetDatum(VectorArrayGet(buildstate->centers, j))));
				distance = (buildstate->listSums[i] + buildstate->listSums[j]) / distance;

				if (distance > max)
					max = distance;
			}
			db += max;
		}
		db /= buildstate->lists;
		elog(INFO, "davies-bouldin: %.3f", db);
	}
}
#endif

/*
 * Initialize build sort state
 */
static Tuplesortstate *
InitBuildSortState(TupleDesc tupdesc, int memory, SortCoordinate coordinate)
{
	AttrNumber	attNums[] = {1, (AttrNumber) tupdesc->natts};
	Oid			sortOperators[] = {Int4LessOperator, Float8LessOperator};
	Oid			sortCollations[] = {InvalidOid, InvalidOid};
	bool		nullsFirstFlags[] = {false, false};

	return tuplesort_begin_heap(tupdesc, 2, attNums, sortOperators, sortCollations, nullsFirstFlags, memory, coordinate, TUPLESORT_NONE);
}

/*
 * Within leader, wait for end of heap scan
 */
static double
ParallelHeapScan(IvfincresBuildState * buildstate, bool *brokenhotchain)
{
	IvfincresShared *ivfshared = buildstate->ivfleader->ivfshared;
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
#ifdef IVFINCRES_KMEANS_DEBUG
			buildstate->inertia = ivfshared->inertia;
#endif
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

/*
 * Perform a worker's portion of a parallel sort
 */
static void
IvfincresParallelScanAndSort(IvfincresSpool * ivfspool, IvfincresShared * ivfshared, Sharedsort *sharedsort, char *ivfcenters, int sortmem, bool progress)
{
	SortCoordinate coordinate;
	IvfincresBuildState buildstate;
	TableScanDesc scan;
	double		reltuples;
	IndexInfo  *indexInfo;

	/* Initialize local tuplesort coordination state */
	coordinate = palloc0_object(SortCoordinateData);
	coordinate->isWorker = true;
	coordinate->nParticipants = -1;
	coordinate->sharedsort = sharedsort;

	/* Join parallel scan */
	indexInfo = BuildIndexInfo(ivfspool->index);
	indexInfo->ii_Concurrent = ivfshared->isconcurrent;
	InitBuildState(&buildstate, ivfspool->heap, ivfspool->index, indexInfo);
	memcpy(buildstate.centers->items, ivfcenters, mul_size(buildstate.centers->itemsize, buildstate.centers->capacity));
	buildstate.centers->length = buildstate.centers->capacity;
	ivfspool->sortstate = InitBuildSortState(buildstate.sortdesc, sortmem, coordinate);
	buildstate.sortstate = ivfspool->sortstate;
	scan = table_beginscan_parallel(ivfspool->heap,
									ParallelTableScanFromIvfincresShared(ivfshared)
#if PG_VERSION_NUM >= 190000
									,SO_NONE
#endif
		);
	reltuples = table_index_build_scan(ivfspool->heap, ivfspool->index, indexInfo,
									   true, progress, BuildCallback,
									   (void *) &buildstate, scan);

	/* Execute this worker's part of the sort */
	tuplesort_performsort(ivfspool->sortstate);

	/* Record statistics */
	SpinLockAcquire(&ivfshared->mutex);
	ivfshared->nparticipantsdone++;
	ivfshared->reltuples += reltuples;
	ivfshared->indtuples += buildstate.indtuples;
	if (indexInfo->ii_BrokenHotChain)
		ivfshared->brokenhotchain = true;
#ifdef IVFINCRES_KMEANS_DEBUG
	ivfshared->inertia += buildstate.inertia;
#endif
	SpinLockRelease(&ivfshared->mutex);

	/* Log statistics */
	if (progress)
		ereport(DEBUG1, (errmsg("leader processed " INT64_FORMAT " tuples", (int64) reltuples)));
	else
		ereport(DEBUG1, (errmsg("worker processed " INT64_FORMAT " tuples", (int64) reltuples)));

	/* Notify leader */
	ConditionVariableSignal(&ivfshared->workersdonecv);

	/* We can end tuplesorts immediately */
	tuplesort_end(ivfspool->sortstate);

	FreeBuildState(&buildstate);
}

/*
 * Perform work within a launched parallel process
 */
void
IvfincresParallelBuildMain(dsm_segment *seg, shm_toc *toc)
{
	char	   *sharedquery;
	IvfincresSpool *ivfspool;
	IvfincresShared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
	Relation	heapRel;
	Relation	indexRel;
	LOCKMODE	heapLockmode;
	LOCKMODE	indexLockmode;
	int			sortmem;
	WalUsage   *walusage;
	BufferUsage *bufferusage;

	/* Set debug_query_string for individual workers first */
	sharedquery = shm_toc_lookup(toc, PARALLEL_KEY_QUERY_TEXT, true);
	debug_query_string = sharedquery;

	/* Report the query string from leader */
	pgstat_report_activity(STATE_RUNNING, debug_query_string);

	/* Look up shared state */
	ivfshared = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRES_SHARED, false);

	/* Open relations using lock modes known to be obtained by index.c */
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

	/* Track query ID */
	pgstat_report_query_id(ivfshared->queryid, false);

	/* Open relations within worker */
	heapRel = table_open(ivfshared->heaprelid, heapLockmode);
	indexRel = index_open(ivfshared->indexrelid, indexLockmode);

	/* Initialize worker's own spool */
	ivfspool = palloc0_object(IvfincresSpool);
	ivfspool->heap = heapRel;
	ivfspool->index = indexRel;

	/* Look up shared state private to tuplesort.c */
	sharedsort = shm_toc_lookup(toc, PARALLEL_KEY_TUPLESORT, false);
	tuplesort_attach_shared(sharedsort, seg);

	ivfcenters = shm_toc_lookup(toc, PARALLEL_KEY_IVFINCRES_CENTERS, false);

	/* Prepare to track buffer usage during parallel execution */
	InstrStartParallelQuery();

	/* Perform sorting */
	sortmem = maintenance_work_mem / ivfshared->scantuplesortstates;
	IvfincresParallelScanAndSort(ivfspool, ivfshared, sharedsort, ivfcenters, sortmem, false);

	/* Report WAL/buffer usage during parallel execution */
	bufferusage = shm_toc_lookup(toc, PARALLEL_KEY_BUFFER_USAGE, false);
	walusage = shm_toc_lookup(toc, PARALLEL_KEY_WAL_USAGE, false);
	InstrEndParallelQuery(&bufferusage[ParallelWorkerNumber], &walusage[ParallelWorkerNumber]);

	/* Close relations within worker */
	index_close(indexRel, indexLockmode);
	table_close(heapRel, heapLockmode);
}

/*
 * End parallel build
 */
static void
IvfincresEndParallel(IvfincresLeader * ivfleader)
{
	/* Shutdown worker processes */
	WaitForParallelWorkersToFinish(ivfleader->pcxt);

	/* Accumulate WAL/buffer usage */
	for (int i = 0; i < ivfleader->pcxt->nworkers_launched; i++)
		InstrAccumParallelQuery(&ivfleader->bufferusage[i], &ivfleader->walusage[i]);

	/* Free last reference to MVCC snapshot, if one was used */
	if (IsMVCCSnapshot(ivfleader->snapshot))
		UnregisterSnapshot(ivfleader->snapshot);
	DestroyParallelContext(ivfleader->pcxt);
	ExitParallelMode();
}

/*
 * Return size of shared memory required for parallel index build
 */
static Size
ParallelEstimateShared(Relation heap, Snapshot snapshot)
{
	return add_size(BUFFERALIGN(sizeof(IvfincresShared)), table_parallelscan_estimate(heap, snapshot));
}

/*
 * Within leader, participate as a parallel worker
 */
static void
IvfincresLeaderParticipateAsWorker(IvfincresBuildState * buildstate)
{
	IvfincresLeader *ivfleader = buildstate->ivfleader;
	IvfincresSpool *leaderworker;
	int			sortmem;

	/* Allocate memory and initialize private spool */
	leaderworker = palloc0_object(IvfincresSpool);
	leaderworker->heap = buildstate->heap;
	leaderworker->index = buildstate->index;

	/* Perform work common to all participants */
	sortmem = maintenance_work_mem / ivfleader->nparticipanttuplesorts;
	IvfincresParallelScanAndSort(leaderworker, ivfleader->ivfshared,
							   ivfleader->sharedsort, ivfleader->ivfcenters,
							   sortmem, true);
}

/*
 * Begin parallel build
 */
static void
IvfincresBeginParallel(IvfincresBuildState * buildstate, bool isconcurrent, int request)
{
	ParallelContext *pcxt;
	int			scantuplesortstates;
	Snapshot	snapshot;
	Size		estivfshared;
	Size		estsort;
	Size		estcenters;
	IvfincresShared *ivfshared;
	Sharedsort *sharedsort;
	char	   *ivfcenters;
	IvfincresLeader *ivfleader = palloc0_object(IvfincresLeader);
	WalUsage   *walusage;
	BufferUsage *bufferusage;
	bool		leaderparticipates = true;
	Size		querylen;

#ifdef DISABLE_LEADER_PARTICIPATION
	leaderparticipates = false;
#endif

	/* Enter parallel mode and create context */
	EnterParallelMode();
	Assert(request > 0);
	pcxt = CreateParallelContext("vector", "IvfincresParallelBuildMain", request);

	scantuplesortstates = leaderparticipates ? request + 1 : request;

	/* Get snapshot for table scan */
	if (!isconcurrent)
		snapshot = SnapshotAny;
	else
		snapshot = RegisterSnapshot(GetTransactionSnapshot());

	/* Estimate size of workspaces */
	estivfshared = ParallelEstimateShared(buildstate->heap, snapshot);
	shm_toc_estimate_chunk(&pcxt->estimator, estivfshared);
	estsort = tuplesort_estimate_shared(scantuplesortstates);
	shm_toc_estimate_chunk(&pcxt->estimator, estsort);
	estcenters = mul_size(buildstate->centers->itemsize, buildstate->centers->capacity);
	shm_toc_estimate_chunk(&pcxt->estimator, estcenters);
	shm_toc_estimate_keys(&pcxt->estimator, 3);

	/* Estimate space for WalUsage and BufferUsage */
	shm_toc_estimate_chunk(&pcxt->estimator, mul_size(sizeof(WalUsage), pcxt->nworkers));
	shm_toc_estimate_keys(&pcxt->estimator, 1);
	shm_toc_estimate_chunk(&pcxt->estimator, mul_size(sizeof(BufferUsage), pcxt->nworkers));
	shm_toc_estimate_keys(&pcxt->estimator, 1);

	/* Finally, estimate PARALLEL_KEY_QUERY_TEXT space */
	if (debug_query_string)
	{
		querylen = strlen(debug_query_string);
		shm_toc_estimate_chunk(&pcxt->estimator, querylen + 1);
		shm_toc_estimate_keys(&pcxt->estimator, 1);
	}
	else
		querylen = 0;			/* keep compiler quiet */

	/* Everyone's had a chance to ask for space, so now create the DSM */
	InitializeParallelDSM(pcxt);

	/* If no DSM segment was available, back out (do serial build) */
	if (pcxt->seg == NULL)
	{
		if (IsMVCCSnapshot(snapshot))
			UnregisterSnapshot(snapshot);
		DestroyParallelContext(pcxt);
		ExitParallelMode();
		return;
	}

	/* Store shared build state, for which we reserved space */
	ivfshared = (IvfincresShared *) shm_toc_allocate(pcxt->toc, estivfshared);
	/* Initialize immutable state */
	ivfshared->heaprelid = RelationGetRelid(buildstate->heap);
	ivfshared->indexrelid = RelationGetRelid(buildstate->index);
	ivfshared->isconcurrent = isconcurrent;
	ivfshared->scantuplesortstates = scantuplesortstates;
	ivfshared->queryid = pgstat_get_my_query_id();
	ConditionVariableInit(&ivfshared->workersdonecv);
	SpinLockInit(&ivfshared->mutex);
	/* Initialize mutable state */
	ivfshared->nparticipantsdone = 0;
	ivfshared->reltuples = 0;
	ivfshared->indtuples = 0;
	ivfshared->brokenhotchain = false;
#ifdef IVFINCRES_KMEANS_DEBUG
	ivfshared->inertia = 0;
#endif
	table_parallelscan_initialize(buildstate->heap,
								  ParallelTableScanFromIvfincresShared(ivfshared),
								  snapshot);

	/* Store shared tuplesort-private state, for which we reserved space */
	sharedsort = (Sharedsort *) shm_toc_allocate(pcxt->toc, estsort);
	tuplesort_initialize_shared(sharedsort, scantuplesortstates,
								pcxt->seg);

	ivfcenters = shm_toc_allocate(pcxt->toc, estcenters);
	memcpy(ivfcenters, buildstate->centers->items, estcenters);

	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRES_SHARED, ivfshared);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_TUPLESORT, sharedsort);
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_IVFINCRES_CENTERS, ivfcenters);

	/* Store query string for workers */
	if (debug_query_string)
	{
		char	   *sharedquery;

		sharedquery = (char *) shm_toc_allocate(pcxt->toc, querylen + 1);
		memcpy(sharedquery, debug_query_string, querylen + 1);
		shm_toc_insert(pcxt->toc, PARALLEL_KEY_QUERY_TEXT, sharedquery);
	}

	/* Allocate space for each worker's WalUsage and BufferUsage */
	walusage = shm_toc_allocate(pcxt->toc, mul_size(sizeof(WalUsage), pcxt->nworkers));
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_WAL_USAGE, walusage);
	bufferusage = shm_toc_allocate(pcxt->toc, mul_size(sizeof(BufferUsage), pcxt->nworkers));
	shm_toc_insert(pcxt->toc, PARALLEL_KEY_BUFFER_USAGE, bufferusage);

	/* Launch workers, saving status for leader/caller */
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

	/* If no workers were successfully launched, back out (do serial build) */
	if (pcxt->nworkers_launched == 0)
	{
		IvfincresEndParallel(ivfleader);
		return;
	}

	/* Log participants */
	ereport(DEBUG1, (errmsg("using %d parallel workers", pcxt->nworkers_launched)));

	/* Save leader state now that it's clear build will be parallel */
	buildstate->ivfleader = ivfleader;

	/* Join heap scan ourselves */
	if (leaderparticipates)
		IvfincresLeaderParticipateAsWorker(buildstate);

	/* Wait for all launched workers */
	WaitForParallelWorkersToAttach(pcxt);
}

/*
 * Scan table for tuples to index
 */
static void
AssignTuples(IvfincresBuildState * buildstate)
{
	int			parallel_workers = 0;
	SortCoordinate coordinate = NULL;

	pgstat_progress_update_param(PROGRESS_CREATEIDX_SUBPHASE, PROGRESS_IVFINCRES_PHASE_ASSIGN);

	/* Calculate parallel workers */
	if (buildstate->heap != NULL)
		parallel_workers = plan_create_index_workers(RelationGetRelid(buildstate->heap), RelationGetRelid(buildstate->index));

	/* Attempt to launch parallel worker scan when required */
	if (parallel_workers > 0)
		IvfincresBeginParallel(buildstate, buildstate->indexInfo->ii_Concurrent, parallel_workers);

	/* Set up coordination state if at least one worker launched */
	if (buildstate->ivfleader)
	{
		coordinate = palloc0_object(SortCoordinateData);
		coordinate->isWorker = false;
		coordinate->nParticipants = buildstate->ivfleader->nparticipanttuplesorts;
		coordinate->sharedsort = buildstate->ivfleader->sharedsort;
	}

	/* Begin serial/leader tuplesort */
	buildstate->sortstate = InitBuildSortState(buildstate->sortdesc, maintenance_work_mem, coordinate);

	/* Add tuples to sort */
	if (buildstate->heap != NULL)
	{
		if (buildstate->ivfleader)
			buildstate->reltuples = ParallelHeapScan(buildstate, &buildstate->indexInfo->ii_BrokenHotChain);
		else
			buildstate->reltuples = table_index_build_scan(buildstate->heap, buildstate->index, buildstate->indexInfo,
														   true, true, BuildCallback, (void *) buildstate, NULL);

#ifdef IVFINCRES_KMEANS_DEBUG
		PrintKmeansMetrics(buildstate);
#endif
	}
}

/*
 * Create entry pages
 */
static void
CreateEntryPages(IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	/* Assign */
	IvfincresBench("assign tuples", AssignTuples(buildstate));

	/* Sort */
	IvfincresBench("sort tuples", tuplesort_performsort(buildstate->sortstate));

	/* Load (includes single-pass residual chains sorted by residual) */
	IvfincresBench("load tuples", InsertTuples(buildstate->index, buildstate, forkNum));

	/* End sort */
	tuplesort_end(buildstate->sortstate);

	/* End parallel build */
	if (buildstate->ivfleader)
		IvfincresEndParallel(buildstate->ivfleader);
}

/*
 * Build the index
 */
static void
BuildIndex(Relation heap, Relation index, IndexInfo *indexInfo,
		   IvfincresBuildState * buildstate, ForkNumber forkNum)
{
	InitBuildState(buildstate, heap, index, indexInfo);

	ComputeCenters(buildstate);

	/* Create pages */
	CreateMetaPage(index, buildstate, forkNum);
	CreateListPages(index, buildstate, forkNum);
	CreateEntryPages(buildstate, forkNum);

	/* Write WAL for initialization fork since GenericXLog functions do not */
	if (forkNum == INIT_FORKNUM)
		log_newpage_range(index, forkNum, 0, RelationGetNumberOfBlocksInFork(index, forkNum), true);

	FreeBuildState(buildstate);
}

/*
 * Build the index for a logged table
 */
IndexBuildResult *
ivfincresbuild(Relation heap, Relation index, IndexInfo *indexInfo)
{
	IndexBuildResult *result;
	IvfincresBuildState buildstate;

#ifdef IVFINCRES_BENCH
	pg_prng_seed(&pg_global_prng_state, 42);
#endif

	BuildIndex(heap, index, indexInfo, &buildstate, MAIN_FORKNUM);

	result = palloc_object(IndexBuildResult);
	result->heap_tuples = buildstate.reltuples;
	result->index_tuples = buildstate.indtuples;

	return result;
}

/*
 * Build the index for an unlogged table
 */
void
ivfincresbuildempty(Relation index)
{
	IndexInfo  *indexInfo = BuildIndexInfo(index);
	IvfincresBuildState buildstate;

	BuildIndex(NULL, index, indexInfo, &buildstate, INIT_FORKNUM);
}
