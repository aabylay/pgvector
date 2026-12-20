#include "postgres.h"

#include <math.h>

#include "access/genam.h"
#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "commands/defrem.h"
#include "commands/explain.h"
#include "executor/executor.h"
#include "executor/nodeIndexscan.h"
#include "ivfincrabitq.h"
#include "ivfincrabitqinclude.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/plancat.h"
#include "optimizer/restrictinfo.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"
#include "utils/spccache.h"

#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#endif

#define INCLUDE_ENTRY_HEADER	4
#define INCLUDE_ITEM_POINTER	4

bool		ivfincrabitq_include_filter = true;
int			ivfincrabitq_include_mem = -1;

static set_rel_pathlist_hook_type prev_set_rel_pathlist_hook = NULL;

Size
IvfincrabitqIncludeMemBudget(void)
{
	int			kb = ivfincrabitq_include_mem < 0 ? work_mem : ivfincrabitq_include_mem;

	if (kb < 0)
		kb = 0;

	return (Size) kb * 1024;
}

typedef struct IncludeTreeNode
{
	IvfincrabitqIncludeNodeKind kind;
	int			chainIndex;
	int			boundWidth;
	int32		avgWidth;
	List	   *quals;
	List	   *children;
}			IncludeTreeNode;

typedef struct IncludeMatchContext
{
	IndexOptInfo *index;
	Index		relid;
	Oid			heapOid;
	int			includeCount;
	const uint16 *includeWidth;
}			IncludeMatchContext;

typedef struct IncludePathInfo
{
	int			lists;
	int			dimensions;
	int			sketchDims;
	int			sketchWords;
	int			includeCount;
	int			nleaves;
	double		chainBytes;
	Selectivity sigmaPush;
	double		vectorItemSize;
	IncludeTreeNode *root;
}			IncludePathInfo;

typedef struct IvfincrabitqIncludeScanState
{
	CustomScanState css;
	IvfincrabitqIncludeFilter *filter;
	bool		injected;
}			IvfincrabitqIncludeScanState;

typedef struct IncludeDecodeState
{
	List	   *shape;
	int			shapePos;
	List	   *leafQuals;
	int			leafPos;
	IvfincrabitqIncludeFilter *filter;
	Relation	indexRel;
	PlanState  *parent;
}			IncludeDecodeState;

static Plan *IvfincrabitqIncludePlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
											  CustomPath *best_path, List *tlist,
											  List *clauses, List *custom_plans);
static Node *IvfincrabitqIncludeCreateScanState(CustomScan *cscan);
static void IvfincrabitqIncludeBegin(CustomScanState *css, EState *estate, int eflags);
static TupleTableSlot *IvfincrabitqIncludeExec(CustomScanState *css);
static void IvfincrabitqIncludeEnd(CustomScanState *css);
static void IvfincrabitqIncludeReScan(CustomScanState *css);
static void IvfincrabitqIncludeExplain(CustomScanState *css, List *ancestors,
									  ExplainState *es);

static const CustomPathMethods ivfincrabitq_include_path_methods = {
	.CustomName = "IvfincrabitqIncludeScan",
	.PlanCustomPath = IvfincrabitqIncludePlanCustomPath,
	.ReparameterizeCustomPathByChild = NULL,
};

static CustomScanMethods ivfincrabitq_include_scan_methods = {
	.CustomName = "IvfincrabitqIncludeScan",
	.CreateCustomScanState = IvfincrabitqIncludeCreateScanState,
};

static const CustomExecMethods ivfincrabitq_include_exec_methods = {
	.CustomName = "IvfincrabitqIncludeScan",
	.BeginCustomScan = IvfincrabitqIncludeBegin,
	.ExecCustomScan = IvfincrabitqIncludeExec,
	.EndCustomScan = IvfincrabitqIncludeEnd,
	.ReScanCustomScan = IvfincrabitqIncludeReScan,
	.MarkPosCustomScan = NULL,
	.RestrPosCustomScan = NULL,
	.EstimateDSMCustomScan = NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan = NULL,
	.ExplainCustomScan = IvfincrabitqIncludeExplain,
};

static Oid
IvfincrabitqAmOid(void)
{
	static Oid	amoid = InvalidOid;

	if (!OidIsValid(amoid))
		amoid = get_index_am_oid("ivfincrabitq", true);

	return amoid;
}

static Node *
StripRelabel(Node *node)
{
	while (node != NULL && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;

	return node;
}

static Var *
BareColumnVar(Node *node, Index relid)
{
	Var		   *var;

	node = StripRelabel(node);
	if (node == NULL || !IsA(node, Var))
		return NULL;

	var = (Var *) node;
	if (var->varno != relid || var->varattno <= 0 || var->varlevelsup != 0)
		return NULL;

	return var;
}

static bool
OtherSideOk(Node *other)
{
	if (other == NULL)
		return false;
	if (contain_var_clause(other))
		return false;
	if (contain_volatile_functions(other))
		return false;
	if (contain_subplans(other))
		return false;

	return true;
}

static bool
OpInDefaultBtree(Oid opno, Oid typid)
{
	Oid			opclass;
	Oid			opfamily;

	opclass = GetDefaultOpClass(typid, BTREE_AM_OID);
	if (!OidIsValid(opclass))
		return false;

	opfamily = get_opclass_family(opclass);
	return op_in_opfamily(opno, opfamily);
}

static bool
MatchIncludeClause(Node *node, Index relid, AttrNumber *heapAtt)
{
	if (node == NULL)
		return false;

	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		Var		   *var;
		Node	   *other;

		if (list_length(op->args) != 2)
			return false;

		var = BareColumnVar((Node *) linitial(op->args), relid);
		other = (Node *) lsecond(op->args);

		if (var == NULL)
		{
			var = BareColumnVar((Node *) lsecond(op->args), relid);
			other = (Node *) linitial(op->args);
		}

		if (var == NULL || !OtherSideOk(other))
			return false;

		if (!OpInDefaultBtree(op->opno, var->vartype))
			return false;

		*heapAtt = var->varattno;
		return true;
	}

	if (IsA(node, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) node;
		Var		   *var;

		if (!saop->useOr || list_length(saop->args) != 2)
			return false;

		var = BareColumnVar((Node *) linitial(saop->args), relid);
		if (var == NULL || !OtherSideOk((Node *) lsecond(saop->args)))
			return false;

		if (!OpInDefaultBtree(saop->opno, var->vartype))
			return false;

		*heapAtt = var->varattno;
		return true;
	}

	if (IsA(node, NullTest))
	{
		NullTest   *ntest = (NullTest *) node;
		Var		   *var;

		if (ntest->nulltesttype != IS_NULL || ntest->argisrow)
			return false;

		var = BareColumnVar((Node *) ntest->arg, relid);
		if (var == NULL)
			return false;

		*heapAtt = var->varattno;
		return true;
	}

	return false;
}

static IncludeTreeNode *
MakeIncludeLeaf(IncludeMatchContext *ctx, Node *clause)
{
	IndexOptInfo *index = ctx->index;
	AttrNumber	heapAtt;

	if (!MatchIncludeClause(clause, ctx->relid, &heapAtt))
		return NULL;

	for (int chain = 0; chain < ctx->includeCount; chain++)
	{
		int			col = index->nkeycolumns + chain;
		IncludeTreeNode *leaf;
		int32		avg;

		if (col >= index->ncolumns)
			break;
		if (index->indexkeys[col] != heapAtt)
			continue;

		leaf = palloc0_object(IncludeTreeNode);
		leaf->kind = IVFINCRABITQ_INCLUDE_LEAF;
		leaf->chainIndex = chain;
		leaf->boundWidth = ctx->includeWidth[chain];
		avg = get_attavgwidth(ctx->heapOid, heapAtt);
		leaf->avgWidth = avg > 0 ? avg : leaf->boundWidth;
		leaf->quals = list_make1(clause);
		return leaf;
	}

	return NULL;
}

static List *
AppendFlat(List *args, Node *expr, bool isAnd)
{
	if (isAnd ? is_andclause(expr) : is_orclause(expr))
		return list_concat(args, ((BoolExpr *) expr)->args);

	return lappend(args, expr);
}

static Node *
IncludeTreeExpr(IncludeTreeNode *node)
{
	bool		isAnd = node->kind != IVFINCRABITQ_INCLUDE_OR;
	List	   *args = NIL;
	ListCell   *lc;

	if (node->kind == IVFINCRABITQ_INCLUDE_LEAF)
	{
		if (list_length(node->quals) == 1)
			return (Node *) linitial(node->quals);

		return (Node *) make_andclause(list_copy(node->quals));
	}

	foreach(lc, node->children)
		args = AppendFlat(args, IncludeTreeExpr((IncludeTreeNode *) lfirst(lc)), isAnd);

	return (Node *) (isAnd ? make_andclause(args) : make_orclause(args));
}

static int
CompareIncludeLeaves(const ListCell *a, const ListCell *b)
{
	IncludeTreeNode *la = (IncludeTreeNode *) lfirst(a);
	IncludeTreeNode *lb = (IncludeTreeNode *) lfirst(b);

	if (la->boundWidth != lb->boundWidth)
		return la->boundWidth < lb->boundWidth ? -1 : 1;

	return la->chainIndex - lb->chainIndex;
}

static IncludeTreeNode *
MakeIncludeComposite(IvfincrabitqIncludeNodeKind kind, List *children)
{
	IncludeTreeNode *byChain[IVFINCRABITQ_MAX_INCLUDE_COLS] = {0};
	List	   *flat = NIL;
	List	   *leaves = NIL;
	List	   *composites = NIL;
	IncludeTreeNode *node;
	ListCell   *lc;

	foreach(lc, children)
	{
		IncludeTreeNode *child = (IncludeTreeNode *) lfirst(lc);

		if (child->kind == kind)
			flat = list_concat(flat, child->children);
		else
			flat = lappend(flat, child);
	}

	foreach(lc, flat)
	{
		IncludeTreeNode *child = (IncludeTreeNode *) lfirst(lc);
		IncludeTreeNode *same;

		if (child->kind != IVFINCRABITQ_INCLUDE_LEAF)
		{
			composites = lappend(composites, child);
			continue;
		}

		same = byChain[child->chainIndex];
		if (same == NULL)
		{
			same = palloc_object(IncludeTreeNode);
			*same = *child;
			byChain[child->chainIndex] = same;
			leaves = lappend(leaves, same);
		}
		else if (kind == IVFINCRABITQ_INCLUDE_AND)
			same->quals = list_concat_copy(same->quals, child->quals);
		else
		{
			List	   *args = AppendFlat(NIL, IncludeTreeExpr(same), false);

			args = AppendFlat(args, IncludeTreeExpr(child), false);
			same->quals = list_make1(make_orclause(args));
		}
	}

	list_sort(leaves, CompareIncludeLeaves);
	flat = list_concat(leaves, composites);

	if (list_length(flat) == 1)
		return (IncludeTreeNode *) linitial(flat);

	node = palloc0_object(IncludeTreeNode);
	node->kind = kind;
	node->children = flat;
	return node;
}

static IncludeTreeNode *
BuildIncludeTree(IncludeMatchContext *ctx, Node *clause, bool *exact)
{
	bool		isAnd = is_andclause(clause);
	List	   *children = NIL;
	ListCell   *lc;

	check_stack_depth();

	if (!isAnd && !is_orclause(clause))
		return MakeIncludeLeaf(ctx, clause);

	foreach(lc, ((BoolExpr *) clause)->args)
	{
		IncludeTreeNode *child = BuildIncludeTree(ctx, (Node *) lfirst(lc), exact);

		if (child != NULL)
			children = lappend(children, child);
		else if (isAnd)
			*exact = false;
		else
			return NULL;
	}

	if (children == NIL)
		return NULL;

	return MakeIncludeComposite(isAnd ? IVFINCRABITQ_INCLUDE_AND : IVFINCRABITQ_INCLUDE_OR, children);
}

static void
IncludeTreeStats(IncludeTreeNode *node, int *nleaves, double *chainBytes)
{
	ListCell   *lc;

	if (node->kind == IVFINCRABITQ_INCLUDE_LEAF)
	{
		(*nleaves)++;
		*chainBytes += (double) node->avgWidth + INCLUDE_ENTRY_HEADER + INCLUDE_ITEM_POINTER;
		return;
	}

	foreach(lc, node->children)
		IncludeTreeStats((IncludeTreeNode *) lfirst(lc), nleaves, chainBytes);
}

static IncludePathInfo *
MatchIncludeIndex(PlannerInfo *root, RelOptInfo *rel, IndexOptInfo *index)
{
	IncludePathInfo *info;
	IncludeMatchContext ctx;
	Relation	irel;
	IvfincrabitqMetaInfo meta;
	const IvfincrabitqTypeInfo *typeInfo;
	List	   *trees = NIL;
	List	   *selec = NIL;
	ListCell   *lc;

	if (index->relam != IvfincrabitqAmOid())
		return NULL;
	if (index->hypothetical)
		return NULL;
	if (index->nkeycolumns != 1 || index->ncolumns <= index->nkeycolumns)
		return NULL;

	irel = index_open(index->indexoid, NoLock);
	IvfincrabitqReadMeta(irel, &meta);
	typeInfo = IvfincrabitqGetTypeInfo(irel);
	index_close(irel, NoLock);

	if (meta.includeCount <= 0)
		return NULL;

	ctx.index = index;
	ctx.relid = rel->relid;
	ctx.heapOid = root->simple_rte_array[rel->relid]->relid;
	ctx.includeCount = meta.includeCount;
	ctx.includeWidth = meta.includeWidth;

	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
		IncludeTreeNode *tree;
		bool		exact = true;

		if (rinfo->pseudoconstant)
			continue;
		if (!restriction_is_securely_promotable(rinfo, rel))
			continue;
		if (contain_volatile_functions((Node *) rinfo->clause))
			continue;
		if (contain_subplans((Node *) rinfo->clause))
			continue;

		tree = BuildIncludeTree(&ctx, (Node *) rinfo->clause, &exact);
		if (tree == NULL)
			continue;

		trees = lappend(trees, tree);
		selec = lappend(selec, exact ? (Node *) rinfo : IncludeTreeExpr(tree));
	}

	if (trees == NIL)
		return NULL;

	info = palloc0_object(IncludePathInfo);
	info->lists = meta.lists;
	info->dimensions = meta.dimensions;
	info->sketchDims = meta.sketchDims;
	info->sketchWords = meta.sketchWords;
	info->includeCount = meta.includeCount;
	info->vectorItemSize = (double) MAXALIGN(sizeof(uint32) + sizeof(IndexTupleData) +
											 typeInfo->itemSize(meta.dimensions));
	if (info->vectorItemSize < 1.0)
		info->vectorItemSize = 1.0;
	info->root = MakeIncludeComposite(IVFINCRABITQ_INCLUDE_AND, trees);
	IncludeTreeStats(info->root, &info->nleaves, &info->chainBytes);
	info->sigmaPush = clauselist_selectivity(root, selec, (int) rel->relid,
											 JOIN_INNER, NULL);
	return info;
}

static void
CostIncludePath(PlannerInfo *root, RelOptInfo *rel, CustomPath *cpath,
				IndexPath *ivfpath, IncludePathInfo *info)
{
	int			lists = Max(info->lists, 1);
	double		N = Max(rel->tuples, 0.0);
	double		C = N / (double) lists;
	double		sigmaAll;
	double		P = 0.0;
	double		spc_random_page_cost;
	double		startup;
	double		heapFetches;
	double		total;

	sigmaAll = clauselist_selectivity(root, rel->baserestrictinfo,
									  (int) rel->relid, JOIN_INNER, NULL);
	if (sigmaAll < 0.0)
		sigmaAll = 0.0;
	if (sigmaAll > 1.0)
		sigmaAll = 1.0;

	startup = IvfincrabitqEstimateStartupCost(root, rel, ivfpath->indexinfo,
											  info->lists, info->dimensions,
											  info->sketchDims, info->sketchWords,
											  info->includeCount,
											  info->sigmaPush, sigmaAll,
											  info->nleaves, info->chainBytes,
											  ivfpath->indexorderbys, &P);

	get_tablespace_page_costs(rel->reltablespace, &spc_random_page_cost, NULL);
	heapFetches = Min(cpath->path.rows, P * C * sigmaAll);
	if (rel->pages > 0)
	{
		double		heapPages = index_pages_fetched(heapFetches, rel->pages,
												(double) ivfpath->indexinfo->pages,
												root);

		total = startup + heapPages * spc_random_page_cost + heapFetches * cpu_tuple_cost;
	}
	else
		total = startup + heapFetches * (spc_random_page_cost + cpu_tuple_cost);

	if (startup < 1.0e-10)
		startup = 1.0e-10;
	if (total < startup)
		total = startup;

	cpath->path.startup_cost = startup;
	cpath->path.total_cost = total;
}

static IndexPath *
CopyIndexPath(IndexPath *src)
{
	IndexPath  *copy = palloc_object(IndexPath);

	memcpy(copy, src, sizeof(IndexPath));
	return copy;
}

static void
AddIncludePath(PlannerInfo *root, RelOptInfo *rel, IndexPath *ivfpath,
			   IncludePathInfo *info)
{
	CustomPath *cpath = makeNode(CustomPath);

	cpath->path.pathtype = T_CustomScan;
	cpath->path.parent = rel;
	cpath->path.pathtarget = rel->reltarget;
	cpath->path.param_info = NULL;
	cpath->path.parallel_safe = false;
	cpath->path.parallel_aware = false;
	cpath->path.parallel_workers = 0;
	cpath->path.rows = ivfpath->path.rows;
	cpath->path.pathkeys = ivfpath->path.pathkeys;
#if PG_VERSION_NUM >= 180000
	cpath->path.disabled_nodes = ivfpath->path.disabled_nodes;
#endif
	cpath->flags = 0;
#ifdef CUSTOMPATH_SUPPORT_PROJECTION
	cpath->flags |= CUSTOMPATH_SUPPORT_PROJECTION;
#endif
	cpath->custom_paths = list_make1(ivfpath);
	cpath->custom_private = list_make1(info);
	cpath->methods = &ivfincrabitq_include_path_methods;

	CostIncludePath(root, rel, cpath, ivfpath, info);
	add_path(rel, (Path *) cpath);
}

static List *
SnapshotIvfincrabitqPaths(RelOptInfo *rel, Oid amoid)
{
	List	   *paths = NIL;
	ListCell   *lc;

	foreach(lc, rel->pathlist)
	{
		Path	   *path = (Path *) lfirst(lc);
		IndexPath  *ipath;

		if (!IsA(path, IndexPath))
			continue;

		ipath = (IndexPath *) path;
		if (ipath->indexinfo->relam != amoid)
			continue;
		if (ipath->indexorderbys == NIL)
			continue;
		if (ipath->path.param_info != NULL)
			continue;
		if (!isfinite(ipath->path.startup_cost) || !isfinite(ipath->path.total_cost))
			continue;

		paths = lappend(paths, CopyIndexPath(ipath));
	}

	return paths;
}

static bool
RelationSupportsPhysicalTlist(RangeTblEntry *rte)
{
	Relation	heapRel = table_open(rte->relid, NoLock);
	TupleDesc	tupdesc = RelationGetDescr(heapRel);
	bool		usable = true;

	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		if (att->attisdropped || att->atthasmissing)
		{
			usable = false;
			break;
		}
	}

	table_close(heapRel, NoLock);
	return usable;
}

static void
IvfincrabitqIncludePathlistHook(PlannerInfo *root, RelOptInfo *rel, Index rti,
							   RangeTblEntry *rte)
{
	Oid			amoid;
	List	   *ivfpaths;
	ListCell   *lc;

	amoid = IvfincrabitqAmOid();
	ivfpaths = OidIsValid(amoid) ? SnapshotIvfincrabitqPaths(rel, amoid) : NIL;

	if (prev_set_rel_pathlist_hook)
		prev_set_rel_pathlist_hook(root, rel, rti, rte);

	if (!ivfincrabitq_include_filter)
		return;
	if (ivfpaths == NIL)
		return;
	if (rte->rtekind != RTE_RELATION || rte->tablesample != NULL)
		return;
	if (rte->relkind != RELKIND_RELATION && rte->relkind != RELKIND_MATVIEW)
		return;
	if (rel->reloptkind != RELOPT_BASEREL &&
		rel->reloptkind != RELOPT_OTHER_MEMBER_REL)
		return;
	if (rel->baserestrictinfo == NIL)
		return;
	if (!RelationSupportsPhysicalTlist(rte))
		return;

	foreach(lc, ivfpaths)
	{
		IndexPath  *ipath = (IndexPath *) lfirst(lc);
		IncludePathInfo *info = MatchIncludeIndex(root, rel, ipath->indexinfo);
		double		entries;
		double		bitmapBytes;

		if (info == NULL)
			continue;

		entries = rel->tuples / (double) Max(info->lists, 1);
		if (entries < 0.0)
			entries = 0.0;
		bitmapBytes = ceil(entries / 8.0);

		if (bitmapBytes > (double) IvfincrabitqIncludeMemBudget())
			continue;

		AddIncludePath(root, rel, ipath, info);
	}
}

static Node *
RemapIncludeMutator(Node *node, void *context)
{
	if (node == NULL)
		return NULL;

	if (IsA(node, Var))
	{
		Var		   *var = copyObject((Var *) node);

		var->varno = INDEX_VAR;
		var->varattno = 1;
		return (Node *) var;
	}

	return expression_tree_mutator(node, RemapIncludeMutator, context);
}

static void
EncodeIncludeTree(IncludeTreeNode *node, List **shape, List **leafQuals)
{
	ListCell   *lc;

	*shape = lappend_int(*shape, (int) node->kind);

	if (node->kind == IVFINCRABITQ_INCLUDE_LEAF)
	{
		*shape = lappend_int(*shape, node->chainIndex);
		*leafQuals = lappend(*leafQuals,
							 RemapIncludeMutator((Node *) node->quals, NULL));
		return;
	}

	*shape = lappend_int(*shape, list_length(node->children));
	foreach(lc, node->children)
		EncodeIncludeTree((IncludeTreeNode *) lfirst(lc), shape, leafQuals);
}

static Plan *
IvfincrabitqIncludePlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
								 CustomPath *best_path, List *tlist,
								 List *clauses, List *custom_plans)
{
	IncludePathInfo *info = (IncludePathInfo *) linitial(best_path->custom_private);
	CustomScan *cscan = makeNode(CustomScan);
	Plan	   *childPlan = (Plan *) linitial(custom_plans);
	List	   *physTlist;
	List	   *shape = NIL;
	List	   *leafQuals = NIL;
	List	   *displayQuals;

	physTlist = build_physical_tlist(root, rel);
	if (physTlist == NIL)
		elog(ERROR, "could not build physical tlist for include scan");
	childPlan->targetlist = physTlist;

	EncodeIncludeTree(info->root, &shape, &leafQuals);
	displayQuals = make_ands_implicit((Expr *) copyObject(IncludeTreeExpr(info->root)));

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = NIL;
	cscan->scan.scanrelid = rel->relid;
	cscan->flags = best_path->flags;
	cscan->custom_plans = custom_plans;
	cscan->custom_exprs = list_make2(leafQuals, displayQuals);
	cscan->custom_private = list_make1(shape);
	cscan->custom_scan_tlist = NIL;
	cscan->methods = &ivfincrabitq_include_scan_methods;

	return (Plan *) cscan;
}

static Node *
IvfincrabitqIncludeCreateScanState(CustomScan *cscan)
{
	IvfincrabitqIncludeScanState *node;

	node = (IvfincrabitqIncludeScanState *) newNode(sizeof(IvfincrabitqIncludeScanState),
												   T_CustomScanState);
	node->css.methods = &ivfincrabitq_include_exec_methods;
	node->filter = NULL;
	node->injected = false;

	return (Node *) node;
}

static bool
EpqActive(EState *estate)
{
#if PG_VERSION_NUM >= 140000
	return estate->es_epq_active != NULL;
#else
	return estate->es_epqTuple != NULL;
#endif
}

static int
NextShapeInt(IncludeDecodeState *ds)
{
	if (ds->shapePos >= list_length(ds->shape))
		elog(ERROR, "ivfincrabitq include filter shape is truncated");

	return list_nth_int(ds->shape, ds->shapePos++);
}

static void
DecodeIncludeNode(IncludeDecodeState *ds, IvfincrabitqIncludeNode *node)
{
	check_stack_depth();

	node->kind = (IvfincrabitqIncludeNodeKind) NextShapeInt(ds);

	switch (node->kind)
	{
		case IVFINCRABITQ_INCLUDE_LEAF:
			{
				int			chainIndex = NextShapeInt(ds);
				IvfincrabitqIncludeColumn *col;

				if (chainIndex < 0 || chainIndex >= ds->filter->ncolumns)
					elog(ERROR, "ivfincrabitq include chain index %d is out of range", chainIndex);
				if (ds->leafPos >= list_length(ds->leafQuals))
					elog(ERROR, "ivfincrabitq include filter has too few leaf quals");

				col = &ds->filter->columns[chainIndex];
				if (col->tupdesc == NULL)
				{
					col->chainIndex = chainIndex;
					col->indexAttno = (AttrNumber) (chainIndex + 2);
					col->tupdesc = IvfincrabitqOneColumnDesc(ds->indexRel, col->indexAttno);
					col->slot = MakeSingleTupleTableSlot(col->tupdesc, &TTSOpsVirtual);
				}

				node->chainIndex = chainIndex;
				node->qual = ExecInitQual((List *) list_nth(ds->leafQuals, ds->leafPos++),
										  ds->parent);
				break;
			}
		case IVFINCRABITQ_INCLUDE_AND:
		case IVFINCRABITQ_INCLUDE_OR:
			node->nchildren = NextShapeInt(ds);
			if (node->nchildren < 1)
				elog(ERROR, "ivfincrabitq include filter node has %d children", node->nchildren);

			node->children = palloc0_array_checked(IvfincrabitqIncludeNode, node->nchildren);
			for (int i = 0; i < node->nchildren; i++)
				DecodeIncludeNode(ds, &node->children[i]);
			break;
		default:
			elog(ERROR, "unrecognized ivfincrabitq include node kind: %d", (int) node->kind);
	}
}

static void
IvfincrabitqIncludeBegin(CustomScanState *css, EState *estate, int eflags)
{
	IvfincrabitqIncludeScanState *node = (IvfincrabitqIncludeScanState *) css;
	CustomScan *cscan = (CustomScan *) css->ss.ps.plan;
	IndexScanState *child;
	IvfincrabitqIncludeFilter *filter;
	IvfincrabitqMetaInfo meta;
	IncludeDecodeState ds;

	node->filter = NULL;
	node->injected = false;

	css->custom_ps = list_make1(ExecInitNode((Plan *) linitial(cscan->custom_plans),
											 estate, eflags));

	if (css->ss.ps.ps_ProjInfo != NULL)
	{
		css->ss.ps.scanopsfixed = false;
		css->ss.ps.ps_ProjInfo =
			ExecBuildProjectionInfo(cscan->scan.plan.targetlist,
									css->ss.ps.ps_ExprContext,
									css->ss.ps.ps_ResultTupleSlot,
									&css->ss.ps,
									RelationGetDescr(css->ss.ss_currentRelation));
	}

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;
	if (EpqActive(estate))
		return;

	child = castNode(IndexScanState, linitial(css->custom_ps));
	IvfincrabitqReadMeta(child->iss_RelationDesc, &meta);

	filter = palloc0_object(IvfincrabitqIncludeFilter);
	filter->ncolumns = meta.includeCount;
	filter->econtext = CreateExprContext(estate);
	filter->fallbackReason = NULL;

	ds.shape = (List *) linitial(cscan->custom_private);
	ds.shapePos = 0;
	ds.leafQuals = (List *) linitial(cscan->custom_exprs);
	ds.leafPos = 0;
	ds.filter = filter;
	ds.indexRel = child->iss_RelationDesc;
	ds.parent = &css->ss.ps;

	filter->root = palloc0_object(IvfincrabitqIncludeNode);
	DecodeIncludeNode(&ds, filter->root);

	if (ds.shapePos != list_length(ds.shape) || ds.leafPos != list_length(ds.leafQuals))
		elog(ERROR, "ivfincrabitq include filter shape does not match its quals");

	node->filter = filter;
}

static void
InjectIncludeFilter(IvfincrabitqIncludeScanState *node)
{
	IndexScanState *child;

	if (node->filter == NULL)
		return;

	child = castNode(IndexScanState, linitial(node->css.custom_ps));

	if (child->iss_ScanDesc == NULL)
	{
		EState	   *estate = node->css.ss.ps.state;

#if PG_VERSION_NUM >= 180000
		child->iss_ScanDesc = index_beginscan(child->ss.ss_currentRelation,
											  child->iss_RelationDesc,
											  estate->es_snapshot,
											  &child->iss_Instrument,
											  child->iss_NumScanKeys,
											  child->iss_NumOrderByKeys);
#else
		child->iss_ScanDesc = index_beginscan(child->ss.ss_currentRelation,
											  child->iss_RelationDesc,
											  estate->es_snapshot,
											  child->iss_NumScanKeys,
											  child->iss_NumOrderByKeys);
#endif

		if (child->iss_NumRuntimeKeys == 0 || child->iss_RuntimeKeysReady)
			index_rescan(child->iss_ScanDesc,
						 child->iss_ScanKeys, child->iss_NumScanKeys,
						 child->iss_OrderByKeys, child->iss_NumOrderByKeys);
	}

	IvfincrabitqScanSetIncludeFilter(child->iss_ScanDesc, node->filter);
	node->injected = true;
}

static void
UninjectIncludeFilter(IvfincrabitqIncludeScanState *node)
{
	IndexScanState *child;

	if (!node->injected)
		return;

	child = castNode(IndexScanState, linitial(node->css.custom_ps));

	if (child->iss_ScanDesc != NULL)
		IvfincrabitqScanSetIncludeFilter(child->iss_ScanDesc, NULL);

	node->injected = false;
}

static TupleTableSlot *
IvfincrabitqIncludeExec(CustomScanState *css)
{
	IvfincrabitqIncludeScanState *node = (IvfincrabitqIncludeScanState *) css;
	TupleTableSlot *slot;

	if (!node->injected && !EpqActive(css->ss.ps.state))
		InjectIncludeFilter(node);

	slot = ExecProcNode((PlanState *) linitial(css->custom_ps));

	if (TupIsNull(slot))
		return NULL;

	if (css->ss.ps.ps_ProjInfo != NULL)
	{
		ExprContext *econtext = css->ss.ps.ps_ExprContext;

		ResetExprContext(econtext);
		econtext->ecxt_scantuple = slot;
		return ExecProject(css->ss.ps.ps_ProjInfo);
	}

	return slot;
}

static void
IvfincrabitqIncludeReScan(CustomScanState *css)
{
	PlanState  *child = (PlanState *) linitial(css->custom_ps);

	if (css->ss.ps.chgParam != NULL)
		UpdateChangedParamSet(child, css->ss.ps.chgParam);

	if (child->chgParam == NULL)
		ExecReScan(child);
}

static void
IvfincrabitqIncludeEnd(CustomScanState *css)
{
	IvfincrabitqIncludeScanState *node = (IvfincrabitqIncludeScanState *) css;
	IvfincrabitqIncludeFilter *filter = node->filter;

	UninjectIncludeFilter(node);
	ExecEndNode((PlanState *) linitial(css->custom_ps));

	if (filter == NULL)
		return;

	for (int i = 0; i < filter->ncolumns; i++)
	{
		IvfincrabitqIncludeColumn *col = &filter->columns[i];

		if (col->slot != NULL)
			ExecDropSingleTupleTableSlot(col->slot);
		if (col->tupdesc != NULL)
			FreeTupleDesc(col->tupdesc);
	}

	if (filter->econtext != NULL)
		FreeExprContext(filter->econtext, false);

	node->filter = NULL;
}

static void
IvfincrabitqIncludeExplain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	IvfincrabitqIncludeScanState *node = (IvfincrabitqIncludeScanState *) css;
	CustomScan *cscan = (CustomScan *) css->ss.ps.plan;
	List	   *displayQuals = (List *) lsecond(cscan->custom_exprs);

	if (displayQuals != NIL)
	{
		List	   *context;
		Node	   *qualexpr;
		bool		useprefix;
		char	   *exprstr;

#if PG_VERSION_NUM >= 140000
		context = set_deparse_context_plan(es->deparse_cxt, css->ss.ps.plan,
										   ancestors);
#else
		context = set_deparse_context_planstate(es->deparse_cxt,
												(Node *) css, ancestors);
#endif
		qualexpr = (Node *) make_ands_explicit(displayQuals);
		useprefix = list_length(es->rtable) > 1 || es->verbose;
		exprstr = deparse_expression(qualexpr, context, useprefix, false);
		ExplainPropertyText("Include Filter", exprstr, es);
	}

	if (es->analyze)
	{
		IndexScanState *child = castNode(IndexScanState, linitial(css->custom_ps));
		int64		cands = 0;
		int64		exact = 0;
		const char *sketchFallback = NULL;

		if (child != NULL && child->iss_ScanDesc != NULL)
			IvfincrabitqScanGetStats(child->iss_ScanDesc, &cands, &exact, &sketchFallback);

		ExplainPropertyInteger("Sketch Candidates", NULL, cands, es);
		ExplainPropertyInteger("Exact Distances", NULL, exact, es);

		if (sketchFallback != NULL)
			ExplainPropertyText("Sketch Fallback", sketchFallback, es);

		if (node->filter != NULL && node->filter->fallbackReason != NULL)
			ExplainPropertyText("Include Fallback", node->filter->fallbackReason, es);
	}
}

void
IvfincrabitqIncludeInit(void)
{
	prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
	set_rel_pathlist_hook = IvfincrabitqIncludePathlistHook;
	RegisterCustomScanMethods(&ivfincrabitq_include_scan_methods);
}
