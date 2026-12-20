#ifndef IVFINCRABITQ_H
#define IVFINCRABITQ_H

#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/parallel.h"
#include "common/pg_prng.h"
#include "lib/pairingheap.h"
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "port.h"				/* for random() */
#include "portability/instr_time.h"
#include "storage/condition_variable.h"
#include "utils/sampling.h"
#include "utils/tuplesort.h"
#include "vector.h"

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#if PG_VERSION_NUM < 190000
#include "storage/shmem.h"		/* for add_size()/mul_size() in some versions */
#endif

#if PG_VERSION_NUM >= 190000
typedef Pointer Item;
#endif

#define IVFINCRABITQ_MAX_DIM 2000

/* Support functions */
#define IVFINCRABITQ_DISTANCE_PROC 1
#define IVFINCRABITQ_NORM_PROC 2
#define IVFINCRABITQ_KMEANS_DISTANCE_PROC 3
#define IVFINCRABITQ_KMEANS_NORM_PROC 4
#define IVFINCRABITQ_NPROCS 4

#define IVFINCRABITQ_VERSION 1
#define IVFINCRABITQ_MAGIC_NUMBER 0x14FA8170
#define IVFINCRABITQ_PAGE_ID 0xFF85

#define IVFINCRABITQ_SKETCH_NONE 0
#define IVFINCRABITQ_SKETCH_RABITQ 1

/* INCLUDE column chains */
#define IVFINCRABITQ_MAX_INCLUDE_COLS (INDEX_MAX_KEYS - 1)
#define IVFINCRABITQ_MAX_INCLUDE_WIDTH 512

/* Preserved page numbers */
#define IVFINCRABITQ_METAPAGE_BLKNO 0
#define IVFINCRABITQ_HEAD_BLKNO 1	/* first list page */

/* Parameters */
#define IVFINCRABITQ_DEFAULT_LISTS 100
#define IVFINCRABITQ_MIN_LISTS 1
#define IVFINCRABITQ_MAX_LISTS 32768
#define IVFINCRABITQ_DEFAULT_PROBES -1
#define IVFINCRABITQ_DEFAULT_EPSILON 1.9

/* Build phases */
#define PROGRESS_IVFINCRABITQ_PHASE_KMEANS 2
#define PROGRESS_IVFINCRABITQ_PHASE_ASSIGN 3
#define PROGRESS_IVFINCRABITQ_PHASE_LOAD 4

#define IvfincrabitqPageGetOpaque(page) ((IvfincrabitqPageOpaque) PageGetSpecialPointer(page))
#define IvfincrabitqPageGetMeta(page) ((IvfincrabitqMetaPageData *) PageGetContents(page))

#ifdef IVFINCRABITQ_BENCH
#define IvfincrabitqBench(name, code) \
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
#define IvfincrabitqBench(name, code) (code)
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
extern int	ivfincrabitq_probes;
extern int	ivfincrabitq_iterative_scan;
extern int	ivfincrabitq_max_probes;
extern bool ivfincrabitq_sketch;
extern double ivfincrabitq_epsilon;

typedef enum IvfincrabitqIterativeScanMode
{
	IVFINCRABITQ_ITERATIVE_SCAN_OFF,
	IVFINCRABITQ_ITERATIVE_SCAN_RELAXED
}			IvfincrabitqIterativeScanMode;

typedef struct IvfincrabitqVectorArrayData
{
	int			length;
	int			capacity;
	Size		itemsize;
	char	   *items;
}			IvfincrabitqVectorArrayData;

typedef IvfincrabitqVectorArrayData * IvfincrabitqVectorArray;

typedef struct IvfincrabitqListInfo
{
	BlockNumber blkno;
	OffsetNumber offno;
}			IvfincrabitqListInfo;

/* Reloptions */
typedef struct IvfincrabitqOptions
{
	int32		vl_len_;		/* varlena header (do not touch directly!) */
	int			lists;			/* number of lists */
}			IvfincrabitqOptions;

typedef struct IvfincrabitqSpool
{
	Tuplesortstate *sortstate;
	Relation	heap;
	Relation	index;
}			IvfincrabitqSpool;

typedef struct IvfincrabitqShared
{
	/* Immutable state */
	Oid			heaprelid;
	Oid			indexrelid;
	bool		isconcurrent;
	int			scantuplesortstates;
#if PG_VERSION_NUM >= 180000
	int64		queryid;
#else
	uint64		queryid;
#endif

	/* Worker progress */
	ConditionVariable workersdonecv;

	/* Mutex for mutable state */
	slock_t		mutex;

	/* Mutable state */
	int			nparticipantsdone;
	double		reltuples;
	double		indtuples;
	bool		brokenhotchain;
}			IvfincrabitqShared;

#define ParallelTableScanFromIvfincrabitqShared(shared) \
	(ParallelTableScanDesc) ((char *) (shared) + BUFFERALIGN(sizeof(IvfincrabitqShared)))

typedef struct IvfincrabitqLeader
{
	ParallelContext *pcxt;
	int			nparticipanttuplesorts;
	IvfincrabitqShared *ivfshared;
	Sharedsort *sharedsort;
	Snapshot	snapshot;
	char	   *ivfcenters;
	float	   *rotation;
	WalUsage   *walusage;
	BufferUsage *bufferusage;
}			IvfincrabitqLeader;

typedef struct IvfincrabitqTypeInfo
{
	const char *typeName;
	int			maxDimensions;
	Datum		(*dimensions) (PG_FUNCTION_ARGS);
	Datum		(*normalize) (PG_FUNCTION_ARGS);
	Size		(*itemSize) (int dimensions);
	void		(*updateCenter) (Pointer v, int dimensions, float *x);
	void		(*sumCenter) (Pointer v, int dimensions, float *x);
}			IvfincrabitqTypeInfo;

typedef struct IvfincrabitqBuildState
{
	/* Info */
	Relation	heap;
	Relation	index;
	IndexInfo  *indexInfo;
	const IvfincrabitqTypeInfo *typeInfo;
	TupleDesc	tupdesc;

	/* Settings */
	int			dimensions;
	int			lists;
	int			includeCount;	/* 0 .. IVFINCRABITQ_MAX_INCLUDE_COLS */
	bool		isL2;
	uint16		sketchKind;
	uint16		sketchDims;
	uint16		sketchWords;
	uint16		includeWidth[IVFINCRABITQ_MAX_INCLUDE_COLS];
	TupleDesc	vectorDesc;		/* one-attribute descriptor for the vector */
	TupleDesc  *includeDescs;	/* one-attribute descriptors */

	/* Statistics */
	double		indtuples;
	double		reltuples;

	/* Support functions */
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	FmgrInfo   *kmeansnormprocinfo;
	Oid			collation;

	/* Variables */
	IvfincrabitqVectorArray samples;
	IvfincrabitqVectorArray centers;
	IvfincrabitqListInfo *listInfo;
	Size		itemsize;
	float	   *rotation;		/* D x D row-major, or NULL */
	float	   *rotScratch;		/* D floats scratch for rotation */

	/* Sampling */
	BlockSamplerData bs;
	ReservoirStateData rstate;
	double		samplerows;
	double		rowstoskip;

	/* Sorting */
	Tuplesortstate *sortstate;
	TupleDesc	sortdesc;
	TupleTableSlot *slot;

	/* Memory */
	Size		memoryUsed;
	MemoryContext tmpCtx;

	/* Parallel builds */
	IvfincrabitqLeader *ivfleader;
}			IvfincrabitqBuildState;

typedef struct IvfincrabitqMetaPageData
{
	uint32		magicNumber;		/* IVFINCRABITQ_MAGIC_NUMBER */
	uint32		version;			/* IVFINCRABITQ_VERSION */
	uint16		dimensions;
	uint16		lists;
	uint16		includeCount;		/* 0 .. IVFINCRABITQ_MAX_INCLUDE_COLS */
	uint16		sketchKind;			/* IVFINCRABITQ_SKETCH_RABITQ = 1 */
	uint16		sketchDims;			/* m; phase 1 writes dimensions */
	uint16		sketchWords;		/* ceil(m / 64) */
	BlockNumber rotationStartPage;	/* D x D float4, row-major */
	BlockNumber centroidStartPage;	/* InvalidBlockNumber in phase 1 */
	uint16		includeWidth[IVFINCRABITQ_MAX_INCLUDE_COLS];
}			IvfincrabitqMetaPageData;

typedef IvfincrabitqMetaPageData * IvfincrabitqMetaPage;

typedef struct IvfincrabitqIncludeChain
{
	BlockNumber startPage;
	BlockNumber insertPage;
}			IvfincrabitqIncludeChain;

typedef struct IvfincrabitqListData
{
	BlockNumber startPage;			/* vector entry chain */
	BlockNumber insertPage;
	BlockNumber dirStartPage;		/* vector-page directory */
	IvfincrabitqIncludeChain sketchChain;	/* startPage, insertPage */
	uint32		entry_hwm;			/* next entry_id to allocate; never decreases */
	uint32		live_count;			/* live vector entries in this list */
	/* IvfincrabitqIncludeChain includeChains[includeCount] follows.
	 * The rotated center (Vector) follows those, at a MAXALIGN offset. */
}			IvfincrabitqListData;

typedef struct IvfincrabitqPageOpaqueData
{
	BlockNumber nextblkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		page_id;		/* IVFINCRABITQ_PAGE_ID */
}			IvfincrabitqPageOpaqueData;

typedef IvfincrabitqPageOpaqueData * IvfincrabitqPageOpaque;

typedef struct IvfincrabitqEntryHeader
{
	uint32		entry_id;
	/* IndexTuple bytes follow immediately. */
}			IvfincrabitqEntryHeader;

typedef struct IvfincrabitqVectorDirEntry
{
	BlockNumber blkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		unused;
}			IvfincrabitqVectorDirEntry;

typedef struct IvfincrabitqSketchItem
{
	uint32		entry_id;
	BlockNumber vecBlkno;		/* vector page that holds this entry */
	float4		fAdd;
	float4		fRescale;
	float4		errHead;
	float4		errTail;		/* 0 in phase 1 */
	uint64		bits[FLEXIBLE_ARRAY_MEMBER];	/* sketchWords words */
}			IvfincrabitqSketchItem;

typedef struct IvfincrabitqMetaInfo
{
	uint32		version;
	int			lists;
	int			dimensions;
	int			includeCount;
	uint16		sketchKind;
	int			sketchDims;
	int			sketchWords;
	BlockNumber rotationStartPage;
	BlockNumber centroidStartPage;
	uint16		includeWidth[IVFINCRABITQ_MAX_INCLUDE_COLS];
}			IvfincrabitqMetaInfo;

/* Cached in index->rd_amcache (single chunk in CacheMemoryContext) */
typedef struct IvfincrabitqAmCache
{
	IvfincrabitqMetaInfo meta;
	bool		isL2;
	float		rotation[FLEXIBLE_ARRAY_MEMBER];	/* D * D floats if rotationStartPage valid */
}			IvfincrabitqAmCache;

/*
 * Installed by IvfincrabitqIncludeScan. The access method does not free the
 * ExprStates. ivfincrabitqrescan does not touch this.
 */
typedef struct IvfincrabitqIncludeColumn
{
	AttrNumber	indexAttno;		/* 2 .. includeCount + 1 */
	int			chainIndex;		/* slot in includeChains[] */
	TupleDesc	tupdesc;		/* one attribute */
	TupleTableSlot *slot;
}			IvfincrabitqIncludeColumn;

typedef enum IvfincrabitqIncludeNodeKind
{
	IVFINCRABITQ_INCLUDE_LEAF = 1,
	IVFINCRABITQ_INCLUDE_AND = 2,
	IVFINCRABITQ_INCLUDE_OR = 3
}			IvfincrabitqIncludeNodeKind;

typedef struct IvfincrabitqIncludeNode
{
	IvfincrabitqIncludeNodeKind kind;
	int			chainIndex;		/* LEAF: slot in includeChains[] */
	ExprState  *qual;			/* LEAF: compiled predicate */
	int			nchildren;		/* AND / OR */
	struct IvfincrabitqIncludeNode *children;
}			IvfincrabitqIncludeNode;

typedef struct IvfincrabitqIncludeFilter
{
	int			ncolumns;		/* includeCount */
	IvfincrabitqIncludeNode *root;	/* NULL if no filter */
	IvfincrabitqIncludeColumn columns[IVFINCRABITQ_MAX_INCLUDE_COLS];
	ExprContext *econtext;
	const char *fallbackReason; /* NULL, "memory", or "disabled" */
}			IvfincrabitqIncludeFilter;

/* Bytes before the center. includeCount comes from the metapage. */
static inline Size
IvfincrabitqListHeaderBytes(int includeCount)
{
	return MAXALIGN(sizeof(IvfincrabitqListData) + includeCount * sizeof(IvfincrabitqIncludeChain));
}

static inline IvfincrabitqIncludeChain *
IvfincrabitqListGetChains(IvfincrabitqListData *list)
{
	return (IvfincrabitqIncludeChain *) ((char *) list + sizeof(IvfincrabitqListData));
}

static inline Vector *
IvfincrabitqListGetCenter(IvfincrabitqListData *list, int includeCount)
{
	return (Vector *) ((char *) list + IvfincrabitqListHeaderBytes(includeCount));
}

static inline uint32
IvfincrabitqEntryGetId(Item item)
{
	return ((IvfincrabitqEntryHeader *) item)->entry_id;
}

static inline IndexTuple
IvfincrabitqEntryGetTuple(Item item)
{
	return (IndexTuple) ((char *) item + sizeof(uint32));
}

/* Stored item length: header plus the index tuple, maxaligned. */
static inline Size
IvfincrabitqEntrySize(IndexTuple itup)
{
	return MAXALIGN(sizeof(uint32) + IndexTupleSize(itup));
}

static inline Size
IvfincrabitqSketchPayloadSize(int sketchWords)
{
	return 16 + (Size) sketchWords * sizeof(uint64);
}

static inline Size
IvfincrabitqSketchItemSize(int sketchWords)
{
	return MAXALIGN(offsetof(IvfincrabitqSketchItem, bits) + (Size) sketchWords * sizeof(uint64));
}

typedef struct IvfincrabitqScanList
{
	pairingheap_node ph_node;
	BlockNumber startPage;
	BlockNumber listBlkno;
	OffsetNumber listOffno;
	double		distance;
}			IvfincrabitqScanList;

typedef struct IvfincrabitqBinaryNode
{
	ItemPointerData heaptid;
	double		distance;
}			IvfincrabitqBinaryNode;

typedef struct IvfincrabitqBinaryHeap
{
	IvfincrabitqBinaryNode *nodes;
	int			length;
	int			capacity;
}			IvfincrabitqBinaryHeap;

typedef struct IvfincrabitqCandNode
{
	float4		lb;
	BlockNumber vecBlkno;
	uint32		entry_id;
}			IvfincrabitqCandNode;

typedef struct IvfincrabitqCandHeap
{
	IvfincrabitqCandNode *nodes;
	int			length;
	int			capacity;
}			IvfincrabitqCandHeap;

typedef struct IvfincrabitqListQuery
{
	double		gAdd;
	double		gErrHead;
	double		lo;
	double		delta;
	double		sumQ;
	int			sketchWords;
	const uint64 *planes;		/* 4 * sketchWords */
}			IvfincrabitqListQuery;

static inline bool
IvfincrabitqCandHeapAppend(IvfincrabitqCandHeap *heap, IvfincrabitqCandNode node, int maxCands)
{
	if (heap->length >= maxCands)
		return false;

	if (heap->length >= heap->capacity)
	{
		int			newCap;

		if (heap->capacity <= 0)
			newCap = Min(4096, maxCands);
		else if (heap->capacity <= maxCands / 2)
			newCap = heap->capacity * 2;
		else
			newCap = maxCands;

		if (heap->nodes == NULL)
			heap->nodes = palloc_array_checked(IvfincrabitqCandNode, newCap);
		else
			heap->nodes = repalloc_array_checked(heap->nodes, IvfincrabitqCandNode, newCap);
		heap->capacity = newCap;
	}

	heap->nodes[heap->length++] = node;
	return true;
}

typedef struct IvfincrabitqScanOpaqueData
{
	const IvfincrabitqTypeInfo *typeInfo;
	int			probes;
	int			maxProbes;
	int			dimensions;
	uint32		version;
	int			includeCount;
	uint16		sketchKind;
	int			sketchDims;
	int			sketchWords;
	bool		isL2;
	bool		first;
	bool		isNullQuery;
	Datum		value;
	MemoryContext tmpCtx;
	MemoryContext rerankCtx;

	/* Support functions */
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	Datum		(*distfunc) (FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2);

	/* Cached rotation & query */
	IvfincrabitqAmCache *amcache;
	float	   *qRot;			/* P * q */
	float	   *qCenterScratch; /* D floats scratch for q_c */
	float	   *centerScratch;	/* D floats scratch for copied center */
	uint64	   *planesScratch;	/* 4 * sketchWords uint64 scratch */

	/* Lists */
	IvfincrabitqScanList *lists;
	int			listsCount;
	int			listsVisited;
	pairingheap *listsHeap;

	/* Items / Rerank */
	bool		batchIsSketch;
	bool		useHeap;
	int			maxHeapItems;
	IvfincrabitqBinaryHeap itemsHeap;
	IvfincrabitqCandHeap candHeap;
	IvfincrabitqBinaryHeap resultHeap;
	Tuplesortstate *sortstate;
	TupleDesc	tupdesc;
	TupleTableSlot *vslot;
	TupleTableSlot *mslot;

	/* Include-column filter installed by IvfincrabitqIncludeScan (may be NULL) */
	IvfincrabitqIncludeFilter *includeFilter;

	/* Instrumentation */
	int64		sketchCandidates;
	int64		exactDistances;
	const char *sketchFallbackReason;
#ifdef IVFINCRABITQ_BENCH
	instr_time	benchRotate;
	instr_time	benchLists;
	instr_time	benchChains;
	instr_time	benchSketch;
	instr_time	benchHeap;
	instr_time	benchRerank;
#endif
}			IvfincrabitqScanOpaqueData;

typedef IvfincrabitqScanOpaqueData * IvfincrabitqScanOpaque;

#define IVFINCRABITQ_VECTOR_ARRAY_SIZE(_length, _size) \
	add_size(sizeof(IvfincrabitqVectorArrayData), mul_size(_length, MAXALIGN(_size)))

static inline Pointer
IvfincrabitqVectorArrayGet(IvfincrabitqVectorArray arr, int offset)
{
	if (offset < 0 || offset >= arr->length)
		elog(ERROR, "index out of bounds");

	return ((char *) arr->items) + (offset * arr->itemsize);
}

static inline void
IvfincrabitqVectorArraySetUncheckedLength(IvfincrabitqVectorArray arr, int offset, Pointer val)
{
	Size		size = VARSIZE_ANY(val);

	if (offset < 0 || offset >= arr->capacity)
		elog(ERROR, "index out of bounds");

	if (size > arr->itemsize)
		elog(ERROR, "item too large");

	memcpy(((char *) arr->items) + (offset * arr->itemsize), val, size);
}

static inline void
IvfincrabitqVectorArraySet(IvfincrabitqVectorArray arr, int offset, Pointer val)
{
	if (offset >= arr->length)
		elog(ERROR, "index out of bounds");

	IvfincrabitqVectorArraySetUncheckedLength(arr, offset, val);
}

static inline void
IvfincrabitqVectorArrayAdd(IvfincrabitqVectorArray arr, Pointer val)
{
	IvfincrabitqVectorArraySetUncheckedLength(arr, arr->length, val);
	arr->length++;
}

/* Methods in ivfincrabitqsketch.c */
float	   *IvfincrabitqGenerateRotation(int dimensions);
void		IvfincrabitqRotateVector(int dimensions, const float *P, const float *in, float *out);
void		IvfincrabitqRotateCenters(int dimensions, const float *P, IvfincrabitqVectorArray centers, float *scratch);
BlockNumber IvfincrabitqWriteRotationPages(Relation index, int dimensions, const float *P, ForkNumber forkNum);
void		IvfincrabitqEncodeSketch(int dimensions, int sketchWords, bool isL2,
									 const float *vRot, const float *cRot, char *payloadOut);
void		IvfincrabitqPrepareListQuery(int dimensions, int sketchWords, bool isL2, double epsilon,
										 const float *qRot, const float *cRot,
										 float *qCenterScratch, uint64 *planesScratch,
										 IvfincrabitqListQuery *qprep);
bool		IvfincrabitqScanSketchPage(Page page, uint32 hwm,
									   const unsigned char *passBits, uint32 passHwm,
									   const IvfincrabitqListQuery *qp,
									   IvfincrabitqCandHeap *candHeap, int maxCands,
									   int64 *sketchCandidates);
bool		IvfincrabitqEvalSketchBatch(const IvfincrabitqSketchItem **items, int nitems,
										const IvfincrabitqListQuery *qp,
										IvfincrabitqCandHeap *candHeap, int maxCands,
										int64 *sketchCandidates);

/* Shared planner cost helper in ivfincrabitq.c */
Cost		IvfincrabitqEstimateStartupCost(PlannerInfo *root, RelOptInfo *rel,
											IndexOptInfo *indexInfo,
											int lists, int dimensions,
											int sketchDims, int sketchWords,
											int includeCount,
											double sigmaPush, double sigmaAll,
											int nleaves, double chainBytes,
											List *indexorderbys,
											double *expectedListsOut);

/* Methods in ivfincrabitqutils.c */
IvfincrabitqVectorArray IvfincrabitqVectorArrayInit(int capacity, Size itemsize);
void		IvfincrabitqVectorArrayFree(IvfincrabitqVectorArray arr);
void		IvfincrabitqKmeans(Relation index, IvfincrabitqVectorArray samples, IvfincrabitqVectorArray centers, int dimensions, const IvfincrabitqTypeInfo *typeInfo, Size memoryUsed);
FmgrInfo   *IvfincrabitqOptionalProcInfo(Relation index, uint16 procnum);
Datum		IvfincrabitqNormValue(const IvfincrabitqTypeInfo *typeInfo, Oid collation, Datum value);
bool		IvfincrabitqCheckNorm(FmgrInfo *procinfo, Oid collation, Datum value);
void		IvfincrabitqNormVectors(const IvfincrabitqTypeInfo *typeInfo, Oid collation, IvfincrabitqVectorArray arr, int dimensions, MemoryContext tmpCtx);
void		IvfincrabitqCheckMemoryUsage(Size totalSize);
int			IvfincrabitqGetLists(Relation index);
int			IvfincrabitqGetProbes(int lists);
void		IvfincrabitqGetMetaPageInfo(Relation index, int *lists, int *dimensions);
void		IvfincrabitqReadMeta(Relation index, IvfincrabitqMetaInfo *meta);
IvfincrabitqAmCache *IvfincrabitqGetAmCache(Relation index);
void		IvfincrabitqWriteList(Relation index, IvfincrabitqListInfo listInfo, int includeCount,
								  BlockNumber startPage, BlockNumber insertPage, BlockNumber dirStartPage,
								  BlockNumber sketchStartPage, BlockNumber sketchInsertPage,
								  uint32 entry_hwm, uint32 live_count,
								  IvfincrabitqIncludeChain *chains, ForkNumber forkNum);
void		IvfincrabitqCommitBuffer(Buffer buf, GenericXLogState *state);
void		IvfincrabitqAppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum);
Buffer		IvfincrabitqNewBuffer(Relation index, ForkNumber forkNum);
void		IvfincrabitqInitPage(Buffer buf, Page page);
void		IvfincrabitqInitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state);
Size		IvfincrabitqMaxItemSize(void);
void		IvfincrabitqPageOpaqueAdd(Page page, uint32 entry_id);
void		IvfincrabitqPageOpaqueRecompute(Page page);
Datum		IvfincrabitqPrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull);
TupleDesc	IvfincrabitqOneColumnDesc(Relation index, AttrNumber attnum);
IndexTuple	IvfincrabitqFormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid);
char	   *IvfincrabitqFormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz);
Size		IvfincrabitqIncludeMemBudget(void);
void		IvfincrabitqInit(void);
void		IvfincrabitqCheckDim(int expected, const IvfincrabitqTypeInfo *typeInfo, Oid collation, Datum value);
const IvfincrabitqTypeInfo *IvfincrabitqGetTypeInfo(Relation index);
bool		IvfincrabitqIsL2Opclass(Relation index);
PGDLLEXPORT void IvfincrabitqParallelBuildMain(dsm_segment *seg, shm_toc *toc);

/* Vector opclass procs */
PGDLLEXPORT Datum vector_l2_squared_distance(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum vector_negative_inner_product(PG_FUNCTION_ARGS);

/* Index access methods */
IndexBuildResult *ivfincrabitqbuild(Relation heap, Relation index, IndexInfo *indexInfo);
void		ivfincrabitqbuildempty(Relation index);
bool		ivfincrabitqinsert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid, Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo);
IndexBulkDeleteResult *ivfincrabitqbulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *ivfincrabitqvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats);
IndexScanDesc ivfincrabitqbeginscan(Relation index, int nkeys, int norderbys);
void		ivfincrabitqrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys);
bool		ivfincrabitqgettuple(IndexScanDesc scan, ScanDirection dir);
void		ivfincrabitqendscan(IndexScanDesc scan);
void		IvfincrabitqScanSetIncludeFilter(IndexScanDesc scan, IvfincrabitqIncludeFilter *filter);
void		IvfincrabitqScanGetStats(IndexScanDesc scan, int64 *sketchCandidates, int64 *exactDistances, const char **sketchFallback);

#endif
