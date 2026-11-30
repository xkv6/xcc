#include <inttypes.h>
#include <stdlib.h>
#include <float.h>
#include <math.h>
#include <string.h>
#include "ir.h"
#include "mem.h"

_Static_assert(sizeof(struct ir_node) == 24, "keep ir_node small");

static const struct ctype type_ctrl = { IRT_CTRL, 0 };
static const struct ctype type_tuple = { IRT_TUPLE, 0 };

enum {
	OP_COMMUTATIVE = 1,
	OP_GVN = 2,     /* pure value: hash-consed */
	OP_COMPARE = 4, /* result is i32 0/1 */
	OP_UNARY = 8,
};

static const struct {
	const char *name;
	u8 flags;
} ops[NODE_COUNT] = {
	[NODE_DEAD] = { "Dead", 0 },
	[NODE_START] = { "Start", 0 },
	[NODE_STOP] = { "Stop", 0 },
	[NODE_RETURN] = { "Return", 0 },
	[NODE_TRAP] = { "Trap", 0 },
	[NODE_ATOMIC] = { "Atomic", 0 },
	[NODE_ASM] = { "Asm", 0 },
	[NODE_IF] = { "If", 0 },
	[NODE_CPROJ] = { "Proj", 0 },
	[NODE_REGION] = { "Region", 0 },
	[NODE_LOOP] = { "Loop", 0 },
	[NODE_PARAM] = { "Param", OP_GVN },
	[NODE_PHI] = { "Phi", 0 },
	[NODE_CONST] = { "#", OP_GVN },
	[NODE_ADD] = { "+", OP_GVN | OP_COMMUTATIVE },
	[NODE_SUB] = { "-", OP_GVN },
	[NODE_MUL] = { "*", OP_GVN | OP_COMMUTATIVE },
	[NODE_SDIV] = { "/s", OP_GVN },
	[NODE_UDIV] = { "/u", OP_GVN },
	[NODE_SMOD] = { "%s", OP_GVN },
	[NODE_UMOD] = { "%u", OP_GVN },
	[NODE_AND] = { "&", OP_GVN | OP_COMMUTATIVE },
	[NODE_OR] = { "|", OP_GVN | OP_COMMUTATIVE },
	[NODE_XOR] = { "^", OP_GVN | OP_COMMUTATIVE },
	[NODE_SHL] = { "<<", OP_GVN },
	[NODE_SAR] = { ">>s", OP_GVN },
	[NODE_SHR] = { ">>u", OP_GVN },
	[NODE_NEG] = { "neg", OP_GVN | OP_UNARY },
	[NODE_NOT] = { "~", OP_GVN | OP_UNARY },
	[NODE_FADD] = { "+f", OP_GVN | OP_COMMUTATIVE },
	[NODE_FSUB] = { "-f", OP_GVN },
	[NODE_FMUL] = { "*f", OP_GVN | OP_COMMUTATIVE },
	[NODE_FDIV] = { "/f", OP_GVN },
	[NODE_FNEG] = { "negf", OP_GVN | OP_UNARY },
	[NODE_EQ] = { "==", OP_GVN | OP_COMMUTATIVE | OP_COMPARE },
	[NODE_NE] = { "!=", OP_GVN | OP_COMMUTATIVE | OP_COMPARE },
	[NODE_SLT] = { "<s", OP_GVN | OP_COMPARE },
	[NODE_SLE] = { "<=s", OP_GVN | OP_COMPARE },
	[NODE_ULT] = { "<u", OP_GVN | OP_COMPARE },
	[NODE_ULE] = { "<=u", OP_GVN | OP_COMPARE },
	[NODE_FEQ] = { "==f", OP_GVN | OP_COMMUTATIVE | OP_COMPARE },
	[NODE_FNE] = { "!=f", OP_GVN | OP_COMMUTATIVE | OP_COMPARE },
	[NODE_FLT] = { "<f", OP_GVN | OP_COMPARE },
	[NODE_FLE] = { "<=f", OP_GVN | OP_COMPARE },
	[NODE_TRUNC] = { "trunc", OP_GVN | OP_UNARY },
	[NODE_SEXT] = { "sext", OP_GVN | OP_UNARY },
	[NODE_ZEXT] = { "zext", OP_GVN | OP_UNARY },
	[NODE_SITOFP] = { "sitofp", OP_GVN | OP_UNARY },
	[NODE_UITOFP] = { "uitofp", OP_GVN | OP_UNARY },
	[NODE_FPTOSI] = { "fptosi", OP_GVN | OP_UNARY },
	[NODE_FPTOUI] = { "fptoui", OP_GVN | OP_UNARY },
	[NODE_FPEXT] = { "fpext", OP_GVN | OP_UNARY },
	[NODE_FPTRUNC] = { "fptrunc", OP_GVN | OP_UNARY },
	[NODE_PROJ] = { "Proj", OP_GVN },
	[NODE_SLOT] = { "Slot", OP_GVN },
	[NODE_GLOBAL] = { "Global", OP_GVN },
	[NODE_LOAD] = { "Load", 0 },
	[NODE_VLOAD] = { "Load volatile", 0 },
	[NODE_STORE] = { "Store", 0 },
	[NODE_COPY] = { "Copy", 0 },
	[NODE_CLEAR] = { "Clear", 0 },
	[NODE_CALL] = { "Call", 0 },
	[NODE_VASTART] = { "VaStart", 0 },
	[NODE_VAARG] = { "VaArg", 0 },
	[NODE_ALLOCA] = { "Alloca", 0 },
	[NODE_STACKSAVE] = { "StackSave", 0 },
	[NODE_STACKRESTORE] = { "StackRestore", 0 },
	[NODE_JUMPTABLE] = { "JumpTable", 0 },
	[NODE_FSQRT] = { "sqrt", OP_GVN | OP_UNARY },
	[NODE_CTZ] = { "ctz", OP_GVN | OP_UNARY },
	[NODE_CLZ] = { "clz", OP_GVN | OP_UNARY },
	[NODE_POPCNT] = { "popcount", OP_GVN | OP_UNARY },
	[NODE_BSWAP] = { "bswap", OP_GVN | OP_UNARY },
};

const char *ir_op_name(enum ir_op op)
{
	return ops[op].name;
}

void ir_init(struct ir *ir)
{
	ir->asms = NULL;
	ir->capasms = 0;
	ir->node_source = NULL;
	ir->debug_vars = NULL;
	ir->capdebug_vars = 0;
	ir->debug = false;
	ir->source_offset = 0;
	ir->cap = 64;
	ir->nodes = xmalloc(ir->cap * sizeof(*ir->nodes));
	ir->usecap = 64;
	ir->uses = xmalloc(ir->usecap * sizeof(*ir->uses));
	ir->inscap = 64;
	ir->ins = xmalloc(ir->inscap * sizeof(*ir->ins));
	ir->gvn_cap = 64;
	ir->gvn_shift = 64 - 6;
	ir->gvn = xcalloc(ir->gvn_cap, sizeof(*ir->gvn));
	ir->garbage = NULL;
	ir->garbagecap = 0;
	ir->on_subsume = NULL;
	ir->on_subsume_ctx = NULL;
	ir->inline_lookup = NULL;
	ir->inline_ctx = NULL;
	ir->inline_depth = 0;
	ir->inline_owner = NULL;
	ir->symbol_lookup = NULL;
	ir->tables = NULL;
	ir->table_entries = NULL;
	ir->ntables = ir->captables = ir->ntable_entries = ir->captable_entries = 0;
	ir->slotcap = 16;
	ir->slots = xmalloc(ir->slotcap * sizeof(*ir->slots));
	ir->symbols = NULL;
	ir->marks = NULL;
	ir->markcap = 0;
	ir->epoch = 0;
	ir->work = NULL;
	ir->workcap = 0;
	ir->sigs = NULL;
	ir->args = NULL;
	ir->fields = NULL;
	ir->capsigs = ir->capargs = ir->capfields = 0;
	ir_reset(ir);
}

void ir_reset(struct ir *ir)
{
	ir->count = 1; /* slot 0 is IR_NONE */
	memset(&ir->nodes[0], 0, sizeof(ir->nodes[0]));
	ir->nuses = 0;
	ir->nins = 0;
	ir->free_list = IR_NONE;
	ir->live = 0;
	ir->start = ir->stop = IR_NONE;
	memset(ir->gvn, 0, ir->gvn_cap * sizeof(*ir->gvn));
	ir->gvn_used = 0;
	ir->ngarbage = 0;
	ir->idealizing = IR_NONE;
	ir->nslots = 0;
	ir->is_variadic = false;
	ir->interrupt = IRQ_NONE;
	ir->section = NULL;
	ir->nasms = 0;
	ir->ndebug_vars = 0;
	ir->nsigs = ir->nargs = ir->nfields = 0;
	ir->ntables = ir->ntable_entries = 0;
}

void ir_free(struct ir *ir)
{
	free(ir->asms);
	free(ir->node_source);
	free(ir->debug_vars);
	free(ir->nodes);
	free(ir->uses);
	free(ir->ins);
	free(ir->gvn);
	free(ir->garbage);
	free(ir->slots);
	free(ir->marks);
	free(ir->sigs);
	free(ir->args);
	free(ir->fields);
	free(ir->tables);
	free(ir->table_entries);
	ir->tables = NULL;
	ir->table_entries = NULL;
	ir->ntables = ir->captables = ir->ntable_entries = ir->captable_entries = 0;
	ir->sigs = NULL;
	ir->args = NULL;
	ir->fields = NULL;
	free(ir->work);
	ir->work = NULL;
	ir->workcap = 0;
	ir->nodes = NULL;
	ir->uses = NULL;
	ir->ins = NULL;
	ir->gvn = NULL;
	ir->garbage = NULL;
}

/* ---------------------------------------------------------------- */
/* Constants and folding                                            */
/* ---------------------------------------------------------------- */

i64 ir_double_bits(double d)
{
	i64 bits;
	memcpy(&bits, &d, sizeof(bits));
	return bits;
}

double ir_bits_double(i64 bits)
{
	double d;
	memcpy(&d, &bits, sizeof(d));
	return d;
}

static i64 sext_bits(u64 v, u32 bits)
{
	if (bits >= 64)
		return (i64)v;
	u64 sign = 1ull << (bits - 1);
	v &= (sign << 1) - 1;
	return (i64)((v ^ sign) - sign);
}

static u64 zext_bits(i64 v, u32 bits)
{
	return bits >= 64 ? (u64)v : (u64)v & ((1ull << bits) - 1);
}

/*
 * long double (x87 80-bit) constants don't fit the 8-byte payload: a
 * constant of type f80 holds the index of its value in this table,
 * interned by bit pattern (so equal values share an index, and value
 * numbering still works). Index 0 is +0.0, like all-zero bits for the
 * other types. Shared by all functions (the values are few). Folding uses
 * the host's long double, which must be the x87 format for now (a
 * software 80-bit float would lift that). Per thread: each thread of a
 * build compiles its own translation units.
 */
_Static_assert(LDBL_MANT_DIG == 64, "folding long double needs an x87 host long double");

static _Thread_local struct {
	u8 (*v)[16];       /* 10 bytes of each value, 6 zeros */
	u32 n, cap;
	u32 *table;        /* index + 1, by hash */
	u32 table_cap;
} f80s;

void ir_thread_cleanup(void)
{
	free(f80s.v);
	free(f80s.table);
	memset(&f80s, 0, sizeof(f80s));
}

static u32 f80_hash(const u8 *b)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < 10; i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

static i64 f80_intern(long double d)
{
	if (!f80s.n && (d != 0 || signbit(d)))
		f80_intern(0.0L); /* (index 0 is +0.0) */
	u8 b[16] = { 0 };
	memcpy(b, &d, 10);
	if (f80s.n * 2 >= f80s.table_cap) {
		u32 cap = f80s.table_cap ? f80s.table_cap * 2 : 64;
		u32 *t = xcalloc(cap, sizeof(*t));
		for (u32 i = 0; i < f80s.n; i++) {
			u32 h = f80_hash(f80s.v[i]) & (cap - 1);
			while (t[h])
				h = (h + 1) & (cap - 1);
			t[h] = i + 1;
		}
		free(f80s.table);
		f80s.table = t;
		f80s.table_cap = cap;
	}
	u32 h = f80_hash(b) & (f80s.table_cap - 1);
	for (; f80s.table[h]; h = (h + 1) & (f80s.table_cap - 1))
		if (!memcmp(f80s.v[f80s.table[h] - 1], b, 10))
			return f80s.table[h] - 1;
	if (f80s.n == f80s.cap) {
		f80s.cap = f80s.cap ? f80s.cap * 2 : 32;
		f80s.v = xrealloc(f80s.v, f80s.cap * sizeof(*f80s.v));
	}
	memcpy(f80s.v[f80s.n], b, 16);
	f80s.table[h] = f80s.n + 1;
	return f80s.n++;
}

static long double f80_value(i64 index)
{
	if (!f80s.n)
		f80_intern(0.0L);
	long double d = 0;
	memcpy(&d, f80s.v[index], 10);
	return d;
}

long double ir_float_value(struct ctype t, i64 v)
{
	return t.bits == 80 ? f80_value(v) : (long double)ir_bits_double(v);
}

i64 ir_float_bits(struct ctype t, long double d)
{
	if (t.bits == 80)
		return f80_intern(d);
	return t.bits == 32 ? ir_double_bits((double)(float)d) : ir_double_bits((double)d);
}

void ir_float_bytes(struct ctype t, i64 v, u8 *out)
{
	if (t.bits == 80) {
		f80_value(0);
		memcpy(out, f80s.v[v], 10);
	} else if (t.bits == 32) {
		float f = (float)ir_bits_double(v);
		memcpy(out, &f, 4);
	} else {
		memcpy(out, &v, 8);
	}
}

i64 ir_normalize(struct ctype t, i64 v)
{
	if (t.kind == IRT_FLOAT)
		return t.bits == 32 ? ir_double_bits((double)(float)ir_bits_double(v)) : v;
	if (t.kind == IRT_INT)
		return sext_bits((u64)v, t.bits);
	return v;
}

static i64 float_result(struct ctype to, long double d)
{
	return ir_float_bits(to, d);
}

/* Is `d` (already truncated toward zero by the conversion) representable? */
static bool float_fits_int(long double d, u32 bits, bool is_signed)
{
	if (d != d)
		return false; /* NaN */
	long double limit = 1.0L;
	for (u32 i = 0; i < (is_signed ? bits - 1 : bits); i++)
		limit *= 2.0L;
	if (is_signed)
		return d > -limit - 1.0L && d < limit;
	return d > -1.0L && d < limit;
}

bool ir_fold(enum ir_op op, struct ctype from, struct ctype to, i64 x, i64 y, i64 *out)
{
	u32 bits = from.bits;
	u64 ux = (u64)x, uy = (u64)y;
	double fx = ir_bits_double(x), fy = ir_bits_double(y);
	bool f32 = from.bits == 32, f80 = from.kind == IRT_FLOAT && from.bits == 80;
	long double lx = 0, ly = 0;
	i64 r;

	if (f80) {
		/* (op is a float operation, comparison or conversion: y is f80 too, or unused) */
		lx = f80_value(x);
		ly = op == NODE_FPTOSI || op == NODE_FPTOUI || op == NODE_FPTRUNC || op == NODE_FNEG ? 0 : f80_value(y);
		switch (op) {
		case NODE_FADD: *out = f80_intern(lx + ly); return true;
		case NODE_FSUB: *out = f80_intern(lx - ly); return true;
		case NODE_FMUL: *out = f80_intern(lx * ly); return true;
		case NODE_FDIV: *out = f80_intern(lx / ly); return true;
		case NODE_FNEG: *out = f80_intern(-lx); return true;
		case NODE_FEQ: *out = lx == ly; return true;
		case NODE_FNE: *out = lx != ly; return true;
		case NODE_FLT: *out = lx < ly; return true;
		case NODE_FLE: *out = lx <= ly; return true;
		case NODE_FPTOSI:
			if (!float_fits_int(lx, to.bits, true))
				return false;
			*out = ir_normalize(to, (i64)lx);
			return true;
		case NODE_FPTOUI:
			if (!float_fits_int(lx, to.bits, false))
				return false;
			*out = ir_normalize(to, (i64)(u64)lx);
			return true;
		case NODE_FPTRUNC: *out = float_result(to, to.bits == 32 ? (long double)(float)lx : (long double)(double)lx); return true;
		default: return false;
		}
	}

	switch (op) {
	case NODE_ADD: r = (i64)(ux + uy); break;
	case NODE_SUB: r = (i64)(ux - uy); break;
	case NODE_MUL: r = (i64)(ux * uy); break;
	case NODE_SDIV:
	case NODE_SMOD:
		if (y == 0 || (y == -1 && x == sext_bits(1ull << (bits - 1), bits)))
			return false; /* division by zero, INT_MIN / -1: undefined */
		r = op == NODE_SDIV ? x / y : x % y;
		break;
	case NODE_UDIV:
	case NODE_UMOD:
		if (zext_bits(y, bits) == 0)
			return false;
		r = (i64)(op == NODE_UDIV ? zext_bits(x, bits) / zext_bits(y, bits)
					  : zext_bits(x, bits) % zext_bits(y, bits));
		break;
	case NODE_AND: r = x & y; break;
	case NODE_OR: r = x | y; break;
	case NODE_XOR: r = x ^ y; break;
	case NODE_SHL:
	case NODE_SAR:
	case NODE_SHR:
		if (y < 0 || (u64)y >= bits)
			return false; /* undefined shift count */
		if (op == NODE_SHL)
			r = (i64)(ux << y);
		else if (op == NODE_SAR)
			r = x >> y; /* x is sign-extended: arithmetic shift */
		else
			r = (i64)(zext_bits(x, bits) >> y);
		break;
	case NODE_NEG: r = (i64)(0 - ux); break;
	case NODE_NOT: r = ~x; break;
	case NODE_CTZ:
	case NODE_CLZ: {
		u64 z = zext_bits(x, bits);
		if (!z)
			return false; /* undefined */
		u32 k = 0;
		if (op == NODE_CTZ)
			while (!(z >> k & 1))
				k++;
		else
			while (!(z >> (bits - 1 - k) & 1))
				k++;
		*out = k;
		return true;
	}
	case NODE_POPCNT: {
		u64 z = zext_bits(x, bits);
		u32 k = 0;
		for (; z; z &= z - 1)
			k++;
		*out = k;
		return true;
	}
	case NODE_BSWAP: {
		u64 z = zext_bits(x, bits), w = 0;
		for (u32 i = 0; i < bits / 8; i++)
			w |= (z >> (8 * i) & 0xff) << (bits - 8 - 8 * i);
		r = (i64)w;
		break;
	}

	case NODE_FADD: *out = float_result(to, f32 ? (double)((float)fx + (float)fy) : fx + fy); return true;
	case NODE_FSUB: *out = float_result(to, f32 ? (double)((float)fx - (float)fy) : fx - fy); return true;
	case NODE_FMUL: *out = float_result(to, f32 ? (double)((float)fx * (float)fy) : fx * fy); return true;
	case NODE_FDIV: *out = float_result(to, f32 ? (double)((float)fx / (float)fy) : fx / fy); return true;
	case NODE_FNEG: *out = float_result(to, -fx); return true;

	case NODE_EQ: r = x == y; break;
	case NODE_NE: r = x != y; break;
	case NODE_SLT: r = x < y; break;
	case NODE_SLE: r = x <= y; break;
	case NODE_ULT: r = zext_bits(x, bits) < zext_bits(y, bits); break;
	case NODE_ULE: r = zext_bits(x, bits) <= zext_bits(y, bits); break;
	case NODE_FEQ: r = fx == fy; break;
	case NODE_FNE: r = fx != fy; break;
	case NODE_FLT: r = fx < fy; break;
	case NODE_FLE: r = fx <= fy; break;

	case NODE_TRUNC: r = x; break;
	case NODE_SEXT: r = x; break; /* constants are stored sign-extended */
	case NODE_ZEXT: r = (i64)zext_bits(x, bits); break;
	case NODE_SITOFP:
		*out = float_result(to, to.bits == 32 ? (long double)(float)x : to.bits == 64 ? (long double)(double)x : (long double)x);
		return true;
	case NODE_UITOFP:
		*out = float_result(to, to.bits == 32 ? (long double)(float)zext_bits(x, bits)
				  : to.bits == 64 ? (long double)(double)zext_bits(x, bits) : (long double)zext_bits(x, bits));
		return true;
	case NODE_FPTOSI:
		if (!float_fits_int(fx, to.bits, true))
			return false; /* out of range: undefined */
		r = (i64)fx;
		break;
	case NODE_FPTOUI:
		if (!float_fits_int(fx, to.bits, false))
			return false;
		r = (i64)(u64)fx;
		break;
	case NODE_FPEXT: *out = to.bits == 80 ? f80_intern(fx) : x; return true;
	case NODE_FPTRUNC: *out = float_result(to, fx); return true;
	default:
		return false;
	}

	*out = ir_normalize(to, r);
	return true;
}

/* ---------------------------------------------------------------- */
/* Global value numbering                                           */
/* ---------------------------------------------------------------- */

static bool gvn_eligible(u8 op)
{
	return ops[op].flags & OP_GVN;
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
static u32 gvn_slot(const struct ir *ir, u8 op, struct ctype t, u64 payload)
{
	u64 key = payload ^ ((u64)op << 56) ^ ((u64)t.kind << 48) ^ ((u64)t.bits << 40);
	return (u32)((key * 0x9e3779b97f4a7c15u) >> ir->gvn_shift);
}

static u32 gvn_slot_of(const struct ir *ir, ir_ref r)
{
	const struct ir_node *n = &ir->nodes[r];
	return gvn_slot(ir, n->op, n->type, node_payload(n));
}

static ir_ref gvn_lookup(const struct ir *ir, u8 op, struct ctype t, u64 payload)
{
	u32 mask = ir->gvn_cap - 1;

	for (u32 i = gvn_slot(ir, op, t, payload);; i = (i + 1) & mask) {
		ir_ref r = ir->gvn[i];
		if (r == IR_NONE)
			return IR_NONE;
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == op && ctype_eq(n->type, t) && node_payload(n) == payload)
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

static ir_ref node_new(struct ir *ir, enum ir_op op, u16 nin, struct ctype type)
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
			if (ir->node_source)
				ir->node_source = xrealloc(ir->node_source, ir->cap * sizeof(*ir->node_source));
		}
		r = ir->count++;
		n = &ir->nodes[r];
		n->out_log2 = 0;
		n->outoff = 0;
	}

	if (ir->debug) {
		if (!ir->node_source)
			ir->node_source = xmalloc(ir->cap * sizeof(*ir->node_source));
		ir->node_source[r] = ir->source_offset;
	}
	n->op = op;
	n->flags = 0;
	n->type = type;
	n->nin = nin;
	n->pad = 0;
	n->nout = 0;
	n->u.value = 0;
	ir->live += 1;

	return r;
}

static u32 out_cap(const struct ir_node *n)
{
	return n->out_log2 ? 1u << (n->out_log2 - 1) : 0;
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
	u32 cap = out_cap(d);

	if (d->nout == cap) {
		u32 newcap = cap ? cap * 2 : 2;
		if (d->outoff + cap == ir->nuses) {
			/* Slice is at the end of the pool: grow in place. */
			uses_reserve(ir, newcap - cap);
			ir->nuses += newcap - cap;
		} else {
			uses_reserve(ir, newcap);
			memcpy(ir->uses + ir->nuses, ir->uses + d->outoff, d->nout * sizeof(*ir->uses));
			d->outoff = ir->nuses;
			ir->nuses += newcap;
		}
		d->out_log2 = (u8)(d->out_log2 ? d->out_log2 + 1 : 2);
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

/* Give `r` an out-of-line input slice of capacity `cap` (all IR_NONE). */
static void ext_alloc(struct ir *ir, ir_ref r, u32 cap)
{
	if (ir->nins + cap > ir->inscap) {
		while (ir->nins + cap > ir->inscap)
			ir->inscap *= 2;
		ir->ins = xrealloc(ir->ins, ir->inscap * sizeof(*ir->ins));
	}
	struct ir_node *n = &ir->nodes[r];
	n->flags |= IRF_EXT;
	n->u.ext.off = ir->nins;
	n->u.ext.cap = cap;
	memset(ir->ins + ir->nins, 0, cap * sizeof(*ir->ins));
	ir->nins += cap;
}

static ir_ref *input_slot(struct ir *ir, ir_ref r, u32 i)
{
	struct ir_node *n = &ir->nodes[r];
	return n->flags & IRF_EXT ? &ir->ins[n->u.ext.off + i] : &n->u.in[i];
}

/* An edge to a deleted node means a ref was used after its node was freed. */
#ifdef NDEBUG
#define check_alive(ir, r) ((void)0)
#else
static void check_alive(const struct ir *ir, ir_ref r)
{
	if (r && ir->nodes[r].op == NODE_DEAD) {
		fprintf(stderr, "xcc: internal error: edge to deleted node %u\n", r);
		abort();
	}
}
#endif

static void set_input(struct ir *ir, ir_ref r, u32 i, ir_ref def)
{
	check_alive(ir, def);
	ir_ref *slot = input_slot(ir, r, i);
	ir_ref old = *slot;
	*slot = def;
	if (old)
		remove_use(ir, old, r);
	if (def)
		add_use(ir, def, r);
}

/* Append an input to an IRF_EXT node, growing its slice if needed. */
static void add_input(struct ir *ir, ir_ref r, ir_ref def)
{
	check_alive(ir, def);
	struct ir_node *n = &ir->nodes[r];
	if (n->nin == n->u.ext.cap) {
		u32 off = n->u.ext.off, nin = n->nin;
		ext_alloc(ir, r, nin ? nin * 2 : 4);
		n = &ir->nodes[r];
		memcpy(ir->ins + n->u.ext.off, ir->ins + off, nin * sizeof(*ir->ins));
	}
	ir->ins[n->u.ext.off + n->nin++] = def;
	if (def)
		add_use(ir, def, r);
}

void ir_set_input(struct ir *ir, ir_ref r, u32 i, ir_ref def)
{
	set_input(ir, r, i, def);
}

void ir_add_input(struct ir *ir, ir_ref r, ir_ref def)
{
	add_input(ir, r, def);
}

void ir_keep(struct ir *ir, ir_ref r)
{
	add_use(ir, r, IR_NONE);
}

void ir_unkeep(struct ir *ir, ir_ref r)
{
	remove_use(ir, r, IR_NONE);
}

/*
 * Delete `r` if unused, then its inputs left unused; never deletes
 * `protect`. Control nodes are never deleted here: the parser holds
 * the current control without pinning it.
 */
static void kill(struct ir *ir, ir_ref r, ir_ref protect)
{
	struct ir_node *n = &ir->nodes[r];

	if (r == IR_NONE || r == protect || n->op == NODE_DEAD || n->nout != 0
			|| n->type.kind == IRT_CTRL || n->type.kind == IRT_TUPLE)
		return;

	if (gvn_eligible(n->op))
		gvn_remove(ir, r);

	u32 nin = n->nin;
	bool ext = n->flags & IRF_EXT;
	u32 off = n->u.ext.off;
	ir_ref inline_in[IR_MAX_INPUTS];
	memcpy(inline_in, n->u.in, sizeof(inline_in));
	/* Param/CProj/Proj keep a non-edge payload in in[1]: only in[0] is an edge. */
	if (n->op == NODE_PARAM || n->op == NODE_CPROJ || n->op == NODE_PROJ)
		nin = 1;

	n->op = NODE_DEAD;
	n->nin = 0;
	n->flags = 0;
	n->u.next_free = ir->free_list;
	ir->free_list = r;
	ir->live -= 1;

	for (u32 i = 0; i < nin; i++) {
		ir_ref in = ext ? ir->ins[off + i] : inline_in[i];
		if (in) {
			remove_use(ir, in, r);
			kill(ir, in, protect);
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
/*
 * Integer division by a value that may be zero can trap: two of them are
 * not merged (value numbering would let code motion run one on a path
 * where neither was).
 */
static bool may_trap(const struct ir *ir, enum ir_op op, ir_ref b)
{
	if (op != NODE_SDIV && op != NODE_UDIV && op != NODE_SMOD && op != NODE_UMOD)
		return false;
	return !(ir->nodes[b].op == NODE_CONST && ir->nodes[b].u.value != 0);
}

static ir_ref value_node(struct ir *ir, enum ir_op op, u16 nin, ir_ref a, ir_ref b, struct ctype type)
{
	u64 payload = (u64)a | ((u64)b << 32);
	bool shared = !may_trap(ir, op, b);
	ir_ref r = shared ? gvn_lookup(ir, op, type, payload) : IR_NONE;
	if (r)
		return r;

	/* Re-optimizing `idealizing` in place and nothing better was found: keep it. */
	r = ir->idealizing;
	if (r) {
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == op && ctype_eq(n->type, type) && node_payload(n) == payload) {
			if (shared)
				gvn_insert(ir, r);
			return r;
		}
	}

	r = node_new(ir, op, nin, type);
	set_input(ir, r, 0, a);
	if (nin > 1)
		set_input(ir, r, 1, b);
	if (shared)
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

static bool is_int(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].type.kind == IRT_INT;
}

static bool is_const_value(const struct ir *ir, ir_ref r, i64 v)
{
	return ir_is_const(ir, r) && is_int(ir, r) && const_value(ir, r) == v;
}

static bool is_const_double(const struct ir *ir, ir_ref r, double d)
{
	return ir_is_const(ir, r) && ir->nodes[r].type.kind == IRT_FLOAT && ir_float_value(ir->nodes[r].type, const_value(ir, r)) == d;
}

ir_ref ir_start(struct ir *ir)
{
	ir->start = node_new(ir, NODE_START, 0, type_tuple);
	ir->stop = node_new(ir, NODE_STOP, 0, type_ctrl);
	ext_alloc(ir, ir->stop, 4);
	return ir->start;
}

ir_ref ir_param(struct ir *ir, struct ctype t, u32 index)
{
	u64 payload = (u64)ir->start | ((u64)index << 32);
	ir_ref r = gvn_lookup(ir, NODE_PARAM, t, payload);
	if (r)
		return r;

	r = node_new(ir, NODE_PARAM, 1, t);
	set_input(ir, r, 0, ir->start);
	ir->nodes[r].u.in[1] = index;
	gvn_insert(ir, r);
	return r;
}

ir_ref ir_const(struct ir *ir, struct ctype t, i64 value)
{
	value = ir_normalize(t, value);
	ir_ref r = gvn_lookup(ir, NODE_CONST, t, (u64)value);
	if (r)
		return r;

	r = node_new(ir, NODE_CONST, 0, t);
	ir->nodes[r].u.value = value;
	gvn_insert(ir, r);
	return r;
}

static ir_ref build_unary(struct ir *ir, enum ir_op op, struct ctype result, ir_ref a);
static ir_ref build_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b);

/* Algebraic simplification of a unary op; returns IR_NONE if none applies. */
static ir_ref simplify_unary(struct ir *ir, enum ir_op op, struct ctype to, ir_ref a)
{
	u8 aop = op_of(ir, a);
	struct ctype at = ir_type(ir, a);

	switch (op) {
	case NODE_NEG:
		if (aop == NODE_NEG) /* -(-x) => x */
			return ir_in(ir, a, 0);
		if (aop == NODE_SUB) /* -(x - y) => y - x */
			return build_binary(ir, NODE_SUB, ir_in(ir, a, 1), ir_in(ir, a, 0));
		return IR_NONE;
	case NODE_NOT:
		if (aop == NODE_NOT) /* ~~x => x */
			return ir_in(ir, a, 0);
		return IR_NONE;
	case NODE_FNEG:
		if (aop == NODE_FNEG)
			return ir_in(ir, a, 0);
		return IR_NONE;
	case NODE_TRUNC:
		if (aop == NODE_SEXT || aop == NODE_ZEXT || aop == NODE_TRUNC) {
			ir_ref x = ir_in(ir, a, 0);
			struct ctype xt = ir_type(ir, x);
			if (ctype_eq(xt, to)) /* trunc(ext(x)) => x */
				return x;
			if (xt.bits > to.bits) /* trunc(ext/trunc(x)) => trunc(x) */
				return build_unary(ir, NODE_TRUNC, to, x);
			if (aop != NODE_TRUNC) /* narrower: re-extend directly */
				return build_unary(ir, aop, to, x);
		}
		return IR_NONE;
	case NODE_SEXT:
	case NODE_ZEXT:
		if (aop == NODE_ZEXT || (aop == NODE_SEXT && op == NODE_SEXT)) /* ext(ext(x)): the inner kind wins */
			return build_unary(ir, aop, to, ir_in(ir, a, 0));
		if (aop == NODE_TRUNC && (ops[op_of(ir, ir_in(ir, a, 0))].flags & OP_COMPARE)) {
			/* ext(trunc(a < b)): a comparison is 0 or 1, the round trip is a no-op */
			ir_ref x = ir_in(ir, a, 0);
			struct ctype xt = ir_type(ir, x);
			if (ctype_eq(xt, to))
				return x;
			return build_unary(ir, xt.bits < to.bits ? NODE_ZEXT : NODE_TRUNC, to, x);
		}
		return IR_NONE;
	case NODE_FPTRUNC:
		if (aop == NODE_FPEXT && ctype_eq(ir_type(ir, ir_in(ir, a, 0)), to)) /* exact round trip */
			return ir_in(ir, a, 0);
		return IR_NONE;
	default:
		(void)at;
		return IR_NONE;
	}
}

static ir_ref build_unary(struct ir *ir, enum ir_op op, struct ctype result, ir_ref a)
{
	i64 v;

	if (ir_is_const(ir, a) && ir_fold(op, ir_type(ir, a), result, const_value(ir, a), 0, &v)) {
		drop(ir, a);
		return ir_const(ir, result, v);
	}

	ir_ref r = simplify_unary(ir, op, result, a);
	if (r) {
		drop(ir, a);
		return r;
	}

	return value_node(ir, op, 1, a, IR_NONE, result);
}

/*
 * Is `x` always 0 or 1? Comparisons, 0/1 constants, extensions and
 * truncations of such values, `& 1`, logical operations of them, and
 * Phis (`&&`, `||`, `_Bool` variables) of them; `depth` bounds the
 * search (Phi cycles).
 */
static bool is_boolean(const struct ir *ir, ir_ref x, u32 depth)
{
	const struct ir_node *n = &ir->nodes[x];
	if (n->type.kind != IRT_INT)
		return false;
	if (ops[n->op].flags & OP_COMPARE)
		return true;
	if (n->op == NODE_CONST)
		return n->u.value == 0 || n->u.value == 1;
	if (depth == 0)
		return false;
	switch (n->op) {
	case NODE_ZEXT:
	case NODE_TRUNC:
		return is_boolean(ir, n->u.in[0], depth - 1);
	case NODE_AND:
		return (ir->nodes[n->u.in[1]].op == NODE_CONST && ir->nodes[n->u.in[1]].u.value == 1)
		       || is_boolean(ir, n->u.in[0], depth - 1) || is_boolean(ir, n->u.in[1], depth - 1);
	case NODE_OR:
	case NODE_XOR:
		return is_boolean(ir, n->u.in[0], depth - 1) && is_boolean(ir, n->u.in[1], depth - 1);
	case NODE_PHI:
		for (u32 i = 1; i < n->nin; i++) {
			ir_ref in = ir_in(ir, x, i);
			/* (a missing input: a loop's back edge or a label's later goto, not known yet) */
			if (!in || (in != x && !is_boolean(ir, in, depth - 1)))
				return false;
		}
		return true;
	default:
		return false;
	}
}

/* Logical negation of an integer comparison, or NODE_DEAD if not invertible. */
static enum ir_op invert_compare(enum ir_op op, bool *swap)
{
	*swap = false;
	switch (op) {
	case NODE_EQ: return NODE_NE;
	case NODE_NE: return NODE_EQ;
	case NODE_FEQ: return NODE_FNE; /* !(a == b) is exactly a != b, NaN included */
	case NODE_FNE: return NODE_FEQ;
	case NODE_SLT: *swap = true; return NODE_SLE; /* !(a < b) => b <= a */
	case NODE_SLE: *swap = true; return NODE_SLT;
	case NODE_ULT: *swap = true; return NODE_ULE;
	case NODE_ULE: *swap = true; return NODE_ULT;
	default: return NODE_DEAD; /* float <, <= are not invertible because of NaN */
	}
}

/*
 * Algebraic simplification of `a op b`, after canonicalization
 * (for commutative ops a constant operand is always `b`).
 * Returns IR_NONE if no rule applies.
 */
static ir_ref simplify_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b, struct ctype t)
{
	bool bc = ir_is_const(ir, b) && is_int(ir, b);
	i64 c = bc ? const_value(ir, b) : 0;
	struct ctype at = ir_type(ir, a);
	i64 v;

	switch (op) {
	case NODE_ADD:
		if (bc && c == 0) /* x + 0 => x */
			return a;
		/* (x + c1) + c2 => x + (c1 + c2) */
		if (bc && op_of(ir, a) == NODE_ADD && ir_is_const(ir, ir_in(ir, a, 1))
				&& ir_fold(NODE_ADD, at, at, const_value(ir, ir_in(ir, a, 1)), c, &v))
			return build_binary(ir, NODE_ADD, ir_in(ir, a, 0), ir_const(ir, at, v));
		if (op_of(ir, b) == NODE_NEG) /* x + (-y) => x - y */
			return build_binary(ir, NODE_SUB, a, ir_in(ir, b, 0));
		if (op_of(ir, a) == NODE_NEG) /* (-x) + y => y - x */
			return build_binary(ir, NODE_SUB, b, ir_in(ir, a, 0));
		if (op_of(ir, a) == NODE_SUB && ir_in(ir, a, 1) == b) /* (x - y) + y => x */
			return ir_in(ir, a, 0);
		if (op_of(ir, b) == NODE_SUB && ir_in(ir, b, 1) == a) /* y + (x - y) => x */
			return ir_in(ir, b, 0);
		return IR_NONE;

	case NODE_SUB:
		if (a == b) /* x - x => 0 */
			return ir_const(ir, at, 0);
		if (bc) /* x - c => x + (-c), so constants only ever meet in ADD */
			return build_binary(ir, NODE_ADD, a, ir_const(ir, at, (i64)(0 - (u64)c)));
		if (is_const_value(ir, a, 0)) /* 0 - x => -x */
			return build_unary(ir, NODE_NEG, at, b);
		if (op_of(ir, b) == NODE_NEG) /* x - (-y) => x + y */
			return build_binary(ir, NODE_ADD, a, ir_in(ir, b, 0));
		if (op_of(ir, a) == NODE_ADD) {
			if (ir_in(ir, a, 0) == b) /* (x + y) - x => y */
				return ir_in(ir, a, 1);
			if (ir_in(ir, a, 1) == b) /* (x + y) - y => x */
				return ir_in(ir, a, 0);
		}
		if (op_of(ir, b) == NODE_ADD) {
			if (ir_in(ir, b, 0) == a) /* x - (x + y) => -y */
				return build_unary(ir, NODE_NEG, at, ir_in(ir, b, 1));
			if (ir_in(ir, b, 1) == a) /* y - (x + y) => -x */
				return build_unary(ir, NODE_NEG, at, ir_in(ir, b, 0));
		}
		if (op_of(ir, a) == NODE_SUB && ir_in(ir, a, 0) == b) /* (x - y) - x => -y */
			return build_unary(ir, NODE_NEG, at, ir_in(ir, a, 1));
		return IR_NONE;

	case NODE_MUL:
		if (bc && c == 0) /* x * 0 => 0 (all value nodes are side-effect free) */
			return b;
		if (bc && c == 1) /* x * 1 => x */
			return a;
		if (bc && c == -1) /* x * -1 => -x */
			return build_unary(ir, NODE_NEG, at, a);
		/* (x * c1) * c2 => x * (c1 * c2) */
		if (bc && op_of(ir, a) == NODE_MUL && ir_is_const(ir, ir_in(ir, a, 1))
				&& ir_fold(NODE_MUL, at, at, const_value(ir, ir_in(ir, a, 1)), c, &v))
			return build_binary(ir, NODE_MUL, ir_in(ir, a, 0), ir_const(ir, at, v));
		return IR_NONE;

	case NODE_SDIV:
		if (bc && c == 1) /* x / 1 => x */
			return a;
		if (bc && c == -1) /* x / -1 => -x */
			return build_unary(ir, NODE_NEG, at, a);
		return IR_NONE;
	case NODE_UDIV:
		if (bc && c == 1)
			return a;
		return IR_NONE;
	case NODE_SMOD:
		if (bc && (c == 1 || c == -1)) /* x % 1 => 0 */
			return ir_const(ir, at, 0);
		return IR_NONE;
	case NODE_UMOD:
		if (bc && c == 1)
			return ir_const(ir, at, 0);
		return IR_NONE;

	case NODE_AND:
		if (bc && c == 0) /* x & 0 => 0 */
			return b;
		if ((bc && c == -1) || a == b) /* x & ~0 => x, x & x => x */
			return a;
		return IR_NONE;
	case NODE_OR:
		if ((bc && c == 0) || a == b) /* x | 0 => x, x | x => x */
			return a;
		if (bc && c == -1) /* x | ~0 => ~0 */
			return b;
		return IR_NONE;
	case NODE_XOR:
		if (bc && c == 0)
			return a;
		if (a == b) /* x ^ x => 0 */
			return ir_const(ir, at, 0);
		if (bc && c == -1) /* x ^ ~0 => ~x */
			return build_unary(ir, NODE_NOT, at, a);
		return IR_NONE;
	case NODE_SHL:
	case NODE_SAR:
	case NODE_SHR:
		if ((bc && c == 0) || is_const_value(ir, a, 0)) /* x << 0 => x, 0 << x => 0 */
			return a;
		return IR_NONE;

	case NODE_EQ:
	case NODE_NE:
		if (a == b && at.kind == IRT_INT) /* x == x => 1, x != x => 0 */
			return ir_const(ir, t, op == NODE_EQ);
		if (bc && c == 0 && (ops[op_of(ir, a)].flags & OP_COMPARE)) {
			if (op == NODE_NE) /* (a < b) != 0 => a < b */
				return a;
			bool swap;
			enum ir_op inv = invert_compare((enum ir_op)op_of(ir, a), &swap);
			if (inv != NODE_DEAD) /* (a < b) == 0 => b <= a */
				return swap ? build_binary(ir, inv, ir_in(ir, a, 1), ir_in(ir, a, 0))
					    : build_binary(ir, inv, ir_in(ir, a, 0), ir_in(ir, a, 1));
		}
		if (bc && c == 0 && at.kind == IRT_INT && is_boolean(ir, a, 4)) {
			/* b != 0 => b, b == 0 => b ^ 1 for a 0/1 value (a _Bool, `&&`...), as the comparison's i32 */
			ir_ref x = op == NODE_NE ? a : build_binary(ir, NODE_XOR, a, ir_const(ir, at, 1));
			if (at.bits == 32)
				return x;
			return build_unary(ir, at.bits < 32 ? NODE_ZEXT : NODE_TRUNC, IR_I32, x);
		}
		return IR_NONE;
	case NODE_SLT:
	case NODE_ULT:
		if (a == b) /* x < x => 0 */
			return ir_const(ir, t, 0);
		if (op == NODE_ULT && bc && c == 0) /* x <u 0 => 0 */
			return ir_const(ir, t, 0);
		return IR_NONE;
	case NODE_SLE:
	case NODE_ULE:
		if (a == b) /* x <= x => 1 */
			return ir_const(ir, t, 1);
		if (op == NODE_ULE && is_const_value(ir, a, 0)) /* 0 <=u x => 1 */
			return ir_const(ir, t, 1);
		return IR_NONE;

	case NODE_FMUL:
	case NODE_FDIV:
		if (is_const_double(ir, b, 1.0)) /* x * 1.0 => x, x / 1.0 => x (exact, NaN and -0 too) */
			return a;
		return IR_NONE;

	default:
		return IR_NONE;
	}
}

static ir_ref build_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	struct ctype from = ir_type(ir, a);
	struct ctype t = ops[op].flags & OP_COMPARE ? IR_I32 : from;
	i64 v;

	/* Canonical operand order: constants right, otherwise lower ref first. */
	if ((ops[op].flags & OP_COMMUTATIVE) && !ir_is_const(ir, b) && (ir_is_const(ir, a) || a > b)) {
		ir_ref tmp = a;
		a = b;
		b = tmp;
	}

	if (ir_is_const(ir, a) && ir_is_const(ir, b)
			&& ir_fold(op, from, t, const_value(ir, a), const_value(ir, b), &v)) {
		drop(ir, a);
		drop(ir, b);
		return ir_const(ir, t, v);
	}

	ir_ref r = simplify_binary(ir, op, a, b, t);
	if (r) {
		drop(ir, a);
		drop(ir, b);
		return r;
	}

	return value_node(ir, op, 2, a, b, t);
}

ir_ref ir_unary(struct ir *ir, enum ir_op op, struct ctype result, ir_ref a)
{
	u32 mark = ir->ngarbage;
	return collect(ir, mark, build_unary(ir, op, result, a));
}

ir_ref ir_binary(struct ir *ir, enum ir_op op, ir_ref a, ir_ref b)
{
	u32 mark = ir->ngarbage;
	return collect(ir, mark, build_binary(ir, op, a, b));
}

/* ---------------------------------------------------------------- */
/* Control flow                                                     */
/* ---------------------------------------------------------------- */

/* A node with `n` out-of-line inputs. */
static ir_ref ext_node(struct ir *ir, enum ir_op op, struct ctype t, u32 n, const ir_ref *ins)
{
	ir_ref r = node_new(ir, op, 0, t);
	ext_alloc(ir, r, n);
	for (u32 i = 0; i < n; i++)
		add_input(ir, r, ins[i]);
	return r;
}

ir_ref ir_return(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref value)
{
	ir_ref ins[3] = { ctrl, mem, value };
	ir_ref r = ext_node(ir, NODE_RETURN, type_ctrl, value ? 3 : 2, ins);
	add_input(ir, ir->stop, r);
	return r;
}

void ir_trap(struct ir *ir, ir_ref ctrl, ir_ref mem)
{
	ir_ref r = node_new(ir, NODE_TRAP, 2, type_ctrl);
	set_input(ir, r, 0, ctrl);
	set_input(ir, r, 1, mem);
	add_input(ir, ir->stop, r);
}

/* ---------------------------------------------------------------- */
/* Memory                                                           */
/* ---------------------------------------------------------------- */

ir_ref ir_proj(struct ir *ir, ir_ref tuple, u32 index, struct ctype t)
{
	u64 payload = (u64)tuple | ((u64)index << 32);
	ir_ref r = gvn_lookup(ir, NODE_PROJ, t, payload);
	if (r)
		return r;
	r = node_new(ir, NODE_PROJ, 1, t);
	set_input(ir, r, 0, tuple);
	ir->nodes[r].u.in[1] = index;
	gvn_insert(ir, r);
	return r;
}

ir_ref ir_initial_memory(struct ir *ir)
{
	return ir_proj(ir, ir->start, 0, IR_MEM);
}

ir_ref ir_slot(struct ir *ir, u32 size, u32 align)
{
	if (ir->nslots == ir->slotcap) {
		ir->slotcap *= 2;
		ir->slots = xrealloc(ir->slots, ir->slotcap * sizeof(*ir->slots));
	}
	u32 index = ir->nslots++;
	ir->slots[index] = (struct ir_slot) { size, align, false };
	ir_ref r = node_new(ir, NODE_SLOT, 0, IR_I64);
	ir->nodes[r].u.value = index;
	gvn_insert(ir, r);
	return r;
}

ir_ref ir_global(struct ir *ir, u32 symbol)
{
	ir_ref r = gvn_lookup(ir, NODE_GLOBAL, IR_I64, symbol);
	if (r)
		return r;
	r = node_new(ir, NODE_GLOBAL, 0, IR_I64);
	ir->nodes[r].u.value = symbol;
	gvn_insert(ir, r);
	return r;
}

/*
 * An address as base + offset. Constant offsets fold into ADD with the
 * constant on the right; `object + variable` keeps the object as its base
 * with an unknown offset.
 */
struct base_offset {
	ir_ref base;
	i64 offset;
	bool known;  /* the offset is exact */
};

static bool is_object(const struct ir *ir, ir_ref r);

static struct base_offset decompose(const struct ir *ir, ir_ref a)
{
	i64 offset = 0;
	bool known = true;
	for (u32 depth = 0; depth < 32; depth++) {
		const struct ir_node *n = &ir->nodes[a];
		if (n->op == NODE_ADD && ir_is_const(ir, ir_in(ir, a, 1))) {
			offset += const_value(ir, ir_in(ir, a, 1));
			a = ir_in(ir, a, 0);
			continue;
		}
		if (n->op == NODE_ADD || n->op == NODE_SUB) {
			/* pointer + index: whichever operand is based on an object */
			struct base_offset l = decompose(ir, ir_in(ir, a, 0));
			if (is_object(ir, l.base))
				return (struct base_offset) { l.base, 0, false };
			if (n->op == NODE_ADD) {
				struct base_offset r = decompose(ir, ir_in(ir, a, 1));
				if (is_object(ir, r.base))
					return (struct base_offset) { r.base, 0, false };
			}
		}
		break;
	}
	return (struct base_offset) { a, offset, known };
}

bool ir_address_constant(const struct ir *ir, ir_ref addr, u32 *symbol, i64 *offset)
{
	u64 addend = 0;
	while (ir_node(ir, addr)->op == NODE_ADD && ir_is_const(ir, ir_in(ir, addr, 1))) {
		addend += ir_node(ir, ir_in(ir, addr, 1))->u.value;
		addr = ir_in(ir, addr, 0);
	}
	if (ir_node(ir, addr)->op != NODE_GLOBAL)
		return false;
	*symbol = (u32)ir_node(ir, addr)->u.value;
	*offset = (i64)addend;
	return true;
}

i32 ir_slot_of(const struct ir *ir, ir_ref addr)
{
	ir_ref b = decompose(ir, addr).base;
	return ir->nodes[b].op == NODE_SLOT ? (i32)ir->nodes[b].u.value : -1;
}

static bool is_object(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].op == NODE_SLOT || ir->nodes[r].op == NODE_GLOBAL;
}

/* A stack object whose address never escaped: unknown pointers and callees can't reach it. */
static bool is_private(const struct ir *ir, ir_ref r)
{
	return ir->nodes[r].op == NODE_SLOT && !ir->slots[ir->nodes[r].u.value].escaped;
}

/*
 * A pointer that comes from outside the function's own address
 * computations (a parameter, a loaded value, a call result, a constant):
 * it can only point to escaped objects. Other bases (Phis, arbitrary
 * arithmetic) might be derived from anything, private slots included.
 */
static bool is_foreign(const struct ir *ir, ir_ref r)
{
	u8 op = ir->nodes[r].op;
	return op == NODE_PARAM || op == NODE_LOAD || op == NODE_CONST
		|| (op == NODE_PROJ && ir->nodes[ir_in(ir, r, 0)].op != NODE_START);
}

/*
 * Can the `asize` bytes at `a` overlap the `bsize` bytes at `b`?
 * Distinct objects never overlap; accesses to one object overlap if their
 * exact offsets do; a foreign pointer can't reach a private stack object.
 */
static bool may_alias(const struct ir *ir, ir_ref a, u32 asize, ir_ref b, u32 bsize)
{
	struct base_offset x = decompose(ir, a), y = decompose(ir, b);
	if (x.base == y.base)
		return !x.known || !y.known || (x.offset < y.offset + (i64)bsize && y.offset < x.offset + (i64)asize);
	if (is_object(ir, x.base) && is_object(ir, y.base))
		return false;
	if ((is_private(ir, x.base) && is_foreign(ir, y.base)) || (is_private(ir, y.base) && is_foreign(ir, x.base)))
		return false;
	return true;
}

static u32 access_size(struct ctype t)
{
	return t.bits / 8;
}

bool ir_may_clobber(const struct ir *ir, ir_ref producer, ir_ref addr, u32 size)
{
	const struct ir_node *m = &ir->nodes[producer];
	switch (m->op) {
	case NODE_STORE:
		return !(m->flags & IRF_VOLATILE) ? may_alias(ir, addr, size, ir_in(ir, producer, 2),
							     access_size(ir_type(ir, ir_in(ir, producer, 3)))) : true;
	case NODE_COPY:
		return may_alias(ir, addr, size, ir_in(ir, producer, 2), (u32)const_value(ir, ir_in(ir, producer, 4)));
	case NODE_CLEAR:
		return may_alias(ir, addr, size, ir_in(ir, producer, 2), (u32)const_value(ir, ir_in(ir, producer, 3)));
	case NODE_CALL:
		return !is_private(ir, decompose(ir, addr).base);
	case NODE_VLOAD:
	case NODE_ALLOCA:
	case NODE_STACKSAVE:
	case NODE_STACKRESTORE:
		return false;
	default:
		return true;
	}
}

ir_ref ir_load(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, struct ctype t)
{
	u32 size = access_size(t);

	/* Walk up the memory chain past stores that cannot affect this load. */
	for (u32 steps = 0; steps < 64; steps++) {
		const struct ir_node *m = &ir->nodes[mem];
		if (m->op == NODE_STORE && !(m->flags & IRF_VOLATILE)) {
			ir_ref sa = ir_in(ir, mem, 2), sv = ir_in(ir, mem, 3);
			if (sa == addr && ctype_eq(ir_type(ir, sv), t))
				return sv; /* store-to-load forwarding */
			if (may_alias(ir, addr, size, sa, access_size(ir_type(ir, sv))))
				break;
			mem = ir_in(ir, mem, 1);
		} else if (m->op == NODE_CLEAR || m->op == NODE_COPY) {
			ir_ref dst = ir_in(ir, mem, 2);
			u32 dsize = (u32)const_value(ir, ir_in(ir, mem, m->op == NODE_COPY ? 4 : 3));
			struct base_offset x = decompose(ir, addr), d = decompose(ir, dst);
			if (m->op == NODE_CLEAR && x.base == d.base && x.known && d.known && x.offset >= d.offset
					&& x.offset + size <= d.offset + dsize)
				return ir_const(ir, t, 0); /* reading zeroed memory (0.0 is all zero bits) */
			if (may_alias(ir, addr, size, dst, dsize))
				break;
			mem = ir_in(ir, mem, 1);
		} else if (m->op == NODE_PROJ && ir->nodes[ir_in(ir, mem, 0)].op == NODE_CALL
				&& is_private(ir, decompose(ir, addr).base)) {
			mem = ir_in(ir, ir_in(ir, mem, 0), 1); /* calls can't touch private stack objects */
		} else if (m->op == NODE_PROJ && (ir->nodes[ir_in(ir, mem, 0)].op == NODE_VLOAD
				|| ir->nodes[ir_in(ir, mem, 0)].op == NODE_ALLOCA || ir->nodes[ir_in(ir, mem, 0)].op == NODE_STACKSAVE)) {
			mem = ir_in(ir, ir_in(ir, mem, 0), 1); /* a volatile load or an allocation writes nothing */
		} else if (m->op == NODE_STACKRESTORE) {
			mem = ir_in(ir, mem, 1); /* freeing writes nothing (what lived there is dead) */
		} else {
			break;
		}
	}

	ir_ref ins[3] = { ctrl, mem, addr };
	return ext_node(ir, NODE_LOAD, t, 3, ins);
}

ir_ref ir_asm(struct ir *ir, ir_ref ctrl, ir_ref mem, const struct ir_asm *as,
	      const ir_ref *args, u32 nargs)
{
	if (ir->nasms == ir->capasms) {
		ir->capasms = ir->capasms ? ir->capasms * 2 : 4;
		ir->asms = xrealloc(ir->asms, ir->capasms * sizeof(*ir->asms));
	}
	u32 index = ir->nasms++;
	ir->asms[index] = *as;
	ir_ref ins[3 + IR_ASM_MAX] = { ctrl, mem, ir_const(ir, IR_I32, index) };
	memcpy(ins + 3, args, nargs * sizeof(*args));
	return ext_node(ir, NODE_ASM, type_tuple, nargs + 3, ins);
}

ir_ref ir_atomic(struct ir *ir, ir_ref ctrl, ir_ref mem, u32 desc, ir_ref addr, ir_ref value, ir_ref expected)
{
	ir_keep(ir, addr);
	ir_keep(ir, value);
	ir_keep(ir, expected);
	ir_ref descriptor = ir_const(ir, IR_I32, desc);
	ir_unkeep(ir, expected);
	ir_unkeep(ir, value);
	ir_unkeep(ir, addr);
	ir_ref ins[] = { ctrl, mem, descriptor, addr, value, expected };
	return ext_node(ir, NODE_ATOMIC, type_tuple, expected ? 6 : value ? 5 : addr ? 4 : 3, ins);
}

ir_ref ir_load_volatile(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, struct ctype t)
{
	ir_ref ins[3] = { ctrl, mem, addr };
	struct ctype tuple = type_tuple;
	tuple.bits = t.bits; /* the access width survives a discarded value projection */
	ir_ref r = ext_node(ir, NODE_VLOAD, tuple, 3, ins);
	return r;
}

ir_ref ir_store(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref addr, ir_ref value, bool is_volatile)
{
	/* Storing back what was just loaded from the same place changes nothing. */
	if (!is_volatile && ir->nodes[value].op == NODE_LOAD && ir_in(ir, value, 1) == mem && ir_in(ir, value, 2) == addr)
		return mem;
	ir_ref ins[4] = { ctrl, mem, addr, value };
	ir_ref r = ext_node(ir, NODE_STORE, IR_MEM, 4, ins);
	if (is_volatile)
		ir->nodes[r].flags |= IRF_VOLATILE;
	return r;
}

/* A field of a small object whose contents are known: bytes [offset, offset + size) hold `value`. */
struct known_field {
	u32 offset, size;
	ir_ref value;
};

/*
 * The bytes [0, size) of stack object `slot` in memory state `mem`, if
 * that state is a Clear of it followed only by stores into it (an
 * initialized struct, a compound literal): the stored fields (the rest
 * is zero). Walking back the chain sees every write in between, so no
 * escape can hide one.
 */
static bool known_contents(const struct ir *ir, ir_ref mem, ir_ref slot, u32 size, struct known_field *f, u32 *nf, u32 max)
{
	*nf = 0;
	for (u32 steps = 0; steps < 2 * max; steps++) {
		const struct ir_node *n = &ir->nodes[mem];
		if (n->op == NODE_CLEAR) {
			struct base_offset b = decompose(ir, ir_in(ir, mem, 2));
			return b.base == slot && b.known && b.offset <= 0 && ir_is_const(ir, ir_in(ir, mem, 3))
			       && const_value(ir, ir_in(ir, mem, 3)) + b.offset >= (i64)size;
		}
		if (n->op != NODE_STORE || (n->flags & IRF_VOLATILE))
			return false;
		struct base_offset b = decompose(ir, ir_in(ir, mem, 2));
		ir_ref v = ir_in(ir, mem, 3);
		struct ctype t = ir->nodes[v].type;
		if (b.base != slot || !b.known || (t.kind != IRT_INT && t.kind != IRT_FLOAT) || t.bits == 80)
			return false;
		u32 w = t.bits / 8;
		if (b.offset < 0 || (u64)b.offset + w > size) {
			if (b.offset + (i64)w <= 0 || b.offset >= (i64)size) {
				mem = ir_in(ir, mem, 1); /* outside the copied bytes */
				continue;
			}
			return false;
		}
		/* (walking back: a store under a later one is overwritten, if wholly; partly: give up) */
		bool hidden = false;
		for (u32 i = 0; i < *nf; i++) {
			bool overlap = (u32)b.offset < f[i].offset + f[i].size && f[i].offset < (u32)b.offset + w;
			if (overlap && f[i].offset <= (u32)b.offset && (u32)b.offset + w <= f[i].offset + f[i].size)
				hidden = true;
			else if (overlap)
				return false;
		}
		if (!hidden) {
			if (*nf == max)
				return false;
			f[(*nf)++] = (struct known_field) { (u32)b.offset, w, v };
		}
		mem = ir_in(ir, mem, 1);
	}
	return false;
}

ir_ref ir_copy(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref dst, ir_ref src, u32 size)
{
	if (!size || dst == src)
		return mem;
	/*
	 * A copy of a small object just initialized (u[n] = (struct use){ a,
	 * b, c }): its fields stored where they go, the object itself is then
	 * write-only (removed at the end).
	 */
	struct base_offset sb = decompose(ir, src), db = decompose(ir, dst);
	struct known_field f[8];
	u32 nf;
	if (size <= 32 && ir->nodes[sb.base].op == NODE_SLOT && sb.known && sb.offset == 0 && db.base != sb.base
			&& known_contents(ir, mem, sb.base, size, f, &nf, 8)) {
		u8 covered[32] = { 0 };
		for (u32 i = 0; i < nf; i++)
			memset(covered + f[i].offset, 1, f[i].size);
		ir_keep(ir, dst);
		ir_keep(ir, ctrl);
		for (u32 i = 0; i < nf; i++) {
			ir_ref a = f[i].offset ? ir_binary(ir, NODE_ADD, dst, ir_const(ir, IR_I64, f[i].offset)) : dst;
			mem = ir_store(ir, ctrl, mem, a, f[i].value, false);
		}
		/* the bytes no field holds: zero, as the Clear left them */
		for (u32 at = 0; at < size;) {
			if (covered[at]) {
				at++;
				continue;
			}
			u32 w = 1;
			while (w < 8 && at % (2 * w) == 0 && at + 2 * w <= size) {
				bool all = true;
				for (u32 k = at; k < at + 2 * w; k++)
					all &= !covered[k];
				if (!all)
					break;
				w *= 2;
			}
			struct ctype t = { IRT_INT, (u8)(8 * w) };
			ir_ref a = at ? ir_binary(ir, NODE_ADD, dst, ir_const(ir, IR_I64, at)) : dst;
			mem = ir_store(ir, ctrl, mem, a, ir_const(ir, t, 0), false);
			at += w;
		}
		ir_unkeep(ir, ctrl);
		ir_unkeep(ir, dst);
		ir_kill_if_unused(ir, dst);
		ir_kill_if_unused(ir, src);
		return mem;
	}
	ir_ref ins[5] = { ctrl, mem, dst, src, ir_const(ir, IR_I64, size) };
	return ext_node(ir, NODE_COPY, IR_MEM, 5, ins);
}

ir_ref ir_clear(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref dst, u32 size)
{
	if (!size)
		return mem;
	ir_ref ins[4] = { ctrl, mem, dst, ir_const(ir, IR_I64, size) };
	return ext_node(ir, NODE_CLEAR, IR_MEM, 4, ins);
}

ir_ref ir_call(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref callee, u32 sig, u32 nargs, const ir_ref *args)
{
	ir_keep(ir, callee);
	ir_ref s = ir_const(ir, IR_I32, sig);
	ir_unkeep(ir, callee);
	ir_ref r = node_new(ir, NODE_CALL, 0, type_tuple);
	ext_alloc(ir, r, 4 + nargs);
	add_input(ir, r, ctrl);
	add_input(ir, r, mem);
	add_input(ir, r, callee);
	add_input(ir, r, s);
	for (u32 i = 0; i < nargs; i++)
		add_input(ir, r, args[i]);
	return r;
}

#define GROW(arr, n, cap) do { \
		if ((n) == (cap)) { \
			(cap) = (cap) ? (cap) * 2 : 16; \
			(arr) = xrealloc((arr), (cap) * sizeof(*(arr))); \
		} \
	} while (0)

u32 ir_add_field(struct ir *ir, u32 offset, struct ctype type)
{
	GROW(ir->fields, ir->nfields, ir->capfields);
	ir->fields[ir->nfields] = (struct ir_field) { offset, type };
	return ir->nfields++;
}

u32 ir_add_arg(struct ir *ir, struct ir_arg arg)
{
	GROW(ir->args, ir->nargs, ir->capargs);
	ir->args[ir->nargs] = arg;
	return ir->nargs++;
}

u32 ir_add_sig(struct ir *ir, struct ir_sig sig)
{
	GROW(ir->sigs, ir->nsigs, ir->capsigs);
	ir->sigs[ir->nsigs] = sig;
	return ir->nsigs++;
}

ir_ref ir_va_arg_aggregate(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, ir_ref dst, u32 arg)
{
	ir_keep(ir, ap);
	ir_keep(ir, dst);
	ir_ref desc = ir_const(ir, IR_I32, (i64)(IR_VAARG_AGGREGATE | arg));
	ir_unkeep(ir, dst);
	ir_unkeep(ir, ap);
	ir_ref ins[5] = { ctrl, mem, ap, desc, dst };
	ir_ref t = ext_node(ir, NODE_VAARG, type_tuple, 5, ins);
	return ir_proj(ir, t, 0, IR_MEM);
}

ir_ref ir_va_start(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, u32 named)
{
	ir_ref ins[4] = { ctrl, mem, ap, ir_const(ir, IR_I32, named) };
	return ext_node(ir, NODE_VASTART, IR_MEM, 4, ins);
}

ir_ref ir_va_arg(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref ap, struct ctype t)
{
	ir_ref ins[4] = { ctrl, mem, ap, ir_const(ir, IR_I32, t.kind << 8 | t.bits) };
	return ext_node(ir, NODE_VAARG, type_tuple, 4, ins);
}

ir_ref ir_alloca(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref size, u32 align)
{
	ir_ref ins[4] = { ctrl, mem, size, ir_const(ir, IR_I64, align) };
	return ext_node(ir, NODE_ALLOCA, type_tuple, 4, ins);
}

ir_ref ir_stack_save(struct ir *ir, ir_ref ctrl, ir_ref mem)
{
	ir_ref ins[2] = { ctrl, mem };
	return ext_node(ir, NODE_STACKSAVE, type_tuple, 2, ins);
}

ir_ref ir_stack_restore(struct ir *ir, ir_ref ctrl, ir_ref mem, ir_ref position)
{
	ir_ref ins[3] = { ctrl, mem, position };
	return ext_node(ir, NODE_STACKRESTORE, IR_MEM, 3, ins);
}

/* A fresh mark epoch covering the current nodes: `marks[r] == epoch` means marked. */
static u32 new_epoch(struct ir *ir)
{
	if (ir->markcap < ir->count) {
		free(ir->marks);
		ir->markcap = ir->cap;
		ir->marks = xcalloc(ir->markcap, sizeof(*ir->marks));
		ir->epoch = 0;
	}
	if (++ir->epoch == 0) {
		memset(ir->marks, 0, ir->markcap * sizeof(*ir->marks));
		ir->epoch = 1;
	}
	return ir->epoch;
}

/* The shared work stack, with room for `n` entries. */
static ir_ref *work_stack(struct ir *ir, u32 n)
{
	if (ir->workcap < n) {
		ir->workcap = n > 2 * ir->workcap ? n : 2 * ir->workcap;
		ir->work = xrealloc(ir->work, ir->workcap * sizeof(*ir->work));
	}
	return ir->work;
}

void ir_escape(struct ir *ir, ir_ref addr)
{
	new_epoch(ir);

	ir_ref stack[64];
	ir_ref *st = stack;
	u32 sp = 0, cap = 64;
	st[sp++] = addr;
	while (sp) {
		ir_ref r = st[--sp];
		if (!r || ir->marks[r] == ir->epoch)
			continue;
		ir->marks[r] = ir->epoch;
		const struct ir_node *n = &ir->nodes[r];
		u32 from = 0, to = 0;
		if (n->op == NODE_SLOT) {
			ir->slots[n->u.value].escaped = true;
		} else if (n->op == NODE_ADD || n->op == NODE_SUB) {
			to = 2; /* pointer arithmetic: the pointer is one of the operands */
		} else if (n->op == NODE_PHI) {
			from = 1;
			to = n->nin;
		}
		for (u32 i = from; i < to; i++) {
			if (sp == cap) {
				cap *= 2;
				if (st == stack) {
					st = xmalloc(cap * sizeof(*st));
					memcpy(st, stack, sizeof(stack));
				} else {
					st = xrealloc(st, cap * sizeof(*st));
				}
			}
			st[sp++] = ir_in(ir, r, i);
		}
	}
	if (st != stack)
		free(st);
}

/* Is every use of the address `a` (and addresses derived from it by adding constants) a write? */
static bool only_written(const struct ir *ir, ir_ref a, u32 depth)
{
	const struct ir_node *n = &ir->nodes[a];
	if (depth > 16)
		return false;
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir->uses[n->outoff + k];
		if (!u)
			return false; /* pinned by someone */
		const struct ir_node *un = &ir->nodes[u];
		if (un->op == NODE_ADD && ir_is_const(ir, ir_in(ir, u, 1)) && ir_in(ir, u, 0) == a) {
			if (!only_written(ir, u, depth + 1))
				return false;
		} else if (un->op == NODE_STORE && !(un->flags & IRF_VOLATILE)) {
			if (ir_in(ir, u, 3) == a || ir_in(ir, u, 2) != a)
				return false; /* the address itself is stored somewhere */
		} else if (un->op == NODE_CLEAR || (un->op == NODE_COPY && ir_in(ir, u, 3) != a)) {
			if (ir_in(ir, u, 2) != a)
				return false;
		} else {
			return false; /* read, compared, passed, ... */
		}
	}
	return true;
}

/* Bypass and delete the writes to `a` (see only_written()). */
static void delete_writes(struct ir *ir, ir_ref a)
{
	for (u32 k = ir->nodes[a].nout; k-- > 0;) {
		if (k >= ir->nodes[a].nout)
			continue;
		ir_ref u = ir->uses[ir->nodes[a].outoff + k];
		u8 op = ir->nodes[u].op;
		if (op == NODE_ADD) {
			delete_writes(ir, u);
			continue;
		}
		/* The memory after the write is the memory before it. */
		ir_ref before = ir_in(ir, u, 1);
		while (ir->nodes[u].nout) {
			struct ir_node *w = &ir->nodes[u];
			ir_ref user = ir->uses[w->outoff + w->nout - 1];
			if (!user) {
				remove_use(ir, u, IR_NONE);
				add_use(ir, before, IR_NONE);
				continue;
			}
			for (u32 i = 0; i < ir->nodes[user].nin; i++)
				if (ir_in(ir, user, i) == u)
					set_input(ir, user, i, before);
		}
		kill(ir, u, IR_NONE);
		k = ir->nodes[a].nout;
	}
}

void ir_optimize_memory(struct ir *ir)
{
	/*
	 * Write-only stack objects: a slot that never escaped and is never
	 * read is dead, and so is every store to it.
	 */
	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == NODE_SLOT && !ir->slots[n->u.value].escaped && n->nout && only_written(ir, r, 0))
			delete_writes(ir, r);
	}

	/*
	 * Dead stores: a store whose memory is used only by another store to
	 * the same location (of the same size) is overwritten before anything
	 * can observe it.
	 */
	bool changed = true;
	while (changed) {
		changed = false;
		for (ir_ref r = 1; r < ir->count; r++) {
			const struct ir_node *n = &ir->nodes[r];
			if (n->op != NODE_STORE || (n->flags & IRF_VOLATILE) || n->nout != 1)
				continue;
			ir_ref u = ir->uses[n->outoff];
			const struct ir_node *un = &ir->nodes[u];
			if (!u || un->op != NODE_STORE || (un->flags & IRF_VOLATILE) || ir_in(ir, u, 1) != r
					|| ir_in(ir, u, 2) != ir_in(ir, r, 2)
					|| access_size(ir_type(ir, ir_in(ir, u, 3))) != access_size(ir_type(ir, ir_in(ir, r, 3))))
				continue;
			set_input(ir, u, 1, ir_in(ir, r, 1));
			kill(ir, r, IR_NONE);
			changed = true;
		}
	}
}

ir_ref ir_if(struct ir *ir, ir_ref ctrl, ir_ref cond)
{
	ir_ref r = node_new(ir, NODE_IF, 2, type_tuple);
	set_input(ir, r, 0, ctrl);
	set_input(ir, r, 1, cond);
	return r;
}

ir_ref ir_cproj(struct ir *ir, ir_ref if_node, u32 index)
{
	ir_ref r = node_new(ir, NODE_CPROJ, 1, type_ctrl);
	set_input(ir, r, 0, if_node);
	ir->nodes[r].u.in[1] = index;
	return r;
}

ir_ref ir_jumptable(struct ir *ir, ir_ref ctrl, ir_ref index, u32 n, const u32 *entries, u32 ntargets)
{
	GROW(ir->tables, ir->ntables, ir->captables);
	struct ir_table *t = &ir->tables[ir->ntables];
	t->first = ir->ntable_entries;
	t->n = n;
	t->ntargets = ntargets;
	for (u32 i = 0; i < n; i++) {
		GROW(ir->table_entries, ir->ntable_entries, ir->captable_entries);
		ir->table_entries[ir->ntable_entries++] = entries[i];
	}
	ir_keep(ir, index);
	ir_ref k = ir_const(ir, IR_I32, ir->ntables++);
	ir_unkeep(ir, index);
	ir_ref r = node_new(ir, NODE_JUMPTABLE, 0, type_tuple);
	ext_alloc(ir, r, 3);
	add_input(ir, r, ctrl);
	add_input(ir, r, index);
	add_input(ir, r, k);
	return r;
}

ir_ref ir_region(struct ir *ir, u32 n, const ir_ref *ctrls)
{
	ir_ref r = node_new(ir, NODE_REGION, 0, type_ctrl);
	ext_alloc(ir, r, n);
	for (u32 i = 0; i < n; i++)
		add_input(ir, r, ctrls[i]);
	return r;
}

ir_ref ir_loop(struct ir *ir, ir_ref entry)
{
	ir_ref r = node_new(ir, NODE_LOOP, 0, type_ctrl);
	ext_alloc(ir, r, 2);
	add_input(ir, r, entry);
	add_input(ir, r, IR_NONE); /* back edge, set when the body is done */
	return r;
}

ir_ref ir_phi(struct ir *ir, ir_ref region, struct ctype t, u32 n, const ir_ref *values)
{
	ir_ref r = node_new(ir, NODE_PHI, 0, t);
	ext_alloc(ir, r, n + 1);
	add_input(ir, r, region);
	for (u32 i = 0; i < n; i++)
		add_input(ir, r, values[i]);
	return r;
}

/* Delete input `i` of an IRF_EXT node, shifting the later ones down. */
static void remove_input(struct ir *ir, ir_ref r, u32 i)
{
	struct ir_node *n = &ir->nodes[r];
	ir_ref *ins = ir->ins + n->u.ext.off;
	if (ins[i])
		remove_use(ir, ins[i], r);
	memmove(ins + i, ins + i + 1, (n->nin - i - 1) * sizeof(*ins));
	n->nin -= 1;
}

void ir_region_remove_input(struct ir *ir, ir_ref region, u32 i)
{
	ir_ref stack[16];
	ir_ref *phis = stack;
	u32 nphis = 0;

	/* Collect the Phis first: simplifying them edits the use list. */
	struct ir_node *n = &ir->nodes[region];
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir->uses[n->outoff + k];
		if (u && ir->nodes[u].op == NODE_PHI && ir_in(ir, u, 0) == region) {
			if (nphis == 16 && phis == stack) {
				phis = xmalloc(n->nout * sizeof(*phis));
				memcpy(phis, stack, sizeof(stack));
			}
			phis[nphis++] = u;
		}
	}
	for (u32 k = 0; k < nphis; k++)
		remove_input(ir, phis[k], i + 1);
	remove_input(ir, region, i);
	for (u32 k = 0; k < nphis; k++)
		if (ir->nodes[phis[k]].op == NODE_PHI)
			ir_phi_simplify(ir, phis[k]);
	if (phis != stack)
		free(phis);
}

ir_ref ir_phi_simplify(struct ir *ir, ir_ref phi)
{
	ir_ref unique = IR_NONE;
	u32 nin = ir->nodes[phi].nin;

	for (u32 i = 1; i < nin; i++) {
		ir_ref v = ir_in(ir, phi, i);
		if (v == IR_NONE)
			return phi; /* incomplete */
		if (v == phi)
			continue;
		if (unique && v != unique)
			return phi;
		unique = v;
	}
	if (!unique)
		return phi;

	ir_subsume(ir, phi, unique);
	return unique;
}

static void remove_input(struct ir *ir, ir_ref r, u32 i);

static bool is_control(const struct ir *ir, ir_ref r)
{
	u8 k = ir->nodes[r].type.kind;
	return k == IRT_CTRL || k == IRT_TUPLE;
}

/* Delete a node unconditionally, detaching it from its inputs (which are queued for collection). */
static void destroy(struct ir *ir, ir_ref r)
{
	struct ir_node *n = &ir->nodes[r];
	if (gvn_eligible(n->op))
		gvn_remove(ir, r);
	u32 nin = n->op == NODE_PARAM || n->op == NODE_CPROJ || n->op == NODE_PROJ ? 1 : n->nin;
	for (u32 i = 0; i < nin; i++) {
		ir_ref in = ir_in(ir, r, i);
		if (in) {
			*input_slot(ir, r, i) = IR_NONE;
			remove_use(ir, in, r);
			drop(ir, in);
		}
	}
	n = &ir->nodes[r];
	n->op = NODE_DEAD;
	n->nin = 0;
	n->flags = 0;
	n->nout = 0;
	n->u.next_free = ir->free_list;
	ir->free_list = r;
	ir->live -= 1;
}

void ir_prune_unreachable(struct ir *ir)
{
	/* Simplifying Phis below may create nodes (values, never control): only
	 * the nodes that exist now are considered, and `reached` covers them. */
	u32 count = ir->count;
	u32 epoch = new_epoch(ir);
	const u32 *marks = ir->marks;
	ir_ref *stack = work_stack(ir, count);
	u32 sp = 0;
#define reached_(r) (marks[r] == epoch)

	/* Control reachable from Start (forward along control uses). */
	ir->marks[ir->start] = epoch;
	stack[sp++] = ir->start;
	while (sp) {
		ir_ref n = stack[--sp];
		const struct ir_node *nd = &ir->nodes[n];
		for (u32 k = 0; k < nd->nout; k++) {
			ir_ref u = ir->uses[nd->outoff + k];
			if (u && u < count && !reached_(u) && is_control(ir, u) && ir->nodes[u].op != NODE_STOP) {
				ir->marks[u] = epoch;
				stack[sp++] = u;
			}
		}
	}

	/* Live merges lose their inputs from unreachable control. */
	for (ir_ref r = 1; r < count; r++) {
		u8 op = ir->nodes[r].op;
		if (!reached_(r) || (op != NODE_REGION && op != NODE_LOOP))
			continue;
		for (u32 i = ir->nodes[r].nin; i-- > 0;) {
			ir_ref in = ir_in(ir, r, i);
			if (in && in < count && reached_(in))
				continue;
			if (op == NODE_LOOP && i == 0) {
				/* Entered only through a label inside its body (goto, case):
				 * no longer a natural loop, just a merge. */
				ir->nodes[r].op = NODE_REGION;
			}
			ir_region_remove_input(ir, r, i);
		}
	}

	/* Delete the unreachable control nodes and the Phis hanging off them. */
	u32 mark = ir->ngarbage;
	for (ir_ref r = 1; r < count; r++) {
		struct ir_node *n = &ir->nodes[r];
		if (n->op == NODE_DEAD || reached_(r) || !is_control(ir, r) || n->op == NODE_STOP)
			continue;
		if (n->op == NODE_RETURN || n->op == NODE_TRAP) {
			const struct ir_node *stop = &ir->nodes[ir->stop];
			for (u32 i = 0; i < stop->nin; i++) {
				if (ir_in(ir, ir->stop, i) == r) {
					remove_input(ir, ir->stop, i);
					break;
				}
			}
		}
		for (u32 k = 0; k < ir->nodes[r].nout; k++) {
			ir_ref u = ir->uses[ir->nodes[r].outoff + k];
			if (u && ir->nodes[u].op == NODE_PHI)
				drop(ir, u);
		}
	}
	for (ir_ref r = 1; r < count; r++) {
		u8 op = ir->nodes[r].op;
		if (op != NODE_DEAD && !reached_(r) && is_control(ir, r) && op != NODE_STOP)
			destroy(ir, r);
	}
	/* Phis of deleted merges, then anything left without uses. */
	for (u32 i = mark; i < ir->ngarbage; i++) {
		ir_ref g = ir->garbage[i];
		if (ir->nodes[g].op == NODE_PHI && ir_in(ir, g, 0) == IR_NONE)
			destroy(ir, g);
	}
	for (u32 i = mark; i < ir->ngarbage; i++)
		kill(ir, ir->garbage[i], IR_NONE);
	ir->ngarbage = mark;
#undef reached_
}

/*
 * Dead node elimination: keep what control, effects (stores, copies,
 * clears, volatile loads) and pins depend on; delete the rest, which
 * includes cycles of values feeding only each other (a loop variable
 * nothing reads).
 */
void ir_remove_dead(struct ir *ir)
{
	u32 count = ir->count;
	u32 epoch = new_epoch(ir);
	u32 *keep = ir->marks; /* keep[r] == epoch: kept */
	ir_ref *stack = work_stack(ir, count);
	u32 sp = 0;

	for (ir_ref r = 1; r < count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == NODE_DEAD)
			continue;
		bool effect = n->op == NODE_STORE || n->op == NODE_COPY || n->op == NODE_CLEAR || n->op == NODE_VASTART
			      || n->op == NODE_STACKRESTORE;
		/* (an effect in unreachable code: its control was deleted) */
		if (effect && (!ir_in(ir, r, 0) || ir->nodes[ir_in(ir, r, 0)].op == NODE_DEAD))
			continue;
		bool root = is_control(ir, r) || effect;
		for (u32 k = 0; !root && k < n->nout; k++)
			root = ir->uses[n->outoff + k] == IR_NONE; /* pinned */
		if (root) {
			keep[r] = epoch;
			stack[sp++] = r;
		}
	}
	while (sp) {
		ir_ref r = stack[--sp];
		const struct ir_node *n = &ir->nodes[r];
		u32 nin = n->op == NODE_PARAM || n->op == NODE_CPROJ || n->op == NODE_PROJ ? 1 : n->nin;
		for (u32 i = 0; i < nin; i++) {
			ir_ref in = ir_in(ir, r, i);
			if (in && keep[in] != epoch) {
				keep[in] = epoch;
				stack[sp++] = in;
			}
		}
	}
	u32 mark = ir->ngarbage;
	for (ir_ref r = 1; r < count; r++)
		if (keep[r] != epoch && ir->nodes[r].op != NODE_DEAD)
			destroy(ir, r);
	ir->ngarbage = mark; /* everything dropped was either destroyed or is kept */
}

/* ---------------------------------------------------------------- */
/* Inlining                                                         */
/* ---------------------------------------------------------------- */

struct ir_saved_node {
	u8 op, flags;
	struct ctype type;
	u32 nin, in;        /* inputs: ins[in .. in + nin) (saved indices, or UINT32_MAX for none) */
	i64 payload;        /* Const value, Param/Proj/CProj index, Slot/Global/sig/table index */
};

struct ir_saved {
	struct ir_saved_node *n;
	u32 nn;
	u32 *ins;
	u32 nins;
	u32 start;          /* index of Start */
	u32 nparams;
	struct ir_slot *slots;
	u32 nslots;
	struct ir_sig *sigs;
	u32 nsigs;
	struct ir_arg *args;
	u32 nargs;
	struct ir_field *fields;
	u32 nfields;
	struct ir_table *tables;
	u32 ntables;
	u32 *entries;
	u32 nentries;
	/* the global symbols it refers to (a Global's payload indexes this): by name, for another translation unit */
	struct ir_saved_sym { char *name; u32 length, index; bool is_function, is_tls, is_static; } *syms;
	u32 nsyms;
	u8 (*f80)[10];      /* long double constants' bytes (a Const f80's payload indexes this: per-thread tables differ) */
	u32 nf80;
	const void *owner;  /* the translation unit it was saved in (there, symbol indices are kept) */
	bool exportable;    /* refers to no symbol of internal linkage: usable by other translation units */
};

static bool saved_payload_input(u8 op)
{
	return op == NODE_PARAM || op == NODE_PROJ || op == NODE_CPROJ;
}

/* What inlining a graph costs: its operations, not the nodes that make no code (constants, projections, merges). */
static u32 inline_cost(const struct ir *ir)
{
	u32 cost = 0;
	for (ir_ref r = 1; r < ir->count; r++) {
		switch (ir->nodes[r].op) {
		case NODE_DEAD: case NODE_CONST: case NODE_PROJ: case NODE_CPROJ: case NODE_REGION: case NODE_PHI:
		case NODE_PARAM: case NODE_START: case NODE_STOP: case NODE_RETURN:
			break;
		default:
			cost++;
		}
	}
	return cost;
}

struct ir_saved *ir_save(const struct ir *ir, u32 max_nodes)
{
	if (ir->is_variadic || ir->nasms || inline_cost(ir) > max_nodes)
		return NULL;
	u32 *map = xmalloc((ir->count + 1) * sizeof(u32));
	u32 nn = 0, nins = 0;
	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		map[r] = UINT32_MAX;
		if (n->op == NODE_DEAD || r == ir->stop)
			continue;
		if (n->op == NODE_VASTART || n->op == NODE_VAARG || n->op == NODE_ALLOCA || n->op == NODE_STACKSAVE
				|| n->op == NODE_STACKRESTORE) {
			free(map);
			return NULL;
		}
		map[r] = nn++;
		nins += saved_payload_input(n->op) ? 1 : n->nin;
	}
	struct ir_saved *s = xcalloc(1, sizeof(*s));
	s->n = xmalloc((nn + 1) * sizeof(*s->n));
	s->ins = xmalloc((nins + 1) * sizeof(u32));
	s->nn = nn;
	s->nins = nins;
	u32 at = 0;
	for (ir_ref r = 1; r < ir->count; r++) {
		if (map[r] == UINT32_MAX)
			continue;
		const struct ir_node *n = &ir->nodes[r];
		struct ir_saved_node *d = &s->n[map[r]];
		d->op = n->op;
		d->flags = n->flags & IRF_VOLATILE;
		d->type = n->type;
		d->nin = saved_payload_input(n->op) ? 1 : n->nin;
		d->in = at;
		d->payload = saved_payload_input(n->op) ? n->u.in[1] : (n->op == NODE_CONST || n->op == NODE_SLOT || n->op == NODE_GLOBAL) ? n->u.value : 0;
		for (u32 i = 0; i < d->nin; i++) {
			ir_ref in = ir_in(ir, r, i);
			s->ins[at++] = in ? map[in] : UINT32_MAX;
		}
		if (n->op == NODE_START)
			s->start = map[r];
		if (n->op == NODE_PARAM && n->u.in[1] + 1 > s->nparams)
			s->nparams = n->u.in[1] + 1;
		if (n->op == NODE_GLOBAL) {
			/* by its entry in the saved symbols */
			u32 k = 0;
			while (k < s->nsyms && s->syms[k].index != (u32)n->u.value)
				k++;
			if (k == s->nsyms) {
				const struct ir_symbol *sym = &ir->symbols[n->u.value];
				s->syms = xrealloc(s->syms, (s->nsyms + 1) * sizeof(*s->syms));
				char *name = xmalloc(sym->length + 1);
				memcpy(name, sym->name, sym->length);
				name[sym->length] = '\0';
				s->syms[s->nsyms++] = (struct ir_saved_sym) { name, sym->length, (u32)n->u.value, sym->is_function,
									    sym->is_thread_local, sym->is_static };
			}
			d->payload = k;
		}
		if (n->op == NODE_CONST && n->type.kind == IRT_FLOAT && n->type.bits == 80) {
			s->f80 = xrealloc(s->f80, (s->nf80 + 1) * sizeof(*s->f80));
			ir_float_bytes(n->type, n->u.value, s->f80[s->nf80]);
			d->payload = s->nf80++;
		}
	}
	s->owner = ir->inline_owner;
	s->exportable = true;
	for (u32 k = 0; k < s->nsyms; k++)
		s->exportable &= !s->syms[k].is_static;
	free(map);
#define COPY_TABLE(dst, ndst, src, nsrc) do { (ndst) = (nsrc); (dst) = xmalloc(((nsrc) + 1) * sizeof(*(dst))); \
		if (nsrc) memcpy((dst), (src), (nsrc) * sizeof(*(dst))); } while (0)
	COPY_TABLE(s->slots, s->nslots, ir->slots, ir->nslots);
	COPY_TABLE(s->sigs, s->nsigs, ir->sigs, ir->nsigs);
	COPY_TABLE(s->args, s->nargs, ir->args, ir->nargs);
	COPY_TABLE(s->fields, s->nfields, ir->fields, ir->nfields);
	COPY_TABLE(s->tables, s->ntables, ir->tables, ir->ntables);
	COPY_TABLE(s->entries, s->nentries, ir->table_entries, ir->ntable_entries);
#undef COPY_TABLE
	return s;
}

u32 ir_saved_size(const struct ir_saved *s)
{
	return s->nn;
}

bool ir_saved_exportable(const struct ir_saved *s)
{
	return s->exportable;
}

/*
 * Serialized: "XG01", then each table as a count and its elements as they
 * are in memory (the cache is per compiler binary: the layouts match),
 * then the symbols as (length, index, flags, name).
 */
struct sbuf {
	u8 *p;
	usize n, cap;
};

static void sb_put(struct sbuf *b, const void *data, usize n)
{
	while (b->n + n > b->cap) {
		b->cap = b->cap ? b->cap * 2 : 1024;
		b->p = xrealloc(b->p, b->cap);
	}
	if (n)
		memcpy(b->p + b->n, data, n);
	b->n += n;
}

static void sb_u32(struct sbuf *b, u32 v)
{
	sb_put(b, &v, 4);
}

static void sb_u64(struct sbuf *b, u64 v)
{
	sb_put(b, &v, 8);
}

/* (field by field: structs have padding, whose bytes are not the same from one run to the next) */
static void sb_ctype(struct sbuf *b, struct ctype t)
{
	sb_u32(b, (u32)t.kind | (u32)t.bits << 8);
}

static void sb_arg(struct sbuf *b, const struct ir_arg *a)
{
	sb_u32(b, a->kind);
	sb_ctype(b, a->type);
	sb_u32(b, a->size);
	sb_u32(b, a->align);
	sb_u32(b, a->fields);
	sb_u32(b, a->nfields);
}

void ir_saved_serialize(const struct ir_saved *s, u8 **data, usize *size)
{
	struct sbuf b = { 0 };
	sb_put(&b, "XG02", 4);
	sb_u32(&b, s->start);
	sb_u32(&b, s->nparams);
	sb_u32(&b, s->nn);
	for (u32 i = 0; i < s->nn; i++) {
		const struct ir_saved_node *n = &s->n[i];
		sb_u32(&b, (u32)n->op | (u32)n->flags << 8);
		sb_ctype(&b, n->type);
		sb_u32(&b, n->nin);
		sb_u32(&b, n->in);
		sb_u64(&b, (u64)n->payload);
	}
	sb_u32(&b, s->nins);
	sb_put(&b, s->ins, (usize)s->nins * 4);
	sb_u32(&b, s->nslots);
	for (u32 i = 0; i < s->nslots; i++) {
		sb_u32(&b, s->slots[i].size);
		sb_u32(&b, s->slots[i].align);
		sb_u32(&b, s->slots[i].escaped);
	}
	sb_u32(&b, s->nsigs);
	for (u32 i = 0; i < s->nsigs; i++) {
		const struct ir_sig *g = &s->sigs[i];
		sb_arg(&b, &g->ret);
		sb_u32(&b, g->params);
		sb_u32(&b, g->nparams);
		sb_u32(&b, g->nfixed);
		sb_u32(&b, (u32)g->variadic | (u32)g->sret << 1);
	}
	sb_u32(&b, s->nargs);
	for (u32 i = 0; i < s->nargs; i++)
		sb_arg(&b, &s->args[i]);
	sb_u32(&b, s->nfields);
	for (u32 i = 0; i < s->nfields; i++) {
		sb_u32(&b, s->fields[i].offset);
		sb_ctype(&b, s->fields[i].type);
	}
	sb_u32(&b, s->ntables);
	for (u32 i = 0; i < s->ntables; i++) {
		sb_u32(&b, s->tables[i].first);
		sb_u32(&b, s->tables[i].n);
		sb_u32(&b, s->tables[i].ntargets);
	}
	sb_u32(&b, s->nentries);
	sb_put(&b, s->entries, (usize)s->nentries * 4);
	sb_u32(&b, s->nf80);
	sb_put(&b, s->f80, (usize)s->nf80 * 10);
	sb_u32(&b, s->nsyms);
	for (u32 k = 0; k < s->nsyms; k++) {
		const struct ir_saved_sym *y = &s->syms[k];
		sb_u32(&b, y->length);
		sb_u32(&b, y->index);
		sb_u32(&b, (u32)y->is_function | (u32)y->is_tls << 1 | (u32)y->is_static << 2);
		sb_put(&b, y->name, y->length);
	}
	*data = b.p;
	*size = b.n;
}

struct rbuf {
	const u8 *p;
	usize n, at;
	bool bad;
};

static bool rb_get(struct rbuf *r, void *out, usize n)
{
	if (r->bad || r->n - r->at < n) {
		r->bad = true;
		return false;
	}
	if (n)
		memcpy(out, r->p + r->at, n);
	r->at += n;
	return true;
}

static u32 rb_u32(struct rbuf *r)
{
	u32 v = 0;
	rb_get(r, &v, 4);
	return v;
}

static struct ctype rb_ctype(struct rbuf *r)
{
	u32 v = rb_u32(r);
	return (struct ctype) { (u8)(v & 0xff), (u8)(v >> 8) };
}

static struct ir_arg rb_arg(struct rbuf *r)
{
	struct ir_arg a;
	memset(&a, 0, sizeof(a));
	a.kind = (u8)rb_u32(r);
	a.type = rb_ctype(r);
	a.size = rb_u32(r);
	a.align = rb_u32(r);
	a.fields = rb_u32(r);
	a.nfields = rb_u32(r);
	return a;
}

/* A count, and room for it (checked against what is left: a corrupt file cannot ask for much). */
static u32 rb_count(struct rbuf *r, usize each)
{
	u32 n = rb_u32(r);
	if (r->bad || (usize)n * each > r->n - r->at) {
		r->bad = true;
		return 0;
	}
	return n;
}

struct ir_saved *ir_saved_deserialize(const u8 *data, usize size, usize *used)
{
	struct rbuf r = { data, size, 0, false };
	char magic[4];
	if (!rb_get(&r, magic, 4) || memcmp(magic, "XG02", 4) != 0)
		return NULL;
	struct ir_saved *s = xcalloc(1, sizeof(*s));
	s->start = rb_u32(&r);
	s->nparams = rb_u32(&r);
	s->nn = rb_count(&r, 24);
	s->n = xcalloc(s->nn + 1, sizeof(*s->n));
	for (u32 i = 0; i < s->nn; i++) {
		struct ir_saved_node *n = &s->n[i];
		u32 v = rb_u32(&r);
		n->op = (u8)(v & 0xff);
		n->flags = (u8)(v >> 8);
		n->type = rb_ctype(&r);
		n->nin = rb_u32(&r);
		n->in = rb_u32(&r);
		u64 pl = 0;
		rb_get(&r, &pl, 8);
		n->payload = (i64)pl;
	}
	s->nins = rb_count(&r, 4);
	s->ins = xmalloc(((usize)s->nins + 1) * 4);
	rb_get(&r, s->ins, (usize)s->nins * 4);
	s->nslots = rb_count(&r, 12);
	s->slots = xcalloc(s->nslots + 1, sizeof(*s->slots));
	for (u32 i = 0; i < s->nslots; i++) {
		s->slots[i].size = rb_u32(&r);
		s->slots[i].align = rb_u32(&r);
		s->slots[i].escaped = rb_u32(&r) != 0;
	}
	s->nsigs = rb_count(&r, 40);
	s->sigs = xcalloc(s->nsigs + 1, sizeof(*s->sigs));
	for (u32 i = 0; i < s->nsigs; i++) {
		struct ir_sig *g = &s->sigs[i];
		g->ret = rb_arg(&r);
		g->params = rb_u32(&r);
		g->nparams = rb_u32(&r);
		g->nfixed = rb_u32(&r);
		u32 f = rb_u32(&r);
		g->variadic = f & 1;
		g->sret = f >> 1 & 1;
	}
	s->nargs = rb_count(&r, 24);
	s->args = xcalloc(s->nargs + 1, sizeof(*s->args));
	for (u32 i = 0; i < s->nargs; i++)
		s->args[i] = rb_arg(&r);
	s->nfields = rb_count(&r, 8);
	s->fields = xcalloc(s->nfields + 1, sizeof(*s->fields));
	for (u32 i = 0; i < s->nfields; i++) {
		s->fields[i].offset = rb_u32(&r);
		s->fields[i].type = rb_ctype(&r);
	}
	s->ntables = rb_count(&r, 12);
	s->tables = xcalloc(s->ntables + 1, sizeof(*s->tables));
	for (u32 i = 0; i < s->ntables; i++) {
		s->tables[i].first = rb_u32(&r);
		s->tables[i].n = rb_u32(&r);
		s->tables[i].ntargets = rb_u32(&r);
	}
	s->nentries = rb_count(&r, 4);
	s->entries = xmalloc(((usize)s->nentries + 1) * 4);
	rb_get(&r, s->entries, (usize)s->nentries * 4);
	s->nf80 = rb_count(&r, 10);
	s->f80 = xmalloc(((usize)s->nf80 + 1) * 10);
	rb_get(&r, s->f80, (usize)s->nf80 * 10);
	u32 ns = rb_u32(&r);
	if (ns > size)
		r.bad = true;
	s->syms = xcalloc(ns + 1, sizeof(*s->syms));
	for (u32 k = 0; k < ns && !r.bad; k++) {
		struct ir_saved_sym *y = &s->syms[k];
		y->length = rb_u32(&r);
		y->index = rb_u32(&r);
		u32 f = rb_u32(&r);
		y->is_function = f & 1;
		y->is_tls = f >> 1 & 1;
		y->is_static = f >> 2 & 1;
		if (y->length > size) {
			r.bad = true;
			break;
		}
		y->name = xmalloc(y->length + 1);
		rb_get(&r, y->name, y->length);
		y->name[y->length] = '\0';
		s->nsyms = k + 1;
	}
	if (r.bad) {
		ir_saved_free(s);
		return NULL;
	}
	s->owner = NULL;
	s->exportable = true;
	for (u32 k = 0; k < s->nsyms; k++)
		s->exportable &= !s->syms[k].is_static;
	*used = r.at;
	return s;
}

void ir_saved_free(struct ir_saved *s)
{
	if (!s)
		return;
	free(s->n);
	free(s->ins);
	free(s->slots);
	free(s->sigs);
	free(s->args);
	free(s->fields);
	free(s->tables);
	free(s->entries);
	for (u32 k = 0; k < s->nsyms; k++)
		free(s->syms[k].name);
	free(s->syms);
	free(s->f80);
	free(s);
}

/* A copy of the saved argument description `a` in ir's tables. */
static struct ir_arg copy_arg(struct ir *ir, const struct ir_saved *s, struct ir_arg a)
{
	u32 first = ir->nfields;
	for (u32 i = 0; i < a.nfields; i++)
		ir_add_field(ir, s->fields[a.fields + i].offset, s->fields[a.fields + i].type);
	a.fields = first;
	return a;
}

static u32 copy_sig(struct ir *ir, const struct ir_saved *s, u32 index)
{
	struct ir_sig sig = s->sigs[index];
	sig.ret = copy_arg(ir, s, sig.ret);
	struct ir_arg *tmp = xmalloc((sig.nparams + 1) * sizeof(*tmp));
	for (u32 i = 0; i < sig.nparams; i++)
		tmp[i] = copy_arg(ir, s, s->args[sig.params + i]);
	u32 first = ir->nargs;
	for (u32 i = 0; i < sig.nparams; i++)
		ir_add_arg(ir, tmp[i]);
	free(tmp);
	sig.params = first;
	return ir_add_sig(ir, sig);
}

struct inliner {
	struct ir *ir;
	const struct ir_saved *s;
	ir_ref *map;        /* saved index -> new node (0: not made; DEAD_CTRL: unreachable) */
	u8 *made;
	ir_ref ctrl, mem;
	const ir_ref *args;
	u32 *slot_map;      /* saved slot -> new slot node (lazily) */
	ir_ref *sub_ctrl, *sub_mem, *sub_val; /* per saved Call inlined in turn: what its projections are */
	u32 *sym_map;       /* saved symbol -> this translation unit's */
	ir_ref *rets;       /* (ctrl, mem, value) per live Return */
	u32 nrets;
};

static ir_ref inl_node(struct inliner *in, u32 i);

static ir_ref inl_input(struct inliner *in, u32 i, u32 k)
{
	u32 x = in->s->ins[in->s->n[i].in + k];
	return x == UINT32_MAX ? IR_NONE : inl_node(in, x);
}

static ir_ref inl_keep(struct inliner *in, u32 i, ir_ref r)
{
	in->map[i] = r;
	in->made[i] = 1;
	if (r)
		ir_keep(in->ir, r);
	return r;
}

static ir_ref inl_node(struct inliner *in, u32 i)
{
	if (in->made[i])
		return in->map[i];
	struct ir *ir = in->ir;
	const struct ir_saved *s = in->s;
	const struct ir_saved_node *n = &s->n[i];
	switch (n->op) {
	case NODE_START:
		return inl_keep(in, i, in->ctrl);
	case NODE_PARAM:
		return inl_keep(in, i, in->args[n->payload]);
	case NODE_CONST:
		if (n->type.kind == IRT_FLOAT && n->type.bits == 80) {
			long double d = 0;
			memcpy(&d, s->f80[n->payload], 10);
			return inl_keep(in, i, ir_const(ir, n->type, ir_float_bits(n->type, d)));
		}
		return inl_keep(in, i, ir_const(ir, n->type, n->payload));
	case NODE_GLOBAL:
		return inl_keep(in, i, ir_global(ir, in->sym_map[n->payload]));
	case NODE_SLOT: {
		const struct ir_slot *sl = &s->slots[n->payload];
		ir_ref r = ir_slot(ir, sl->size, sl->align);
		ir->slots[ir->nodes[r].u.value].escaped = sl->escaped;
		return inl_keep(in, i, r);
	}
	case NODE_PROJ: {
		ir_ref t = inl_input(in, i, 0);
		u32 ti = s->ins[n->in];
		if (s->n[ti].op == NODE_START)
			return inl_keep(in, i, in->mem); /* the initial memory */
		if (in->made[ti] == 2) {
			/* a projection of an inlined call */
			ir_ref v = n->payload == 0 ? in->sub_ctrl[ti] : n->payload == 1 ? in->sub_mem[ti] : in->sub_val[ti];
			return inl_keep(in, i, v);
		}
		if (!t)
			return inl_keep(in, i, IR_NONE);
		return inl_keep(in, i, ir_proj(ir, t, (u32)n->payload, n->type));
	}
	case NODE_CPROJ: {
		u32 xi = s->ins[n->in];
		ir_ref t = inl_input(in, i, 0);
		if (!t)
			return inl_keep(in, i, IR_NONE);
		/* an If made on a constant: only one way (the If itself was not made, `t` is its control) */
		if (s->n[xi].op == NODE_IF && ir->nodes[t].op != NODE_IF) {
			ir_ref cond = in->map[s->ins[s->n[xi].in + 1]];
			bool taken = ir->nodes[cond].u.value != 0;
			return inl_keep(in, i, (n->payload == 0) == taken ? t : IR_NONE);
		}
		return inl_keep(in, i, ir_cproj(ir, t, (u32)n->payload));
	}
	case NODE_IF: {
		ir_ref c = inl_input(in, i, 0), cond = inl_input(in, i, 1);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		if (ir_is_const(ir, cond))
			return inl_keep(in, i, c); /* (its CProjs pick the way) */
		return inl_keep(in, i, ir_if(ir, c, cond));
	}
	case NODE_JUMPTABLE: {
		ir_ref c = inl_input(in, i, 0), idx = inl_input(in, i, 1);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		const struct ir_table *t = &s->tables[s->n[s->ins[n->in + 2]].payload];
		return inl_keep(in, i, ir_jumptable(ir, c, idx, t->n, s->entries + t->first, t->ntargets));
	}
	case NODE_TRAP: {
		ir_ref c = inl_input(in, i, 0);
		if (c)
			ir_trap(ir, c, inl_input(in, i, 1));
		return inl_keep(in, i, IR_NONE);
	}
	case NODE_RETURN: {
		ir_ref c = inl_input(in, i, 0);
		if (c) {
			ir_ref m = inl_input(in, i, 1), v = n->nin > 2 ? inl_input(in, i, 2) : IR_NONE;
			in->rets[3 * in->nrets] = c;
			in->rets[3 * in->nrets + 1] = m;
			in->rets[3 * in->nrets + 2] = v;
			in->nrets++;
		}
		return inl_keep(in, i, IR_NONE);
	}
	case NODE_LOAD: {
		ir_ref c = inl_input(in, i, 0), m = inl_input(in, i, 1), a = inl_input(in, i, 2);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		return inl_keep(in, i, ir_load(ir, c, m, a, n->type));
	}
	case NODE_ATOMIC: {
		ir_ref c = inl_input(in, i, 0);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		ir_ref mem = inl_input(in, i, 1);
		u32 desc = (u32)s->n[s->ins[n->in + 2]].payload;
		ir_ref addr = n->nin > 3 ? inl_input(in, i, 3) : IR_NONE;
		ir_ref value = n->nin > 4 ? inl_input(in, i, 4) : IR_NONE;
		ir_ref expected = n->nin > 5 ? inl_input(in, i, 5) : IR_NONE;
		return inl_keep(in, i, ir_atomic(ir, c, mem, desc, addr, value, expected));
	}
	case NODE_VLOAD: {
		ir_ref c = inl_input(in, i, 0), m = inl_input(in, i, 1), a = inl_input(in, i, 2);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		ir_ref vt = IR_NONE;
		for (u32 k = 0; k < s->nn; k++)
			if (s->n[k].op == NODE_PROJ && s->ins[s->n[k].in] == i && s->n[k].payload == 1)
				vt = 1;
		(void)vt;
		struct ctype t = n->type;
		for (u32 k = 0; k < s->nn; k++)
			if (s->n[k].op == NODE_PROJ && s->ins[s->n[k].in] == i && s->n[k].payload == 1)
				t = s->n[k].type;
		return inl_keep(in, i, ir_load_volatile(ir, c, m, a, t));
	}
	case NODE_STORE: {
		ir_ref c = inl_input(in, i, 0), m = inl_input(in, i, 1), a = inl_input(in, i, 2), v = inl_input(in, i, 3);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		return inl_keep(in, i, ir_store(ir, c, m, a, v, n->flags & IRF_VOLATILE));
	}
	case NODE_COPY: {
		ir_ref c = inl_input(in, i, 0), m = inl_input(in, i, 1), d = inl_input(in, i, 2), src = inl_input(in, i, 3);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		u32 size = (u32)s->n[s->ins[n->in + 4]].payload;
		return inl_keep(in, i, ir_copy(ir, c, m, d, src, size));
	}
	case NODE_CLEAR: {
		ir_ref c = inl_input(in, i, 0), m = inl_input(in, i, 1), d = inl_input(in, i, 2);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		u32 size = (u32)s->n[s->ins[n->in + 3]].payload;
		return inl_keep(in, i, ir_clear(ir, c, m, d, size));
	}
	case NODE_CALL: {
		ir_ref c = inl_input(in, i, 0);
		if (!c)
			return inl_keep(in, i, IR_NONE);
		ir_ref m = inl_input(in, i, 1), callee = inl_input(in, i, 2);
		u32 sig = copy_sig(ir, s, (u32)s->n[s->ins[n->in + 3]].payload);
		u32 na = n->nin - 4;
		ir_ref *a = xmalloc((na + 1) * sizeof(ir_ref));
		for (u32 k = 0; k < na; k++)
			a[k] = inl_input(in, i, 4 + k);
		/* a call made direct by the arguments (a function pointer that is a constant): inlined too */
		const struct ir_saved *sub = NULL;
		if (ir->nodes[callee].op == NODE_GLOBAL && ir->inline_lookup && ir->inline_depth < 4
				&& !s->sigs[s->n[s->ins[n->in + 3]].payload].variadic)
			sub = ir->inline_lookup(ir->inline_ctx, (u32)ir->nodes[callee].u.value);
		ir_ref oc, om, ov;
		if (sub && sub != s) {
			ir->inline_depth++;
			bool done = ir_inline(ir, sub, c, m, na, a, &oc, &om, &ov);
			ir->inline_depth--;
			if (done) {
				free(a);
				/* the Call's projections: control, memory, result */
				in->sub_ctrl[i] = oc;
				in->sub_mem[i] = om;
				in->sub_val[i] = ov;
				if (oc)
					ir_keep(ir, oc);
				if (om)
					ir_keep(ir, om);
				if (ov)
					ir_keep(ir, ov);
				in->made[i] = 2; /* (inlined: its Projs read sub_*) */
				in->map[i] = IR_NONE;
				return IR_NONE;
			}
		}
		ir_ref r = ir_call(ir, c, m, callee, sig, na, a);
		free(a);
		return inl_keep(in, i, r);
	}
	case NODE_REGION: case NODE_LOOP: case NODE_PHI:
		return in->map[i]; /* (made first, filled last) */
	default:
		if (n->nin == 1 || (ops[n->op].flags & OP_UNARY)) {
			ir_ref a = inl_input(in, i, 0);
			if (!a)
				return inl_keep(in, i, IR_NONE);
			return inl_keep(in, i, ir_unary(ir, n->op, n->type, a));
		}
		ir_ref a = inl_input(in, i, 0), b = inl_input(in, i, 1);
		if (!a || !b)
			return inl_keep(in, i, IR_NONE);
		return inl_keep(in, i, ir_binary(ir, n->op, a, b));
	}
}

bool ir_inline(struct ir *ir, const struct ir_saved *s, ir_ref ctrl, ir_ref mem, u32 nargs, const ir_ref *args,
	       ir_ref *out_ctrl, ir_ref *out_mem, ir_ref *out_value)
{
	if (nargs != s->nparams)
		return false;
	/* its symbols here: the same ones in its own translation unit, else by name (or not at all) */
	u32 *sym_map = xmalloc((s->nsyms + 1) * sizeof(u32));
	for (u32 k = 0; k < s->nsyms; k++) {
		const struct ir_saved_sym *y = &s->syms[k];
		if (s->owner == ir->inline_owner) {
			sym_map[k] = y->index;
		} else if (!ir->symbol_lookup || y->is_static
			   || (sym_map[k] = ir->symbol_lookup(ir->inline_ctx, y->name, y->length, y->is_function, y->is_tls)) == UINT32_MAX) {
			free(sym_map);
			return false;
		}
	}
	struct inliner in = {
		.ir = ir, .s = s, .map = xcalloc(s->nn + 1, sizeof(ir_ref)), .made = xcalloc(s->nn + 1, 1),
		.ctrl = ctrl, .mem = mem, .args = args,
		.sub_ctrl = xcalloc(s->nn + 1, sizeof(ir_ref)), .sub_mem = xcalloc(s->nn + 1, sizeof(ir_ref)),
		.sub_val = xcalloc(s->nn + 1, sizeof(ir_ref)), .sym_map = sym_map,
	};
	u32 nret = 0;
	for (u32 i = 0; i < s->nn; i++)
		nret += s->n[i].op == NODE_RETURN;
	in.rets = xmalloc((3 * nret + 3) * sizeof(ir_ref));
	ir_keep(ir, ctrl);
	ir_keep(ir, mem);
	/* merges and Phis first, with placeholder inputs (loops come back to them) */
	for (u32 i = 0; i < s->nn; i++) {
		const struct ir_saved_node *n = &s->n[i];
		if (n->op == NODE_REGION || n->op == NODE_LOOP) {
			ir_ref *none = xcalloc(n->nin + 1, sizeof(ir_ref));
			ir_ref r;
			if (n->op == NODE_LOOP) {
				r = ir_loop(ir, IR_NONE);
				for (u32 k = 2; k < n->nin; k++)
					ir_add_input(ir, r, IR_NONE);
			} else {
				r = ir_region(ir, n->nin, none);
			}
			free(none);
			inl_keep(&in, i, r);
		}
	}
	for (u32 i = 0; i < s->nn; i++) {
		const struct ir_saved_node *n = &s->n[i];
		if (n->op == NODE_PHI) {
			ir_ref *none = xcalloc(n->nin, sizeof(ir_ref));
			inl_keep(&in, i, ir_phi(ir, in.map[s->ins[n->in]], n->type, n->nin - 1, none));
			free(none);
		}
	}
	/* everything else, from its inputs */
	for (u32 i = 0; i < s->nn; i++)
		inl_node(&in, i);
	/* the merges' inputs, then the Phis' */
	for (u32 i = 0; i < s->nn; i++) {
		const struct ir_saved_node *n = &s->n[i];
		if (n->op == NODE_REGION || n->op == NODE_LOOP)
			for (u32 k = 0; k < n->nin; k++)
				ir_set_input(ir, in.map[i], k, inl_input(&in, i, k));
	}
	for (u32 i = 0; i < s->nn; i++) {
		const struct ir_saved_node *n = &s->n[i];
		if (n->op == NODE_PHI)
			for (u32 k = 1; k < n->nin; k++) {
				ir_ref v = inl_input(&in, i, k);
				if (v)
					ir_set_input(ir, in.map[i], k, v);
			}
	}
	/* the returns: one, or merged */
	ir_ref rc = IR_NONE, rm = mem, rv = IR_NONE;
	if (in.nrets == 1) {
		rc = in.rets[0];
		rm = in.rets[1];
		rv = in.rets[2];
	} else if (in.nrets > 1) {
		ir_ref *cs = xmalloc(in.nrets * sizeof(ir_ref)), *ms = xmalloc(in.nrets * sizeof(ir_ref)),
		       *vs = xmalloc(in.nrets * sizeof(ir_ref));
		bool value = in.rets[2] != IR_NONE;
		for (u32 k = 0; k < in.nrets; k++) {
			cs[k] = in.rets[3 * k];
			ms[k] = in.rets[3 * k + 1];
			vs[k] = in.rets[3 * k + 2];
		}
		rc = ir_region(ir, in.nrets, cs);
		ir_keep(ir, rc);
		rm = ir_phi(ir, rc, IR_MEM, in.nrets, ms);
		ir_keep(ir, rm);
		if (value) {
			rv = ir_phi(ir, rc, ir->nodes[vs[0]].type, in.nrets, vs);
			ir_keep(ir, rv);
		}
		ir_unkeep(ir, rc);
		ir_unkeep(ir, rm);
		if (rv)
			ir_unkeep(ir, rv);
		free(cs);
		free(ms);
		free(vs);
	}
	/* the results survive the cleanup (pinned until the caller holds them) */
	if (rc)
		ir_keep(ir, rc);
	if (rm)
		ir_keep(ir, rm);
	if (rv)
		ir_keep(ir, rv);
	for (u32 i = 0; i < s->nn; i++) {
		if (in.made[i] == 2) {
			if (in.sub_ctrl[i])
				ir_unkeep(ir, in.sub_ctrl[i]);
			if (in.sub_mem[i])
				ir_unkeep(ir, in.sub_mem[i]);
			if (in.sub_val[i])
				ir_unkeep(ir, in.sub_val[i]);
		}
	}
	for (u32 i = 0; i < s->nn; i++)
		if (in.made[i] && in.map[i])
			ir_unkeep(ir, in.map[i]);
	for (u32 i = 0; i < s->nn; i++)
		if (in.made[i] && in.map[i] && ir->nodes[in.map[i]].op != NODE_DEAD)
			ir_kill_if_unused(ir, in.map[i]);
	ir_unkeep(ir, ctrl);
	ir_unkeep(ir, mem);
	if (rc)
		ir_unkeep(ir, rc);
	if (rm)
		ir_unkeep(ir, rm);
	if (rv)
		ir_unkeep(ir, rv);
	*out_ctrl = rc;
	*out_mem = rc ? rm : mem;
	*out_value = rv;
	free(in.map);
	free(in.made);
	free(in.rets);
	free(in.sub_ctrl);
	free(in.sub_mem);
	free(in.sub_val);
	free(sym_map);
	return true;
}

/* ---------------------------------------------------------------- */
/* Loop strength reduction                                          */
/* ---------------------------------------------------------------- */

/* No writes, calls, volatile accesses, floating environment or frame-dependent addresses. */
bool ir_readonly_integer(const struct ir *ir)
{
	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == NODE_DEAD)
			continue;
		if (n->type.kind == IRT_FLOAT)
			return false;
		switch (n->op) {
		case NODE_START: case NODE_STOP: case NODE_RETURN: case NODE_IF: case NODE_CPROJ:
		case NODE_REGION: case NODE_LOOP: case NODE_PARAM: case NODE_PHI: case NODE_PROJ:
		case NODE_CONST: case NODE_LOAD: case NODE_GLOBAL: case NODE_JUMPTABLE:
			break;
		default:
			if (n->op == NODE_SLOT || !(ops[n->op].flags & OP_GVN))
				return false;
		}
	}
	return true;
}

/* Does this integer comparison take the body edge on entry to the loop? */
static bool loop_enters(const struct ir *ir, ir_ref loop, ir_ref cond, u32 edge)
{
	u8 op = ir->nodes[cond].op;
	if (op < NODE_EQ || op > NODE_ULE)
		return false;
	i64 args[2], result;
	for (u32 i = 0; i < 2; i++) {
		ir_ref a = ir_in(ir, cond, i);
		if (ir->nodes[a].op == NODE_PHI && ir_in(ir, a, 0) == loop)
			a = ir_in(ir, a, 1);
		if (!ir_is_const(ir, a))
			return false;
		args[i] = ir->nodes[a].u.value;
	}
	return ir_fold(op, ir->nodes[ir_in(ir, cond, 0)].type, ir->nodes[cond].type,
		       args[0], args[1], &result) && (result != 0) == (edge == 0);
}

/* Move a repeated internal call to the loop entry. The direct control and memory
 * backedges prove that it is executed every iteration and sees identical memory.
 * Proving the first iteration executes also preserves faults and nontermination. */
void ir_hoist_calls(struct ir *ir)
{
	if (!ir->symbols)
		return;
	for (ir_ref loop = 1; loop < ir->count; loop++) {
		if (ir->nodes[loop].op != NODE_LOOP || ir->nodes[loop].nin != 2)
			continue;
		ir_ref back = ir_in(ir, loop, 1);
		if (ir->nodes[back].op != NODE_PROJ || ir->nodes[back].nout != 1)
			continue;
		ir_ref call = ir_in(ir, back, 0);
		if (ir->nodes[call].op != NODE_CALL)
			continue;
		ir_ref callee = ir_in(ir, call, 2);
		if (ir->nodes[callee].op != NODE_GLOBAL || !ir->symbols[ir->nodes[callee].u.value].readonly_integer)
			continue;
		ir_ref body = ir_in(ir, call, 0), mem = ir_in(ir, call, 1);
		if (ir->nodes[body].op != NODE_CPROJ || ir->nodes[mem].op != NODE_PHI || ir_in(ir, mem, 0) != loop)
			continue;
		ir_ref test = ir_in(ir, body, 0), after = ir_in(ir, mem, 2);
		if (ir->nodes[test].op != NODE_IF || ir_in(ir, test, 0) != loop ||
		    ir->nodes[after].op != NODE_PROJ || ir_in(ir, after, 0) != call || ir->nodes[after].nout != 1 ||
		    !loop_enters(ir, loop, ir_in(ir, test, 1), ir->nodes[body].u.in[1]))
			continue;
		bool invariant = true;
		for (u32 i = 4; i < ir->nodes[call].nin; i++) {
			u8 op = ir->nodes[ir_in(ir, call, i)].op;
			if (op != NODE_PARAM && op != NODE_CONST && op != NODE_GLOBAL && op != NODE_SLOT)
				invariant = false;
		}
		if (!invariant)
			continue;
		set_input(ir, call, 0, ir_in(ir, loop, 0));
		set_input(ir, call, 1, ir_in(ir, mem, 1));
		set_input(ir, loop, 1, body);
		set_input(ir, loop, 0, back);
		ir_subsume(ir, mem, after);
	}
}

/* A basic induction variable: Phi(loop, init, phi + c, ...), every back edge the same step. */
static bool basic_iv(const struct ir *ir, ir_ref loop, ir_ref phi, ir_ref *init, i64 *step)
{
	const struct ir_node *n = &ir->nodes[phi];
	if (n->op != NODE_PHI || ir_in(ir, phi, 0) != loop || n->type.kind != IRT_INT || n->nin < 3)
		return false;
	ir_ref next = ir_in(ir, phi, 2);
	for (u32 i = 3; i < n->nin; i++)
		if (ir_in(ir, phi, i) != next)
			return false;
	if (!next || ir->nodes[next].op != NODE_ADD || ir_in(ir, next, 0) != phi || !ir_is_const(ir, ir_in(ir, next, 1)))
		return false;
	*init = ir_in(ir, phi, 1);
	*step = ir->nodes[ir_in(ir, next, 1)].u.value;
	return *init != IR_NONE;
}

static bool is_addr_scale(const struct ir *ir, ir_ref k)
{
	if (!ir_is_const(ir, k))
		return false;
	i64 v = ir->nodes[k].u.value;
	return v == 1 || v == 2 || v == 4 || v == 8;
}

enum { SR_WIDEN, SR_REDUCE, SR_ADD };

struct sr_change {
	u8 kind;
	u8 ext;          /* SR_WIDEN, or a reduction of a widened value: NODE_SEXT / NODE_ZEXT, else 0 */
	ir_ref loop, node, init, k; /* k: the factor (SR_REDUCE), the addend (SR_ADD) */
	i64 step;
	ir_ref test, bound;         /* SR_WIDEN: the loop test (i < bound), made a test of the wide counter */
	u8 cmp;
};

/*
 * Does value r not depend on loop: not one of its Phis, not pinned in
 * its body, and its inputs likewise (memoized: marks[r] == variant means
 * "depends", variant + 1 means "does not"; the body's control has `body`).
 */
static bool sr_invariant(struct ir *ir, ir_ref r, ir_ref loop, u32 body, u32 variant, u32 depth)
{
	if (!r)
		return true;
	if (ir->marks[r] == variant + 1)
		return true;
	if (ir->marks[r] == variant || ir->marks[r] == body || depth > 48)
		return false;
	const struct ir_node *n = &ir->nodes[r];
	bool inv = true;
	ir_ref c0 = n->nin ? ir_in(ir, r, 0) : IR_NONE;
	u8 k0 = c0 ? ir->nodes[c0].type.kind : 0;
	if (n->type.kind == IRT_CTRL || n->type.kind == IRT_TUPLE)
		inv = false;
	else if (n->op == NODE_CONST || n->op == NODE_PARAM || n->op == NODE_SLOT || n->op == NODE_GLOBAL)
		inv = true;
	else if (n->op == NODE_PHI || ((k0 == IRT_CTRL || k0 == IRT_TUPLE) && n->op != NODE_PROJ) || n->op == NODE_PROJ) {
		/* pinned (a Phi at its merge, a Load at its control, a Proj with its tuple): computed in the loop or before it */
		inv = c0 != loop && ir->marks[c0] != body;
	} else {
		for (u32 i = 0; i < n->nin && inv; i++)
			inv = sr_invariant(ir, ir_in(ir, r, i), loop, body, variant, depth + 1);
	}
	ir->marks[r] = inv ? variant + 1 : variant;
	return inv;
}

static bool sr_listed(const struct sr_change *ch, u32 n, ir_ref node)
{
	for (u32 i = 0; i < n; i++)
		if (ch[i].node == node)
			return true;
	return false;
}


/*
 * Per loop (Sea of Nodes Loop nodes), induction variables. `sext(i)` of
 * a 32-bit counter whose loop test (`i < n`, signed; `zext` and
 * unsigned) guards its increment by 1 becomes a 64-bit counter of its
 * own (the counter cannot wrap in the loop); `iv * k` (k invariant, not a
 * scale an address does for free) becomes a variable stepping by c * k,
 * exact modulo 2^64. The analysis of all loops comes first (the marks),
 * then the changes (they make nodes).
 */
void ir_strength_reduce(struct ir *ir)
{
	struct sr_change *ch = NULL;
	u32 nch = 0, capch = 0;
	u32 nloops = ir->count;
	for (ir_ref loop = 1; loop < nloops; loop++) {
		if (ir->nodes[loop].op != NODE_LOOP || ir->nodes[loop].nin < 2)
			continue;
	/* rounds: what a change makes can be reduced further (an iv plus an invariant) */
	for (u32 round = 0; round < 4; round++) {
		u32 count = ir->count;
		/* the body: control reached backwards from the back edges */
		u32 body = new_epoch(ir);
		u32 variant = new_epoch(ir);
		new_epoch(ir); /* (variant + 1: known invariant) */
		ir_ref *stack = work_stack(ir, 2 * count);
		ir_ref *blist = stack + count; /* the body's control nodes */
		u32 sp = 0, nbody = 0;
		ir->marks[loop] = body;
		blist[nbody++] = loop;
		for (u32 i = 1; i < ir->nodes[loop].nin; i++) {
			ir_ref b = ir_in(ir, loop, i);
			if (b && ir->marks[b] != body) {
				ir->marks[b] = body;
				stack[sp++] = b;
			}
		}
		while (sp) {
			ir_ref c = stack[--sp];
			const struct ir_node *n = &ir->nodes[c];
			u32 nin = n->op == NODE_REGION || n->op == NODE_LOOP ? n->nin : 1;
			for (u32 i = 0; i < nin; i++) {
				ir_ref in = ir_in(ir, c, i);
				u8 k = in ? ir->nodes[in].type.kind : 0;
				if (in && ir->marks[in] != body && (k == IRT_CTRL || k == IRT_TUPLE)) {
					ir->marks[in] = body;
					stack[sp++] = in;
				}
			}
			blist[nbody++] = c;
		}
		/* (invariance is asked of a few operands only: answered backwards, see sr_invariant) */
#define invariant_(r) sr_invariant(ir, (r), loop, body, variant, 0)
		/* the loop test, if it is the first thing in the loop */
		ir_ref test = IR_NONE;
		for (u32 k = 0; k < ir->nodes[loop].nout; k++) {
			ir_ref u = ir->uses[ir->nodes[loop].outoff + k];
			if (u && ir->nodes[u].op == NODE_IF && ir_in(ir, u, 0) == loop)
				test = u;
		}
		bool test_ok = false;
		if (test) {
			/* its true branch stays in the loop, its false branch leaves it */
			ir_ref t = IR_NONE, f = IR_NONE;
			for (u32 k = 0; k < ir->nodes[test].nout; k++) {
				ir_ref u = ir->uses[ir->nodes[test].outoff + k];
				if (u && ir->nodes[u].op == NODE_CPROJ && ir->nodes[u].u.in[1] == 0)
					t = u;
				else if (u && ir->nodes[u].op == NODE_CPROJ)
					f = u;
			}
			test_ok = t && f && ir->marks[t] == body && ir->marks[f] != body;
		}
		for (u32 k = 0; k < ir->nodes[loop].nout; k++) {
			ir_ref phi = ir->uses[ir->nodes[loop].outoff + k];
			ir_ref init;
			i64 step;
			if (!phi || !basic_iv(ir, loop, phi, &init, &step))
				continue;
			struct ctype pt = ir->nodes[phi].type;
			/* which extension the test makes linear */
			u8 ext = 0;
			if (test_ok && pt.bits == 32 && step == 1) {
				ir_ref cond = ir_in(ir, test, 1);
				const struct ir_node *cn = &ir->nodes[cond];
				if ((cn->op == NODE_SLT || cn->op == NODE_ULT) && ir_in(ir, cond, 0) == phi && invariant_(ir_in(ir, cond, 1)))
					ext = cn->op == NODE_SLT ? NODE_SEXT : NODE_ZEXT;
			}
			const struct ir_node *pn = &ir->nodes[phi];
			for (u32 j = 0; j < pn->nout; j++) {
				ir_ref u = ir->uses[pn->outoff + j];
				if (!u || u >= count)
					continue;
				const struct ir_node *un = &ir->nodes[u];
				if (ext && un->op == ext && un->type.bits == 64 && !sr_listed(ch, nch, u)) {
					GROW(ch, nch, capch);
					ir_ref cond = ir_in(ir, test, 1);
					ch[nch++] = (struct sr_change) { SR_WIDEN, ext, loop, u, init, IR_NONE, 1, test, ir_in(ir, cond, 1),
									 ir->nodes[cond].op };
					/* and its multiplications */
					for (u32 q = 0; q < un->nout; q++) {
						ir_ref m = ir->uses[un->outoff + q];
						if (m && m < count && ir->nodes[m].op == NODE_MUL && ir_in(ir, m, 0) == u
								&& invariant_(ir_in(ir, m, 1)) && !is_addr_scale(ir, ir_in(ir, m, 1))
								&& !sr_listed(ch, nch, m)) {
							GROW(ch, nch, capch);
							ch[nch++] = (struct sr_change) { SR_REDUCE, ext, loop, m, init, ir_in(ir, m, 1), 1, IR_NONE, IR_NONE, 0 };
						}
					}
				}
				if (pt.bits == 64 && un->op == NODE_MUL && ir_in(ir, u, 0) == phi && invariant_(ir_in(ir, u, 1))
						&& !is_addr_scale(ir, ir_in(ir, u, 1)) && !sr_listed(ch, nch, u)) {
					GROW(ch, nch, capch);
					ch[nch++] = (struct sr_change) { SR_REDUCE, 0, loop, u, init, ir_in(ir, u, 1), step, IR_NONE, IR_NONE, 0 };
				}
				/* iv + invariant, the iv's only other use being its step: one variable instead of two */
				if (pt.bits == 64 && un->op == NODE_ADD && u != ir_in(ir, phi, 2) && pn->nout == 2
						&& (ir_in(ir, u, 0) == phi || ir_in(ir, u, 1) == phi) && !sr_listed(ch, nch, u)) {
					ir_ref x = ir_in(ir, u, 0) == phi ? ir_in(ir, u, 1) : ir_in(ir, u, 0);
					if (x != phi && invariant_(x)) {
						GROW(ch, nch, capch);
						ch[nch++] = (struct sr_change) { SR_ADD, 0, loop, u, init, x, step, IR_NONE, IR_NONE, 0 };
					}
				}
			}
		}
#undef invariant_
		/* (pinned: making the changes frees and reuses nodes) */
		for (u32 i = 0; i < nch; i++) {
			ir_keep(ir, ch[i].node);
			ir_keep(ir, ch[i].init);
			if (ch[i].k)
				ir_keep(ir, ch[i].k);
			if (ch[i].bound)
				ir_keep(ir, ch[i].bound);
		}
		/* the changes: multiplications and additions first (they read the extension, which widening replaces) */
		for (u32 pass = 0; pass < 2; pass++) {
			for (u32 i = 0; i < nch; i++) {
				const struct sr_change *c = &ch[i];
				if ((pass == 0) != (c->kind != SR_WIDEN))
					continue;
				u32 nin = ir->nodes[c->loop].nin;
				ir_ref start = c->init;
				ir_keep(ir, c->node);
				if (c->ext)
					start = ir_unary(ir, c->ext, IR_I64, start);
				ir_ref stepv;
				if (c->kind == SR_REDUCE) {
					/* start * k, stepping by step * k */
					ir_keep(ir, start);
					ir_ref k = c->k;
					ir_keep(ir, k);
					ir_ref s0 = ir_binary(ir, NODE_MUL, start, k);
					ir_unkeep(ir, start);
					ir_keep(ir, s0);
					stepv = ir_binary(ir, NODE_MUL, k, ir_const(ir, IR_I64, c->step));
					ir_unkeep(ir, s0);
					ir_unkeep(ir, k);
					start = s0;
				} else if (c->kind == SR_ADD) {
					/* start + x, the same step */
					ir_keep(ir, c->k);
					start = ir_binary(ir, NODE_ADD, start, c->k);
					ir_unkeep(ir, c->k);
					stepv = ir_const(ir, IR_I64, c->step);
				} else {
					stepv = ir_const(ir, IR_I64, c->step);
				}
				ir_keep(ir, stepv);
				ir_ref *v = xcalloc(nin, sizeof(ir_ref));
				v[0] = start;
				ir_ref q = ir_phi(ir, c->loop, IR_I64, nin, v); /* (the back edges filled below) */
				free(v);
				ir_keep(ir, q);
				ir_unkeep(ir, stepv);
				ir_ref next = ir_binary(ir, NODE_ADD, q, stepv);
				for (u32 e = 1; e < nin; e++)
					ir_set_input(ir, q, e + 1, next); /* (Phi input e + 1: loop input e, a back edge) */
				ir_unkeep(ir, c->node);
				ir_unkeep(ir, c->node); /* (the pin of the analysis) */
				ir_subsume(ir, c->node, q);
				if (c->kind == SR_WIDEN && c->test && ir->nodes[c->test].op == NODE_IF) {
					/* the loop test on the wide counter: the narrow one may die */
					ir_ref nb = ir_unary(ir, c->ext, IR_I64, c->bound);
					ir_keep(ir, nb);
					ir_ref cond = ir_binary(ir, c->cmp, q, nb);
					ir_unkeep(ir, nb);
					ir_set_input(ir, c->test, 1, cond);
				}
				ir_unkeep(ir, q);
			}
		}
		for (u32 i = 0; i < nch; i++) {
			ir_unkeep(ir, ch[i].init);
			if (ch[i].k)
				ir_unkeep(ir, ch[i].k);
			if (ch[i].bound)
				ir_unkeep(ir, ch[i].bound);
		}
		bool changed = nch > 0;
		nch = 0;
		if (!changed)
			break;
	}
	}

	free(ch);
}

static bool has_phis(const struct ir *ir, ir_ref region)
{
	const struct ir_node *n = &ir->nodes[region];
	for (u32 k = 0; k < n->nout; k++) {
		ir_ref u = ir->uses[n->outoff + k];
		if (u && ir->nodes[u].op == NODE_PHI)
			return true;
	}
	return false;
}

/* Point every use of control node `old` at `ctrl`, then delete `old`. */
static void replace_control(struct ir *ir, ir_ref old, ir_ref ctrl)
{
	while (ir->nodes[old].nout) {
		struct ir_node *o = &ir->nodes[old];
		ir_ref u = ir->uses[o->outoff + o->nout - 1];
		for (u32 i = 0; i < ir->nodes[u].nin; i++)
			if (ir_in(ir, u, i) == old)
				set_input(ir, u, i, ctrl);
	}
	destroy(ir, old);
}

void ir_simplify_control(struct ir *ir)
{
	u32 mark = ir->ngarbage;
	bool changed = true;
	while (changed) {
		changed = false;
		for (ir_ref r = 1; r < ir->count; r++) {
			const struct ir_node *n = &ir->nodes[r];
			if (n->op != NODE_REGION || has_phis(ir, r))
				continue;
			if (n->nin == 1 && ir_in(ir, r, 0) && ir_in(ir, r, 0) != r) {
				/* A merge of a single path. */
				replace_control(ir, r, ir_in(ir, r, 0));
				changed = true;
			} else if (n->nin == 2) {
				/* An empty diamond: both projections of one If, nothing merged. */
				ir_ref a = ir_in(ir, r, 0), b = ir_in(ir, r, 1);
				if (!a || !b || ir->nodes[a].op != NODE_CPROJ || ir->nodes[b].op != NODE_CPROJ)
					continue;
				ir_ref iff = ir_in(ir, a, 0);
				if (ir_in(ir, b, 0) != iff || ir->nodes[iff].op != NODE_IF || ir->nodes[a].nout != 1 || ir->nodes[b].nout != 1)
					continue;
				replace_control(ir, r, ir_in(ir, iff, 0));
				destroy(ir, a);
				destroy(ir, b);
				destroy(ir, iff);
				changed = true;
			}
		}
	}
	for (u32 i = mark; i < ir->ngarbage; i++)
		kill(ir, ir->garbage[i], IR_NONE);
	ir->ngarbage = mark;
}

/*
 * Jump threading: an If on a Phi of its own Region (`a && b`, `a || b`,
 * a flag set on some paths), where some inputs are constants: the paths
 * bringing a constant go straight to the side it selects; the others
 * keep a smaller If. Only when the Region is used by nothing else (no
 * other Phi, nothing pinned to it), so no value needs a new merge.
 */
static bool thread_one(struct ir *ir, ir_ref iff)
{
	ir_ref region = ir_in(ir, iff, 0), phi = ir_in(ir, iff, 1);
	const struct ir_node *rn = &ir->nodes[region], *pn = &ir->nodes[phi];
	if (rn->op != NODE_REGION || pn->op != NODE_PHI || ir_in(ir, phi, 0) != region || pn->nout != 1)
		return false;
	if (rn->nout != 2 || ir->nodes[iff].nout != 2)
		return false; /* (the Phi and the If only; the If's two projections) */
	u32 n = rn->nin, nconst = 0;
	if (n < 2 || n > 64)
		return false;
	for (u32 i = 0; i < n; i++) {
		ir_ref c = ir_in(ir, region, i), v = ir_in(ir, phi, i + 1);
		if (!c || !v)
			return false;
		nconst += ir->nodes[v].op == NODE_CONST;
	}
	if (nconst == 0)
		return false;
	ir_ref proj[2] = { IR_NONE, IR_NONE };
	for (u32 k = 0; k < 2; k++) {
		ir_ref u = ir->uses[ir->nodes[iff].outoff + k];
		if (!u || ir->nodes[u].op != NODE_CPROJ || ir->nodes[u].u.in[1] > 1)
			return false;
		proj[ir->nodes[u].u.in[1]] = u;
	}
	if (!proj[0] || !proj[1])
		return false;
	ir_ref uc[64], uv[64], side[2][65];
	u32 nu = 0, ns[2] = { 0, 0 };
	for (u32 i = 0; i < n; i++) {
		ir_ref c = ir_in(ir, region, i), v = ir_in(ir, phi, i + 1);
		if (ir->nodes[v].op == NODE_CONST) {
			u32 s = ir->nodes[v].u.value != 0 ? 0 : 1;
			side[s][ns[s]++] = c;
		} else {
			uc[nu] = c;
			uv[nu++] = v;
		}
	}
	if (!nu && (!ns[0] || !ns[1]))
		return false; /* (a constant If: folded elsewhere) */
	ir_ref ctrl[2] = { IR_NONE, IR_NONE };
	if (nu) {
		/* the paths still unknown: a smaller If */
		ir_ref r = nu == 1 ? uc[0] : ir_region(ir, nu, uc);
		ir_ref v = nu == 1 ? uv[0] : ir_phi(ir, r, ir->nodes[phi].type, nu, uv);
		ir_ref i2 = ir_if(ir, r, v);
		for (u32 s = 0; s < 2; s++)
			side[s][ns[s]++] = ir_cproj(ir, i2, s);
	}
	for (u32 s = 0; s < 2; s++)
		ctrl[s] = ns[s] == 1 ? side[s][0] : ir_region(ir, ns[s], side[s]);
	for (u32 s = 0; s < 2; s++)
		replace_control(ir, proj[s], ctrl[s]);
	destroy(ir, iff);
	return true;
}

void ir_thread_jumps(struct ir *ir)
{
	bool changed = true;
	while (changed) {
		changed = false;
		for (ir_ref r = 1; r < ir->count; r++) {
			if (ir->nodes[r].op != NODE_IF)
				continue;
			u32 mark = ir->ngarbage;
			ir_ref region = ir_in(ir, r, 0);
			if (!thread_one(ir, r))
				continue;
			for (u32 i = mark; i < ir->ngarbage; i++)
				kill(ir, ir->garbage[i], IR_NONE);
			ir->ngarbage = mark;
			if (ir->nodes[region].op == NODE_REGION && ir->nodes[region].nout == 0)
				destroy(ir, region);
			for (u32 i = mark; i < ir->ngarbage; i++)
				kill(ir, ir->garbage[i], IR_NONE);
			ir->ngarbage = mark;
			changed = true;
		}
	}
}

/* ---------------------------------------------------------------- */
/* Replacement and re-optimization                                  */
/* ---------------------------------------------------------------- */

static void idealize(struct ir *ir, ir_ref u)
{
	struct ir_node *n = &ir->nodes[u];

	if (n->op == NODE_PHI) {
		ir_phi_simplify(ir, u);
		return;
	}
	if (!gvn_eligible(n->op) || n->op == NODE_CONST || n->op == NODE_PARAM)
		return;

	ir_ref saved = ir->idealizing;
	u32 mark = ir->ngarbage;
	ir->idealizing = u;
	ir_ref r = ops[n->op].flags & OP_UNARY
		? build_unary(ir, (enum ir_op)n->op, n->type, n->u.in[0])
		: build_binary(ir, (enum ir_op)n->op, n->u.in[0], n->u.in[1]);
	ir->idealizing = saved;
	r = collect(ir, mark, r);

	if (r != u)
		ir_subsume(ir, u, r);
}

void ir_subsume(struct ir *ir, ir_ref old, ir_ref replacement)
{
	ir_ref stack_users[16];
	ir_ref *users = stack_users;
	u32 nusers = 0, capusers = 16;

	ir_keep(ir, replacement);

	while (ir->nodes[old].nout) {
		struct ir_node *o = &ir->nodes[old];
		ir_ref u = ir->uses[o->outoff + o->nout - 1];

		if (u == IR_NONE) { /* a pin: transfer it */
			remove_use(ir, old, IR_NONE);
			add_use(ir, replacement, IR_NONE);
			continue;
		}

		/* The user's inputs (and so its GVN key) change: unhash it first. */
		if (gvn_eligible(ir->nodes[u].op))
			gvn_remove(ir, u);
		for (u32 i = 0; i < ir->nodes[u].nin; i++)
			if (ir_in(ir, u, i) == old)
				set_input(ir, u, i, replacement);

		if (nusers == capusers) {
			capusers *= 2;
			if (users == stack_users) {
				users = xmalloc(capusers * sizeof(*users));
				memcpy(users, stack_users, sizeof(stack_users));
			} else {
				users = xrealloc(users, capusers * sizeof(*users));
			}
		}
		users[nusers++] = u;
	}

	if (ir->on_subsume)
		ir->on_subsume(ir->on_subsume_ctx, old, replacement);
	kill(ir, old, replacement);

	/* Re-optimize the users with their new input (it may fold, simplify or merge). */
	for (u32 i = 0; i < nusers; i++) {
		ir_ref u = users[i];
		if (ir->nodes[u].op == NODE_DEAD)
			continue;
		/* Still hashed under an old key if listed twice; make sure it is unhashed. */
		if (gvn_eligible(ir->nodes[u].op))
			gvn_remove(ir, u);
		if (gvn_eligible(ir->nodes[u].op) && (ir->nodes[u].op == NODE_PARAM || ir->nodes[u].op == NODE_CONST))
			gvn_insert(ir, u);
		else if (gvn_eligible(ir->nodes[u].op) || ir->nodes[u].op == NODE_PHI)
			idealize(ir, u);
	}

	if (users != stack_users)
		free(users);
	ir_unkeep(ir, replacement);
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

static void w_str(struct writer *w, const char *s)
{
	w_mem(w, s, strlen(s));
}

static char *fmt_u32(char *end, u32 u)
{
	do {
		*--end = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	return end;
}

static void w_u32(struct writer *w, u32 v)
{
	char tmp[10];
	char *s = fmt_u32(tmp + sizeof(tmp), v);
	w_mem(w, s, (usize)(tmp + sizeof(tmp) - s));
}

static void w_i64(struct writer *w, i64 v)
{
	char tmp[24];
	char *end = tmp + sizeof(tmp), *s = end;
	u64 u = v < 0 ? 0 - (u64)v : (u64)v;
	do {
		*--s = (char)('0' + u % 10);
		u /= 10;
	} while (u);
	if (v < 0)
		*--s = '-';
	w_mem(w, s, (usize)(end - s));
}

static void w_node(struct writer *w, ir_ref r)
{
	w_mem(w, w->prefix, w->prefix_len);
	w_u32(w, r);
}

static void w_type(struct writer *w, struct ctype t)
{
	if (t.kind == IRT_INT)
		w_lit(w, ":i");
	else if (t.kind == IRT_FLOAT)
		w_lit(w, ":f");
	else if (t.kind == IRT_MEM)
		w_lit(w, ":mem");
	if (t.kind == IRT_INT || t.kind == IRT_FLOAT)
		w_u32(w, t.bits);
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
		u32 nin = n->nin;

		if (n->op == NODE_DEAD)
			continue;

		w_node(&w, r);
		switch (n->op) {
		case NODE_START:
		case NODE_STOP:
		case NODE_RETURN:
		case NODE_TRAP:
		case NODE_IF:
		case NODE_REGION:
		case NODE_LOOP:
			w_lit(&w, " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"");
			w_str(&w, ops[n->op].name);
			break;
		case NODE_JUMPTABLE: {
			/* JumpTable t0 t1 ...: the target of each entry */
			w_lit(&w, " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"JumpTable");
			const struct ir_table *t = &ir->tables[ir->nodes[ir_in(ir, r, 2)].u.value];
			for (u32 i = 0; i < t->n; i++) {
				w_lit(&w, " ");
				w_u32(&w, ir->table_entries[t->first + i]);
			}
			nin = 2; /* (the table constant is not drawn) */
			break;
		}
		case NODE_CPROJ:
			w_lit(&w, " [shape=rect style=filled fillcolor=lemonchiffon1 label=\"");
			if (ir->nodes[ir_in(ir, r, 0)].op == NODE_JUMPTABLE) {
				w_lit(&w, "Target ");
				w_u32(&w, n->u.in[1]);
			} else if (n->u.in[1] == 0) {
				w_lit(&w, "True");
			} else {
				w_lit(&w, "False");
			}
			nin = 1;
			break;
		case NODE_PARAM:
			w_lit(&w, " [shape=rect style=rounded label=\"Param ");
			w_u32(&w, n->u.in[1]);
			nin = 1;
			break;
		case NODE_PROJ:
			w_lit(&w, " [shape=rect style=rounded label=\"Proj ");
			w_u32(&w, n->u.in[1]);
			nin = 1;
			break;
		case NODE_SLOT:
			w_lit(&w, " [shape=rect style=rounded label=\"Slot ");
			w_u32(&w, (u32)n->u.value);
			w_lit(&w, " [");
			w_u32(&w, ir->slots[n->u.value].size);
			w_lit(&w, "]");
			break;
		case NODE_GLOBAL:
			w_lit(&w, " [shape=rect style=rounded label=\"&");
			if (ir->symbols)
				w_mem(&w, ir->symbols[n->u.value].name, ir->symbols[n->u.value].length);
			else
				w_u32(&w, (u32)n->u.value);
			break;
		case NODE_LOAD:
		case NODE_VLOAD:
		case NODE_ATOMIC:
		case NODE_ASM:
		case NODE_STORE:
		case NODE_COPY:
		case NODE_CLEAR:
		case NODE_CALL:
		case NODE_VASTART:
		case NODE_VAARG:
		case NODE_ALLOCA:
		case NODE_STACKSAVE:
		case NODE_STACKRESTORE:
			w_lit(&w, " [shape=rect style=filled fillcolor=lightblue label=\"");
			w_str(&w, ops[n->op].name);
			if (n->flags & IRF_VOLATILE)
				w_lit(&w, " volatile");
			break;
		case NODE_CONST:
			w_lit(&w, " [shape=rect style=rounded label=\"#");
			if (n->type.kind == IRT_FLOAT) {
				char fbuf[40];
				if (n->type.bits == 80)
					snprintf(fbuf, sizeof(fbuf), "%.21Lg", ir_float_value(n->type, n->u.value));
				else
					snprintf(fbuf, sizeof(fbuf), "%.17g", ir_bits_double(n->u.value));
				w_str(&w, fbuf);
			} else {
				w_i64(&w, n->u.value);
			}
			break;
		default:
			w_lit(&w, " [shape=rect style=rounded label=\"");
			w_str(&w, ops[n->op].name);
		}
		w_type(&w, n->type);
		w_lit(&w, "\"]\n");

		for (u32 i = 0; i < nin; i++) {
			ir_ref in = ir_in(ir, r, i);
			if (!in)
				continue; /* unfilled placeholder */
			w_node(&w, r);
			w_lit(&w, " -> ");
			w_node(&w, in);
			/* Edges to control nodes are drawn red, to memory states blue. */
			u8 k = ir->nodes[in].type.kind;
			if (k == IRT_CTRL || k == IRT_TUPLE)
				w_lit(&w, " [color=red]\n");
			else if (k == IRT_MEM)
				w_lit(&w, " [color=blue]\n");
			else
				w_lit(&w, "\n");
		}
	}

	w_flush(&w);
}
