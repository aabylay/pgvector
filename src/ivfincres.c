#include "postgres.h"

#include <float.h>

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
#include "ivfincres.h"
#include "ivfincresinclude.h"
#include "nodes/pg_list.h"
#include "optimizer/cost.h"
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

int			ivfincres_probes = IVFINCRES_DEFAULT_PROBES;
int			ivfincres_iterative_scan = IVFINCRES_ITERATIVE_SCAN_OFF;
int			ivfincres_max_probes = IVFINCRES_MAX_LISTS;
bool		ivfincres_prefilter = false;
int			ivfincres_prefilter_mem = -1;
static relopt_kind ivfincres_relopt_kind;

static const struct config_enum_entry ivfincres_iterative_scan_options[] = {
	{"off", IVFINCRES_ITERATIVE_SCAN_OFF, false},
	{"relaxed_order", IVFINCRES_ITERATIVE_SCAN_RELAXED, false},
	{NULL, 0, false}
};

/*
 * Check probes variable
 */
static bool
IvfincresCheckProbes(int *newval, void **extra, GucSource source)
{
	/* Reserve zero for possibly disabling index scans in future */
	return *newval != 0;
}

/*
 * Initialize index options and variables
 */
void
IvfincresInit(void)
{
	ivfincres_relopt_kind = add_reloption_kind();
	add_int_reloption(ivfincres_relopt_kind, "lists", "Number of inverted lists",
					  IVFINCRES_DEFAULT_LISTS, IVFINCRES_MIN_LISTS, IVFINCRES_MAX_LISTS, AccessExclusiveLock);

	DefineCustomIntVariable("ivfincres.probes", "Sets the number of probes",
							"-1 means use sqrt(lists).", &ivfincres_probes,
							IVFINCRES_DEFAULT_PROBES, -1, IVFINCRES_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, IvfincresCheckProbes, NULL, NULL);

	DefineCustomEnumVariable("ivfincres.iterative_scan", "Sets the mode for iterative scans",
							 NULL, &ivfincres_iterative_scan,
							 IVFINCRES_ITERATIVE_SCAN_OFF, ivfincres_iterative_scan_options, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	/* If this is less than probes, probes is used */
	DefineCustomIntVariable("ivfincres.max_probes", "Sets the max number of probes for iterative scans",
							NULL, &ivfincres_max_probes,
							IVFINCRES_MAX_LISTS, IVFINCRES_MIN_LISTS, IVFINCRES_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincres.prefilter", "Enables B-tree pre-filtering for filtered scans",
							 NULL, &ivfincres_prefilter,
							 true, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincres.prefilter_mem", "Sets the memory budget for the prefilter TID set",
							"-1 means use work_mem.", &ivfincres_prefilter_mem,
							-1, -1, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB | GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincres.include_filter", "Enables included-column filtering for ivfincres scans",
							 NULL, &ivfincres_include_filter,
							 true, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincres.include_mem", "Sets the memory budget for the included-column passing set",
							"-1 means use work_mem.", &ivfincres_include_mem,
							-1, -1, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB | GUC_EXPLAIN, NULL, NULL, NULL);

	MarkGUCPrefixReserved("ivfincres");
}

/*
 * Get the name of index build phase
 */
static char *
ivfincresbuildphasename(int64 phasenum)
{
	switch (phasenum)
	{
		case PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE:
			return "initializing";
		case PROGRESS_IVFINCRES_PHASE_KMEANS:
			return "performing k-means";
		case PROGRESS_IVFINCRES_PHASE_ASSIGN:
			return "assigning tuples";
		case PROGRESS_IVFINCRES_PHASE_LOAD:
			return "loading tuples";
		default:
			return NULL;
	}
}

/*
 * Estimate the cost of an index scan
 */
static void
ivfincrescostestimate(PlannerInfo *root, IndexPath *path, double loop_count,
					Cost *indexStartupCost, Cost *indexTotalCost,
					Selectivity *indexSelectivity, double *indexCorrelation,
					double *indexPages)
{
	IndexOptInfo *indexInfo = path->indexinfo;
	GenericCosts costs = {0};
	int			lists;
	double		ratio;
	double		sequentialRatio = 0.5;
	double		startupPages;
	double		spc_seq_page_cost;

	/*
	 * Never use index without order, or when planner expects all tuples are
	 * needed and seq scans are enabled, since index scans can return less
	 * tuples (and not all tuples are indexed)
	 */
	if (path->indexorderbys == NIL || (root->tuple_fraction <= 0 && enable_seqscan))
	{
		*indexStartupCost = get_float8_infinity();
		*indexTotalCost = get_float8_infinity();
		*indexSelectivity = 0;
		*indexCorrelation = 0;
		*indexPages = 0;
#if PG_VERSION_NUM >= 180000
		/* See "On disable_cost" thread on pgsql-hackers */
		path->path.disabled_nodes = 2;
#endif
		return;
	}

	genericcostestimate(root, path, loop_count, &costs);

	/* Get lists */
	if (!indexInfo->hypothetical)
	{
		Relation	index;

		index = index_open(indexInfo->indexoid, NoLock);
		IvfincresGetMetaPageInfo(index, &lists, NULL);
		index_close(index, NoLock);
	}
	else
		lists = IVFINCRES_DEFAULT_LISTS;

	/* Get the ratio of lists that we need to visit */
	ratio = (double) IvfincresGetProbes(lists) / lists;
	if (ratio > 1.0)
		ratio = 1.0;

	get_tablespace_page_costs(indexInfo->reltablespace, NULL, &spc_seq_page_cost);

	/* Change some page cost from random to sequential */
	costs.indexTotalCost -= sequentialRatio * costs.numIndexPages * (costs.spc_random_page_cost - spc_seq_page_cost);

	/* Startup cost is cost before returning the first row */
	costs.indexStartupCost += (costs.indexTotalCost - costs.indexStartupCost) * ratio;

	/* Adjust cost if needed since TOAST not included in seq scan cost */
	startupPages = costs.numIndexPages * ratio;
	if (startupPages > indexInfo->rel->pages && ratio < 0.5)
	{
		/* Change rest of page cost from random to sequential */
		costs.indexStartupCost -= (1 - sequentialRatio) * startupPages * (costs.spc_random_page_cost - spc_seq_page_cost);

		/* Remove cost of extra pages */
		costs.indexStartupCost -= (startupPages - indexInfo->rel->pages) * spc_seq_page_cost;
	}

	*indexStartupCost = costs.indexStartupCost;
	*indexTotalCost = costs.indexTotalCost;
	*indexSelectivity = costs.indexSelectivity;
	*indexCorrelation = costs.indexCorrelation;
	*indexPages = costs.numIndexPages;
}

/*
 * Parse and validate the reloptions
 */
static bytea *
ivfincresoptions(Datum reloptions, bool validate)
{
	static const relopt_parse_elt tab[] = {
		{"lists", RELOPT_TYPE_INT, offsetof(IvfincresOptions, lists)},
	};

	return (bytea *) build_reloptions(reloptions, validate,
									  ivfincres_relopt_kind,
									  sizeof(IvfincresOptions),
									  tab, lengthof(tab));
}

/*
 * Check whether access method, index, or column has property
 */
static bool
ivfincresproperty(Oid index_oid, int attno, IndexAMProperty prop, const char *propname, bool *res, bool *isnull)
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
ivfincresvalidate(Oid opclassoid)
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

	/* Fetch opclass information */
	classtup = SearchSysCache1(CLAOID, ObjectIdGetDatum(opclassoid));
	if (!HeapTupleIsValid(classtup))
		elog(ERROR, "cache lookup failed for operator class %u", opclassoid);
	classform = (Form_pg_opclass) GETSTRUCT(classtup);
	opcintype = classform->opcintype;
	opclassname = NameStr(classform->opcname);

	/* Fetch opfamily information */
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

	/* Fetch all operators and support functions of the opfamily */
	oprlist = SearchSysCacheList1(AMOPSTRATEGY, ObjectIdGetDatum(opfamilyoid));
	proclist = SearchSysCacheList1(AMPROCNUM, ObjectIdGetDatum(opfamilyoid));

	/* Check individual support functions */
	for (int i = 0; i < proclist->n_members; i++)
	{
		HeapTuple	proctup = &proclist->members[i]->tuple;
		Form_pg_amproc procform = (Form_pg_amproc) GETSTRUCT(proctup);
		bool		ok;

		/* Check matching left/right types */
		if (procform->amproclefttype != procform->amprocrighttype)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains support function %s with different left and right input types",
							opfamilyname, "ivfincres",
							format_procedure(procform->amproc))));
			result = false;
		}

		if (procform->amproclefttype != opcintype)
			continue;

		/* Check procedure numbers and function signatures */
		switch (procform->amprocnum)
		{
			case IVFINCRES_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRES_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			case IVFINCRES_KMEANS_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRES_KMEANS_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			case IVFINCRES_TYPE_INFO_PROC:
				ok = check_amproc_signature(procform->amproc, INTERNALOID, true, 1, 1, INTERNALOID);
				break;
			default:
				ereport(INFO,
						(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
						 errmsg("operator family \"%s\" of access method %s contains function %s with invalid support number %d",
								opfamilyname, "ivfincres",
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
							opfamilyname, "ivfincres",
							format_procedure(procform->amproc),
							procform->amprocnum)));
			result = false;
		}
	}

	/* Check individual operators */
	for (int i = 0; i < oprlist->n_members; i++)
	{
		HeapTuple	oprtup = &oprlist->members[i]->tuple;
		Form_pg_amop oprform = (Form_pg_amop) GETSTRUCT(oprtup);

		/* Check strategy number */
		if (oprform->amopstrategy != 1)
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains operator %s with invalid strategy number %d",
							opfamilyname, "ivfincres",
							format_operator(oprform->amopopr),
							oprform->amopstrategy)));
			result = false;
		}

		/* Check sort family */
		if (oprform->amoppurpose != AMOP_ORDER || !opfamily_can_sort_type(oprform->amopsortfamily, FLOAT8OID))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains invalid ORDER BY specification for operator %s",
							opfamilyname, "ivfincres",
							format_operator(oprform->amopopr))));
			result = false;
		}

		/* Check operator signature */
		if (!check_amop_signature(oprform->amopopr, FLOAT8OID, opcintype, opcintype))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains operator %s with wrong signature",
							opfamilyname, "ivfincres",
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

	/* Check required support functions */
	for (int i = 1; i <= IVFINCRES_NPROCS; i++)
	{
		if (opclassgroup && (opclassgroup->functionset & (((int64) 1) << i)) != 0)
			continue;
		if (i == IVFINCRES_NORM_PROC || i == IVFINCRES_KMEANS_NORM_PROC || i == IVFINCRES_TYPE_INFO_PROC)
			continue;
		ereport(INFO,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("operator class \"%s\" of access method %s is missing support function %d",
						opclassname, "hnsw", i)));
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
 *
 * See https://www.postgresql.org/docs/current/index-api.html
 */
FUNCTION_PREFIX PG_FUNCTION_INFO_V1(ivfincreshandler);
Datum
ivfincreshandler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
	static const IndexAmRoutine amroutine = {
		.type = T_IndexAmRoutine,
		.amstrategies = 0,
		.amsupport = IVFINCRES_NPROCS,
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

		.ambuild = ivfincresbuild,
		.ambuildempty = ivfincresbuildempty,
		.aminsert = ivfincresinsert,
		.aminsertcleanup = NULL,
		.ambulkdelete = ivfincresbulkdelete,
		.amvacuumcleanup = ivfincresvacuumcleanup,
		.amcanreturn = NULL,
		.amcostestimate = ivfincrescostestimate,
		.amgettreeheight = NULL,
		.amoptions = ivfincresoptions,
		.amproperty = ivfincresproperty,
		.ambuildphasename = ivfincresbuildphasename,
		.amvalidate = ivfincresvalidate,
		.amadjustmembers = NULL,
		.ambeginscan = ivfincresbeginscan,
		.amrescan = ivfincresrescan,
		.amgettuple = ivfincresgettuple,
		.amgetbitmap = NULL,
		.amendscan = ivfincresendscan,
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
	amroutine->amsupport = IVFINCRES_NPROCS;
	amroutine->amoptsprocnum = 0;
	amroutine->amcanorder = false;
	amroutine->amcanorderbyop = true;
#if PG_VERSION_NUM >= 180000
	amroutine->amcanhash = false;
	amroutine->amconsistentequality = false;
	amroutine->amconsistentordering = false;
#endif
	amroutine->amcanbackward = false;	/* can change direction mid-scan */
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
	amroutine->amusemaintenanceworkmem = false; /* not used during VACUUM */
#if PG_VERSION_NUM >= 160000
	amroutine->amsummarizing = false;
#endif
	amroutine->amparallelvacuumoptions = VACUUM_OPTION_PARALLEL_BULKDEL;
	amroutine->amkeytype = InvalidOid;

	/* Interface functions */
	amroutine->ambuild = ivfincresbuild;
	amroutine->ambuildempty = ivfincresbuildempty;
	amroutine->aminsert = ivfincresinsert;
#if PG_VERSION_NUM >= 170000
	amroutine->aminsertcleanup = NULL;
#endif
	amroutine->ambulkdelete = ivfincresbulkdelete;
	amroutine->amvacuumcleanup = ivfincresvacuumcleanup;
	amroutine->amcanreturn = NULL;	/* tuple not included in heapsort */
	amroutine->amcostestimate = ivfincrescostestimate;
#if PG_VERSION_NUM >= 180000
	amroutine->amgettreeheight = NULL;
#endif
	amroutine->amoptions = ivfincresoptions;
	amroutine->amproperty = ivfincresproperty;
	amroutine->ambuildphasename = ivfincresbuildphasename;
	amroutine->amvalidate = ivfincresvalidate;
	amroutine->amadjustmembers = NULL;
	amroutine->ambeginscan = ivfincresbeginscan;
	amroutine->amrescan = ivfincresrescan;
	amroutine->amgettuple = ivfincresgettuple;
	amroutine->amgetbitmap = NULL;
	amroutine->amendscan = ivfincresendscan;
	amroutine->ammarkpos = NULL;
	amroutine->amrestrpos = NULL;

	/* Interface functions to support parallel index scans */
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
