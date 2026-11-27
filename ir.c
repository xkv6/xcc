#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "ir.h"
#include "mem.h"

_Static_assert(sizeof(struct ir_node) == 24, "keep ir_node small");

static const struct ctype type_void = { TYPE_VOID, 0 };
static const struct ctype type_int = { TYPE_INT, 32 };
static const struct ctype type_const_int = { TYPE_CONST_INT, 64 };

void ir_init(struct ir *ir)
{
	ir->cap = 64;
	ir->nodes = xmalloc(ir->cap * sizeof(*ir->nodes));
	ir->count = 1; /* slot 0 is IR_NONE */
	memset(&ir->nodes[0], 0, sizeof(ir->nodes[0]));

	ir->usecap = 64;
	ir->uses = xmalloc(ir->usecap * sizeof(*ir->uses));
	ir->nuses = 0;

	ir->free_list = IR_NONE;
	ir->live = 0;

	ir->gvn_cap = 64;
	ir->gvn_shift = 64 - 6;
	ir->gvn = xcalloc(ir->gvn_cap, sizeof(*ir->gvn));
	ir->gvn_used = 0;

	ir->garbage = NULL;
	ir->ngarbage = ir->garbagecap = 0;
}

void ir_reset(struct ir *ir)
{
	ir->count = 1;
	ir->nuses = 0;
	ir->free_list = IR_NONE;
	ir->live = 0;
	memset(ir->gvn, 0, ir->gvn_cap * sizeof(*ir->gvn));
	ir->gvn_used = 0;
	ir->ngarbage = 0;
}

void ir_free(struct ir *ir)
{
	free(ir->nodes);
	free(ir->uses);
	free(ir->gvn);
	free(ir->garbage);
	ir->garbage = NULL;
	ir->nodes = NULL;
	ir->uses = NULL;
	ir->gvn = NULL;
}

/* ---------------------------------------------------------------- */
/* Global value numbering                                           */
/* ---------------------------------------------------------------- */

/*
 * A value node is identified by its op and its 8-byte payload:
 * the constant for NODE_CONST_INT, the two input slots otherwise
 * (unused slots are always zero). The type is derived from those.
 */
static bool gvn_eligible(u8 op)
{
	switch (op) {
	case NODE_PARAM:
	case NODE_CONST_INT:
	case NODE_ADD:
	case NODE_SUB:
	case NODE_MUL:
	case NODE_DIV:
	case NODE_MINUS:
		return true;
	default:
		return false;
	}
}

static u64 node_payload(const struct ir_node *n)
{
	return (u64)n->u.value;
}

/*
 * Fibonacci hashing: multiply by 2^64/phi and keep the top bits,
 * which are well mixed. Cheap, and good enough for linear probing
 * at load factor <= 1/2.
 */
static u32 gvn_slot(const struct ir *ir, u8 op, u64 payload)
{
	return (u32)(((payload ^ ((u64)op << 56)) * 0x9e3779b97f4a7c15u) >> ir->gvn_shift);
}

static u32 gvn_slot_of(const struct ir *ir, ir_ref r)
{
	return gvn_slot(ir, ir->nodes[r].op, node_payload(&ir->nodes[r]));
}

static ir_ref gvn_lookup(const struct ir *ir, u8 op, u64 payload)
{
	u32 mask = ir->gvn_cap - 1;

	for (u32 i = gvn_slot(ir, op, payload);; i = (i + 1) & mask) {
		ir_ref r = ir->gvn[i];
		if (r == IR_NONE)
			return IR_NONE;
		if (ir->nodes[r].op == op && node_payload(&ir->nodes[r]) == payload)
			return r;
	}
}

static void gvn_place(struct ir *ir, ir_ref r)
{
	u32 mask = ir->gvn_cap - 1;
	u32 i = gvn_slot_of(ir, r);

	while (ir->gvn[i] != IR_NONE)
		i = (i + 1) & mask;
	ir->gvn[i] = r;
}

static void gvn_insert(struct ir *ir, ir_ref r)
{
	/* Keep the load factor under 1/2 so probe sequences stay short. */
	if ((ir->gvn_used + 1) * 2 > ir->gvn_cap) {
		ir_ref *old = ir->gvn;
		u32 old_cap = ir->gvn_cap;

		ir->gvn_cap *= 2;
		ir->gvn_shift -= 1;
		ir->gvn = xcalloc(ir->gvn_cap, sizeof(*ir->gvn));
		for (u32 i = 0; i < old_cap; i++)
			if (old[i] != IR_NONE)
				gvn_place(ir, old[i]);
		free(old);
	}
	gvn_place(ir, r);
	ir->gvn_used += 1;
}

/*
 * Linear-probing deletion by backward shift (Knuth 6.4, algorithm R):
 * later entries of the probe run move back into the hole, so the
 * table never accumulates tombstones.
 */
static void gvn_remove(struct ir *ir, ir_ref r)
{
	u32 mask = ir->gvn_cap - 1;
	u32 i = gvn_slot_of(ir, r);

	while (ir->gvn[i] != r) {
		if (ir->gvn[i] == IR_NONE)
			return;
		i = (i + 1) & mask;
	}

	for (u32 j = i;;) {
		j = (j + 1) & mask;
		if (ir->gvn[j] == IR_NONE)
			break;
		u32 home = gvn_slot_of(ir, ir->gvn[j]);
		/* Move gvn[j] into the hole unless its home lies cyclically in (i, j]. */
		bool stays = i <= j ? (i < home && home <= j) : (i < home || home <= j);
		if (!stays) {
			ir->gvn[i] = ir->gvn[j];
			i = j;
		}
	}
	ir->gvn[i] = IR_NONE;
	ir->gvn_used -= 1;
}

/* ---------------------------------------------------------------- */
/* Nodes and edges                                                  */
/* ---------------------------------------------------------------- */

static ir_ref node_new(struct ir *ir, enum ir_op op, u8 nin, struct ctype type)
{
	ir_ref r;
	struct ir_node *n;

	if (ir->free_list) {
		/* Recycle a dead node, keeping its use slice. */
		r = ir->free_list;
		n = &ir->nodes[r];
		ir->free_list = n->u.next_free;
	} else {
		if (ir->count == ir->cap) {
			ir->cap *= 2;
			ir->nodes = xrealloc(ir->nodes, ir->cap * sizeof(*ir->nodes));
		}
		r = ir->count++;
		n = &ir->nodes[r];
		n->outcap = 0;
		n->outoff = 0;
	}

	n->op = op;
	n->nin = nin;
	n->type = type;
	n->nout = 0;
	n->u.value = 0;
	ir->live += 1;

	return r;
}

static void uses_reserve(struct ir *ir, u32 extra)
{
	if (ir->nuses + extra > ir->usecap) {
		while (ir->nuses + extra > ir->usecap)
			ir->usecap *= 2;
		ir->uses = xrealloc(ir->uses, ir->usecap * sizeof(*ir->uses));
	}
}

static void add_use(struct ir *ir, ir_ref def, ir_ref user)
{
	struct ir_node *d = &ir->nodes[def];

	if (d->nout == d->outcap) {
		u32 newcap = d->outcap ? d->outcap * 2 : 2;
		if (d->outoff + d->outcap == ir->nuses) {
			/* Slice is at the end of the pool: grow in place. */
			uses_reserve(ir, newcap - d->outcap);
			ir->nuses += newcap - d->outcap;
		} else {
			uses_reserve(ir, newcap);
			memcpy(ir->uses + ir->nuses, ir->uses + d->outoff, d->nout * sizeof(*ir->uses));
			d->outoff = ir->nuses;
			ir->nuses += newcap;
		}
		d->outcap = newcap;
	}

	ir->uses[d->outoff + d->nout++] = user;
}

/*
 * Scan from the end: uses are mostly removed in LIFO order (ir_keep/
 * ir_unkeep pairs, nodes deleted right after being built), which
 * makes the common case O(1) even for nodes with huge fan-out.
 */
static void remove_use(struct ir *ir, ir_ref def, ir_ref user)
{
	struct ir_node *d = &ir->nodes[def];
	ir_ref *uses = ir->uses + d->outoff;

	for (u32 i = d->nout; i-- > 0;) {
		if (uses[i] == user) {
			uses[i] = uses[--d->nout];
			return;
		}
	}
}

static void set_input(struct ir *ir, ir_ref r, u32 i, ir_ref def)
{
	ir->nodes[r].u.in[i] = def;
	add_use(ir, def, r);
}

void ir_keep(struct ir *ir, ir_ref r)
{
	add_use(ir, r, IR_NONE);
}

void ir_unkeep(struct ir *ir, ir_ref r)
{
	remove_use(ir, r, IR_NONE);
}

/* Delete `r` if unused, then its inputs left unused; never deletes `protect`. */
static void kill(struct ir *ir, ir_ref r, ir_ref protect)
{
	struct ir_node *n = &ir->nodes[r];

	if (r == IR_NONE || r == protect || n->op == NODE_DEAD || n->op == NODE_START || n->nout != 0)
		return;

	if (gvn_eligible(n->op))
		gvn_remove(ir, r);

	ir_ref in[IR_MAX_INPUTS];
	u8 nin = n->nin;
	memcpy(in, n->u.in, sizeof(in));

	n->op = NODE_DEAD;
	n->nin = 0;
	n->u.next_free = ir->free_list;
	ir->free_list = r;
	ir->live -= 1;

	for (u8 i = 0; i < nin; i++) {
		if (in[i]) {
			remove_use(ir, in[i], r);
			kill(ir, in[i], protect);
		}
	}
}

void ir_kill_if_unused(struct ir *ir, ir_ref r)
{
	kill(ir, r, IR_NONE);
}

/*
 * Dead-node collection for the constructors. The internal builders
 * (build_*) never delete anything, so nodes they hold stay valid
 * without pinning; operands a builder no longer needs are recorded
 * with drop(), and the public constructor deletes them once at the
 * end with collect(), sparing the result.
 */
static void drop(struct ir *ir, ir_ref r)
{
	if (ir->ngarbage == ir->garbagecap) {
		ir->garbagecap = ir->garbagecap ? ir->garbagecap * 2 : 16;
		ir->garbage = xrealloc(ir->garbage, ir->garbagecap * sizeof(*ir->garbage));
	}
	ir->garbage[ir->ngarbage++] = r;
}

static ir_ref collect(struct ir *ir, u32 mark, ir_ref result)
{
	for (u32 i = mark; i < ir->ngarbage; i++)
		kill(ir, ir->garbage[i], result);
	ir->ngarbage = mark;
	return result;
}

/* Find or create a value node with inputs `a` (and `b` if nin == 2). */
static ir_ref value_node(struct ir *ir, enum ir_op op, u8 nin, ir_ref a, ir_ref b)
{
	u64 payload = (u64)a | ((u64)b << 32);
	ir_ref r = gvn_lookup(ir, op, payload);
	if (r)
		return r;

	r = node_new(ir, op, nin, type_int);
	set_input(ir, r, 0, a);
	if (nin > 1)
		set_input(ir, r, 1, b);
	gvn_insert(ir, r);
	return r;
}

/* ---------------------------------------------------------------- */
/* Constructors and peephole optimizations                          */
/* ---------------------------------------------------------------- */

static u8 op_of(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].op;
}

static i64 const_value(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].u.value;
}

static bool is_const_value(const struct ir *ir, ir_ref r, i64 v)
{
	return ir_is_const(ir, r) && const_value(ir, r) == v;
}

bool ir_fold(enum ir_op op, i64 x, i64 y, i64 *out)
{
	switch (op) {
	case NODE_ADD:
		*out = (i64)((u64)x + (u64)y);
		return true;
	case NODE_SUB:
		*out = (i64)((u64)x - (u64)y);
		return true;
	case NODE_MUL:
		*out = (i64)((u64)x * (u64)y);
		return true;
	case NODE_DIV:
		if (y == 0)
			return false;
		*out = y == -1 ? (i64)(0 - (u64)x) : x / y;
		return true;
	case NODE_MINUS:
		*out = (i64)(0 - (u64)x);
		return true;
	default:
		return false;
	}
}

ir_ref ir_start(struct ir *ir)
{
	return node_new(ir, NODE_START, 0, type_void);
}

ir_ref ir_param(struct ir *ir, ir_ref start, u32 index)
{
	u64 payload = (u64)start | ((u64)index << 32);
	ir_ref r = gvn_lookup(ir, NODE_PARAM, payload);
	if (r)
		return r;

	r = node_new(ir, NODE_PARAM, 1, type_int);
	set_input(ir, r, 0, start);
	ir->nodes[r].u.in[1] = index;
	gvn_insert(ir, r);
	return r;
}

ir_ref ir_const(struct ir *ir, i64 value)
{
	ir_ref r = gvn_lookup(ir, NODE_CONST_INT, (u64)value);
	if (r)
		return r;

	r = node_new(ir, NODE_CONST_INT, 0, type_const_int);
	ir->nodes[r].u.value = value;
	gvn_insert(ir, r);
	return r;
}

/* Algebraic simplification of -a; returns IR_NONE if none applies. */
static ir_ref build_unary(struct ir *ir, enum ir_op op, ir_ref a);
static ir_ref build_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b);

static ir_ref simplify_unary(struct ir *ir, enum ir_op op, ir_ref a)
{
	if (op != NODE_MINUS)
		return IR_NONE;

	switch (op_of(ir, a)) {
	case NODE_MINUS: /* -(-x) => x */
		return ir_in(ir, a, 0);
	case NODE_SUB: /* -(x - y) => y - x */
		return build_binary(ir, NODE_SUB, ir_in(ir, a, 1), ir_in(ir, a, 0));
	default:
		return IR_NONE;
	}
}

static ir_ref build_unary(struct ir *ir, enum ir_op op, ir_ref a)
{
	i64 v;

	if (ir_is_const(ir, a) && ir_fold(op, const_value(ir, a), 0, &v)) {
		drop(ir, a);
		return ir_const(ir, v);
	}

	ir_ref r = simplify_unary(ir, op, a);
	if (r) {
		drop(ir, a);
		return r;
	}

	return value_node(ir, op, 1, a, IR_NONE);
}

static bool commutative(enum ir_op op)
{
	return op == NODE_ADD || op == NODE_MUL;
}

/*
 * Algebraic simplification of `a op b`, after canonicalization
 * (for commutative ops a constant operand is always `b`).
 * Returns IR_NONE if no rule applies.
 */
static ir_ref simplify_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	bool bc = ir_is_const(ir, b);
	i64 c = bc ? const_value(ir, b) : 0;

	switch (op) {
	case NODE_ADD:
		if (bc && c == 0) /* x + 0 => x */
			return a;
		/* (x + c1) + c2 => x + (c1 + c2) */
		if (bc && op_of(ir, a) == NODE_ADD && ir_is_const(ir, ir_in(ir, a, 1)))
			return build_binary(ir, NODE_ADD, ir_in(ir, a, 0),
				ir_const(ir, (i64)((u64)const_value(ir, ir_in(ir, a, 1)) + (u64)c)));
		if (op_of(ir, b) == NODE_MINUS) /* x + (-y) => x - y */
			return build_binary(ir, NODE_SUB, a, ir_in(ir, b, 0));
		if (op_of(ir, a) == NODE_SUB && ir_in(ir, a, 1) == b) /* (x - y) + y => x */
			return ir_in(ir, a, 0);
		if (op_of(ir, b) == NODE_SUB && ir_in(ir, b, 1) == a) /* y + (x - y) => x */
			return ir_in(ir, b, 0);
		if (op_of(ir, a) == NODE_MINUS) /* (-x) + y => y - x */
			return build_binary(ir, NODE_SUB, b, ir_in(ir, a, 0));
		return IR_NONE;

	case NODE_SUB:
		if (a == b) /* x - x => 0 */
			return ir_const(ir, 0);
		if (bc) /* x - c => x + (-c), so constants only ever meet in ADD */
			return build_binary(ir, NODE_ADD, a, ir_const(ir, (i64)(0 - (u64)c)));
		if (is_const_value(ir, a, 0)) /* 0 - x => -x */
			return build_unary(ir, NODE_MINUS, b);
		if (op_of(ir, b) == NODE_MINUS) /* x - (-y) => x + y */
			return build_binary(ir, NODE_ADD, a, ir_in(ir, b, 0));
		if (op_of(ir, a) == NODE_ADD) {
			if (ir_in(ir, a, 0) == b) /* (x + y) - x => y */
				return ir_in(ir, a, 1);
			if (ir_in(ir, a, 1) == b) /* (x + y) - y => x */
				return ir_in(ir, a, 0);
		}
		if (op_of(ir, b) == NODE_ADD) {
			if (ir_in(ir, b, 0) == a) /* x - (x + y) => -y */
				return build_unary(ir, NODE_MINUS, ir_in(ir, b, 1));
			if (ir_in(ir, b, 1) == a) /* y - (x + y) => -x */
				return build_unary(ir, NODE_MINUS, ir_in(ir, b, 0));
		}
		if (op_of(ir, a) == NODE_SUB && ir_in(ir, a, 0) == b) /* (x - y) - x => -y */
			return build_unary(ir, NODE_MINUS, ir_in(ir, a, 1));
		return IR_NONE;

	case NODE_MUL:
		if (bc && c == 0) /* x * 0 => 0 (all value nodes are side-effect free) */
			return b;
		if (bc && c == 1) /* x * 1 => x */
			return a;
		if (bc && c == -1) /* x * -1 => -x */
			return build_unary(ir, NODE_MINUS, a);
		/* (x * c1) * c2 => x * (c1 * c2) */
		if (bc && op_of(ir, a) == NODE_MUL && ir_is_const(ir, ir_in(ir, a, 1)))
			return build_binary(ir, NODE_MUL, ir_in(ir, a, 0),
				ir_const(ir, (i64)((u64)const_value(ir, ir_in(ir, a, 1)) * (u64)c)));
		return IR_NONE;

	case NODE_DIV:
		if (bc && c == 1) /* x / 1 => x */
			return a;
		if (bc && c == -1) /* x / -1 => -x */
			return build_unary(ir, NODE_MINUS, a);
		return IR_NONE;

	default:
		return IR_NONE;
	}
}

static ir_ref build_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	i64 v;

	/* Canonical operand order: constants right, otherwise lower ref first. */
	if (commutative(op) && !ir_is_const(ir, b) && (ir_is_const(ir, a) || a > b)) {
		ir_ref t = a;
		a = b;
		b = t;
	}

	if (ir_is_const(ir, a) && ir_is_const(ir, b)
			&& ir_fold(op, const_value(ir, a), const_value(ir, b), &v)) {
		drop(ir, a);
		drop(ir, b);
		return ir_const(ir, v);
	}

	ir_ref r = simplify_binary(ir, op, a, b);
	if (r) {
		drop(ir, a);
		drop(ir, b);
		return r;
	}

	return value_node(ir, op, 2, a, b);
}

ir_ref ir_unary(struct ir *ir, enum ir_op op, ir_ref a)
{
	u32 mark = ir->ngarbage;
	return collect(ir, mark, build_unary(ir, op, a));
}

ir_ref ir_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	u32 mark = ir->ngarbage;
	return collect(ir, mark, build_binary(ir, op, a, b));
}

ir_ref ir_return(struct ir *ir, ir_ref ctrl, ir_ref value)
{
	ir_ref r = node_new(ir, NODE_RETURN, value ? 2 : 1, type_void);
	set_input(ir, r, 0, ctrl);
	if (value)
		set_input(ir, r, 1, value);
	return r;
}

/* ---------------------------------------------------------------- */
/* Output                                                           */
/* ---------------------------------------------------------------- */

/*
 * Small buffered writer for the dot dump: formatting with fprintf
 * dominated the run time on large inputs.
 */
struct writer {
	FILE *out;
	u32 len;
	char prefix[16]; /* "f<fn>_", formatted once */
	u32 prefix_len;
	char buf[8192];
};

static void w_flush(struct writer *w)
{
	fwrite(w->buf, 1, w->len, w->out);
	w->len = 0;
}

static void w_mem(struct writer *w, const char *s, usize n)
{
	if (w->len + n > sizeof(w->buf))
		w_flush(w);
	memcpy(w->buf + w->len, s, n);
	w->len += (u32)n;
}

/* String literals only: the length is known at compile time. */
#define w_lit(w, s) w_mem((w), (s), sizeof(s) - 1)

/* Format into the end of `tmp`; returns the start. */
static char *fmt_u64(char *end, u64 u)
{
	do {
		*--end = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	return end;
}

static char *fmt_u32(char *end, u32 u)
{
	do {
		*--end = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	return end;
}

static void w_i64(struct writer *w, i64 v)
{
	char tmp[24];
	char *s = fmt_u64(tmp + sizeof(tmp), v < 0 ? 0 - (u64)v : (u64)v);
	if (v < 0)
		*--s = '-';
	w_mem(w, s, (usize)(tmp + sizeof(tmp) - s));
}

static void w_node(struct writer *w, ir_ref r)
{
	char tmp[10];
	char *s = fmt_u32(tmp + sizeof(tmp), r);
	w_mem(w, w->prefix, w->prefix_len);
	w_mem(w, s, (usize)(tmp + sizeof(tmp) - s));
}

void ir_dump_dot(const struct ir *ir, FILE *out, u32 fn)
{
	struct writer w; /* not `= {...}`: that would zero the 8 KiB buffer each call */
	w.out = out;
	w.len = 0;
	char tmp[10];
	char *num = fmt_u32(tmp + sizeof(tmp), fn);
	w.prefix[0] = 'f';
	w.prefix_len = 1 + (u32)(tmp + sizeof(tmp) - num);
	memcpy(w.prefix + 1, num, w.prefix_len - 1);
	w.prefix[w.prefix_len++] = '_';

	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		const char *label = NULL;

		if (n->op == NODE_DEAD)
			continue;

		w_node(&w, r);
		switch (n->op) {
		case NODE_START:
			w_lit(&w, " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Start\"]\n");
			break;
		case NODE_RETURN:
			w_lit(&w, " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Return\"]\n");
			break;
		case NODE_PARAM:
			w_lit(&w, " [shape=rect style=rounded label=\"Param ");
			w_i64(&w, n->u.in[1]);
			w_lit(&w, "\"]\n");
			break;
		case NODE_CONST_INT:
			w_lit(&w, " [shape=rect style=rounded label=\"#");
			w_i64(&w, n->u.value);
			w_lit(&w, "\"]\n");
			break;
		case NODE_ADD: label = "+"; break;
		case NODE_SUB: label = "-"; break;
		case NODE_MUL: label = "*"; break;
		case NODE_DIV: label = "/"; break;
		case NODE_MINUS: label = "-"; break;
		}

		if (label) {
			w_lit(&w, " [shape=rect style=rounded label=\"");
			w_mem(&w, label, 1);
			w_lit(&w, "\"]\n");
		}

		for (u8 i = 0; i < n->nin; i++) {
			w_node(&w, r);
			w_lit(&w, " -> ");
			w_node(&w, n->u.in[i]);
			/* Input 0 of a control node is its control edge. */
			if (i == 0 && n->op == NODE_RETURN)
				w_lit(&w, " [color=red]\n");
			else
				w_lit(&w, "\n");
		}
	}

	w_flush(&w);
}
