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
 * each node owns a [outoff, outoff + outcap) slice of it. Nodes
 * with up to two fixed inputs store them inline; variable-arity
 * nodes (Region, Loop, Phi, Stop) keep theirs in a shared input
 * pool (IRF_EXT). Dead nodes go on a free list and are recycled.
 *
 * Pure value nodes are hash-consed (global value numbering): asking
 * for a node that already exists returns the existing one. A node
 * can therefore be shared by unrelated expressions, so code that
 * holds a ref while building more nodes must pin it with
 * ir_keep()/ir_unkeep(): a ref passed to a constructor is consumed,
 * and the constructor deletes operands that end up with no uses.
 *
 * Control flow: Start produces the initial control; If splits it
 * into two CProj (true/false); Region and Loop merge control and
 * Phi merges values (input 0 is the Region/Loop, input i the value
 * arriving along the Region's input i - 1); Return ends a path; Stop
 * collects all Returns.
 *
 * Values are typed by their machine representation (struct ctype):
 * integers of 8/16/32/64 bits (signedness lives in the operations:
 * SDIV/UDIV, SLT/ULT, SAR/SHR, SEXT/ZEXT, ...) and floats of 32/64
 * bits. Integer constants are stored sign-extended from their width;
 * float constants as the bits of a double (rounded to float for f32).
 */
typedef u32 ir_ref;
#define IR_NONE 0

enum ir_type_kind {
	IRT_NONE,  /* no value (void) */
	IRT_CTRL,  /* control */
	IRT_TUPLE, /* Start, If: projected by Param/CProj */
	IRT_INT,
	IRT_FLOAT,
	IRT_MEM,   /* a memory state */
};

struct ctype {
	u8 kind; /* enum ir_type_kind */
	u8 bits;
};

#define IR_I8  ((struct ctype) { IRT_INT, 8 })
#define IR_I16 ((struct ctype) { IRT_INT, 16 })
#define IR_I32 ((struct ctype) { IRT_INT, 32 })
#define IR_I64 ((struct ctype) { IRT_INT, 64 })
#define IR_F32 ((struct ctype) { IRT_FLOAT, 32 })
#define IR_F64 ((struct ctype) { IRT_FLOAT, 64 })
#define IR_MEM ((struct ctype) { IRT_MEM, 0 })
#define IR_CTRL ((struct ctype) { IRT_CTRL, 0 })

static inline bool ctype_eq(struct ctype a, struct ctype b)
{
	return a.kind == b.kind && a.bits == b.bits;
}

enum ir_op {
	NODE_DEAD,
	/* control */
	NODE_START,
	NODE_STOP,
	NODE_RETURN,
	NODE_IF,
	NODE_CPROJ,   /* in[0] = If; u.in[1] = 0 (true) or 1 (false), not an edge */
	NODE_REGION,
	NODE_LOOP,    /* in[0] = entry, in[1] = back edge */
	/* values */
	NODE_PARAM,   /* in[0] = Start; u.in[1] = index, not an edge */
	NODE_PHI,
	NODE_CONST,
	NODE_ADD, NODE_SUB, NODE_MUL, NODE_SDIV, NODE_UDIV, NODE_SMOD, NODE_UMOD,
	NODE_AND, NODE_OR, NODE_XOR, NODE_SHL, NODE_SAR, NODE_SHR,
	NODE_NEG, NODE_NOT,
	NODE_FADD, NODE_FSUB, NODE_FMUL, NODE_FDIV, NODE_FNEG,
	/* comparisons: result is i32 0 or 1 */
	NODE_EQ, NODE_NE, NODE_SLT, NODE_SLE, NODE_ULT, NODE_ULE,
	NODE_FEQ, NODE_FNE, NODE_FLT, NODE_FLE,
	/* conversions */
	NODE_TRUNC, NODE_SEXT, NODE_ZEXT,
	NODE_SITOFP, NODE_UITOFP, NODE_FPTOSI, NODE_FPTOUI, NODE_FPEXT, NODE_FPTRUNC,
	/* memory (addresses are i64 values) */
	NODE_PROJ,    /* in[0] = Start/Call/VLoad; u.in[1] = index, not an edge */
	NODE_SLOT,    /* address of stack object u.value (see ir->slots) */
	NODE_GLOBAL,  /* address of global symbol u.value (see ir->symbols) */
	NODE_LOAD,    /* ext: ctrl, mem, addr -> value */
	NODE_VLOAD,   /* volatile load, ext: ctrl, mem, addr -> tuple (0: mem, 1: value) */
	NODE_STORE,   /* ext: ctrl, mem, addr, value -> mem */
	NODE_COPY,    /* ext: ctrl, mem, dst, src, size (a constant) -> mem */
	NODE_CLEAR,   /* ext: ctrl, mem, dst, size (a constant) -> mem: zero bytes */
	NODE_CALL,    /* ext: ctrl, mem, callee, sig, args... -> tuple (0: ctrl, 1: mem, 2: result); sig: constant index in ir->sigs */
	/* variable arguments (the va_list object's layout is the target's business) */
	NODE_VASTART, /* ext: ctrl, mem, ap, named -> mem: start the variable arguments (after `named` Params) at ap */
	NODE_VAARG,   /* ext: ctrl, mem, ap, type[, dst] -> tuple (0: mem, 1: value); type: constant kind << 8 | bits,
	                 or IR_VAARG_AGGREGATE | index in ir->args: the aggregate is copied to dst (no value) */
	/* dynamic stack allocation (variable length arrays) */
	NODE_ALLOCA,  /* ext: ctrl, mem, size, align (a constant) -> tuple (0: mem, 1: address) */
	NODE_STACKSAVE,    /* ext: ctrl, mem -> tuple (0: mem, 1: stack position) */
	NODE_STACKRESTORE, /* ext: ctrl, mem, position -> mem: free what was allocated since the save */
	NODE_FSQRT,        /* square root of a float (f32/f64), as the instruction does it (no errno) */
	/* bits (__builtin_*): of an i32/i64 operand; ctz/clz of 0 are undefined (never folded); result i32, bswap the operand's */
	NODE_CTZ, NODE_CLZ, NODE_POPCNT, NODE_BSWAP,
	/* a multi-way branch: entry `index` (unsigned, below the table's length: checked before) */
	NODE_JUMPTABLE,    /* ext: ctrl, index, table (a constant index in ir->tables) -> CProj per target */
	NODE_TRAP,         /* ctrl, mem -> terminal control */
	NODE_ATOMIC,      /* ctrl, mem, descriptor[, address, value, expected address] -> tuple */
	NODE_ASM,         /* ctrl, mem, asm index, inputs... -> tuple */
	NODE_COUNT,
};

/* Maximum number of inputs stored inline in a node. */
#define IR_MAX_INPUTS 2

enum {
	IRF_EXT = 1,      /* inputs live in ir->ins[u.ext.off ..] */
	IRF_VOLATILE = 2, /* a volatile store: never removed or merged */
};

/* A stack object of the current function. */
struct ir_slot {
	u32 size, align;
	bool escaped; /* its address may be known outside the direct accesses */
};

/* Global symbols (owned by the front end). */
struct ir_symbol {
	const char *name;
	u32 length;
	bool is_thread_local; /* its address is per thread */
	bool is_static;       /* internal linkage */
	bool is_function;
	bool readonly_integer; /* internal definition reads memory and computes only integer values */
};

/*
 * Calling conventions, described independently of the target: what C
 * passes and returns. The IR passes aggregates by address (the address of
 * the caller's copy; a result through a hidden first argument when
 * `sret`); the target decides how each is really passed, from its size,
 * alignment and scalar fields (`fields`, listed for aggregates of up to 16
 * bytes: what register-passing conventions need to classify them).
 */
enum { IR_PASS_VOID, IR_PASS_SCALAR, IR_PASS_AGGREGATE };

struct ir_field {
	u32 offset;
	struct ctype type;
};

struct ir_arg {
	u8 kind;              /* IR_PASS_* */
	bool is_unsigned;     /* ABI widening for narrow scalar integers */
	struct ctype type;    /* scalar */
	u32 size, align;      /* aggregate */
	u32 fields, nfields;  /* aggregate: its scalar fields, in ir->fields (none if larger than 16 bytes) */
};

struct ir_sig {
	struct ir_arg ret;
	u32 params, nparams;  /* in ir->args: the declared parameters, or a call's arguments */
	u32 nfixed;           /* variadic: how many come before the `...` */
	bool variadic;
	bool sret;            /* the first IR Param/argument is the address for the aggregate result */
};

#define IR_VAARG_AGGREGATE 0x40000000u

struct ir_node {
	u8 op; /* enum ir_op */
	u8 flags;
	struct ctype type;
	u16 nin;
	u8 out_log2; /* use slice capacity: 0, or 1 << (out_log2 - 1) */
	u8 pad;
	u32 nout;
	u32 outoff;
	union {
		ir_ref in[IR_MAX_INPUTS];
		i64 value;        /* NODE_CONST */
		struct {
			u32 off;
			u32 cap;
		} ext;            /* IRF_EXT */
		ir_ref next_free; /* NODE_DEAD */
	} u;
};

enum ir_interrupt { IRQ_NONE, IRQ_X86, IRQ_X86_ERROR, IRQ_RV_MACHINE, IRQ_RV_SUPERVISOR };

#define IR_ASM_MAX 30
struct ir_asm_operand {
	const char *name;
	u16 input;             /* IR input index or zero */
	i8 tie;                /* matching output operand, or -1 */
	u8 size;               /* C width for register formatting */
	char constraint;      /* r, m, i, or a target-specific register */
	bool output, read_write;
};

struct ir_asm {
	const char *text;
	const char *clobbers[IR_ASM_MAX];
	const char *labels[IR_ASM_MAX];
	struct ir_asm_operand operands[IR_ASM_MAX];
	u32 offset;
	u8 nops, nclobbers, nlabels;
	bool extended;
};

struct ir_debug_var {
	u32 name, length, type, slot;
	bool parameter;
};

struct ir {
	u32 *node_source; /* source offset plus one, allocated only with -g */
	u32 source_offset, debug_decl, debug_name_length, debug_type;
	bool debug;
	struct ir_debug_var *debug_vars;
	u32 ndebug_vars, capdebug_vars;
	const char *section;  /* optional function section from its declaration */
	struct ir_asm *asms;
	u32 nasms, capasms;
	struct ir_node *nodes;
	u32 count, cap;
	ir_ref *uses;
	u32 nuses, usecap;
	ir_ref *ins;      /* input pool for IRF_EXT nodes */
	u32 nins, inscap;
	ir_ref free_list;
	u32 live;
	ir_ref start, stop;
	/* GVN table: linear probing, IR_NONE = empty slot. */
	ir_ref *gvn;
	u32 gvn_cap, gvn_used;
	u32 gvn_shift; /* 64 - log2(gvn_cap) */
	/* Nodes dropped by the constructor in progress (see drop()/collect()). */
	ir_ref *garbage;
	u32 ngarbage, garbagecap;
	/* Node being re-optimized in place by ir_subsume() (see value_node()). */
	ir_ref idealizing;
	/* Stack objects of the current function. */
	struct ir_slot *slots;
	u32 nslots, slotcap;
	u8 interrupt;    /* enum ir_interrupt */
	bool is_variadic; /* the function takes variable arguments (after its Params) */
	/* Signatures: ir->sigs[0] is the function's own; calls refer to theirs. */
	struct ir_sig *sigs;
	u32 nsigs, capsigs;
	struct ir_arg *args;
	u32 nargs, capargs;
	struct ir_field *fields;
	u32 nfields, capfields;
	/* Jump tables: entries [first, first + n) of ir->table_entries, each a CProj index of the JumpTable. */
	struct ir_table { u32 first, n, ntargets; } *tables;
	u32 ntables, captables;
	u32 *table_entries;
	u32 ntable_entries, captable_entries;
	/* Global symbols (functions, variables, string literals) by index. */
	const struct ir_symbol *symbols;
	u32 *marks;       /* per-node scratch marks: marks[r] == epoch (ir_escape, the passes) */
	u32 markcap, epoch;
	ir_ref *work;     /* scratch work stack of the passes */
	u32 workcap;
	/* Inlining: the saved graph of the function with symbol `sym` (or NULL), and how deep we are. */
	const struct ir_saved *(*inline_lookup)(void *ctx, u32 sym);
	void *inline_ctx;
	u32 inline_depth;
	const void *inline_owner;  /* the translation unit (saved graphs of others remap their symbols) */
	/* Another translation unit's symbol here, by name (declared if new); UINT32_MAX if it cannot be (a static of that name). */
	u32 (*symbol_lookup)(void *ctx, const char *name, u32 length, bool is_function, bool is_tls);
	/* Called by ir_subsume() before `old` is deleted, so that holders of
	 * plain refs (the parser's variable bindings) can follow the move. */
	void (*on_subsume)(void *ctx, ir_ref old, ir_ref replacement);
	void *on_subsume_ctx;
};

void ir_init(struct ir *ir);
/* Empty the graph for the next function, keeping all allocated memory. */
void ir_reset(struct ir *ir);
void ir_free(struct ir *ir);

const char *ir_op_name(enum ir_op op);

static inline struct ir_node *ir_node(const struct ir *ir, ir_ref r)
{
	return &ir->nodes[r];
}

static inline ir_ref ir_in(const struct ir *ir, ir_ref r, u32 i)
{
	const struct ir_node *n = &ir->nodes[r];
	if (n->flags & IRF_EXT)
		return ir->ins[n->u.ext.off + i];
	return i < IR_MAX_INPUTS ? n->u.in[i] : IR_NONE;
}

static inline ir_ref ir_out(const struct ir *ir, ir_ref r, u32 i)
{
	return ir->uses[ir->nodes[r].outoff + i];
}

static inline bool ir_is_const(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].op == NODE_CONST;
}

static inline struct ctype ir_type(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].type;
}

/* Normalize a constant to its type (sign-extend integers, round f32). */
i64 ir_normalize(struct ctype t, i64 v);
i64 ir_double_bits(double d);
double ir_bits_double(i64 bits);
/* Float constants of any width (f80: an index into the long double table). */
long double ir_float_value(struct ctype t, i64 v);
i64 ir_float_bits(struct ctype t, long double d);
/* The value's bytes in memory (4, 8 or 10). */
void ir_float_bytes(struct ctype t, i64 v, u8 *out);

/*
 * Constant folding of `x op y` (y ignored for unary ops and
 * conversions); `from` is the operand type, `to` the result type.
 * Integer arithmetic wraps; returns false when the operation must not
 * be folded because it is undefined (division by zero, INT_MIN / -1,
 * out-of-range shifts and float-to-int conversions).
 */
bool ir_fold(enum ir_op op, struct ctype from, struct ctype to, i64 x, i64 y, i64 *out);

/*
 * Node constructors. They run peephole optimizations (constant
 * folding, algebraic simplification, GVN) before allocating, and
 * may return an existing node.
 */
ir_ref ir_start(struct ir *ir);              /* also creates Stop */
ir_ref ir_param(struct ir *ir, struct ctype t, u32 index);
ir_ref ir_const(struct ir *ir, struct ctype t, i64 value);
ir_ref ir_unary(struct ir *ir, enum ir_op op, struct ctype result, ir_ref a);
ir_ref ir_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b);
ir_ref ir_return(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref value); /* value may be IR_NONE */
void ir_trap(struct ir *ir, ir_ref ctrl, ir_ref mem);

/* Atomic descriptors. Proj 0 is memory, Proj 1 is the result when present. */
enum ir_atomic_op {
	AT_LOAD, AT_STORE, AT_EXCHANGE, AT_ADD, AT_SUB, AT_AND, AT_OR, AT_XOR, AT_NAND,
	AT_CAS, AT_FENCE, AT_SIGNAL_FENCE,
};
/* Target-specific operations share the same ordered memory chain. */
enum ir_kernel_op {
	K_RELAX = 32, K_IO_FENCE, K_IRQ_SAVE, K_IRQ_RESTORE, K_IRQ_DISABLE, K_IRQ_ENABLE, K_WAIT,
	K_X86_IN, K_X86_OUT, K_X86_READ_CR, K_X86_WRITE_CR, K_X86_INVLPG, K_X86_RDMSR, K_X86_WRMSR,
	K_RV_READ_CSR, K_RV_WRITE_CSR, K_RV_SET_CSR, K_RV_CLEAR_CSR, K_RV_SFENCE_VMA, K_RV_FENCE_I,
};
enum ir_memory_order {
	MO_RELAXED, MO_CONSUME, MO_ACQUIRE, MO_RELEASE, MO_ACQ_REL, MO_SEQ_CST,
};
static inline u32 ir_atomic_desc(u32 op, u32 size, u32 order)
{
	return op | size << 8 | order << 16;
}
ir_ref ir_atomic(struct ir *ir, ir_ref ctrl, ir_ref mem, u32 desc, ir_ref addr, ir_ref value, ir_ref expected);

ir_ref ir_asm(struct ir *ir, ir_ref ctrl, ir_ref mem, const struct ir_asm *as,
	      const ir_ref *args, u32 nargs);
/* Memory. */
ir_ref ir_initial_memory(struct ir *ir);
ir_ref ir_proj(struct ir *ir, ir_ref tuple, u32 index, struct ctype t);
ir_ref ir_slot(struct ir *ir, u32 size, u32 align);
ir_ref ir_global(struct ir *ir, u32 symbol);
/* A load of type `t`; returns the value (forwarded from a store when possible). */
ir_ref ir_load(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, struct ctype t);
/* A volatile load: returns the VLoad tuple (Proj 0: memory, Proj 1: value). */
ir_ref ir_load_volatile(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, struct ctype t);
/* Stores return the new memory state. */
ir_ref ir_store(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, ir_ref value, bool is_volatile);
ir_ref ir_copy(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref dst, ir_ref src, u32 size);
ir_ref ir_clear(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref dst, u32 size);
/* A call with signature `sig` (from ir_add_sig): returns the Call tuple (Proj 0: control, 1: memory, 2: result). */
ir_ref ir_call(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref callee, u32 sig, u32 nargs, const ir_ref *args);
/* Signatures: add the fields and arguments first (ir_add_field/ir_add_arg return their index). */
u32 ir_add_field(struct ir *ir, u32 offset, struct ctype type);
u32 ir_add_arg(struct ir *ir, struct ir_arg arg);
u32 ir_add_sig(struct ir *ir, struct ir_sig sig);
/* va_arg of an aggregate (`arg` in ir->args): copied to `dst`; returns the new memory state. */
ir_ref ir_va_arg_aggregate(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, ir_ref dst, u32 arg);
/* va_start: the variable arguments follow the `named` Params; returns the new memory state. */
ir_ref ir_va_start(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, u32 named);
/* va_arg of type `t`: returns the VaArg tuple (Proj 0: memory, Proj 1: value). */
ir_ref ir_va_arg(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, struct ctype t);
/* Allocate `size` bytes (an i64 value) on the stack: returns the Alloca tuple (Proj 0: memory, 1: address). */
ir_ref ir_alloca(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref size, u32 align);
/* Remember the stack position: returns the tuple (Proj 0: memory, 1: position). */
ir_ref ir_stack_save(struct ir *ir, ir_ref ctrl, ir_ref mem);
/* Free the allocations made since `position` was saved; returns the new memory state. */
ir_ref ir_stack_restore(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref position);
/* The address `addr` (and anything it is derived from) becomes visible to unknown code. */
void ir_escape(struct ir *ir, ir_ref addr);
/* May the memory operation `producer` (Store, Copy, Call...) write the `size` bytes at `addr`? */
bool ir_may_clobber(const struct ir *ir, ir_ref producer, ir_ref addr, u32 size);
/* The stack object `addr` is based on, or -1. */
i32 ir_slot_of(const struct ir *ir, ir_ref addr);
bool ir_address_constant(const struct ir *ir, ir_ref addr, u32 *symbol, i64 *offset);
/* Late memory optimizations (dead stores), run once the function is complete. */
void ir_optimize_memory(struct ir *ir);
bool ir_readonly_integer(const struct ir *ir);
void ir_hoist_calls(struct ir *ir);

ir_ref ir_if(struct ir *ir, ir_ref ctrl, ir_ref cond);
ir_ref ir_cproj(struct ir *ir, ir_ref if_node, u32 index);  /* 0 = true, 1 = false; a JumpTable's target */
/* A jump through a table of n entries (each a target number below ntargets) on `index`; the targets are its CProjs. */
ir_ref ir_jumptable(struct ir *ir, ir_ref ctrl, ir_ref index, u32 n, const u32 *entries, u32 ntargets);
/* Inputs may be IR_NONE placeholders, filled later with ir_set_input(). */
ir_ref ir_region(struct ir *ir, u32 n, const ir_ref *ctrls);
ir_ref ir_loop(struct ir *ir, ir_ref entry);
ir_ref ir_phi(struct ir *ir, ir_ref region, struct ctype t, u32 n, const ir_ref *values);
void ir_set_input(struct ir *ir, ir_ref r, u32 i, ir_ref def);
/* Append an input (possibly an IR_NONE placeholder) to a Region or Phi. */
void ir_add_input(struct ir *ir, ir_ref r, ir_ref def);
/* Remove the (dead) control input `i` of a Region, and the matching input of its Phis. */
void ir_region_remove_input(struct ir *ir, ir_ref region, u32 i);
/* If `phi` merges a single value (ignoring itself), replace it by that value. */
ir_ref ir_phi_simplify(struct ir *ir, ir_ref phi);

/*
 * Inlining: a finished function's graph saved compactly (NULL if it
 * cannot be inlined: variadic, alloca, too big), and instantiated at a
 * call: its Start is `ctrl`/`mem`, its Params the arguments; returns
 * whether it was, with the control, memory and result after it
 * (*value IR_NONE for void; *ctrl IR_NONE if it never returns).
 */
struct ir_saved;
struct ir_saved *ir_save(const struct ir *ir, u32 max_nodes);
void ir_saved_free(struct ir_saved *s);
u32 ir_saved_size(const struct ir_saved *s);
/* Usable by other translation units (no symbol of internal linkage)? */
bool ir_saved_exportable(const struct ir_saved *s);
/* A saved graph as bytes (for the build cache, for other threads), and back (NULL if malformed). */
void ir_saved_serialize(const struct ir_saved *s, u8 **data, usize *size);
struct ir_saved *ir_saved_deserialize(const u8 *data, usize size, usize *used);
bool ir_inline(struct ir *ir, const struct ir_saved *s, ir_ref ctrl, ir_ref mem, u32 nargs, const ir_ref *args,
	       ir_ref *out_ctrl, ir_ref *out_mem, ir_ref *out_value);

/* Delete control not reachable from Start (and the Phis and values only it used). */
void ir_prune_unreachable(struct ir *ir);

/* Delete values nothing observable depends on (incl. dead cycles through Phis). */
void ir_remove_dead(struct ir *ir);
/* Free what the IR keeps per thread (the long double constants): at the end of a thread that compiled. */
void ir_thread_cleanup(void);
/* Induction variables: widened counters, multiplications made additions (end of each function). */
void ir_strength_reduce(struct ir *ir);

/* Remove merges of a single path and empty if/else diamonds. */
void ir_simplify_control(struct ir *ir);
/* Jump threading: an If on a Phi of constants and values sends the constant paths straight to their side. */
void ir_thread_jumps(struct ir *ir);

/* Replace every use of `old` by `replacement`, re-optimize the users, delete `old`. */
void ir_subsume(struct ir *ir, ir_ref old, ir_ref replacement);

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
