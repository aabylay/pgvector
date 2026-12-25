/*
 * Ivfincres2IncludeScan: residual-first -> included-column filter -> top-k
 * scan wrapper for ivfincres2.
 *
 * Extracts constant or parameterized LIMIT (+ OFFSET) when the query returns
 * rows directly in index ORDER BY order, compiles the included-column boolean
 * filter tree, and passes heap visibility / unpushed-qual context into the
 * ivfincres2 AM so top-k pruning remains 100% MVCC- and filter-exact.
 */
#include "postgres.h"

#include <limits.h>
#include <math.h>

#include "access/genam.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/pg_am_d.h"
#include "commands/defrem.h"
#include "commands/explain.h"
#include "executor/executor.h"
#include "executor/nodeIndexscan.h"
#include "ivfincres2.h"
#include "ivfincres2include.h"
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

bool		ivfincres2_include_filter = true;
int			ivfincres2_include_mem = -1;

static set_rel_pathlist_hook_type prev_set_rel_pathlist_hook = NULL;

Size
Ivfincres2IncludeMemBudget(void)
{
	int			kb = ivfincres2_include_mem < 0 ? work_mem : ivfincres2_include_mem;

	if (kb < 0)
		kb = 0;

	return (Size) kb * 1024;
}

typedef struct IncludeTreeNode
{
	Ivfincres2IncludeNodeKind kind;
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
	int			includeCount;
	int			nleaves;
	double		chainBytes;
	Selectivity sigmaPush;
	bool		allPushed;
	bool		hasTopK;
	Node	   *limitCount;
	Node	   *limitOffset;
	IncludeTreeNode *root;
}			IncludePathInfo;

typedef struct Ivfincres2IncludeScanState
{
	CustomScanState css;
	Ivfincres2IncludeFilter *filter;
	bool		allPushed;
	bool		hasTopK;
	ExprState  *limitCountState;
	ExprState  *limitOffsetState;
	ExprContext *limitEcontext;
	struct IndexFetchTableData *heapFetch;
	TupleTableSlot *heapSlot;
	ExprState  *heapQual;
	ExprContext *heapEcontext;
	bool		injected;
}			Ivfincres2IncludeScanState;

typedef struct IncludeDecodeState
{
	List	   *shape;
	int			shapePos;
	List	   *leafQuals;
	int			leafPos;
	Ivfincres2IncludeFilter *filter;
	Relation	indexRel;
	PlanState  *parent;
}			IncludeDecodeState;

static Plan *Ivfincres2IncludePlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
											CustomPath *best_path, List *tlist,
											List *clauses, List *custom_plans);
static Node *Ivfincres2IncludeCreateScanState(CustomScan *cscan);
static void Ivfincres2IncludeBegin(CustomScanState *css, EState *estate, int eflags);
static TupleTableSlot *Ivfincres2IncludeExec(CustomScanState *css);
static void Ivfincres2IncludeEnd(CustomScanState *css);
static void Ivfincres2IncludeReScan(CustomScanState *css);
static void Ivfincres2IncludeExplain(CustomScanState *css, List *ancestors,
									  ExplainState *es);

static const CustomPathMethods ivfincres2_include_path_methods = {
	.CustomName = "Ivfincres2IncludeScan",
	.PlanCustomPath = Ivfincres2IncludePlanCustomPath,
	.ReparameterizeCustomPathByChild = NULL,
};

static CustomScanMethods ivfincres2_include_scan_methods = {
	.CustomName = "Ivfincres2IncludeScan",
	.CreateCustomScanState = Ivfincres2IncludeCreateScanState,
};

static const CustomExecMethods ivfincres2_include_exec_methods = {
	.CustomName = "Ivfincres2IncludeScan",
	.BeginCustomScan = Ivfincres2IncludeBegin,
	.ExecCustomScan = Ivfincres2IncludeExec,
	.EndCustomScan = Ivfincres2IncludeEnd,
	.ReScanCustomScan = Ivfincres2IncludeReScan,
	.MarkPosCustomScan = NULL,
	.RestrPosCustomScan = NULL,
	.EstimateDSMCustomScan = NULL,
	.InitializeDSMCustomScan = NULL,
	.ReInitializeDSMCustomScan = NULL,
	.InitializeWorkerCustomScan = NULL,
	.ShutdownCustomScan = NULL,
	.ExplainCustomScan = Ivfincres2IncludeExplain,
};

static Oid
Ivfincres2AmOid(void)
{
	static Oid	amoid = InvalidOid;

	if (!OidIsValid(amoid))
		amoid = get_index_am_oid("ivfincres2", true);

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
		leaf->kind = IVFINCRES2_INCLUDE_LEAF;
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
	bool		isAnd = node->kind != IVFINCRES2_INCLUDE_OR;
	List	   *args = NIL;
	ListCell   *lc;

	if (node->kind == IVFINCRES2_INCLUDE_LEAF)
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
MakeIncludeComposite(Ivfincres2IncludeNodeKind kind, List *children)
{
	IncludeTreeNode *byChain[IVFINCRES2_MAX_INCLUDE_COLS] = {0};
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

		if (child->kind != IVFINCRES2_INCLUDE_LEAF)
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
		else if (kind == IVFINCRES2_INCLUDE_AND)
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

	return MakeIncludeComposite(isAnd ? IVFINCRES2_INCLUDE_AND : IVFINCRES2_INCLUDE_OR, children);
}

static void
IncludeTreeStats(IncludeTreeNode *node, int *nleaves, double *chainBytes)
{
	ListCell   *lc;

	if (node->kind == IVFINCRES2_INCLUDE_LEAF)
	{
		(*nleaves)++;
		*chainBytes += (double) node->avgWidth + INCLUDE_ENTRY_HEADER + INCLUDE_ITEM_POINTER;
		return;
	}

	foreach(lc, node->children)
		IncludeTreeStats((IncludeTreeNode *) lfirst(lc), nleaves, chainBytes);
}

static bool
CanPruneTopK(PlannerInfo *root, IndexPath *ipath)
{
	if (root->parse == NULL)
		return false;
	if (root->parse->commandType != CMD_SELECT)
		return false;
	if (list_length(root->parse->rtable) != 1)
		return false;
	if (root->hasJoinRTEs || root->hasLateralRTEs)
		return false;
	if (root->parse->hasAggs || root->parse->hasWindowFuncs ||
		root->parse->hasTargetSRFs || root->parse->hasSubLinks ||
		root->parse->groupClause != NIL || root->parse->havingQual != NULL ||
		root->parse->distinctClause != NIL || root->parse->hasDistinctOn ||
		root->parse->rowMarks != NIL || root->parse->setOperations != NULL ||
		root->parse->hasForUpdate)
		return false;
	if (root->parse->limitOption != LIMIT_OPTION_COUNT || root->parse->limitCount == NULL)
		return false;
	if (contain_var_clause(root->parse->limitCount) ||
		contain_volatile_functions(root->parse->limitCount) ||
		contain_subplans(root->parse->limitCount))
		return false;
	if (root->parse->limitOffset != NULL &&
		(contain_var_clause(root->parse->limitOffset) ||
		 contain_volatile_functions(root->parse->limitOffset) ||
		 contain_subplans(root->parse->limitOffset)))
		return false;
	if (root->query_pathkeys == NIL ||
		!pathkeys_contained_in(root->query_pathkeys, ipath->path.pathkeys))
		return false;

	return true;
}

static IncludePathInfo *
MatchIncludeIndex(PlannerInfo *root, RelOptInfo *rel, IndexPath *ipath)
{
	IndexOptInfo *index = ipath->indexinfo;
	IncludePathInfo *info;
	IncludeMatchContext ctx;
	Relation	irel;
	Ivfincres2MetaInfo meta;
	List	   *trees = NIL;
	List	   *selec = NIL;
	ListCell   *lc;
	bool		allPushed = true;

	if (index->relam != Ivfincres2AmOid())
		return NULL;
	if (index->hypothetical)
		return NULL;
	if (index->nkeycolumns != 1 || index->ncolumns <= index->nkeycolumns)
		return NULL;

	irel = index_open(index->indexoid, NoLock);
	Ivfincres2ReadMeta(irel, &meta);
	index_close(irel, NoLock);

	if (meta.version != IVFINCRES2_VERSION_INCLUDE || meta.includeCount <= 0)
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
		{
			allPushed = false;
			continue;
		}
		if (!restriction_is_securely_promotable(rinfo, rel) ||
			contain_volatile_functions((Node *) rinfo->clause) ||
			contain_subplans((Node *) rinfo->clause))
		{
			allPushed = false;
			continue;
		}

		tree = BuildIncludeTree(&ctx, (Node *) rinfo->clause, &exact);
		if (tree == NULL)
		{
			allPushed = false;
			continue;
		}

		if (!exact)
			allPushed = false;

		trees = lappend(trees, tree);
		selec = lappend(selec, exact ? (Node *) rinfo : IncludeTreeExpr(tree));
	}

	if (trees == NIL)
		return NULL;

	info = palloc0_object(IncludePathInfo);
	info->lists = meta.lists;
	info->dimensions = meta.dimensions;
	info->includeCount = meta.includeCount;
	info->allPushed = allPushed;
	info->hasTopK = CanPruneTopK(root, ipath);
	if (info->hasTopK)
	{
		info->limitCount = copyObject(root->parse->limitCount);
		info->limitOffset = root->parse->limitOffset != NULL ?
			copyObject(root->parse->limitOffset) : NULL;
	}
	info->root = MakeIncludeComposite(IVFINCRES2_INCLUDE_AND, trees);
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

	startup = Ivfincres2EstimateStartupCost(root, rel, ivfpath->indexinfo,
											info->lists, info->dimensions,
											info->includeCount,
											info->sigmaPush, sigmaAll,
											info->nleaves, info->chainBytes,
											info->hasTopK,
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

#if PG_VERSION_NUM < 180000
	if (!enable_indexscan)
	{
		startup += disable_cost;
		total += disable_cost;
	}
#endif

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
	cpath->methods = &ivfincres2_include_path_methods;

	CostIncludePath(root, rel, cpath, ivfpath, info);
	add_path(rel, (Path *) cpath);
}

static List *
SnapshotIvfincres2Paths(RelOptInfo *rel, Oid amoid)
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
Ivfincres2IncludePathlistHook(PlannerInfo *root, RelOptInfo *rel, Index rti,
							 RangeTblEntry *rte)
{
	Oid			amoid;
	List	   *ivfpaths;
	ListCell   *lc;

	amoid = Ivfincres2AmOid();
	ivfpaths = OidIsValid(amoid) ? SnapshotIvfincres2Paths(rel, amoid) : NIL;

	if (prev_set_rel_pathlist_hook)
		prev_set_rel_pathlist_hook(root, rel, rti, rte);

	if (!ivfincres2_include_filter)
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
		IncludePathInfo *info = MatchIncludeIndex(root, rel, ipath);

		if (info == NULL)
			continue;

		if (!info->hasTopK)
		{
			double		entries = rel->tuples / (double) Max(info->lists, 1);
			double		bitmapBytes;

			if (entries < 0.0)
				entries = 0.0;
			bitmapBytes = ceil(entries / 8.0);
			if (bitmapBytes > (double) Ivfincres2IncludeMemBudget())
				continue;
		}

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

	if (node->kind == IVFINCRES2_INCLUDE_LEAF)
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
Ivfincres2IncludePlanCustomPath(PlannerInfo *root, RelOptInfo *rel,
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
	List	   *limitExprs = NIL;
	List	   *flags;

	physTlist = build_physical_tlist(root, rel);
	if (physTlist == NIL)
		elog(ERROR, "could not build physical tlist for ivfincres2 include scan");
	childPlan->targetlist = physTlist;

	EncodeIncludeTree(info->root, &shape, &leafQuals);
	displayQuals = make_ands_implicit((Expr *) copyObject(IncludeTreeExpr(info->root)));

	if (info->hasTopK && info->limitCount != NULL)
	{
		limitExprs = lappend(limitExprs, info->limitCount);
		if (info->limitOffset != NULL)
			limitExprs = lappend(limitExprs, info->limitOffset);
	}

	flags = list_make2_int(info->allPushed ? 1 : 0, info->hasTopK ? 1 : 0);

	cscan->scan.plan.targetlist = tlist;
	cscan->scan.plan.qual = NIL;
	cscan->scan.scanrelid = rel->relid;
	cscan->flags = best_path->flags;
	cscan->custom_plans = custom_plans;
	cscan->custom_exprs = list_make3(leafQuals, displayQuals, limitExprs);
	cscan->custom_private = list_make2(shape, flags);
	cscan->custom_scan_tlist = NIL;
	cscan->methods = &ivfincres2_include_scan_methods;

	return (Plan *) cscan;
}

static Node *
Ivfincres2IncludeCreateScanState(CustomScan *cscan)
{
	Ivfincres2IncludeScanState *node;

	node = (Ivfincres2IncludeScanState *) newNode(sizeof(Ivfincres2IncludeScanState),
												 T_CustomScanState);
	node->css.methods = &ivfincres2_include_exec_methods;
	node->filter = NULL;
	node->allPushed = false;
	node->hasTopK = false;
	node->limitCountState = NULL;
	node->limitOffsetState = NULL;
	node->limitEcontext = NULL;
	node->heapFetch = NULL;
	node->heapSlot = NULL;
	node->heapQual = NULL;
	node->heapEcontext = NULL;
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
		elog(ERROR, "ivfincres2 include filter shape is truncated");

	return list_nth_int(ds->shape, ds->shapePos++);
}

static void
DecodeIncludeNode(IncludeDecodeState *ds, Ivfincres2IncludeNode *node)
{
	check_stack_depth();

	node->kind = (Ivfincres2IncludeNodeKind) NextShapeInt(ds);

	switch (node->kind)
	{
		case IVFINCRES2_INCLUDE_LEAF:
			{
				int			chainIndex = NextShapeInt(ds);
				Ivfincres2IncludeColumn *col;

				if (chainIndex < 0 || chainIndex >= ds->filter->ncolumns)
					elog(ERROR, "ivfincres2 include chain index %d is out of range", chainIndex);
				if (ds->leafPos >= list_length(ds->leafQuals))
					elog(ERROR, "ivfincres2 include filter has too few leaf quals");

				col = &ds->filter->columns[chainIndex];
				if (col->tupdesc == NULL)
				{
					col->chainIndex = chainIndex;
					col->indexAttno = (AttrNumber) (chainIndex + 2);
					col->tupdesc = Ivfincres2OneColumnDesc(ds->indexRel, col->indexAttno);
					col->slot = MakeSingleTupleTableSlot(col->tupdesc, &TTSOpsVirtual);
				}

				node->chainIndex = chainIndex;
				node->qual = ExecInitQual((List *) list_nth(ds->leafQuals, ds->leafPos++),
										  ds->parent);
				break;
			}
		case IVFINCRES2_INCLUDE_AND:
		case IVFINCRES2_INCLUDE_OR:
			node->nchildren = NextShapeInt(ds);
			if (node->nchildren < 1)
				elog(ERROR, "ivfincres2 include filter node has %d children", node->nchildren);

			node->children = palloc0_array_checked(Ivfincres2IncludeNode, node->nchildren);
			for (int i = 0; i < node->nchildren; i++)
				DecodeIncludeNode(ds, &node->children[i]);
			break;
		default:
			elog(ERROR, "unrecognized ivfincres2 include node kind: %d", (int) node->kind);
	}
}

static void
EvaluateLimitK(Ivfincres2IncludeScanState *node, bool *hasLimitKOut, int *targetKOut)
{
	Datum		val;
	bool		isnull;
	int64		cnt;
	int64		off = 0;

	*hasLimitKOut = false;
	*targetKOut = 0;

	if (!node->hasTopK || node->limitCountState == NULL || node->limitEcontext == NULL)
		return;

	ResetExprContext(node->limitEcontext);
	val = ExecEvalExpr(node->limitCountState, node->limitEcontext, &isnull);
	if (isnull)
		return;

	cnt = DatumGetInt64(val);
	if (cnt < 0)
		return;
	if (cnt == 0)
	{
		*hasLimitKOut = true;
		*targetKOut = 0;
		return;
	}

	if (node->limitOffsetState != NULL)
	{
		Datum		oval = ExecEvalExpr(node->limitOffsetState, node->limitEcontext, &isnull);

		if (!isnull)
		{
			off = DatumGetInt64(oval);
			if (off < 0)
				return;
		}
	}

	if (cnt > (int64) (INT_MAX / 2) - off)
		return;

	*hasLimitKOut = true;
	*targetKOut = (int) (cnt + off);
}

static void
Ivfincres2IncludeBegin(CustomScanState *css, EState *estate, int eflags)
{
	Ivfincres2IncludeScanState *node = (Ivfincres2IncludeScanState *) css;
	CustomScan *cscan = (CustomScan *) css->ss.ps.plan;
	IndexScanState *child;
	Ivfincres2IncludeFilter *filter;
	Ivfincres2MetaInfo meta;
	IncludeDecodeState ds;
	List	   *flags;
	List	   *limitExprs;

	node->filter = NULL;
	node->allPushed = false;
	node->hasTopK = false;
	node->limitCountState = NULL;
	node->limitOffsetState = NULL;
	node->limitEcontext = NULL;
	node->heapFetch = NULL;
	node->heapSlot = NULL;
	node->heapQual = NULL;
	node->heapEcontext = NULL;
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
	Ivfincres2ReadMeta(child->iss_RelationDesc, &meta);

	flags = (List *) lsecond(cscan->custom_private);
	node->allPushed = (list_nth_int(flags, 0) != 0);
	node->hasTopK = (list_nth_int(flags, 1) != 0);

	filter = palloc0_object(Ivfincres2IncludeFilter);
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

	filter->root = palloc0_object(Ivfincres2IncludeNode);
	DecodeIncludeNode(&ds, filter->root);

	if (ds.shapePos != list_length(ds.shape) || ds.leafPos != list_length(ds.leafQuals))
		elog(ERROR, "ivfincres2 include filter shape does not match its quals");

	limitExprs = (List *) lthird(cscan->custom_exprs);
	if (node->hasTopK && list_length(limitExprs) >= 1)
	{
		node->limitCountState = ExecInitExpr((Expr *) linitial(limitExprs), &css->ss.ps);
		if (list_length(limitExprs) >= 2)
			node->limitOffsetState = ExecInitExpr((Expr *) lsecond(limitExprs), &css->ss.ps);
		node->limitEcontext = CreateExprContext(estate);
	}
	else
		node->hasTopK = false;

	node->heapFetch = table_index_fetch_begin(child->ss.ss_currentRelation);
	node->heapSlot = table_slot_create(child->ss.ss_currentRelation, NULL);
	node->heapEcontext = CreateExprContext(estate);
	node->heapQual = node->allPushed ? NULL : child->ss.ps.qual;

	node->filter = filter;
}

static void
InjectIncludeFilter(Ivfincres2IncludeScanState *node)
{
	IndexScanState *child;
	bool		hasLimitK = false;
	int			targetK = 0;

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

	Ivfincres2ScanSetIncludeFilter(child->iss_ScanDesc, node->filter);
	EvaluateLimitK(node, &hasLimitK, &targetK);
	Ivfincres2ScanSetTopK(child->iss_ScanDesc, hasLimitK, targetK);
	Ivfincres2ScanSetHeapContext(child->iss_ScanDesc,
								 child->ss.ss_currentRelation,
								 node->css.ss.ps.state->es_snapshot,
								 node->heapFetch,
								 node->heapSlot,
								 node->heapQual,
								 node->heapEcontext);
	node->injected = true;
}

static void
UninjectIncludeFilter(Ivfincres2IncludeScanState *node)
{
	IndexScanState *child;

	if (!node->injected)
		return;

	child = castNode(IndexScanState, linitial(node->css.custom_ps));

	if (child->iss_ScanDesc != NULL)
	{
		Ivfincres2ScanSetIncludeFilter(child->iss_ScanDesc, NULL);
		Ivfincres2ScanSetTopK(child->iss_ScanDesc, false, 0);
		Ivfincres2ScanSetHeapContext(child->iss_ScanDesc, NULL, InvalidSnapshot,
									 NULL, NULL, NULL, NULL);
	}

	node->injected = false;
}

static TupleTableSlot *
Ivfincres2IncludeExec(CustomScanState *css)
{
	Ivfincres2IncludeScanState *node = (Ivfincres2IncludeScanState *) css;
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
Ivfincres2IncludeReScan(CustomScanState *css)
{
	Ivfincres2IncludeScanState *node = (Ivfincres2IncludeScanState *) css;
	IndexScanState *child = castNode(IndexScanState, linitial(css->custom_ps));

	if (node->heapFetch != NULL)
		table_index_fetch_reset(node->heapFetch);

	if (node->injected && child->iss_ScanDesc != NULL)
	{
		bool		hasLimitK = false;
		int			targetK = 0;

		EvaluateLimitK(node, &hasLimitK, &targetK);
		Ivfincres2ScanSetTopK(child->iss_ScanDesc, hasLimitK, targetK);
	}

	if (css->ss.ps.chgParam != NULL)
		UpdateChangedParamSet((PlanState *) child, css->ss.ps.chgParam);

	if (child->ss.ps.chgParam == NULL)
		ExecReScan((PlanState *) child);
}

static void
Ivfincres2IncludeEnd(CustomScanState *css)
{
	Ivfincres2IncludeScanState *node = (Ivfincres2IncludeScanState *) css;
	Ivfincres2IncludeFilter *filter = node->filter;

	UninjectIncludeFilter(node);

	if (node->heapFetch != NULL)
	{
		table_index_fetch_end(node->heapFetch);
		node->heapFetch = NULL;
	}
	if (node->heapSlot != NULL)
	{
		ExecDropSingleTupleTableSlot(node->heapSlot);
		node->heapSlot = NULL;
	}
	if (node->heapEcontext != NULL)
	{
		FreeExprContext(node->heapEcontext, false);
		node->heapEcontext = NULL;
	}
	if (node->limitEcontext != NULL)
	{
		FreeExprContext(node->limitEcontext, false);
		node->limitEcontext = NULL;
	}

	ExecEndNode((PlanState *) linitial(css->custom_ps));

	if (filter == NULL)
		return;

	for (int i = 0; i < filter->ncolumns; i++)
	{
		Ivfincres2IncludeColumn *col = &filter->columns[i];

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
Ivfincres2IncludeExplain(CustomScanState *css, List *ancestors, ExplainState *es)
{
	Ivfincres2IncludeScanState *node = (Ivfincres2IncludeScanState *) css;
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
		int64		boundVisited = 0;
		int64		filterEvals = 0;
		int64		filterPassed = 0;
		int64		exactDistances = 0;
		int64		heapChecks = 0;

		if (child != NULL && child->iss_ScanDesc != NULL)
			Ivfincres2ScanGetStats(child->iss_ScanDesc,
								   &boundVisited, &filterEvals,
								   &filterPassed, &exactDistances, &heapChecks);

		ExplainPropertyInteger("Bound Visited", NULL, boundVisited, es);
		ExplainPropertyInteger("Filter Evals", NULL, filterEvals, es);
		ExplainPropertyInteger("Filter Passed", NULL, filterPassed, es);
		ExplainPropertyInteger("Exact Distances", NULL, exactDistances, es);
		ExplainPropertyInteger("Heap Checks", NULL, heapChecks, es);

		if (node->filter != NULL && node->filter->fallbackReason != NULL)
			ExplainPropertyText("Include Fallback", node->filter->fallbackReason, es);
	}
}

void
Ivfincres2IncludeInit(void)
{
	prev_set_rel_pathlist_hook = set_rel_pathlist_hook;
	set_rel_pathlist_hook = Ivfincres2IncludePathlistHook;
	RegisterCustomScanMethods(&ivfincres2_include_scan_methods);
}
