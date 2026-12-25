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
#include "ivfincres2.h"
#include "ivfincres2include.h"
#include "nodes/pg_list.h"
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

int			ivfincres2_probes = IVFINCRES2_DEFAULT_PROBES;
int			ivfincres2_iterative_scan = IVFINCRES2_ITERATIVE_SCAN_OFF;
int			ivfincres2_max_probes = IVFINCRES2_MAX_LISTS;
bool		ivfincres2_prefilter = false;
int			ivfincres2_prefilter_mem = -1;
static relopt_kind ivfincres2_relopt_kind;

static const struct config_enum_entry ivfincres2_iterative_scan_options[] = {
	{"off", IVFINCRES2_ITERATIVE_SCAN_OFF, false},
	{"relaxed_order", IVFINCRES2_ITERATIVE_SCAN_RELAXED, false},
	{NULL, 0, false}
};

static bool
Ivfincres2CheckProbes(int *newval, void **extra, GucSource source)
{
	return *newval != 0;
}

void
Ivfincres2Init(void)
{
	ivfincres2_relopt_kind = add_reloption_kind();
	add_int_reloption(ivfincres2_relopt_kind, "lists", "Number of inverted lists",
					  IVFINCRES2_DEFAULT_LISTS, IVFINCRES2_MIN_LISTS, IVFINCRES2_MAX_LISTS, AccessExclusiveLock);

	DefineCustomIntVariable("ivfincres2.probes", "Sets the number of probes",
							"-1 means use sqrt(lists).", &ivfincres2_probes,
							IVFINCRES2_DEFAULT_PROBES, -1, IVFINCRES2_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, Ivfincres2CheckProbes, NULL, NULL);

	DefineCustomEnumVariable("ivfincres2.iterative_scan", "Sets the mode for iterative scans",
							 NULL, &ivfincres2_iterative_scan,
							 IVFINCRES2_ITERATIVE_SCAN_OFF, ivfincres2_iterative_scan_options, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincres2.max_probes", "Sets the max number of probes for iterative scans",
							NULL, &ivfincres2_max_probes,
							IVFINCRES2_MAX_LISTS, IVFINCRES2_MIN_LISTS, IVFINCRES2_MAX_LISTS, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincres2.prefilter", "Unused B-tree prefilter knob for ivfincres2",
							 NULL, &ivfincres2_prefilter,
							 false, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincres2.prefilter_mem", "Unused prefilter memory budget for ivfincres2",
							"-1 means use work_mem.", &ivfincres2_prefilter_mem,
							-1, -1, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB | GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomBoolVariable("ivfincres2.include_filter", "Enables included-column residual top-k filtering for ivfincres2 scans",
							 NULL, &ivfincres2_include_filter,
							 true, PGC_USERSET, GUC_EXPLAIN, NULL, NULL, NULL);

	DefineCustomIntVariable("ivfincres2.include_mem", "Sets the memory budget for included-column fallback passing sets",
							"-1 means use work_mem.", &ivfincres2_include_mem,
							-1, -1, MAX_KILOBYTES, PGC_USERSET, GUC_UNIT_KB | GUC_EXPLAIN, NULL, NULL, NULL);

	MarkGUCPrefixReserved("ivfincres2");
}

static char *
ivfincres2buildphasename(int64 phasenum)
{
	switch (phasenum)
	{
		case PROGRESS_CREATEIDX_SUBPHASE_INITIALIZE:
			return "initializing";
		case PROGRESS_IVFINCRES2_PHASE_KMEANS:
			return "performing k-means";
		case PROGRESS_IVFINCRES2_PHASE_ASSIGN:
			return "assigning tuples";
		case PROGRESS_IVFINCRES2_PHASE_LOAD:
			return "loading tuples";
		default:
			return NULL;
	}
}

/*
 * Shared index-work cost model used by both ivfincres2costestimate (sigmaPush = 1,
 * nleaves = 0) and Ivfincres2IncludeScan.
 */
Cost
Ivfincres2EstimateStartupCost(PlannerInfo *root, RelOptInfo *rel,
							  IndexOptInfo *indexInfo,
							  int lists, int dimensions,
							  int includeCount,
							  double sigmaPush, double sigmaAll,
							  int nleaves, double chainBytes,
							  bool hasTopK,
							  List *indexorderbys,
							  double *expectedListsOut)
{
	bool		iterative = ivfincres2_iterative_scan != IVFINCRES2_ITERATIVE_SCAN_OFF;
	int			lcount = Max(lists, 1);
	int			probes = Max(Ivfincres2GetProbes(lcount), 1);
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
	double		vectorItemSize;
	double		listItemSize;
	double		centerIo;
	double		localPageCost;
	double		vectorPages;
	double		startup;

	if (iterative)
		cap = Min(Max(ivfincres2_max_probes, probes), lcount);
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
	vectorItemSize = (double) MAXALIGN(sizeof(uint32) + sizeof(IndexTupleData) +
									   VECTOR_SIZE(Max(dimensions, 1)));
	listItemSize = (double) MAXALIGN(Ivfincres2ListHeaderBytes(includeCount) +
									 VECTOR_SIZE(Max(dimensions, 1)));
	centerIo = ((double) lcount * listItemSize) / (double) BLCKSZ * spc_seq_page_cost;
	vectorPages = (P * C * vectorItemSize) / (double) BLCKSZ;
	localPageCost = spc_seq_page_cost + 0.5 * (spc_random_page_cost - spc_seq_page_cost);

	if (nleaves > 0)
	{
		double		resBytes = P * C * (double) MAXALIGN(sizeof(Ivfincres2ResidualItem));
		double		resIo = (resBytes / (double) BLCKSZ) * spc_seq_page_cost;
		double		checkedFrac = (hasTopK && hasLimit) ? Min(1.0, (k / Max(sigmaPush * P * C, 1.0e-6)) + 0.35) : 1.0;
		double		nChecked = P * C * checkedFrac;
		double		colIo = (nChecked * chainBytes / (double) BLCKSZ) * spc_seq_page_cost;
		double		nPass = nChecked * sigmaPush;
		double		tuplesPerPage = (P * C) / Max(vectorPages, 1.0);
		double		hitFraction;
		double		vectorIo;

		if (sigmaPush <= 0.0 || tuplesPerPage <= 0.0)
			hitFraction = 0.0;
		else if (sigmaPush >= 1.0)
			hitFraction = 1.0;
		else
			hitFraction = 1.0 - pow(1.0 - sigmaPush, tuplesPerPage);

		vectorIo = Min(vectorPages * spc_seq_page_cost,
					   vectorPages * hitFraction * checkedFrac * localPageCost);

		startup = orderbyCost.startup + orderbyCost.per_tuple +
			centerIo + resIo + colIo + vectorIo +
			nChecked * (double) nleaves * cpu_operator_cost +
			nPass * costDistance;
	}
	else
	{
		startup = orderbyCost.startup + orderbyCost.per_tuple +
			centerIo + vectorPages * spc_seq_page_cost +
			P * C * costDistance;
	}

	if (startup < 1.0e-10)
		startup = 1.0e-10;

	return startup;
}

static void
ivfincres2costestimate(PlannerInfo *root, IndexPath *path, double loop_count,
					   Cost *indexStartupCost, Cost *indexTotalCost,
					   Selectivity *indexSelectivity, double *indexCorrelation,
					   double *indexPages)
{
	IndexOptInfo *indexInfo = path->indexinfo;
	RelOptInfo *rel = path->path.parent;
	GenericCosts costs = {0};
	Ivfincres2MetaInfo meta;
	double		sigmaAll;
	double		P = 0.0;
	Cost		startup;
	double		C;
	double		spc_random_page_cost;
	double		heapFetches;
	Cost		total;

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
		Ivfincres2ReadMeta(index, &meta);
		index_close(index, NoLock);
	}
	else
	{
		memset(&meta, 0, sizeof(meta));
		meta.lists = IVFINCRES2_DEFAULT_LISTS;
		meta.dimensions = 128;
		meta.includeCount = 0;
	}

	sigmaAll = clauselist_selectivity(root, rel->baserestrictinfo,
									  (int) rel->relid, JOIN_INNER, NULL);
	if (sigmaAll < 0.0)
		sigmaAll = 0.0;
	if (sigmaAll > 1.0)
		sigmaAll = 1.0;

	startup = Ivfincres2EstimateStartupCost(root, rel, indexInfo,
											meta.lists, meta.dimensions,
											meta.includeCount,
											1.0, sigmaAll, 0, 0.0, false,
											path->indexorderbys, &P);

	C = Max(rel->tuples, 0.0) / (double) Max(meta.lists, 1);
	heapFetches = P * C;
	get_tablespace_page_costs(rel->reltablespace, &spc_random_page_cost, NULL);
	if (rel->pages > 0)
	{
		double		heapPages = index_pages_fetched(heapFetches, rel->pages,
												(double) indexInfo->pages,
												root);

		total = startup + heapPages * spc_random_page_cost + heapFetches * cpu_tuple_cost;
	}
	else
		total = startup + heapFetches * (spc_random_page_cost + cpu_tuple_cost);

	if (total < startup)
		total = startup;

	*indexStartupCost = startup;
	*indexTotalCost = total;
	*indexSelectivity = costs.indexSelectivity;
	*indexCorrelation = costs.indexCorrelation;
	*indexPages = costs.numIndexPages;
}

static bytea *
ivfincres2options(Datum reloptions, bool validate)
{
	static const relopt_parse_elt tab[] = {
		{"lists", RELOPT_TYPE_INT, offsetof(Ivfincres2Options, lists)},
	};

	return (bytea *) build_reloptions(reloptions, validate,
									  ivfincres2_relopt_kind,
									  sizeof(Ivfincres2Options),
									  tab, lengthof(tab));
}

static bool
ivfincres2property(Oid index_oid, int attno, IndexAMProperty prop, const char *propname, bool *res, bool *isnull)
{
	if (attno == 0 || prop != AMPROP_DISTANCE_ORDERABLE)
		return false;

	*res = attno == 1;
	*isnull = false;
	return true;
}

static bool
ivfincres2validate(Oid opclassoid)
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
							opfamilyname, "ivfincres2",
							format_procedure(procform->amproc))));
			result = false;
		}

		if (procform->amproclefttype != opcintype)
			continue;

		switch (procform->amprocnum)
		{
			case IVFINCRES2_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRES2_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			case IVFINCRES2_KMEANS_DISTANCE_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 2, 2, opcintype, opcintype);
				break;
			case IVFINCRES2_KMEANS_NORM_PROC:
				ok = check_amproc_signature(procform->amproc, FLOAT8OID, true, 1, 1, opcintype);
				break;
			case IVFINCRES2_TYPE_INFO_PROC:
				ok = check_amproc_signature(procform->amproc, INTERNALOID, true, 1, 1, INTERNALOID);
				break;
			default:
				ereport(INFO,
						(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
						 errmsg("operator family \"%s\" of access method %s contains function %s with invalid support number %d",
								opfamilyname, "ivfincres2",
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
							opfamilyname, "ivfincres2",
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
							opfamilyname, "ivfincres2",
							format_operator(oprform->amopopr),
							oprform->amopstrategy)));
			result = false;
		}

		if (oprform->amoppurpose != AMOP_ORDER || !opfamily_can_sort_type(oprform->amopsortfamily, FLOAT8OID))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains invalid ORDER BY specification for operator %s",
							opfamilyname, "ivfincres2",
							format_operator(oprform->amopopr))));
			result = false;
		}

		if (!check_amop_signature(oprform->amopopr, FLOAT8OID, opcintype, opcintype))
		{
			ereport(INFO,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("operator family \"%s\" of access method %s contains operator %s with wrong signature",
							opfamilyname, "ivfincres2",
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

	for (int i = 1; i <= IVFINCRES2_NPROCS; i++)
	{
		if (opclassgroup && (opclassgroup->functionset & (((int64) 1) << i)) != 0)
			continue;
		if (i == IVFINCRES2_NORM_PROC || i == IVFINCRES2_KMEANS_NORM_PROC || i == IVFINCRES2_TYPE_INFO_PROC)
			continue;
		ereport(INFO,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("operator class \"%s\" of access method %s is missing support function %d",
						opclassname, "ivfincres2", i)));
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

FUNCTION_PREFIX PG_FUNCTION_INFO_V1(ivfincres2handler);
Datum
ivfincres2handler(PG_FUNCTION_ARGS)
{
#if PG_VERSION_NUM >= 190000
	static const IndexAmRoutine amroutine = {
		.type = T_IndexAmRoutine,
		.amstrategies = 0,
		.amsupport = IVFINCRES2_NPROCS,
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

		.ambuild = ivfincres2build,
		.ambuildempty = ivfincres2buildempty,
		.aminsert = ivfincres2insert,
		.aminsertcleanup = NULL,
		.ambulkdelete = ivfincres2bulkdelete,
		.amvacuumcleanup = ivfincres2vacuumcleanup,
		.amcanreturn = NULL,
		.amcostestimate = ivfincres2costestimate,
		.amgettreeheight = NULL,
		.amoptions = ivfincres2options,
		.amproperty = ivfincres2property,
		.ambuildphasename = ivfincres2buildphasename,
		.amvalidate = ivfincres2validate,
		.amadjustmembers = NULL,
		.ambeginscan = ivfincres2beginscan,
		.amrescan = ivfincres2rescan,
		.amgettuple = ivfincres2gettuple,
		.amgetbitmap = NULL,
		.amendscan = ivfincres2endscan,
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
	amroutine->amsupport = IVFINCRES2_NPROCS;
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

	amroutine->ambuild = ivfincres2build;
	amroutine->ambuildempty = ivfincres2buildempty;
	amroutine->aminsert = ivfincres2insert;
#if PG_VERSION_NUM >= 170000
	amroutine->aminsertcleanup = NULL;
#endif
	amroutine->ambulkdelete = ivfincres2bulkdelete;
	amroutine->amvacuumcleanup = ivfincres2vacuumcleanup;
	amroutine->amcanreturn = NULL;
	amroutine->amcostestimate = ivfincres2costestimate;
#if PG_VERSION_NUM >= 180000
	amroutine->amgettreeheight = NULL;
#endif
	amroutine->amoptions = ivfincres2options;
	amroutine->amproperty = ivfincres2property;
	amroutine->ambuildphasename = ivfincres2buildphasename;
	amroutine->amvalidate = ivfincres2validate;
	amroutine->amadjustmembers = NULL;
	amroutine->ambeginscan = ivfincres2beginscan;
	amroutine->amrescan = ivfincres2rescan;
	amroutine->amgettuple = ivfincres2gettuple;
	amroutine->amgetbitmap = NULL;
	amroutine->amendscan = ivfincres2endscan;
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
