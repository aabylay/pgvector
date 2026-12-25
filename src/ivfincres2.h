#ifndef IVFINCRES2_H
#define IVFINCRES2_H

#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/parallel.h"
#include "access/tableam.h"
#include "common/pg_prng.h"
#include "lib/pairingheap.h"
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "port.h"				/* for random() */
#include "storage/bufmgr.h"
#include "storage/condition_variable.h"
#include "utils/sampling.h"
#include "utils/tuplesort.h"
#include "ivfincres2prefilter.h"
#include "vector.h"

#if PG_VERSION_NUM >= 170000
#define IVFINCRES2_USE_READ_STREAM
#endif

#ifdef IVFINCRES2_USE_READ_STREAM
#include "storage/read_stream.h"
#endif

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#if PG_VERSION_NUM < 190000
#include "storage/shmem.h"		/* for add_size()/mul_size() in some versions */
#endif

#ifdef IVFINCRES2_BENCH
#include "portability/instr_time.h"
#endif

#if PG_VERSION_NUM >= 190000
typedef Pointer Item;
#endif

#define IVFINCRES2_MAX_DIM 2000

/* Support functions */
#define IVFINCRES2_DISTANCE_PROC 1
#define IVFINCRES2_NORM_PROC 2
#define IVFINCRES2_KMEANS_DISTANCE_PROC 3
#define IVFINCRES2_KMEANS_NORM_PROC 4
#define IVFINCRES2_TYPE_INFO_PROC 5
#define IVFINCRES2_NPROCS 5

#define IVFINCRES2_VERSION	1
#define IVFINCRES2_VERSION_INCLUDE 2
#define IVFINCRES2_MAGIC_NUMBER 0x14FF1A9
#define IVFINCRES2_PAGE_ID	0xFF88

#define IVFINCRES2_MAX_INCLUDE_COLS	(INDEX_MAX_KEYS - 1)
#define IVFINCRES2_MAX_INCLUDE_WIDTH	512

/* Preserved page numbers */
#define IVFINCRES2_METAPAGE_BLKNO	0
#define IVFINCRES2_HEAD_BLKNO		1	/* first list page */

/* IVFFlat parameters */
#define IVFINCRES2_DEFAULT_LISTS	100
#define IVFINCRES2_MIN_LISTS		1
#define IVFINCRES2_MAX_LISTS		32768
#define IVFINCRES2_DEFAULT_PROBES	-1

/* Build phases */
#define PROGRESS_IVFINCRES2_PHASE_KMEANS	2
#define PROGRESS_IVFINCRES2_PHASE_ASSIGN	3
#define PROGRESS_IVFINCRES2_PHASE_LOAD		4

#define IVFINCRES2_LIST_SIZE(size)	add_size(offsetof(Ivfincres2ListData, center), size)

#define Ivfincres2PageGetOpaque(page)	((Ivfincres2PageOpaque) PageGetSpecialPointer(page))
#define Ivfincres2PageGetOpaqueV2(page) ((Ivfincres2PageOpaqueDataV2 *) PageGetSpecialPointer(page))
#define Ivfincres2PageGetMeta(page)	((Ivfincres2MetaPage) PageGetContents(page))

#ifdef IVFINCRES2_BENCH
#define Ivfincres2Bench(name, code) \
	do { \
		instr_time	start; \
		instr_time	duration; \
		INSTR_TIME_SET_CURRENT(start); \
		(code); \
		INSTR_TIME_SET_CURRENT(duration); \
		INSTR_TIME_SUBTRACT(duration, start); \
		elog(INFO, "%s: %.3f ms", name, INSTR_TIME_GET_MILLISEC(duration)); \
	} while (0)
#else
#define Ivfincres2Bench(name, code) (code)
#endif

#if PG_VERSION_NUM >= 190000
#define palloc_array_checked(type, count) palloc_array(type, count)
#define palloc0_array_checked(type, count) palloc0_array(type, count)
#define repalloc_array_checked(pointer, type, count) repalloc_array(pointer, type, count)
#else
#define palloc_array_checked(type, count) ((type *) palloc(mul_size(sizeof(type), count)))
#define palloc0_array_checked(type, count) ((type *) palloc0(mul_size(sizeof(type), count)))
#define repalloc_array_checked(pointer, type, count) ((type *) repalloc(pointer, mul_size(sizeof(type), count)))
#endif

/* Variables */
extern int	ivfincres2_probes;
extern int	ivfincres2_iterative_scan;
extern int	ivfincres2_max_probes;

typedef enum Ivfincres2IterativeScanMode
{
	IVFINCRES2_ITERATIVE_SCAN_OFF,
	IVFINCRES2_ITERATIVE_SCAN_RELAXED
}			Ivfincres2IterativeScanMode;

typedef struct Ivfincres2VectorArrayData
{
	int			length;
	int			capacity;
	Size		itemsize;
	char	   *items;
}			Ivfincres2VectorArrayData;

typedef Ivfincres2VectorArrayData * Ivfincres2VectorArray;

typedef struct Ivfincres2ListInfo
{
	BlockNumber blkno;
	OffsetNumber offno;
}			Ivfincres2ListInfo;

typedef struct Ivfincres2Options
{
	int32		vl_len_;
	int			lists;
}			Ivfincres2Options;

typedef struct Ivfincres2Spool
{
	Tuplesortstate *sortstate;
	Relation	heap;
	Relation	index;
}			Ivfincres2Spool;

typedef struct Ivfincres2Shared
{
	Oid			heaprelid;
	Oid			indexrelid;
	bool		isconcurrent;
	int			scantuplesortstates;
#if PG_VERSION_NUM >= 180000
	int64		queryid;
#else
	uint64		queryid;
#endif
	ConditionVariable workersdonecv;
	slock_t		mutex;
	int			nparticipantsdone;
	double		reltuples;
	double		indtuples;
	bool		brokenhotchain;
}			Ivfincres2Shared;

#define ParallelTableScanFromIvfincres2Shared(shared) \
	(ParallelTableScanDesc) ((char *) (shared) + BUFFERALIGN(sizeof(Ivfincres2Shared)))

typedef struct Ivfincres2Leader
{
	ParallelContext *pcxt;
	int			nparticipanttuplesorts;
	Ivfincres2Shared *ivfshared;
	Sharedsort *sharedsort;
	Snapshot	snapshot;
	char	   *ivfcenters;
	WalUsage   *walusage;
	BufferUsage *bufferusage;
}			Ivfincres2Leader;

typedef struct Ivfincres2TypeInfo
{
	const char *typeName;
	int			maxDimensions;
	Datum		(*dimensions) (PG_FUNCTION_ARGS);
	Datum		(*normalize) (PG_FUNCTION_ARGS);
	Size		(*itemSize) (int dimensions);
	void		(*updateCenter) (Pointer v, int dimensions, float *x);
	void		(*sumCenter) (Pointer v, int dimensions, float *x);
}			Ivfincres2TypeInfo;

typedef struct Ivfincres2BuildState
{
	Relation	heap;
	Relation	index;
	IndexInfo  *indexInfo;
	const		Ivfincres2TypeInfo *typeInfo;
	TupleDesc	tupdesc;

	int			dimensions;
	int			lists;
	int			includeCount;
	int			version;
	uint16		includeWidth[IVFINCRES2_MAX_INCLUDE_COLS];
	TupleDesc	vectorDesc;
	TupleDesc  *includeDescs;

	double		indtuples;
	double		reltuples;

	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	FmgrInfo   *kmeansnormprocinfo;
	Oid			collation;

	Ivfincres2VectorArray samples;
	Ivfincres2VectorArray centers;
	Ivfincres2ListInfo *listInfo;
	Size		itemsize;

	BlockSamplerData bs;
	ReservoirStateData rstate;
	double		samplerows;
	double		rowstoskip;

	Tuplesortstate *sortstate;
	TupleDesc	sortdesc;
	TupleTableSlot *slot;

	Size		memoryUsed;
	MemoryContext tmpCtx;

	Ivfincres2Leader *ivfleader;
}			Ivfincres2BuildState;

typedef struct Ivfincres2MetaPageData
{
	uint32		magicNumber;
	uint32		version;
	uint16		dimensions;
	uint16		lists;
}			Ivfincres2MetaPageData;

typedef Ivfincres2MetaPageData * Ivfincres2MetaPage;

typedef struct Ivfincres2PageOpaqueData
{
	BlockNumber nextblkno;
	uint16		unused;
	uint16		page_id;
}			Ivfincres2PageOpaqueData;

typedef Ivfincres2PageOpaqueData * Ivfincres2PageOpaque;

typedef struct Ivfincres2ListData
{
	BlockNumber startPage;
	BlockNumber insertPage;
	Vector		center;
}			Ivfincres2ListData;

typedef Ivfincres2ListData * Ivfincres2List;

typedef struct Ivfincres2MetaPageDataV2
{
	uint32		magicNumber;
	uint32		version;		/* IVFINCRES2_VERSION_INCLUDE */
	uint16		dimensions;
	uint16		lists;
	uint16		includeCount;	/* 1 .. IVFINCRES2_MAX_INCLUDE_COLS */
	uint16		includeWidth[IVFINCRES2_MAX_INCLUDE_COLS];
}			Ivfincres2MetaPageDataV2;

typedef struct Ivfincres2IncludeChain
{
	BlockNumber startPage;
	BlockNumber insertPage;
	BlockNumber dirStartPage;	/* page directory for this included column */
	BlockNumber dirInsertPage;
}			Ivfincres2IncludeChain;

typedef struct Ivfincres2ListDataV2
{
	BlockNumber startPage;		/* vector entry chain */
	BlockNumber insertPage;
	BlockNumber dirStartPage;	/* vector-page directory */
	BlockNumber residualStartPage;	/* residual chain, sorted by L2 residual */
	BlockNumber residualInsertPage;
	BlockNumber residualDirStartPage;	/* residual-page directory */
	uint32		entry_hwm;		/* next entry_id to allocate; never decreases */
	uint32		live_count;		/* live vector entries in this list */
	float4		min_residual;	/* min residual in list (valid if live_count > 0) */
	float4		max_residual;	/* max residual in list */
	uint8		residual_sorted;	/* 1 if residual & columns are strictly sorted by residual */
	/* Ivfincres2IncludeChain includeChains[includeCount] follows.
	 * The center Vector follows those, at a MAXALIGN offset. */
}			Ivfincres2ListDataV2;

typedef struct Ivfincres2ResidualItem
{
	float4		residual;		/* ||x - center||_2, not squared */
	uint32		entry_id;
	BlockNumber blkno;			/* vector page */
	OffsetNumber offno;			/* vector offset */
	ItemPointerData tid;
}			Ivfincres2ResidualItem;

typedef struct Ivfincres2PageOpaqueDataV2
{
	BlockNumber nextblkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		page_id;		/* IVFINCRES2_PAGE_ID */
}			Ivfincres2PageOpaqueDataV2;

typedef struct Ivfincres2EntryHeader
{
	uint32		entry_id;
	/* IndexTuple bytes follow immediately. */
}			Ivfincres2EntryHeader;

typedef struct Ivfincres2VectorDirEntry
{
	BlockNumber blkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		unused;
}			Ivfincres2VectorDirEntry;

typedef struct Ivfincres2ResDirEntry
{
	BlockNumber blkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	float4		min_residual;
	float4		max_residual;
	uint16		live_items;
	uint16		unused;
}			Ivfincres2ResDirEntry;

typedef struct Ivfincres2MetaInfo
{
	uint32		version;
	int			lists;
	int			dimensions;
	int			includeCount;
	uint16		includeWidth[IVFINCRES2_MAX_INCLUDE_COLS];
}			Ivfincres2MetaInfo;

/*
 * Installed by Ivfincres2IncludeScan.
 */
typedef struct Ivfincres2IncludeColumn
{
	AttrNumber	indexAttno;		/* 2 .. includeCount + 1 */
	int			chainIndex;		/* slot in includeChains[] */
	TupleDesc	tupdesc;		/* one attribute */
	TupleTableSlot *slot;
}			Ivfincres2IncludeColumn;

typedef enum Ivfincres2IncludeNodeKind
{
	IVFINCRES2_INCLUDE_LEAF = 1,
	IVFINCRES2_INCLUDE_AND = 2,
	IVFINCRES2_INCLUDE_OR = 3
}			Ivfincres2IncludeNodeKind;

typedef struct Ivfincres2IncludeNode
{
	Ivfincres2IncludeNodeKind kind;
	int			chainIndex;
	ExprState  *qual;
	int			nchildren;
	struct Ivfincres2IncludeNode *children;
}			Ivfincres2IncludeNode;

typedef struct Ivfincres2IncludeFilter
{
	int			ncolumns;		/* includeCount */
	Ivfincres2IncludeNode *root;	/* NULL if no filter */
	Ivfincres2IncludeColumn columns[IVFINCRES2_MAX_INCLUDE_COLS];
	ExprContext *econtext;
	const char *fallbackReason;
}			Ivfincres2IncludeFilter;

static inline Size
Ivfincres2ListHeaderBytes(int includeCount)
{
	return MAXALIGN(sizeof(Ivfincres2ListDataV2) + includeCount * sizeof(Ivfincres2IncludeChain));
}

static inline Ivfincres2IncludeChain *
Ivfincres2ListGetChains(Ivfincres2ListDataV2 *list)
{
	return (Ivfincres2IncludeChain *) ((char *) list + sizeof(Ivfincres2ListDataV2));
}

static inline Vector *
Ivfincres2ListGetCenter(Ivfincres2ListDataV2 *list, int includeCount)
{
	return (Vector *) ((char *) list + Ivfincres2ListHeaderBytes(includeCount));
}

static inline uint32
Ivfincres2EntryGetId(Item item)
{
	return ((Ivfincres2EntryHeader *) item)->entry_id;
}

static inline IndexTuple
Ivfincres2EntryGetTuple(Item item)
{
	return (IndexTuple) ((char *) item + sizeof(uint32));
}

static inline Size
Ivfincres2EntrySize(IndexTuple itup)
{
	return MAXALIGN(sizeof(uint32) + IndexTupleSize(itup));
}

typedef struct Ivfincres2ScanList
{
	pairingheap_node ph_node;
	BlockNumber startPage;
	BlockNumber lastContiguousPage;
	BlockNumber listBlkno;
	OffsetNumber listOffno;
	double		distance;
}			Ivfincres2ScanList;

typedef struct Ivfincres2BinaryNode
{
	ItemPointerData heaptid;
	double		distance;
}			Ivfincres2BinaryNode;

typedef struct Ivfincres2BinaryHeap
{
	Ivfincres2BinaryNode *nodes;
	int			length;
	int			capacity;
}			Ivfincres2BinaryHeap;

typedef struct Ivfincres2ScanOpaqueData
{
	const		Ivfincres2TypeInfo *typeInfo;
	int			probes;
	int			maxProbes;
	int			dimensions;
	uint32		version;
	int			includeCount;
	bool		first;
	bool		isL2;
	Datum		value;
	MemoryContext tmpCtx;
	MemoryContext batchCtx;
	MemoryContext rerankCtx;

	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	Datum		(*distfunc) (FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2);

#ifdef IVFINCRES2_USE_READ_STREAM
	ReadStream *stream;
	BlockNumber searchPage;
	BlockNumber lastContiguousPage;
#endif

	Ivfincres2ScanList *lists;
	int			listsCount;
	int			listsVisited;
	pairingheap *listsHeap;

	bool		useHeap;
	int			maxHeapItems;
	Ivfincres2BinaryHeap itemsHeap;
	Tuplesortstate *sortstate;
	TupleDesc	tupdesc;
	TupleTableSlot *vslot;
	TupleTableSlot *mslot;

	Ivfincres2Prefilter *prefilter;
	Ivfincres2IncludeFilter *includeFilter;

	/* Top-K residual-first state (injected by Ivfincres2IncludeScan) */
	bool		useResidualTopK;
	bool		hasLimitK;
	int			targetK;
	int			remainingK;
	int			emittedCount;
	Ivfincres2BinaryHeap topHeap;	/* max-heap during scan, sorted ascending for emit */
	int			emitIdx;
	int			emitLen;

	/* Heap visibility / unpushed qual context (owned by Ivfincres2IncludeScan) */
	Relation	heapRel;
	Snapshot	snapshot;
	struct IndexFetchTableData *heapFetch;
	TupleTableSlot *heapSlot;
	ExprState  *heapQual;
	ExprContext *heapEcontext;
	Buffer		vmbuffer;

	/* Instrumentation */
	int64		boundVisited;
	int64		filterEvals;
	int64		filterPassed;
	int64		exactDistances;
	int64		heapChecks;
}			Ivfincres2ScanOpaqueData;

typedef Ivfincres2ScanOpaqueData * Ivfincres2ScanOpaque;

#define IVFINCRES2_VECTOR_ARRAY_SIZE(_length, _size) add_size(sizeof(Ivfincres2VectorArrayData), mul_size(_length, MAXALIGN(_size)))

static inline Pointer
Ivfincres2VectorArrayGet(Ivfincres2VectorArray arr, int offset)
{
	if (offset < 0 || offset >= arr->length)
		elog(ERROR, "index out of bounds");

	return ((char *) arr->items) + (offset * arr->itemsize);
}

static inline void
Ivfincres2VectorArraySetUncheckedLength(Ivfincres2VectorArray arr, int offset, Pointer val)
{
	Size		size = VARSIZE_ANY(val);

	if (offset < 0 || offset >= arr->capacity)
		elog(ERROR, "index out of bounds");

	if (size > arr->itemsize)
		elog(ERROR, "item too large");

	memcpy(((char *) arr->items) + (offset * arr->itemsize), val, size);
}

static inline void
Ivfincres2VectorArraySet(Ivfincres2VectorArray arr, int offset, Pointer val)
{
	if (offset >= arr->length)
		elog(ERROR, "index out of bounds");

	Ivfincres2VectorArraySetUncheckedLength(arr, offset, val);
}

static inline void
Ivfincres2VectorArrayAdd(Ivfincres2VectorArray arr, Pointer val)
{
	Ivfincres2VectorArraySetUncheckedLength(arr, arr->length, val);
	arr->length++;
}

/* Methods in ivfincres2utils.c */
Ivfincres2VectorArray Ivfincres2VectorArrayInit(int capacity, Size itemsize);
void		Ivfincres2VectorArrayFree(Ivfincres2VectorArray arr);
void		Ivfincres2Kmeans(Relation index, Ivfincres2VectorArray samples, Ivfincres2VectorArray centers, int dimensions, const Ivfincres2TypeInfo *typeInfo, Size memoryUsed);
FmgrInfo   *Ivfincres2OptionalProcInfo(Relation index, uint16 procnum);
Datum		Ivfincres2NormValue(const Ivfincres2TypeInfo *typeInfo, Oid collation, Datum value);
bool		Ivfincres2CheckNorm(FmgrInfo *procinfo, Oid collation, Datum value);
void		Ivfincres2NormVectors(const Ivfincres2TypeInfo *typeInfo, Oid collation, Ivfincres2VectorArray arr, int dimensions, MemoryContext tmpCtx);
void		Ivfincres2CheckMemoryUsage(Size totalSize);
int			Ivfincres2GetLists(Relation index);
int			Ivfincres2GetProbes(int lists);
void		Ivfincres2GetMetaPageInfo(Relation index, int *lists, int *dimensions);
void		Ivfincres2ReadMeta(Relation index, Ivfincres2MetaInfo *meta);
void		Ivfincres2UpdateList(Relation index, Ivfincres2ListInfo listInfo, BlockNumber insertPage, BlockNumber originalInsertPage, BlockNumber startPage, ForkNumber forkNum);
void		Ivfincres2WriteListV2(Relation index, Ivfincres2ListInfo listInfo, int includeCount, BlockNumber startPage, BlockNumber insertPage, BlockNumber dirStartPage, BlockNumber residualStartPage, BlockNumber residualInsertPage, BlockNumber residualDirStartPage, uint32 entry_hwm, uint32 live_count, float4 min_residual, float4 max_residual, uint8 residual_sorted, Ivfincres2IncludeChain *chains, ForkNumber forkNum);
bool		Ivfincres2IsL2Opclass(Relation index);
PGDLLEXPORT Datum vector_l2_squared_distance(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum vector_negative_inner_product(PG_FUNCTION_ARGS);
void		Ivfincres2CommitBuffer(Buffer buf, GenericXLogState *state);
void		Ivfincres2AppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum, int version);
Buffer		Ivfincres2NewBuffer(Relation index, ForkNumber forkNum);
void		Ivfincres2InitPage(Buffer buf, Page page, int version);
void		Ivfincres2InitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, int version);
Size		Ivfincres2MaxItemSize(int version);
void		Ivfincres2PageOpaqueAdd(Page page, uint32 entry_id);
void		Ivfincres2PageOpaqueRecompute(Page page);
Datum		Ivfincres2PrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull);
TupleDesc	Ivfincres2OneColumnDesc(Relation index, AttrNumber attnum);
IndexTuple	Ivfincres2FormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid);
char	   *Ivfincres2FormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz);
Size		Ivfincres2IncludeMemBudget(void);
void		Ivfincres2Init(void);
void		Ivfincres2CheckDim(int expected, const Ivfincres2TypeInfo *typeInfo, Oid collation, Datum value);
const		Ivfincres2TypeInfo *Ivfincres2GetTypeInfo(Relation index);
PGDLLEXPORT void Ivfincres2ParallelBuildMain(dsm_segment *seg, shm_toc *toc);

/* Shared cost helper in ivfincres2.c */
Cost		Ivfincres2EstimateStartupCost(PlannerInfo *root, RelOptInfo *rel,
										  IndexOptInfo *indexInfo,
										  int lists, int dimensions,
										  int includeCount,
										  double sigmaPush, double sigmaAll,
										  int nleaves, double chainBytes,
										  bool hasTopK,
										  List *indexorderbys,
										  double *expectedListsOut);

/* Index access methods */
IndexBuildResult *ivfincres2build(Relation heap, Relation index, IndexInfo *indexInfo);
void		ivfincres2buildempty(Relation index);
bool		ivfincres2insert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid, Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo);
IndexBulkDeleteResult *ivfincres2bulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *ivfincres2vacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats);
IndexScanDesc ivfincres2beginscan(Relation index, int nkeys, int norderbys);
void		ivfincres2rescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys);
bool		ivfincres2gettuple(IndexScanDesc scan, ScanDirection dir);
void		ivfincres2endscan(IndexScanDesc scan);

void		Ivfincres2ScanSetIncludeFilter(IndexScanDesc scan, Ivfincres2IncludeFilter *filter);
void		Ivfincres2ScanSetTopK(IndexScanDesc scan, bool hasLimitK, int targetK);
void		Ivfincres2ScanSetHeapContext(IndexScanDesc scan, Relation heapRel, Snapshot snapshot,
										 struct IndexFetchTableData *heapFetch, TupleTableSlot *heapSlot,
										 ExprState *heapQual, ExprContext *heapEcontext);
void		Ivfincres2ScanGetStats(IndexScanDesc scan, int64 *boundVisited, int64 *filterEvals,
								   int64 *filterPassed, int64 *exactDistances, int64 *heapChecks);
void		Ivfincres2ScanSetPrefilter(IndexScanDesc scan, Ivfincres2Prefilter *pf);

#endif
