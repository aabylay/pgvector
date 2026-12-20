#include "postgres.h"

#include <float.h>
#include <math.h>

#include "access/amapi.h"
#include "access/amvalidate.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/reloptions.h"
#include "catalog/pg_amop.h"
#include "catalog/pg_amproc.h"
#include "catalog/pg_opclass.h"
#include "commands/progress.h"
#include "commands/vacuum.h"
#include "fmgr.h"
#include "ivfincrabitq.h"
#include "ivfincrabitqinclude.h"
#include "nodes/pg_list.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "utils/catcache.h"
#include "utils/float.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/regproc.h"
#include "utils/relcache.h"
#include "utils/selfuncs.h"
#include "utils/spccache.h"
#include "utils/syscache.h"
#include "vector.h"

#if PG_VERSION_NUM < 180000
#include "catalog/pg_opfamily.h"
#endif

int			ivfincrabitq_probes = IVFINCRABITQ_DEFAULT_PROBES;
int			ivfincrabitq_iterative_scan = IVFINCRABITQ_ITERATIVE_SCAN_OFF;
int			ivfincrabitq_max_probes = IVFINCRABITQ_MAX_LISTS;
bool		ivfincrabitq_sketch = true;
double		ivfincrabitq_epsilon = IVFINCRABITQ_DEFAULT_EPSILON;
static relopt_kind ivfincrabitq_relopt_kind;

static const struct config_enum_entry ivfincrabitq_iterative_scan_options[] = {
	{"off", IVFINCRABITQ_ITERATIVE_SCAN_OFF, false},
	{"relaxed_order", IVFINCRABITQ_ITERATIVE_SCAN_RELAXED, false},
	{NULL, 0, false}
};

/*
 * Check probes variable
 */
static bool
IvfincrabitqCheckProbes(int *newval, void **extra, GucSource source)
{
	/* Reserve zero for possibly disabling index scans in future */
	return *newval != 0;
}

/*
 * Initialize index options and variables
 */
void
IvfincrabitqInit(void)
{
	ivfincrabitq_relopt_kind = add_reloption_kind();
	add_int_reloption(ivfincrabitq_relopt_kind, "lists", "Number of inverted lists",
					  IVFINCRABITQ_DEFAULT_LISTS, IVFINCRABITQ_MIN_LISTS, IVFINCRABITQ_MAX_LISTS, AccessExclusiveLock);

	DefineCustomIntVariable("ivfincrabitq.probes", "Sets the number of probes",
							"-1 means use sqrt(lists).", &ivfincrabitq_probes,
							IVFINCRABITQ_DEFAULT_PROBES, -1, IVFINCRABITQ_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, IvfincrabitqCheckProbes, NULL, NULL);

	DefineCustomEnumVariable("ivfincrabitq.iterative_scan", "Sets the mode for iterative scans",
							 NULL, &ivfincrabitq_iterative_scan,
							 IVFINCRABITQ_ITERATIVE_SCAN_OFF, ivfincrabitq_iterative_scan_options, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincrabitq.max_probes", "Sets the max number of probes for iterative scans",
							NULL, &ivfincrabitq_max_probes,
							IVFINCRABITQ_MAX_LISTS, IVFINCRABITQ_MIN_LISTS, IVFINCRABITQ_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincrabitq.include_filter", "Enables included-column filtering for ivfincrabitq scans",
							 NULL, &ivfincrabitq_include_filter,
							 true, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincrabitq.include_mem", "Sets the memory budget for the included-column passing set",
							"-1 means use work_mem.", &ivfincrabitq_include_mem,
							-1, -1, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB | GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincrabitq.sketch", "Enables RaBitQ sketch pruning for ivfincrabitq scans",
							 NULL, &ivfincrabitq_sketch,
							 true, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomRealVariable("ivfincrabitq.epsilon", "Sets the RaBitQ error bound width",
							 NULL, &ivfincrabitq_epsilon,
							 IVFINCRABITQ_DEFAULT_EPSILON, 0.0, 1.0e9, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	MarkGUCPrefixReserved("ivfincrabitq");
}

/*
 * Get the name of index build phase
 */
static char *
ivfincrabitqbuildphasename(int64 phasenum)
{
	switch (phasenum)
	{
		case PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE:
			return "initializing";
		case PROGRESS_IVFINCRABITQ_PHASE_KMEANS:
			return "performing k-means";
		case PROGRESS_IVFINCRABITQ_PHASE_ASSIGN:
			return "assigning tuples";
		case PROGRESS_IVFINCRABITQ_PHASE_LOAD:
			return "loading tuples";
		default:
			return NULL;
	}
}

/*
 * Shared index-work cost model (§10) used by both amcostestimate (sigmaPush = 1,
 * nleaves = 0) and IvfincrabitqIncludeScan.
 */
Cost
IvfincrabitqEstimateStartupCost(PlannerInfo *root, RelOptInfo *rel,
								IndexOptInfo *indexInfo,
								int lists, int dimensions,
								int sketchDims, int sketchWords,
								int includeCount,
								double sigmaPush, double sigmaAll,
								int nleaves, double chainBytes,
								List *indexorderbys,
								double *expectedListsOut)
{
	bool		iterative = ivfincrabitq_iterative_scan != IVFINCRABITQ_ITERATIVE_SCAN_OFF;
	int			lcount = Max(lists, 1);
	int			probes = Max(IvfincrabitqGetProbes(lcount), 1);
	int			batch = Min(probes, lcount);
	int			cap;
	double		N = Max(rel->tuples, 0.0);
	double		C = N / (double) lcount;
	double		k = 0.0;
	bool		hasLimit = false;
	double		P;
	double		spc_seq_page_cost;
	double		spc_random_page_cost;
	QualCost	orderbyCost = {0};
	double		costDistance;
	double		costSketch;
	double		rotate;
	double		sketchItemBytes;
	double		sketchIo;
	double		listItemSize;
	double		centerIo;
	double		costFilter;
	double		localPageCost;
	double		nPass;
	double		nExact;
	Cost		startup;

	if (iterative)
		cap = Min(Max(ivfincrabitq_max_probes, probes), lcount);
	else
		cap = batch;

	if (sigmaPush < 0.0)
		sigmaPush = 0.0;
	if (sigmaPush > 1.0)
		sigmaPush = 1.0;
	if (sigmaAll < 0.0)
		sigmaAll = 0.0;
	if (sigmaAll > 1.0)
		sigmaAll = 1.0;

	if (root->tuple_fraction >= 1.0)
	{
		k = root->tuple_fraction;
		hasLimit = true;
	}
	else if (root->tuple_fraction > 0.0)
	{
		k = root->tuple_fraction * rel->rows;
		hasLimit = true;
	}

	if (!iterative)
		P = (double) batch;
	else if (!hasLimit)
		P = (double) cap;
	else
	{
		double		praw = ceil(k / Max(sigmaAll * C, 1.0e-6));

		P = Min((double) cap, (double) batch * ceil(praw / (double) Max(batch, 1)));
	}

	if (expectedListsOut != NULL)
		*expectedListsOut = P;

	get_tablespace_page_costs(indexInfo->reltablespace, &spc_random_page_cost, &spc_seq_page_cost);
	if (indexorderbys != NIL)
		cost_qual_eval(&orderbyCost, indexorderbys, root);

	costDistance = (double) Max(dimensions, 1) * cpu_operator_cost;
	costSketch = ((double) Max(sketchDims, 1) / 16.0) * cpu_operator_cost;
	rotate = (double) Max(dimensions, 1) * costDistance;
	sketchItemBytes = (double) IvfincrabitqSketchItemSize(Max(sketchWords, 1));
	sketchIo = (P * C * sketchItemBytes) / (double) BLCKSZ * spc_seq_page_cost;

	listItemSize = (double) MAXALIGN(IvfincrabitqListHeaderBytes(includeCount) +
									 VECTOR_SIZE(Max(dimensions, 1)));
	centerIo = ((double) lcount * listItemSize) / (double) BLCKSZ * spc_seq_page_cost;

	if (nleaves > 0)
		costFilter = (double) nleaves * cpu_operator_cost +
			(chainBytes / (double) BLCKSZ) * spc_seq_page_cost;
	else
		costFilter = 0.0;

	localPageCost = spc_seq_page_cost + 0.5 * (spc_random_page_cost - spc_seq_page_cost);
	nPass = P * C * sigmaPush;
	nExact = hasLimit ? Min(nPass, 3.0 * k) : nPass;

	startup = orderbyCost.startup + orderbyCost.per_tuple +
		centerIo + rotate +
		P * C * costFilter +
		sketchIo +
		nPass * costSketch +
		nExact * (localPageCost + costDistance);

	if (startup < 1.0e-10)
		startup = 1.0e-10;

	return startup;
}

/*
 * Estimate the cost of an index scan
 */
static void
ivfincrabitqcostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
						 Cost *indexStartupCost, Cost *indexTotalCost,
						 Selectivity *indexSelectivity, double *indexCorrelation,
						 double *indexPages)
{
	IndexOptInfo *indexInfo = path->indexinfo;
	RelOptInfo *rel = path->path.parent;
	GenericCosts costs = {0};
	IvfincrabitqMetaInfo meta;
	double		sigmaAll;
	Cost		startup;

	if (path->indexorderbys == NIL || (root->tuple_fraction <= 0 && enable_seqscan))
	{
		*indexStartupCost = get_float8_infinity();
		*indexTotalCost = get_float8_infinity();
		*indexSelectivity = 0;
		*indexCorrelation = 0;
		*indexPages = 0;
#if PG_VERSION_NUM >= 180000
		path->path.disabled_nodes = 2;
#endif
		return;
	}

	genericcostestimate(root, path, loop_count, &costs);

	if (!indexInfo->hypothetical)
	{
		Relation	index;

		index = index_open(indexInfo->indexoid, NoLock);
		IvfincrabitqReadMeta(index, &meta);
		index_close(index, NoLock);
	}
	else
	{
		memset(&meta, 0, sizeof(meta));
		meta.lists = IVFINCRABITQ_DEFAULT_LISTS;
		meta.dimensions = 128;
		meta.sketchDims = 128;
		meta.sketchWords = 2;
	}

	sigmaAll = clauselist_selectivity(root, rel->baserestrictinfo,
									  (int) rel->relid, JOIN_INNER, NULL);

	startup = IvfincrabitqEstimateStartupCost(root, rel, indexInfo,
											  meta.lists, meta.dimensions,
											  meta.sketchDims, meta.sketchWords,
											  meta.includeCount,
											  1.0, sigmaAll, 0, 0.0,
											  path->indexorderbys, NULL);

	*indexStartupCost = startup;
	*indexTotalCost = startup;
	*indexSelectivity = costs.indexSelectivity;
	*indexCorrelation = costs.indexCorrelation;
	*indexPages = costs.numIndexPages;
}

/*
 * Parse and validate the reloptions
 */
static bytea *
ivfincrabitqoptions(Datum reloptions, bool validate)
{
	static const relopt_parse_elt tab[] = {
		{"lists", RELOPT_TYPE_INT, offsetof(IvfincrabitqOptions, lists)},
	};

	return (bytea *) build_reloptions(reloptions, validate,
									  ivfincrabitq_relopt_kind,
									  sizeof(IvfincrabitqOptions),
									  tab, lengthof(tab));
}

/*
 * Check whether access method, index, or column has property
 */
static bool
ivfincrabitqproperty(Oid index_oid, int attno, IndexAMProperty prop, const char *propname, bool *res, bool *isnull)
{
	if (attno == 0 || prop != AMPROP_DISTANCE_ORDERABLE)
		return false;

	*res = attno == 1;
	*isnull = false;
	return true;
}

/*
 * Validate catalog entries for the specified operator class
 */
static bool
ivfincrabitqvalidate(Oid opclassoid)
{
	bool		result = true;
	HeapTuple	classtup;
	Form_pg_opclass classform;
	Oid			opcintype;
	char	   *opclassname;
	Oid			opfamilyoid;
#if PG_VERSION_NUM < 180000
	HeapTuple	familytup;
	Form_pg_opfamily familyform;
#endif
	char	   *opfamilyname;
	CatCList   *proclist;
	CatCList   *oprlist;
	List	   *grouplist;
	OpFamilyOpFuncGroup *opclassgroup;
	ListCell   *lc;

	classtup = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclassoid));
	if (!HeapTupleIsValid(classtup))
		elog(ERROR, "cache lookup failed for operator class %u", opclassoid);
	classform = (Form_pg_opclass) GETSTRUCT(classtup);
	opcintype = classform->opcintype;
	opclassname = NameStr(classform->opcname);

	opfamilyoid = classform->opcfamily;
#if PG_VERSION_NUM >= 180000
	opfamilyname = get_opfamily_name(opfamilyoid, false);
#else
	familytup = SearchSysCache1(OPFAMILYOID, ObjectIdGetDatum(opfamilyoid));
	if (!HeapTupleIsValid(familytup))
		elog(ERROR, "cache lookup failed for operator family %u", opfamilyoid);
	familyform = (Form_pg_opfamily) GETSTRUCT(familytup);
	opfamilyname = NameStr(familyform->opfname);
#endif

	oprlist = SearchSysCacheList1(AMOPSTRATEGY, ObjectIdGetDatum(opfamilyoid));
	proclist = SearchSysCacheList1(AMPROCNUM, ObjectIdGetDatum(opfamilyoid));

	for (int i = 0; i < proclist->n_members; i++)
	{
		HeapTuple	proctup = &proclist->members[i]->tuple;
		Form_pg_amproc procform = (Form_pg_amproc) GETSTRUCT(proctup);
		bool		ok;

		if (procform->amproclefttype != procform->amprocrighttype)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains support function %s with different left and right input types",
							opfamilyname, "ivfincrabitq",
							format_procedure(procform->amproc))));
			result = false;
		}

		if (procform->amproclefttype != opcintype)
			continue;

		switch (procform->amprocnum)
		{
			case IVFINCRABITQ_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRABITQ_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			case IVFINCRABITQ_KMEANS_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRABITQ_KMEANS_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			default:
				ereport(INFO,
						(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
						 errmsg("operator family \"%s\" of access method %s contains function %s with invalid support number %d",
								opfamilyname, "ivfincrabitq",
								format_procedure(procform->amproc),
								procform->amprocnum)));
				result = false;
				continue;
		}

		if (!ok)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains function %s with wrong signature for support number %d",
							opfamilyname, "ivfincrabitq",
							format_procedure(procform->amproc),
							procform->amprocnum)));
			result = false;
		}
	}

	for (int i = 0; i < oprlist->n_members; i++)
	{
		HeapTuple	oprtup = &oprlist->members[i]->tuple;
		Form_pg_amop oprform = (Form_pg_amop) GETSTRUCT(oprtup);

		if (oprform->amopstrategy != 1)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains operator %s with invalid strategy number %d",
							opfamilyname, "ivfincrabitq",
							format_operator(oprform->amopopr),
							oprform->amopstrategy)));
			result = false;
		}

		if (oprform->amoppurpose != AMOP_ORDER || !opfamily_can_sort_type(oprform->amopsortfamily, FLOAT8OID))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains invalid ORDER BY specification for operator %s",
							opfamilyname, "ivfincrabitq",
							format_operator(oprform->amopopr))));
			result = false;
		}

		if (!check_amop_signature(oprform->amopopr, FLOAT8OID, opcintype, opcintype))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains operator %s with wrong signature",
							opfamilyname, "ivfincrabitq",
							format_operator(oprform->amopopr))));
			result = false;
		}
	}

	grouplist = identify_opfamily_groups(oprlist, proclist);
	opclassgroup = NULL;
	foreach(lc, grouplist)
	{
		OpFamilyOpFuncGroup *thisgroup = (OpFamilyOpFuncGroup *) lfirst(lc);

		if (thisgroup->lefttype == opcintype &&
			thisgroup->righttype == opcintype)
			opclassgroup = thisgroup;
	}

	for (int i = 1; i <= IVFINCRABITQ_NPROCS; i++)
	{
		if (opclassgroup && (opclassgroup->functionset & (((int64) 1) << i)) != 0)
			continue;
		if (i == IVFINCRABITQ_NORM_PROC || i == IVFINCRABITQ_KMEANS_NORM_PROC)
			continue;
		ereport(INFO,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("operator class \"%s\" of access method %s is missing support function %d",
						opclassname, "ivfincrabitq", i)));
		result = false;
	}

	ReleaseCatCacheList(proclist);
	ReleaseCatCacheList(oprlist);
#if PG_VERSION_NUM < 180000
	ReleaseSysCache(familytup);
#endif
	ReleaseSysCache(classtup);

	return result;
}

/*
 * Define index handler
 */
FUNCTION_PREFIX PG_FUNCTION_INFO_V1(ivfincrabitqhandler);
Datum
ivfincrabitqhandler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
	static const IndexAmRoutine amroutine = {
		.type = T_IndexAmRoutine,
		.amstrategies = 0,
		.amsupport = IVFINCRABITQ_NPROCS,
		.amoptsprocnum = 0,
		.amcanorder = false,
		.amcanorderbyop = true,
		.amcanhash = false,
		.amconsistentequality = false,
		.amconsistentordering = false,
		.amcanbackward = false,
		.amcanunique = false,
		.amcanmulticol = false,
		.amoptionalkey = true,
		.amsearcharray = false,
		.amsearchnulls = false,
		.amstorage = false,
		.amclusterable = false,
		.ampredlocks = false,
		.amcanparallel = false,
		.amcanbuildparallel = true,
		.amcaninclude = true,
		.amusemaintenanceworkmem = false,
		.amsummarizing = false,
		.amparallelvacuumoptions = VACUUM_OPTION_PARALLEL_BULKDEL,
		.amkeytype = InvalidOid,

		.ambuild = ivfincrabitqbuild,
		.ambuildempty = ivfincrabitqbuildempty,
		.aminsert = ivfincrabitqinsert,
		.aminsertcleanup = NULL,
		.ambulkdelete = ivfincrabitqbulkdelete,
		.amvacuumcleanup = ivfincrabitqvacuumcleanup,
		.amcanreturn = NULL,
		.amcostestimate = ivfincrabitqcostestimate,
		.amgettreeheight = NULL,
		.amoptions = ivfincrabitqoptions,
		.amproperty = ivfincrabitqproperty,
		.ambuildphasename = ivfincrabitqbuildphasename,
		.amvalidate = ivfincrabitqvalidate,
		.amadjustmembers = NULL,
		.ambeginscan = ivfincrabitqbeginscan,
		.amrescan = ivfincrabitqrescan,
		.amgettuple = ivfincrabitqgettuple,
		.amgetbitmap = NULL,
		.amendscan = ivfincrabitqendscan,
		.ammarkpos = NULL,
		.amrestrpos = NULL,
		.amestimateparallelscan = NULL,
		.aminitparallelscan = NULL,
		.amparallelrescan = NULL,
		.amtranslatestrategy = NULL,
		.amtranslatecmptype = NULL,
	};

	PG_RETURN_POINTER(&amroutine);
#else
	IndexAmRoutine *amroutine = makeNode(IndexAmRoutine);

	amroutine->amstrategies = 0;
	amroutine->amsupport = IVFINCRABITQ_NPROCS;
	amroutine->amoptsprocnum = 0;
	amroutine->amcanorder = false;
	amroutine->amcanorderbyop = true;
#if PG_VERSION_NUM >= 180000
	amroutine->amcanhash = false;
	amroutine->amconsistentequality = false;
	amroutine->amconsistentordering = false;
#endif
	amroutine->amcanbackward = false;
	amroutine->amcanunique = false;
	amroutine->amcanmulticol = false;
	amroutine->amoptionalkey = true;
	amroutine->amsearcharray = false;
	amroutine->amsearchnulls = false;
	amroutine->amstorage = false;
	amroutine->amclusterable = false;
	amroutine->ampredlocks = false;
	amroutine->amcanparallel = false;
#if PG_VERSION_NUM >= 170000
	amroutine->amcanbuildparallel = true;
#endif
	amroutine->amcaninclude = true;
	amroutine->amusemaintenanceworkmem = false;
#if PG_VERSION_NUM >= 160000
	amroutine->amsummarizing = false;
#endif
	amroutine->amparallelvacuumoptions = VACUUM_OPTION_PARALLEL_BULKDEL;
	amroutine->amkeytype = InvalidOid;

	amroutine->ambuild = ivfincrabitqbuild;
	amroutine->ambuildempty = ivfincrabitqbuildempty;
	amroutine->aminsert = ivfincrabitqinsert;
#if PG_VERSION_NUM >= 170000
	amroutine->aminsertcleanup = NULL;
#endif
	amroutine->ambulkdelete = ivfincrabitqbulkdelete;
	amroutine->amvacuumcleanup = ivfincrabitqvacuumcleanup;
	amroutine->amcanreturn = NULL;
	amroutine->amcostestimate = ivfincrabitqcostestimate;
#if PG_VERSION_NUM >= 180000
	amroutine->amgettreeheight = NULL;
#endif
	amroutine->amoptions = ivfincrabitqoptions;
	amroutine->amproperty = ivfincrabitqproperty;
	amroutine->ambuildphasename = ivfincrabitqbuildphasename;
	amroutine->amvalidate = ivfincrabitqvalidate;
	amroutine->amadjustmembers = NULL;
	amroutine->ambeginscan = ivfincrabitqbeginscan;
	amroutine->amrescan = ivfincrabitqrescan;
	amroutine->amgettuple = ivfincrabitqgettuple;
	amroutine->amgetbitmap = NULL;
	amroutine->amendscan = ivfincrabitqendscan;
	amroutine->ammarkpos = NULL;
	amroutine->amrestrpos = NULL;

	amroutine->amestimateparallelscan = NULL;
	amroutine->aminitparallelscan = NULL;
	amroutine->amparallelrescan = NULL;

#if PG_VERSION_NUM >= 180000
	amroutine->amtranslatestrategy = NULL;
	amroutine->amtranslatecmptype = NULL;
#endif

	PG_RETURN_POINTER(amroutine);
#endif
}
