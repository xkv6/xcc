#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cg.h"
#include "inlineasm.h"

/*
 * x86-64, System V ABI (Linux).
 *
 * Registers: 1..16 are rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15
 * (hardware number + 1), 17..32 are xmm0..xmm15. The frame always has a
 * frame pointer (rbp); rsp and rbp are not allocated.
 */

enum {
	RAX = 1, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15,
	XMM0, XMM1, XMM2, XMM3, XMM4, XMM5, XMM6, XMM7, XMM8, XMM9, XMM10, XMM11, XMM12, XMM13, XMM14, XMM15,
};

#define BIT(r) (1ull << (r))
#define GPRS (BIT(RAX) | BIT(RCX) | BIT(RDX) | BIT(RBX) | BIT(RSI) | BIT(RDI) | BIT(R8) | BIT(R9) | BIT(R10) | BIT(R11) \
	      | BIT(R12) | BIT(R13) | BIT(R14) | BIT(R15))
#define XMMS (0xffffull << XMM0)
#define CALLER_SAVED (BIT(RAX) | BIT(RCX) | BIT(RDX) | BIT(RSI) | BIT(RDI) | BIT(R8) | BIT(R9) | BIT(R10) | BIT(R11) | XMMS)

static const char *const reg_names[] = {
	"-", "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
	"xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
	"xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
};

static const u32 int_args[6] = { RDI, RSI, RDX, RCX, R8, R9 };

/* Condition codes (the low nibble of Jcc/SETcc/CMOVcc). */
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };

enum {
	X_MOV = MOP_TARGET, /* o0 = o1 (any combination the hardware has; sizes from the operands) */
	X_MOVZX,     /* o0 = zero-extended o1 (o1.size 1 or 2) */
	X_MOVSX,     /* o0 = sign-extended o1 (o1.size 1, 2 or 4) */
	X_LEA,       /* o0 = address of o1 */
	X_ADD, X_SUB, X_AND, X_OR, X_XOR, X_IMUL, /* tied: o0 = o1 op o2 */
	X_IMUL3,     /* o0 = o1 * imm (o2) */
	X_NEG, X_NOT, /* tied: o0 = op o1 */
	X_SHL, X_SAR, X_SHR, /* tied: o0 = o1 shifted by o2 (imm, or rcx) */
	X_CMP,       /* flags = o0 - o1 */
	X_TEST,      /* flags = o0 & o1 */
	X_SETCC,     /* o0 (byte) = cc */
	X_CMOV,      /* tied: o0 = cc ? o2 : o1 */
	X_JCC,       /* if cc: to block o0 */
	X_JMP,       /* to block o0 */
	X_CALL,      /* o0: callee (SYM or REG); then uses (arguments), defs (results) */
	X_RET,       /* uses: the returned registers */
	X_DIV,       /* o0 = quotient (rax), o1 = remainder (rdx), o2 = dividend (rax), o3 = divisor; cc: 1 signed */
	X_FADD, X_FSUB, X_FMUL, X_FDIV, /* tied, scalar float (size 4/8) */
	X_UCOMI,     /* flags = compare o0, o1 (floats) */
	X_FXOR,      /* tied: o0 = o1 ^ o2 (xorps/xorpd) */
	X_FZERO,     /* o0 = +0.0 */
	X_CVTI2F,    /* o0 (float, size) = o1 (integer, o1.size 4/8) */
	X_CVTF2I,    /* o0 (integer, size 4/8) = truncated o1 (float) */
	X_CVTF2F,    /* o0 = o1 to the other precision */
	X_U2F,       /* o0 (float) = o1 (u64); o2: scratch gpr (early) */
	X_F2U,       /* o0 (u64) = o1 (float); o2: scratch float (early) */
	X_REPMOVSB,  /* rdi, rsi, rcx (uses, clobbered) */
	X_REPSTOSB,  /* rdi, rax, rcx (uses, clobbered) */
	X_ALLOCA,    /* o0 = new block of o1 bytes (rounded) below the stack pointer */
	X_TLSADD,    /* tied: o0 = o1 + fs:0 */
	X_VAARG,     /* o0 = address of the next argument of va_list o1; o2: scratch; cc: 0 integer, 1 float */
	X_VAAGG,     /* copy an aggregate argument of va_list o0 to o1; o2, o3: scratch; imm in o4: layout */
	X_VASTART,   /* va_list o0 starts (imm o1: gp offset, o2: fp offset, o3: named stack bytes) */
	X_XCHG,      /* swap o0, o1 (registers) */
	X_X87,       /* long double operation cc (X87_*); the last operand: a 16-byte scratch slot */
	X_FSQRT,     /* o0 = square root of o1 (float, size 4/8) */
	X_JTAB,      /* jump to block o[3 + o0] (o0: index, u64 below the count); o1, o2: scratch; a table in .rodata */
	X_BSF, X_BSR, X_POPCNT, /* o0 = bit index / count of o1 (bsf, bsr: undefined for 0) */
	X_BSWAP,     /* tied: o0 = o1 with its bytes reversed (size 4/8) */
	X_UD2,       /* trap */
	X_MULHI,     /* high half of an unsigned product, rdx:rax = rax * o2 */
	X_SPLAT,     /* broadcast a scalar double to both lanes */
	X_ATOMIC,    /* atomic load, store, RMW, compare exchange or fence */
	X_KERNEL,    /* ordered target instruction or short sequence */
	X_COUNT,
};

static const char *const op_names[] = {
	"mov", "movzx", "movsx", "lea", "add", "sub", "and", "or", "xor", "imul", "imul3", "neg", "not",
	"shl", "sar", "shr", "cmp", "test", "setcc", "cmov", "jcc", "jmp", "call", "ret", "div",
	"fadd", "fsub", "fmul", "fdiv", "ucomi", "fxor", "fzero", "cvti2f", "cvtf2i", "cvtf2f", "u2f", "f2u",
	"rep movsb", "rep stosb", "alloca", "tlsadd", "vaarg", "vaagg", "vastart", "xchg", "x87", "fsqrt", "jtab",
	"bsf", "bsr", "popcnt", "bswap", "ud2", "mulhi", "splat", "atomic", "kernel",
};

/*
 * long double (x87 extended precision) values live in xmm registers as
 * their 16 bytes in memory, so the register allocator treats them like
 * other floats (moves, spills, Phis: whole registers). Each operation is
 * one X_X87 instruction, expanded by the encoder: through the scratch slot
 * onto the x87 stack, computed there, and back. The x87 stack is empty
 * between instructions, except that X87_RET leaves the result in st0 for
 * the return just after it, and a call returning one leaves it there for
 * the X87_POP just after it.
 */
enum {
	X87_ADD, X87_SUB, X87_MUL, X87_DIV, /* o0 = o1 op o2 */
	X87_NEG,     /* o0 = -o1 */
	X87_CMP,     /* flags = compare o0, o1 (like ucomis) */
	X87_LOAD,    /* o0 = memory o1 (10 bytes) */
	X87_STORE,   /* memory o0 (10 bytes) = o1 */
	X87_FROMI,   /* o0 = signed integer o1 (size 4/8) */
	X87_FROMU,   /* o0 = u64 o1 */
	X87_TOI,     /* o0 (integer, size 4/8) = truncated o1 */
	X87_TOU,     /* o0 (u64) = truncated o1 */
	X87_FROMF,   /* o0 = float o1 (size 4/8) */
	X87_TOF,     /* o0 (float, size 4/8) = rounded o1 */
	X87_RET,     /* st0 = o0 (the return follows) */
	X87_POP,     /* o0 = st0 (just after a call) */
};

static const char *x86_op_name(u16 op)
{
	return op >= MOP_TARGET && op < X_COUNT ? op_names[op - MOP_TARGET] : "?";
}

/* ---------------------------------------------------------------- */
/* System V classification                                          */
/* ---------------------------------------------------------------- */

enum { CL_NONE, CL_INT, CL_SSE, CL_MEM, CL_X87, CL_X87UP };

/* The merge of two classes of one eightbyte (ABI 3.2.3, step 4). */
static u8 merge_class(u8 a, u8 b)
{
	if (a == b)
		return a;
	if (a == CL_NONE)
		return b;
	if (b == CL_NONE)
		return a;
	if (a == CL_MEM || b == CL_MEM)
		return CL_MEM;
	if (a == CL_INT || b == CL_INT)
		return CL_INT;
	if (a == CL_X87 || a == CL_X87UP || b == CL_X87 || b == CL_X87UP)
		return CL_MEM;
	return CL_SSE;
}

/* How an argument or result is passed: in registers by eightbyte, or in memory. */
struct abi_class {
	u8 n;          /* eightbytes (0: memory, or nothing) */
	u8 cls[2];
	bool memory;
	bool x87;      /* long double (or a struct of one): a result in st0, an argument in memory */
	u8 nint, nsse;
};

static bool is_f80(struct ctype t)
{
	return t.kind == IRT_FLOAT && t.bits == 80;
}

static struct abi_class classify(const struct ir *ir, const struct ir_arg *a)
{
	struct abi_class c = { 0 };
	if (a->kind == IR_PASS_VOID)
		return c;
	if (a->kind == IR_PASS_SCALAR && is_f80(a->type)) {
		c.x87 = true;
		return c;
	}
	if (a->kind == IR_PASS_SCALAR) {
		c.n = 1;
		c.cls[0] = a->type.kind == IRT_FLOAT ? CL_SSE : CL_INT;
	} else {
		if (a->size > 16 || (a->size && !a->nfields)) {
			c.memory = true;
			return c;
		}
		if (!a->size)
			return c; /* an empty struct: nothing is passed */
		c.n = (u8)((a->size + 7) / 8);
		for (u32 i = 0; i < a->nfields; i++) {
			const struct ir_field *f = &ir->fields[a->fields + i];
			bool ld = is_f80(f->type);
			u32 fs = ld ? 16 : f->type.bits / 8;
			if (fs && f->offset % fs) {
				c.memory = true; /* unaligned (packed): in memory */
				c.n = 0;
				return c;
			}
			u32 e = f->offset / 8;
			if (ld) {
				/* (a long double fills both eightbytes: X87, X87UP) */
				c.cls[0] = merge_class(c.cls[0], CL_X87);
				c.cls[1] = merge_class(c.cls[1], CL_X87UP);
			} else if (e < 2) {
				c.cls[e] = merge_class(c.cls[e], f->type.kind == IRT_FLOAT ? CL_SSE : CL_INT);
			}
		}
		/* step 5: the post-merger cleanup */
		if (c.n == 2 && c.cls[0] == CL_X87 && c.cls[1] == CL_X87UP) {
			c.n = 0; /* only long doubles: a result in st0, an argument in memory */
			c.x87 = true;
			return c;
		}
		for (u32 e = 0; e < c.n; e++) {
			if (c.cls[e] == CL_MEM || c.cls[e] == CL_X87 || c.cls[e] == CL_X87UP) {
				c.memory = true;
				c.n = 0;
				return c;
			}
		}
		for (u32 e = 0; e < c.n; e++)
			if (c.cls[e] == CL_NONE)
				c.cls[e] = CL_SSE; /* padding only: any class (GCC: SSE for all-padding) */
	}
	for (u32 e = 0; e < c.n; e++) {
		if (c.cls[e] == CL_INT)
			c.nint++;
		else
			c.nsse++;
	}
	return c;
}

/* Where each argument goes: registers, or the stack (offset). */
struct arg_loc {
	struct abi_class c;
	u32 regs[2];         /* per eightbyte */
	bool on_stack;
	u32 stack_offset;
};

/* Assign the arguments of `sig` (with the hidden sret pointer first if `sret_in_reg`). Returns stack bytes. */
static u32 assign_args(const struct ir *ir, const struct ir_sig *sig, bool sret_reg, struct arg_loc *loc, u32 *ngp, u32 *nsse)
{
	u32 gp = sret_reg ? 1 : 0, sse = 0, stack = 0;
	for (u32 i = 0; i < sig->nparams; i++) {
		const struct ir_arg *a = &ir->args[sig->params + i];
		struct arg_loc *l = &loc[i];
		memset(l, 0, sizeof(*l));
		l->c = classify(ir, a);
		if (l->c.x87) {
			l->c.x87 = false; /* (an argument: in memory) */
			l->c.memory = true;
		}
		if (!l->c.memory && l->c.n && gp + l->c.nint <= 6 && sse + l->c.nsse <= 8) {
			for (u32 e = 0; e < l->c.n; e++)
				l->regs[e] = l->c.cls[e] == CL_INT ? int_args[gp++] : XMM0 + sse++;
			continue;
		}
		if (!l->c.memory && !l->c.n)
			continue; /* nothing to pass */
		/* On the stack: in order, each at least eightbyte aligned. */
		bool ld = a->kind == IR_PASS_SCALAR && is_f80(a->type);
		u32 size = ld ? 16 : a->kind == IR_PASS_SCALAR ? 8 : (a->size + 7) / 8 * 8;
		u32 align = ld ? 16 : a->kind == IR_PASS_AGGREGATE && a->align > 8 ? a->align : 8;
		stack = (stack + align - 1) / align * align;
		l->on_stack = true;
		l->stack_offset = stack;
		stack += size;
	}
	*ngp = gp;
	*nsse = sse;
	return stack; /* (the caller keeps rsp 16-aligned: its area is rounded up) */
}

/* How a result comes back: registers (rax/rdx, xmm0/xmm1 by class), or memory (sret). */
static void result_regs(const struct abi_class *c, u32 regs[2])
{
	u32 gi = 0, si = 0;
	static const u32 ints[2] = { RAX, RDX }, sses[2] = { XMM0, XMM1 };
	for (u32 e = 0; e < c->n; e++)
		regs[e] = c->cls[e] == CL_INT ? ints[gi++] : sses[si++];
}

/* ---------------------------------------------------------------- */
/* Instruction selection                                            */
/* ---------------------------------------------------------------- */

struct xs {
	struct cg *g;
	const struct ir *ir;
	u32 b;                 /* current block */
	bool pushes_flags;     /* pushfq or popfq may touch below rsp */
	u32 incoming;          /* frame slot standing for the caller's stack arguments ([rbp + 16]) */
	u32 save_area;         /* variadic: the register save area slot, + 1 */
	u32 named_gp, named_sse, named_stack;
	u32 sret_slot;         /* struct result in registers: the callee's own copy, + 1 */
	u32 x87_slot;          /* the scratch slot of X_X87, + 1 */
	u32 *aligned;          /* per IR slot aligned beyond 16 bytes: the register with its address */
	u32 *splats;            /* shared broadcast in the scalar definition block */
	ir_ref *pairs;         /* vector stores: first store in each pair, by node */
	u8 *folded;            /* per IR node: a load folded into its user's memory operand */
	u32 *pos;              /* per IR node: its position in its block's schedule */
	struct abi_class ret;
};

static struct xs *X(struct cg *g)
{
	return g->target_state;
}

static u8 op(const struct ir *ir, ir_ref r)
{
	return ir_node(ir, r)->op;
}

static bool is_mem_like(u8 o)
{
	switch (o) {
	case NODE_ASM: case NODE_ATOMIC: case NODE_LOAD: case NODE_VLOAD: case NODE_STORE: case NODE_COPY: case NODE_CLEAR: case NODE_CALL:
	case NODE_VASTART: case NODE_VAARG: case NODE_ALLOCA: case NODE_STACKSAVE: case NODE_STACKRESTORE:
		return true;
	default:
		return false;
	}
}

static u8 cls_of(struct ctype t)
{
	return t.kind == IRT_FLOAT ? RC_FLOAT : RC_INT;
}

/* Register width of a value of type t: 4 for up to 32-bit integers (upper bits undefined), 8 otherwise. */
static u8 width(struct ctype t)
{
	if (t.kind == IRT_FLOAT)
		return t.bits == 80 ? 16 : (u8)(t.bits / 8);
	return t.bits > 32 ? 8 : 4;
}

static struct minst *emit(struct xs *x, u16 opc, u16 n)
{
	return cg_emit(x->g, x->b, opc, n);
}

static u32 newv(struct xs *x, struct ctype t)
{
	return cg_vreg(x->g, cls_of(t), width(t));
}

static u32 newi(struct xs *x, u8 size)
{
	return cg_vreg(x->g, RC_INT, size);
}

/* A register fixed to physical register `r`. */
static u32 fixedv(struct xs *x, u32 r, u8 size)
{
	u32 v = cg_vreg(x->g, r >= XMM0 ? RC_FLOAT : RC_INT, size);
	cg_v(x->g, v)->allowed = BIT(r);
	cg_v(x->g, v)->no_spill = true;
	return v;
}

/* A long double operation with n operands (the scratch slot is added). */
static struct minst *x87(struct xs *x, u8 sub, u16 n)
{
	if (!x->x87_slot)
		x->x87_slot = cg_slot(x->g, 16, 16) + 1;
	struct minst *m = emit(x, X_X87, (u16)(n + 1));
	m->cc = sub;
	m->o[n] = (struct mop) { .kind = MO_MEM, .slot = x->x87_slot, .size = 16 };
	return m;
}

static void mov(struct xs *x, struct mop d, struct mop s)
{
	/* a plain copy between virtual registers: generic, so the allocator can coalesce it */
	bool copy = d.kind == MO_REG && s.kind == MO_REG && d.reg >= VREG0 && s.reg >= VREG0 && d.size == s.size
		    && cg_v(x->g, d.reg)->size == d.size && cg_v(x->g, s.reg)->size == s.size
		    && cg_v(x->g, d.reg)->cls == cg_v(x->g, s.reg)->cls;
	struct minst *m = emit(x, copy ? MOP_COPY : X_MOV, 2);
	m->o[0] = d;
	m->o[1] = s;
}

static u32 obj_sym_of(struct xs *x, u32 ir_sym)
{
	const struct ir_symbol *s = &x->ir->symbols[ir_sym];
	u32 o = obj_symbol(x->g->obj, s->name, s->length);
	if (s->is_thread_local && x->g->obj->syms[o].section == SEC_UNDEF)
		x->g->obj->syms[o].type = OBJ_TLS;
	return o;
}

static bool fits32(i64 v)
{
	return v >= INT32_MIN && v <= INT32_MAX;
}

static u32 value(struct xs *x, ir_ref r);

/* The register a value is defined in (created on first mention: Phi inputs come before their definition). */
static u32 vreg_of(struct xs *x, ir_ref r)
{
	struct cg *g = x->g;
	if (!g->vreg_of[r])
		g->vreg_of[r] = newv(x, ir_type(x->ir, r));
	return g->vreg_of[r];
}

/* The address of a global into a new register. */
static u32 global_address(struct xs *x, u32 ir_sym)
{
	const struct ir_symbol *s = &x->ir->symbols[ir_sym];
	u32 sym = obj_sym_of(x, ir_sym) + 1;
	u32 v = newi(x, 8);
	if (s->is_thread_local) {
		/* initial-exec TLS: the offset from the GOT, plus the thread pointer */
		mov(x, mreg(v, 8, OF_DEF), (struct mop) { .kind = MO_MEM, .sym = sym, .size = 8, .flags = OF_TLS });
		u32 w = newi(x, 8);
		struct minst *m = emit(x, X_TLSADD, 2);
		m->flags = MF_TIED;
		m->o[0] = mreg(w, 8, OF_DEF);
		m->o[1] = mreg(v, 8, OF_USE);
		return w;
	}
	if (s->is_static) {
		struct minst *m = emit(x, X_LEA, 2);
		m->o[0] = mreg(v, 8, OF_DEF);
		m->o[1] = (struct mop) { .kind = MO_MEM, .sym = sym };
	} else {
		/* through the GOT (the linker turns it into a lea when the symbol is local) */
		mov(x, mreg(v, 8, OF_DEF), (struct mop) { .kind = MO_MEM, .sym = sym, .size = 8, .flags = OF_GOT });
	}
	return v;
}

static u32 frame_slot(struct xs *x, ir_ref slot_node)
{
	struct cg *g = x->g;
	u32 s = (u32)ir_node(x->ir, slot_node)->u.value;
	if (!g->ir_slot[s]) {
		const struct ir_slot *is = &x->ir->slots[s];
		/* (the frame is 16-aligned: more is an aligned place in a bigger slot, see entry) */
		g->ir_slot[s] = (is->align > 16 ? cg_slot(g, is->size + is->align - 16, 16) : cg_slot(g, is->size, is->align)) + 1;
	}
	return g->ir_slot[s];
}

/* A slot aligned beyond the frame's 16 bytes: addressed through a register. */
static bool over_aligned(struct xs *x, ir_ref slot_node)
{
	return x->ir->slots[ir_node(x->ir, slot_node)->u.value].align > 16;
}

/* Materialize a constant of type t. */
static u32 constant(struct xs *x, struct ctype t, i64 v)
{
	u32 r = newv(x, t);
	if (t.kind == IRT_FLOAT) {
		if (v == 0 && !(t.bits == 64 && v)) {
			struct minst *m = emit(x, X_FZERO, 1);
			m->o[0] = mreg(r, width(t), OF_DEF);
			return r;
		}
		u8 bytes[16] = { 0 };
		u32 size = width(t);
		ir_float_bytes(t, v, bytes);
		u64 off = cg_rodata(x->g, bytes, size, size);
		mov(x, mreg(r, (u8)size, OF_DEF), (struct mop) { .kind = MO_MEM, .sym = obj_section_symbol(x->g->obj, SEC_RODATA) + 1,
								    .imm = (i64)off, .size = (u8)size });
		return r;
	}
	mov(x, mreg(r, width(t), OF_DEF), mimm(v, width(t)));
	return r;
}

/* The value of node r in a register (materialized if it is a constant, an address...). */
static u32 value(struct xs *x, ir_ref r)
{
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, r);
	switch (n->op) {
	case NODE_CONST:
		if (n->type.kind == IRT_FLOAT && x->g->value_use[r] && x->g->block_of[r] != UINT32_MAX)
			return vreg_of(x, r); /* (scheduled: computed in its block) */
		return constant(x, n->type, n->u.value);
	case NODE_SLOT: {
		if (over_aligned(x, r))
			return x->aligned[n->u.value];
		u32 v = newi(x, 8);
		struct minst *m = emit(x, X_LEA, 2);
		m->o[0] = mreg(v, 8, OF_DEF);
		m->o[1] = (struct mop) { .kind = MO_MEM, .slot = frame_slot(x, r) };
		return v;
	}
	case NODE_GLOBAL:
		if (x->g->value_use[r] && x->g->block_of[r] != UINT32_MAX)
			return vreg_of(x, r);
		return global_address(x, (u32)n->u.value);
	default:
		return vreg_of(x, r);
	}
}

/* An operand: an immediate if the constant fits (integers), else a register. */
static struct mop operand(struct xs *x, ir_ref r)
{
	const struct ir_node *n = ir_node(x->ir, r);
	if (n->op == NODE_CONST && n->type.kind == IRT_INT && fits32(n->u.value))
		return mimm(n->u.value, width(n->type));
	return mreg(value(x, r), width(n->type), OF_USE);
}

/* ---- addresses ---- */

struct addr_term {
	ir_ref node;
	u32 scale;
};

struct addr {
	struct addr_term t[4];
	u32 n;
	i64 disp;
	u32 slot;     /* frame slot + 1 */
	u32 sym;      /* IR symbol + 1 (static, not TLS: rip-relative) */
	ir_ref sym_node; /* its Global node */
	bool ok;
};

static bool scaled(const struct ir *ir, ir_ref r, ir_ref *base, u32 *scale)
{
	const struct ir_node *n = ir_node(ir, r);
	if ((n->op != NODE_MUL && n->op != NODE_SHL) || n->type.bits != 64)
		return false;
	ir_ref c = n->u.in[1];
	if (!ir_is_const(ir, c))
		return false;
	i64 v = ir_node(ir, c)->u.value;
	if (n->op == NODE_SHL) {
		if (v < 1 || v > 3)
			return false;
		v = 1 << v;
	}
	if (v != 2 && v != 4 && v != 8)
		return false;
	*base = n->u.in[0];
	*scale = (u32)v;
	return true;
}

static void collect(struct xs *x, ir_ref r, struct addr *a, u32 depth)
{
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, r);
	if (n->op == NODE_ADD && n->type.bits == 64 && depth < 4) {
		collect(x, n->u.in[0], a, depth + 1);
		collect(x, n->u.in[1], a, depth + 1);
		return;
	}
	if (n->op == NODE_CONST && fits32(a->disp + n->u.value)) {
		a->disp += n->u.value;
		return;
	}
	if (n->op == NODE_SLOT && !a->slot && !a->sym && !over_aligned(x, r)) {
		a->slot = UINT32_MAX; /* resolved when used (the frame slot is created then) */
		a->t[3].node = r;
		return;
	}
	if (n->op == NODE_GLOBAL && !a->slot && !a->sym) {
		const struct ir_symbol *s = &ir->symbols[n->u.value];
		if (s->is_static && !s->is_thread_local) {
			a->sym = (u32)n->u.value + 1;
			a->sym_node = r;
			return;
		}
	}
	ir_ref base;
	u32 scale;
	if (a->n < 3 && scaled(ir, r, &base, &scale)) {
		a->t[a->n++] = (struct addr_term) { base, scale };
		return;
	}
	if (a->n < 3)
		a->t[a->n++] = (struct addr_term) { r, 1 };
	else
		a->ok = false;
}

static bool fold_shape(struct xs *x, ir_ref r, struct addr *a)
{
	memset(a, 0, sizeof(*a));
	a->ok = true;
	collect(x, r, a, 0);
	u32 scaled_terms = 0;
	for (u32 i = 0; i < a->n; i++)
		scaled_terms += a->t[i].scale != 1;
	if (!a->ok || scaled_terms > 1)
		return false;
	if (a->sym && a->n)
		return false; /* rip-relative: no registers (fold_address then keeps the rest in a base register) */
	if (a->slot && a->n > 1)
		return false; /* rbp is the base */
	if (a->n > 2)
		return false;
	if (a->n == 2 && a->t[0].scale != 1 && a->t[1].scale != 1)
		return false;
	return true;
}

/*
 * Can address r be folded into one memory operand? (Then its ADD nodes
 * need no register.) If the whole of it can't (a static symbol plus a
 * register: no rip-relative form), the constant offsets still fold:
 * [base + disp] with the base in a register, shared by all its fields.
 */
static bool fold_address(struct xs *x, ir_ref r, struct addr *a)
{
	if (fold_shape(x, r, a))
		return true;
	const struct ir *ir = x->ir;
	i64 disp = 0;
	ir_ref base = r;
	while (op(ir, base) == NODE_ADD && ir_type(ir, base).bits == 64 && ir_is_const(ir, ir_in(ir, base, 1))
			&& fits32(disp + ir_node(ir, ir_in(ir, base, 1))->u.value)) {
		disp += ir_node(ir, ir_in(ir, base, 1))->u.value;
		base = ir_in(ir, base, 0);
	}
	memset(a, 0, sizeof(*a));
	a->ok = true;
	a->disp = disp;
	/* base + scaled index: the base (any address arithmetic) in a register of its own */
	if (op(ir, base) == NODE_ADD && ir_type(ir, base).bits == 64 && ir_node(ir, base)->nout == 1) {
		/* (only if nothing else uses the sum: a shared base is better computed once) */
		ir_ref p = ir_in(ir, base, 0), q = ir_in(ir, base, 1), ib;
		u32 sc;
		if (scaled(ir, q, &ib, &sc) || scaled(ir, p, &ib, &sc)) {
			ir_ref other = scaled(ir, q, &ib, &sc) ? p : q;
			a->n = 2;
			a->t[0] = (struct addr_term) { other, 1 };
			a->t[1] = (struct addr_term) { ib, sc };
			return true;
		}
		a->n = 2;
		a->t[0] = (struct addr_term) { p, 1 };
		a->t[1] = (struct addr_term) { q, 1 };
		return true;
	}
	if (base == r)
		return false;
	a->n = 1;
	a->t[0] = (struct addr_term) { base, 1 };
	return true;
}

/* A memory operand for the address computed by node r (size: the access). */
static struct mop memory(struct xs *x, ir_ref r, u8 size)
{
	struct addr a;
	struct mop m = { .kind = MO_MEM, .size = size };
	if (!fold_address(x, r, &a)) {
		m.reg = value(x, r);
		return m;
	}
	m.imm = a.disp;
	if (a.slot)
		m.slot = frame_slot(x, a.t[3].node);
	if (a.sym)
		m.sym = obj_sym_of(x, a.sym - 1) + 1;
	for (u32 i = 0; i < a.n; i++) {
		u32 v = value(x, a.t[i].node);
		if (a.t[i].scale != 1 || (m.reg && !m.index) || m.slot) {
			m.index = v;
			m.scale = (u8)a.t[i].scale;
		} else {
			m.reg = v;
		}
	}
	if (m.index && !m.scale)
		m.scale = 1;
	return m;
}

/*
 * Which nodes need a value in a register: folded address arithmetic and
 * comparisons fused into branches do not. A worklist from what always
 * runs (memory operations, control, Phis): a node's inputs matter only
 * if the node itself is computed.
 */
static bool is_compare(u8 o)
{
	return o >= NODE_EQ && o <= NODE_FLE;
}

/* Is input i of node u (a memory operation) its address? */
static bool is_address_input(const struct ir *ir, ir_ref u, u32 i)
{
	switch (op(ir, u)) {
	case NODE_LOAD: case NODE_VLOAD: case NODE_STORE: case NODE_CLEAR:
		return i == 2;
	case NODE_COPY:
		return i == 2 || i == 3; /* (destination, source: both folded by memory()) */
	default:
		return false;
	}
}

struct work {
	ir_ref *v;
	u32 n;
};

static void need(struct xs *x, struct work *w, ir_ref r)
{
	if (!x->g->value_use[r]) {
		x->g->value_use[r] = 1;
		w->v[w->n++] = r;
	}
}

static void need_address(struct xs *x, struct work *w, ir_ref r)
{
	struct addr a;
	if (!fold_address(x, r, &a)) {
		need(x, w, r);
		return;
	}
	for (u32 i = 0; i < a.n; i++)
		need(x, w, a.t[i].node);
}

/* Only used by branches: each If compares again (no 0/1 value, nothing kept live). */
static bool only_branches(const struct ir *ir, ir_ref c)
{
	const struct ir_node *n = ir_node(ir, c);
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir_out(ir, c, k);
		if (u && op(ir, u) != NODE_IF)
			return false;
	}
	return true;
}

static bool is_int_compare(u8 o)
{
	return o == NODE_EQ || o == NODE_NE || o == NODE_SLT || o == NODE_SLE || o == NODE_ULT || o == NODE_ULE;
}

/*
 * Can `load` be read by its only user directly from memory (add r, [m];
 * cmp [m], imm)? Then it runs where the user is (`at`: the user, or the
 * If of a fused compare): same block, and nothing that writes memory
 * between the two.
 */
static bool foldable_load(struct xs *x, ir_ref load, ir_ref at, struct ctype t, bool narrow_ok)
{
	const struct ir *ir = x->ir;
	struct cg *g = x->g;
	const struct ir_node *l = ir_node(ir, load);
	if (l->op != NODE_LOAD || l->nout != 1 || !ctype_eq(l->type, t) || is_f80(t))
		return false;
	if (t.kind == IRT_INT ? (!narrow_ok && t.bits < 32) : t.kind != IRT_FLOAT)
		return false;
	u32 b = g->block_of[load];
	if (b == UINT32_MAX || b != g->block_of[at] || x->pos[load] >= x->pos[at])
		return false;
	for (u32 k = x->pos[load] + 1; k < x->pos[at]; k++) {
		u8 o = op(ir, g->sched[b][k]);
		if (is_mem_like(o) && o != NODE_LOAD)
			return false;
	}
	return true;
}

/* The input of user u that becomes a memory operand (or 0: none, else its index + 1). */
static u32 fold_choice(struct xs *x, ir_ref u, ir_ref at)
{
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, u);
	switch (n->op) {
	case NODE_ADD: case NODE_AND: case NODE_OR: case NODE_XOR: case NODE_MUL:
	case NODE_FADD: case NODE_FMUL:
		if (n->op == NODE_MUL && ir_is_const(ir, ir_in(ir, u, 1)))
			return 0; /* (imul3) */
		if (n->op == NODE_ADD && n->type.kind == IRT_INT) {
			struct addr a;
			if (fold_address(x, u, &a) && !a.sym && !a.slot && n->type.bits == 64)
				return 0; /* (a lea) */
		}
		if (foldable_load(x, ir_in(ir, u, 1), at, n->type, false))
			return 2;
		/* (the left operand only if the right one is not an immediate: x & 31 stays "and r, 31") */
		if (foldable_load(x, ir_in(ir, u, 0), at, n->type, false) && ir_in(ir, u, 0) != ir_in(ir, u, 1)
				&& !(ir_is_const(ir, ir_in(ir, u, 1)) && n->type.kind == IRT_INT))
			return 1;
		return 0;
	case NODE_SUB: case NODE_FSUB: case NODE_FDIV:
		return foldable_load(x, ir_in(ir, u, 1), at, n->type, false) && ir_in(ir, u, 0) != ir_in(ir, u, 1) ? 2 : 0;
	case NODE_ZEXT: case NODE_SEXT:
		return foldable_load(x, ir_in(ir, u, 0), at, ir_type(ir, ir_in(ir, u, 0)), true) ? 1 : 0;
	default:
		if (is_int_compare(n->op) && ir_in(ir, u, 0) != ir_in(ir, u, 1)) {
			struct ctype t = ir_type(ir, ir_in(ir, u, 0));
			if (foldable_load(x, ir_in(ir, u, 1), at, t, true))
				return 2;
			if (foldable_load(x, ir_in(ir, u, 0), at, t, true))
				return 1;
		}
		return 0;
	}
}

static void visit_inputs(struct xs *x, struct work *w, ir_ref u);

/* The inputs of u, with a load folded into it (`at`: where u is emitted). */
static void visit_folding(struct xs *x, struct work *w, ir_ref u, ir_ref at)
{
	const struct ir *ir = x->ir;
	u32 f = fold_choice(x, u, at);
	if (!f) {
		visit_inputs(x, w, u);
		return;
	}
	ir_ref load = ir_in(ir, u, f - 1);
	x->folded[load] = 1;
	need_address(x, w, ir_in(ir, load, 2));
	if (ir_node(ir, u)->nin > 1) {
		ir_ref other = ir_in(ir, u, 2 - f);
		need(x, w, other);
	}
}

static void visit_inputs(struct xs *x, struct work *w, ir_ref u)
{
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, u);
	u32 nin = n->op == NODE_PARAM || n->op == NODE_PROJ || n->op == NODE_CPROJ ? 1 : n->nin;
	for (u32 i = 0; i < nin; i++) {
		ir_ref in = ir_in(ir, u, i);
		if (!in || ir_type(ir, in).kind == IRT_CTRL || ir_type(ir, in).kind == IRT_MEM)
			continue;
		if (is_address_input(ir, u, i))
			need_address(x, w, in);
		else if (n->op == NODE_IF && is_compare(op(ir, in)) && only_branches(ir, in))
			/* fused into the branch: its operands are needed (a load only for a single branch, where it is) */
			ir_node(ir, in)->nout == 1 ? visit_folding(x, w, in, u) : visit_inputs(x, w, in);
		else
			need(x, w, in);
	}
}

/* Split off a constant displacement to compare addresses with the same SSA base. */
static ir_ref slp_base(const struct ir *ir, ir_ref addr, i64 *disp)
{
	*disp = 0;
	if (op(ir, addr) == NODE_ADD && ir_is_const(ir, ir_in(ir, addr, 1))) {
		*disp = ir_node(ir, ir_in(ir, addr, 1))->u.value;
		return ir_in(ir, addr, 0);
	}
	return addr;
}

static bool adjacent(const struct ir *ir, ir_ref a, ir_ref b)
{
	i64 da, db;
	return slp_base(ir, a, &da) == slp_base(ir, b, &db) && da <= INT64_MAX - 8 && db == da + 8;
}

/* Can the first store wait until the second? All intervening reads must
 * miss the bytes written by the first store, including partially overlapping reads. */
static bool slp_independent(struct xs *x, ir_ref first, ir_ref load)
{
	const struct ir *ir = x->ir;
	ir_ref addr = ir_in(ir, load, 2);
	u32 size = (ir_type(ir, load).bits + 7) / 8;
	i64 a, b;
	if (slp_base(ir, ir_in(ir, first, 2), &a) == slp_base(ir, addr, &b))
		return (u64)b - (u64)a >= 8 && (u64)a - (u64)b >= size;
	return !ir_may_clobber(ir, first, addr, size);
}

enum slp_action { SLP_CHECK, SLP_MARK, SLP_EMIT };

/* Pair equal-shaped expression trees. Leaves are adjacent unaligned loads
 * or a scalar broadcast. Only the marking pass requests scalar definitions. */
static u32 slp_pair(struct xs *x, ir_ref a, ir_ref b, ir_ref store, ir_ref first,
		    u32 depth, enum slp_action action, struct work *w)
{
	const struct ir *ir = x->ir;
	u8 opc = op(ir, a);
	if (a == b) {
		if (action == SLP_MARK)
			need(x, w, a);
		if (action != SLP_EMIT)
			return 1;
		if (x->splats[a])
			return x->splats[a];
		u32 src = value(x, a), dst = cg_vreg(x->g, RC_FLOAT, 16);
		u32 def = opc == NODE_PARAM ? 0 : x->g->block_of[a];
		struct minst *m;
		if (def < x->b) {
			struct mblock *mb = &x->g->blocks[def];
			u32 at = mb->ninsts;
			while (at && (mb->insts[at - 1].flags & MF_BRANCH))
				at--;
			m = cg_insert(x->g, def, at, X_SPLAT, 2);
		} else {
			m = emit(x, X_SPLAT, 2);
		}
		if (def <= x->b)
			x->splats[a] = dst;
		m->o[0] = mreg(dst, 16, OF_DEF);
		m->o[1] = mreg(src, 8, OF_USE);
		return dst;
	}
	if (!depth || opc != op(ir, b) || ir_node(ir, a)->nout != 1 || ir_node(ir, b)->nout != 1 ||
	    x->g->block_of[a] != x->g->block_of[store] || x->g->block_of[b] != x->g->block_of[store])
		return 0;
	if (opc == NODE_LOAD) {
		ir_ref addr = ir_in(ir, a, 2);
		if (!adjacent(ir, addr, ir_in(ir, b, 2)))
			return 0;
		u32 k = x->pos[a] < x->pos[b] ? x->pos[a] : x->pos[b];
		if (x->pos[store] - k > 64)
			return 0;
		for (; k < x->pos[store]; k++) {
			ir_ref r = x->g->sched[x->g->block_of[store]][k];
			if (is_mem_like(op(ir, r)) && op(ir, r) != NODE_LOAD && r != first)
				return 0;
		}
		if (action == SLP_MARK)
			need_address(x, w, addr);
		if (action != SLP_EMIT)
			return 1;
		u32 dst = cg_vreg(x->g, RC_FLOAT, 16);
		struct mop src = memory(x, addr, 16);
		mov(x, mreg(dst, 16, OF_DEF), src);
		return dst;
	}
	if (opc != NODE_FADD && opc != NODE_FMUL && opc != NODE_FSUB && opc != NODE_FDIV)
		return 0;
	ir_ref al = ir_in(ir, a, 0), ar = ir_in(ir, a, 1), bl = ir_in(ir, b, 0), br = ir_in(ir, b, 1);
	if ((opc == NODE_FADD || opc == NODE_FMUL) && (al == br || ar == bl || (op(ir, al) != op(ir, bl) && op(ir, al) == op(ir, br)))) {
		ir_ref tmp = bl;
		bl = br;
		br = tmp;
	}
	u32 lhs = slp_pair(x, al, bl, store, first, depth - 1, action, w);
	if (!lhs)
		return 0;
	u32 rhs = slp_pair(x, ar, br, store, first, depth - 1, action, w);
	if (!rhs || action != SLP_EMIT)
		return rhs;
	u32 dst = cg_vreg(x->g, RC_FLOAT, 16);
	struct minst *m = emit(x, opc == NODE_FADD ? X_FADD : opc == NODE_FMUL ? X_FMUL : opc == NODE_FSUB ? X_FSUB : X_FDIV, 3);
	m->flags = MF_TIED | ((opc == NODE_FADD || opc == NODE_FMUL) ? MF_COMMUTATIVE : 0);
	m->o[0] = mreg(dst, 16, OF_DEF);
	m->o[1] = mreg(lhs, 16, OF_USE);
	m->o[2] = mreg(rhs, 16, OF_USE);
	return dst;
}

static void find_store_pairs(struct xs *x)
{
	const struct ir *ir = x->ir;
	for (u32 b = 0; b < x->g->nblocks; b++) {
		ir_ref first = IR_NONE;
		for (u32 k = 0; k < x->g->nsched[b]; k++) {
			ir_ref r = x->g->sched[b][k];
			if (!is_mem_like(op(ir, r)))
				continue;
			if (op(ir, r) == NODE_LOAD) {
				if (first && !slp_independent(x, first, r))
					first = IR_NONE;
				continue;
			}
			if (op(ir, r) != NODE_STORE || (ir_node(ir, r)->flags & IRF_VOLATILE) ||
			    !ctype_eq(ir_type(ir, ir_in(ir, r, 3)), IR_F64)) {
				first = IR_NONE;
				continue;
			}
			if (first && ir_in(ir, r, 1) == first && adjacent(ir, ir_in(ir, first, 2), ir_in(ir, r, 2)) &&
			    slp_pair(x, ir_in(ir, first, 3), ir_in(ir, r, 3), r, first, 5, SLP_CHECK, NULL)) {
				if (!x->pairs) {
					x->splats = arena_alloc(&x->g->arena, ir->count * sizeof(u32), 8);
					memset(x->splats, 0, ir->count * sizeof(u32));
					x->pairs = arena_alloc(&x->g->arena, ir->count * sizeof(ir_ref), 8);
					memset(x->pairs, 0, ir->count * sizeof(ir_ref));
				}
				x->pairs[first] = first;
				x->pairs[r] = first;
				first = IR_NONE;
			} else {
				first = r;
			}
		}
	}
}

static void compute_value_uses(struct xs *x)
{
	struct cg *g = x->g;
	const struct ir *ir = x->ir;
	struct work w = { xmalloc((ir->count + 1) * sizeof(ir_ref)), 0 };
	x->folded = arena_alloc(&g->arena, ir->count + 1, 8);
	memset(x->folded, 0, ir->count + 1);
	x->pos = arena_alloc(&g->arena, (ir->count + 1) * sizeof(u32), 8);
	memset(x->pos, 0, (ir->count + 1) * sizeof(u32));
	for (u32 b = 0; b < g->nblocks; b++)
		for (u32 k = 0; k < g->nsched[b]; k++)
			x->pos[g->sched[b][k]] = k;
	find_store_pairs(x);
	for (u32 b = 0; b < g->nblocks; b++) {
		for (u32 k = 0; k < g->nsched[b]; k++) {
			ir_ref u = g->sched[b][k];
			u8 o = op(ir, u);
			if (x->pairs && x->pairs[u]) {
				ir_ref first = x->pairs[u];
				if (first != u) {
					need_address(x, &w, ir_in(ir, first, 2));
					slp_pair(x, ir_in(ir, first, 3), ir_in(ir, u, 3), u, first, 5, SLP_MARK, &w);
				}
				continue;
			}
			if (o == NODE_PHI || o == NODE_IF || o == NODE_JUMPTABLE || o == NODE_RETURN || is_mem_like(o))
				visit_inputs(x, &w, u);
		}
	}
	while (w.n) {
		ir_ref r = w.v[--w.n];
		visit_folding(x, &w, r, r);
		/* a value from a tuple: the tuple runs anyway */
	}
	free(w.v);
}

/* ---- the calling convention ---- */

static void entry(struct xs *x)
{
	struct cg *g = x->g;
	const struct ir *ir = x->ir;
	const struct ir_sig *sig = &ir->sigs[0];
	struct arg_loc loc[256];
	if (sig->nparams > 256) {
		fprintf(stderr, "xcc: error: too many parameters\n");
		exit(1);
	}
	x->ret = classify(ir, &sig->ret);
	bool sret_reg = sig->sret && x->ret.memory;
	u32 gp, sse;
	u32 stack = assign_args(ir, sig, sret_reg, loc, &gp, &sse);
	x->named_gp = gp;
	x->named_sse = sse;
	x->named_stack = stack;
	x->incoming = cg_slot(g, 0, 8) + 1;
	if (ir->is_variadic)
		x->save_area = cg_slot(g, 176, 16) + 1;

	/* Params by index (the IR's: the hidden result pointer first). */
	u32 nir = sig->nparams + (sig->sret ? 1 : 0);
	ir_ref params[260] = { 0 };
	for (ir_ref r = 1; r < ir->count; r++)
		if (op(ir, r) == NODE_PARAM && ir_node(ir, r)->u.in[1] < nir)
			params[ir_node(ir, r)->u.in[1]] = r;

	/* All register arguments at once, then into ordinary registers. */
	struct minst *pc;
	struct mop ops[40];
	u32 nops = 0;
	u32 fixed[260][2] = { { 0 } };
	if (sret_reg) {
		u32 f = fixedv(x, RDI, 8);
		ops[nops++] = mreg(f, 8, OF_DEF);
		ops[nops++] = mreg(RDI, 8, OF_USE);
		fixed[0][0] = f;
	}
	for (u32 i = 0; i < sig->nparams; i++) {
		const struct arg_loc *l = &loc[i];
		if (l->on_stack || !l->c.n)
			continue;
		for (u32 e = 0; e < l->c.n; e++) {
			u8 size = 8;
			u32 f = fixedv(x, l->regs[e], size);
			ops[nops++] = mreg(f, size, OF_DEF);
			ops[nops++] = mreg(l->regs[e], size, OF_USE);
			fixed[i + (sig->sret ? 1 : 0)][e] = f;
		}
	}
	/* the parallel copy from the incoming registers (physical sources) */
	if (nops) {
		pc = emit(x, MOP_PCOPY, (u16)nops);
		memcpy(pc->o, ops, nops * sizeof(*ops));
	}

	/* the hidden result pointer */
	if (sig->sret) {
		u32 v = 0;
		if (sret_reg) {
			v = newi(x, 8);
			mov(x, mreg(v, 8, OF_DEF), mreg(fixed[0][0], 8, OF_USE));
		} else {
			/* returned in registers: the function builds it in its own copy */
			x->sret_slot = cg_slot(g, (sig->ret.size + 15) / 16 * 16, sig->ret.align > 8 ? sig->ret.align : 8) + 1;
			v = newi(x, 8);
			struct minst *m = emit(x, X_LEA, 2);
			m->o[0] = mreg(v, 8, OF_DEF);
			m->o[1] = (struct mop) { .kind = MO_MEM, .slot = x->sret_slot };
		}
		if (params[0])
			g->vreg_of[params[0]] = v;
	}
	for (u32 i = 0; i < sig->nparams; i++) {
		const struct arg_loc *l = &loc[i];
		const struct ir_arg *a = &ir->args[sig->params + i];
		ir_ref p = params[i + (sig->sret ? 1 : 0)];
		u32 idx = i + (sig->sret ? 1 : 0);
		if (a->kind == IR_PASS_SCALAR) {
			u32 v = newv(x, a->type);
			if (l->on_stack)
				mov(x, mreg(v, width(a->type), OF_DEF), (struct mop) { .kind = MO_MEM, .slot = x->incoming,
										       .imm = l->stack_offset, .size = width(a->type) });
			else
				mov(x, mreg(v, width(a->type), OF_DEF), mreg(fixed[idx][0], width(a->type), OF_USE));
			if (p)
				g->vreg_of[p] = v;
			continue;
		}
		/* an aggregate: its address (in the caller's area, or a copy of the registers) */
		u32 v = newi(x, 8);
		if (l->on_stack || l->c.memory || !l->c.n) {
			struct minst *m = emit(x, X_LEA, 2);
			m->o[0] = mreg(v, 8, OF_DEF);
			m->o[1] = (struct mop) { .kind = MO_MEM, .slot = x->incoming, .imm = l->stack_offset };
		} else {
			u32 s = cg_slot(g, 16, a->align > 8 ? a->align : 8) + 1;
			for (u32 e = 0; e < l->c.n; e++) {
				u8 size = l->c.cls[e] == CL_SSE && a->size - 8 * e <= 4 ? 4 : 8;
				mov(x, (struct mop) { .kind = MO_MEM, .slot = s, .imm = 8 * e, .size = size }, mreg(fixed[idx][e], size, OF_USE));
			}
			struct minst *m = emit(x, X_LEA, 2);
			m->o[0] = mreg(v, 8, OF_DEF);
			m->o[1] = (struct mop) { .kind = MO_MEM, .slot = s };
		}
		if (p)
			g->vreg_of[p] = v;
	}

	/* Slots aligned beyond 16 bytes: their address, rounded up once (the entry dominates every use). */
	x->aligned = arena_alloc(&g->arena, (ir->nslots + 1) * sizeof(u32), 8);
	memset(x->aligned, 0, (ir->nslots + 1) * sizeof(u32));
	for (ir_ref r = 1; r < ir->count; r++) {
		if (op(ir, r) != NODE_SLOT || !over_aligned(x, r) || x->aligned[ir_node(ir, r)->u.value])
			continue;
		u32 align = ir->slots[ir_node(ir, r)->u.value].align;
		u32 a = newi(x, 8), b = newi(x, 8), c = newi(x, 8);
		struct minst *m = emit(x, X_LEA, 2);
		m->o[0] = mreg(a, 8, OF_DEF);
		m->o[1] = (struct mop) { .kind = MO_MEM, .slot = frame_slot(x, r) };
		m = emit(x, X_ADD, 3);
		m->flags = MF_TIED;
		m->o[0] = mreg(b, 8, OF_DEF);
		m->o[1] = mreg(a, 8, OF_USE);
		m->o[2] = mimm(align - 1, 8);
		m = emit(x, X_AND, 3);
		m->flags = MF_TIED;
		m->o[0] = mreg(c, 8, OF_DEF);
		m->o[1] = mreg(b, 8, OF_USE);
		m->o[2] = mimm(-(i64)align, 8);
		x->aligned[ir_node(ir, r)->u.value] = c;
	}
}

/* A memory copy of `size` bytes (inline; long ones with rep movsb). */
static void copy_bytes(struct xs *x, struct mop dst, struct mop src, u32 size)
{
	if (size > 64) {
		u32 d = fixedv(x, RDI, 8), s = fixedv(x, RSI, 8), c = fixedv(x, RCX, 8);
		struct minst *l = emit(x, X_LEA, 2);
		l->o[0] = mreg(d, 8, OF_DEF);
		l->o[1] = dst;
		l = emit(x, X_LEA, 2);
		l->o[0] = mreg(s, 8, OF_DEF);
		l->o[1] = src;
		mov(x, mreg(c, 8, OF_DEF), mimm(size, 8));
		struct minst *m = emit(x, X_REPMOVSB, 3);
		m->o[0] = mreg(d, 8, OF_USE);
		m->o[1] = mreg(s, 8, OF_USE);
		m->o[2] = mreg(c, 8, OF_USE);
		m->clobbers = BIT(RDI) | BIT(RSI) | BIT(RCX);
		return;
	}
	for (u32 at = 0; at < size;) {
		u8 n = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
		u32 t = newi(x, n == 8 ? 8 : 4);
		struct mop s = src, d = dst;
		s.imm += at;
		s.size = n;
		d.imm += at;
		d.size = n;
		if (n < 4) {
			struct minst *m = emit(x, X_MOVZX, 2);
			m->o[0] = mreg(t, 4, OF_DEF);
			m->o[1] = s;
		} else {
			mov(x, mreg(t, n, OF_DEF), s);
		}
		mov(x, d, mreg(t, n, OF_USE));
		at += n;
	}
}

static void clear_bytes(struct xs *x, struct mop dst, u32 size)
{
	if (size > 64) {
		u32 d = fixedv(x, RDI, 8), a = fixedv(x, RAX, 8), c = fixedv(x, RCX, 8);
		struct minst *l = emit(x, X_LEA, 2);
		l->o[0] = mreg(d, 8, OF_DEF);
		l->o[1] = dst;
		mov(x, mreg(a, 4, OF_DEF), mimm(0, 4));
		mov(x, mreg(c, 8, OF_DEF), mimm(size, 8));
		struct minst *m = emit(x, X_REPSTOSB, 3);
		m->o[0] = mreg(d, 8, OF_USE);
		m->o[1] = mreg(a, 8, OF_USE);
		m->o[2] = mreg(c, 8, OF_USE);
		m->clobbers = BIT(RDI) | BIT(RCX);
		return;
	}
	for (u32 at = 0; at < size;) {
		u8 n = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
		struct mop d = dst;
		d.imm += at;
		d.size = n;
		mov(x, d, mimm(0, n));
		at += n;
	}
}

static void call(struct xs *x, ir_ref r)
{
	struct cg *g = x->g;
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, r);
	const struct ir_sig *sig = &ir->sigs[ir_node(ir, ir_in(ir, r, 3))->u.value];
	struct arg_loc *loc = xmalloc((sig->nparams + 1) * sizeof(*loc));
	struct abi_class rc = classify(ir, &sig->ret);
	bool sret_reg = sig->sret && rc.memory;
	u32 gp, sse;
	u32 stack = (assign_args(ir, sig, sret_reg, loc, &gp, &sse) + 15) / 16 * 16;
	if (stack > g->outgoing)
		g->outgoing = stack;
	u32 first = 4 + (sig->sret ? 1 : 0); /* IR inputs: ctrl, mem, callee, sig, [sret], args */

	/* Stack arguments first (they may need registers). */
	for (u32 i = 0; i < sig->nparams; i++) {
		const struct arg_loc *l = &loc[i];
		if (!l->on_stack)
			continue;
		const struct ir_arg *a = &ir->args[sig->params + i];
		ir_ref v = ir_in(ir, r, first + i);
		struct mop dst = { .kind = MO_MEM, .reg = RSP, .imm = l->stack_offset };
		if (a->kind == IR_PASS_SCALAR) {
			dst.size = width(a->type) == 4 && a->type.kind == IRT_INT ? 8 : width(a->type);
			struct mop s = operand(x, v);
			if (s.kind == MO_REG && a->type.kind == IRT_INT && s.size == 4) {
				/* the upper half of the eightbyte is undefined: write the whole of it */
				dst.size = 4;
			}
			mov(x, dst, s);
		} else {
			copy_bytes(x, dst, memory(x, v, 8), a->size);
		}
	}

	/* Register arguments: loaded, then all moved to their registers at once. */
	struct mop *ops = xmalloc((2 * 2 * (sig->nparams + 2) + 4) * sizeof(*ops));
	u32 nops = 0;
	u32 uses[24], nuses = 0;
	if (sret_reg) {
		u32 f = fixedv(x, RDI, 8);
		ops[nops++] = mreg(f, 8, OF_DEF);
		ops[nops++] = mreg(value(x, ir_in(ir, r, 4)), 8, OF_USE);
		uses[nuses++] = f;
	}
	for (u32 i = 0; i < sig->nparams; i++) {
		const struct arg_loc *l = &loc[i];
		if (l->on_stack || !l->c.n)
			continue;
		const struct ir_arg *a = &ir->args[sig->params + i];
		ir_ref v = ir_in(ir, r, first + i);
		if (a->kind == IR_PASS_SCALAR) {
			u8 size = width(a->type);
			u32 f = fixedv(x, l->regs[0], size);
			ops[nops++] = mreg(f, size, OF_DEF);
			ops[nops++] = operand(x, v);
			uses[nuses++] = f;
			continue;
		}
		/* an aggregate in registers: its eightbytes from the copy */
		for (u32 e = 0; e < l->c.n; e++) {
			u8 size = l->c.cls[e] == CL_SSE && a->size - 8 * e <= 4 ? 4 : 8;
			u32 t = cg_vreg(g, l->c.cls[e] == CL_SSE ? RC_FLOAT : RC_INT, size);
			struct mop m = memory(x, v, size);
			m.imm += 8 * e;
			mov(x, mreg(t, size, OF_DEF), m);
			u32 f = fixedv(x, l->regs[e], size);
			ops[nops++] = mreg(f, size, OF_DEF);
			ops[nops++] = mreg(t, size, OF_USE);
			uses[nuses++] = f;
		}
	}
	if (sig->variadic) {
		/* al: how many vector registers carry arguments */
		u32 f = fixedv(x, RAX, 4);
		ops[nops++] = mreg(f, 4, OF_DEF);
		ops[nops++] = mimm(sse, 4);
		uses[nuses++] = f;
	}
	/* the callee: a symbol, or a register (taken before the arguments are in theirs) */
	ir_ref callee = ir_in(ir, r, 2);
	struct mop target;
	if (op(ir, callee) == NODE_GLOBAL && !ir->symbols[ir_node(ir, callee)->u.value].is_thread_local)
		target = (struct mop) { .kind = MO_SYM, .sym = obj_sym_of(x, (u32)ir_node(ir, callee)->u.value) + 1 };
	else
		target = mreg(value(x, callee), 8, OF_USE);
	if (nops) {
		struct minst *pc = emit(x, MOP_PCOPY, (u16)nops);
		memcpy(pc->o, ops, nops * sizeof(*ops));
	}
	free(ops);

	/* The results. */
	u32 res[2] = { 0, 0 }, rregs[2] = { 0, 0 };
	u32 nres = 0;
	if (!rc.memory && rc.n) {
		result_regs(&rc, rregs);
		for (u32 e = 0; e < rc.n; e++)
			res[nres++] = fixedv(x, rregs[e], 8);
	}
	struct minst *m = emit(x, X_CALL, (u16)(1 + nuses + nres));
	m->o[0] = target;
	for (u32 i = 0; i < nuses; i++)
		m->o[1 + i] = mreg(uses[i], cg_v(g, uses[i])->size, OF_USE);
	for (u32 i = 0; i < nres; i++)
		m->o[1 + nuses + i] = mreg(res[i], 8, OF_DEF);
	m->clobbers = CALLER_SAVED;

	ir_ref result = IR_NONE;
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir_out(ir, r, k);
		if (u && op(ir, u) == NODE_PROJ && ir_node(ir, u)->u.in[1] == 2)
			result = u;
	}
	if (rc.x87) {
		/* in st0: always popped (even unused), at once */
		bool scalar = sig->ret.kind == IR_PASS_SCALAR;
		u32 d = scalar && result && x->g->value_use[result] ? vreg_of(x, result) : cg_vreg(g, RC_FLOAT, 16);
		m = x87(x, X87_POP, 1);
		m->o[0] = mreg(d, 16, OF_DEF);
		if (!scalar) {
			struct mop dst = memory(x, ir_in(ir, r, 4), 10);
			m = x87(x, X87_STORE, 2);
			m->o[0] = dst;
			m->o[1] = mreg(d, 16, OF_USE);
		}
	} else if (sig->ret.kind == IR_PASS_SCALAR && result && x->g->value_use[result]) {
		struct ctype t = ir_type(ir, result);
		mov(x, mreg(vreg_of(x, result), width(t), OF_DEF), mreg(res[0], width(t), OF_USE));
	} else if (sig->ret.kind == IR_PASS_AGGREGATE && !rc.memory && rc.n) {
		/* into the caller's copy, whose address the IR passed */
		struct mop dst = memory(x, ir_in(ir, r, 4), 8);
		for (u32 e = 0; e < rc.n; e++) {
			u8 size = rc.cls[e] == CL_SSE && sig->ret.size - 8 * e <= 4 ? 4 : 8;
			struct mop d = dst;
			d.imm += 8 * e;
			d.size = size;
			if (sig->ret.size - 8 * e < 8 && rc.cls[e] == CL_INT) {
				/* the last, partial eightbyte: only its bytes */
				u32 rest = sig->ret.size - 8 * e;
				u32 t = newi(x, 8);
				mov(x, mreg(t, 8, OF_DEF), mreg(res[e], 8, OF_USE));
				for (u32 at = 0; at < rest;) {
					u8 k = rest - at >= 4 ? 4 : rest - at >= 2 ? 2 : 1;
					struct mop dd = d;
					dd.imm += at;
					dd.size = k;
					mov(x, dd, mreg(t, k, OF_USE));
					at += k;
					if (at < rest) {
						u32 t2 = newi(x, 8);
						struct minst *sh = emit(x, X_SHR, 3);
						sh->flags = MF_TIED;
						sh->o[0] = mreg(t2, 8, OF_DEF);
						sh->o[1] = mreg(t, 8, OF_USE);
						sh->o[2] = mimm(8 * k, 1);
						t = t2;
					}
				}
				continue;
			}
			mov(x, d, mreg(res[e], size, OF_USE));
		}
	}
	free(loc);
}

static void ret(struct xs *x, ir_ref r)
{
	const struct ir *ir = x->ir;
	const struct ir_sig *sig = &ir->sigs[0];
	u32 uses[2], nuses = 0;
	if (ir_node(ir, r)->nin > 2) {
		ir_ref v = ir_in(ir, r, 2);
		if (x->ret.x87) {
			u32 a;
			if (sig->ret.kind == IR_PASS_SCALAR) {
				a = value(x, v);
			} else {
				struct mop src = memory(x, v, 10);
				a = cg_vreg(x->g, RC_FLOAT, 16);
				struct minst *l = x87(x, X87_LOAD, 2);
				l->o[0] = mreg(a, 16, OF_DEF);
				l->o[1] = src;
			}
			struct minst *l = x87(x, X87_RET, 1);
			l->o[0] = mreg(a, 16, OF_USE);
		} else if (sig->ret.kind == IR_PASS_SCALAR) {
			struct ctype t = sig->ret.type;
			u32 f = fixedv(x, t.kind == IRT_FLOAT ? XMM0 : RAX, width(t));
			struct mop src = operand(x, v); /* (may emit: before the copy) */
			struct minst *pc = emit(x, MOP_PCOPY, 2);
			pc->o[0] = mreg(f, width(t), OF_DEF);
			pc->o[1] = src;
			uses[nuses++] = f;
		} else if (sig->ret.kind == IR_PASS_AGGREGATE && x->ret.memory) {
			u32 f = fixedv(x, RAX, 8);
			u32 src = value(x, v);
			struct minst *pc = emit(x, MOP_PCOPY, 2);
			pc->o[0] = mreg(f, 8, OF_DEF);
			pc->o[1] = mreg(src, 8, OF_USE);
			uses[nuses++] = f;
		} else if (sig->ret.kind == IR_PASS_AGGREGATE && x->ret.n) {
			u32 regs[2];
			result_regs(&x->ret, regs);
			struct mop src = memory(x, v, 8);
			u32 t[2];
			for (u32 e = 0; e < x->ret.n; e++) {
				u8 size = x->ret.cls[e] == CL_SSE && sig->ret.size - 8 * e <= 4 ? 4 : 8;
				t[e] = cg_vreg(x->g, x->ret.cls[e] == CL_SSE ? RC_FLOAT : RC_INT, size);
				struct mop s = src;
				s.imm += 8 * e;
				s.size = size;
				mov(x, mreg(t[e], size, OF_DEF), s);
			}
			struct minst *pc = emit(x, MOP_PCOPY, (u16)(2 * x->ret.n));
			for (u32 e = 0; e < x->ret.n; e++) {
				u8 size = cg_v(x->g, t[e])->size;
				u32 f = fixedv(x, regs[e], size);
				pc->o[2 * e] = mreg(f, size, OF_DEF);
				pc->o[2 * e + 1] = mreg(t[e], size, OF_USE);
				uses[nuses++] = f;
			}
		}
	}
	struct minst *m = emit(x, X_RET, (u16)nuses);
	m->flags = MF_BRANCH;
	for (u32 i = 0; i < nuses; i++)
		m->o[i] = mreg(uses[i], cg_v(x->g, uses[i])->size, OF_USE);
}

/* ---- operations ---- */

static void binary(struct xs *x, u16 opc, ir_ref r)
{
	const struct ir *ir = x->ir;
	struct ctype t = ir_type(ir, r);
	u8 w = width(t);
	if (is_f80(t)) {
		u32 a = value(x, ir_in(ir, r, 0)), b = value(x, ir_in(ir, r, 1));
		struct minst *m = x87(x, opc == X_FADD ? X87_ADD : opc == X_FSUB ? X87_SUB : opc == X_FMUL ? X87_MUL : X87_DIV, 3);
		m->o[0] = mreg(vreg_of(x, r), 16, OF_DEF);
		m->o[1] = mreg(a, 16, OF_USE);
		m->o[2] = mreg(b, 16, OF_USE);
		return;
	}
	/* the operands first: materializing them emits instructions */
	ir_ref l = ir_in(ir, r, 0), rr = ir_in(ir, r, 1);
	if (x->folded[l]) {
		/* (commutative: the load becomes the right operand) */
		ir_ref tmp = l;
		l = rr;
		rr = tmp;
	}
	u32 a = value(x, l);
	struct mop rhs = x->folded[rr] ? memory(x, ir_in(ir, rr, 2), w)
			 : t.kind == IRT_FLOAT ? mreg(value(x, rr), w, OF_USE) : operand(x, rr);
	struct minst *m = emit(x, opc, 3);
	m->flags = MF_TIED;
	if (opc == X_ADD || opc == X_AND || opc == X_OR || opc == X_XOR || opc == X_IMUL ||
	    opc == X_FADD || opc == X_FMUL)
		m->flags |= MF_COMMUTATIVE;
	m->o[0] = mreg(vreg_of(x, r), w, OF_DEF);
	m->o[1] = mreg(a, w, OF_USE);
	m->o[2] = rhs;
}

/* Integers narrower than 32 bits: normalized (extended) for operations that look at all the bits. */
static u32 extended(struct xs *x, ir_ref r, bool sign, u8 to)
{
	struct ctype t = ir_type(x->ir, r);
	u32 v = value(x, r);
	if (t.kind != IRT_INT || t.bits >= 32)
		return v;
	u32 e = newi(x, to);
	struct minst *m = emit(x, sign ? X_MOVSX : X_MOVZX, 2);
	m->o[0] = mreg(e, to, OF_DEF);
	m->o[1] = mreg(v, (u8)(t.bits / 8), OF_USE);
	return e;
}

static void shift(struct xs *x, u16 opc, ir_ref r)
{
	const struct ir *ir = x->ir;
	struct ctype t = ir_type(ir, r);
	u8 w = width(t);
	u32 a = opc == X_SHL ? value(x, ir_in(ir, r, 0)) : extended(x, ir_in(ir, r, 0), opc == X_SAR, 4);
	ir_ref c = ir_in(ir, r, 1);
	struct mop cnt;
	if (ir_is_const(ir, c)) {
		cnt = mimm(ir_node(ir, c)->u.value & (t.bits > 32 ? 63 : 31), 1);
	} else {
		u32 f = fixedv(x, RCX, 4);
		u32 src = value(x, c);
		struct minst *pc = emit(x, MOP_PCOPY, 2);
		pc->o[0] = mreg(f, 4, OF_DEF);
		pc->o[1] = mreg(src, 4, OF_USE);
		cnt = mreg(f, 1, OF_USE);
	}
	struct minst *m = emit(x, opc, 3);
	m->flags = MF_TIED;
	m->o[0] = mreg(vreg_of(x, r), w, OF_DEF);
	m->o[1] = mreg(a, w, OF_USE);
	m->o[2] = cnt;
}

/* d = a op b (tied), a new register. */
static u32 tied_op(struct xs *x, u16 opc, u8 w, u32 a, struct mop b)
{
	u32 d = newi(x, w);
	struct minst *m = emit(x, opc, 3);
	m->flags = MF_TIED;
	m->o[0] = mreg(d, w, OF_DEF);
	m->o[1] = mreg(a, w, OF_USE);
	m->o[2] = b;
	return d;
}

/* An operand for constant c: an immediate if it fits, else a register holding it. */
static struct mop konst(struct xs *x, i64 c, u8 w)
{
	if (fits32(c))
		return mimm(c, w);
	u32 r = newi(x, 8);
	mov(x, mreg(r, 8, OF_DEF), mimm(c, 8));
	return mreg(r, w, OF_USE);
}

/* ctz (bsf), clz (bsr, then from the top), popcount (popcnt, or bit-parallel sums), bswap. */
static void bits(struct xs *x, ir_ref r)
{
	const struct ir *ir = x->ir;
	ir_ref a = ir_in(ir, r, 0);
	struct ctype at = ir_type(ir, a);
	u8 w = width(at);
	u32 v = value(x, a), d = vreg_of(x, r);
	struct minst *m;
	switch (op(ir, r)) {
	case NODE_CTZ:
	case NODE_CLZ:
		if (op(ir, r) == NODE_CTZ) {
			m = emit(x, X_BSF, 2);
			m->o[0] = mreg(d, w, OF_DEF);
			m->o[1] = mreg(v, w, OF_USE);
			return;
		}
		{
			u32 t = newi(x, w);
			m = emit(x, X_BSR, 2);
			m->o[0] = mreg(t, w, OF_DEF);
			m->o[1] = mreg(v, w, OF_USE);
			m = emit(x, X_XOR, 3); /* (bits - 1) - i, which is (bits - 1) ^ i */
			m->flags = MF_TIED;
			m->o[0] = mreg(d, 4, OF_DEF);
			m->o[1] = mreg(t, 4, OF_USE);
			m->o[2] = mimm(at.bits - 1, 4);
		}
		return;
	case NODE_POPCNT:
		if (x->g->popcnt) {
			m = emit(x, X_POPCNT, 2);
			m->o[0] = mreg(d, w, OF_DEF);
			m->o[1] = mreg(v, w, OF_USE);
			return;
		}
		{
			/* x - ((x >> 1) & 0x55..); (x & 0x33..) + ((x >> 2) & 0x33..); (x + (x >> 4)) & 0x0f..; (x * 0x01..) >> top */
			bool q = at.bits == 64;
			i64 m1 = q ? 0x5555555555555555ll : 0x55555555, m2 = q ? 0x3333333333333333ll : 0x33333333;
			i64 m4 = q ? 0x0f0f0f0f0f0f0f0fll : 0x0f0f0f0f, h = q ? 0x0101010101010101ll : 0x01010101;
			u32 t = tied_op(x, X_SHR, w, v, mimm(1, 1));
			t = tied_op(x, X_AND, w, t, konst(x, m1, w));
			u32 s = tied_op(x, X_SUB, w, v, mreg(t, w, OF_USE));
			u32 lo = tied_op(x, X_AND, w, s, konst(x, m2, w));
			u32 hi = tied_op(x, X_SHR, w, s, mimm(2, 1));
			hi = tied_op(x, X_AND, w, hi, konst(x, m2, w));
			u32 sum = tied_op(x, X_ADD, w, lo, mreg(hi, w, OF_USE));
			u32 sh = tied_op(x, X_SHR, w, sum, mimm(4, 1));
			sum = tied_op(x, X_ADD, w, sum, mreg(sh, w, OF_USE));
			sum = tied_op(x, X_AND, w, sum, konst(x, m4, w));
			if (fits32(h)) {
				u32 p = newi(x, w);
				m = emit(x, X_IMUL3, 3);
				m->o[0] = mreg(p, w, OF_DEF);
				m->o[1] = mreg(sum, w, OF_USE);
				m->o[2] = mimm(h, w);
				sum = p;
			} else {
				sum = tied_op(x, X_IMUL, w, sum, konst(x, h, w));
			}
			m = emit(x, X_SHR, 3);
			m->flags = MF_TIED;
			m->o[0] = mreg(d, w, OF_DEF);
			m->o[1] = mreg(sum, w, OF_USE);
			m->o[2] = mimm(at.bits - 8, 1);
		}
		return;
	default: /* NODE_BSWAP (32 or 64 bits: 16 is a 32-bit swap shifted, by the parser) */
		m = emit(x, X_BSWAP, 2);
		m->flags = MF_TIED;
		m->o[0] = mreg(d, w, OF_DEF);
		m->o[1] = mreg(v, w, OF_USE);
		return;
	}
}

/* floor(2^(bits + shift) / divisor), with its remainder. Long division
 * keeps the compiler itself within C11's 64-bit arithmetic. */
static u64 reciprocal(u64 divisor, u32 bits, u32 shift, u64 *remainder)
{
	u64 q = 0, r = (u64)1 << shift;
	for (u32 i = 0; i < bits; i++) {
		q <<= 1;
		if (r >= divisor - r) {
			r -= divisor - r;
			q++;
		} else {
			r += r;
		}
	}
	*remainder = r;
	return q;
}

static u32 unsigned_quotient(struct xs *x, u32 a, u8 w, u64 divisor, u32 shift)
{
	u64 residual;
	u64 magic = reciprocal(divisor, w * 8, shift, &residual);
	/* Round the reciprocal up. When its error is too large, use one
	 * extra bit of precision and account for the implicit leading one. */
	bool extra = divisor - residual >= ((u64)1 << shift);
	if (extra)
		magic = magic * 2 + (residual >= divisor - residual);
	u32 factor = constant(x, w == 8 ? IR_I64 : IR_I32, (i64)(magic + 1));
	u32 acc = fixedv(x, RAX, w), hi = fixedv(x, RDX, w);
	mov(x, mreg(acc, w, OF_DEF), mreg(a, w, OF_USE));
	struct minst *m = emit(x, X_MULHI, 3);
	m->o[0] = mreg(hi, w, OF_DEF);
	m->o[1] = mreg(acc, w, OF_USE);
	m->o[2] = mreg(factor, w, OF_USE);
	m->clobbers = BIT(RAX);
	/* Move out of the fixed register before any further arithmetic. */
	u32 q = newi(x, w);
	mov(x, mreg(q, w, OF_DEF), mreg(hi, w, OF_USE));
	if (extra) {
		u32 diff = tied_op(x, X_SUB, w, a, mreg(q, w, OF_USE));
		u32 half = tied_op(x, X_SHR, w, diff, mimm(1, 1));
		q = tied_op(x, X_ADD, w, half, mreg(q, w, OF_USE));
	}
	return tied_op(x, X_SHR, w, q, mimm(shift, 1));
}

static bool constant_divide(struct xs *x, ir_ref r, u32 a, u8 w, bool sign, bool rem)
{
	ir_ref den = ir_in(x->ir, r, 1);
	if (!ir_is_const(x->ir, den) || (w != 4 && w != 8))
		return false;
	u64 d = ir_node(x->ir, den)->u.value;
	if (w == 4)
		d = (u32)d;
	if (d <= 1 || (sign && d >> (w * 8 - 1)))
		return false;
	bool power = (d & (d - 1)) == 0;
	if (sign && !power)
		return false;
	u32 shift = 0;
	for (u64 v = d; v > 1; v >>= 1)
		shift++;
	u32 result;
	if (power && !sign && rem) {
		result = tied_op(x, X_AND, w, a, konst(x, (i64)(d - 1), w));
	} else {
		if (power) {
			u32 dividend = a;
			if (sign) {
				u32 mask = shift == 1 ? a : tied_op(x, X_SAR, w, a, mimm(w * 8 - 1, 1));
				u32 bias = tied_op(x, X_SHR, w, mask, mimm(w * 8 - shift, 1));
				dividend = tied_op(x, X_ADD, w, a, mreg(bias, w, OF_USE));
			}
			result = tied_op(x, sign ? X_SAR : X_SHR, w, dividend, mimm(shift, 1));
		} else {
			result = unsigned_quotient(x, a, w, d, shift);
		}
		if (rem) {
			u32 product;
			if (power) {
				product = tied_op(x, X_SHL, w, result, mimm(shift, 1));
			} else if (fits32((i64)d) || w == 4) {
				product = newi(x, w);
				struct minst *m = emit(x, X_IMUL3, 3);
				m->o[0] = mreg(product, w, OF_DEF);
				m->o[1] = mreg(result, w, OF_USE);
				m->o[2] = mimm((i64)d, w);
			} else {
				product = tied_op(x, X_IMUL, w, result, konst(x, (i64)d, w));
			}
			result = tied_op(x, X_SUB, w, a, mreg(product, w, OF_USE));
		}
	}
	mov(x, mreg(vreg_of(x, r), w, OF_DEF), mreg(result, w, OF_USE));
	return true;
}

static void divide(struct xs *x, ir_ref r, bool sign, bool rem)
{
	const struct ir *ir = x->ir;
	struct ctype t = ir_type(ir, r);
	u8 w = width(t);
	u32 a = extended(x, ir_in(ir, r, 0), sign, 4);
	if (constant_divide(x, r, a, w, sign, rem))
		return;
	u32 d = extended(x, ir_in(ir, r, 1), sign, 4);
	u32 fa = fixedv(x, RAX, w), fd = cg_vreg(x->g, RC_INT, w);
	cg_v(x->g, fd)->allowed = GPRS & ~(BIT(RAX) | BIT(RDX));
	cg_v(x->g, fd)->no_spill = true;
	struct minst *pc = emit(x, MOP_PCOPY, 4);
	pc->o[0] = mreg(fa, w, OF_DEF);
	pc->o[1] = mreg(a, w, OF_USE);
	pc->o[2] = mreg(fd, w, OF_DEF);
	pc->o[3] = mreg(d, w, OF_USE);
	u32 q = fixedv(x, RAX, w), rr = fixedv(x, RDX, w);
	struct minst *m = emit(x, X_DIV, 4);
	m->cc = sign;
	m->o[0] = mreg(q, w, OF_DEF);
	m->o[1] = mreg(rr, w, OF_DEF);
	m->o[2] = mreg(fa, w, OF_USE);
	m->o[3] = mreg(fd, w, OF_USE);
	mov(x, mreg(vreg_of(x, r), w, OF_DEF), mreg(rem ? rr : q, w, OF_USE));
}

/* Flags for a comparison; returns the condition that is true when the comparison is. */
static u8 compare(struct xs *x, ir_ref c, bool *two, u8 *cc2)
{
	const struct ir *ir = x->ir;
	u8 o = op(ir, c);
	ir_ref a = ir_in(ir, c, 0), b = ir_in(ir, c, 1);
	*two = false;
	if (o >= NODE_FEQ) {
		struct ctype t = ir_type(ir, a);
		/* a < b is b > a: "above" is false for unordered operands */
		bool swap = o == NODE_FLT || o == NODE_FLE;
		struct minst *m;
		u32 va = value(x, swap ? b : a), vb = value(x, swap ? a : b);
		m = is_f80(t) ? x87(x, X87_CMP, 2) : emit(x, X_UCOMI, 2);
		m->o[0] = mreg(va, width(t), OF_USE);
		m->o[1] = mreg(vb, width(t), OF_USE);
		switch (o) {
		case NODE_FEQ: *two = true; *cc2 = CC_NP; return CC_E;   /* ZF and not PF */
		case NODE_FNE: *two = true; *cc2 = CC_P; return CC_NE;   /* ZF clear or PF */
		case NODE_FLT: return CC_A;
		default: return CC_AE;
		}
	}
	struct ctype t = ir_type(ir, a);
	u8 size = (u8)(t.bits / 8);
	if (size > 4)
		size = 8;
	struct minst *m;
	/* a constant on the left: swap the operands, mirror the condition (cmp x, imm) */
	bool mirror = false;
	if (ir_is_const(ir, a) && fits32(ir_node(ir, a)->u.value) && !ir_is_const(ir, b)) {
		ir_ref tmp = a;
		a = b;
		b = tmp;
		mirror = true;
	}
	if (x->folded[a] || x->folded[b]) {
		/* cmp [m], reg/imm; cmp reg, [m] */
		bool left = x->folded[a];
		struct mop other = operand(x, left ? b : a);
		if (other.kind == MO_IMM && !left)
			other = mreg(value(x, a), size, OF_USE); /* (an immediate only on the right) */
		struct mop mem = memory(x, ir_in(ir, left ? a : b, 2), size);
		if (other.kind == MO_REG)
			other.size = size;
		m = emit(x, X_CMP, 2);
		m->o[0] = left ? mem : other;
		m->o[1] = left ? other : mem;
	} else {
		struct mop rb = operand(x, b);
		u32 va = value(x, a);
		if (rb.kind == MO_IMM && size < 4)
			rb.size = size;
		m = emit(x, X_CMP, 2);
		m->o[0] = mreg(va, size, OF_USE);
		m->o[1] = rb;
		if (m->o[1].kind == MO_REG)
			m->o[1].size = size;
	}
	switch (o) {
	case NODE_EQ: return CC_E;
	case NODE_NE: return CC_NE;
	case NODE_SLT: return mirror ? CC_G : CC_L;
	case NODE_SLE: return mirror ? CC_GE : CC_LE;
	case NODE_ULT: return mirror ? CC_A : CC_B;
	default: return mirror ? CC_AE : CC_BE;
	}
}

static void compare_value(struct xs *x, ir_ref c)
{
	bool two;
	u8 cc2;
	u8 cc = compare(x, c, &two, &cc2);
	u32 t = newi(x, 4);
	struct minst *m = emit(x, X_SETCC, 1);
	m->cc = cc;
	m->o[0] = mreg(t, 1, OF_DEF);
	u32 r = vreg_of(x, c);
	if (two) {
		u32 t2 = newi(x, 4);
		m = emit(x, X_SETCC, 1);
		m->cc = cc2;
		m->o[0] = mreg(t2, 1, OF_DEF);
		u32 t3 = newi(x, 4);
		m = emit(x, op(x->ir, c) == NODE_FEQ ? X_AND : X_OR, 3);
		m->flags = MF_TIED;
		m->o[0] = mreg(t3, 4, OF_DEF);
		m->o[1] = mreg(t, 4, OF_USE);
		m->o[2] = mreg(t2, 4, OF_USE);
		t = t3;
	}
	m = emit(x, X_MOVZX, 2);
	m->o[0] = mreg(r, 4, OF_DEF);
	m->o[1] = mreg(t, 1, OF_USE);
}

static void branch(struct xs *x, ir_ref iff)
{
	struct cg *g = x->g;
	const struct ir *ir = x->ir;
	ir_ref c = ir_in(ir, iff, 1);
	const struct mblock *mb = &g->blocks[x->b];
	u32 bt = mb->succs[0], bf = mb->succs[1];
	struct minst *m;
	if (is_compare(op(ir, c)) && !g->value_use[c]) {
		bool two;
		u8 cc2;
		u8 cc = compare(x, c, &two, &cc2);
		if (two && op(ir, c) == NODE_FEQ) {
			/* not equal, or unordered: false */
			m = emit(x, X_JCC, 1);
			m->cc = CC_NE;
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bf };
			m = emit(x, X_JCC, 1);
			m->cc = CC_P;
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bf };
		} else if (two) {
			m = emit(x, X_JCC, 1);
			m->cc = cc;
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bt };
			m = emit(x, X_JCC, 1);
			m->cc = cc2;
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bt };
			m = emit(x, X_JMP, 1);
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bf };
			return;
		} else {
			m = emit(x, X_JCC, 1);
			m->cc = cc ^ 1; /* the opposite: to the false block */
			m->flags = MF_BRANCH;
			m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bf };
		}
	} else {
		struct ctype t = ir_type(ir, c);
		u32 v = value(x, c);
		u8 size = (u8)(t.bits / 8 > 4 ? 8 : t.bits / 8);
		m = emit(x, X_TEST, 2);
		m->o[0] = mreg(v, size, OF_USE);
		m->o[1] = mreg(v, size, OF_USE);
		m = emit(x, X_JCC, 1);
		m->cc = CC_E;
		m->flags = MF_BRANCH;
		m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bf };
	}
	m = emit(x, X_JMP, 1);
	m->flags = MF_BRANCH;
	m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = bt };
}

static void convert(struct xs *x, ir_ref r)
{
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, r);
	ir_ref a = ir_in(ir, r, 0);
	struct ctype from = ir_type(ir, a), to = n->type;
	u32 d = vreg_of(x, r);
	struct minst *m;
	switch (n->op) {
	case NODE_TRUNC:
		mov(x, mreg(d, width(to), OF_DEF), mreg(value(x, a), width(to), OF_USE));
		return;
	case NODE_SEXT:
	case NODE_ZEXT: {
		if (x->folded[a]) {
			/* straight from memory: movzx/movsx r, [m] (a 32-bit mov zero-extends) */
			struct mop mm = memory(x, ir_in(ir, a, 2), (u8)(from.bits / 8));
			if (n->op == NODE_ZEXT && from.bits == 32) {
				mov(x, mreg(d, 4, OF_DEF), mm);
				return;
			}
			m = emit(x, n->op == NODE_SEXT ? X_MOVSX : X_MOVZX, 2);
			m->o[0] = mreg(d, width(to), OF_DEF);
			m->o[1] = mm;
			return;
		}
		u32 v = value(x, a);
		if (n->op == NODE_ZEXT && from.bits == 32) {
			mov(x, mreg(d, 4, OF_DEF), mreg(v, 4, OF_USE)); /* a 32-bit move zero-extends */
			return;
		}
		m = emit(x, n->op == NODE_SEXT ? X_MOVSX : X_MOVZX, 2);
		m->o[0] = mreg(d, width(to), OF_DEF);
		m->o[1] = mreg(v, (u8)(from.bits / 8), OF_USE);
		return;
	}
	case NODE_SITOFP:
	case NODE_UITOFP: {
		bool sign = n->op == NODE_SITOFP;
		u32 v = extended(x, a, sign, 4);
		u8 size = from.bits > 32 ? 8 : 4;
		if (is_f80(to)) {
			if (!sign && from.bits == 32) {
				u32 z = newi(x, 8);
				mov(x, mreg(z, 4, OF_DEF), mreg(v, 4, OF_USE));
				v = z;
				size = 8;
			}
			m = x87(x, !sign && size == 8 ? X87_FROMU : X87_FROMI, 2);
			m->o[0] = mreg(d, 16, OF_DEF);
			m->o[1] = mreg(v, size, OF_USE);
			return;
		}
		if (!sign && from.bits == 64) {
			m = emit(x, X_U2F, 3);
			m->o[0] = mreg(d, width(to), OF_DEF | OF_EARLY);
			m->o[1] = mreg(v, 8, OF_USE);
			m->o[2] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			return;
		}
		if (!sign && from.bits == 32) {
			/* zero-extended to 64 bits, then a signed conversion is exact */
			u32 z = newi(x, 8);
			mov(x, mreg(z, 4, OF_DEF), mreg(v, 4, OF_USE));
			v = z;
			size = 8;
		}
		m = emit(x, X_CVTI2F, 2);
		m->o[0] = mreg(d, width(to), OF_DEF);
		m->o[1] = mreg(v, size, OF_USE);
		return;
	}
	case NODE_FPTOSI:
	case NODE_FPTOUI: {
		u32 v = value(x, a);
		if (is_f80(from)) {
			bool u64 = n->op == NODE_FPTOUI && to.bits == 64;
			u8 size = to.bits == 64 || n->op == NODE_FPTOUI ? 8 : 4;
			m = x87(x, u64 ? X87_TOU : X87_TOI, 2);
			m->o[0] = mreg(d, size, OF_DEF);
			m->o[1] = mreg(v, 16, OF_USE);
			if (size != width(to))
				cg_v(x->g, d)->size = width(to);
			return;
		}
		if (n->op == NODE_FPTOUI && to.bits == 64) {
			m = emit(x, X_F2U, 3);
			m->o[0] = mreg(d, 8, OF_DEF | OF_EARLY);
			m->o[1] = mreg(v, width(from), OF_USE);
			m->o[2] = mreg(cg_vreg(x->g, RC_FLOAT, width(from)), width(from), OF_DEF | OF_EARLY);
			return;
		}
		/* unsigned 32-bit (and narrower) values fit a signed 64-bit conversion */
		u8 size = to.bits == 64 || n->op == NODE_FPTOUI ? 8 : 4;
		m = emit(x, X_CVTF2I, 2);
		m->o[0] = mreg(d, size, OF_DEF);
		m->o[1] = mreg(v, width(from), OF_USE);
		if (size != width(to))
			cg_v(x->g, d)->size = width(to);
		return;
	}
	default: { /* FPEXT, FPTRUNC */
		u32 v = value(x, a);
		if (is_f80(to) || is_f80(from)) {
			m = x87(x, is_f80(to) ? X87_FROMF : X87_TOF, 2);
			m->o[0] = mreg(d, width(to), OF_DEF);
			m->o[1] = mreg(v, width(from), OF_USE);
			return;
		}
		m = emit(x, X_CVTF2F, 2);
		m->o[0] = mreg(d, width(to), OF_DEF);
		m->o[1] = mreg(v, width(from), OF_USE);
		return;
	}
	}
}

static void negate_float(struct xs *x, ir_ref r)
{
	struct ctype t = ir_type(x->ir, r);
	u8 w = width(t);
	if (is_f80(t)) {
		u32 a = value(x, ir_in(x->ir, r, 0));
		struct minst *m = x87(x, X87_NEG, 2);
		m->o[0] = mreg(vreg_of(x, r), 16, OF_DEF);
		m->o[1] = mreg(a, 16, OF_USE);
		return;
	}
	u8 mask[16] = { 0 };
	mask[w - 1] = 0x80;
	u64 off = cg_rodata(x->g, mask, 16, 16);
	u32 c = cg_vreg(x->g, RC_FLOAT, w);
	mov(x, mreg(c, w, OF_DEF), (struct mop) { .kind = MO_MEM, .sym = obj_section_symbol(x->g->obj, SEC_RODATA) + 1,
						  .imm = (i64)off, .size = w });
	u32 a = value(x, ir_in(x->ir, r, 0));
	struct minst *m = emit(x, X_FXOR, 3);
	m->flags = MF_TIED;
	m->o[0] = mreg(vreg_of(x, r), w, OF_DEF);
	m->o[1] = mreg(a, w, OF_USE);
	m->o[2] = mreg(c, w, OF_USE);
}

static ir_ref proj(const struct ir *ir, ir_ref tuple, u32 index)
{
	const struct ir_node *n = ir_node(ir, tuple);
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir_out(ir, tuple, k);
		if (u && op(ir, u) == NODE_PROJ && ir_node(ir, u)->u.in[1] == index && ir_in(ir, u, 0) == tuple)
			return u;
	}
	return IR_NONE;
}

static u32 atomic_address_reg(struct xs *x, u32 src)
{
	u32 dst = newi(x, 8);
	cg_v(x->g, dst)->allowed &= ~BIT(RAX);
	mov(x, mreg(dst, 8, OF_DEF), mreg(src, 8, OF_USE));
	return dst;
}

static void kernel_node(struct xs *x, ir_ref r, u32 desc)
{
	const struct ir *ir = x->ir;
	u8 op = (u8)desc, aux = (u8)(desc >> 8);
	ir_ref result = proj(ir, r, 1);
	u32 a = 0, b = 0, lo = 0, hi = 0;
	if (ir_node(ir, r)->nin > 3)
		a = value(x, ir_in(ir, r, 3));
	if (ir_node(ir, r)->nin > 4)
		b = value(x, ir_in(ir, r, 4));
	struct mop o[4] = { 0 };
	o[3] = mimm(aux, 1);
	if (op == K_IRQ_SAVE || op == K_IRQ_RESTORE)
		x->pushes_flags = true;
	if (op == K_X86_IN || op == K_X86_OUT || op == K_X86_RDMSR || op == K_X86_WRMSR) {
		bool port = op == K_X86_IN || op == K_X86_OUT;
		u8 width = port ? aux : 4, index_width = port ? 2 : 4;
		u32 index = fixedv(x, port ? RDX : RCX, 4);
		lo = fixedv(x, RAX, 4);
		if (!port)
			hi = fixedv(x, RDX, 4);
		u32 high_value = op == K_X86_WRMSR ? tied_op(x, X_SHR, 8, b, mimm(32, 1)) : 0;
		struct minst *copy = emit(x, MOP_PCOPY, (u16)(op == K_X86_WRMSR ? 6 : op == K_X86_OUT ? 4 : 2));
		copy->o[0] = mreg(index, index_width, OF_DEF);
		copy->o[1] = mreg(a, index_width, OF_USE);
		o[1] = mreg(index, index_width, OF_USE);
		if (op == K_X86_OUT || op == K_X86_WRMSR) {
			copy->o[2] = mreg(lo, width, OF_DEF);
			copy->o[3] = mreg(b, width, OF_USE);
			o[0] = mreg(lo, width, OF_USE);
			if (hi) {
				copy->o[4] = mreg(hi, 4, OF_DEF);
				copy->o[5] = mreg(high_value, 4, OF_USE);
				o[2] = mreg(hi, 4, OF_USE);
			}
		} else {
			o[0] = mreg(lo, width, OF_DEF);
			if (hi)
				o[2] = mreg(hi, 4, OF_DEF);
		}
	} else {
		if (result || op == K_IRQ_SAVE || op == K_X86_READ_CR)
			o[0] = mreg(result ? vreg_of(x, result) : newi(x, 8), 8, OF_DEF);
		if (a)
			o[1] = mreg(a, 8, OF_USE);
	}
	struct minst *m = emit(x, X_KERNEL, 4);
	m->cc = op;
	memcpy(m->o, o, sizeof(o));
	if (result && op == K_X86_IN) {
		mov(x, mreg(vreg_of(x, result), aux, OF_DEF), mreg(lo, aux, OF_USE));
	} else if (result && op == K_X86_RDMSR) {
		u32 high = tied_op(x, X_SHL, 8, hi, mimm(32, 1));
		u32 combined = tied_op(x, X_OR, 8, high, mreg(lo, 8, OF_USE));
		mov(x, mreg(vreg_of(x, result), 8, OF_DEF), mreg(combined, 8, OF_USE));
	}
}

static void atomic_node(struct xs *x, ir_ref r)
{
	const struct ir *ir = x->ir;
	u32 desc = (u32)ir_node(ir, ir_in(ir, r, 2))->u.value;
	u8 op = (u8)desc, size = (u8)(desc >> 8), order = (u8)(desc >> 16);
	if (op >= K_RELAX) {
		kernel_node(x, r, desc);
		return;
	}
	ir_ref v = proj(ir, r, 1);
	bool cmp = op == AT_CAS || op == AT_NAND || (op >= AT_AND && op <= AT_XOR && v);
	struct mop o[5] = { 0 };
	o[4] = mimm(order, 1);
	if (op < AT_FENCE) {
		u32 addr = value(x, ir_in(ir, r, 3));
		if (cmp)
			addr = atomic_address_reg(x, addr);
		o[1] = (struct mop) { .kind = MO_MEM, .reg = addr, .size = size };
		if (v || cmp || op == AT_LOAD || op == AT_EXCHANGE || (op == AT_STORE && order == MO_SEQ_CST)) {
			u32 dst = v ? vreg_of(x, v) : newi(x, size < 4 ? 4 : size);
			if (cmp)
				cg_v(x->g, dst)->allowed &= ~BIT(RAX);
			o[0] = mreg(dst, size, OF_DEF | (op == AT_LOAD ? 0 : OF_EARLY));
		}
		if (op != AT_LOAD) {
			u32 src = value(x, ir_in(ir, r, 4));
			if (cmp) {
				u32 tmp = newi(x, size < 4 ? 4 : size);
				cg_v(x->g, tmp)->allowed &= ~BIT(RAX);
				mov(x, mreg(tmp, size, OF_DEF), mreg(src, size, OF_USE));
				src = tmp;
			}
			o[2] = mreg(src, size, OF_USE);
		}
		if (op == AT_CAS) {
			u32 expected = value(x, ir_in(ir, r, 5));
			expected = atomic_address_reg(x, expected);
			o[3] = (struct mop) { .kind = MO_MEM, .reg = expected, .size = size };
		}
	}
	struct minst *m = emit(x, X_ATOMIC, sizeof(o) / sizeof(o[0]));
	m->cc = op;
	m->clobbers = cmp ? BIT(RAX) : 0;
	memcpy(m->o, o, sizeof(o));
}

static void node(struct xs *x, ir_ref r)
{
	struct cg *g = x->g;
	const struct ir *ir = x->ir;
	const struct ir_node *n = ir_node(ir, r);
	struct minst *m;
	if (n->op != NODE_PHI && n->op != NODE_PARAM && !is_mem_like(n->op) && n->op != NODE_IF && n->op != NODE_JUMPTABLE
			&& n->op != NODE_RETURN && n->op != NODE_TRAP
			&& n->op != NODE_PROJ && !g->value_use[r])
		return; /* only folded into its users */
	switch (n->op) {
	case NODE_PHI: {
		u32 b = x->b;
		m = emit(x, MOP_PHI, (u16)n->nin);
		m->o[0] = mreg(vreg_of(x, r), width(n->type), OF_DEF);
		for (u32 i = 1; i < n->nin; i++) {
			ir_ref in = ir_in(ir, r, i);
			const struct ir_node *in_n = ir_node(ir, in);
			struct mop o;
			if (in_n->op == NODE_CONST && (in_n->type.kind == IRT_INT || in_n->u.value == 0)
					&& (in_n->type.kind != IRT_INT || fits32(in_n->u.value) || 1))
				o = in_n->type.kind == IRT_INT ? mimm(in_n->u.value, width(in_n->type)) : (struct mop) { .kind = MO_IMM, .imm = 0 };
			else if (in_n->op == NODE_SLOT && over_aligned(x, in))
				o = mreg(x->aligned[in_n->u.value], 8, OF_USE);
			else if (in_n->op == NODE_SLOT)
				o = (struct mop) { .kind = MO_ADDR, .slot = frame_slot(x, in) };
			else if (in_n->op == NODE_CONST || in_n->op == NODE_GLOBAL) {
				/* materialized at the end of the predecessor */
				u32 pred = g->blocks[b].preds[i - 1];
				u32 save = x->b;
				x->b = pred;
				u32 at = g->blocks[pred].ninsts;
				while (at > 0 && (g->blocks[pred].insts[at - 1].flags & MF_BRANCH))
					at--;
				/* emit at the end, then move it before the branches */
				u32 before = g->blocks[pred].ninsts;
				u32 v = value(x, in);
				u32 added = g->blocks[pred].ninsts - before;
				struct minst tmp[4];
				memcpy(tmp, g->blocks[pred].insts + before, added * sizeof(*tmp));
				memmove(g->blocks[pred].insts + at + added, g->blocks[pred].insts + at, (before - at) * sizeof(*tmp));
				memcpy(g->blocks[pred].insts + at, tmp, added * sizeof(*tmp));
				x->b = save;
				m = &g->blocks[b].insts[g->blocks[b].ninsts - 1];
				o = mreg(v, width(in_n->type), OF_USE);
			} else {
				o = mreg(vreg_of(x, in), width(in_n->type), OF_USE);
			}
			m = &g->blocks[b].insts[g->blocks[b].ninsts - 1];
			m->o[i] = o;
		}
		/* Phis come first in the block */
		struct mblock *mb = &g->blocks[b];
		u32 at = 0;
		while (at < mb->ninsts - 1 && mb->insts[at].op == MOP_PHI)
			at++;
		if (at != mb->ninsts - 1) {
			struct minst phi = mb->insts[mb->ninsts - 1];
			memmove(mb->insts + at + 1, mb->insts + at, (mb->ninsts - 1 - at) * sizeof(phi));
			mb->insts[at] = phi;
		}
		return;
	}
	case NODE_PARAM:
		return; /* done at the entry */
	case NODE_GLOBAL:
	case NODE_CONST: {
		/* a scheduled address or float constant: into its register, here */
		u32 v = n->op == NODE_GLOBAL ? global_address(x, (u32)n->u.value) : constant(x, n->type, n->u.value);
		mov(x, mreg(vreg_of(x, r), width(n->type), OF_DEF), mreg(v, width(n->type), OF_USE));
		return;
	}
	case NODE_ADD:
		if (n->type.kind == IRT_INT) {
			/* lea: three operands, no flags */
			struct addr a;
			if (fold_address(x, r, &a) && !a.sym && !a.slot && n->type.bits == 64) {
				struct mop mm = memory(x, r, 8);
				m = emit(x, X_LEA, 2);
				m->o[0] = mreg(vreg_of(x, r), 8, OF_DEF);
				m->o[1] = mm;
				return;
			}
		}
		binary(x, X_ADD, r);
		return;
	case NODE_SUB: binary(x, X_SUB, r); return;
	case NODE_AND: binary(x, X_AND, r); return;
	case NODE_OR: binary(x, X_OR, r); return;
	case NODE_XOR: binary(x, X_XOR, r); return;
	case NODE_MUL: {
		ir_ref c = ir_in(ir, r, 1);
		i64 cv = ir_is_const(ir, c) ? ir_node(ir, c)->u.value : 0;
		if (cv > 1 && (cv & (cv - 1)) == 0) {
			/* x * 2^k: a shift (1 cycle, against imul's 3) */
			u32 k = 0;
			while ((1ll << k) != cv)
				k++;
			m = emit(x, X_SHL, 3);
			m->flags = MF_TIED;
			m->o[0] = mreg(vreg_of(x, r), width(n->type), OF_DEF);
			m->o[1] = mreg(value(x, ir_in(ir, r, 0)), width(n->type), OF_USE);
			m->o[2] = mimm(k, 1);
			return;
		}
		if (ir_is_const(ir, c) && fits32(ir_node(ir, c)->u.value)) {
			u32 a = value(x, ir_in(ir, r, 0));
			m = emit(x, X_IMUL3, 3);
			m->o[0] = mreg(vreg_of(x, r), width(n->type), OF_DEF);
			m->o[1] = mreg(a, width(n->type), OF_USE);
			m->o[2] = mimm(ir_node(ir, c)->u.value, width(n->type));
			return;
		}
		binary(x, X_IMUL, r);
		return;
	}
	case NODE_SDIV: divide(x, r, true, false); return;
	case NODE_UDIV: divide(x, r, false, false); return;
	case NODE_SMOD: divide(x, r, true, true); return;
	case NODE_UMOD: divide(x, r, false, true); return;
	case NODE_SHL: shift(x, X_SHL, r); return;
	case NODE_SAR: shift(x, X_SAR, r); return;
	case NODE_SHR: shift(x, X_SHR, r); return;
	case NODE_NEG:
	case NODE_NOT: {
		u32 a = value(x, ir_in(ir, r, 0));
		m = emit(x, n->op == NODE_NEG ? X_NEG : X_NOT, 2);
		m->flags = MF_TIED;
		m->o[0] = mreg(vreg_of(x, r), width(n->type), OF_DEF);
		m->o[1] = mreg(a, width(n->type), OF_USE);
		return;
	}
	case NODE_FADD: binary(x, X_FADD, r); return;
	case NODE_FSUB: binary(x, X_FSUB, r); return;
	case NODE_FMUL: binary(x, X_FMUL, r); return;
	case NODE_FDIV: binary(x, X_FDIV, r); return;
	case NODE_FNEG: negate_float(x, r); return;
	case NODE_CTZ: case NODE_CLZ: case NODE_POPCNT: case NODE_BSWAP:
		bits(x, r);
		return;
	case NODE_FSQRT: {
		u8 w = width(n->type);
		u32 a = value(x, ir_in(ir, r, 0));
		m = emit(x, X_FSQRT, 2);
		m->o[0] = mreg(vreg_of(x, r), w, OF_DEF);
		m->o[1] = mreg(a, w, OF_USE);
		return;
	}
	case NODE_EQ: case NODE_NE: case NODE_SLT: case NODE_SLE: case NODE_ULT: case NODE_ULE:
	case NODE_FEQ: case NODE_FNE: case NODE_FLT: case NODE_FLE:
		compare_value(x, r);
		return;
	case NODE_TRUNC: case NODE_SEXT: case NODE_ZEXT: case NODE_SITOFP: case NODE_UITOFP:
	case NODE_FPTOSI: case NODE_FPTOUI: case NODE_FPEXT: case NODE_FPTRUNC:
		convert(x, r);
		return;
	case NODE_ASM: {
		const struct ir_asm *as = &ir->asms[ir_node(ir, ir_in(ir, r, 2))->u.value];
		struct mop inputs[IR_ASM_MAX] = { 0 };
		u32 outputs[IR_ASM_MAX] = { 0 };
		for (u32 i = 0; i < as->nops; i++) {
			const struct ir_asm_operand *op = &as->operands[i];
			if (op->input) {
				ir_ref arg = ir_in(ir, r, op->input);
				inputs[i] = op->constraint == 'i' ? cg_asm_constant(g, arg)
							      : mreg(value(x, arg), op->constraint == 'm' ? 8 : op->size, OF_USE);
			}
			ir_ref out = op->output ? proj(ir, r, i + 1) : IR_NONE;
			if (out)
				outputs[i] = vreg_of(x, out);
		}
		ir_ref selector = as->nlabels ? proj(ir, r, as->nops + 1) : IR_NONE;
		cg_select_asm(g, x->b, as, inputs, outputs, selector ? vreg_of(x, selector) : 0);
		return;
	}
	case NODE_ATOMIC:
		atomic_node(x, r);
		return;
	case NODE_LOAD:
	case NODE_VLOAD: {
		if (x->folded[r] || (n->op == NODE_LOAD && !g->value_use[r]))
			return; /* read by its user */
		struct ctype t = n->type;
		ir_ref vr = r;
		if (n->op == NODE_VLOAD) {
			vr = proj(ir, r, 1);
			t = vr ? ir_type(ir, vr) : (struct ctype) { n->type.bits == 80 ? IRT_FLOAT : IRT_INT, n->type.bits };
		}
		u8 size = (u8)(t.bits / 8);
		struct mop mm = memory(x, ir_in(ir, r, 2), size);
		u32 dst = vr ? vreg_of(x, vr) : newv(x, t);
		if (is_f80(t)) {
			m = x87(x, X87_LOAD, 2);
			m->o[0] = mreg(dst, 16, OF_DEF);
			m->o[1] = mm;
		} else if (t.kind == IRT_INT && size < 4) {
			m = emit(x, X_MOVZX, 2);
			m->o[0] = mreg(dst, 4, OF_DEF);
			m->o[1] = mm;
		} else {
			mov(x, mreg(dst, width(t), OF_DEF), mm);
		}
		return;
	}
	case NODE_STORE: {
		if (x->pairs && x->pairs[r]) {
			ir_ref first = x->pairs[r];
			if (first != r) {
				u32 src = slp_pair(x, ir_in(ir, first, 3), ir_in(ir, r, 3), r, first, 5, SLP_EMIT, NULL);
				struct mop dst = memory(x, ir_in(ir, first, 2), 16);
				mov(x, dst, mreg(src, 16, OF_USE));
			}
			return;
		}
		ir_ref v = ir_in(ir, r, 3);
		struct ctype t = ir_type(ir, v);
		u8 size = (u8)(t.bits / 8);
		if (is_f80(t)) {
			u32 a = value(x, v);
			struct mop dst = memory(x, ir_in(ir, r, 2), size);
			m = x87(x, X87_STORE, 2);
			m->o[0] = dst;
			m->o[1] = mreg(a, 16, OF_USE);
			return;
		}
		struct mop src = t.kind == IRT_FLOAT ? mreg(value(x, v), size, OF_USE) : operand(x, v);
		src.size = size;
		struct mop dst = memory(x, ir_in(ir, r, 2), size);
		mov(x, dst, src);
		return;
	}
	case NODE_COPY:
		copy_bytes(x, memory(x, ir_in(ir, r, 2), 8), memory(x, ir_in(ir, r, 3), 8),
			   (u32)ir_node(ir, ir_in(ir, r, 4))->u.value);
		return;
	case NODE_CLEAR:
		clear_bytes(x, memory(x, ir_in(ir, r, 2), 8), (u32)ir_node(ir, ir_in(ir, r, 3))->u.value);
		return;
	case NODE_CALL:
		call(x, r);
		return;
	case NODE_RETURN:
		ret(x, r);
		return;
	case NODE_TRAP:
		emit(x, X_UD2, 0)->flags = MF_BRANCH;
		return;
	case NODE_IF:
		branch(x, r);
		return;
	case NODE_JUMPTABLE: {
		const struct ir_table *t = &ir->tables[ir_node(ir, ir_in(ir, r, 2))->u.value];
		u32 idx = value(x, ir_in(ir, r, 1));
		const struct mblock *mb = &g->blocks[x->b];
		m = emit(x, X_JTAB, (u16)(3 + t->n));
		m->flags = MF_BRANCH;
		m->o[0] = mreg(idx, 8, OF_USE);
		m->o[1] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
		m->o[2] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
		for (u32 i = 0; i < t->n; i++)
			m->o[3 + i] = (struct mop) { .kind = MO_BLOCK, .imm = mb->succs[ir->table_entries[t->first + i]] };
		return;
	}
	case NODE_PROJ:
		return; /* their tuple defined them */
	case NODE_ALLOCA: {
		ir_ref a = proj(ir, r, 1);
		g->has_alloca = true;
		u32 size = value(x, ir_in(ir, r, 2));
		m = emit(x, X_ALLOCA, 2);
		m->o[0] = mreg(a ? vreg_of(x, a) : newi(x, 8), 8, OF_DEF | OF_EARLY);
		m->o[1] = mreg(size, 8, OF_USE);
		return;
	}
	case NODE_STACKSAVE: {
		ir_ref a = proj(ir, r, 1);
		if (a)
			mov(x, mreg(vreg_of(x, a), 8, OF_DEF), mreg(RSP, 8, 0));
		return;
	}
	case NODE_STACKRESTORE:
		mov(x, mreg(RSP, 8, 0), mreg(value(x, ir_in(ir, r, 2)), 8, OF_USE));
		return;
	case NODE_VASTART: {
		u32 ap = value(x, ir_in(ir, r, 2));
		m = emit(x, X_VASTART, 5);
		m->o[0] = mreg(ap, 8, OF_USE);
		m->o[1] = mimm(8 * x->named_gp, 4);
		m->o[2] = mimm(48 + 16 * x->named_sse, 4);
		m->o[3] = mimm(x->named_stack, 4);
		m->o[4] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
		return;
	}
	case NODE_VAARG: {
		u32 ap = value(x, ir_in(ir, r, 2));
		u32 desc = (u32)ir_node(ir, ir_in(ir, r, 3))->u.value;
		if (desc & IR_VAARG_AGGREGATE) {
			const struct ir_arg *a = &ir->args[desc & ~IR_VAARG_AGGREGATE];
			struct abi_class c = classify(ir, a);
			u32 dst = value(x, ir_in(ir, r, 4));
			m = emit(x, X_VAAGG, 7);
			m->o[0] = mreg(ap, 8, OF_USE);
			m->o[1] = mreg(dst, 8, OF_USE);
			m->o[2] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			m->o[3] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			m->o[6] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			/* layout: size, align, classes */
			m->o[4] = mimm((i64)a->size | (i64)(a->align > 8 ? a->align : 8) << 32, 8);
			m->o[5] = mimm(c.memory || !c.n ? -1 : (i64)(c.cls[0] | c.cls[1] << 4 | c.n << 8), 8);
			return;
		}
		ir_ref v = proj(ir, r, 1);
		struct ctype t = { (u8)(desc >> 8), (u8)desc };
		if (is_f80(t)) {
			/* always in the overflow area, 16-aligned: copied like a struct passed in memory */
			u32 s = cg_slot(g, 16, 16) + 1;
			u32 dst = newi(x, 8);
			m = emit(x, X_LEA, 2);
			m->o[0] = mreg(dst, 8, OF_DEF);
			m->o[1] = (struct mop) { .kind = MO_MEM, .slot = s };
			m = emit(x, X_VAAGG, 7);
			m->o[0] = mreg(ap, 8, OF_USE);
			m->o[1] = mreg(dst, 8, OF_USE);
			m->o[2] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			m->o[3] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			m->o[6] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
			m->o[4] = mimm(16 | (i64)16 << 32, 8);
			m->o[5] = mimm(-1, 8);
			if (v)
				mov(x, mreg(vreg_of(x, v), 16, OF_DEF), (struct mop) { .kind = MO_MEM, .slot = s, .size = 16 });
			return;
		}
		u32 addr = newi(x, 8);
		m = emit(x, X_VAARG, 3);
		m->cc = t.kind == IRT_FLOAT;
		m->o[0] = mreg(addr, 8, OF_DEF | OF_EARLY);
		m->o[1] = mreg(ap, 8, OF_USE);
		m->o[2] = mreg(newi(x, 8), 8, OF_DEF | OF_EARLY);
		if (v) {
			u8 size = (u8)(t.bits / 8);
			mov(x, mreg(vreg_of(x, v), width(t), OF_DEF), (struct mop) { .kind = MO_MEM, .reg = addr, .size = size });
		}
		return;
	}
	default:
		fprintf(stderr, "xcc: internal error: no instruction selection for %s\n", ir_op_name(n->op));
		abort();
	}
}

static void x86_isel(struct cg *g)
{
	struct xs x = { .g = g, .ir = g->ir };
	g->target_state = &x;
	compute_value_uses(&x);
	for (u32 b = 0; b < g->nblocks; b++) {
		x.b = b;
		if (b == 0)
			entry(&x);
		for (u32 k = 0; k < g->nsched[b]; k++) {
			ir_ref r = g->sched[b][k];
			g->loc = g->ir->debug && r <= UINT16_MAX ? (u16)r : 0;
			node(&x, r);
		}
		g->loc = 0;
		/* a block that falls into a merge: jump there */
		const struct mblock *mb = &g->blocks[b];
		if (mb->nsuccs == 1 && (!mb->ninsts || !(mb->insts[mb->ninsts - 1].flags & MF_BRANCH)))
			g->t->jump(g, b, mb->succs[0]);
	}
	/* Without alloca, rsp is fixed after the prologue: slots are rsp-relative and rbp is one more register. */
	if (!g->has_alloca && !g->frame_pointer) {
		g->allocatable[RC_INT] |= BIT(RBP);
		for (u32 i = 0; i < g->nvregs; i++)
			if (g->vregs[i].cls == RC_INT && g->vregs[i].allowed == GPRS)
				g->vregs[i].allowed |= BIT(RBP);
	}
	/* The frame layout (in emit) needs these. */
	struct xs *kept = arena_alloc(&g->arena, sizeof(*kept), 8);
	*kept = x;
	g->target_state = kept;
}

/* ---------------------------------------------------------------- */
/* Moves                                                            */
/* ---------------------------------------------------------------- */

static void x86_move(struct cg *g, struct minst *out, struct mop dst, struct mop src, u8 cls)
{
	(void)g;
	(void)cls;
	memset(out, 0, sizeof(*out));
	out->o = arena_alloc(&g->arena, 2 * sizeof(struct mop), 8);
	out->nops = 2;
	if (!dst.size)
		dst.size = src.size ? src.size : 8;
	if (!src.size)
		src.size = dst.size;
	if (dst.kind == MO_MEM && dst.slot && src.kind == MO_REG) {
		/* spill store: the whole register (16 bytes: a long double) */
		dst.size = src.size == 16 ? 16 : 8;
		src.size = dst.size;
	}
	if (src.kind == MO_MEM && src.slot && dst.kind == MO_REG && !src.sym) {
		src.size = src.size == 16 || dst.size == 16 ? 16 : 8;
		dst.size = src.size;
	}
	if (src.kind == MO_ADDR) {
		out->op = X_LEA;
		src.kind = MO_MEM;
		dst.size = 8;
	} else {
		out->op = X_MOV;
	}
	if (src.kind == MO_IMM && dst.kind == MO_REG && dst.reg >= XMM0) {
		/* only +0.0 reaches here (other float constants are loaded) */
		out->op = X_FZERO;
		out->nops = 1;
	}
	out->o[0] = dst;
	out->o[1] = src;
}

static void x86_swap(struct cg *g, struct minst *out, u32 a, u32 b, u8 cls)
{
	memset(out, 0, sizeof(*out));
	out->op = X_XCHG;
	out->nops = 2;
	out->o = arena_alloc(&g->arena, 2 * sizeof(struct mop), 8);
	out->o[0] = mreg(a, 8, 0);
	out->o[1] = mreg(b, 8, 0);
	out->cc = cls;
}

/*
 * Processor models. Only what changes the code is described: the cores
 * derived from Skylake (up to Comet Lake) lose the decoded-uop cache for
 * a branch that crosses or ends on a 32-byte boundary (the JCC erratum
 * microcode update), so branches in loops are padded for them. The
 * default (generic x86-64) does not pad. `native` reads /proc/cpuinfo.
 */
static const char *const jcc_erratum_cpus[] = {
	"skylake", "skylake-avx512", "cascadelake", "cooperlake", "kabylake", "coffeelake", "whiskeylake", "amberlake",
	"cometlake",
};

/* Intel family 6 models with the erratum: Skylake client/server, Kaby/Coffee/Whiskey/Amber/Comet Lake. */
static bool jcc_erratum_model(u32 family, u32 model)
{
	static const u32 models[] = { 0x4e, 0x5e, 0x55, 0x8e, 0x9e, 0xa5, 0xa6 };
	if (family != 6)
		return false;
	for (u32 i = 0; i < sizeof(models) / sizeof(models[0]); i++)
		if (models[i] == model)
			return true;
	return false;
}

static bool native_cpu(u32 *family, u32 *model, bool *intel)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	if (!f)
		return false;
	char line[256];
	bool got_family = false, got_model = false;
	*intel = false;
	while (fgets(line, sizeof(line), f) && !(got_family && got_model)) {
		unsigned v;
		if (strncmp(line, "vendor_id", 9) == 0)
			*intel = strstr(line, "GenuineIntel") != NULL;
		else if (strncmp(line, "cpu family", 10) == 0 && sscanf(strchr(line, ':') + 1, "%u", &v) == 1) {
			*family = v;
			got_family = true;
		} else if (strncmp(line, "model\t", 6) == 0 && strchr(line, ':') && sscanf(strchr(line, ':') + 1, "%u", &v) == 1) {
			*model = v;
			got_model = true;
		}
	}
	fclose(f);
	return got_family && got_model;
}

/* Does this processor (as /proc/cpuinfo lists its flags) have `flag`? */
static bool native_flag(const char *flag)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	if (!f)
		return false;
	char line[4096];
	bool has = false;
	usize n = strlen(flag);
	while (!has && fgets(line, sizeof(line), f)) {
		if (strncmp(line, "flags", 5) != 0)
			continue;
		for (const char *p = strchr(line, ':'); p && *p; p++)
			if (p[-1] == ' ' && !strncmp(p, flag, n) && (p[n] == ' ' || p[n] == '\n'))
				has = true;
		break;
	}
	fclose(f);
	return has;
}

static bool x86_tune(struct cg *g, const char *cpu)
{
	g->branch_align = false;
	/* -march: the instructions after the baseline (every model named here, past x86-64 itself, has popcnt) */
	g->popcnt = g->arch && strcmp(cpu, "x86-64") != 0 && strcmp(cpu, "generic") != 0
		    && (strcmp(cpu, "native") != 0 || native_flag("popcnt"));
	if (strcmp(cpu, "native") == 0) {
		u32 family = 0, model = 0;
		bool intel;
		if (native_cpu(&family, &model, &intel))
			g->branch_align = intel && jcc_erratum_model(family, model);
		return true;
	}
	for (u32 i = 0; i < sizeof(jcc_erratum_cpus) / sizeof(jcc_erratum_cpus[0]); i++)
		if (strcmp(cpu, jcc_erratum_cpus[i]) == 0) {
			g->branch_align = true;
			return true;
		}
	/* models without anything to tune (yet): accepted */
	static const char *const others[] = {
		"x86-64", "x86-64-v2", "x86-64-v3", "x86-64-v4", "generic", "haswell", "broadwell", "icelake-client",
		"icelake-server", "tigerlake", "alderlake", "raptorlake", "sapphirerapids", "znver1", "znver2", "znver3",
		"znver4", "znver5",
	};
	for (u32 i = 0; i < sizeof(others) / sizeof(others[0]); i++)
		if (strcmp(cpu, others[i]) == 0)
			return true;
	return false;
}

/* Constants, addresses of statics and frame slots, GOT entries: the same value wherever computed. */
static bool x86_rematerializable(struct cg *g, const struct minst *m)
{
	if (m->op == X_FZERO)
		return m->nops == 1 && m->o[0].kind == MO_REG;
	if (m->nops != 2 || m->o[0].kind != MO_REG || !(m->o[0].flags & OF_DEF) || m->clobbers)
		return false;
	const struct mop *s = &m->o[1];
	if (m->op == X_MOV || m->op == MOP_COPY)
		return s->kind == MO_IMM
		       || (s->kind == MO_MEM && s->sym && !s->reg && !s->index
			   && ((s->flags & OF_GOT) || s->sym == obj_section_symbol(g->obj, SEC_RODATA) + 1));
	if (m->op == X_LEA)
		return s->kind == MO_MEM && !s->reg && !s->index && (s->sym || s->slot);
	return false;
}

static void x86_jump(struct cg *g, u32 from, u32 to)
{
	struct minst *m = cg_emit(g, from, X_JMP, 1);
	m->flags = MF_BRANCH;
	m->o[0] = (struct mop) { .kind = MO_BLOCK, .imm = to };
}

/* ---------------------------------------------------------------- */
/* Encoding                                                         */
/* ---------------------------------------------------------------- */

enum {
	R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_PLT32 = 4, R_X86_64_GOTPCREL = 9,
	R_X86_64_GOTTPOFF = 22, R_X86_64_GOTPCRELX = 41, R_X86_64_REX_GOTPCRELX = 42,
};

struct enc {
	struct cg *g;
	u8 buf[256];      /* one instruction, or a short sequence (flushed by out()) */
	u32 n;
	/* a pending rip-relative fixup in this instruction */
	u32 reloc_at, reloc_sym, reloc_type;
	i64 reloc_addend;
	bool has_reloc;
	i32 *slot_offset;     /* frame slots: offset from frame_reg */
	bool branch;          /* the pending instruction is a branch (or ends with one) */
	u32 fused;            /* it is fused with a jcc of that many bytes after it */
	u32 frame_reg;        /* rbp, or rsp (no frame pointer) */
};

static u32 hw(u32 r)
{
	return (r - 1) & 15;
}

static void b8(struct enc *e, u32 v)
{
	e->buf[e->n++] = (u8)v;
}

static void b32(struct enc *e, u32 v)
{
	for (int i = 0; i < 4; i++)
		b8(e, v >> (8 * i));
}

static void b64(struct enc *e, u64 v)
{
	for (int i = 0; i < 8; i++)
		b8(e, (u32)(v >> (8 * i)));
}

/* A REX prefix when needed (`force`: for the byte registers spl, bpl, sil, dil). */
static void rex(struct enc *e, bool w, u32 reg, u32 index, u32 base, bool force)
{
	u8 r = (u8)(0x40 | (w ? 8 : 0) | ((reg >> 3) & 1) << 2 | ((index >> 3) & 1) << 1 | ((base >> 3) & 1));
	if (r != 0x40 || force)
		b8(e, r);
}

/* The memory operand's registers and displacement (frame slots resolved). */
static void mem_parts(struct enc *e, const struct mop *m, u32 *base, u32 *index, i64 *disp)
{
	*base = m->reg;
	*index = m->index;
	*disp = m->imm;
	if (m->slot) {
		*base = e->frame_reg;
		*disp += e->slot_offset[m->slot - 1];
		if (m->reg) {
			*index = m->reg; /* slot + register: the register as an index */
		}
	}
}

/* Prefixes that depend on the operand: REX. Then the opcode, then modrm (+ sib, disp). */
static void modrm_reg(struct enc *e, u32 reg_field, u32 rm)
{
	b8(e, 0xc0 | (reg_field & 7) << 3 | (hw(rm) & 7)); /* (high bits are in REX) */
}

static void modrm_mem(struct enc *e, u32 reg_field, const struct mop *m, u32 imm_bytes)
{
	u32 base, index;
	i64 disp;
	mem_parts(e, m, &base, &index, &disp);
	u32 r = reg_field & 7;
	if (m->sym) {
		/* rip-relative */
		b8(e, 0x05 | r << 3);
		e->has_reloc = true;
		e->reloc_at = e->n;
		e->reloc_sym = m->sym - 1;
		e->reloc_addend = disp - 4 - imm_bytes;
		e->reloc_type = (m->flags & OF_TLS) ? R_X86_64_GOTTPOFF : (m->flags & OF_GOT) ? R_X86_64_REX_GOTPCRELX : R_X86_64_PC32;
		b32(e, 0);
		return;
	}
	if (!base && !index) {
		/* absolute disp32 (fs:0) */
		b8(e, 0x04 | r << 3);
		b8(e, 0x25);
		b32(e, (u32)disp);
		return;
	}
	/* rbp/r13 as a base always need a displacement; rsp/r12 always need a SIB byte */
	u32 mod = disp == 0 && base && (hw(base) & 7) != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
	if (!base)
		mod = 0;
	bool sib = index || !base || (hw(base) & 7) == 4;
	b8(e, mod << 6 | r << 3 | (sib ? 4 : hw(base) & 7));
	if (sib) {
		u32 ss = m->scale == 8 ? 3 : m->scale == 4 ? 2 : m->scale == 2 ? 1 : 0;
		if (m->slot && m->reg)
			ss = 0;
		b8(e, ss << 6 | (index ? hw(index) & 7 : 4) << 3 | (base ? hw(base) & 7 : 5));
	}
	if (!base)
		b32(e, (u32)disp);
	else if (mod == 1)
		b8(e, (u32)disp);
	else if (mod == 2)
		b32(e, (u32)disp);
}

static u32 mem_base(struct enc *e, const struct mop *m)
{
	u32 b, i;
	i64 d;
	mem_parts(e, m, &b, &i, &d);
	return b ? hw(b) : 0;
}

static u32 mem_index(struct enc *e, const struct mop *m)
{
	u32 b, i;
	i64 d;
	mem_parts(e, m, &b, &i, &d);
	return i ? hw(i) : 0;
}

/*
 * The generic "opcode reg, r/m" form: legacy prefix (0 = none), REX, opcode bytes, modrm.
 * `reg` is a register number or an opcode extension (/digit, then is_digit).
 */
static void rm_op(struct enc *e, u32 prefix, bool w, const u8 *opc, u32 nopc, u32 reg, bool is_digit, const struct mop *rm,
		  u32 imm_bytes, bool byte_regs)
{
	if (prefix)
		b8(e, prefix);
	u32 rf = is_digit ? reg : hw(reg);
	bool force = false;
	if (byte_regs) {
		if (!is_digit && hw(reg) >= 4 && hw(reg) < 8 && reg < XMM0)
			force = true;
		if (rm->kind == MO_REG && hw(rm->reg) >= 4 && hw(rm->reg) < 8 && rm->reg < XMM0)
			force = true;
	}
	if (rm->kind == MO_REG)
		rex(e, w, rf, 0, hw(rm->reg), force);
	else
		rex(e, w, rf, mem_index(e, rm), mem_base(e, rm), force);
	for (u32 i = 0; i < nopc; i++)
		b8(e, opc[i]);
	if (rm->kind == MO_REG)
		modrm_reg(e, rf, rm->reg);
	else
		modrm_mem(e, rf, rm, imm_bytes);
}

static void imm(struct enc *e, i64 v, u32 bytes)
{
	for (u32 i = 0; i < bytes; i++)
		b8(e, (u32)((u64)v >> (8 * i)));
}

static bool is_x(u32 r)
{
	return r >= XMM0;
}

/* The integer ALU group: add/or/and/sub/xor/cmp (opcode extension and base opcode). */
static void alu(struct enc *e, u32 digit, u8 size, const struct mop *dst, const struct mop *src)
{
	bool w = size == 8;
	u32 pre = size == 2 ? 0x66 : 0;
	if (src->kind == MO_IMM) {
		i64 v = src->imm;
		if (size == 1) {
			u8 o = 0x80;
			rm_op(e, pre, false, &o, 1, digit, true, dst, 1, true);
			imm(e, v, 1);
		} else if (v >= -128 && v <= 127) {
			u8 o = 0x83;
			rm_op(e, pre, w, &o, 1, digit, true, dst, 1, false);
			imm(e, v, 1);
		} else {
			u8 o = 0x81;
			rm_op(e, pre, w, &o, 1, digit, true, dst, size == 2 ? 2 : 4, false);
			imm(e, v, size == 2 ? 2 : 4);
		}
		return;
	}
	u8 base = (u8)(digit * 8);
	if (src->kind == MO_REG) {
		u8 o = (u8)(base + (size == 1 ? 0 : 1)); /* r/m op= reg */
		rm_op(e, pre, w, &o, 1, src->reg, false, dst, 0, size == 1);
	} else {
		u8 o = (u8)(base + (size == 1 ? 2 : 3)); /* reg op= r/m */
		rm_op(e, pre, w, &o, 1, dst->reg, false, src, 0, size == 1);
	}
}

static void sse(struct enc *e, u32 prefix, u8 opc, u32 reg, const struct mop *rm, bool w)
{
	u8 o[2] = { 0x0f, opc };
	rm_op(e, prefix, w, o, 2, reg, false, rm, 0, false);
}

/* mov in all its forms. */
static void enc_mov(struct enc *e, const struct mop *d, const struct mop *s)
{
	u8 size = d->size ? d->size : s->size;
	if (d->kind == MO_REG && s->kind == MO_REG) {
		if (d->reg == s->reg && !(size == 4 && !is_x(d->reg) && 0))
			return;
		if (is_x(d->reg) && is_x(s->reg)) {
			u8 o[2] = { 0x0f, 0x28 }; /* movaps */
			rm_op(e, 0, false, o, 2, d->reg, false, s, 0, false);
		} else if (is_x(d->reg)) {
			u8 o[2] = { 0x0f, 0x6e }; /* movd/movq xmm, r */
			rm_op(e, 0x66, size == 8, o, 2, d->reg, false, s, 0, false);
		} else if (is_x(s->reg)) {
			u8 o[2] = { 0x0f, 0x7e }; /* movd/movq r, xmm */
			rm_op(e, 0x66, size == 8, o, 2, s->reg, false, d, 0, false);
		} else {
			u8 o = 0x89;
			rm_op(e, 0, size == 8, &o, 1, s->reg, false, d, 0, false);
		}
		return;
	}
	if (d->kind == MO_REG && s->kind == MO_IMM) {
		u64 v = (u64)s->imm;
		if (size == 8 && (i64)v != (i64)(i32)v && (v >> 32)) {
			rex(e, true, 0, 0, hw(d->reg), false);
			b8(e, 0xb8 + (hw(d->reg) & 7));
			b64(e, v);
		} else if (size == 8 && (i64)v < 0) {
			u8 o = 0xc7;
			rm_op(e, 0, true, &o, 1, 0, true, d, 4, false);
			imm(e, (i64)v, 4);
		} else {
			rex(e, false, 0, 0, hw(d->reg), false);
			b8(e, 0xb8 + (hw(d->reg) & 7));
			b32(e, (u32)v);
		}
		return;
	}
	if (d->kind == MO_REG && s->kind == MO_MEM) {
		if (is_x(d->reg) && size == 16) {
			sse(e, 0, 0x10, d->reg, s, false); /* movups */
		} else if (is_x(d->reg)) {
			sse(e, size == 4 ? 0xf3 : 0xf2, 0x10, d->reg, s, false);
		} else if (size == 1 || size == 2) {
			u8 o[2] = { 0x0f, size == 1 ? 0xb6 : 0xb7 }; /* movzx */
			rm_op(e, 0, false, o, 2, d->reg, false, s, 0, false);
		} else {
			u8 o = 0x8b;
			rm_op(e, 0, size == 8, &o, 1, d->reg, false, s, 0, false);
		}
		return;
	}
	if (d->kind == MO_MEM && s->kind == MO_REG) {
		if (is_x(s->reg) && size == 16) {
			sse(e, 0, 0x11, s->reg, d, false); /* movups */
		} else if (is_x(s->reg)) {
			sse(e, size == 4 ? 0xf3 : 0xf2, 0x11, s->reg, d, false);
		} else {
			u8 o = size == 1 ? 0x88 : 0x89;
			rm_op(e, size == 2 ? 0x66 : 0, size == 8, &o, 1, s->reg, false, d, 0, size == 1);
		}
		return;
	}
	if (d->kind == MO_MEM && s->kind == MO_IMM) {
		u8 o = size == 1 ? 0xc6 : 0xc7;
		u32 ib = size == 1 ? 1 : size == 2 ? 2 : 4;
		rm_op(e, size == 2 ? 0x66 : 0, size == 8, &o, 1, 0, true, d, ib, false);
		imm(e, s->imm, ib);
		return;
	}
	fprintf(stderr, "xcc: internal error: unsupported move\n");
	abort();
}

struct fixup {
	u64 at;      /* the rel32 (or rel8) field */
	u32 block;
	bool is_short;
	const struct minst *m; /* the jump (forced long if its rel8 did not fit) */
};

struct emitter {
	struct cg *g;
	struct fixup *fix;
	u32 nfix, capfix;
	u64 start;
	i32 *slot_offset;
	u32 nsaved;
	u32 saved[8];
	u32 frame;   /* bytes below the saved registers */
	bool fp;     /* rbp is the frame pointer (else slots are rsp-relative) */
	bool branch_align; /* keep branches within 32-byte blocks */
	struct { u64 at; const struct minst *m; } *tables; /* jump tables in .rodata, relocated at the end */
	u32 ntables, captables;
	/* branch relaxation: block offsets of the previous pass, jumps that must stay long */
	u64 *prev_off, *cur_off;
	u32 cur_block;
	const struct minst *cur;
	const struct minst **forced;
	u32 nforced, capforced;
	bool red_zone; /* a leaf whose frame is below rsp: no rsp adjustment */
};

/*
 * Branches don't cross or end on a 32-byte boundary (Intel's JCC
 * erratum: such branches leave the decoded-uop cache, slowing loops on
 * Skylake-derived cores): multi-byte nops before them when needed. A
 * compare fused with the jcc after it is kept together with it.
 */
static void pad_branch(struct emitter *em, u32 len)
{
	if (!em->branch_align)
		return;
	u64 at = em->g->obj->sec[em->g->text].size;
	if ((at >> 5) == ((at + len) >> 5) || len > 32)
		return;
	static const u8 nops[9][9] = {
		{ 0x90 }, { 0x66, 0x90 }, { 0x0f, 0x1f, 0x00 }, { 0x0f, 0x1f, 0x40, 0x00 },
		{ 0x0f, 0x1f, 0x44, 0x00, 0x00 }, { 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00 },
		{ 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00 }, { 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
		{ 0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
	};
	for (u32 pad = 32 - (u32)(at & 31); pad;) {
		u32 k = pad > 9 ? 9 : pad;
		obj_append(em->g->obj, em->g->text, nops[k - 1], k, 1);
		pad -= k;
	}
}

/* The pending instruction into .text (a branch, or what is fused with one: padded first). Returns its offset. */
static u64 out_at(struct emitter *em, struct enc *e, bool branch, u32 fused)
{
	struct obj *o = em->g->obj;
	if (branch || fused)
		pad_branch(em, e->n + fused);
	u64 at = obj_append(o, em->g->text, e->buf, e->n, 1);
	if (e->has_reloc)
		obj_reloc(o, em->g->text, at + e->reloc_at, e->reloc_sym, e->reloc_type, e->reloc_addend);
	e->n = 0;
	e->has_reloc = false;
	return at;
}

static void out(struct emitter *em, struct enc *e)
{
	out_at(em, e, e->branch, e->fused);
	e->branch = false;
	e->fused = 0;
}

static u64 here(struct emitter *em)
{
	return em->g->obj->sec[em->g->text].size;
}

/*
 * A jump to a block (patched at the end): 2 bytes (rel8) when the
 * previous pass says the target is near, else 5 or 6 (rel32).
 */
static void jump_to(struct emitter *em, struct enc *e, int cc, u32 block)
{
	bool is_short = false;
	if (em->prev_off) {
		bool forced = false;
		for (u32 i = 0; i < em->nforced && !forced; i++)
			forced = em->forced[i] == em->cur;
		/* where we are, in the previous pass's terms; a margin for padding that may move */
		i64 here_then = (i64)em->prev_off[em->cur_block] + (i64)(here(em) + e->n - em->cur_off[em->cur_block]);
		i64 d = (i64)em->prev_off[block] - (here_then + 2);
		is_short = !forced && d >= -128 + 24 && d <= 127 - 24;
	}
	if (is_short) {
		b8(e, cc < 0 ? 0xeb : 0x70 + cc);
		b8(e, 0);
	} else if (cc < 0) {
		b8(e, 0xe9);
		b32(e, 0);
	} else {
		b8(e, 0x0f);
		b8(e, 0x80 + cc);
		b32(e, 0);
	}
	u32 rel = e->n - (is_short ? 1 : 4);
	u64 at = out_at(em, e, true, 0) + rel;
	if (em->nfix == em->capfix) {
		em->capfix = em->capfix ? em->capfix * 2 : 64;
		em->fix = xrealloc(em->fix, em->capfix * sizeof(*em->fix));
	}
	em->fix[em->nfix++] = (struct fixup) { at, block, is_short, em->cur };
}

static void patch32(struct emitter *em, u64 at, u64 target)
{
	u8 *t = em->g->obj->sec[em->g->text].data;
	i32 rel = (i32)(target - (at + 4));
	memcpy(t + at, &rel, 4);
}

/* A short local forward jump inside an expansion: returns the place to patch. */
static u64 local_jump(struct emitter *em, struct enc *e, int cc)
{
	if (cc < 0)
		b8(e, 0xe9);
	else {
		b8(e, 0x0f);
		b8(e, 0x80 + cc);
	}
	b32(e, 0);
	u32 rel = e->n - 4;
	return out_at(em, e, true, 0) + rel;
}

static struct mop R(u32 r, u8 size)
{
	return mreg(r, size, 0);
}

static struct mop M(u32 base, i64 disp, u8 size)
{
	return (struct mop) { .kind = MO_MEM, .reg = base, .imm = disp, .size = size };
}

static u8 dwarf_gpr(u32 reg)
{
	static const u8 gprs[] = { 0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15 };
	return gprs[hw(reg)];
}

static void epilogue(struct emitter *em, struct enc *e)
{
	if (!em->fp) {
		/* add rsp, frame; pop the saved registers */
		if (em->frame && !em->red_zone) {
			struct mop rsp = R(RSP, 8), f = mimm(em->frame, 8);
			alu(e, 0, 8, &rsp, &f);
		}
		for (u32 i = em->nsaved; i-- > 0;) {
			rex(e, false, 0, 0, hw(em->saved[i]), false);
			b8(e, 0x58 + (hw(em->saved[i]) & 7));
		}
		b8(e, 0xc3);
		e->branch = true;
		out(em, e);
		return;
	}
	if (em->nsaved || em->g->has_alloca) {
		/* lea rsp, [rbp - 8 * nsaved] */
		struct mop m = M(RBP, -8 * (i64)em->nsaved, 8);
		u8 o = 0x8d;
		rm_op(e, 0, true, &o, 1, RSP, false, &m, 0, false);
	} else if (em->frame) {
		struct mop m = M(RBP, 0, 8);
		u8 o = 0x8d;
		rm_op(e, 0, true, &o, 1, RSP, false, &m, 0, false);
	}
	u8 restored[6];
	for (u32 i = em->nsaved; i-- > 0;) {
		rex(e, false, 0, 0, hw(em->saved[i]), false);
		b8(e, 0x58 + (hw(em->saved[i]) & 7));
		restored[i] = (u8)e->n;
	}
	b8(e, 0x5d); /* pop rbp */
	u32 popped = e->n;
	b8(e, 0xc3);
	u64 at = out_at(em, e, true, 0);
	struct cg *g = em->g;
	if (g->ir->debug && !g->ir->interrupt) {
		cg_cfi(g, at, CFI_REMEMBER, 0, 0);
		for (u32 i = em->nsaved; i-- > 0;)
			cg_cfi(g, at + restored[i], CFI_RESTORE, dwarf_gpr(em->saved[i]), 0);
		cg_cfi(g, at + popped, CFI_RESTORE, dwarf_gpr(RBP), 0);
		cg_cfi(g, at + popped, CFI_CFA, dwarf_gpr(RSP), 8);
		cg_cfi(g, here(em), CFI_RESUME, 0, 0);
	}
}

/* An x87 instruction with a memory operand: opcode, /digit. */
static void fmem(struct emitter *em, struct enc *e, u8 opc, u32 digit, const struct mop *mem)
{
	rm_op(e, 0, false, &opc, 1, digit, true, mem, 0, false);
	out(em, e);
}

static void fbytes(struct emitter *em, struct enc *e, u8 a, u8 b)
{
	b8(e, a);
	b8(e, b);
	out(em, e);
}

/* A float constant in .rodata, as a memory operand. */
static struct mop fconst(struct emitter *em, float v)
{
	u64 off = cg_rodata(em->g, &v, 4, 4);
	return (struct mop) { .kind = MO_MEM, .sym = obj_section_symbol(em->g->obj, SEC_RODATA) + 1, .imm = (i64)off, .size = 4 };
}

/* st0 to integer d (truncating: the rounding control set to zero for the store), popped. */
static void fist_trunc(struct emitter *em, struct enc *e, u32 d, const struct mop *tmp)
{
	struct mop cw = *tmp, cw2 = *tmp, rd = R(d, 4), rw = R(d, 2), q = *tmp;
	cw.imm += 12;
	cw.size = 2;
	cw2.imm += 10;
	cw2.size = 2;
	fmem(em, e, 0xd9, 7, &cw);                 /* fnstcw [tmp + 12] */
	u8 movzx[2] = { 0x0f, 0xb7 };
	rm_op(e, 0, false, movzx, 2, d, false, &cw, 0, false);
	out(em, e);
	struct mop c = mimm(0x0c00, 4);
	alu(e, 1, 4, &rd, &c);                     /* or d, 0xc00: toward zero */
	out(em, e);
	u8 mv = 0x89;
	rm_op(e, 0x66, false, &mv, 1, d, false, &cw2, 0, false); /* mov [tmp + 10], d16 */
	out(em, e);
	(void)rw;
	fmem(em, e, 0xd9, 5, &cw2);                /* fldcw [tmp + 10] */
	fmem(em, e, 0xdf, 7, &q);                  /* fistp qword [tmp] */
	fmem(em, e, 0xd9, 5, &cw);                 /* fldcw [tmp + 12] */
}

static void x87_expand(struct emitter *em, struct enc *e, const struct minst *m)
{
	const struct mop *o = m->o;
	struct mop tmp = o[m->nops - 1];
	tmp.size = 16;
	switch (m->cc) {
	case X87_ADD: case X87_SUB: case X87_MUL: case X87_DIV: {
		static const u8 popop[] = { 0xc1, 0xe9, 0xc9, 0xf9 }; /* faddp/fsubp/fmulp/fdivp st1, st0: st1 = st1 op st0 */
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);           /* fld tbyte */
		enc_mov(e, &tmp, &o[2]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fbytes(em, e, 0xde, popop[m->cc - X87_ADD]);
		fmem(em, e, 0xdb, 7, &tmp);           /* fstp tbyte */
		enc_mov(e, &o[0], &tmp);
		break;
	}
	case X87_NEG:
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fbytes(em, e, 0xd9, 0xe0);            /* fchs */
		fmem(em, e, 0xdb, 7, &tmp);
		enc_mov(e, &o[0], &tmp);
		break;
	case X87_CMP:
		/* st0 = o0, st1 = o1: fucomip sets the flags as ucomis o0, o1 would */
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		enc_mov(e, &tmp, &o[0]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fbytes(em, e, 0xdf, 0xe9);            /* fucomip st, st1 */
		fbytes(em, e, 0xdd, 0xd8);            /* fstp st0 */
		break;
	case X87_LOAD:
		fmem(em, e, 0xdb, 5, &o[1]);
		fmem(em, e, 0xdb, 7, &tmp);
		enc_mov(e, &o[0], &tmp);
		break;
	case X87_STORE:
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fmem(em, e, 0xdb, 7, &o[0]);
		break;
	case X87_FROMI:
	case X87_FROMU: {
		struct mop t = tmp;
		t.size = o[1].size;
		enc_mov(e, &t, &o[1]);
		out(em, e);
		if (o[1].size == 4)
			fmem(em, e, 0xdb, 0, &tmp);       /* fild dword */
		else
			fmem(em, e, 0xdf, 5, &tmp);       /* fild qword */
		if (m->cc == X87_FROMU) {
			/* as signed; if the top bit was set, + 2^64 */
			struct mop rs = R(o[1].reg, 8);
			u8 testo = 0x85;
			rm_op(e, 0, true, &testo, 1, o[1].reg, false, &rs, 0, false);
			u64 skip = local_jump(em, e, CC_NS);
			struct mop c = fconst(em, 18446744073709551616.0f);
			fmem(em, e, 0xd8, 0, &c);         /* fadd dword */
			patch32(em, skip, here(em));
		}
		fmem(em, e, 0xdb, 7, &tmp);
		enc_mov(e, &o[0], &tmp);
		break;
	}
	case X87_TOI: {
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fist_trunc(em, e, o[0].reg, &tmp);
		struct mop d = R(o[0].reg, o[0].size == 8 ? 8 : 4), t = tmp;
		t.size = d.size;
		enc_mov(e, &d, &t);
		break;
	}
	case X87_TOU: {
		/* below 2^63 directly; else of x - 2^63, then the top bit set */
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		struct mop c = fconst(em, 9223372036854775808.0f);
		fmem(em, e, 0xd9, 0, &c);                 /* fld dword 2^63 */
		fbytes(em, e, 0xdf, 0xe9);                /* fucomip: 2^63 vs x (popped) */
		u64 big = local_jump(em, e, CC_BE);       /* 2^63 <= x */
		struct mop d = R(o[0].reg, 8), t = tmp;
		t.size = 8;
		fist_trunc(em, e, o[0].reg, &tmp);
		enc_mov(e, &d, &t);
		out(em, e);
		u64 done = local_jump(em, e, -1);
		patch32(em, big, here(em));
		c = fconst(em, 9223372036854775808.0f);
		fmem(em, e, 0xd8, 4, &c);                 /* fsub dword 2^63 */
		fist_trunc(em, e, o[0].reg, &tmp);
		enc_mov(e, &d, &t);
		out(em, e);
		u8 btc[2] = { 0x0f, 0xba };               /* btc d, 63 */
		rm_op(e, 0, true, btc, 2, 7, true, &d, 1, false);
		b8(e, 63);
		out(em, e);
		patch32(em, done, here(em));
		return;
	}
	case X87_FROMF: {
		struct mop t = tmp;
		t.size = o[1].size;
		enc_mov(e, &t, &o[1]);
		out(em, e);
		fmem(em, e, o[1].size == 4 ? 0xd9 : 0xdd, 0, &tmp); /* fld dword/qword */
		fmem(em, e, 0xdb, 7, &tmp);
		enc_mov(e, &o[0], &tmp);
		break;
	}
	case X87_TOF: {
		enc_mov(e, &tmp, &o[1]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		fmem(em, e, o[0].size == 4 ? 0xd9 : 0xdd, 3, &tmp); /* fstp dword/qword */
		struct mop t = tmp;
		t.size = o[0].size;
		enc_mov(e, &o[0], &t);
		break;
	}
	case X87_RET:
		enc_mov(e, &tmp, &o[0]);
		out(em, e);
		fmem(em, e, 0xdb, 5, &tmp);
		return;
	case X87_POP:
		fmem(em, e, 0xdb, 7, &tmp);
		enc_mov(e, &o[0], &tmp);
		break;
	}
	out(em, e);
}

static void locked_atomic(struct enc *e, const struct mop *mem, const struct mop *reg, u8 size, u8 opcode)
{
	u8 bytes[2] = { 0x0f, (u8)(opcode + (size != 1)) };
	b8(e, 0xf0);
	rm_op(e, size == 2 ? 0x66 : 0, size == 8, bytes, 2, reg->reg, false, mem, 0, size == 1);
}

static void encode_atomic(struct enc *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u8 size = o[1].size, op = m->cc;
	if (op == AT_SIGNAL_FENCE)
		return;
	if (op == AT_FENCE) {
		if (o[4].imm == MO_SEQ_CST) {
			b8(e, 0x0f);
			b8(e, 0xae);
			b8(e, 0xf0); /* mfence */
		}
		return;
	}
	if (op == AT_LOAD) {
		enc_mov(e, &o[0], &o[1]);
		return;
	}
	if (op == AT_STORE && o[4].imm != MO_SEQ_CST) {
		enc_mov(e, &o[1], &o[2]);
		return;
	}
	if (op == AT_EXCHANGE || op == AT_STORE) {
		enc_mov(e, &o[0], &o[2]);
		u8 xchg = size == 1 ? 0x86 : 0x87;
		rm_op(e, size == 2 ? 0x66 : 0, size == 8, &xchg, 1, o[0].reg, false, &o[1], 0, size == 1);
		return;
	}
	if (!o[0].reg && op >= AT_ADD && op <= AT_XOR) {
		static const u8 digit[] = { [AT_ADD] = 0, [AT_SUB] = 5, [AT_AND] = 4, [AT_OR] = 1, [AT_XOR] = 6 };
		b8(e, 0xf0);
		alu(e, digit[op], size, &o[1], &o[2]);
		return;
	}
	if (op == AT_ADD || op == AT_SUB) {
		enc_mov(e, &o[0], &o[2]);
		if (op == AT_SUB) {
			u8 neg = size == 1 ? 0xf6 : 0xf7;
			rm_op(e, size == 2 ? 0x66 : 0, size == 8, &neg, 1, 3, true, &o[0], 0, size == 1);
		}
		locked_atomic(e, &o[1], &o[0], size, 0xc0); /* xadd */
		return;
	}
	const struct mop acc = R(RAX, size);
	if (op == AT_CAS) {
		enc_mov(e, &acc, &o[3]);
		locked_atomic(e, &o[1], &o[2], size, 0xb0); /* cmpxchg */
		b8(e, 0x74); /* je: expected is updated only on failure */
		u32 skip = e->n;
		b8(e, 0);
		enc_mov(e, &o[3], &acc);
		e->buf[skip] = (u8)(e->n - skip - 1);
		const struct mop byte = R(o[0].reg, 1);
		const u8 setz[] = { 0x0f, 0x94 };
		rm_op(e, 0, false, setz, 2, 0, true, &byte, 0, true);
		return;
	}
	enc_mov(e, &acc, &o[1]);
	u32 retry = e->n;
	enc_mov(e, &o[0], &acc);
	u32 digit = op == AT_OR ? 1 : op == AT_XOR ? 6 : 4;
	alu(e, digit, size, &o[0], &o[2]);
	if (op == AT_NAND) {
		u8 not = size == 1 ? 0xf6 : 0xf7;
		rm_op(e, size == 2 ? 0x66 : 0, size == 8, &not, 1, 2, true, &o[0], 0, size == 1);
	}
	locked_atomic(e, &o[1], &o[0], size, 0xb0);
	b8(e, 0x75);
	b8(e, retry - e->n - 1);
	enc_mov(e, &o[0], &acc);
}

static void encode_kernel(struct enc *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u8 aux = (u8)o[3].imm;
	switch (m->cc) {
	case K_RELAX:
		b8(e, 0xf3);
		b8(e, 0x90); /* pause */
		break;
	case K_IO_FENCE:
		b8(e, 0x0f);
		b8(e, 0xae);
		b8(e, 0xf0);
		break;
	case K_IRQ_SAVE:
		b8(e, 0x9c); /* pushfq */
		b8(e, 0xfa); /* cli */
		rex(e, false, 0, 0, hw(o[0].reg), false);
		b8(e, 0x58 + (hw(o[0].reg) & 7));
		break;
	case K_IRQ_RESTORE:
		rex(e, false, 0, 0, hw(o[1].reg), false);
		b8(e, 0x50 + (hw(o[1].reg) & 7));
		b8(e, 0x9d); /* popfq */
		break;
	case K_IRQ_DISABLE:
		b8(e, 0xfa);
		break;
	case K_IRQ_ENABLE:
		b8(e, 0xfb);
		break;
	case K_WAIT:
		b8(e, 0xf4);
		break;
	case K_X86_IN: case K_X86_OUT:
		if (aux == 2)
			b8(e, 0x66);
		b8(e, (m->cc == K_X86_IN ? 0xec : 0xee) + (aux != 1));
		break;
	case K_X86_READ_CR: case K_X86_WRITE_CR: {
		bool write = m->cc == K_X86_WRITE_CR;
		const u8 bytes[] = { 0x0f, write ? 0x22 : 0x20 };
		rm_op(e, 0, false, bytes, 2, RAX + aux, false, &o[write], 0, false);
		break;
	}
	case K_X86_INVLPG: {
		const u8 bytes[] = { 0x0f, 0x01 };
		const struct mop addr = M(o[1].reg, 0, 8);
		rm_op(e, 0, false, bytes, 2, 7, true, &addr, 0, false);
		break;
	}
	case K_X86_RDMSR: case K_X86_WRMSR:
		b8(e, 0x0f);
		b8(e, m->cc == K_X86_RDMSR ? 0x32 : 0x30);
		break;
	default:
		abort();
	}
}

static void encode(struct emitter *em, struct enc *e, const struct minst *m, u32 block, u32 next_block)
{
	struct cg *g = em->g;
	const struct mop *o = m->o;
	switch (m->op) {
	case MOP_ASM:
		out(em, e);
		cg_emit_asm(g, m);
		return;
	case X_KERNEL:
		encode_kernel(e, m);
		break;
	case X_ATOMIC:
		encode_atomic(e, m);
		break;
	case X_MOV:
		if (o[0].kind == MO_MEM && o[0].reg == RSP && 0)
			break;
		enc_mov(e, &o[0], &o[1]);
		break;
	case X_MOVZX:
	case X_MOVSX: {
		u8 ss = o[1].size, ds = o[0].size;
		if (m->op == X_MOVSX && ss == 4) {
			u8 opc = 0x63; /* movsxd */
			rm_op(e, 0, true, &opc, 1, o[0].reg, false, &o[1], 0, false);
		} else if (m->op == X_MOVZX && ss == 4) {
			struct mop d = o[0];
			d.size = 4;
			enc_mov(e, &d, &o[1]);
			break;
		} else {
			u8 opc[2] = { 0x0f, (u8)((m->op == X_MOVZX ? 0xb6 : 0xbe) + (ss == 2)) };
			rm_op(e, 0, ds == 8, opc, 2, o[0].reg, false, &o[1], 0, ss == 1);
		}
		break;
	}
	case X_LEA: {
		u8 opc = 0x8d;
		struct mop s = o[1];
		s.kind = MO_MEM;
		rm_op(e, 0, o[0].size != 4, &opc, 1, o[0].reg, false, &s, 0, false);
		break;
	}
	case X_ADD: case X_SUB: case X_AND: case X_OR: case X_XOR: {
		static const u8 digits[] = { [X_ADD - X_ADD] = 0, [X_SUB - X_ADD] = 5, [X_AND - X_ADD] = 4, [X_OR - X_ADD] = 1,
					     [X_XOR - X_ADD] = 6 };
		alu(e, digits[m->op - X_ADD], o[0].size, &o[0], &o[2]);
		break;
	}
	case X_IMUL: {
		u8 opc[2] = { 0x0f, 0xaf };
		rm_op(e, 0, o[0].size == 8, opc, 2, o[0].reg, false, &o[2], 0, false);
		break;
	}
	case X_IMUL3: {
		i64 v = o[2].imm;
		bool small = v >= -128 && v <= 127;
		u8 opc = small ? 0x6b : 0x69;
		rm_op(e, 0, o[0].size == 8, &opc, 1, o[0].reg, false, &o[1], small ? 1 : 4, false);
		imm(e, v, small ? 1 : 4);
		break;
	}
	case X_BSF: case X_BSR: case X_POPCNT: {
		u8 opc[2] = { 0x0f, m->op == X_BSF ? 0xbc : m->op == X_BSR ? 0xbd : 0xb8 };
		rm_op(e, m->op == X_POPCNT ? 0xf3 : 0, o[0].size == 8, opc, 2, o[0].reg, false, &o[1], 0, false);
		break;
	}
	case X_BSWAP: {
		u32 hr = hw(o[0].reg);
		if (o[0].size == 8 || hr >= 8)
			b8(e, 0x40 | (o[0].size == 8 ? 8 : 0) | (hr >> 3));
		b8(e, 0x0f);
		b8(e, (u8)(0xc8 + (hr & 7)));
		break;
	}
	case X_NEG:
	case X_NOT: {
		u8 opc = 0xf7;
		rm_op(e, 0, o[0].size == 8, &opc, 1, m->op == X_NEG ? 3 : 2, true, &o[0], 0, false);
		break;
	}
	case X_SHL: case X_SAR: case X_SHR: {
		u32 digit = m->op == X_SHL ? 4 : m->op == X_SAR ? 7 : 5;
		if (o[2].kind == MO_IMM) {
			u8 opc = 0xc1;
			rm_op(e, 0, o[0].size == 8, &opc, 1, digit, true, &o[0], 1, false);
			imm(e, o[2].imm, 1);
		} else {
			u8 opc = 0xd3;
			rm_op(e, 0, o[0].size == 8, &opc, 1, digit, true, &o[0], 0, false);
		}
		break;
	}
	case X_CMP:
		alu(e, 7, o[0].size, &o[0], &o[1]);
		break;
	case X_TEST: {
		u8 opc = o[0].size == 1 ? 0x84 : 0x85;
		rm_op(e, o[0].size == 2 ? 0x66 : 0, o[0].size == 8, &opc, 1, o[1].reg, false, &o[0], 0, o[0].size == 1);
		break;
	}
	case X_SETCC: {
		u8 opc[2] = { 0x0f, (u8)(0x90 + m->cc) };
		struct mop d = o[0];
		rm_op(e, 0, false, opc, 2, 0, true, &d, 0, true);
		break;
	}
	case X_CMOV: {
		u8 opc[2] = { 0x0f, (u8)(0x40 + m->cc) };
		rm_op(e, 0, o[0].size == 8, opc, 2, o[0].reg, false, &o[2], 0, false);
		break;
	}
	case X_JCC:
		jump_to(em, e, m->cc, (u32)o[0].imm);
		return;
	case X_JMP:
		if ((u32)o[0].imm == next_block)
			return;
		jump_to(em, e, -1, (u32)o[0].imm);
		return;
	case X_CALL:
		if (o[0].kind == MO_SYM) {
			b8(e, 0xe8);
			e->has_reloc = true;
			e->reloc_at = e->n;
			e->reloc_sym = o[0].sym - 1;
			e->reloc_type = R_X86_64_PLT32;
			e->reloc_addend = -4;
			b32(e, 0);
		} else {
			u8 opc = 0xff;
			rm_op(e, 0, false, &opc, 1, 2, true, &o[0], 0, false);
		}
		break;
	case X_RET:
		epilogue(em, e);
		return;
	case X_UD2:
		b8(e, 0x0f);
		b8(e, 0x0b);
		break;
	case X_MULHI: {
		u8 opc = 0xf7;
		rm_op(e, 0, o[0].size == 8, &opc, 1, 4, true, &o[2], 0, false);
		break;
	}
	case X_DIV: {
		u8 size = o[3].size;
		if (m->cc) {
			if (size == 8)
				b8(e, 0x48);
			b8(e, 0x99); /* cqo / cdq */
		} else {
			/* xor edx, edx */
			b8(e, 0x31);
			b8(e, 0xd2);
		}
		u8 opc = 0xf7;
		rm_op(e, 0, size == 8, &opc, 1, m->cc ? 7 : 6, true, &o[3], 0, false);
		break;
	}
	case X_SPLAT:
		sse(e, 0x66, 0x70, o[0].reg, &o[1], false); /* pshufd xmm, xmm, 0x44 */
		b8(e, 0x44);
		break;
	case X_FADD: case X_FSUB: case X_FMUL: case X_FDIV: {
		static const u8 opcs[] = { 0x58, 0x5c, 0x59, 0x5e };
		sse(e, o[0].size == 4 ? 0xf3 : o[0].size == 16 ? 0x66 : 0xf2, opcs[m->op - X_FADD], o[0].reg, &o[2], false);
		break;
	}
	case X_UCOMI:
		sse(e, o[0].size == 4 ? 0 : 0x66, 0x2e, o[0].reg, &o[1], false);
		break;
	case X_FSQRT:
		/* Scalar SSE2 preserves the upper lanes, introducing a false
		 * dependence when the allocator recycles a busy destination. */
		if (o[0].reg != o[1].reg && g->blocks[block].loop_depth)
			sse(e, 0, 0x57, o[0].reg, &o[0], false);
		sse(e, o[0].size == 4 ? 0xf3 : 0xf2, 0x51, o[0].reg, &o[1], false); /* sqrtsd/sqrtss */
		break;
	case X_FXOR:
		sse(e, 0, 0x57, o[0].reg, &o[2], false); /* xorps */
		break;
	case X_FZERO:
		sse(e, 0, 0x57, o[0].reg, &o[0], false);
		break;
	case X_CVTI2F:
		/* pxor first would break the dependency; plain cvtsi2s* is enough */
		sse(e, o[0].size == 4 ? 0xf3 : 0xf2, 0x2a, o[0].reg, &o[1], o[1].size == 8);
		break;
	case X_CVTF2I:
		sse(e, o[1].size == 4 ? 0xf3 : 0xf2, 0x2c, o[0].reg, &o[1], o[0].size == 8);
		break;
	case X_CVTF2F:
		sse(e, o[1].size == 4 ? 0xf3 : 0xf2, 0x5a, o[0].reg, &o[1], false);
		break;
	case X_U2F: {
		/* u64 to float: if the top bit is set, convert (s >> 1 | s & 1) and double it */
		u32 d = o[0].reg, src = o[1].reg, t = o[2].reg;
		u8 fp = o[0].size == 4 ? 0xf3 : 0xf2;
		struct mop rs = R(src, 8), rd = R(d, o[0].size), rt = R(t, 8);
		u8 testo = 0x85;
		rm_op(e, 0, true, &testo, 1, src, false, &rs, 0, false);
		u64 big = local_jump(em, e, CC_S);
		sse(e, fp, 0x2a, d, &rs, true);
		u64 done = local_jump(em, e, -1);
		patch32(em, big, here(em));
		enc_mov(e, &rt, &rs);
		u8 sh = 0xd1; /* shr t, 1: the bit shifted out is in CF */
		rm_op(e, 0, true, &sh, 1, 5, true, &rt, 0, false);
		u64 skip = local_jump(em, e, CC_AE);
		struct mop one = mimm(1, 8);
		alu(e, 1, 8, &rt, &one);
		out(em, e);
		patch32(em, skip, here(em));
		sse(e, fp, 0x2a, d, &rt, true);
		sse(e, fp, 0x58, d, &rd, false); /* d += d */
		out(em, e);
		patch32(em, done, here(em));
		return;
	}
	case X_F2U: {
		/* float to u64: below 2^63 directly; else convert s - 2^63 and set the top bit */
		u32 d = o[0].reg, src = o[1].reg, t = o[2].reg;
		u8 sz = o[1].size;
		u8 fp = sz == 4 ? 0xf3 : 0xf2;
		u8 lim[8];
		if (sz == 4) {
			float f = 9223372036854775808.0f;
			memcpy(lim, &f, 4);
		} else {
			double v = 9223372036854775808.0;
			memcpy(lim, &v, 8);
		}
		u64 off = cg_rodata(g, lim, sz, sz);
		struct mop c = { .kind = MO_MEM, .sym = obj_section_symbol(g->obj, SEC_RODATA) + 1, .imm = (i64)off, .size = sz };
		struct mop rt = R(t, sz), rs = R(src, sz), rd = R(d, 8);
		sse(e, sz == 4 ? 0 : 0x66, 0x2e, src, &c, false); /* ucomis s, 2^63 */
		out(em, e);
		u64 big = local_jump(em, e, CC_AE);
		sse(e, fp, 0x2c, d, &rs, true);
		u64 done = local_jump(em, e, -1);
		patch32(em, big, here(em));
		sse(e, 0, 0x28, t, &rs, false); /* movaps t, s */
		sse(e, fp, 0x5c, t, &c, false); /* t -= 2^63 */
		sse(e, fp, 0x2c, d, &rt, true);
		u8 btc[2] = { 0x0f, 0xba };     /* btc d, 63 */
		rm_op(e, 0, true, btc, 2, 7, true, &rd, 1, false);
		imm(e, 63, 1);
		out(em, e);
		patch32(em, done, here(em));
		return;
	}
	case X_REPMOVSB:
		b8(e, 0xf3);
		b8(e, 0xa4);
		break;
	case X_REPSTOSB:
		b8(e, 0xf3);
		b8(e, 0xaa);
		break;
	case X_ALLOCA: {
		/* size rounded up to 16, then rsp -= size; the block is above the outgoing arguments */
		u32 d = o[0].reg, s = o[1].reg;
		struct mop rd = R(d, 8), rs = R(s, 8), rsp = R(RSP, 8);
		struct mop add = M(s, 15, 8);
		u8 lea = 0x8d;
		rm_op(e, 0, true, &lea, 1, d, false, &add, 0, false);
		struct mop mask = mimm(-16, 8);
		alu(e, 4, 8, &rd, &mask);
		alu(e, 5, 8, &rsp, &rd); /* sub rsp, d */
		(void)rs;
		struct mop at = M(RSP, g->outgoing, 8);
		rm_op(e, 0, true, &lea, 1, d, false, &at, 0, false);
		break;
	}
	case X_TLSADD: {
		/* add d, fs:[0] */
		b8(e, 0x64);
		struct mop fs = { .kind = MO_MEM, .size = 8 };
		u8 opc = 0x03;
		rm_op(e, 0, true, &opc, 1, o[0].reg, false, &fs, 0, false);
		break;
	}
	case X_VASTART: {
		/* gp_offset, fp_offset, overflow_arg_area = rbp + 16 + named stack, reg_save_area */
		u32 ap = o[0].reg, t = o[4].reg;
		struct xs *x = X(g);
		struct mop gp = M(ap, 0, 4), fp = M(ap, 4, 4);
		struct mop gi = mimm(o[1].imm, 4), fi = mimm(o[2].imm, 4);
		enc_mov(e, &gp, &gi);
		enc_mov(e, &fp, &fi);
		struct mop rt = R(t, 8);
		struct mop ovf = { .kind = MO_MEM, .slot = x->incoming, .imm = o[3].imm, .size = 8 };
		u8 lea = 0x8d;
		rm_op(e, 0, true, &lea, 1, t, false, &ovf, 0, false);
		struct mop a8 = M(ap, 8, 8);
		enc_mov(e, &a8, &rt);
		out(em, e);
		struct mop sa = { .kind = MO_MEM, .slot = x->save_area, .size = 8 };
		rm_op(e, 0, true, &lea, 1, t, false, &sa, 0, false);
		struct mop a16 = M(ap, 16, 8);
		enc_mov(e, &a16, &rt);
		break;
	}
	case X_VAARG: {
		/* o0 = address of the next argument; o2: scratch */
		u32 d = o[0].reg, ap = o[1].reg, t = o[2].reg;
		bool f = m->cc;
		struct mop off = M(ap, f ? 4 : 0, 4), rt = R(t, 4), rt8 = R(t, 8), rd = R(d, 8);
		enc_mov(e, &rt, &off);
		struct mop lim = mimm(f ? 176 : 48, 4);
		alu(e, 7, 4, &rt, &lim);
		u64 j1 = local_jump(em, e, CC_AE);
		struct mop sav = M(ap, 16, 8);
		enc_mov(e, &rd, &sav);
		alu(e, 0, 8, &rd, &rt8);
		struct mop step = mimm(f ? 16 : 8, 4);
		alu(e, 0, 4, &rt, &step);
		enc_mov(e, &off, &rt);
		u64 j2 = local_jump(em, e, -1);
		patch32(em, j1, here(em));
		struct mop ovf = M(ap, 8, 8);
		enc_mov(e, &rd, &ovf);
		struct mop next = M(d, 8, 8);
		u8 lea = 0x8d;
		rm_op(e, 0, true, &lea, 1, t, false, &next, 0, false);
		enc_mov(e, &ovf, &rt8);
		out(em, e);
		patch32(em, j2, here(em));
		return;
	}
	case X_VAAGG: {
		/* an aggregate: from the register save area when its eightbytes fit, else from the overflow area */
		u32 ap = o[0].reg, dst = o[1].reg, t = o[2].reg, u = o[3].reg, w = o[6].reg;
		u32 size = (u32)o[4].imm, align = (u32)(o[4].imm >> 32);
		i64 layout = o[5].imm;
		struct mop rt = R(t, 8), rt4 = R(t, 4), ru4 = R(u, 4);
		u64 jovf = 0, jend = 0;
		bool regs = layout >= 0;
		if (regs) {
			u32 n = (u32)(layout >> 8 & 3), nint = 0, nsse = 0;
			u8 cl[2] = { (u8)(layout & 15), (u8)(layout >> 4 & 15) };
			for (u32 k = 0; k < n; k++)
				cl[k] == CL_INT ? nint++ : nsse++;
			struct mop gp = M(ap, 0, 4), fp = M(ap, 4, 4);
			enc_mov(e, &rt4, &gp);
			struct mop limg = mimm(48 - 8 * nint, 4);
			alu(e, 7, 4, &rt4, &limg);
			out(em, e);
			jovf = local_jump(em, e, CC_A);
			enc_mov(e, &ru4, &fp);
			struct mop limf = mimm(176 - 16 * nsse, 4);
			alu(e, 7, 4, &ru4, &limf);
			out(em, e);
			u64 jovf2 = local_jump(em, e, CC_A);
			/* t = gp offset, u = fp offset: copy each eightbyte from save + offset */
			u32 gi = 0, si = 0;
			for (u32 k = 0; k < n; k++) {
				struct mop rw = R(w, 8);
				struct mop sav = M(ap, 16, 8);
				enc_mov(e, &rw, &sav);
				struct mop src = { .kind = MO_MEM, .reg = w, .index = cl[k] == CL_INT ? t : u, .scale = 1,
						   .imm = cl[k] == CL_INT ? 8 * gi : 16 * si, .size = 8 };
				enc_mov(e, &rw, &src);
				struct mop d8 = M(dst, 8 * k, 8);
				if (size - 8 * k >= 8) {
					enc_mov(e, &d8, &rw);
				} else {
					for (u32 at = 0; at < size - 8 * k; at++) {
						struct mop db = M(dst, 8 * k + at, 1), wb = R(w, 1);
						rm_op(e, 0, false, (u8[]) { 0x88 }, 1, w, false, &db, 0, true);
						(void)wb;
						u8 sh = 0xc1;
						rm_op(e, 0, true, &sh, 1, 5, true, &rw, 1, false);
						imm(e, 8, 1);
					}
				}
				out(em, e);
				if (cl[k] == CL_INT)
					gi++;
				else
					si++;
			}
			struct mop ig = mimm(8 * nint, 4), is = mimm(16 * nsse, 4);
			alu(e, 0, 4, &rt4, &ig);
			alu(e, 0, 4, &ru4, &is);
			enc_mov(e, &gp, &rt4);
			enc_mov(e, &fp, &ru4);
			out(em, e);
			jend = local_jump(em, e, -1);
			patch32(em, jovf, here(em));
			patch32(em, jovf2, here(em));
		}
		/* the overflow area: aligned, then the whole object */
		struct mop ovf = M(ap, 8, 8);
		enc_mov(e, &rt, &ovf);
		if (align > 8) {
			struct mop add = M(t, align - 1, 8);
			u8 lea = 0x8d;
			rm_op(e, 0, true, &lea, 1, t, false, &add, 0, false);
			struct mop mask = mimm(-(i64)align, 8);
			alu(e, 4, 8, &rt, &mask);
		}
		for (u32 at = 0; at < size;) {
			u8 k = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
			struct mop s = M(t, at, k), dd = M(dst, at, k), r = R(u, k);
			enc_mov(e, &r, &s);
			enc_mov(e, &dd, &r);
			out(em, e);
			at += k;
		}
		struct mop nx = M(t, (size + 7) / 8 * 8, 8);
		u8 lea = 0x8d;
		rm_op(e, 0, true, &lea, 1, t, false, &nx, 0, false);
		enc_mov(e, &ovf, &rt);
		out(em, e);
		if (regs)
			patch32(em, jend, here(em));
		return;
	}
	case X_X87:
		x87_expand(em, e, m);
		return;
	case X_JTAB: {
		/*
		 * lea t1, [rip + table]; movsxd t2, [t1 + idx * 4]; add t2, t1; jmp t2
		 * (entries: target - table, 32 bits; relocated once the blocks are placed)
		 */
		u32 n = m->nops - 3;
		u64 at = UINT64_MAX;
		for (u32 t = 0; t < em->ntables; t++)
			if (em->tables[t].m == m)
				at = em->tables[t].at; /* (an earlier pass made it) */
		if (at == UINT64_MAX) {
			at = obj_append(g->obj, SEC_RODATA, NULL, 4 * (u64)n, 4);
			if (em->ntables == em->captables) {
				em->captables = em->captables ? em->captables * 2 : 8;
				em->tables = xrealloc(em->tables, em->captables * sizeof(*em->tables));
			}
			em->tables[em->ntables].at = at;
			em->tables[em->ntables++].m = m;
		}
		u32 t1 = o[1].reg, t2 = o[2].reg;
		struct mop tab = { .kind = MO_MEM, .sym = obj_section_symbol(g->obj, SEC_RODATA) + 1, .imm = (i64)at, .size = 8 };
		u8 lea = 0x8d;
		rm_op(e, 0, true, &lea, 1, t1, false, &tab, 0, false);
		out(em, e);
		struct mop ent = { .kind = MO_MEM, .reg = t1, .index = o[0].reg, .scale = 4, .size = 4 };
		u8 sx = 0x63;
		rm_op(e, 0, true, &sx, 1, t2, false, &ent, 0, false);
		struct mop r1 = R(t1, 8), r2 = R(t2, 8);
		alu(e, 0, 8, &r2, &r1);
		out(em, e);
		u8 ff = 0xff; /* jmp t2 */
		rm_op(e, 0, false, &ff, 1, 4, true, &r2, 0, false);
		e->branch = true;
		out(em, e);
		return;
	}
	case X_XCHG:
		if (m->cc == RC_FLOAT) {
			/* xorps a, b; xorps b, a; xorps a, b */
			struct mop a = R(o[0].reg, 8), b = R(o[1].reg, 8);
			sse(e, 0, 0x57, o[0].reg, &b, false);
			sse(e, 0, 0x57, o[1].reg, &a, false);
			sse(e, 0, 0x57, o[0].reg, &b, false);
		} else {
			u8 opc = 0x87;
			rm_op(e, 0, true, &opc, 1, o[0].reg, false, &o[1], 0, false);
		}
		break;
	default:
		fprintf(stderr, "xcc: internal error: cannot encode %s\n", x86_op_name(m->op));
		abort();
	}
	(void)block;
	out(em, e);
}

/* A hardware frame is followed by a normal System V call into the C
 * body. It preserves callee-saved registers. The wrapper saves the rest. */
static void interrupt_entry(struct emitter *em, struct enc *e, bool error)
{
	static const u32 saved[] = { RAX, RCX, RDX, RSI, RDI, R8, R9, R10, R11, RBX };
	enum { SAVE_BYTES = sizeof(saved) / sizeof(saved[0]) * 8 };
	for (u32 i = 0; i < sizeof(saved) / sizeof(saved[0]); i++) {
		rex(e, false, 0, 0, hw(saved[i]), false);
		b8(e, 0x50 + (hw(saved[i]) & 7));
	}
	struct mop sp = R(RSP, 8), anchor = R(RBX, 8);
	enc_mov(e, &anchor, &sp);
	struct mop frame = M(RBX, SAVE_BYTES + (error ? 8 : 0), 8);
	u8 lea = 0x8d;
	rm_op(e, 0, true, &lea, 1, RDI, false, &frame, 0, false);
	if (error) {
		struct mop code = M(RBX, SAVE_BYTES, 8), dst = R(RSI, 8);
		enc_mov(e, &dst, &code);
	}
	struct mop mask = mimm(-16, 8);
	alu(e, 4, 8, &sp, &mask);
	b8(e, 0xfc); /* cld: the System V ABI requires DF clear */
	b8(e, 0xe8);
	u32 call = e->n;
	b32(e, 0);
	enc_mov(e, &sp, &anchor);
	for (u32 i = sizeof(saved) / sizeof(saved[0]); i-- > 0;) {
		rex(e, false, 0, 0, hw(saved[i]), false);
		b8(e, 0x58 + (hw(saved[i]) & 7));
	}
	if (error) {
		struct mop bytes = mimm(8, 1);
		alu(e, 0, 8, &sp, &bytes);
	}
	b8(e, 0x48);
	b8(e, 0xcf); /* iretq */
	u32 disp = e->n - call - 4;
	for (u32 i = 0; i < 4; i++)
		e->buf[call + i] = (u8)(disp >> (8 * i));
	out(em, e);
}

/* Frame layout, then the code: prologue, blocks, fixups. */
static void x86_emit(struct cg *g, u32 sym)
{
	struct xs *x = X(g);
	struct emitter em = { .g = g };
	struct enc e = { .g = g };

	/* callee-saved registers used (rbp too, when it is not the frame pointer) */
	em.fp = g->has_alloca || g->frame_pointer;
	static const u32 callee[] = { RBX, RBP, R12, R13, R14, R15 };
	for (u32 i = 0; i < 6; i++)
		if (g->used_callee_saved & BIT(callee[i]) && !(callee[i] == RBP && em.fp))
			em.saved[em.nsaved++] = callee[i];
	bool leaf = true;
	for (u32 b = 0; b < g->nblocks && leaf; b++)
		for (u32 i = 0; i < g->blocks[b].ninsts && leaf; i++)
			leaf = g->blocks[b].insts[i].op != X_CALL;

	em.slot_offset = arena_alloc(&g->arena, (g->nslots + 1) * sizeof(i32), 8);
	if (em.fp) {
		/* slots below the saved registers (rbp-relative); the incoming area at rbp + 16 */
		i64 at = -8 * (i64)em.nsaved;
		for (u32 s = 0; s < g->nslots; s++) {
			if (s + 1 == x->incoming) {
				em.slot_offset[s] = 16;
				continue;
			}
			u64 al = g->slots[s].align > 16 ? 16 : g->slots[s].align;
			u64 depth = (u64)(-at) + g->slots[s].size;
			depth = (depth + al - 1) / al * al;
			at = -(i64)depth;
			em.slot_offset[s] = (i32)at;
		}
		u32 below = (u32)(-at) - 8 * em.nsaved + g->outgoing;
		/* rsp 16-aligned after: push rbp (aligned), saved registers, the frame */
		u32 total = 8 * em.nsaved + below;
		total = (total + 15) / 16 * 16;
		em.frame = total - 8 * em.nsaved;
	} else {
		/*
		 * rsp-relative: the outgoing arguments at the bottom, then the
		 * slots; the frame keeps rsp 16-aligned (the return address and
		 * the pushes make 8 + 8 * nsaved bytes); the incoming arguments
		 * above the return address.
		 */
		u64 at = g->outgoing;
		for (u32 s = 0; s < g->nslots; s++) {
			if (s + 1 == x->incoming)
				continue;
			u64 al = g->slots[s].align > 16 ? 16 : g->slots[s].align;
			if (!al)
				al = 1;
			at = (at + al - 1) / al * al;
			em.slot_offset[s] = (i32)at;
			at += g->slots[s].size;
		}
		u32 frame = (u32)((at + 15) / 16 * 16);
		if ((8 + 8 * em.nsaved) % 16)
			frame += 8;
		if (frame == 8 && leaf)
			frame = 0; /* (nothing in the frame, no calls: no alignment needed) */
		em.frame = frame;
		/* a leaf with a small frame uses the red zone below rsp */
		em.red_zone = leaf && !g->no_red_zone && !g->asm_no_red_zone && !x->pushes_flags && frame && frame <= 128;
		i32 shift = em.red_zone ? -(i32)frame : 0;
		for (u32 s = 0; s < g->nslots; s++)
			em.slot_offset[s] += shift;
		if (x->incoming)
			em.slot_offset[x->incoming - 1] = (i32)(em.red_zone ? 0 : frame) + 8 * (i32)em.nsaved + 8;
	}
	if (g->ir->debug)
		for (u32 s = 0; s < g->nslots; s++)
			g->slots[s].offset = em.slot_offset[s];
	e.slot_offset = em.slot_offset;
	e.frame_reg = em.fp ? RBP : RSP;

	em.branch_align = g->branch_align;
	if (em.branch_align && g->obj->sec[g->text].align < 32)
		g->obj->sec[g->text].align = 32; /* (offsets in the section are then addresses modulo 32) */
	u64 start = obj_append(g->obj, g->text, NULL, 0, 16);
	em.start = start;
	u32 relocs0 = g->obj->sec[g->text].nrelocs;
	em.cur_off = xcalloc(g->nblocks + 1, sizeof(u64));
	/*
	 * Branch relaxation: the first pass has long jumps, the next ones make
	 * them short where the previous pass's offsets allow (with a margin);
	 * a short jump that turns out not to fit is made long and the pass redone.
	 */
	for (u32 pass = 0;; pass++) {
	g->obj->sec[g->text].size = start;
	g->obj->sec[g->text].nrelocs = relocs0;
	em.nfix = 0;
	em.cur = NULL;
	g->asm_site = 0;
	g->ndebug_rows = 0;
	g->ncfi_rows = 0;
	bool cfi = g->ir->debug && !g->ir->interrupt;
	if (g->ir->interrupt)
		interrupt_entry(&em, &e, g->ir->interrupt == IRQ_X86_ERROR);
	if (em.fp) {
		/* push rbp; mov rbp, rsp */
		b8(&e, 0x55);
		if (cfi) {
			cg_cfi(g, start + e.n, CFI_CFA, dwarf_gpr(RSP), 16);
			cg_cfi(g, start + e.n, CFI_SAVE, dwarf_gpr(RBP), -16);
		}
		b8(&e, 0x48);
		b8(&e, 0x89);
		b8(&e, 0xe5);
		if (cfi)
			cg_cfi(g, start + e.n, CFI_CFA, dwarf_gpr(RBP), 16);
	}
	/* push saved; sub rsp, frame */
	for (u32 i = 0; i < em.nsaved; i++) {
		rex(&e, false, 0, 0, hw(em.saved[i]), false);
		b8(&e, 0x50 + (hw(em.saved[i]) & 7));
		if (cfi)
			cg_cfi(g, start + e.n, CFI_SAVE, dwarf_gpr(em.saved[i]), -24 - 8 * (i32)i);
	}
	if (em.frame && !em.red_zone) {
		struct mop rsp = R(RSP, 8), f = mimm(em.frame, 8);
		alu(&e, 5, 8, &rsp, &f);
	}
	out(&em, &e);
	if (x->save_area) {
		/* variadic: the argument registers into the register save area */
		for (u32 i = 0; i < 6; i++) {
			struct mop d = { .kind = MO_MEM, .slot = x->save_area, .imm = 8 * i, .size = 8 }, s = R(int_args[i], 8);
			enc_mov(&e, &d, &s);
			out(&em, &e);
		}
		out(&em, &e);
	}
	if (x->save_area && !g->general_regs_only) {
		/* test al, al; je skip; movsd [save + 48 + 16i], xmm_i */
		b8(&e, 0x84);
		b8(&e, 0xc0);
		u64 j = local_jump(&em, &e, CC_E);
		for (u32 i = 0; i < 8; i++) {
			struct mop d = { .kind = MO_MEM, .slot = x->save_area, .imm = 48 + 16 * i, .size = 8 }, s = R(XMM0 + i, 8);
			enc_mov(&e, &d, &s);
			out(&em, &e);
		}
		out(&em, &e);
		patch32(&em, j, here(&em));
	}

	for (u32 j = 0; j < g->norder; j++) {
		u32 b = g->order[j], next = j + 1 < g->norder ? g->order[j + 1] : UINT32_MAX;
		struct mblock *mb = &g->blocks[b];
		mb->offset = here(&em);
		em.cur_off[b] = mb->offset;
		em.cur_block = b;
		/* (only where it pays: in loops) */
		em.branch_align = g->branch_align && mb->loop_depth > 0;
		for (u32 i = 0; i < mb->ninsts; i++) {
			const struct minst *m = &mb->insts[i];
			if (g->ir->debug)
				cg_debug_pc(g, here(&em), m->loc);
			/* "jcc t; jmp f" with t next: "j!cc f" */
			em.cur = m;
			if (m->op == X_JCC && i + 1 < mb->ninsts && mb->insts[i + 1].op == X_JMP && (u32)m->o[0].imm == next
					&& i + 2 == mb->ninsts) {
				jump_to(&em, &e, m->cc ^ 1, (u32)mb->insts[i + 1].o[0].imm);
				i++;
				continue;
			}
			e.branch = m->op == X_CALL;
			e.fused = (m->op == X_CMP || m->op == X_TEST) && i + 1 < mb->ninsts && mb->insts[i + 1].op == X_JCC ? 6 : 0;
			encode(&em, &e, m, b, next);
			e.branch = false;
			e.fused = 0;
		}
	}
	/* the short jumps that did not fit: long, and again */
	bool again = false;
	for (u32 i = 0; i < em.nfix; i++) {
		if (!em.fix[i].is_short)
			continue;
		i64 rel = (i64)g->blocks[em.fix[i].block].offset - (i64)(em.fix[i].at + 1);
		if (rel < -128 || rel > 127) {
			if (em.nforced == em.capforced) {
				em.capforced = em.capforced ? em.capforced * 2 : 16;
				em.forced = xrealloc(em.forced, em.capforced * sizeof(*em.forced));
			}
			em.forced[em.nforced++] = em.fix[i].m;
			again = true;
		}
	}
	if (!again && pass >= 1)
		break;
	if (!again || !em.prev_off) {
		if (!em.prev_off)
			em.prev_off = xmalloc((g->nblocks + 1) * sizeof(u64));
		for (u32 b = 0; b < g->nblocks; b++)
			em.prev_off[b] = g->blocks[b].offset;
	}
	if (pass > 8) {
		fprintf(stderr, "xcc: internal error: branch relaxation does not converge\n");
		abort();
	}
	}
	free(em.prev_off);
	free(em.cur_off);
	free(em.forced);
	for (u32 i = 0; i < em.nfix; i++) {
		if (em.fix[i].is_short)
			g->obj->sec[g->text].data[em.fix[i].at] = (u8)(i8)((i64)g->blocks[em.fix[i].block].offset - (i64)(em.fix[i].at + 1));
		else
			patch32(&em, em.fix[i].at, g->blocks[em.fix[i].block].offset);
	}
	free(em.fix);
	/* jump table entry i: target - table = .text + target offset - (entry - 4i) (the function's: it moves with it) */
	for (u32 t = 0; t < em.ntables; t++) {
		const struct minst *m = em.tables[t].m;
		for (u32 i = 0; i + 3 < m->nops; i++) {
			obj_reloc(g->obj, SEC_RODATA, em.tables[t].at + 4 * i, obj_section_symbol(g->obj, g->text), R_X86_64_PC32,
				  (i64)g->blocks[m->o[3 + i].imm].offset + 4 * (i64)i);
			g->obj->sec[SEC_RODATA].relocs[g->obj->sec[SEC_RODATA].nrelocs - 1].owner = sym + 1;
		}
	}
	free(em.tables);
	u64 end = here(&em);
	const struct obj_symbol *s = &g->obj->syms[sym];
	(void)s;
	obj_define(g->obj, sym, g->text, start, end - start, g->obj->syms[sym].bind, OBJ_FUNC);
}

/* A single register assignment on each side of a diamond. Compute the
 * arithmetic arm with LEA (no flags or memory access), then select. */
static void fold_conditional_moves(struct cg *g)
{
	for (u32 b = 0; b < g->nblocks; b++) {
		struct mblock *mb = &g->blocks[b];
		if (!mb->loop_depth || mb->nsuccs != 2 || mb->ninsts < 3)
			continue;
		struct minst *branch = &mb->insts[mb->ninsts - 2];
		if (branch->op != X_JCC || branch[1].op != X_JMP || (branch[-1].flags & MF_BRANCH))
			continue;
		const struct mblock *taken = &g->blocks[branch->o[0].imm];
		const struct mblock *other = &g->blocks[branch[1].o[0].imm];
		if (taken->nsuccs != 1 || other->nsuccs != 1 || taken->ninsts != 2 || other->ninsts != 2 ||
		    taken->insts[1].op != X_JMP ||
		    other->insts[1].op != X_JMP || taken->succs[0] != other->succs[0])
			continue;
		const struct minst *select = taken->insts, *seed = other->insts;
		u8 cc = branch->cc;
		if (select->op != X_MOV) {
			select = other->insts;
			seed = taken->insts;
			cc ^= 1;
		}
		if (select->op != X_MOV || select->o[1].kind != MO_REG || select->o[1].reg >= XMM0 ||
		    (seed->op != X_LEA && !(seed->op == X_MOV && seed->o[1].kind == MO_REG && seed->o[1].reg < XMM0)))
			continue;
		struct mop dst = select->o[0], src = select->o[1];
		if (dst.kind != MO_REG || seed->o[0].kind != MO_REG || dst.reg >= XMM0 || dst.reg != seed->o[0].reg ||
		    dst.reg == src.reg || (dst.size != 4 && dst.size != 8) || dst.size != seed->o[0].size || src.size != dst.size)
			continue;
		/* Copy the assignment; the arm can still be reached by other edges. */
		*branch = *seed;
		branch->o = arena_alloc(&g->arena, 2 * sizeof(struct mop), 8);
		memcpy(branch->o, seed->o, 2 * sizeof(struct mop));
		branch[1] = (struct minst) { .op = X_CMOV, .cc = cc, .nops = 3,
			.o = arena_alloc(&g->arena, 3 * sizeof(struct mop), 8) };
		branch[1].o[0] = branch[1].o[1] = dst;
		branch[1].o[2] = src;
		u32 join = taken->succs[0];
		mb->nsuccs = 1;
		mb->succs[0] = join;
		x86_jump(g, b, join);
	}
}

const struct target target_x86_64 = {
	.name = "x86_64",
	.elf_machine = 62, /* EM_X86_64 */
	.abs64_reloc = R_X86_64_64,
	.nregs = 32,
	.reg_names = reg_names,
	.allocatable = { GPRS, XMMS },
	.caller_saved = CALLER_SAVED,
	.isel = x86_isel,
	.postalloc = fold_conditional_moves,
	.emit = x86_emit,
	.move = x86_move,
	.swap = x86_swap,
	.jump = x86_jump,
	.op_name = x86_op_name,
	.rematerializable = x86_rematerializable,
	.tune = x86_tune,
};
