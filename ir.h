#ifndef IR_H
#define IR_H

#include <stdio.h>
#include "utils.h"

/*
 * Sea of Nodes IR.
 *
 * Nodes live in one contiguous, growable array and refer to each
 * other by 32-bit index (`ir_ref`) instead of by pointer: edges are
 * half the size, the array can be reallocated freely, and the whole
 * graph is cache-friendly. Index 0 is reserved as `IR_NONE`.
 *
 * Because the array may move, never keep a `struct ir_node *`
 * across a call that can create nodes; keep the `ir_ref`.
 *
 * Def-use edges (outputs) are stored in a shared pool of refs;
 * each node owns a [outoff, outoff + outcap) slice of it.
 * Dead nodes go on a free list and are recycled (together with
 * their use slice) by the next node created.
 *
 * Pure value nodes are hash-consed (global value numbering): asking
 * for a node that already exists returns the existing one. A node
 * can therefore be shared by unrelated expressions, so code that
 * holds a ref while building more nodes must pin it with
 * ir_keep()/ir_unkeep(): a ref passed to a constructor is consumed,
 * and the constructor deletes operands that end up with no uses.
 */
typedef u32 ir_ref;
#define IR_NONE 0

enum type_kind {
	TYPE_VOID,
	TYPE_INT,
	TYPE_CONST_INT,
};

struct ctype {
	u8 kind; /* enum type_kind */
	/* Size of the integer in bits */
	u8 bits;
};

enum ir_op {
	NODE_DEAD,
	NODE_START,
	NODE_RETURN,
	NODE_PARAM, /* projection of Start: in[0] = Start, u.in[1] = index (not an edge) */
	NODE_CONST_INT,
	NODE_ADD,
	NODE_SUB,
	NODE_MUL,
	NODE_DIV,
	NODE_MINUS,
};

/* Maximum number of inputs stored inline in a node. */
#define IR_MAX_INPUTS 2

struct ir_node {
	u8 op; /* enum ir_op */
	u8 nin;
	struct ctype type;
	u32 nout;
	u32 outcap;
	u32 outoff;
	union {
		ir_ref in[IR_MAX_INPUTS];
		i64 value;        /* NODE_CONST_INT */
		ir_ref next_free; /* NODE_DEAD */
	} u;
};

struct ir {
	struct ir_node *nodes;
	u32 count, cap;
	ir_ref *uses;
	u32 nuses, usecap;
	ir_ref free_list;
	u32 live;
	/* GVN table: linear probing, IR_NONE = empty slot. */
	ir_ref *gvn;
	u32 gvn_cap, gvn_used;
	u32 gvn_shift; /* 64 - log2(gvn_cap) */
	/* Nodes dropped by the constructor in progress (see drop()/collect()). */
	ir_ref *garbage;
	u32 ngarbage, garbagecap;
};

void ir_init(struct ir *ir);
/* Empty the graph for the next function, keeping all allocated memory. */
void ir_reset(struct ir *ir);
void ir_free(struct ir *ir);

static inline struct ir_node *ir_node(const struct ir *ir, ir_ref r)
{
	return &ir->nodes[r];
}

static inline ir_ref ir_in(const struct ir *ir, ir_ref r, u32 i)
{
	return ir->nodes[r].u.in[i];
}

static inline ir_ref ir_out(const struct ir *ir, ir_ref r, u32 i)
{
	return ir->uses[ir->nodes[r].outoff + i];
}

static inline bool ir_is_const(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].op == NODE_CONST_INT;
}

/*
 * Constant folding of `x op y` (y is ignored for unary ops).
 * Arithmetic wraps (done on u64), so folding never invokes undefined
 * behaviour in the compiler. Returns false when the operation must
 * not be folded (e.g. division by zero).
 */
bool ir_fold(enum ir_op op, i64 x, i64 y, i64 *out);

/*
 * Node constructors. They run peephole optimizations (constant
 * folding) before allocating, and may return an existing node.
 */
ir_ref ir_start(struct ir *ir);
ir_ref ir_param(struct ir *ir, ir_ref start, u32 index);
ir_ref ir_const(struct ir *ir, i64 value);
ir_ref ir_unary(struct ir *ir, enum ir_op op, ir_ref a);
ir_ref ir_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b);
/* `value` may be IR_NONE (void function). */
ir_ref ir_return(struct ir *ir, ir_ref ctrl, ir_ref value);

/* Delete `r` if it has no uses, then any inputs left without uses. */
void ir_kill_if_unused(struct ir *ir, ir_ref r);

/*
 * Pin `r` (with a placeholder use) so it survives while the caller
 * builds other nodes; unpin with ir_unkeep(). Unpinning does not
 * delete the node.
 */
void ir_keep(struct ir *ir, ir_ref r);
void ir_unkeep(struct ir *ir, ir_ref r);

/*
 * Print the live graph's nodes and edges in Graphviz dot syntax, with
 * node names prefixed by `f<fn>_` so several functions can share one
 * digraph. The caller prints the surrounding digraph/subgraph.
 */
void ir_dump_dot(const struct ir *ir, FILE *out, u32 fn);

#endif
