#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cg.h"
#include "inlineasm.h"

/* ---------------------------------------------------------------- */
/* Helpers                                                          */
/* ---------------------------------------------------------------- */

#define GROW(arr, n, cap, first) do { \
		if ((n) == (cap)) { \
			(cap) = (cap) ? (cap) * 2 : (first); \
			(arr) = xrealloc((arr), (cap) * sizeof(*(arr))); \
		} \
	} while (0)

static void *alloc(struct cg *g, usize size)
{
	void *p = arena_alloc(&g->arena, size ? size : 1, 8);
	memset(p, 0, size ? size : 1);
	return p;
}

u32 cg_vreg(struct cg *g, u8 cls, u8 size)
{
	GROW(g->vregs, g->nvregs, g->capvregs, 256);
	struct vreg *v = &g->vregs[g->nvregs];
	memset(v, 0, sizeof(*v));
	v->cls = cls;
	v->size = size;
	v->allowed = g->allocatable[cls];
	return VREG0 + g->nvregs++;
}

struct vreg *cg_v(struct cg *g, u32 reg)
{
	return &g->vregs[reg - VREG0];
}

u32 cg_slot(struct cg *g, u32 size, u32 align)
{
	GROW(g->slots, g->nslots, g->capslots, 32);
	g->slots[g->nslots] = (struct fslot) { size ? size : 1, align ? align : 1, 0 };
	return g->nslots++;
}

u32 cg_block(struct cg *g)
{
	GROW(g->blocks, g->nblocks, g->capblocks, 32);
	struct mblock *b = &g->blocks[g->nblocks];
	memset(b, 0, sizeof(*b));
	b->idom = UINT32_MAX;
	return g->nblocks++;
}

void cg_edge(struct cg *g, u32 from, u32 to)
{
	struct mblock *f = &g->blocks[from];
	if (f->nsuccs == f->capsuccs) {
		u32 cap = f->capsuccs ? f->capsuccs * 2 : 2;
		u32 *s = alloc(g, cap * sizeof(*s));
		if (f->nsuccs)
			memcpy(s, f->succs, f->nsuccs * sizeof(*s));
		f = &g->blocks[from];
		f->succs = s;
		f->capsuccs = cap;
	}
	f->succs[f->nsuccs++] = to;
}

struct minst *cg_insert(struct cg *g, u32 block, u32 at, u16 op, u16 nops)
{
	struct mblock *b = &g->blocks[block];
	GROW(b->insts, b->ninsts, b->capinsts, 16);
	memmove(b->insts + at + 1, b->insts + at, (b->ninsts - at) * sizeof(*b->insts));
	b->ninsts++;
	struct minst *m = &b->insts[at];
	memset(m, 0, sizeof(*m));
	m->op = op;
	m->nops = nops;
	m->loc = g->loc;
	m->o = alloc(g, nops * sizeof(*m->o));
	return m;
}

struct minst *cg_emit(struct cg *g, u32 block, u16 op, u16 nops)
{
	return cg_insert(g, block, g->blocks[block].ninsts, op, nops);
}

u64 cg_rodata(struct cg *g, const void *data, u32 size, u32 align)
{
	/* Small constants are often repeated (0.5, sign masks): look for an equal one. */
	struct obj_section *s = &g->obj->sec[SEC_RODATA];
	if (s->data && size <= 16) {
		for (u64 at = 0; at + size <= s->size && at < 4096; at += align)
			if (memcmp(s->data + at, data, size) == 0)
				return at;
	}
	return obj_append(g->obj, SEC_RODATA, data, size, align);
}

static u32 popcount64(u64 x)
{
	return (u32)__builtin_popcountll(x);
}

/* (x is not 0) */
static u32 lowest_bit(u64 x)
{
	return (u32)__builtin_ctzll(x);
}

static bool is_vreg(u32 r)
{
	return r >= VREG0;
}

/* ---------------------------------------------------------------- */
/* Control flow graph                                               */
/* ---------------------------------------------------------------- */

static u8 op_of(const struct ir *ir, ir_ref r)
{
	return ir_node(ir, r)->op;
}

/* The control node after `cur` in its block, or the block's end (If, Return, Region/Loop). */
static ir_ref control_next(const struct ir *ir, ir_ref cur)
{
	const struct ir_node *n = ir_node(ir, cur);
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir_out(ir, cur, k);
		if (!u)
			continue;
		u8 op = op_of(ir, u);
		if ((op == NODE_IF || op == NODE_JUMPTABLE || op == NODE_RETURN || op == NODE_TRAP || op == NODE_CALL) && ir_in(ir, u, 0) == cur)
			return u;
		if (op == NODE_REGION || op == NODE_LOOP)
			return u;
	}
	return IR_NONE;
}

static ir_ref call_proj(const struct ir *ir, ir_ref call, u32 index)
{
	const struct ir_node *n = ir_node(ir, call);
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir_out(ir, call, k);
		if (u && op_of(ir, u) == NODE_PROJ && ir_in(ir, u, 0) == call && ir_node(ir, u)->u.in[1] == index)
			return u;
	}
	return IR_NONE;
}

/* The block a head node (Start, Region, Loop, CProj) starts, creating it when first seen. */
static u32 head_block(struct cg *g, ir_ref head, u32 *stack, u32 *sp)
{
	if (g->block_of[head] != UINT32_MAX)
		return g->block_of[head];
	u32 b = cg_block(g);
	g->blocks[b].head = head;
	g->block_of[head] = b;
	stack[(*sp)++] = b;
	return b;
}

static void add_pred(struct cg *g, u32 b, u32 index, u32 pred)
{
	struct mblock *mb = &g->blocks[b];
	if (!mb->preds) {
		u32 n = op_of(g->ir, mb->head) == NODE_REGION || op_of(g->ir, mb->head) == NODE_LOOP ? ir_node(g->ir, mb->head)->nin : 1;
		mb->preds = alloc(g, (n ? n : 1) * sizeof(*mb->preds));
		mb->npreds = n;
	}
	mb->preds[index] = pred;
}

static void build_cfg(struct cg *g)
{
	const struct ir *ir = g->ir;
	u32 cap = ir->count + 1;
	u32 *stack = xmalloc(cap * sizeof(*stack));
	u32 sp = 0;
	head_block(g, ir->start, stack, &sp);
	while (sp) {
		u32 b = stack[--sp];
		ir_ref cur = g->blocks[b].head;
		for (;;) {
			ir_ref next = control_next(ir, cur);
			if (!next)
				break; /* a dead end (cannot happen after pruning) */
			u8 op = op_of(ir, next);
			if (op == NODE_CALL) {
				g->block_of[next] = b;
				ir_ref p0 = call_proj(ir, next, 0);
				if (!p0)
					break;
				g->block_of[p0] = b;
				cur = p0;
				continue;
			}
			if (op == NODE_RETURN || op == NODE_TRAP || op == NODE_IF || op == NODE_JUMPTABLE)
				g->block_of[next] = b; /* a merge is the head of its own block */
			if (op == NODE_RETURN || op == NODE_TRAP)
				break;
			if (op == NODE_JUMPTABLE) {
				/* the successors in target order */
				const struct ir_table *t = &ir->tables[ir_node(ir, ir_in(ir, next, 2))->u.value];
				ir_ref *proj = xcalloc(t->ntargets + 1, sizeof(*proj));
				const struct ir_node *n = ir_node(ir, next);
				for (u32 k = 0; k < n->nout; k++) {
					ir_ref u = ir_out(ir, next, k);
					if (u && op_of(ir, u) == NODE_CPROJ && ir_in(ir, u, 0) == next && ir_node(ir, u)->u.in[1] < t->ntargets)
						proj[ir_node(ir, u)->u.in[1]] = u;
				}
				for (u32 k = 0; k < t->ntargets; k++) {
					if (!proj[k]) {
						fprintf(stderr, "xcc: internal error: jump table target %u missing\n", k);
						abort();
					}
					u32 bk = head_block(g, proj[k], stack, &sp);
					cg_edge(g, b, bk);
					add_pred(g, bk, 0, b);
				}
				free(proj);
				break;
			}
			if (op == NODE_IF) {
				ir_ref t = IR_NONE, f = IR_NONE;
				const struct ir_node *n = ir_node(ir, next);
				for (u32 k = 0; k < n->nout; k++) {
					ir_ref u = ir_out(ir, next, k);
					if (u && op_of(ir, u) == NODE_CPROJ && ir_node(ir, u)->u.in[1] == 0)
						t = u;
					else if (u && op_of(ir, u) == NODE_CPROJ)
						f = u;
				}
				u32 bt = head_block(g, t, stack, &sp), bf = head_block(g, f, stack, &sp);
				cg_edge(g, b, bt);
				cg_edge(g, b, bf);
				add_pred(g, bt, 0, b);
				add_pred(g, bf, 0, b);
				break;
			}
			/* A merge: `cur` is one of its inputs. */
			u32 m = head_block(g, next, stack, &sp);
			cg_edge(g, b, m);
			for (u32 i = 0; i < ir_node(ir, next)->nin; i++)
				if (ir_in(ir, next, i) == cur)
					add_pred(g, m, i, b);
			break;
		}
	}
	free(stack);
}

/* Reverse postorder (blocks renumbered in it: then a block's dominators come first). */
static void order_blocks(struct cg *g)
{
	u32 n = g->nblocks;
	u32 *post = xmalloc(n * sizeof(*post)), np = 0;
	u8 *state = xcalloc(n, 1);
	u32 *stack = xmalloc(n * sizeof(*stack)), *edge = xmalloc(n * sizeof(*edge)), sp = 0;
	stack[sp] = 0;
	edge[sp++] = 0;
	state[0] = 1;
	while (sp) {
		u32 b = stack[sp - 1];
		if (edge[sp - 1] < g->blocks[b].nsuccs) {
			u32 s = g->blocks[b].succs[edge[sp - 1]++];
			if (!state[s]) {
				state[s] = 1;
				stack[sp] = s;
				edge[sp++] = 0;
			}
		} else {
			post[np++] = b;
			sp--;
		}
	}
	/* new index of old block */
	u32 *map = xmalloc(n * sizeof(*map));
	for (u32 i = 0; i < np; i++)
		map[post[np - 1 - i]] = i;
	struct mblock *nb = xmalloc((g->capblocks ? g->capblocks : 1) * sizeof(*nb));
	for (u32 i = 0; i < np; i++) {
		nb[i] = g->blocks[post[np - 1 - i]];
		for (u32 k = 0; k < nb[i].nsuccs; k++)
			nb[i].succs[k] = map[nb[i].succs[k]];
		for (u32 k = 0; k < nb[i].npreds; k++)
			nb[i].preds[k] = map[nb[i].preds[k]];
		nb[i].order = i;
	}
	free(g->blocks);
	g->blocks = nb;
	g->nblocks = np;
	for (ir_ref r = 1; r < g->ir->count; r++)
		if (g->block_of[r] != UINT32_MAX)
			g->block_of[r] = map[g->block_of[r]];
	free(map);
	free(post);
	free(state);
	free(stack);
	free(edge);
}

/* Dominators (Cooper, Harvey, Kennedy: "A Simple, Fast Dominance Algorithm"); also irreducible graphs. */
static u32 intersect(struct cg *g, u32 a, u32 b)
{
	while (a != b) {
		while (a > b)
			a = g->blocks[a].idom;
		while (b > a)
			b = g->blocks[b].idom;
	}
	return a;
}

static void dominators(struct cg *g)
{
	g->blocks[0].idom = 0;
	bool changed = true;
	while (changed) {
		changed = false;
		for (u32 b = 1; b < g->nblocks; b++) {
			struct mblock *mb = &g->blocks[b];
			u32 d = UINT32_MAX;
			for (u32 k = 0; k < mb->npreds; k++) {
				u32 p = mb->preds[k];
				if (g->blocks[p].idom == UINT32_MAX)
					continue;
				d = d == UINT32_MAX ? p : intersect(g, p, d);
			}
			if (d != mb->idom) {
				mb->idom = d;
				changed = true;
			}
		}
	}
}

static bool dominates(struct cg *g, u32 a, u32 b)
{
	while (b != a && b != 0)
		b = g->blocks[b].idom;
	return a == b;
}

static u32 dom_depth(struct cg *g, u32 b)
{
	u32 d = 0;
	while (b) {
		b = g->blocks[b].idom;
		d++;
	}
	return d;
}

/* Loop depth: each edge back to an earlier block makes a loop of the blocks that reach it. */
static void loops(struct cg *g)
{
	u32 n = g->nblocks;
	u32 *stack = xmalloc(2 * n * sizeof(*stack) + 1);
	u32 *mark = xcalloc(n, sizeof(*mark));
	for (ir_ref r = 1; r < g->ir->count; r++)
		if (op_of(g->ir, r) == NODE_CALL && g->block_of[r] != UINT32_MAX)
			g->blocks[g->block_of[r]].has_call = true;
	u32 epoch = 0;
	for (u32 u = 0; u < n; u++) {
		for (u32 k = 0; k < g->blocks[u].nsuccs; k++) {
			u32 h = g->blocks[u].succs[k];
			if (h > u)
				continue; /* forward edge */
			epoch++;
			u32 sp = 0, first = 0;
			u32 *body = stack + n; /* (the blocks of this loop, for the calls flag) */
			mark[h] = epoch;
			g->blocks[h].loop_depth++;
			body[first++] = h;
			if (mark[u] != epoch) {
				mark[u] = epoch;
				stack[sp++] = u;
			}
			while (sp) {
				u32 b = stack[--sp];
				g->blocks[b].loop_depth++;
				body[first++] = b;
				for (u32 j = 0; j < g->blocks[b].npreds; j++) {
					u32 p = g->blocks[b].preds[j];
					if (mark[p] != epoch && p >= h) {
						mark[p] = epoch;
						stack[sp++] = p;
					}
				}
			}
			bool calls = false;
			for (u32 i = 0; i < first && !calls; i++)
				calls = g->blocks[body[i]].has_call;
			for (u32 i = 0; calls && i < first; i++)
				g->blocks[body[i]].loop_calls = true;
		}
	}
	free(stack);
	free(mark);
}

/* ---------------------------------------------------------------- */
/* Scheduling                                                       */
/* ---------------------------------------------------------------- */

enum { K_NONE, K_REMAT, K_PINNED, K_FLOAT, K_MEMSTATE };

static bool is_mem_op(u8 op)
{
	switch (op) {
	case NODE_ASM: case NODE_ATOMIC: case NODE_LOAD: case NODE_VLOAD: case NODE_STORE: case NODE_COPY: case NODE_CLEAR: case NODE_CALL:
	case NODE_VASTART: case NODE_VAARG: case NODE_ALLOCA: case NODE_STACKSAVE: case NODE_STACKRESTORE:
		return true;
	default:
		return false;
	}
}

/* Does memory operation `op` produce a memory state? (Loads only read.) */
static bool is_producer(u8 op)
{
	return is_mem_op(op) && op != NODE_LOAD;
}

static u8 node_kind(const struct ir *ir, ir_ref r)
{
	const struct ir_node *n = ir_node(ir, r);
	switch (n->op) {
	case NODE_DEAD: case NODE_START: case NODE_STOP: case NODE_REGION: case NODE_LOOP: case NODE_CPROJ:
		return K_NONE;
	case NODE_GLOBAL:
		/* (computed once and hoisted out of loops; under pressure the allocator rematerializes it) */
		return K_FLOAT;
	case NODE_CONST:
		return n->type.kind == IRT_FLOAT ? K_FLOAT : K_REMAT;
	case NODE_SLOT:
		return K_REMAT;
	case NODE_IF: case NODE_JUMPTABLE: case NODE_RETURN: case NODE_TRAP: case NODE_PARAM:
		return K_PINNED;
	case NODE_PHI:
		return n->type.kind == IRT_MEM ? K_MEMSTATE : K_PINNED;
	case NODE_PROJ:
		if (n->type.kind == IRT_MEM)
			return K_MEMSTATE;
		if (op_of(ir, ir_in(ir, r, 0)) == NODE_START)
			return K_NONE;
		if (n->type.kind == IRT_CTRL)
			return K_NONE;
		return K_PINNED;
	default:
		if (is_mem_op(n->op))
			return K_PINNED;
		return K_FLOAT;
	}
}

/* The block of a pinned node. */
static u32 pinned_block(struct cg *g, ir_ref r)
{
	const struct ir *ir = g->ir;
	u8 op = op_of(ir, r);
	if (op == NODE_PHI)
		return g->block_of[ir_in(ir, r, 0)];
	if (op == NODE_PARAM)
		return 0;
	if (op == NODE_PROJ)
		return pinned_block(g, ir_in(ir, r, 0));
	if (op == NODE_IF || op == NODE_JUMPTABLE || op == NODE_RETURN || op == NODE_TRAP || op == NODE_CALL)
		return g->block_of[r];
	/* memory operations: the block of their control input */
	ir_ref c = ir_in(ir, r, 0);
	return g->block_of[c];
}

/* The number of data inputs of a node (Param/CProj/Proj: in[1] is not an edge). */
static u32 ninputs(const struct ir *ir, ir_ref r)
{
	u8 op = op_of(ir, r);
	if (op == NODE_PARAM || op == NODE_CPROJ || op == NODE_PROJ)
		return 1;
	return ir_node(ir, r)->nin;
}

/*
 * How far into its block's memory chain a value depends: 1 + the
 * position of the latest producer its in-block inputs reach (through
 * values and the memory states of loads), 0 if none. Memoized per block
 * (`stamp[r] == epoch`: `lp[r]` is known); an iterative depth-first
 * search (the graph within a block is acyclic: Phis start it).
 */
static u32 after_producers(struct cg *g, ir_ref root, u32 b, const u32 *pos, u32 *stamp, u32 epoch, u32 *lp,
			   ir_ref *stack, u32 *edge, const u8 *kind)
{
	const struct ir *ir = g->ir;
	u32 sp = 0;
	stack[sp] = root;
	edge[sp++] = 0;
	while (sp) {
		ir_ref r = stack[sp - 1];
		if (stamp[r] == epoch) {
			sp--;
			continue;
		}
		u8 o = op_of(ir, r);
		if (g->block_of[r] != b || (kind[r] != K_FLOAT && kind[r] != K_PINNED) || o == NODE_PHI || o == NODE_PARAM) {
			lp[r] = 0;
			stamp[r] = epoch;
			sp--;
			continue;
		}
		if (is_producer(o)) {
			lp[r] = pos[r] + 1;
			stamp[r] = epoch;
			sp--;
			continue;
		}
		u32 nin = ninputs(ir, r);
		bool pushed = false;
		while (edge[sp - 1] < nin) {
			ir_ref in = ir_in(ir, r, edge[sp - 1]++);
			if (in && op_of(ir, in) == NODE_PROJ && ir_node(ir, in)->type.kind == IRT_MEM)
				in = ir_in(ir, in, 0); /* a memory state: its producer */
			if (in && ir_type(ir, in).kind != IRT_CTRL && stamp[in] != epoch) {
				stack[sp] = in;
				edge[sp++] = 0;
				pushed = true;
				break;
			}
		}
		if (pushed)
			continue;
		u32 v = 0;
		for (u32 i = 0; i < nin; i++) {
			ir_ref in = ir_in(ir, r, i);
			if (in && op_of(ir, in) == NODE_PROJ && ir_node(ir, in)->type.kind == IRT_MEM)
				in = ir_in(ir, in, 0);
			if (in && ir_type(ir, in).kind != IRT_CTRL && stamp[in] == epoch && lp[in] > v)
				v = lp[in];
		}
		lp[r] = v;
		stamp[r] = epoch;
		sp--;
	}
	return lp[root];
}

static void schedule(struct cg *g)
{
	const struct ir *ir = g->ir;
	u32 count = ir->count;
	u8 *kind = alloc(g, count);
	u32 *early = alloc(g, count * sizeof(*early));
	u8 *pinned_here = alloc(g, count); /* not hoisted (may trap, or depends on what may) */
	u32 *depth = alloc(g, g->nblocks * sizeof(*depth));
	for (u32 b = 0; b < g->nblocks; b++)
		depth[b] = dom_depth(g, b);

	/* Pinned nodes are placed; floating ones get the earliest legal block (inputs first). */
	ir_ref *topo = xmalloc(count * sizeof(*topo));
	u32 ntopo = 0;
	u8 *state = xcalloc(count, 1);
	ir_ref *stack = xmalloc(count * sizeof(*stack));
	u32 *edge = xmalloc(count * sizeof(*edge));
	for (ir_ref r = 1; r < count; r++) {
		kind[r] = node_kind(ir, r);
		if (kind[r] == K_PINNED) {
			g->block_of[r] = pinned_block(g, r);
			early[r] = g->block_of[r];
		}
	}
	for (ir_ref root = 1; root < count; root++) {
		if (kind[root] != K_FLOAT || state[root] || !ir_node(ir, root)->nout)
			continue;
		u32 sp = 0;
		stack[sp] = root;
		edge[sp++] = 0;
		state[root] = 1;
		while (sp) {
			ir_ref r = stack[sp - 1];
			if (edge[sp - 1] < ninputs(ir, r)) {
				ir_ref in = ir_in(ir, r, edge[sp - 1]++);
				if (in && kind[in] == K_FLOAT && !state[in]) {
					state[in] = 1;
					stack[sp] = in;
					edge[sp++] = 0;
				}
				continue;
			}
			sp--;
			/* Earliest: below all of its inputs (the deepest of their blocks). */
			u32 e = 0;
			for (u32 i = 0; i < ninputs(ir, r); i++) {
				ir_ref in = ir_in(ir, r, i);
				if (!in || (kind[in] != K_FLOAT && kind[in] != K_PINNED))
					continue;
				u32 bi = early[in];
				if (depth[bi] > depth[e])
					e = bi;
			}
			early[r] = e;
			topo[ntopo++] = r;
			/* A division that may trap, and what is computed from one, is not hoisted. */
			u8 o = op_of(ir, r);
			if ((o == NODE_SDIV || o == NODE_UDIV || o == NODE_SMOD || o == NODE_UMOD)
					&& !(ir_is_const(ir, ir_in(ir, r, 1)) && ir_node(ir, ir_in(ir, r, 1))->u.value))
				pinned_here[r] = 1;
			for (u32 i = 0; i < ninputs(ir, r); i++) {
				ir_ref in = ir_in(ir, r, i);
				if (in && kind[in] == K_FLOAT && pinned_here[in])
					pinned_here[r] = 1;
			}
		}
	}

	/* Latest: the common dominator of the uses; then up to `early`, the shallowest loop. */
	for (u32 k = ntopo; k-- > 0;) {
		ir_ref r = topo[k];
		const struct ir_node *n = ir_node(ir, r);
		u32 lca = UINT32_MAX, use_depth = UINT32_MAX;
		for (u32 j = 0; j < n->nout; j++) {
			ir_ref u = ir_out(ir, r, j);
			if (!u)
				continue;
			u32 ub;
			if (op_of(ir, u) == NODE_PHI) {
				/* used at the end of the predecessor its value comes from */
				u32 pb = g->block_of[ir_in(ir, u, 0)];
				ub = UINT32_MAX;
				for (u32 i = 1; i < ir_node(ir, u)->nin; i++)
					if (ir_in(ir, u, i) == r) {
						u32 x = g->blocks[pb].preds[i - 1];
						ub = ub == UINT32_MAX ? x : intersect(g, ub, x);
					}
			} else if (kind[u] == K_FLOAT || kind[u] == K_PINNED) {
				ub = g->block_of[u];
			} else {
				continue;
			}
			if (ub == UINT32_MAX)
				continue;
			if (g->blocks[ub].loop_depth < use_depth)
				use_depth = g->blocks[ub].loop_depth;
			lca = lca == UINT32_MAX ? ub : intersect(g, lca, ub);
		}
		if (lca == UINT32_MAX)
			lca = early[r];
		u32 best = lca;
		for (u32 b = lca; !pinned_here[r] && b != early[r] && b != 0;) {
			b = g->blocks[b].idom;
			if (g->blocks[b].loop_depth < g->blocks[best].loop_depth)
				best = b;
			if (b == early[r])
				break;
		}
		if (!dominates(g, early[r], best))
			best = early[r];
		g->block_of[r] = best;
		/*
		 * An address or constant not taken out of a loop, or out of one
		 * with calls (it would live across them: a callee-saved register or
		 * a spill, for what a lea or a load does again): computed at each use.
		 */
		if ((n->op == NODE_GLOBAL || n->op == NODE_CONST)
				&& (g->blocks[best].loop_depth >= use_depth || g->blocks[lca].loop_calls)) {
			g->block_of[r] = UINT32_MAX;
			kind[r] = K_REMAT;
		}
	}

	/* Per block: the nodes, then an order that respects data, memory and anti-dependences. */
	u32 nb = g->nblocks;
	u32 *cnt = alloc(g, nb * sizeof(*cnt));
	for (ir_ref r = 1; r < count; r++)
		if ((kind[r] == K_FLOAT || kind[r] == K_PINNED) && g->block_of[r] != UINT32_MAX)
			cnt[g->block_of[r]]++;
	g->sched = alloc(g, nb * sizeof(*g->sched));
	g->nsched = alloc(g, nb * sizeof(*g->nsched));
	ir_ref **members = alloc(g, nb * sizeof(*members));
	u32 *nmem = alloc(g, nb * sizeof(*nmem));
	for (u32 b = 0; b < nb; b++) {
		g->sched[b] = alloc(g, (cnt[b] + 1) * sizeof(ir_ref));
		members[b] = alloc(g, (cnt[b] + 1) * sizeof(ir_ref));
	}
	for (ir_ref r = 1; r < count; r++)
		if ((kind[r] == K_FLOAT || kind[r] == K_PINNED) && g->block_of[r] != UINT32_MAX)
			members[g->block_of[r]][nmem[g->block_of[r]]++] = r;

	/*
	 * Loads and the producers that overwrite what they read: a load goes
	 * before the first producer of its block, after its memory state, that
	 * may write its bytes (an anti-dependence).
	 */
	u32 *stamp = xcalloc(count + 1, sizeof(u32)), *lp = xmalloc((count + 1) * sizeof(u32)), epoch = 0;
	ir_ref *kill_head = alloc(g, count * sizeof(*kill_head)); /* producer -> first load it must follow */
	ir_ref *kill_next = alloc(g, count * sizeof(*kill_next));
	ir_ref *chain = xmalloc((count + 1) * sizeof(*chain));
	u32 *pos = alloc(g, count * sizeof(*pos));
	for (u32 b = 0; b < nb; b++) {
		u32 nchain = 0;
		epoch++; /* (a new block: what after_producers knew is stale) */
		for (u32 i = 0; i < nmem[b]; i++) {
			ir_ref r = members[b][i];
			if (!is_producer(op_of(ir, r)))
				continue;
			ir_ref m = ir_in(ir, r, 1);
			ir_ref mp = op_of(ir, m) == NODE_PROJ ? ir_in(ir, m, 0) : m;
			if (g->block_of[mp] == b && is_producer(op_of(ir, mp)))
				continue; /* not the first of the block */
			for (ir_ref p = r; p;) {
				pos[p] = nchain;
				chain[nchain++] = p;
				ir_ref out = ir_node(ir, p)->type.kind == IRT_MEM ? p
					     : call_proj(ir, p, op_of(ir, p) == NODE_CALL ? 1 : 0);
				ir_ref nextp = IR_NONE;
				if (out) {
					const struct ir_node *on = ir_node(ir, out);
					for (u32 k = 0; k < on->nout; k++) {
						ir_ref u = ir_out(ir, out, k);
						if (u && g->block_of[u] == b && kind[u] == K_PINNED && is_producer(op_of(ir, u))
								&& ir_in(ir, u, 1) == out) {
							nextp = u;
							break;
						}
					}
				}
				p = nextp;
			}
		}
		for (u32 i = 0; i < nmem[b] && nchain; i++) {
			ir_ref l = members[b][i];
			if (op_of(ir, l) != NODE_LOAD)
				continue;
			ir_ref m = ir_in(ir, l, 1);
			ir_ref mp = op_of(ir, m) == NODE_PROJ ? ir_in(ir, m, 0) : m;
			u32 from = g->block_of[mp] == b && is_producer(op_of(ir, mp)) ? pos[mp] + 1 : 0;
			/*
			 * Nor before a producer its address depends on: the load was
			 * built after it, so its memory state skipped it only where
			 * they were proven apart (while a slot was still private:
			 * the escape it may have later does not matter).
			 */
			u32 dep = after_producers(g, ir_in(ir, l, 2), b, pos, stamp, epoch, lp, stack, edge, kind);
			if (dep > from)
				from = dep;
			u32 size = ir_type(ir, l).bits / 8;
			for (u32 k = from; k < nchain; k++) {
				if (ir_may_clobber(ir, chain[k], ir_in(ir, l, 2), size)) {
					kill_next[l] = kill_head[chain[k]];
					kill_head[chain[k]] = l;
					break;
				}
			}
		}
	}
	free(chain);
	free(stamp);
	free(lp);

	/*
	 * The order: Phis and Params, then each producer in memory order (after
	 * its in-block inputs and the loads it overwrites), then the other
	 * nodes, then the block's end. A node goes as late as its users allow,
	 * which keeps values short-lived.
	 */
	ir_ref *cursor = alloc(g, count * sizeof(*cursor)); /* DFS: next killed load to visit */
	memset(state, 0, count);
	for (u32 b = 0; b < nb; b++) {
		ir_ref *out = g->sched[b];
		u32 n = 0;
		ir_ref term = IR_NONE;
		for (u32 i = 0; i < nmem[b]; i++) {
			ir_ref r = members[b][i];
			u8 op = op_of(ir, r);
			if (op == NODE_PHI || op == NODE_PARAM) {
				out[n++] = r;
				state[r] = 2;
			} else if (op == NODE_IF || op == NODE_JUMPTABLE || op == NODE_RETURN || op == NODE_TRAP) {
				term = r;
			}
		}
		for (u32 pass = 0; pass < 3; pass++) {
			for (u32 i = 0; i < nmem[b]; i++) {
				ir_ref root = members[b][i];
				if (state[root] || (pass == 0 && !is_producer(op_of(ir, root))) || (pass == 1 && root == term))
					continue;
				u32 sp = 0;
				stack[sp] = root;
				edge[sp++] = 0;
				state[root] = 1;
				cursor[root] = kill_head[root];
				while (sp) {
					ir_ref r = stack[sp - 1];
					ir_ref next = IR_NONE;
					u32 nin = ninputs(ir, r);
					while (!next && edge[sp - 1] < nin) {
						ir_ref in = ir_in(ir, r, edge[sp - 1]++);
						if (in && op_of(ir, in) == NODE_PROJ && ir_node(ir, in)->type.kind == IRT_MEM)
							in = ir_in(ir, in, 0); /* a memory state: its producer */
						if (in && g->block_of[in] == b && !state[in] && (kind[in] == K_FLOAT || kind[in] == K_PINNED))
							next = in;
					}
					while (!next && cursor[r]) {
						ir_ref l = cursor[r];
						cursor[r] = kill_next[l];
						if (!state[l])
							next = l;
					}
					if (next) {
						state[next] = 1;
						cursor[next] = kill_head[next];
						stack[sp] = next;
						edge[sp++] = 0;
						continue;
					}
					state[r] = 2;
					out[n++] = r;
					sp--;
				}
			}
		}
		g->nsched[b] = n;
	}
	free(topo);
	free(state);
	free(stack);
	free(edge);
}

/* ---------------------------------------------------------------- */
/* Liveness                                                         */
/* ---------------------------------------------------------------- */

static u32 words(struct cg *g)
{
	/* Keep valid set storage for functions with no virtual registers. */
	return g->nvregs ? (g->nvregs + 63) / 64 : 1;
}

static bool bit(const u64 *s, u32 v)
{
	return s[v / 64] >> (v % 64) & 1;
}

static void set_bit(u64 *s, u32 v)
{
	s[v / 64] |= 1ull << (v % 64);
}

static void clear_bit(u64 *s, u32 v)
{
	s[v / 64] &= ~(1ull << (v % 64));
}

/* The virtual registers an instruction reads (Phi inputs excluded): (operand, which: 0 reg/base, 1 index). */
struct use {
	u32 reg;
	u16 op;
	u8 which;
};

static u32 uses_of(const struct minst *m, struct use *u)
{
	u32 n = 0;
	if (m->op == MOP_PHI)
		return 0;
	const struct mop *o = m->o;
	for (u32 k = 0, end = m->nops; k < end; k++, o++) {
		if (o->kind == MO_REG) {
			if ((o->flags & OF_USE) && is_vreg(o->reg))
				u[n++] = (struct use) { o->reg, (u16)k, 0 };
		} else if (o->kind == MO_MEM || o->kind == MO_ADDR) {
			if (is_vreg(o->reg))
				u[n++] = (struct use) { o->reg, (u16)k, 0 };
			if (is_vreg(o->index))
				u[n++] = (struct use) { o->index, (u16)k, 1 };
		}
	}
	return n;
}

#define MAX_USES 64

static bool op_is_def(const struct mop *o)
{
	return o->kind == MO_REG && (o->flags & OF_DEF) && is_vreg(o->reg);
}

static void liveness(struct cg *g)
{
	u32 w = words(g);
	/* one buffer for all the sets, reused by every round (an arena would keep each round's) */
	usize need = (usize)g->nblocks * 2 * w;
	if (need > g->live_cap) {
		free(g->live_buf);
		g->live_cap = need + need / 2;
		g->live_buf = xmalloc(g->live_cap * sizeof(u64));
	}
	memset(g->live_buf, 0, need * sizeof(u64));
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		mb->live_in = g->live_buf + (usize)b * 2 * w;
		mb->live_out = mb->live_in + w;
	}
	u64 *live = xmalloc(w * sizeof(u64));
	bool changed = true;
	while (changed) {
		changed = false;
		for (u32 b = g->nblocks; b-- > 0;) {
			struct mblock *mb = &g->blocks[b];
			/* out = phi inputs from here + (live_in of successors - their phi defs) */
			memset(live, 0, w * sizeof(u64));
			for (u32 k = 0; k < mb->nsuccs; k++) {
				struct mblock *s = &g->blocks[mb->succs[k]];
				for (u32 i = 0; i < w; i++)
					live[i] |= s->live_in[i];
				for (u32 j = 0; j < s->npreds; j++) {
					if (s->preds[j] != b)
						continue;
					for (u32 x = 0; x < s->ninsts && s->insts[x].op == MOP_PHI; x++) {
						const struct mop *a = &s->insts[x].o[1 + j];
						if (a->kind == MO_REG && is_vreg(a->reg))
							set_bit(live, a->reg - VREG0);
					}
				}
			}
			for (u32 i = 0; i < w; i++)
				if (live[i] != mb->live_out[i]) {
					mb->live_out[i] = live[i];
					changed = true;
				}
			for (u32 x = mb->ninsts; x-- > 0;) {
				struct minst *m = &mb->insts[x];
				for (u32 k = 0; k < m->nops; k++)
					if (op_is_def(&m->o[k]))
						clear_bit(live, m->o[k].reg - VREG0);
				struct use us[MAX_USES];
				for (u32 q = uses_of(m, us); q-- > 0;)
					set_bit(live, us[q].reg - VREG0);
			}
			for (u32 i = 0; i < w; i++)
				if (live[i] != mb->live_in[i]) {
					mb->live_in[i] = live[i];
					changed = true;
				}
		}
	}
	free(live);
}

/* ---------------------------------------------------------------- */
/* Register allocation                                              */
/* ---------------------------------------------------------------- */

/* Two-address instructions: the tied input must die there (else it is copied first). */
static void fix_tied(struct cg *g)
{
	u32 w = words(g);
	u64 *live = xmalloc(w * sizeof(u64));
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		memcpy(live, mb->live_out, w * sizeof(u64));
		for (u32 x = mb->ninsts; x-- > 0;) {
			struct minst *m = &mb->insts[x];
			if ((m->flags & MF_TIED) && m->o[1].kind == MO_REG && is_vreg(m->o[1].reg)) {
				u32 src = m->o[1].reg;
				if ((m->flags & MF_COMMUTATIVE) && bit(live, src - VREG0) && m->o[2].kind == MO_REG &&
				    is_vreg(m->o[2].reg) && !bit(live, m->o[2].reg - VREG0)) {
					m->o[1].reg = m->o[2].reg;
					m->o[2].reg = src;
					src = m->o[1].reg;
				}
				bool twice = false;
				for (u32 k = 2; k < m->nops; k++) {
					const struct mop *o = &m->o[k];
					if ((o->kind == MO_REG && o->reg == src) || ((o->kind == MO_MEM || o->kind == MO_ADDR)
							&& (o->reg == src || o->index == src)))
						twice = true;
				}
				if (bit(live, src - VREG0) || twice) {
					struct vreg sv = *cg_v(g, src); /* (a copy: cg_vreg may move the registers) */
					u32 t = cg_vreg(g, sv.cls, sv.size);
					struct minst *c = cg_insert(g, b, x, MOP_COPY, 2);
					c->o[0] = mreg(t, sv.size, OF_DEF);
					c->o[1] = mreg(src, sv.size, OF_USE);
					m = &mb->insts[x + 1];
					m->o[1].reg = t;
				}
			}
			for (u32 k = 0; k < m->nops; k++)
				if (op_is_def(&m->o[k]) && m->o[k].reg - VREG0 < w * 64)
					clear_bit(live, m->o[k].reg - VREG0);
			struct use us[MAX_USES];
			for (u32 q = uses_of(m, us); q-- > 0;)
				if (us[q].reg - VREG0 < w * 64)
					set_bit(live, us[q].reg - VREG0);
		}
	}
	free(live);
}

static u64 fixed_regs(struct cg *g, const struct minst *m)
{
	u64 f = 0;
	for (u32 k = 0; k < m->nops; k++) {
		const struct mop *o = &m->o[k];
		if (o->kind == MO_REG && is_vreg(o->reg)) {
			const struct vreg *v = cg_v(g, o->reg);
			if (popcount64(v->allowed) == 1)
				f |= v->allowed;
		} else if (o->kind == MO_REG && o->reg) {
			f |= 1ull << o->reg;
		}
	}
	return f;
}

/*
 * Constraints from the instructions: a value live across an instruction
 * must avoid the registers it clobbers or that its fixed operands use; a
 * value live while a fixed register's value is must avoid that register.
 * Also the spill costs.
 */
/*
 * Forbidden registers by events: each point where registers are avoided
 * (clobbers, fixed registers live) gets a time; a value collects the
 * registers of the events while it was live when it stops being live.
 * (Linear in the instructions, instead of a scan of the live set at each.)
 */
struct avoid_events {
	u32 t;
	u32 n;
	struct { u32 t; u64 regs; } group[64]; /* disjoint, by time (newest last): when each register was last avoided */
};

static void avoid_event(struct avoid_events *ev, u64 mask)
{
	ev->t++;
	if (ev->n && ev->group[ev->n - 1].regs == mask) {
		ev->group[ev->n - 1].t = ev->t; /* (the same registers again: typical) */
		return;
	}
	u32 k = 0;
	for (u32 i = 0; i < ev->n; i++) {
		ev->group[i].regs &= ~mask;
		if (ev->group[i].regs)
			ev->group[k++] = ev->group[i];
	}
	ev->group[k].t = ev->t;
	ev->group[k].regs = mask;
	ev->n = k + 1;
}

/* What was avoided after time `since` (the value is fixed to its own register: not that one). */
static void avoid_collect(const struct avoid_events *ev, struct vreg *v, u32 since)
{
	u64 own = popcount64(v->allowed) == 1 ? v->allowed : 0, m = 0;
	for (u32 i = ev->n; i-- > 0 && ev->group[i].t > since;)
		m |= ev->group[i].regs;
	v->forbidden |= m & ~own;
}

static void constraints(struct cg *g)
{
	u32 w = words(g);
	for (u32 i = 0; i < g->nvregs; i++) {
		g->vregs[i].forbidden = 0;
		g->vregs[i].cost = 0;
	}
	u64 *live = xmalloc(w * sizeof(u64));
	u32 *fixed_count = xcalloc(64, sizeof(*fixed_count));
	u32 *since = xmalloc((g->nvregs + 1) * sizeof(*since));
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		float weight = 1;
		for (u32 d = 0; d < mb->loop_depth && d < 6; d++)
			weight *= 8;
		memcpy(live, mb->live_out, w * sizeof(u64));
		u64 fixed_live = 0;
		memset(fixed_count, 0, 64 * sizeof(*fixed_count));
		struct avoid_events ev;
		ev.t = ev.n = 0;
		for (u32 i = 0; i < w; i++) {
			for (u64 x = live[i]; x; x &= x - 1) {
				u32 r = i * 64 + lowest_bit(x);
				struct vreg *v = &g->vregs[r];
				since[r] = 0;
				if (popcount64(v->allowed) == 1) {
					fixed_live |= v->allowed;
					fixed_count[lowest_bit(v->allowed)]++;
				}
			}
		}
		for (u32 x = mb->ninsts; x-- > 0;) {
			struct minst *m = &mb->insts[x];
			u64 avoid = m->clobbers | fixed_regs(g, m);
			/* defs end here (going backwards) */
			for (u32 k = 0; k < m->nops; k++) {
				if (!op_is_def(&m->o[k]))
					continue;
				u32 r = m->o[k].reg - VREG0;
				struct vreg *v = &g->vregs[r];
				v->cost += weight;
				if (bit(live, r)) {
					clear_bit(live, r);
					avoid_collect(&ev, v, since[r]);
					if (popcount64(v->allowed) == 1 && !--fixed_count[lowest_bit(v->allowed)])
						fixed_live &= ~v->allowed;
				}
			}
			/* live across: what is live now (after the instruction) and not defined by it */
			if (avoid || fixed_live)
				avoid_event(&ev, avoid | fixed_live);
			struct use us[MAX_USES];
			for (u32 q = uses_of(m, us); q-- > 0;) {
				u32 r = us[q].reg;
				struct vreg *v = cg_v(g, r);
				v->cost += weight;
				if (!bit(live, r - VREG0)) {
					set_bit(live, r - VREG0);
					since[r - VREG0] = ev.t;
					if (popcount64(v->allowed) == 1) {
						fixed_live |= v->allowed;
						fixed_count[lowest_bit(v->allowed)]++;
					}
				}
			}
			/* the values live while fixed uses are read */
			if (fixed_live)
				avoid_event(&ev, fixed_live);
		}
		/* live into the block: what they saw here */
		for (u32 i = 0; i < w; i++)
			for (u64 y = live[i]; y; y &= y - 1) {
				u32 r = i * 64 + lowest_bit(y);
				avoid_collect(&ev, &g->vregs[r], since[r]);
			}
	}
	free(since);
	free(live);
	free(fixed_count);

	/*
	 * A two-address result gets its source's register: the source must
	 * also meet the result's constraints (and the other way around).
	 */
	for (bool changed = true; changed;) {
		changed = false;
		for (u32 b = 0; b < g->nblocks; b++) {
			const struct mblock *mb = &g->blocks[b];
			for (u32 x = 0; x < mb->ninsts; x++) {
				const struct minst *m = &mb->insts[x];
				if (!(m->flags & MF_TIED) || m->o[1].kind != MO_REG || !is_vreg(m->o[1].reg) || !op_is_def(&m->o[0]))
					continue;
				struct vreg *d = cg_v(g, m->o[0].reg), *src = cg_v(g, m->o[1].reg);
				u64 forbid = d->forbidden | src->forbidden, allow = d->allowed & src->allowed;
				if (forbid != d->forbidden || forbid != src->forbidden || allow != d->allowed || allow != src->allowed) {
					d->forbidden = src->forbidden = forbid;
					d->allowed = src->allowed = allow;
					changed = true;
				}
			}
		}
	}
}

/* Is the register pressure everywhere within what the registers can hold? If not, pick values to spill. */
static bool check_pressure(struct cg *g, u8 *spill)
{
	u32 w = words(g);
	bool ok = true;
	for (u32 i = 0; i < g->nvregs; i++) {
		struct vreg *v = &g->vregs[i];
		if (!v->spilled && !v->no_spill && !(v->allowed & ~v->forbidden)) {
			spill[i] = 1; /* nowhere to go (e.g. a float value live across a call) */
			ok = false;
		}
	}
	u64 *live = xmalloc(w * sizeof(u64));
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		memcpy(live, mb->live_out, w * sizeof(u64));
		/* live values not spilled, by class: kept up to date, the set is scanned only when too many */
		u32 count[RC_COUNT] = { 0 };
		for (u32 i = 0; i < w; i++)
			for (u64 y = live[i]; y; y &= y - 1) {
				u32 r = i * 64 + lowest_bit(y);
				if (!spill[r])
					count[g->vregs[r].cls]++;
			}
		for (u32 x = mb->ninsts + 1; x-- > 0;) {
			/* the point after instruction x (x == ninsts: the block end), its own definitions excluded */
			struct minst *m = x < mb->ninsts ? &mb->insts[x] : NULL;
			u64 clob = m ? m->clobbers | fixed_regs(g, m) : 0;
			u32 defs[RC_COUNT] = { 0 };
			for (u32 k = 0; m && k < m->nops; k++) {
				u32 r = m->o[k].reg - VREG0;
				if (op_is_def(&m->o[k]) && bit(live, r) && !spill[r]) {
					bool again = false; /* (a register defined twice by one instruction counts once) */
					for (u32 j = 0; j < k; j++)
						again |= op_is_def(&m->o[j]) && m->o[j].reg == m->o[k].reg;
					if (!again)
						defs[g->vregs[r].cls]++;
				}
			}
			for (u8 c = 0; c < RC_COUNT; c++) {
				u32 cap = popcount64(g->allocatable[c] & ~clob);
				if (count[c] - defs[c] <= cap)
					continue;
				ok = false;
				u32 best = UINT32_MAX;
				float best_cost = 0;
				for (u32 i = 0; i < w; i++) {
					for (u64 y = live[i]; y; y &= y - 1) {
						u32 r = i * 64 + lowest_bit(y);
						struct vreg *v = &g->vregs[r];
						if (v->cls != c || spill[r])
							continue;
						bool def_here = false;
						for (u32 k = 0; m && k < m->nops; k++)
							if (op_is_def(&m->o[k]) && m->o[k].reg == VREG0 + r)
								def_here = true;
						if (def_here)
							continue;
						if (!v->no_spill && popcount64(v->allowed) > 1 && (best == UINT32_MAX || v->cost < best_cost)) {
							best = r;
							best_cost = v->cost;
						}
					}
				}
				if (best != UINT32_MAX) {
					spill[best] = 1;
					count[c]--;
				}
			}
			if (!m)
				continue;
			for (u32 k = 0; k < m->nops; k++) {
				u32 r = m->o[k].reg - VREG0;
				if (op_is_def(&m->o[k]) && bit(live, r)) {
					clear_bit(live, r);
					if (!spill[r])
						count[g->vregs[r].cls]--;
				}
			}
			struct use us[MAX_USES];
			for (u32 q = uses_of(m, us); q-- > 0;) {
				u32 r = us[q].reg - VREG0;
				if (!bit(live, r)) {
					set_bit(live, r);
					if (!spill[r])
						count[g->vregs[r].cls]++;
				}
			}
		}
	}
	free(live);
	return ok;
}

static bool is_branch(const struct minst *m)
{
	return m->flags & MF_BRANCH;
}

/* Where the end-of-block code goes: before the branches. */
static u32 block_end(const struct mblock *mb)
{
	u32 at = mb->ninsts;
	while (at > 0 && is_branch(&mb->insts[at - 1]))
		at--;
	return at;
}

/* Spill everywhere: a store after each definition, a reload (into a new short-lived register) before each use. */
/* Before instruction `at` of block b: t = the spilled value v (reloaded, or computed again). */
static struct minst *reload(struct cg *g, u32 b, u32 at, const struct minst *remat, u32 t, const struct vreg *v)
{
	if (remat) {
		struct minst *c = cg_insert(g, b, at, remat->op, remat->nops);
		u16 n = c->nops;
		struct mop *o = c->o;
		*c = *remat;
		c->nops = n;
		c->o = o;
		memcpy(c->o, remat->o, n * sizeof(struct mop));
		c->o[0].reg = t;
		return c;
	}
	struct minst *c = cg_insert(g, b, at, MOP_COPY, 2);
	c->o[0] = mreg(t, v->size, OF_DEF);
	c->o[1] = (struct mop) { .kind = MO_MEM, .slot = v->slot, .size = v->size > 8 ? 16 : 8 };
	return c;
}

static void insert_spills(struct cg *g, const u8 *spill)
{
	u32 nv = g->nvregs;
	/* only the values spilled now: the earlier ones were rewritten in their rounds */
	u8 *fresh = xcalloc(nv + 1, 1);
	for (u32 i = 0; i < nv; i++)
		if (spill[i] && !g->vregs[i].spilled)
			fresh[i] = 1;
	/*
	 * Rematerialization: a value whose definition can be repeated
	 * (constants, addresses) is computed again before each use instead
	 * of stored and reloaded; its definition goes away.
	 */
	struct minst **remat = xcalloc(nv + 1, sizeof(*remat));
	for (u32 b = 0; g->t->rematerializable && b < g->nblocks; b++) {
		const struct mblock *mb = &g->blocks[b];
		for (u32 x = 0; x < mb->ninsts; x++) {
			const struct minst *m = &mb->insts[x];
			if (!m->nops || !op_is_def(&m->o[0]) || m->o[0].reg - VREG0 >= nv || !fresh[m->o[0].reg - VREG0]
					|| !g->t->rematerializable(g, m))
				continue;
			struct minst *c = alloc(g, sizeof(*c));
			*c = *m;
			c->o = alloc(g, m->nops * sizeof(struct mop));
			memcpy(c->o, m->o, m->nops * sizeof(struct mop));
			c->o[0].flags &= (u8)~(OF_KILL | OF_DEAD | OF_KILLX);
			remat[m->o[0].reg - VREG0] = c;
		}
	}
	for (u32 i = 0; i < nv; i++) {
		if (fresh[i]) {
			g->vregs[i].spilled = true;
			if (!remat[i])
				g->vregs[i].slot = (g->vregs[i].size > 8 ? cg_slot(g, 16, 16) : cg_slot(g, 8, 8)) + 1;
		}
	}
	for (u32 b = 0; b < g->nblocks; b++) {
		u32 nphi = 0;
		while (nphi < g->blocks[b].ninsts && g->blocks[b].insts[nphi].op == MOP_PHI)
			nphi++;
		u32 stores_after = 0, skip_to = 0;
		for (u32 x = 0; x < g->blocks[b].ninsts; x++) {
			struct minst *m = &g->blocks[b].insts[x];
			if (skip_to && x >= nphi && x < nphi + skip_to) {
				/* the stores of spilled Phi definitions, after the Phis */
				continue;
			}
			if (m->op == MOP_PHI) {
				/* inputs: reloaded at the end of the predecessor */
				for (u32 j = 1; j < m->nops; j++) {
					struct mop *a = &m->o[j];
					if (a->kind != MO_REG || !is_vreg(a->reg) || a->reg - VREG0 >= nv || !fresh[a->reg - VREG0])
						continue;
					struct vreg v = *cg_v(g, a->reg);
					u32 pred = g->blocks[b].preds[j - 1];
					u32 t = cg_vreg(g, v.cls, v.size);
					cg_v(g, t)->no_spill = true;
					reload(g, pred, block_end(&g->blocks[pred]), remat[a->reg - VREG0], t, &v);
					if (pred == b) {
						/* a loop to itself: the reload went before the branches, after the Phis */
						x++;
					}
					m = &g->blocks[b].insts[x];
					m->o[j].reg = t;
				}
			} else {
				/* uses: reloaded just before */
				struct use us[MAX_USES];
				u32 nu = uses_of(m, us);
				u32 done[MAX_USES][2], nd = 0;
				for (u32 q = 0; q < nu; q++) {
					u32 r = us[q].reg;
					if (r - VREG0 >= nv || !fresh[r - VREG0])
						continue;
					u32 t = 0;
					for (u32 z = 0; z < nd; z++)
						if (done[z][0] == r)
							t = done[z][1];
					if (!t) {
						struct vreg v = *cg_v(g, r);
						t = cg_vreg(g, v.cls, v.size);
						cg_v(g, t)->no_spill = true;
						cg_v(g, t)->allowed = v.allowed;
						reload(g, b, x, remat[r - VREG0], t, &v);
						x++;
						done[nd][0] = r;
						done[nd++][1] = t;
					}
					m = &g->blocks[b].insts[x];
					struct mop *o = &m->o[us[q].op];
					if (us[q].which == 0)
						o->reg = t;
					else
						o->index = t;
				}
			}
			/* defs: stored just after (Phi definitions: after all the Phis) */
			u32 nops = g->blocks[b].insts[x].nops;
			for (u32 k = 0; k < nops; k++) {
				m = &g->blocks[b].insts[x]; /* (inserting may move the instructions) */
				if (!op_is_def(&m->o[k]) || m->o[k].reg - VREG0 >= nv || !fresh[m->o[k].reg - VREG0])
					continue;
				u32 reg = m->o[k].reg;
				if (remat[reg - VREG0])
					continue; /* (no store: recomputed where used) */
				struct vreg v = *cg_v(g, reg);
				bool phi = m->op == MOP_PHI;
				u32 at = phi ? nphi : x + 1;
				struct minst *c = cg_insert(g, b, at, MOP_COPY, 2);
				c->o[0] = (struct mop) { .kind = MO_MEM, .slot = v.slot, .size = v.size > 8 ? 16 : 8 };
				c->o[1] = mreg(reg, v.size, OF_USE);
				if (at <= x)
					x++;
				if (phi)
					skip_to++;
				else
					stores_after++;
			}
			/* the stores just added use the spilled value: they are not uses to reload */
			x += stores_after;
			stores_after = 0;
		}
	}
	/* The spilled values now live only from their definition to its store. */
	/* the rematerialized definitions are not needed any more */
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		u32 k = 0;
		for (u32 x = 0; x < mb->ninsts; x++) {
			const struct minst *m = &mb->insts[x];
			if (m->nops && op_is_def(&m->o[0]) && m->o[0].reg - VREG0 < nv && remat[m->o[0].reg - VREG0])
				continue;
			mb->insts[k++] = *m;
		}
		mb->ninsts = k;
	}
	for (u32 i = 0; i < nv; i++)
		if (g->vregs[i].spilled)
			g->vregs[i].no_spill = true;
	free(fresh);
	free(remat);
}

/* Mark the last uses (OF_KILL, OF_KILLX) and unused defs (OF_DEAD), with a backward walk. */
static void mark_kills(struct cg *g)
{
	u32 w = words(g);
	u64 *live = xmalloc(w * sizeof(u64));
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		memcpy(live, mb->live_out, w * sizeof(u64));
		for (u32 x = mb->ninsts; x-- > 0;) {
			struct minst *m = &mb->insts[x];
			for (u32 k = 0; k < m->nops; k++)
				m->o[k].flags &= (u8)~(OF_KILL | OF_DEAD | OF_KILLX);
			for (u32 k = 0; k < m->nops; k++) {
				struct mop *o = &m->o[k];
				if (!op_is_def(o))
					continue;
				if (!bit(live, o->reg - VREG0))
					o->flags |= OF_DEAD;
				clear_bit(live, o->reg - VREG0);
			}
			if (m->op == MOP_PHI)
				continue;
			/* a use is a kill if the register is not live after (the first one met going backwards) */
			struct use us[MAX_USES];
			u32 nu = uses_of(m, us);
			for (u32 q = 0; q < nu; q++) {
				if (bit(live, us[q].reg - VREG0))
					continue;
				m->o[us[q].op].flags |= us[q].which ? OF_KILLX : OF_KILL;
				set_bit(live, us[q].reg - VREG0);
			}
		}
	}
	free(live);
}

/* The register for `v` among `free` (prefer the hint, then caller-saved ones). */
static u32 choose(struct cg *g, struct vreg *v, u64 free)
{
	u64 ok = v->allowed & ~v->forbidden & free;
	if (!ok)
		return 0;
	if (v->hint && (ok >> v->hint & 1))
		return v->hint;
	if (v->affinity) {
		u32 r = cg_v(g, v->affinity)->preg;
		if (r && (ok >> r & 1))
			return r;
	}
	u64 cheap = ok & g->t->caller_saved;
	return lowest_bit(cheap ? cheap : ok);
}

/*
 * Hints from where values go (assign gives hints from where they come
 * from): a value copied into a fixed register (arguments, results) is
 * hinted to it; a Phi input prefers the Phi's register (known when the
 * input is defined after the Phi: loops).
 */
static void forward_hints(struct cg *g)
{
	for (u32 i = 0; i < g->nvregs; i++) {
		g->vregs[i].hint = 0; /* (an earlier round's are stale) */
		g->vregs[i].affinity = 0;
	}
	for (u32 b = 0; b < g->nblocks; b++) {
		const struct mblock *mb = &g->blocks[b];
		for (u32 x = 0; x < mb->ninsts; x++) {
			const struct minst *m = &mb->insts[x];
			if (m->op == MOP_PHI) {
				for (u32 j = 1; j < m->nops; j++)
					if (m->o[j].kind == MO_REG && is_vreg(m->o[j].reg) && m->o[j].reg != m->o[0].reg)
						cg_v(g, m->o[j].reg)->affinity = m->o[0].reg;
				continue;
			}
			if (m->op != MOP_COPY && m->op != MOP_PCOPY)
				continue;
			for (u32 k = 0; k + 1 < m->nops; k += 2) {
				const struct mop *d = &m->o[k], *src = &m->o[k + 1];
				if (d->kind != MO_REG || !is_vreg(d->reg) || src->kind != MO_REG || !is_vreg(src->reg))
					continue;
				const struct vreg *dv = cg_v(g, d->reg);
				struct vreg *sv = cg_v(g, src->reg);
				if (popcount64(dv->allowed) == 1 && !sv->hint)
					sv->hint = lowest_bit(dv->allowed);
				else if (!sv->affinity)
					sv->affinity = d->reg; /* (an ordinary copy: the same register if it is free) */
			}
		}
	}
}

/* Assign registers walking the blocks in dominance order. False: a value had to be spilled (start over). */
static bool assign(struct cg *g, u8 *spill)
{
	u32 w = words(g);
	bool ok = true;
	for (u32 i = 0; i < g->nvregs; i++)
		g->vregs[i].preg = 0;
	/*
	 * A failure spills a value and goes on with the next block (whose
	 * state starts from what is live into it): one victim per block and
	 * round, so a big function needs few rounds.
	 */
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		u64 occ = 0;
		u32 owner[64]; /* the value in each register of occ (VREG0-relative) */
		for (u32 i = 0; i < w; i++)
			for (u64 y = mb->live_in[i]; y; y &= y - 1) {
				struct vreg *v = &g->vregs[i * 64 + lowest_bit(y)];
				if (v->preg) {
					occ |= 1ull << v->preg;
					owner[v->preg] = i * 64 + lowest_bit(y);
				}
			}
		bool failed = false;
		for (u32 x = 0; x < mb->ninsts && !failed; x++) {
			struct minst *m = &mb->insts[x];
			if (m->op == MOP_PHI) {
				struct vreg *v = cg_v(g, m->o[0].reg);
				/* hint: an input already assigned */
				for (u32 j = 1; j < m->nops && !v->hint; j++)
					if (m->o[j].kind == MO_REG && is_vreg(m->o[j].reg) && cg_v(g, m->o[j].reg)->preg)
						v->hint = cg_v(g, m->o[j].reg)->preg;
				u32 r = choose(g, v, ~occ);
				if (!r) {
					spill[m->o[0].reg - VREG0] = 1;
					failed = true;
					break;
				}
				v->preg = r;
				occ |= 1ull << r;
				owner[r] = m->o[0].reg - VREG0;
				if (m->o[0].flags & OF_DEAD)
					occ &= ~(1ull << r);
				continue;
			}
			/* hints for copies: the source's register */
			if (m->op == MOP_COPY && op_is_def(&m->o[0]) && m->o[1].kind == MO_REG && m->o[1].reg) {
				u32 sr = is_vreg(m->o[1].reg) ? cg_v(g, m->o[1].reg)->preg : m->o[1].reg;
				if (sr && !cg_v(g, m->o[0].reg)->hint)
					cg_v(g, m->o[0].reg)->hint = sr;
			}
			if (m->op == MOP_PCOPY) {
				for (u32 k = 0; k + 1 < m->nops; k += 2) {
					if (!op_is_def(&m->o[k]) || m->o[k + 1].kind != MO_REG || !is_vreg(m->o[k + 1].reg))
						continue;
					struct vreg *d = cg_v(g, m->o[k].reg);
					if (!d->hint)
						d->hint = cg_v(g, m->o[k + 1].reg)->preg;
				}
			}
			/* registers of the inputs (early defs avoid them), and the last uses free theirs */
			u64 inputs = 0;
			struct use us[MAX_USES];
			u32 nu = uses_of(m, us);
			for (u32 q = 0; q < nu; q++)
				inputs |= 1ull << cg_v(g, us[q].reg)->preg;
			for (u32 q = 0; q < nu; q++) {
				const struct mop *o = &m->o[us[q].op];
				if (o->flags & (us[q].which ? OF_KILLX : OF_KILL))
					occ &= ~(1ull << cg_v(g, us[q].reg)->preg);
			}
			for (u32 k = 0; k < m->nops; k++) {
				struct mop *o = &m->o[k];
				if (!op_is_def(o))
					continue;
				struct vreg *v = cg_v(g, o->reg);
				u32 reg;
				if ((m->flags & MF_TIED) && k == 0 && m->o[1].kind == MO_REG) {
					reg = is_vreg(m->o[1].reg) ? cg_v(g, m->o[1].reg)->preg : m->o[1].reg;
					if (occ >> reg & 1) {
						spill[o->reg - VREG0] = 1;
						failed = true;
						break;
					}
				} else {
					reg = choose(g, v, ~occ & ~((o->flags & OF_EARLY) ? inputs : 0));
					if (!reg) {
						/* spill something in the way: the value itself if it may be, else the cheapest holder of a register it could take */
						u32 victim = o->reg - VREG0;
						if (v->no_spill) {
							u64 could = v->allowed & ~v->forbidden & occ & ~((o->flags & OF_EARLY) ? inputs : 0);
							if (!could)
								could = v->allowed & occ;
							float best = 0;
							for (u64 y = could; y; y &= y - 1) {
								u32 h = owner[lowest_bit(y)];
								const struct vreg *hv = &g->vregs[h];
								if (!hv->no_spill && !hv->spilled && (victim == o->reg - VREG0 || hv->cost < best)) {
									victim = h;
									best = hv->cost;
								}
							}
							if (victim == o->reg - VREG0) {
								for (u32 i = 0; i < w; i++)
									for (u64 y = mb->live_in[i]; y; y &= y - 1)
										if (!g->vregs[i * 64 + lowest_bit(y)].no_spill)
											victim = i * 64 + lowest_bit(y);
							}
						}
						spill[victim] = 1;
						failed = true;
						break;
					}
				}
				v->preg = reg;
				occ |= 1ull << reg;
				owner[reg] = o->reg - VREG0;
			}
			if (failed)
				break;
			for (u32 k = 0; k < m->nops; k++) {
				struct mop *o = &m->o[k];
				if (op_is_def(o) && (o->flags & OF_DEAD))
					occ &= ~(1ull << cg_v(g, o->reg)->preg);
			}
		}
		ok &= !failed;
	}
	if (!ok)
		return false;
	for (u32 i = 0; i < g->nvregs; i++) {
		u32 r = g->vregs[i].preg;
		if (r && !(g->t->caller_saved >> r & 1))
			g->used_callee_saved |= 1ull << r;
	}
	return true;
}

/* Split the edges from a block with several successors to a block with Phis (room for their moves). */
static void split_critical_edges(struct cg *g)
{
	u32 n = g->nblocks;
	for (u32 b = 0; b < n; b++) {
		if (g->blocks[b].nsuccs < 2)
			continue;
		for (u32 k = 0; k < g->blocks[b].nsuccs; k++) {
			u32 s = g->blocks[b].succs[k];
			if (!g->blocks[s].ninsts || g->blocks[s].insts[0].op != MOP_PHI)
				continue;
			u32 nb = cg_block(g);
			struct mblock *mb = &g->blocks[nb];
			mb->loop_depth = g->blocks[s].loop_depth < g->blocks[b].loop_depth ? g->blocks[s].loop_depth
											      : g->blocks[b].loop_depth;
			mb->idom = b;
			mb->preds = alloc(g, sizeof(*mb->preds));
			mb->preds[0] = b;
			mb->npreds = 1;
			cg_edge(g, nb, s);
			g->blocks[b].succs[k] = nb;
			for (u32 j = 0; j < g->blocks[s].npreds; j++)
				if (g->blocks[s].preds[j] == b) {
					g->blocks[s].preds[j] = nb;
					break;
				}
			/* the branches of b now target the new block (all of them: jump table entries share targets) */
			struct mblock *bb = &g->blocks[b];
			for (u32 x = 0; x < bb->ninsts; x++)
				for (u32 q = 0; q < bb->insts[x].nops; q++)
					if (bb->insts[x].o[q].kind == MO_BLOCK && bb->insts[x].o[q].imm == (i64)s)
						bb->insts[x].o[q].imm = nb;
			g->t->jump(g, nb, s);
		}
	}
}

/* ---------------------------------------------------------------- */
/* Out of SSA                                                       */
/* ---------------------------------------------------------------- */

static struct mop location(struct cg *g, struct mop o)
{
	if (o.kind == MO_REG && is_vreg(o.reg))
		o.reg = cg_v(g, o.reg)->preg;
	if (o.kind == MO_MEM || o.kind == MO_ADDR) {
		if (is_vreg(o.reg))
			o.reg = cg_v(g, o.reg)->preg;
		if (is_vreg(o.index))
			o.index = cg_v(g, o.index)->preg;
	}
	o.flags &= (u8)~(OF_KILL | OF_DEAD | OF_KILLX);
	return o;
}

struct move {
	struct mop dst, src;
	u8 cls;
};

static bool reads(const struct mop *o, u32 r)
{
	return (o->kind == MO_REG && o->reg == r) || ((o->kind == MO_MEM || o->kind == MO_ADDR) && (o->reg == r || o->index == r));
}

/* Sequentialize parallel moves (registers only as destinations) into `out`. */
static void parallel_moves(struct cg *g, struct move *mv, u32 n, struct minst **out, u32 *nout, u32 *capout)
{
	for (u32 i = 0; i < n;) {
		if (mv[i].dst.kind == MO_REG && reads(&mv[i].src, mv[i].dst.reg) && mv[i].src.kind == MO_REG) {
			mv[i] = mv[--n]; /* a move to itself */
			continue;
		}
		i++;
	}
	while (n) {
		bool progress = false;
		for (u32 i = 0; i < n; i++) {
			bool blocked = false;
			for (u32 j = 0; j < n && !blocked; j++)
				if (j != i && mv[i].dst.kind == MO_REG && reads(&mv[j].src, mv[i].dst.reg))
					blocked = true;
			if (blocked)
				continue;
			GROW(*out, *nout, *capout, 16);
			g->t->move(g, &(*out)[(*nout)++], mv[i].dst, mv[i].src, mv[i].cls);
			mv[i] = mv[--n];
			progress = true;
			break;
		}
		if (progress)
			continue;
		/* a cycle: swap two registers, then the moves that read the destination read the source */
		struct move *m = &mv[0];
		u32 d = m->dst.reg, s = m->src.reg;
		GROW(*out, *nout, *capout, 16);
		struct minst *x = &(*out)[(*nout)++];
		memset(x, 0, sizeof(*x));
		g->t->swap(g, x, d, s, m->cls);
		mv[0] = mv[--n];
		for (u32 j = 0; j < n; j++) {
			if (mv[j].src.kind == MO_REG && mv[j].src.reg == d)
				mv[j].src.reg = s;
			else if (mv[j].src.kind == MO_REG && mv[j].src.reg == s)
				mv[j].src.reg = d;
		}
	}
}

/* --stats: what a move produced by the allocator is. */
static void count_moves(struct cg *g, const struct minst *seq, u32 n)
{
	for (u32 i = 0; i < n; i++) {
		const struct mop *d = &seq[i].o[0], *src = seq[i].nops > 1 ? &seq[i].o[1] : NULL;
		if (d->kind == MO_MEM && d->slot && src && src->kind == MO_REG)
			g->stats.spill_stores++;
		else if (d->kind == MO_REG && src && src->kind == MO_MEM && src->slot && !src->sym && !src->reg)
			g->stats.reloads++;
		else
			g->stats.moves++;
	}
}

/* Replace virtual registers by their registers; Phis, copies and parallel copies by moves. */
static void lower_moves(struct cg *g)
{
	/* Phis: parallel moves at the end of each predecessor. */
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		u32 nphi = 0;
		while (nphi < mb->ninsts && mb->insts[nphi].op == MOP_PHI)
			nphi++;
		if (!nphi)
			continue;
		for (u32 j = 0; j < mb->npreds; j++) {
			struct move *mv = xmalloc(nphi * sizeof(*mv));
			u32 n = 0;
			for (u32 x = 0; x < nphi; x++) {
				struct minst *m = &mb->insts[x];
				if (m->o[0].flags & OF_DEAD)
					continue; /* (never read: its register may already be another Phi's) */
				struct vreg *v = cg_v(g, m->o[0].reg);
				mv[n++] = (struct move) { location(g, m->o[0]), location(g, m->o[1 + j]), v->cls };
				mv[n - 1].dst.size = mv[n - 1].src.size = v->size;
			}
			struct minst *seq = NULL;
			u32 nseq = 0, capseq = 0;
			parallel_moves(g, mv, n, &seq, &nseq, &capseq);
			count_moves(g, seq, nseq);
			u32 pred = mb->preds[j];
			u32 at = block_end(&g->blocks[pred]);
			for (u32 q = 0; q < nseq; q++) {
				struct minst *dst = cg_insert(g, pred, at + q, 0, 0);
				*dst = seq[q];
			}
			free(seq);
			free(mv);
			mb = &g->blocks[b];
		}
		memmove(mb->insts, mb->insts + nphi, (mb->ninsts - nphi) * sizeof(*mb->insts));
		mb->ninsts -= nphi;
	}
	/* Everything else. */
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		struct minst *out = NULL;
		u32 nout = 0, capout = 0;
		for (u32 x = 0; x < mb->ninsts; x++) {
			struct minst *m = &mb->insts[x];
			if (m->op == MOP_COPY || m->op == MOP_PCOPY) {
				u32 n = m->nops / 2;
				struct move *mv = xmalloc((n ? n : 1) * sizeof(*mv));
				for (u32 k = 0; k < n; k++) {
					struct mop d = m->o[2 * k], s = m->o[2 * k + 1];
					u8 cls = d.kind == MO_REG && is_vreg(d.reg) ? cg_v(g, d.reg)->cls
						 : s.kind == MO_REG && is_vreg(s.reg) ? cg_v(g, s.reg)->cls : RC_INT;
					mv[k] = (struct move) { location(g, d), location(g, s), cls };
				}
				u32 first = nout;
				if (m->op == MOP_COPY && mv[0].dst.kind != MO_REG) {
					/* a spill store */
					GROW(out, nout, capout, 16);
					g->t->move(g, &out[nout++], mv[0].dst, mv[0].src, mv[0].cls);
				} else {
					parallel_moves(g, mv, n, &out, &nout, &capout);
				}
				count_moves(g, out + first, nout - first);
				free(mv);
				continue;
			}
			for (u32 k = 0; k < m->nops; k++)
				m->o[k] = location(g, m->o[k]);
			GROW(out, nout, capout, 16);
			out[nout++] = *m;
		}
		free(mb->insts);
		mb->insts = out;
		mb->ninsts = nout;
		mb->capinsts = capout;
		g->stats.insts += nout;
	}
	g->stats.functions++;
}

/* ---------------------------------------------------------------- */
/* Splitting around calls                                           */
/* ---------------------------------------------------------------- */

/*
 * A value of a class without callee-saved registers (floats) that is
 * live across a call would have to be in memory for all its life: it is
 * split there instead. Stored before the call, reloaded after it into a
 * new register; the uses then read whichever definition reaches them,
 * with Phis where both do (SSA repair, Braun et al. 2013, on the fly;
 * trivial Phis removed). Only the paths through calls pay for memory.
 */
struct rphi {
	u32 block, reg;
	u32 *in;          /* per predecessor */
	bool dead;
};

struct repair {
	struct cg *g;
	u32 var;
	u32 *last;        /* per block: the last definition of the variable in it (0: none) */
	u32 *entry;       /* per block: its value at the entry (0: not known yet) */
	struct rphi *phis;
	u32 nphis, capphis;
	u32 *alias;       /* per vreg: what a removed Phi stands for (0: itself) */
	u32 capalias;
	u32 *entered;     /* blocks whose entry was set (to reset them) */
	u32 nentered, capentered;
};

static u32 repair_find(struct repair *r, u32 v)
{
	while (r->alias && v >= VREG0 && v - VREG0 < r->capalias && r->alias[v - VREG0])
		v = r->alias[v - VREG0];
	return v;
}

static u32 repair_entry(struct repair *r, u32 b);

static u32 repair_end(struct repair *r, u32 b)
{
	return r->last[b] ? r->last[b] : repair_entry(r, b);
}

static u32 repair_entry(struct repair *r, u32 b)
{
	struct cg *g = r->g;
	if (r->entry[b])
		return repair_find(r, r->entry[b]);
	const struct mblock *mb = &g->blocks[b];
	if (mb->npreds != 1 || mb->preds[0] == b) {
		if (mb->npreds == 0)
			return r->var; /* (not reached: the definition dominates its uses) */
		/* a Phi, known before its inputs (loops come back to it) */
		struct vreg vv = *cg_v(g, r->var);
		u32 phi = cg_vreg(g, vv.cls, vv.size);
		r->entry[b] = phi;
		u32 np = g->blocks[b].npreds;
		u32 *in = xmalloc(np * sizeof(u32));
		u32 k = r->nphis;
		GROW(r->phis, r->nphis, r->capphis, 16);
		r->phis[r->nphis++] = (struct rphi) { b, phi, in, false };
		for (u32 i = 0; i < np; i++)
			r->phis[k].in[i] = repair_end(r, g->blocks[b].preds[i]);
		return phi;
	}
	u32 v = repair_end(r, mb->preds[0]);
	r->entry[b] = v;
	if (r->nentered == r->capentered) {
		r->capentered = r->capentered ? r->capentered * 2 : 64;
		r->entered = xrealloc(r->entered, r->capentered * sizeof(u32));
	}
	r->entered[r->nentered++] = b;
	return v;
}

static void split_calls(struct cg *g)
{
	/* (nothing to do without a call and a value of a class calls destroy entirely) */
	bool any_call = false, any_value = false;
	for (u32 b = 0; b < g->nblocks && !any_call; b++)
		for (u32 x = 0; x < g->blocks[b].ninsts && !any_call; x++)
			any_call = g->blocks[b].insts[x].clobbers && g->blocks[b].insts[x].op != MOP_PHI;
	for (u32 i = 0; i < g->nvregs && any_call && !any_value; i++)
		any_value = !(g->allocatable[g->vregs[i].cls] & ~g->t->caller_saved);
	if (!any_call || !any_value)
		return;
	liveness(g);
	u32 w = words(g), nb = g->nblocks;
	/* the calls, and the floats live across each (backwards within blocks) */
	struct cross { u32 b, x, v; } *cross = NULL;
	u32 ncross = 0, capcross = 0;
	u64 *live = xmalloc(w * sizeof(u64));
	for (u32 b = 0; b < nb; b++) {
		struct mblock *mb = &g->blocks[b];
		memcpy(live, mb->live_out, w * sizeof(u64));
		for (u32 x = mb->ninsts; x-- > 0;) {
			struct minst *m = &mb->insts[x];
			for (u32 k = 0; k < m->nops; k++)
				if (op_is_def(&m->o[k]))
					clear_bit(live, m->o[k].reg - VREG0);
			if (m->clobbers && m->op != MOP_PHI) {
				for (u32 i = 0; i < w; i++)
					for (u64 y = live[i]; y; y &= y - 1) {
						u32 r = i * 64 + lowest_bit(y);
						const struct vreg *v = &g->vregs[r];
						/* only a class whose registers the call all destroys */
						if (v->no_spill || popcount64(v->allowed) == 1 || (g->allocatable[v->cls] & ~m->clobbers))
							continue;
						GROW(cross, ncross, capcross, 16);
						cross[ncross++] = (struct cross) { b, x, VREG0 + r };
					}
			}
			struct use us[MAX_USES];
			for (u32 q = uses_of(m, us); q-- > 0;)
				set_bit(live, us[q].reg - VREG0);
		}
	}
	free(live);
	if (!ncross) {
		free(cross);
		return;
	}

	/* 1. stores before and reloads after each call (crossings are backwards in each block: indices hold) */
	u32 nv0 = g->nvregs;
	u32 *slot_of = xcalloc(nv0, sizeof(u32));
	struct reload { u32 var, reg; } *rl = xmalloc(ncross * sizeof(*rl));
	u32 nrl = 0;
	for (u32 i = 0; i < ncross; i++) {
		const struct cross *c = &cross[i];
		u32 var = c->v;
		struct vreg vv = *cg_v(g, var);
		u8 size = vv.size > 8 ? 16 : 8;
		if (!slot_of[var - VREG0])
			slot_of[var - VREG0] = cg_slot(g, size, size) + 1;
		u32 slot = slot_of[var - VREG0];
		u32 t = cg_vreg(g, vv.cls, vv.size);
		rl[nrl++] = (struct reload) { var, t };
		struct minst *ld = cg_insert(g, c->b, c->x + 1, MOP_COPY, 2);
		ld->o[0] = mreg(t, vv.size, OF_DEF);
		ld->o[1] = (struct mop) { .kind = MO_MEM, .slot = slot, .size = size };
		struct minst *st = cg_insert(g, c->b, c->x, MOP_COPY, 2);
		st->o[0] = (struct mop) { .kind = MO_MEM, .slot = slot, .size = size };
		st->o[1] = mreg(var, vv.size, OF_USE);
		/* (the other crossings of this call are later in the list: their call moved one place) */
		for (u32 q = i + 1; q < ncross && cross[q].b == c->b && cross[q].x == c->x; q++)
			cross[q].x++;
	}
	/* the variable each reload belongs to */
	u32 nfam = g->nvregs; /* (Phis made later are beyond: no family) */
	u32 *family = xcalloc(nfam, sizeof(u32));
	for (u32 i = 0; i < nrl; i++)
		family[rl[i].reg - VREG0] = rl[i].var;

	/*
	 * 2. Where the variables are: one scan records, per variable, its
	 * definitions (the original, the reloads) and its uses (operand
	 * places, Phi inputs), in block and instruction order. Nothing moves
	 * until the Phis are inserted at the very end.
	 */
	struct place { u32 var, b, x, k; u8 def, phi; };
	struct place *pl = NULL;
	u32 npl = 0, cappl = 0;
	u32 *head = xmalloc(nfam * sizeof(u32)), *next_pl = NULL; /* per variable: a list of places */
	memset(head, 0xff, nfam * sizeof(u32));
	for (u32 b = 0; b < nb; b++)
		for (u32 x = 0; x < g->blocks[b].ninsts; x++) {
			const struct minst *m = &g->blocks[b].insts[x];
			/* (uses first: an instruction's uses read what was before it) */
			for (u32 pass = 0; pass < 2; pass++)
			for (u32 k = 0; k < m->nops; k++) {
				const struct mop *o = &m->o[k];
				if (o->kind != MO_REG || !is_vreg(o->reg) || o->reg - VREG0 >= nfam || op_is_def(o) != (pass == 1))
					continue;
				u32 v = o->reg;
				u32 var = family[v - VREG0] ? family[v - VREG0] : (v - VREG0 < nv0 && slot_of[v - VREG0] ? v : 0);
				if (!var)
					continue;
				bool def = op_is_def(o);
				bool is_store = m->op == MOP_COPY && m->o[0].kind == MO_MEM && m->o[0].slot == slot_of[var - VREG0];
				if (!def && family[v - VREG0])
					continue; /* (a reload's uses are already right) */
				(void)is_store; /* (the stores read var: they get the reaching definition too) */
				GROW(pl, npl, cappl, 64);
				pl[npl] = (struct place) { var, b, x, k, def, m->op == MOP_PHI && k > 0 };
				npl++;
			}
		}
	next_pl = xmalloc((npl + 1) * sizeof(u32));
	for (u32 i = npl; i-- > 0;) {
		next_pl[i] = head[pl[i].var - VREG0];
		head[pl[i].var - VREG0] = i;
	}

	/* 3. per variable: every use reads the definition that reaches it */
	struct repair r = { .g = g };
	r.last = xcalloc(nb, sizeof(u32));
	r.entry = xcalloc(nb, sizeof(u32));
	u32 *touched = xmalloc((nb + 1) * sizeof(u32)), ntouched = 0;
	struct rphi *allphis = NULL;
	u32 nallphis = 0, capallphis = 0;
	u32 *alias = xcalloc(1, sizeof(u32));
	u32 capalias = 1;
	u8 *done = xcalloc(nv0, 1);
	for (u32 i = 0; i < nrl; i++) {
		u32 var = rl[i].var;
		if (done[var - VREG0])
			continue;
		done[var - VREG0] = 1;
		r.var = var;
		r.nphis = 0;
		ntouched = 0;
		/* the last definition of each block */
		for (u32 q = head[var - VREG0]; q != UINT32_MAX; q = next_pl[q])
			if (pl[q].def) {
				if (!r.last[pl[q].b] && !r.entry[pl[q].b])
					touched[ntouched++] = pl[q].b;
				r.last[pl[q].b] = g->blocks[pl[q].b].insts[pl[q].x].o[pl[q].k].reg;
			}
		/* the uses, in order (the definition so far in the block, else what enters it) */
		u32 cur_b = UINT32_MAX, cur = 0;
		for (u32 q = head[var - VREG0]; q != UINT32_MAX; q = next_pl[q]) {
			const struct place *p = &pl[q];
			if (p->b != cur_b) {
				cur_b = p->b;
				cur = 0;
			}
			struct mop *o = &g->blocks[p->b].insts[p->x].o[p->k];
			if (p->def) {
				cur = o->reg;
				continue;
			}
			u32 v;
			if (p->phi) {
				u32 before = r.nphis;
				v = repair_end(&r, g->blocks[p->b].preds[p->k - 1]);
				(void)before;
			} else {
				if (!cur) {
					cur = repair_entry(&r, p->b);
				}
				v = cur;
			}
			o->reg = v;
		}
		/* trivial Phis go */
		if (g->nvregs > capalias) {
			alias = xrealloc(alias, g->nvregs * sizeof(u32));
			memset(alias + capalias, 0, (g->nvregs - capalias) * sizeof(u32));
			capalias = g->nvregs;
		}
		r.alias = alias;
		r.capalias = capalias;
		for (bool changed = true; changed;) {
			changed = false;
			for (u32 k = 0; k < r.nphis; k++) {
				struct rphi *ph = &r.phis[k];
				if (ph->dead)
					continue;
				u32 same = 0;
				bool trivial = true;
				for (u32 j = 0; j < g->blocks[ph->block].npreds; j++) {
					u32 in = repair_find(&r, ph->in[j]);
					if (in == ph->reg || in == same)
						continue;
					if (same) {
						trivial = false;
						break;
					}
					same = in;
				}
				if (trivial && same) {
					alias[ph->reg - VREG0] = same;
					ph->dead = true;
					changed = true;
				}
			}
		}
		/* the uses of this variable that read a removed Phi read what it stood for */
		for (u32 q = head[var - VREG0]; q != UINT32_MAX; q = next_pl[q]) {
			if (pl[q].def)
				continue;
			struct mop *o = &g->blocks[pl[q].b].insts[pl[q].x].o[pl[q].k];
			o->reg = repair_find(&r, o->reg);
		}
		/* the live Phis, inserted at the end */
		for (u32 k = 0; k < r.nphis; k++) {
			struct rphi *ph = &r.phis[k];
			if (ph->dead) {
				free(ph->in);
				continue;
			}
			for (u32 j = 0; j < g->blocks[ph->block].npreds; j++)
				ph->in[j] = repair_find(&r, ph->in[j]);
			GROW(allphis, nallphis, capallphis, 16);
			allphis[nallphis] = *ph;
			allphis[nallphis].dead = false;
			allphis[nallphis].reg = ph->reg | 0; /* (its variable's size below) */
			nallphis++;
			(void)var;
		}
		/* (a sparse reset: only the blocks this variable touched) */
		for (u32 t = 0; t < ntouched; t++) {
			r.last[touched[t]] = 0;
			r.entry[touched[t]] = 0;
		}
		for (u32 k = 0; k < r.nphis; k++)
			r.entry[r.phis[k].block] = 0;
		for (u32 t = 0; t < r.nentered; t++)
			r.entry[r.entered[t]] = 0;
		r.nentered = 0;
		for (u32 q = head[var - VREG0]; q != UINT32_MAX; q = next_pl[q]) {
			r.last[pl[q].b] = 0;
			r.entry[pl[q].b] = 0;
		}
		r.alias = NULL;
		r.capalias = 0;
	}
	/* the Phis made by the repairs (their inputs may name Phis removed later: resolved) */
	r.alias = alias;
	r.capalias = capalias;
	for (u32 k = 0; k < nallphis; k++) {
		struct rphi *ph = &allphis[k];
		u32 np = g->blocks[ph->block].npreds;
		u8 size = cg_v(g, ph->reg)->size;
		struct minst *m = cg_insert(g, ph->block, 0, MOP_PHI, (u16)(np + 1));
		m->o[0] = mreg(ph->reg, size, OF_DEF);
		for (u32 j = 0; j < np; j++)
			m->o[1 + j] = mreg(repair_find(&r, ph->in[j]), size, OF_USE);
		free(ph->in);
	}
	free(allphis);
	free(alias);
	free(touched);
	free(r.entered);
	free(pl);
	free(head);
	free(next_pl);
	/* 4. a store of a value just reloaded from the same slot is not needed */
	for (u32 b = 0; b < nb; b++) {
		struct mblock *mb = &g->blocks[b];
		u32 k = 0;
		for (u32 x = 0; x < mb->ninsts; x++) {
			const struct minst *m = &mb->insts[x];
			if (m->op == MOP_COPY && m->o[0].kind == MO_MEM && m->o[0].slot && m->o[1].kind == MO_REG
					&& m->o[1].reg - VREG0 < nfam && m->o[1].reg >= VREG0 + nv0
					&& family[m->o[1].reg - VREG0] && slot_of[family[m->o[1].reg - VREG0] - VREG0] == m->o[0].slot)
				continue;
			mb->insts[k++] = *m;
		}
		mb->ninsts = k;
	}
	free(done);
	free(r.last);
	free(r.entry);
	free(r.phis);
	free(family);
	free(slot_of);
	free(rl);
	free(cross);
}

/*
 * Reloads of values still in a register: within a block, after a spill
 * store [S] <- R (or a reload R <- [S]), R holds S's value until R is
 * written (an operand that may be written, a call's clobbers); a reload
 * of S then becomes a register move (or nothing). Only spill slots: no
 * pointer reaches them (locals in frame slots may be written through
 * one).
 */
static bool spill_slot_mem(const struct mop *o, const u8 *is_spill)
{
	return o->kind == MO_MEM && o->slot && !o->reg && !o->index && !o->sym && !o->imm && is_spill[o->slot - 1];
}

static void forward_reloads(struct cg *g)
{
	u32 nslots = g->nslots;
	if (!nslots)
		return;
	u8 *is_spill = xcalloc(nslots + 1, 1);
	bool any = false;
	for (u32 i = 0; i < g->nvregs; i++)
		if (g->vregs[i].slot && g->vregs[i].slot - 1 < nslots) {
			is_spill[g->vregs[i].slot - 1] = 1;
			any = true;
		}
	if (!any) {
		free(is_spill);
		return;
	}
	u32 *holder = xcalloc(nslots + 1, sizeof(u32)); /* slot -> physical register + 1 */
	u32 *touched = xmalloc((nslots + 1) * sizeof(u32)), ntouched = 0;
	u8 *listed = xcalloc(nslots + 1, 1); /* (in touched: each slot once per block) */
	u64 floats = g->t->allocatable[RC_FLOAT];
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		for (u32 i = 0; i < ntouched; i++) {
			holder[touched[i]] = 0;
			listed[touched[i]] = 0;
		}
		ntouched = 0;
		u8 *gone = xcalloc(mb->ninsts + 1, 1);
		for (u32 x = 0; x < mb->ninsts; x++) {
			struct minst *m = &mb->insts[x];
			if (m->nops == 2 && m->op != MOP_PHI && m->o[1].kind == MO_REG && spill_slot_mem(&m->o[0], is_spill)
					&& m->o[1].reg) {
				/* a spill store: S now in that register */
				u32 sl = m->o[0].slot - 1;
				if (!listed[sl]) {
					listed[sl] = 1;
					touched[ntouched++] = sl;
				}
				holder[sl] = m->o[1].reg + 1;
				continue;
			}
			if (m->nops == 2 && m->op != MOP_PHI && m->o[0].kind == MO_REG && m->o[0].reg && spill_slot_mem(&m->o[1], is_spill)) {
				u32 sl = m->o[1].slot - 1, d = m->o[0].reg;
				u32 h = holder[sl];
				if (h && h - 1 != d) {
					/* the value is in register h - 1: move it (the reload becomes a register copy) */
					u32 r = h - 1;
					u8 cls = r < 64 && (floats >> r & 1) ? RC_FLOAT : RC_INT;
					struct mop dst = m->o[0], src = m->o[0];
					src.reg = r;
					src.flags = OF_USE;
					g->t->move(g, m, dst, src, cls);
				} else if (h && h - 1 == d) {
					gone[x] = 1; /* already there */
				}
				/* the destination is written: what it held before is not held any more */
				for (u32 i = 0; i < ntouched; i++)
					if (holder[touched[i]] == d + 1 && touched[i] != sl)
						holder[touched[i]] = 0;
				if (!listed[sl]) {
					listed[sl] = 1;
					touched[ntouched++] = sl;
				}
				if (!h)
					holder[sl] = d + 1;
				continue;
			}
			/* anything else: what it may write is no longer known to hold a slot */
			u64 written = m->clobbers;
			for (u32 k = 0; k < m->nops; k++) {
				const struct mop *o = &m->o[k];
				if (o->kind == MO_REG && o->reg && o->reg < 64 && ((o->flags & OF_DEF) || !(o->flags & OF_USE)))
					written |= 1ull << o->reg;
			}
			if (written)
				for (u32 i = 0; i < ntouched; i++)
					if (holder[touched[i]] && holder[touched[i]] - 1 < 64 && (written >> (holder[touched[i]] - 1) & 1))
						holder[touched[i]] = 0;
		}
		u32 w = 0;
		for (u32 x = 0; x < mb->ninsts; x++)
			if (!gone[x])
				mb->insts[w++] = mb->insts[x];
		mb->ninsts = w;
		free(gone);
	}
	free(is_spill);
	free(holder);
	free(touched);
	free(listed);
}

static void regalloc(struct cg *g)
{
	split_critical_edges(g);
	split_calls(g);
	u8 *spill = NULL;
	for (u32 round = 0;; round++) {
		g->stats.rounds++;
		liveness(g);
		u32 before = g->nvregs;
		fix_tied(g);
		if (g->nvregs != before)
			liveness(g);
		constraints(g);
		free(spill);
		spill = xcalloc(g->nvregs + 1, 1);
		if (!check_pressure(g, spill)) {
			bool any = false;
			for (u32 i = 0; i < g->nvregs; i++)
				any |= spill[i] && !g->vregs[i].spilled;
			if (!any) {
				fprintf(stderr, "xcc: internal error: too many registers needed at once\n");
				abort();
			}
			insert_spills(g, spill);
			continue;
		}
		mark_kills(g);
		forward_hints(g);
		if (assign(g, spill))
			break;
		insert_spills(g, spill);
		if (round > 1000) {
			fprintf(stderr, "xcc: internal error: register allocation does not converge\n");
			abort();
		}
	}
	free(spill);
	lower_moves(g);
	forward_reloads(g);
}

/* ---------------------------------------------------------------- */
/* Driver                                                           */
/* ---------------------------------------------------------------- */

void cg_init(struct cg *g, const struct target *t, struct obj *obj)
{
	memset(g, 0, sizeof(*g));
	g->t = t;
	g->obj = obj;
	g->arena = arena_init(1 << 16);
}

/* ---------------------------------------------------------------- */
/* Block layout                                                     */
/* ---------------------------------------------------------------- */

/* A block that only jumps (after out of SSA: no moves in it): its target. */
static u32 jump_only(const struct cg *g, u32 b)
{
	const struct mblock *mb = &g->blocks[b];
	if (b == 0 || mb->ninsts != 1 || mb->nsuccs != 1)
		return UINT32_MAX;
	const struct minst *m = &mb->insts[0];
	if (!(m->flags & MF_BRANCH) || m->nops != 1 || m->o[0].kind != MO_BLOCK || (u32)m->o[0].imm == b)
		return UINT32_MAX;
	return (u32)m->o[0].imm;
}

static bool ends_in_conditional(const struct mblock *mb)
{
	return mb->nsuccs == 2;
}

/*
 * The order blocks are emitted in: chains that fall through to a
 * successor in the same loop; a loop whose header is only a test is
 * rotated (the body first, the test after the latch: one taken branch
 * per iteration); blocks that only jump are bypassed (their predecessors
 * branch to the target directly).
 */
/* The block an unconditional jump at the end of b goes to (or UINT32_MAX). */
static u32 ends_in_jump(const struct cg *g, u32 b)
{
	const struct mblock *mb = &g->blocks[b];
	if (!mb->ninsts || mb->nsuccs != 1)
		return UINT32_MAX;
	const struct minst *m = &mb->insts[mb->ninsts - 1];
	if (!(m->flags & MF_BRANCH) || m->nops != 1 || m->o[0].kind != MO_BLOCK)
		return UINT32_MAX;
	return (u32)m->o[0].imm;
}

/*
 * Tail duplication: a predecessor that jumps to a small block gets a copy
 * of it instead (after register allocation anything can be copied): the
 * merge after a switch case, or a loop test copied into the latch, cost
 * no jump there.
 */
static void tail_duplicate(struct cg *g)
{
	enum { SMALL = 4 };
	for (u32 p = 0; p < g->nblocks; p++) {
		u32 b = ends_in_jump(g, p);
		if (b == UINT32_MAX || b == p || g->blocks[b].ninsts > SMALL || !g->blocks[b].ninsts)
			continue;
		const struct mblock *src = &g->blocks[b];
		bool simple = true;
		for (u32 x = 0; x < src->ninsts; x++)
			for (u32 q = 0; q < src->insts[x].nops; q++)
				if (src->insts[x].o[q].kind == MO_BLOCK && (u32)src->insts[x].o[q].imm == b)
					simple = false; /* (a block jumping to itself: leave it) */
		if (!simple || src->nsuccs > 2)
			continue;
		struct mblock *mp = &g->blocks[p];
		mp->ninsts--; /* the jump */
		for (u32 x = 0; x < g->blocks[b].ninsts; x++) {
			const struct minst *m = &g->blocks[b].insts[x];
			struct minst *c = cg_emit(g, p, m->op, m->nops);
			struct mop *o = c->o;
			m = &g->blocks[b].insts[x];
			*c = *m;
			c->o = o;
			memcpy(c->o, m->o, m->nops * sizeof(*o));
		}
		mp = &g->blocks[p];
		mp->nsuccs = 0;
		for (u32 k = 0; k < g->blocks[b].nsuccs; k++)
			cg_edge(g, p, g->blocks[b].succs[k]);
	}
}

static void layout(struct cg *g)
{
	if (g->t->postalloc)
		g->t->postalloc(g);
	tail_duplicate(g);
	u32 n = g->nblocks;
	/* jump threading: follow chains of jump-only blocks */
	u32 *to = xmalloc(n * sizeof(*to));
	for (u32 b = 0; b < n; b++) {
		u32 t = b, steps = 0;
		while (steps++ < n && jump_only(g, t) != UINT32_MAX)
			t = jump_only(g, t);
		to[b] = jump_only(g, t) == UINT32_MAX ? t : b; /* (a cycle of jumps stays) */
	}
	for (u32 b = 0; b < n; b++) {
		struct mblock *mb = &g->blocks[b];
		for (u32 k = 0; k < mb->nsuccs; k++)
			mb->succs[k] = to[mb->succs[k]];
		for (u32 x = 0; x < mb->ninsts; x++)
			for (u32 q = 0; q < mb->insts[x].nops; q++)
				if (mb->insts[x].o[q].kind == MO_BLOCK)
					mb->insts[x].o[q].imm = to[(u32)mb->insts[x].o[q].imm];
	}
	/* what is still reachable */
	u8 *reach = xcalloc(n, 1), *placed = xcalloc(n, 1);
	u32 *stack = xmalloc(n * sizeof(*stack)), sp = 0;
	reach[0] = 1;
	stack[sp++] = 0;
	while (sp) {
		u32 b = stack[--sp];
		for (u32 k = 0; k < g->blocks[b].nsuccs; k++) {
			u32 s = g->blocks[b].succs[k];
			if (!reach[s]) {
				reach[s] = 1;
				stack[sp++] = s;
			}
		}
	}
	/* loop headers (targets of back edges: blocks are in reverse postorder) */
	u8 *header = xcalloc(n, 1);
	for (u32 b = 0; b < n; b++)
		for (u32 k = 0; reach[b] && k < g->blocks[b].nsuccs; k++)
			if (g->blocks[b].succs[k] <= b)
				header[g->blocks[b].succs[k]] = 1;

	g->order = alloc(g, (n + 1) * sizeof(*g->order));
	g->norder = 0;
	u32 b = 0, scan = 0;
	while (b != UINT32_MAX) {
		placed[b] = 1;
		g->order[g->norder++] = b;
		const struct mblock *mb = &g->blocks[b];
		u32 next = UINT32_MAX;
		for (u32 k = 0; k < mb->nsuccs && next == UINT32_MAX; k++) {
			u32 s = mb->succs[k];
			if (placed[s] || !reach[s])
				continue;
			/* prefer staying in the loop: not an exit when another successor is deeper or as deep */
			if (mb->nsuccs == 2) {
				u32 o = mb->succs[1 - k];
				if (!placed[o] && g->blocks[s].loop_depth < g->blocks[o].loop_depth)
					continue;
			}
			next = s;
		}
		if (next == UINT32_MAX && mb->nsuccs == 2)
			for (u32 k = 0; k < 2 && next == UINT32_MAX; k++)
				if (!placed[mb->succs[k]] && reach[mb->succs[k]])
					next = mb->succs[k];
		/* rotation: entering a loop at a header that only tests, place its body first */
		if (next != UINT32_MAX && header[next] && g->blocks[next].loop_depth > mb->loop_depth
				&& ends_in_conditional(&g->blocks[next]) && g->blocks[next].ninsts <= 6) {
			const struct mblock *h = &g->blocks[next];
			for (u32 k = 0; k < 2; k++) {
				u32 body = h->succs[k], exit = h->succs[1 - k];
				if (!placed[body] && body != next && g->blocks[body].loop_depth >= h->loop_depth
						&& g->blocks[exit].loop_depth < h->loop_depth) {
					next = body;
					break;
				}
			}
		}
		if (next == UINT32_MAX) {
			while (scan < n && (placed[scan] || !reach[scan]))
				scan++;
			next = scan < n ? scan : UINT32_MAX;
		}
		b = next;
	}
	free(to);
	free(reach);
	free(placed);
	free(stack);
	free(header);
}

static void free_blocks(struct cg *g)
{
	for (u32 b = 0; b < g->nblocks; b++)
		free(g->blocks[b].insts);
	g->nblocks = 0;
}

void cg_free(struct cg *g)
{
	cg_free_asm(g);
	free(g->debug_rows);
	free(g->cfi_rows);
	free_blocks(g);
	arena_deinit(&g->arena);
	free(g->blocks);
	free(g->vregs);
	free(g->slots);
	free(g->live_buf);
}

static void dump(struct cg *g, const char *when)
{
	fprintf(stderr, "== %s\n", when);
	for (u32 b = 0; b < g->nblocks; b++) {
		const struct mblock *mb = &g->blocks[b];
		fprintf(stderr, "b%u (depth %u, idom %u, preds", b, mb->loop_depth, mb->idom);
		for (u32 k = 0; k < mb->npreds; k++)
			fprintf(stderr, " b%u", mb->preds[k]);
		fprintf(stderr, "):\n");
		for (u32 x = 0; x < mb->ninsts; x++) {
			const struct minst *m = &mb->insts[x];
			fprintf(stderr, "\t%s", m->op == MOP_PHI ? "phi" : m->op == MOP_COPY ? "copy" : m->op == MOP_PCOPY ? "pcopy"
				: m->op == MOP_ASM ? "asm" : g->t->op_name(m->op));
			for (u32 k = 0; k < m->nops; k++) {
				const struct mop *o = &m->o[k];
				fputs(k ? ", " : " ", stderr);
				switch (o->kind) {
				case MO_REG:
					if (is_vreg(o->reg))
						fprintf(stderr, "%%%u%s", o->reg - VREG0, (o->flags & OF_DEF) ? "=" : "");
					else
						fprintf(stderr, "%s", o->reg ? g->t->reg_names[o->reg] : "-");
					break;
				case MO_IMM: fprintf(stderr, "%lld", (long long)o->imm); break;
				case MO_BLOCK: fprintf(stderr, "b%lld", (long long)o->imm); break;
				case MO_SYM: fprintf(stderr, "sym%u%+lld", o->sym - 1, (long long)o->imm); break;
				case MO_MEM: case MO_ADDR:
					fprintf(stderr, "%s[", o->kind == MO_ADDR ? "&" : "");
					if (o->slot)
						fprintf(stderr, "slot%u", o->slot - 1);
					if (o->sym)
						fprintf(stderr, "sym%u%s", o->sym - 1, (o->flags & OF_GOT) ? "@got" : (o->flags & OF_TLS) ? "@tls" : "");
					if (o->reg)
						fprintf(stderr, "%s%s", o->slot ? "+" : "", is_vreg(o->reg) ? "%" : g->t->reg_names[o->reg]);
					if (is_vreg(o->reg))
						fprintf(stderr, "%u", o->reg - VREG0);
					if (o->index) {
						if (is_vreg(o->index))
							fprintf(stderr, "+%%%u*%u", o->index - VREG0, o->scale);
						else
							fprintf(stderr, "+%s*%u", g->t->reg_names[o->index], o->scale);
					}
					fprintf(stderr, "%+lld]", (long long)o->imm);
					break;
				default:
					fputs("?", stderr);
				}
			}
			fputc('\n', stderr);
		}
	}
}

void cg_function(struct cg *g, const struct ir *ir, u32 sym)
{
	arena_restore(&g->arena, (struct arena_mark) { g->arena.first, 0 });
	cg_free_asm(g);
	g->asm_site = 0;
	g->loc = 0;
	g->ndebug_rows = 0;
	g->ncfi_rows = 0;
	g->function_symbol = sym;
	g->asm_clobbers = 0;
	g->asm_no_red_zone = g->failed = false;
	free_blocks(g);
	g->ir = ir;
	g->nvregs = 0;
	g->nslots = 0;
	g->used_callee_saved = 0;
	g->has_alloca = false;
	g->outgoing = 0;
	memcpy(g->allocatable, g->t->allocatable, sizeof(g->allocatable));
	g->block_of = alloc(g, ir->count * sizeof(*g->block_of));
	memset(g->block_of, 0xff, ir->count * sizeof(*g->block_of));
	g->vreg_of = alloc(g, ir->count * sizeof(*g->vreg_of));
	g->value_use = alloc(g, ir->count);
	g->ir_slot = alloc(g, (ir->nslots + 1) * sizeof(*g->ir_slot));

	build_cfg(g);
	order_blocks(g);
	dominators(g);
	loops(g);
	schedule(g);
	g->t->isel(g);
	g->loc = 0;
	if (g->failed)
		return;
	if (g->dump)
		dump(g, "isel");
	regalloc(g);
	g->used_callee_saved |= g->asm_clobbers & ~g->t->caller_saved;
	layout(g);
	if (g->dump)
		dump(g, "regalloc");
	g->t->emit(g, sym);
}


void cg_debug_pc(struct cg *g, u64 pc, u16 loc)
{
	if (!loc || !g->ir->node_source[loc])
		return;
	u32 offset = g->ir->node_source[loc] - 1;
	u32 n = g->ndebug_rows;
	if (n && g->debug_rows[n - 1].pc == pc) {
		g->debug_rows[n - 1].offset = offset;
		return;
	}
	if (n && g->debug_rows[n - 1].offset == offset)
		return;
	GROW(g->debug_rows, g->ndebug_rows, g->capdebug_rows, 32);
	g->debug_rows[g->ndebug_rows++] = (struct cg_debug_row) { pc, offset };
}

void cg_cfi(struct cg *g, u64 pc, enum cfi_rule rule, u8 reg, i32 offset)
{
	GROW(g->cfi_rows, g->ncfi_rows, g->capcfi_rows, 16);
	g->cfi_rows[g->ncfi_rows++] = (struct cg_cfi_row) { pc, offset, rule, reg };
}
