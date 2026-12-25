#ifndef IVFRQRES_H
#define IVFRQRES_H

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

#define IVFRQRES_MAX_DIM 2000

/* Support functions */
#define IVFRQRES_DISTANCE_PROC 1
#define IVFRQRES_NORM_PROC 2
#define IVFRQRES_KMEANS_DISTANCE_PROC 3
#define IVFRQRES_KMEANS_NORM_PROC 4
#define IVFRQRES_NPROCS 4

#define IVFRQRES_VERSION 1
#define IVFRQRES_MAGIC_NUMBER 0x14FA8171
#define IVFRQRES_PAGE_ID 0xFF87

#define IVFRQRES_SKETCH_NONE 0
#define IVFRQRES_SKETCH_RABITQ 1

/* INCLUDE column chains */
#define IVFRQRES_MAX_INCLUDE_COLS (INDEX_MAX_KEYS - 1)
#define IVFRQRES_MAX_INCLUDE_WIDTH 512

/* Preserved page numbers */
#define IVFRQRES_METAPAGE_BLKNO 0
#define IVFRQRES_HEAD_BLKNO 1	/* first list page */

/* Parameters */
#define IVFRQRES_DEFAULT_LISTS 100
#define IVFRQRES_MIN_LISTS 1
#define IVFRQRES_MAX_LISTS 32768
#define IVFRQRES_DEFAULT_PROBES -1
#define IVFRQRES_DEFAULT_EPSILON 1.9

/* Build phases */
#define PROGRESS_IVFRQRES_PHASE_KMEANS 2
#define PROGRESS_IVFRQRES_PHASE_ASSIGN 3
#define PROGRESS_IVFRQRES_PHASE_LOAD 4

#define IvfrqresPageGetOpaque(page) ((IvfrqresPageOpaque) PageGetSpecialPointer(page))
#define IvfrqresPageGetMeta(page) ((IvfrqresMetaPageData *) PageGetContents(page))

#ifdef IVFRQRES_BENCH
#define IvfrqresBench(name, code) \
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
#define IvfrqresBench(name, code) (code)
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
extern int	ivfrqres_probes;
extern int	ivfrqres_iterative_scan;
extern int	ivfrqres_max_probes;
extern bool ivfrqres_sketch;
extern double ivfrqres_epsilon;

typedef enum IvfrqresIterativeScanMode
{
	IVFRQRES_ITERATIVE_SCAN_OFF,
	IVFRQRES_ITERATIVE_SCAN_RELAXED
}			IvfrqresIterativeScanMode;

typedef struct IvfrqresVectorArrayData
{
	int			length;
	int			capacity;
	Size		itemsize;
	char	   *items;
}			IvfrqresVectorArrayData;

typedef IvfrqresVectorArrayData * IvfrqresVectorArray;

typedef struct IvfrqresListInfo
{
	BlockNumber blkno;
	OffsetNumber offno;
}			IvfrqresListInfo;

/* Reloptions */
typedef struct IvfrqresOptions
{
	int32		vl_len_;		/* varlena header (do not touch directly!) */
	int			lists;			/* number of lists */
}			IvfrqresOptions;

typedef struct IvfrqresSpool
{
	Tuplesortstate *sortstate;
	Relation	heap;
	Relation	index;
}			IvfrqresSpool;

typedef struct IvfrqresShared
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
}			IvfrqresShared;

#define ParallelTableScanFromIvfrqresShared(shared) \
	(ParallelTableScanDesc) ((char *) (shared) + BUFFERALIGN(sizeof(IvfrqresShared)))

typedef struct IvfrqresLeader
{
	ParallelContext *pcxt;
	int			nparticipanttuplesorts;
	IvfrqresShared *ivfshared;
	Sharedsort *sharedsort;
	Snapshot	snapshot;
	char	   *ivfcenters;
	float	   *rotation;
	WalUsage   *walusage;
	BufferUsage *bufferusage;
}			IvfrqresLeader;

typedef struct IvfrqresTypeInfo
{
	const char *typeName;
	int			maxDimensions;
	Datum		(*dimensions) (PG_FUNCTION_ARGS);
	Datum		(*normalize) (PG_FUNCTION_ARGS);
	Size		(*itemSize) (int dimensions);
	void		(*updateCenter) (Pointer v, int dimensions, float *x);
	void		(*sumCenter) (Pointer v, int dimensions, float *x);
}			IvfrqresTypeInfo;

typedef struct IvfrqresBuildState
{
	/* Info */
	Relation	heap;
	Relation	index;
	IndexInfo  *indexInfo;
	const IvfrqresTypeInfo *typeInfo;
	TupleDesc	tupdesc;

	/* Settings */
	int			dimensions;
	int			lists;
	int			includeCount;	/* 0 .. IVFRQRES_MAX_INCLUDE_COLS */
	bool		isL2;
	uint16		sketchKind;
	uint16		sketchDims;
	uint16		sketchWords;
	uint16		includeWidth[IVFRQRES_MAX_INCLUDE_COLS];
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
	IvfrqresVectorArray samples;
	IvfrqresVectorArray centers;
	IvfrqresListInfo *listInfo;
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
	IvfrqresLeader *ivfleader;
}			IvfrqresBuildState;

typedef struct IvfrqresMetaPageData
{
	uint32		magicNumber;		/* IVFRQRES_MAGIC_NUMBER */
	uint32		version;			/* IVFRQRES_VERSION */
	uint16		dimensions;
	uint16		lists;
	uint16		includeCount;		/* 0 .. IVFRQRES_MAX_INCLUDE_COLS */
	uint16		sketchKind;			/* IVFRQRES_SKETCH_RABITQ = 1 */
	uint16		sketchDims;			/* m; phase 1 writes dimensions */
	uint16		sketchWords;		/* ceil(m / 64) */
	BlockNumber rotationStartPage;	/* D x D float4, row-major */
	BlockNumber centroidStartPage;	/* InvalidBlockNumber in phase 1 */
	uint16		includeWidth[IVFRQRES_MAX_INCLUDE_COLS];
}			IvfrqresMetaPageData;

typedef IvfrqresMetaPageData * IvfrqresMetaPage;

typedef struct IvfrqresIncludeChain
{
	BlockNumber startPage;
	BlockNumber insertPage;
}			IvfrqresIncludeChain;

typedef struct IvfrqresListData
{
	BlockNumber startPage;			/* vector entry chain */
	BlockNumber insertPage;
	BlockNumber dirStartPage;		/* vector-page directory */
	IvfrqresIncludeChain sketchChain;	/* startPage, insertPage */
	BlockNumber residualStartPage;	/* residual chain, sorted by L2 residual */
	BlockNumber residualInsertPage;
	uint32		entry_hwm;			/* next entry_id to allocate; never decreases */
	uint32		live_count;			/* live vector entries in this list */
	/* IvfrqresIncludeChain includeChains[includeCount] follows.
	 * The rotated center (Vector) follows those, at a MAXALIGN offset. */
}			IvfrqresListData;

typedef struct IvfrqresResidualItem
{
	float4		residual;		/* ||P*x - P*center|| in rotated space */
	uint32		entry_id;
	BlockNumber blkno;			/* vector page */
	OffsetNumber offno;			/* vector offset */
	BlockNumber sketchBlkno;	/* sketch page */
	OffsetNumber sketchOffno;	/* sketch offset */
	ItemPointerData tid;
}			IvfrqresResidualItem;

typedef struct IvfrqresPageOpaqueData
{
	BlockNumber nextblkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		page_id;		/* IVFRQRES_PAGE_ID */
}			IvfrqresPageOpaqueData;

typedef IvfrqresPageOpaqueData * IvfrqresPageOpaque;

typedef struct IvfrqresEntryHeader
{
	uint32		entry_id;
	/* IndexTuple bytes follow immediately. */
}			IvfrqresEntryHeader;

typedef struct IvfrqresVectorDirEntry
{
	BlockNumber blkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		unused;
}			IvfrqresVectorDirEntry;

typedef struct IvfrqresSketchItem
{
	uint32		entry_id;
	BlockNumber vecBlkno;		/* vector page that holds this entry */
	float4		fAdd;
	float4		fRescale;
	float4		errHead;
	float4		errTail;		/* 0 in phase 1 */
	uint64		bits[FLEXIBLE_ARRAY_MEMBER];	/* sketchWords words */
}			IvfrqresSketchItem;

typedef struct IvfrqresMetaInfo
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
	uint16		includeWidth[IVFRQRES_MAX_INCLUDE_COLS];
}			IvfrqresMetaInfo;

/* Cached in index->rd_amcache (single chunk in CacheMemoryContext) */
typedef struct IvfrqresAmCache
{
	IvfrqresMetaInfo meta;
	bool		isL2;
	float		rotation[FLEXIBLE_ARRAY_MEMBER];	/* D * D floats if rotationStartPage valid */
}			IvfrqresAmCache;

/*
 * Installed by IvfrqresIncludeScan. The access method does not free the
 * ExprStates. ivfrqresrescan does not touch this.
 */
typedef struct IvfrqresIncludeColumn
{
	AttrNumber	indexAttno;		/* 2 .. includeCount + 1 */
	int			chainIndex;		/* slot in includeChains[] */
	TupleDesc	tupdesc;		/* one attribute */
	TupleTableSlot *slot;
}			IvfrqresIncludeColumn;

typedef enum IvfrqresIncludeNodeKind
{
	IVFRQRES_INCLUDE_LEAF = 1,
	IVFRQRES_INCLUDE_AND = 2,
	IVFRQRES_INCLUDE_OR = 3
}			IvfrqresIncludeNodeKind;

typedef struct IvfrqresIncludeNode
{
	IvfrqresIncludeNodeKind kind;
	int			chainIndex;		/* LEAF: slot in includeChains[] */
	ExprState  *qual;			/* LEAF: compiled predicate */
	int			nchildren;		/* AND / OR */
	struct IvfrqresIncludeNode *children;
}			IvfrqresIncludeNode;

typedef struct IvfrqresIncludeFilter
{
	int			ncolumns;		/* includeCount */
	IvfrqresIncludeNode *root;	/* NULL if no filter */
	IvfrqresIncludeColumn columns[IVFRQRES_MAX_INCLUDE_COLS];
	ExprContext *econtext;
	const char *fallbackReason; /* NULL, "memory", or "disabled" */
}			IvfrqresIncludeFilter;

/* Bytes before the center. includeCount comes from the metapage. */
static inline Size
IvfrqresListHeaderBytes(int includeCount)
{
	return MAXALIGN(sizeof(IvfrqresListData) + includeCount * sizeof(IvfrqresIncludeChain));
}

static inline IvfrqresIncludeChain *
IvfrqresListGetChains(IvfrqresListData *list)
{
	return (IvfrqresIncludeChain *) ((char *) list + sizeof(IvfrqresListData));
}

static inline Vector *
IvfrqresListGetCenter(IvfrqresListData *list, int includeCount)
{
	return (Vector *) ((char *) list + IvfrqresListHeaderBytes(includeCount));
}

static inline uint32
IvfrqresEntryGetId(Item item)
{
	return ((IvfrqresEntryHeader *) item)->entry_id;
}

static inline IndexTuple
IvfrqresEntryGetTuple(Item item)
{
	return (IndexTuple) ((char *) item + sizeof(uint32));
}

/* Stored item length: header plus the index tuple, maxaligned. */
static inline Size
IvfrqresEntrySize(IndexTuple itup)
{
	return MAXALIGN(sizeof(uint32) + IndexTupleSize(itup));
}

static inline Size
IvfrqresSketchPayloadSize(int sketchWords)
{
	return 16 + (Size) sketchWords * sizeof(uint64);
}

static inline Size
IvfrqresSketchItemSize(int sketchWords)
{
	return MAXALIGN(offsetof(IvfrqresSketchItem, bits) + (Size) sketchWords * sizeof(uint64));
}

typedef struct IvfrqresScanList
{
	pairingheap_node ph_node;
	BlockNumber startPage;
	BlockNumber listBlkno;
	OffsetNumber listOffno;
	double		distance;
}			IvfrqresScanList;

typedef struct IvfrqresBinaryNode
{
	ItemPointerData heaptid;
	double		distance;
}			IvfrqresBinaryNode;

typedef struct IvfrqresBinaryHeap
{
	IvfrqresBinaryNode *nodes;
	int			length;
	int			capacity;
}			IvfrqresBinaryHeap;

typedef struct IvfrqresCandNode
{
	float4		lb;
	BlockNumber vecBlkno;
	uint32		entry_id;
	OffsetNumber vecOffno;
	ItemPointerData tid;
}			IvfrqresCandNode;

typedef struct IvfrqresCandHeap
{
	IvfrqresCandNode *nodes;
	int			length;
	int			capacity;
}			IvfrqresCandHeap;

typedef struct IvfrqresListQuery
{
	double		gAdd;
	double		gErrHead;
	double		lo;
	double		delta;
	double		sumQ;
	int			sketchWords;
	const uint64 *planes;		/* 4 * sketchWords */
}			IvfrqresListQuery;

static inline bool
IvfrqresCandHeapAppend(IvfrqresCandHeap *heap, IvfrqresCandNode node, int maxCands)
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
			heap->nodes = palloc_array_checked(IvfrqresCandNode, newCap);
		else
			heap->nodes = repalloc_array_checked(heap->nodes, IvfrqresCandNode, newCap);
		heap->capacity = newCap;
	}

	heap->nodes[heap->length++] = node;
	return true;
}

typedef struct IvfrqresScanOpaqueData
{
	const IvfrqresTypeInfo *typeInfo;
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
	MemoryContext batchCtx;
	MemoryContext rerankCtx;

	/* Support functions */
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	Datum		(*distfunc) (FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2);

	/* Cached rotation & query */
	IvfrqresAmCache *amcache;
	float	   *qRot;			/* P * q */
	float	   *qCenterScratch; /* D floats scratch for q_c */
	float	   *centerScratch;	/* D floats scratch for copied center */
	uint64	   *planesScratch;	/* 4 * sketchWords uint64 scratch */

	/* Lists */
	IvfrqresScanList *lists;
	int			listsCount;
	int			listsVisited;
	pairingheap *listsHeap;

	/* Items / Rerank */
	bool		batchIsSketch;
	bool		useHeap;
	int			maxHeapItems;
	IvfrqresBinaryHeap itemsHeap;
	IvfrqresCandHeap candHeap;
	IvfrqresBinaryHeap resultHeap;
	Tuplesortstate *sortstate;
	TupleDesc	tupdesc;
	TupleTableSlot *vslot;
	TupleTableSlot *mslot;

	/* Include-column filter installed by IvfrqresIncludeScan (may be NULL) */
	IvfrqresIncludeFilter *includeFilter;

	/* Global residual search state (L2 indexes) */
	bool		useResidual;
	void	   *residualState;

	/* Instrumentation */
	int64		sketchCandidates;
	int64		exactDistances;
	const char *sketchFallbackReason;
#ifdef IVFRQRES_BENCH
	instr_time	benchRotate;
	instr_time	benchLists;
	instr_time	benchChains;
	instr_time	benchSketch;
	instr_time	benchHeap;
	instr_time	benchRerank;
#endif
}			IvfrqresScanOpaqueData;

typedef IvfrqresScanOpaqueData * IvfrqresScanOpaque;

#define IVFRQRES_VECTOR_ARRAY_SIZE(_length, _size) \
	add_size(sizeof(IvfrqresVectorArrayData), mul_size(_length, MAXALIGN(_size)))

static inline Pointer
IvfrqresVectorArrayGet(IvfrqresVectorArray arr, int offset)
{
	if (offset < 0 || offset >= arr->length)
		elog(ERROR, "index out of bounds");

	return ((char *) arr->items) + (offset * arr->itemsize);
}

static inline void
IvfrqresVectorArraySetUncheckedLength(IvfrqresVectorArray arr, int offset, Pointer val)
{
	Size		size = VARSIZE_ANY(val);

	if (offset < 0 || offset >= arr->capacity)
		elog(ERROR, "index out of bounds");

	if (size > arr->itemsize)
		elog(ERROR, "item too large");

	memcpy(((char *) arr->items) + (offset * arr->itemsize), val, size);
}

static inline void
IvfrqresVectorArraySet(IvfrqresVectorArray arr, int offset, Pointer val)
{
	if (offset >= arr->length)
		elog(ERROR, "index out of bounds");

	IvfrqresVectorArraySetUncheckedLength(arr, offset, val);
}

static inline void
IvfrqresVectorArrayAdd(IvfrqresVectorArray arr, Pointer val)
{
	IvfrqresVectorArraySetUncheckedLength(arr, arr->length, val);
	arr->length++;
}

/* Methods in ivfrqressketch.c */
float	   *IvfrqresGenerateRotation(int dimensions);
void		IvfrqresRotateVector(int dimensions, const float *P, const float *in, float *out);
void		IvfrqresRotateCenters(int dimensions, const float *P, IvfrqresVectorArray centers, float *scratch);
BlockNumber IvfrqresWriteRotationPages(Relation index, int dimensions, const float *P, ForkNumber forkNum);
void		IvfrqresEncodeSketch(int dimensions, int sketchWords, bool isL2,
									 const float *vRot, const float *cRot, char *payloadOut);
void		IvfrqresPrepareListQuery(int dimensions, int sketchWords, bool isL2, double epsilon,
										 const float *qRot, const float *cRot,
										 float *qCenterScratch, uint64 *planesScratch,
										 IvfrqresListQuery *qprep);
bool		IvfrqresScanSketchPage(Page page, uint32 hwm,
									   const unsigned char *passBits, uint32 passHwm,
									   const IvfrqresListQuery *qp,
									   IvfrqresCandHeap *candHeap, int maxCands,
									   int64 *sketchCandidates);
bool		IvfrqresEvalSketchBatch(const IvfrqresSketchItem **items, int nitems,
										const IvfrqresListQuery *qp,
										IvfrqresCandHeap *candHeap, int maxCands,
										int64 *sketchCandidates);
float4		IvfrqresEvalOneSketch(const IvfrqresSketchItem *item,
									  const IvfrqresListQuery *qp);

/* Shared planner cost helper in ivfrqres.c */
Cost		IvfrqresEstimateStartupCost(PlannerInfo *root, RelOptInfo *rel,
											IndexOptInfo *indexInfo,
											int lists, int dimensions,
											int sketchDims, int sketchWords,
											int includeCount,
											double sigmaPush, double sigmaAll,
											int nleaves, double chainBytes,
											List *indexorderbys,
											double *expectedListsOut);

/* Methods in ivfrqresutils.c */
IvfrqresVectorArray IvfrqresVectorArrayInit(int capacity, Size itemsize);
void		IvfrqresVectorArrayFree(IvfrqresVectorArray arr);
void		IvfrqresKmeans(Relation index, IvfrqresVectorArray samples, IvfrqresVectorArray centers, int dimensions, const IvfrqresTypeInfo *typeInfo, Size memoryUsed);
FmgrInfo   *IvfrqresOptionalProcInfo(Relation index, uint16 procnum);
Datum		IvfrqresNormValue(const IvfrqresTypeInfo *typeInfo, Oid collation, Datum value);
bool		IvfrqresCheckNorm(FmgrInfo *procinfo, Oid collation, Datum value);
void		IvfrqresNormVectors(const IvfrqresTypeInfo *typeInfo, Oid collation, IvfrqresVectorArray arr, int dimensions, MemoryContext tmpCtx);
void		IvfrqresCheckMemoryUsage(Size totalSize);
int			IvfrqresGetLists(Relation index);
int			IvfrqresGetProbes(int lists);
void		IvfrqresGetMetaPageInfo(Relation index, int *lists, int *dimensions);
void		IvfrqresReadMeta(Relation index, IvfrqresMetaInfo *meta);
IvfrqresAmCache *IvfrqresGetAmCache(Relation index);
void		IvfrqresWriteList(Relation index, IvfrqresListInfo listInfo, int includeCount,
								  BlockNumber startPage, BlockNumber insertPage, BlockNumber dirStartPage,
								  BlockNumber sketchStartPage, BlockNumber sketchInsertPage,
								  BlockNumber residualStartPage, BlockNumber residualInsertPage,
								  uint32 entry_hwm, uint32 live_count,
								  IvfrqresIncludeChain *chains, ForkNumber forkNum);
void		IvfrqresCommitBuffer(Buffer buf, GenericXLogState *state);
void		IvfrqresAppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum);
Buffer		IvfrqresNewBuffer(Relation index, ForkNumber forkNum);
void		IvfrqresInitPage(Buffer buf, Page page);
void		IvfrqresInitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state);
Size		IvfrqresMaxItemSize(void);
void		IvfrqresPageOpaqueAdd(Page page, uint32 entry_id);
void		IvfrqresPageOpaqueRecompute(Page page);
Datum		IvfrqresPrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull);
TupleDesc	IvfrqresOneColumnDesc(Relation index, AttrNumber attnum);
IndexTuple	IvfrqresFormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid);
char	   *IvfrqresFormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz);
Size		IvfrqresIncludeMemBudget(void);
void		IvfrqresInit(void);
void		IvfrqresCheckDim(int expected, const IvfrqresTypeInfo *typeInfo, Oid collation, Datum value);
const IvfrqresTypeInfo *IvfrqresGetTypeInfo(Relation index);
bool		IvfrqresIsL2Opclass(Relation index);
PGDLLEXPORT void IvfrqresParallelBuildMain(dsm_segment *seg, shm_toc *toc);

/* Vector opclass procs */
PGDLLEXPORT Datum vector_l2_squared_distance(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum vector_negative_inner_product(PG_FUNCTION_ARGS);

/* Index access methods */
IndexBuildResult *ivfrqresbuild(Relation heap, Relation index, IndexInfo *indexInfo);
void		ivfrqresbuildempty(Relation index);
bool		ivfrqresinsert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid, Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo);
IndexBulkDeleteResult *ivfrqresbulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *ivfrqresvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats);
IndexScanDesc ivfrqresbeginscan(Relation index, int nkeys, int norderbys);
void		ivfrqresrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys);
bool		ivfrqresgettuple(IndexScanDesc scan, ScanDirection dir);
void		ivfrqresendscan(IndexScanDesc scan);
void		IvfrqresScanSetIncludeFilter(IndexScanDesc scan, IvfrqresIncludeFilter *filter);
void		IvfrqresScanGetStats(IndexScanDesc scan, int64 *sketchCandidates, int64 *exactDistances, const char **sketchFallback);

#endif
