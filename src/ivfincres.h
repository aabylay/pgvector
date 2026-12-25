#ifndef IVFINCRES_H
#define IVFINCRES_H

#include "postgres.h"

#include "access/genam.h"
#include "access/generic_xlog.h"
#include "access/parallel.h"
#include "common/pg_prng.h"
#include "lib/pairingheap.h"
#include "nodes/execnodes.h"
#include "port.h"				/* for random() */
#include "storage/condition_variable.h"
#include "utils/sampling.h"
#include "utils/tuplesort.h"
#include "ivfincresprefilter.h"
#include "vector.h"

#if PG_VERSION_NUM >= 170000
#define IVFINCRES_USE_READ_STREAM
#endif

#ifdef IVFINCRES_USE_READ_STREAM
#include "storage/read_stream.h"
#endif

#if PG_VERSION_NUM >= 160000
#include "varatt.h"
#endif

#if PG_VERSION_NUM < 190000
#include "storage/shmem.h"		/* for add_size()/mul_size() in some versions */
#endif

#ifdef IVFINCRES_BENCH
#include "portability/instr_time.h"
#endif

#if PG_VERSION_NUM >= 190000
typedef Pointer Item;
#endif

#define IVFINCRES_MAX_DIM 2000

/* Support functions */
#define IVFINCRES_DISTANCE_PROC 1
#define IVFINCRES_NORM_PROC 2
#define IVFINCRES_KMEANS_DISTANCE_PROC 3
#define IVFINCRES_KMEANS_NORM_PROC 4
#define IVFINCRES_TYPE_INFO_PROC 5
#define IVFINCRES_NPROCS 5

#define IVFINCRES_VERSION	1
#define IVFINCRES_VERSION_INCLUDE 2
#define IVFINCRES_MAGIC_NUMBER 0x14FF1A8
#define IVFINCRES_PAGE_ID	0xFF86

/* INCLUDE column chains (version-2 indexes). See docs/filtered-ivf.md */
#define IVFINCRES_MAX_INCLUDE_COLS	(INDEX_MAX_KEYS - 1)
#define IVFINCRES_MAX_INCLUDE_WIDTH	512

/* Preserved page numbers */
#define IVFINCRES_METAPAGE_BLKNO	0
#define IVFINCRES_HEAD_BLKNO		1	/* first list page */

/* IVFFlat parameters */
#define IVFINCRES_DEFAULT_LISTS	100
#define IVFINCRES_MIN_LISTS		1
#define IVFINCRES_MAX_LISTS		32768
#define IVFINCRES_DEFAULT_PROBES	-1

/* Build phases */
/* PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE is 1 */
#define PROGRESS_IVFINCRES_PHASE_KMEANS	2
#define PROGRESS_IVFINCRES_PHASE_ASSIGN	3
#define PROGRESS_IVFINCRES_PHASE_LOAD		4

#define IVFINCRES_LIST_SIZE(size)	add_size(offsetof(IvfincresListData, center), size)

#define IvfincresPageGetOpaque(page)	((IvfincresPageOpaque) PageGetSpecialPointer(page))
#define IvfincresPageGetOpaqueV2(page) ((IvfincresPageOpaqueDataV2 *) PageGetSpecialPointer(page))
#define IvfincresPageGetMeta(page)	((IvfincresMetaPageData *) PageGetContents(page))

#ifdef IVFINCRES_BENCH
#define IvfincresBench(name, code) \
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
#define IvfincresBench(name, code) (code)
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
extern int	ivfincres_probes;
extern int	ivfincres_iterative_scan;
extern int	ivfincres_max_probes;

typedef enum IvfincresIterativeScanMode
{
	IVFINCRES_ITERATIVE_SCAN_OFF,
	IVFINCRES_ITERATIVE_SCAN_RELAXED
}			IvfincresIterativeScanMode;

typedef struct VectorArrayData
{
	int			length;
	int			capacity;
	Size		itemsize;
	char	   *items;
}			VectorArrayData;

typedef VectorArrayData * VectorArray;

typedef struct ListInfo
{
	BlockNumber blkno;
	OffsetNumber offno;
}			ListInfo;

/* IVFFlat index options */
typedef struct IvfincresOptions
{
	int32		vl_len_;		/* varlena header (do not touch directly!) */
	int			lists;			/* number of lists */
}			IvfincresOptions;

typedef struct IvfincresSpool
{
	Tuplesortstate *sortstate;
	Relation	heap;
	Relation	index;
}			IvfincresSpool;

typedef struct IvfincresShared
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

#ifdef IVFINCRES_KMEANS_DEBUG
	double		inertia;
#endif
}			IvfincresShared;

#define ParallelTableScanFromIvfincresShared(shared) \
	(ParallelTableScanDesc) ((char *) (shared) + BUFFERALIGN(sizeof(IvfincresShared)))

typedef struct IvfincresLeader
{
	ParallelContext *pcxt;
	int			nparticipanttuplesorts;
	IvfincresShared *ivfshared;
	Sharedsort *sharedsort;
	Snapshot	snapshot;
	char	   *ivfcenters;
	WalUsage   *walusage;
	BufferUsage *bufferusage;
}			IvfincresLeader;

typedef struct IvfincresTypeInfo
{
	const char *typeName;
	int			maxDimensions;
	Datum		(*dimensions) (PG_FUNCTION_ARGS);
	Datum		(*normalize) (PG_FUNCTION_ARGS);
	Size		(*itemSize) (int dimensions);
	void		(*updateCenter) (Pointer v, int dimensions, float *x);
	void		(*sumCenter) (Pointer v, int dimensions, float *x);
}			IvfincresTypeInfo;

typedef struct IvfincresBuildState
{
	/* Info */
	Relation	heap;
	Relation	index;
	IndexInfo  *indexInfo;
	const		IvfincresTypeInfo *typeInfo;
	TupleDesc	tupdesc;

	/* Settings */
	int			dimensions;
	int			lists;
	int			includeCount;	/* 0 keeps a version-1 index */
	int			version;
	uint16		includeWidth[IVFINCRES_MAX_INCLUDE_COLS];
	TupleDesc	vectorDesc;		/* one-attribute descriptor for the vector */
	TupleDesc  *includeDescs;	/* one-attribute descriptors, version 2 */

	/* Statistics */
	double		indtuples;
	double		reltuples;

	/* Support functions */
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	FmgrInfo   *kmeansnormprocinfo;
	Oid			collation;

	/* Variables */
	VectorArray samples;
	VectorArray centers;
	ListInfo   *listInfo;
	Size		itemsize;

#ifdef IVFINCRES_KMEANS_DEBUG
	double		inertia;
	double	   *listSums;
	int		   *listCounts;
#endif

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
	IvfincresLeader *ivfleader;
}			IvfincresBuildState;

typedef struct IvfincresMetaPageData
{
	uint32		magicNumber;
	uint32		version;
	uint16		dimensions;
	uint16		lists;
}			IvfincresMetaPageData;

typedef IvfincresMetaPageData * IvfincresMetaPage;

typedef struct IvfincresPageOpaqueData
{
	BlockNumber nextblkno;
	uint16		unused;
	uint16		page_id;		/* for identification of IVFFlat indexes */
}			IvfincresPageOpaqueData;

typedef IvfincresPageOpaqueData * IvfincresPageOpaque;

typedef struct IvfincresListData
{
	BlockNumber startPage;
	BlockNumber insertPage;
	Vector		center;
}			IvfincresListData;

typedef IvfincresListData * IvfincresList;

typedef struct IvfincresMetaPageDataV2
{
	uint32		magicNumber;
	uint32		version;		/* IVFINCRES_VERSION_INCLUDE */
	uint16		dimensions;
	uint16		lists;
	uint16		includeCount;	/* 1 .. IVFINCRES_MAX_INCLUDE_COLS */
	uint16		includeWidth[IVFINCRES_MAX_INCLUDE_COLS]; /* acceptance bound,
														 * bytes. Slots at and
														 * above includeCount
														 * are zero. */
}			IvfincresMetaPageDataV2;

typedef struct IvfincresIncludeChain
{
	BlockNumber startPage;
	BlockNumber insertPage;
}			IvfincresIncludeChain;

typedef struct IvfincresListDataV2
{
	BlockNumber startPage;		/* vector entry chain */
	BlockNumber insertPage;
	BlockNumber dirStartPage;	/* vector-page directory */
	BlockNumber residualStartPage;	/* residual chain, sorted by L2 residual */
	BlockNumber residualInsertPage;
	uint32		entry_hwm;		/* next entry_id to allocate; never decreases */
	uint32		live_count;		/* live vector entries in this list */
	/* IvfincresIncludeChain includeChains[includeCount] follows.
	 * The center Vector follows those, at a MAXALIGN offset. */
}			IvfincresListDataV2;

typedef struct IvfincresResidualItem
{
	float4		residual;		/* ||x - center||, not squared */
	uint32		entry_id;
	BlockNumber blkno;
	OffsetNumber offno;
	ItemPointerData tid;
}			IvfincresResidualItem;

typedef struct IvfincresPageOpaqueDataV2
{
	BlockNumber nextblkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		page_id;		/* IVFINCRES_PAGE_ID */
}			IvfincresPageOpaqueDataV2;

typedef struct IvfincresEntryHeader
{
	uint32		entry_id;
	/* IndexTuple bytes follow immediately. There is no tuple member. */
}			IvfincresEntryHeader;

typedef struct IvfincresVectorDirEntry
{
	BlockNumber blkno;
	uint32		min_entry_id;
	uint32		max_entry_id;
	uint16		live_items;
	uint16		unused;
}			IvfincresVectorDirEntry;

typedef struct IvfincresMetaInfo
{
	uint32		version;
	int			lists;
	int			dimensions;
	int			includeCount;
	uint16		includeWidth[IVFINCRES_MAX_INCLUDE_COLS];
}			IvfincresMetaInfo;

/*
 * Installed by IvfincresIncludeScan. The access method does not free the
 * ExprStates. ivfincresrescan does not touch this, and does not touch
 * so->prefilter either.
 */
typedef struct IvfincresIncludeColumn
{
	AttrNumber	indexAttno;		/* 2 .. includeCount + 1 */
	int			chainIndex;		/* slot in includeChains[] */
	TupleDesc	tupdesc;		/* one attribute */
	TupleTableSlot *slot;
}			IvfincresIncludeColumn;

typedef enum IvfincresIncludeNodeKind
{
	IVFINCRES_INCLUDE_LEAF = 1,
	IVFINCRES_INCLUDE_AND = 2,
	IVFINCRES_INCLUDE_OR = 3
}			IvfincresIncludeNodeKind;

typedef struct IvfincresIncludeNode
{
	IvfincresIncludeNodeKind kind;
	int			chainIndex;		/* IVFINCRES_INCLUDE_LEAF: slot in includeChains[] */
	ExprState  *qual;			/* IVFINCRES_INCLUDE_LEAF: compiled predicate */
	int			nchildren;		/* IVFINCRES_INCLUDE_AND / IVFINCRES_INCLUDE_OR */
	struct IvfincresIncludeNode *children;
}			IvfincresIncludeNode;

typedef struct IvfincresIncludeFilter
{
	int			ncolumns;		/* includeCount */
	IvfincresIncludeNode *root;	/* NULL if no filter */
	IvfincresIncludeColumn columns[IVFINCRES_MAX_INCLUDE_COLS];
	ExprContext *econtext;
	const char *fallbackReason; /* NULL, "memory", or "disabled" */
}			IvfincresIncludeFilter;

/* Bytes before the center. includeCount comes from the metapage. */
static inline Size
IvfincresListHeaderBytes(int includeCount)
{
	return MAXALIGN(sizeof(IvfincresListDataV2) + includeCount * sizeof(IvfincresIncludeChain));
}

static inline IvfincresIncludeChain *
IvfincresListGetChains(IvfincresListDataV2 *list)
{
	return (IvfincresIncludeChain *) ((char *) list + sizeof(IvfincresListDataV2));
}

static inline Vector *
IvfincresListGetCenter(IvfincresListDataV2 *list, int includeCount)
{
	return (Vector *) ((char *) list + IvfincresListHeaderBytes(includeCount));
}

static inline uint32
IvfincresEntryGetId(Item item)
{
	return ((IvfincresEntryHeader *) item)->entry_id;
}

static inline IndexTuple
IvfincresEntryGetTuple(Item item)
{
	return (IndexTuple) ((char *) item + sizeof(uint32));
}

/* Stored item length: header plus the index tuple, maxaligned. */
static inline Size
IvfincresEntrySize(IndexTuple itup)
{
	return MAXALIGN(sizeof(uint32) + IndexTupleSize(itup));
}

typedef struct IvfincresScanList
{
	pairingheap_node ph_node;
	BlockNumber startPage;
	BlockNumber lastContiguousPage;
	BlockNumber listBlkno;
	OffsetNumber listOffno;
	double		distance;
}			IvfincresScanList;

typedef struct IvfincresBinaryNode
{
	ItemPointerData heaptid;
	double		distance;
}			IvfincresBinaryNode;

typedef struct IvfincresBinaryHeap
{
	IvfincresBinaryNode *nodes;
	int			length;
	int			capacity;
}			IvfincresBinaryHeap;

typedef struct IvfincresScanOpaqueData
{
	const		IvfincresTypeInfo *typeInfo;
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

	/* Support functions */
	FmgrInfo   *procinfo;
	FmgrInfo   *normprocinfo;
	Oid			collation;
	Datum		(*distfunc) (FmgrInfo *flinfo, Oid collation, Datum arg1, Datum arg2);

	/* Stream */
#ifdef IVFINCRES_USE_READ_STREAM
	ReadStream *stream;
	BlockNumber searchPage;
	BlockNumber lastContiguousPage;
#endif

	/* Lists */
	IvfincresScanList *lists;
	int			listsCount;
	int			listsVisited;
	pairingheap *listsHeap;

	/* Items */
	bool		useHeap;
	int			maxHeapItems;
	IvfincresBinaryHeap itemsHeap;
	IvfincresBinaryHeap resultHeap;
	Tuplesortstate *sortstate;
	TupleDesc	tupdesc;
	TupleTableSlot *vslot;
	TupleTableSlot *mslot;

	/* Pre-filter installed by the IvfPrefilterScan custom node (may be NULL) */
	IvfincresPrefilter *prefilter;

	/* Include-column filter installed by IvfincresIncludeScan (may be NULL) */
	IvfincresIncludeFilter *includeFilter;

	/* Residual search state (L2 & Cosine INCLUDE indexes) */
	bool		useResidual;
	float	   *centerScratch;
	void	   *residualState;
}			IvfincresScanOpaqueData;

typedef IvfincresScanOpaqueData * IvfincresScanOpaque;

#define VECTOR_ARRAY_SIZE(_length, _size) add_size(sizeof(VectorArrayData), mul_size(_length, MAXALIGN(_size)))

/* Use functions instead of macros to avoid double evaluation */

static inline Pointer
VectorArrayGet(VectorArray arr, int offset)
{
	/* Safety check */
	if (offset < 0 || offset >= arr->length)
		elog(ERROR, "index out of bounds");

	return ((char *) arr->items) + (offset * arr->itemsize);
}

static inline void
VectorArraySetUncheckedLength(VectorArray arr, int offset, Pointer val)
{
	Size		size = VARSIZE_ANY(val);

	/* Safety check */
	if (offset < 0 || offset >= arr->capacity)
		elog(ERROR, "index out of bounds");

	/* Safety check */
	if (size > arr->itemsize)
		elog(ERROR, "item too large");

	memcpy(((char *) arr->items) + (offset * arr->itemsize), val, size);
}

static inline void
VectorArraySet(VectorArray arr, int offset, Pointer val)
{
	/* Safety check */
	if (offset >= arr->length)
		elog(ERROR, "index out of bounds");

	VectorArraySetUncheckedLength(arr, offset, val);
}

static inline void
VectorArrayAdd(VectorArray arr, Pointer val)
{
	VectorArraySetUncheckedLength(arr, arr->length, val);
	arr->length++;
}

/* Methods */
VectorArray IvfincresVectorArrayInit(int capacity, Size itemsize);
void		IvfincresVectorArrayFree(VectorArray arr);
void		IvfincresKmeans(Relation index, VectorArray samples, VectorArray centers, int dimensions, const IvfincresTypeInfo * typeInfo, Size memoryUsed);
FmgrInfo   *IvfincresOptionalProcInfo(Relation index, uint16 procnum);
Datum		IvfincresNormValue(const IvfincresTypeInfo * typeInfo, Oid collation, Datum value);
bool		IvfincresCheckNorm(FmgrInfo *procinfo, Oid collation, Datum value);
void		IvfincresNormVectors(const IvfincresTypeInfo * typeInfo, Oid collation, VectorArray arr, int dimensions, MemoryContext tmpCtx);
void		IvfincresCheckMemoryUsage(Size totalSize);
int			IvfincresGetLists(Relation index);
int			IvfincresGetProbes(int lists);
void		IvfincresGetMetaPageInfo(Relation index, int *lists, int *dimensions);
void		IvfincresReadMeta(Relation index, IvfincresMetaInfo *meta);
void		IvfincresUpdateList(Relation index, ListInfo listInfo, BlockNumber insertPage, BlockNumber originalInsertPage, BlockNumber startPage, ForkNumber forkNum);
void		IvfincresWriteListV2(Relation index, ListInfo listInfo, int includeCount, BlockNumber startPage, BlockNumber insertPage, BlockNumber dirStartPage, BlockNumber residualStartPage, BlockNumber residualInsertPage, uint32 entry_hwm, uint32 live_count, IvfincresIncludeChain *chains, ForkNumber forkNum);
bool		IvfincresIsL2Opclass(Relation index);
PGDLLEXPORT Datum vector_l2_squared_distance(PG_FUNCTION_ARGS);
PGDLLEXPORT Datum vector_negative_inner_product(PG_FUNCTION_ARGS);
void		IvfincresCommitBuffer(Buffer buf, GenericXLogState *state);
void		IvfincresAppendPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, ForkNumber forkNum, int version);
Buffer		IvfincresNewBuffer(Relation index, ForkNumber forkNum);
void		IvfincresInitPage(Buffer buf, Page page, int version);
void		IvfincresInitRegisterPage(Relation index, Buffer *buf, Page *page, GenericXLogState **state, int version);
Size		IvfincresMaxItemSize(int version);
void		IvfincresPageOpaqueAdd(Page page, uint32 entry_id);
void		IvfincresPageOpaqueRecompute(Page page);
Datum		IvfincresPrepareIncludeDatum(Form_pg_attribute att, Datum value, bool isnull);
TupleDesc	IvfincresOneColumnDesc(Relation index, AttrNumber attnum);
IndexTuple	IvfincresFormColumnTuple(TupleDesc desc, Datum value, bool isnull, ItemPointer tid);
char	   *IvfincresFormEntryItem(uint32 entry_id, IndexTuple itup, Size *itemsz);
Size		IvfincresIncludeMemBudget(void);
void		IvfincresInit(void);
void		IvfincresCheckDim(int expected, const IvfincresTypeInfo * typeInfo, Oid collation, Datum value);
const		IvfincresTypeInfo *IvfincresGetTypeInfo(Relation index);
PGDLLEXPORT void IvfincresParallelBuildMain(dsm_segment *seg, shm_toc *toc);

/* Index access methods */
IndexBuildResult *ivfincresbuild(Relation heap, Relation index, IndexInfo *indexInfo);
void		ivfincresbuildempty(Relation index);
bool		ivfincresinsert(Relation index, Datum *values, bool *isnull, ItemPointer heap_tid, Relation heap, IndexUniqueCheck checkUnique, bool indexUnchanged, IndexInfo *indexInfo);
IndexBulkDeleteResult *ivfincresbulkdelete(IndexVacuumInfo *info, IndexBulkDeleteResult *stats, IndexBulkDeleteCallback callback, void *callback_state);
IndexBulkDeleteResult *ivfincresvacuumcleanup(IndexVacuumInfo *info, IndexBulkDeleteResult *stats);
IndexScanDesc ivfincresbeginscan(Relation index, int nkeys, int norderbys);
void		ivfincresrescan(IndexScanDesc scan, ScanKey keys, int nkeys, ScanKey orderbys, int norderbys);
bool		ivfincresgettuple(IndexScanDesc scan, ScanDirection dir);
void		ivfincresendscan(IndexScanDesc scan);
void		IvfincresScanSetIncludeFilter(IndexScanDesc scan, IvfincresIncludeFilter *filter);
void		IvfincresScanSetPrefilter(IndexScanDesc scan, IvfincresPrefilter * pf);

#endif
