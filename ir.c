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
}

void ir_free(struct ir *ir)
{
	free(ir->nodes);
	free(ir->uses);
	ir->nodes = NULL;
	ir->uses = NULL;
}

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

static void remove_use(struct ir *ir, ir_ref def, ir_ref user)
{
	struct ir_node *d = &ir->nodes[def];
	ir_ref *uses = ir->uses + d->outoff;

	for (u32 i = 0; i < d->nout; i++) {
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

void ir_kill_if_unused(struct ir *ir, ir_ref r)
{
	struct ir_node *n = &ir->nodes[r];

	if (r == IR_NONE || n->op == NODE_DEAD || n->op == NODE_START || n->nout != 0)
		return;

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
			ir_kill_if_unused(ir, in[i]);
		}
	}
}

/*
 * Constant folding. Arithmetic is done on u64 so that overflow
 * wraps instead of being undefined behaviour in the compiler.
 * Returns false when the operation must not be folded.
 */
static bool fold(enum ir_op op, i64 x, i64 y, i64 *out)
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

ir_ref ir_const(struct ir *ir, i64 value)
{
	ir_ref r = node_new(ir, NODE_CONST_INT, 0, type_const_int);
	ir->nodes[r].u.value = value;
	return r;
}

/* Replace `a`'s value in place when nothing else uses it. */
static ir_ref const_result(struct ir *ir, ir_ref a, i64 value)
{
	if (ir->nodes[a].nout == 0) {
		ir->nodes[a].u.value = value;
		return a;
	}
	return ir_const(ir, value);
}

ir_ref ir_unary(struct ir *ir, enum ir_op op, ir_ref a)
{
	i64 v;

	if (ir_is_const(ir, a) && fold(op, ir->nodes[a].u.value, 0, &v))
		return const_result(ir, a, v);

	ir_ref r = node_new(ir, op, 1, type_int);
	set_input(ir, r, 0, a);
	return r;
}

ir_ref ir_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	i64 v;

	if (ir_is_const(ir, a) && ir_is_const(ir, b)
			&& fold(op, ir->nodes[a].u.value, ir->nodes[b].u.value, &v)) {
		if (a != b)
			ir_kill_if_unused(ir, b);
		return const_result(ir, a, v);
	}

	ir_ref r = node_new(ir, op, 2, type_int);
	set_input(ir, r, 0, a);
	set_input(ir, r, 1, b);
	return r;
}

ir_ref ir_return(struct ir *ir, ir_ref ctrl, ir_ref value)
{
	ir_ref r = node_new(ir, NODE_RETURN, 2, type_void);
	set_input(ir, r, 0, ctrl);
	set_input(ir, r, 1, value);
	return r;
}

void ir_dump_dot(const struct ir *ir, FILE *out)
{
	fputs("digraph D {\nbgcolor=\"white\";\nsplines=polyline;\nrankdir=BT;\n"
	      "ordering=\"in\";\nconcentrate=\"true\";\n", out);

	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		const char *label = NULL;

		switch (n->op) {
		case NODE_DEAD:
			continue;
		case NODE_START:
			fprintf(out, "%" PRIu32 " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Start\"]\n", r);
			break;
		case NODE_RETURN:
			fprintf(out, "%" PRIu32 " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Return\"]\n", r);
			break;
		case NODE_CONST_INT:
			fprintf(out, "%" PRIu32 " [shape=rect style=rounded label=\"#%" PRId64 "\"]\n", r, n->u.value);
			break;
		case NODE_ADD: label = "+"; break;
		case NODE_SUB: label = "-"; break;
		case NODE_MUL: label = "*"; break;
		case NODE_DIV: label = "/"; break;
		case NODE_MINUS: label = "-"; break;
		}

		if (label)
			fprintf(out, "%" PRIu32 " [shape=rect style=rounded label=\"%s\"]\n", r, label);

		for (u8 i = 0; i < n->nin; i++) {
			/* Input 0 of a control node is its control edge. */
			bool ctrl = i == 0 && n->op == NODE_RETURN;
			fprintf(out, "%" PRIu32 " -> %" PRIu32 "%s\n", r, n->u.in[i], ctrl ? " [color=red]" : "");
		}
	}

	fputs("}\n", out);
}
