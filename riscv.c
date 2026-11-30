#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cg.h"
#include "inlineasm.h"
#include "riscv.h"
#include "mem.h"

bool riscv_isa(const char *name, u32 *features)
{
	char isa[RV_ARCH_BUFFER];
	size_t length = strlen(name);
	if (length >= sizeof(isa))
		return false;
	for (size_t i = 0; i <= length; i++)
		isa[i] = (char)tolower((unsigned char)name[i]);
	name = isa;
	*features = 0;
	size_t base = strcspn(name, "_");
	bool rva22 = !strncmp(name, "rva22", 5), rva23 = !strncmp(name, "rva23", 5);
	if ((rva22 || rva23) && (base == 5 ||
	    (base == 8 && (!memcmp(name + 5, "u64", 3) || !memcmp(name + 5, "s64", 3))))) {
		*features = RV_M | RV_A | RV_F | RV_D | RV_C | RV_ZBA | RV_ZBB | RV_ZBS | RV_ZICSR | RV_ZIHINTPAUSE;
		if (rva23)
			*features |= RV_V;
		if (base == 8 && name[5] == 's')
			*features |= RV_ZIFENCEI;
		name += base;
	} else if (!strncmp(name, "rv64g", 5)) {
		*features = RV_M | RV_A | RV_F | RV_D | RV_ZICSR | RV_ZIFENCEI;
		name += 5;
	} else if (!strncmp(name, "rv64i", 5)) {
		name += 5;
	} else {
		return false;
	}
	while (*name && *name != '_') {
		switch (*name++) {
		case 'm': *features |= RV_M; break;
		case 'v': *features |= RV_V | RV_F | RV_D; break;
		case 'f': *features |= RV_F; break;
		case 'd': *features |= RV_D | RV_F; break;
		case 'a': *features |= RV_A; break;
		case 'c': *features |= RV_C; break;
		default: return false;
		}
	}
	while (*name) {
		const char *ext = ++name;
		while (*name && *name != '_')
			name++;
		size_t n = (size_t)(name - ext);
		if (n == 1 && *ext == 'v')
			*features |= RV_V | RV_F | RV_D;
		else if (n == 3 && !memcmp(ext, "zba", n))
			*features |= RV_ZBA;
		else if (n == 3 && !memcmp(ext, "zbs", n))
			*features |= RV_ZBS;
		else if (n == 3 && !memcmp(ext, "zbb", n))
			*features |= RV_ZBB;
		else if (n == 5 && !memcmp(ext, "zicsr", n))
			*features |= RV_ZICSR;
		else if (n == 11 && !memcmp(ext, "zihintpause", n))
			*features |= RV_ZIHINTPAUSE;
		else if (n == 8 && !memcmp(ext, "zifencei", n))
			*features |= RV_ZIFENCEI;
		else
			return false;
	}
	if (*features & RV_F)
		*features |= RV_ZICSR;
	return true;
}

static const struct {
	u32 bit;
	const char *name, *version;
} extensions[] = {
	{ RV_M, "m", "2p0" }, { RV_A, "a", "2p1" }, { RV_F, "f", "2p2" },
	{ RV_D, "d", "2p2" }, { RV_C, "c", "2p0" }, { RV_V, "v", "1p0" },
	{ RV_ZICSR, "zicsr", "2p0" }, { RV_ZIFENCEI, "zifencei", "2p0" }, { RV_ZIHINTPAUSE, "zihintpause", "2p0" },
	{ RV_ZBA, "zba", "1p0" }, { RV_ZBB, "zbb", "1p0" }, { RV_ZBS, "zbs", "1p0" },
};

void riscv_arch_option(char *out, u32 features)
{
	strcpy(out, "-march=rv64i");
	for (u32 i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
		if (features & extensions[i].bit) {
			if (extensions[i].name[1])
				strcat(out, "_");
			strcat(out, extensions[i].name);
		}
	}
}

void riscv_elf_arch(char *out, u32 features)
{
	strcpy(out, "rv64i2p1");
	for (u32 i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
		if (features & extensions[i].bit) {
			strcat(out, "_");
			strcat(out, extensions[i].name);
			strcat(out, extensions[i].version);
		}
	}
}

static bool float_supported(struct ctype t, u32 features)
{
	return t.kind != IRT_FLOAT || (t.bits == 32 && (features & RV_F)) || (t.bits == 64 && (features & RV_D));
}

static u32 multiply_shift(const struct ir *ir, ir_ref r)
{
	if (ir_node(ir, r)->op != NODE_MUL)
		return 0;
	const struct ir_node *rhs = ir_node(ir, ir_in(ir, r, 1));
	if (rhs->op != NODE_CONST)
		return 0;
	u64 factor = (u64)rhs->u.value;
	if (factor <= 1 || (factor & (factor - 1)))
		return 0;
	u32 shift = 0;
	while (factor > 1) {
		factor >>= 1;
		shift++;
	}
	return shift;
}

const char *riscv_unsupported(const struct ir *ir, u32 features)
{
	for (u32 s = 0; s < ir->nsigs; s++)
		if (!float_supported(ir->sigs[s].ret.type, features))
			return "floating-point scalar requires F (float) or D (double)";
	for (u32 a = 0; a < ir->nargs; a++)
		if (!float_supported(ir->args[a].type, features))
			return "floating-point scalar requires F (float) or D (double)";
	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = ir_node(ir, r);
		if (n->op == NODE_DEAD)
			continue;
		if (!float_supported(n->type, features))
			return "floating-point operation requires F (float) or D (double)";
		if (n->op == NODE_ATOMIC) {
			u8 op = (u8)ir_node(ir, ir_in(ir, r, 2))->u.value;
			if (op >= AT_EXCHANGE && op < AT_FENCE && !(features & RV_A))
				return "atomic read-modify-write requires the A extension";
			if ((((op >= K_IRQ_SAVE && op <= K_IRQ_ENABLE)) ||
			    (op >= K_RV_READ_CSR && op <= K_RV_CLEAR_CSR)) && !(features & RV_ZICSR))
				return "CSR access requires the Zicsr extension";
			if (op == K_RV_FENCE_I && !(features & RV_ZIFENCEI))
				return "fence.i requires the Zifencei extension";
		}
	}
	return NULL;
}

enum { ZERO, RA, SP, GP, TP, T0, T1, T2, FP, S1, A0, A1, A2, A3, A4, A5, A6, A7,
       S2, S3, S4, S5, S6, S7, S8, S9, S10, S11, T3, T4, T5, T6 };

#define BIT(r) (UINT64_C(1) << (r))
#define CALLEE ((BIT(T3) - BIT(S2)) | BIT(S1))
#define CALLER ((BIT(S2) - BIT(A0)) | BIT(T4) | BIT(T5) | BIT(T6))

static const char *const registers[] = {
	"zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1", "a0", "a1",
	"a2", "a3", "a4", "a5", "a6", "a7", "s2", "s3", "s4", "s5", "s6", "s7",
	"s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6",
};

enum {
	RV_MOVE = MOP_TARGET, RV_SWAP, RV_OP, RV_LOAD, RV_STORE, RV_CALL, RV_RET,
	RV_JUMP, RV_BRANCH, RV_SWITCH, RV_TRAP, RV_ADJSP, RV_ALLOCA, RV_SETSP, RV_COPY, RV_FLOAT, RV_SCALED_ADD, RV_ATOMIC,
};

static const char *rv_name(u16 op)
{
	static const char *const names[] = {
		"mv", "swap", "integer", "load", "store", "call", "ret", "j", "bnez",
		"switch", "trap", "adjust sp", "alloca", "set sp", "copy/clear", "float", "shNadd", "atomic",
	};
	return names[op - MOP_TARGET];
}

struct rv_sel {
	struct cg *g;
	u32 block;
	u32 ret_slot, named_regs;
	i64 va_offset;
	bool needs_frame, has_call, saves_varargs;
};

static struct minst *emit(struct rv_sel *s, u16 op, u16 nops)
{
	return cg_emit(s->g, s->block, op, nops);
}

static u32 reg(struct rv_sel *s, ir_ref r)
{
	u32 *v = &s->g->vreg_of[r];
	if (!*v)
		*v = cg_vreg(s->g, RC_INT, 8);
	return *v;
}

static struct mop next_reg(struct rv_sel *s)
{
	return mreg(cg_vreg(s->g, RC_INT, 8), 8, OF_USE);
}

static struct mop use(u32 v) { return mreg(v, 8, OF_USE); }
static struct mop def(u32 v) { return mreg(v, 8, OF_DEF); }
static struct mop mem(u32 v, i64 off, u8 size)
{
	return (struct mop) { .kind = MO_MEM, .reg = v, .imm = off, .size = size };
}

static struct mop slot(u32 i, u32 off, u8 size)
{
	return (struct mop) { .kind = MO_MEM, .slot = i, .imm = off, .size = size };
}

static void rv_move(struct cg *g, struct minst *out, struct mop dst, struct mop src, u8 cls)
{
	(void)cls;
	*out = (struct minst) { .op = RV_MOVE, .nops = 2, .o = arena_alloc(&g->arena, 2 * sizeof(dst), 8) };
	out->o[0] = dst;
	out->o[1] = src;
}

static void move(struct rv_sel *s, struct mop dst, struct mop src)
{
	struct minst *m = emit(s, dst.kind == MO_REG && src.kind == MO_REG ? MOP_COPY : RV_MOVE, 2);
	m->o[0] = dst;
	m->o[1] = src;
}

static void rv_swap(struct cg *g, struct minst *out, u32 a, u32 b, u8 cls)
{
	rv_move(g, out, def(a), use(b), cls);
	out->op = RV_SWAP;
}

static bool remat(struct cg *g, const struct minst *m)
{
	(void)g;
	return m->op == RV_MOVE && ((m->o[1].kind == MO_ADDR && !m->o[1].reg) || m->o[1].kind == MO_IMM || m->o[1].kind == MO_SYM);
}

static struct mop block_operand(u32 block)
{
	return (struct mop) { .kind = MO_BLOCK, .imm = block };
}

static void jump(struct cg *g, u32 from, u32 to)
{
	struct minst *m = cg_emit(g, from, RV_JUMP, 1);
	m->flags = MF_BRANCH;
	m->o[0] = block_operand(to);
}

static u32 symbol(struct cg *g, ir_ref global)
{
	const struct ir_symbol *s = &g->ir->symbols[ir_node(g->ir, global)->u.value];
	u32 id = obj_symbol(g->obj, s->name, s->length);
	if (s->is_static)
		g->obj->syms[id].bind = OBJ_LOCAL;
	if (s->is_thread_local)
		g->obj->syms[id].type = OBJ_TLS;
	return id;
}

static struct mop global_operand(struct cg *g, ir_ref r)
{
	const struct ir_symbol *s = &g->ir->symbols[ir_node(g->ir, r)->u.value];
	return (struct mop) { .kind = MO_SYM, .sym = symbol(g, r) + 1, .flags = s->is_thread_local ? OF_TLS : 0 };
}

static struct mop value(struct rv_sel *s, ir_ref r)
{
	const struct ir_node *n = ir_node(s->g->ir, r);
	switch (n->op) {
	case NODE_CONST: {
		if (ctype_eq(n->type, IR_F32)) {
			u8 bytes[4];
			ir_float_bytes(n->type, n->u.value, bytes);
			u32 bits = (u32)bytes[0] | (u32)bytes[1] << 8 | (u32)bytes[2] << 16 | (u32)bytes[3] << 24;
			return mimm((i32)bits, 8);
		}
		return mimm(n->u.value, 8);
	}
	case NODE_GLOBAL:
		if (s->g->block_of[r] == UINT32_MAX)
			return global_operand(s->g, r);
		return use(reg(s, r));
	case NODE_SLOT: {
		u32 i = (u32)n->u.value;
		if (!s->g->ir_slot[i]) {
			const struct ir_slot *info = &s->g->ir->slots[i];
			s->g->ir_slot[i] = cg_slot(s->g, info->size, info->align) + 1;
		}
		struct mop addr = slot(s->g->ir_slot[i], 0, 8);
		addr.kind = MO_ADDR;
		return addr;
	}
	default:
		return use(reg(s, r));
	}
}

static u32 in_reg(struct rv_sel *s, struct mop v)
{
	if (v.kind == MO_REG)
		return v.reg;
	struct mop r = next_reg(s);
	move(s, def(r.reg), v);
	return r.reg;
}

static u32 input(struct rv_sel *s, ir_ref r, u32 i)
{
	return in_reg(s, value(s, ir_in(s->g->ir, r, i)));
}

static ir_ref result(const struct ir *ir, ir_ref tuple, u32 index)
{
	const struct ir_node *n = ir_node(ir, tuple);
	for (u32 i = 0; i < n->nout; i++) {
		ir_ref r = ir_out(ir, tuple, i);
		if (r && ir_node(ir, r)->op == NODE_PROJ && ir_node(ir, r)->u.in[1] == index)
			return r;
	}
	return IR_NONE;
}

static u32 fixed(struct rv_sel *s, u32 physical)
{
	u32 v = cg_vreg(s->g, RC_INT, 8);
	cg_v(s->g, v)->allowed = BIT(physical);
	cg_v(s->g, v)->no_spill = true;
	return v;
}

static void intop(struct rv_sel *s, u32 dst, u8 op, u8 bits, struct mop left, struct mop right)
{
	struct minst *m = emit(s, RV_OP, 4);
	m->cc = op;
	m->o[0] = def(dst);
	m->o[1] = left;
	m->o[2] = right;
	m->o[3] = mimm(bits, 1);
}

static u32 abi_scalar(struct rv_sel *s, u32 src, const struct ir_arg *arg, bool outbound)
{
	if (arg->kind == IR_PASS_AGGREGATE || arg->type.kind == IRT_FLOAT)
		return src;
	u8 bits = arg->type.bits;
	if (bits >= 32 || (outbound && !arg->is_unsigned))
		return src;
	u32 dst = next_reg(s).reg;
	intop(s, dst, outbound ? NODE_ZEXT : NODE_SEXT, bits, use(src), mimm(0, 8));
	return dst;
}

static void read_part(struct rv_sel *s, u32 dst, struct mop src, u32 size, bool bytes)
{
	struct minst *m = emit(s, RV_LOAD, 2);
	m->cc = bytes;
	m->o[0] = def(dst);
	src.size = (u8)size;
	m->o[1] = src;
}

static void write_part(struct rv_sel *s, struct mop dst, u32 src, u32 size, bool bytes)
{
	struct minst *m = emit(s, RV_STORE, 2);
	m->cc = bytes;
	dst.size = (u8)size;
	m->o[0] = dst;
	m->o[1] = use(src);
}

struct arg_cursor { u32 reg, stack; };

static u32 arg_words(const struct ir_arg *a)
{
	return a->kind == IR_PASS_AGGREGATE && a->size > 8 && a->size <= 16 ? 2 : 1;
}

static struct mop arg_word(struct arg_cursor *c)
{
	if (c->reg < 8)
		return use(A0 + c->reg++);
	u32 offset = c->stack;
	c->stack += 8;
	return mem(SP, offset, 8);
}

static void align_arg(struct arg_cursor *c, const struct ir_arg *arg, bool variadic)
{
	if (arg->kind != IR_PASS_AGGREGATE || arg->size > 16 || arg->align < 16)
		return;
	if (variadic)
		c->reg = (c->reg + 1) & ~1u;
	if (c->reg >= 8)
		c->stack = (c->stack + 15) & ~15u;
}

static void adjust_sp(struct rv_sel *s, i64 amount)
{
	if (amount)
		emit(s, RV_ADJSP, 1)->o[0] = mimm(amount, 8);
}

static void entry(struct rv_sel *s)
{
	struct cg *g = s->g;
	const struct ir *ir = g->ir;
	const struct ir_sig *sig = &ir->sigs[0];
	ir_ref *params = xcalloc(sig->nparams + 1, sizeof(*params));
	for (ir_ref r = 1; r < ir->count; r++)
		if (ir_node(ir, r)->op == NODE_PARAM)
			params[ir_node(ir, r)->u.in[1]] = r;

	struct mop copies[16];
	u32 ncopies = 0;
	struct arg_cursor c = { 0 };
	const struct ir_arg hidden = { .kind = IR_PASS_SCALAR, .type = IR_I64 };
	if (sig->sret && sig->ret.size <= 16) {
		s->ret_slot = cg_slot(g, sig->ret.size, sig->ret.align) + 1;
		struct mop addr = slot(s->ret_slot, 0, 8);
		addr.kind = MO_ADDR;
		if (params[0])
			move(s, def(reg(s, params[0])), addr);
	}
	for (u32 i = 0; i < sig->nparams + sig->sret; i++) {
		if (sig->sret && !i && s->ret_slot)
			continue;
		const struct ir_arg *arg = sig->sret && !i ? &hidden : &ir->args[sig->params + i - sig->sret];
		bool small_agg = arg->kind == IR_PASS_AGGREGATE && arg->size <= 16;
		align_arg(&c, arg, false);
		u32 words = arg_words(arg), local = 0;
		ir_ref param = params[i];
		if (small_agg && param)
			local = cg_slot(g, arg->size, arg->align) + 1;
		for (u32 j = 0; j < words; j++) {
			struct mop loc = arg_word(&c);
			if (!param)
				continue;
			u32 src = next_reg(s).reg;
			if (loc.kind == MO_REG) {
				u32 incoming = fixed(s, loc.reg);
				copies[ncopies++] = def(incoming);
				copies[ncopies++] = loc;
				move(s, def(src), use(incoming));
			} else {
				s->needs_frame = true;
				loc.reg = FP;
				move(s, def(src), loc);
			}
			if (small_agg)
				write_part(s, slot(local, j * 8, 8), src, arg->size - j * 8 > 8 ? 8 : arg->size - j * 8, arg->align < 8);
			else
				move(s, def(reg(s, param)), use(abi_scalar(s, src, arg, false)));
		}
		if (local) {
			struct mop addr = slot(local, 0, 8);
			addr.kind = MO_ADDR;
			move(s, def(reg(s, param)), addr);
		}
	}
	if (ncopies) {
		struct minst *m = cg_insert(g, 0, 0, MOP_PCOPY, (u16)ncopies);
		memcpy(m->o, copies, ncopies * sizeof(*copies));
	}
	s->named_regs = c.reg;
	s->va_offset = c.reg == 8 ? (i64)c.stack : -(i64)(8 - c.reg) * 8;
	free(params);
}

static void call(struct rv_sel *s, ir_ref r)
{
	struct cg *g = s->g;
	const struct ir *ir = g->ir;
	const struct ir_sig *sig = &ir->sigs[ir_node(ir, ir_in(ir, r, 3))->u.value];
	const struct ir_arg hidden = { .kind = IR_PASS_SCALAR, .type = IR_I64 };
	bool small_ret = sig->sret && sig->ret.size <= 16;
	u32 nargs = sig->nparams + sig->sret;
	struct arg_cursor layout = { 0 };
	for (u32 i = small_ret; i < nargs; i++) {
		const struct ir_arg *arg = sig->sret && !i ? &hidden : &ir->args[sig->params + i - sig->sret];
		align_arg(&layout, arg, sig->variadic && i >= sig->nfixed + sig->sret);
		for (u32 j = 0; j < arg_words(arg); j++)
			arg_word(&layout);
	}
	u32 stack = (layout.stack + 15) & ~15u;
	adjust_sp(s, -(i64)stack);
	struct arg_cursor cursor = { 0 };
	struct mop copies[16];
	u32 ncopies = 0;
	for (u32 i = small_ret; i < nargs; i++) {
		const struct ir_arg *arg = sig->sret && !i ? &hidden : &ir->args[sig->params + i - sig->sret];
		u32 src = input(s, r, 4 + i), words = arg_words(arg);
		bool aggregate = arg->kind == IR_PASS_AGGREGATE && arg->size <= 16;
		align_arg(&cursor, arg, sig->variadic && i >= sig->nfixed + sig->sret);
		for (u32 j = 0; j < words; j++) {
			u32 piece = src;
			if (aggregate) {
				piece = next_reg(s).reg;
				read_part(s, piece, mem(src, j * 8, 8), arg->size - j * 8 > 8 ? 8 : arg->size - j * 8, arg->align < 8);
			} else {
				piece = abi_scalar(s, src, arg, true);
			}
			struct mop dst = arg_word(&cursor);
			if (dst.kind == MO_REG) {
				copies[ncopies++] = def(fixed(s, dst.reg));
				copies[ncopies++] = use(piece);
			} else {
				move(s, dst, use(piece));
			}
		}
	}
	ir_ref callee = ir_in(ir, r, 2);
	struct mop target = ir_node(ir, callee)->op == NODE_GLOBAL && ir->symbols[ir_node(ir, callee)->u.value].is_function
		? (struct mop) { .kind = MO_SYM, .sym = symbol(g, callee) + 1 } : use(in_reg(s, value(s, callee)));
	u32 returned[2], nret = 0;
	ir_ref ret = result(ir, r, 2);
	if (small_ret)
		nret = arg_words(&sig->ret);
	else if (ret && !sig->sret)
		nret = 1;
	for (u32 i = 0; i < nret; i++)
		returned[i] = fixed(s, A0 + i);
	if (ncopies) {
		struct minst *m = emit(s, MOP_PCOPY, (u16)ncopies);
		memcpy(m->o, copies, ncopies * sizeof(*copies));
	}
	struct minst *m = emit(s, RV_CALL, (u16)(1 + ncopies / 2 + nret));
	m->o[0] = target;
	m->clobbers = CALLER;
	for (u32 i = 0; i < nret; i++)
		m->o[1 + i] = def(returned[i]);
	for (u32 i = 0; i < ncopies / 2; i++)
		m->o[1 + nret + i] = use(copies[i * 2].reg);
	g->blocks[s->block].has_call = s->has_call = true;
	adjust_sp(s, stack);
	if (small_ret) {
		u32 dst = input(s, r, 4);
		for (u32 i = 0; i < nret; i++)
			write_part(s, mem(dst, i * 8, 8), returned[i], sig->ret.size - i * 8 > 8 ? 8 : sig->ret.size - i * 8, sig->ret.align < 8);
	} else if (ret && nret) {
		move(s, def(reg(s, ret)), use(abi_scalar(s, returned[0], &sig->ret, false)));
	}
}

static void ret(struct rv_sel *s, ir_ref r)
{
	const struct ir *ir = s->g->ir;
	const struct ir_sig *sig = &ir->sigs[0];
	u32 regs[2], n = 0;
	if (sig->sret && s->ret_slot) {
		n = arg_words(&sig->ret);
		for (u32 i = 0; i < n; i++) {
			u32 piece = next_reg(s).reg;
			u32 size = sig->ret.size - i * 8;
			read_part(s, piece, slot(s->ret_slot, i * 8, 8), size > 8 ? 8 : size, sig->ret.align < 8);
			regs[i] = fixed(s, A0 + i);
			move(s, def(regs[i]), use(piece));
		}
	} else if (!sig->sret && ir_node(ir, r)->nin > 2) {
		u32 v = input(s, r, 2);
		regs[n++] = fixed(s, A0);
		move(s, def(regs[0]), use(abi_scalar(s, v, &sig->ret, true)));
	}
	struct minst *m = emit(s, RV_RET, (u16)n);
	m->flags = MF_BRANCH;
	for (u32 i = 0; i < n; i++)
		m->o[i] = use(regs[i]);
}

static void copy(struct rv_sel *s, u32 dst, u32 src, i64 size)
{
	struct minst *m = emit(s, RV_COPY, 3);
	m->o[0] = use(dst);
	m->o[1] = use(src);
	m->o[2] = mimm(size, 8);
}

static void va_arg(struct rv_sel *s, ir_ref r)
{
	const struct ir *ir = s->g->ir;
	u32 ap = input(s, r, 2), cur = next_reg(s).reg;
	u32 code = (u32)ir_node(ir, ir_in(ir, r, 3))->u.value;
	const struct ir_arg *agg = code & IR_VAARG_AGGREGATE ? &ir->args[code & ~IR_VAARG_AGGREGATE] : NULL;
	read_part(s, cur, mem(ap, 0, 8), 8, false);
	if (agg && agg->size <= 16 && agg->align == 16) {
		u32 bumped = next_reg(s).reg, aligned_cur = next_reg(s).reg;
		intop(s, bumped, NODE_ADD, 64, use(cur), mimm(15, 8));
		intop(s, aligned_cur, NODE_AND, 64, use(bumped), mimm(-16, 8));
		cur = aligned_cur;
	}
	u32 next = next_reg(s).reg;
	intop(s, next, NODE_ADD, 64, use(cur), mimm(agg && arg_words(agg) == 2 ? 16 : 8, 8));
	write_part(s, mem(ap, 0, 8), next, 8, false);
	if (agg) {
		u32 dst = input(s, r, 4);
		if (agg->size > 16) {
			u32 indirect = next_reg(s).reg;
			read_part(s, indirect, mem(cur, 0, 8), 8, false);
			cur = indirect;
		}
		copy(s, dst, cur, agg->size);
	} else {
		ir_ref dst = result(ir, r, 1);
		if (dst)
			read_part(s, reg(s, dst), mem(cur, 0, 8), (code & 255) / 8, false);
	}
}

/* A single-use scale feeding an address can become sh1add/sh2add/sh3add. */
static ir_ref scaled_input(const struct cg *g, ir_ref add, unsigned *shift)
{
	const struct ir *ir = g->ir;
	if (!(g->riscv_features & RV_ZBA) || ir_node(ir, add)->op != NODE_ADD || ir_type(ir, add).bits != 64)
		return IR_NONE;
	for (u32 i = 0; i < 2; i++) {
		ir_ref candidate = ir_in(ir, add, i);
		const struct ir_node *n = ir_node(ir, candidate);
		if (n->nout != 1 || g->block_of[candidate] != g->block_of[add])
			continue;
		u32 count = multiply_shift(ir, candidate);
		if (n->op == NODE_SHL && ir_is_const(ir, ir_in(ir, candidate, 1)))
			count = (u32)ir_node(ir, ir_in(ir, candidate, 1))->u.value;
		if (count >= 1 && count <= 3) {
			*shift = count;
			return candidate;
		}
	}
	return IR_NONE;
}

static void select_node(struct rv_sel *s, ir_ref r)
{
	struct cg *g = s->g;
	const struct ir *ir = g->ir;
	const struct ir_node *n = ir_node(ir, r);
	struct minst *m;
	switch (n->op) {
	case NODE_PHI:
		if (n->type.kind != IRT_INT && n->type.kind != IRT_FLOAT)
			return;
		/* The allocator expects machine Phis before the ordinary instructions. */
		u32 at = 0;
		while (at < g->blocks[s->block].ninsts && g->blocks[s->block].insts[at].op == MOP_PHI)
			at++;
		m = cg_insert(g, s->block, at, MOP_PHI, n->nin);
		m->o[0] = def(reg(s, r));
		for (u32 i = 1; i < n->nin; i++)
			m->o[i] = value(s, ir_in(ir, r, i));
		return;
	case NODE_GLOBAL: {
		struct mop address = global_operand(g, r);
		move(s, def(reg(s, r)), address);
		return;
	}
	case NODE_ADD: case NODE_SUB: case NODE_MUL: case NODE_SDIV: case NODE_UDIV: case NODE_SMOD: case NODE_UMOD:
	case NODE_AND: case NODE_OR: case NODE_XOR: case NODE_SHL: case NODE_SHR: case NODE_SAR:
	case NODE_EQ: case NODE_NE: case NODE_SLT: case NODE_SLE: case NODE_ULT: case NODE_ULE: {
		unsigned scale;
		if ((n->op == NODE_MUL || n->op == NODE_SHL) && n->nout == 1) {
			ir_ref user = ir_out(ir, r, 0);
			if (user && scaled_input(g, user, &scale) == r)
				return;
		}
		ir_ref scaled = scaled_input(g, r, &scale);
		if (scaled) {
			ir_ref other = ir_in(ir, r, ir_in(ir, r, 0) == scaled ? 1 : 0);
			u32 index = input(s, scaled, 0), base = in_reg(s, value(s, other));
			m = emit(s, RV_SCALED_ADD, 3);
			m->cc = (u8)scale;
			m->o[0] = def(reg(s, r));
			m->o[1] = use(index);
			m->o[2] = use(base);
			return;
		}
		struct mop a = value(s, ir_in(ir, r, 0)), b = value(s, ir_in(ir, r, 1));
		u8 bits = ir_type(ir, ir_in(ir, r, 0)).bits;
		if (a.kind != MO_REG)
			a = use(in_reg(s, a));
		u32 shift = multiply_shift(ir, r);
		if (shift) {
			intop(s, reg(s, r), NODE_SHL, bits, a, mimm(shift, 8));
			return;
		}
		if (b.kind == MO_ADDR || b.kind == MO_SYM || (b.kind == MO_IMM && (b.imm < -2048 || b.imm > 2047)))
			b = use(in_reg(s, b));
		intop(s, reg(s, r), n->op, bits, a, b);
		return;
	}
	case NODE_SEXT:
		move(s, def(reg(s, r)), value(s, ir_in(ir, r, 0)));
		return;
	case NODE_NEG: case NODE_NOT: case NODE_TRUNC: case NODE_ZEXT:
	case NODE_CTZ: case NODE_CLZ: case NODE_POPCNT: case NODE_BSWAP: {
		u32 src = input(s, r, 0);
		u8 bits = n->op == NODE_TRUNC ? n->type.bits : ir_type(ir, ir_in(ir, r, 0)).bits;
		intop(s, reg(s, r), n->op, bits, use(src), mimm(0, 8));
		return;
	}
	case NODE_FADD: case NODE_FSUB: case NODE_FMUL: case NODE_FDIV: case NODE_FNEG: case NODE_FSQRT:
	case NODE_FEQ: case NODE_FNE: case NODE_FLT: case NODE_FLE:
	case NODE_SITOFP: case NODE_UITOFP: case NODE_FPTOSI: case NODE_FPTOUI: case NODE_FPEXT: case NODE_FPTRUNC: {
		u32 a = input(s, r, 0), b = n->nin == 2 ? input(s, r, 1) : ZERO;
		m = emit(s, RV_FLOAT, 5);
		m->cc = n->op;
		m->o[0] = def(reg(s, r));
		m->o[1] = use(a);
		m->o[2] = use(b);
		m->o[3] = mimm(ir_type(ir, ir_in(ir, r, 0)).bits, 1);
		m->o[4] = mimm(n->type.bits, 1);
		return;
	}
	case NODE_ASM: {
		const struct ir_asm *as = &ir->asms[ir_node(ir, ir_in(ir, r, 2))->u.value];
		struct mop inputs[IR_ASM_MAX] = { 0 };
		u32 outputs[IR_ASM_MAX] = { 0 };
		ir_ref results[IR_ASM_MAX] = { 0 };
		for (u32 i = 0; i < as->nops; i++) {
			const struct ir_asm_operand *op = &as->operands[i];
			if (op->input) {
				ir_ref arg = ir_in(ir, r, op->input);
				inputs[i] = op->constraint == 'i' ? cg_asm_constant(g, arg) : use(input(s, r, op->input));
			}
			ir_ref out = op->output ? result(ir, r, i + 1) : IR_NONE;
			if (out) {
				results[i] = out;
				outputs[i] = op->size < 8 ? next_reg(s).reg : reg(s, out);
			}
		}
		ir_ref selector = as->nlabels ? result(ir, r, as->nops + 1) : IR_NONE;
		cg_select_asm(g, s->block, as, inputs, outputs, selector ? reg(s, selector) : 0);
		if (g->asm_clobbers & BIT(RA))
			g->blocks[s->block].has_call = s->has_call = true;
		for (u32 i = 0; i < as->nops; i++) {
			u32 size = as->operands[i].size;
			if (results[i] && size < 8)
				intop(s, reg(s, results[i]), NODE_SEXT, (u8)(size * 8), use(outputs[i]), mimm(0, 8));
		}
		return;
	}
	case NODE_ATOMIC: {
		u32 desc = (u32)ir_node(ir, ir_in(ir, r, 2))->u.value;
		u8 op = (u8)desc;
		struct mop a = n->nin > 3 ? value(s, ir_in(ir, r, 3)) : mimm(0, 8);
		struct mop b = n->nin > 4 ? value(s, ir_in(ir, r, 4)) : mimm(0, 8);
		bool zero_a = op == K_RV_SFENCE_VMA || op == K_RV_SET_CSR || op == K_RV_CLEAR_CSR;
		u32 addr = n->nin <= 3 || (zero_a && a.kind == MO_IMM && !a.imm) ? ZERO : in_reg(s, a);
		u32 val = n->nin <= 4 || (op == K_RV_SFENCE_VMA && b.kind == MO_IMM && !b.imm) ? ZERO : in_reg(s, b);
		u32 expected = n->nin > 5 ? input(s, r, 5) : ZERO;
		ir_ref dst = result(ir, r, 1);
		/* Keep a dead load only for its memory effect. RMW expansions need a temporary. */
		u32 size = (u8)(desc >> 8);
		bool needs_old = op >= AT_EXCHANGE && op < AT_FENCE && (size < 4 || op == AT_CAS || op == AT_NAND);
		u32 dest = dst ? reg(s, dst) : needs_old ? next_reg(s).reg : ZERO;
		m = emit(s, RV_ATOMIC, 5);
		m->cc = op;
		m->o[0] = mreg(dest, 8, OF_DEF | (op >= AT_EXCHANGE ? OF_EARLY : 0));
		m->o[1] = use(addr);
		m->o[2] = use(val);
		m->o[3] = use(expected);
		m->o[4] = mimm(desc, 4);
		return;
	}
	case NODE_LOAD: case NODE_VLOAD: {
		ir_ref dst = n->op == NODE_LOAD ? r : result(ir, r, 1);
		u32 addr = input(s, r, 2);
		if (dst) {
			read_part(s, reg(s, dst), mem(addr, 0, 8), ir_type(ir, dst).bits / 8, false);
		} else {
			/* A volatile read whose value is discarded still runs. */
			read_part(s, next_reg(s).reg, mem(addr, 0, 8), n->type.bits / 8, false);
		}
		return;
	}
	case NODE_STORE: {
		u32 addr = input(s, r, 2), src = input(s, r, 3);
		write_part(s, mem(addr, 0, 8), src, ir_type(ir, ir_in(ir, r, 3)).bits / 8, false);
		return;
	}
	case NODE_COPY: case NODE_CLEAR: {
		u32 dst = input(s, r, 2), src = n->op == NODE_COPY ? input(s, r, 3) : ZERO;
		i64 size = ir_node(ir, ir_in(ir, r, n->op == NODE_COPY ? 4 : 3))->u.value;
		copy(s, dst, src, size);
		return;
	}
	case NODE_VASTART: {
		u32 ap = input(s, r, 2), cursor = next_reg(s).reg;
		struct mop src = mem(FP, s->va_offset, 8);
		src.kind = MO_ADDR;
		move(s, def(cursor), src);
		write_part(s, mem(ap, 0, 8), cursor, 8, false);
		s->needs_frame = s->saves_varargs = true;
		return;
	}
	case NODE_VAARG:
		va_arg(s, r);
		return;
	case NODE_CALL:
		call(s, r);
		return;
	case NODE_RETURN:
		ret(s, r);
		return;
	case NODE_IF: {
		u32 cond = input(s, r, 1);
		m = emit(s, RV_BRANCH, 3);
		m->flags = MF_BRANCH;
		m->o[0] = use(cond);
		m->o[1] = block_operand(g->blocks[s->block].succs[0]);
		m->o[2] = block_operand(g->blocks[s->block].succs[1]);
		return;
	}
	case NODE_JUMPTABLE: {
		u32 index = input(s, r, 1);
		const struct ir_table *table = &ir->tables[ir_node(ir, ir_in(ir, r, 2))->u.value];
		m = emit(s, RV_SWITCH, (u16)(1 + table->n));
		m->flags = MF_BRANCH;
		m->o[0] = use(index);
		for (u32 i = 0; i < table->n; i++)
			m->o[i + 1] = block_operand(g->blocks[s->block].succs[ir->table_entries[table->first + i]]);
		return;
	}
	case NODE_TRAP:
		emit(s, RV_TRAP, 0)->flags = MF_BRANCH;
		return;
	case NODE_ALLOCA: {
		u32 size = input(s, r, 2);
		m = emit(s, RV_ALLOCA, 3);
		ir_ref dst = result(ir, r, 1);
		m->o[0] = def(dst ? reg(s, dst) : next_reg(s).reg);
		m->o[1] = use(size);
		m->o[2] = value(s, ir_in(ir, r, 3));
		s->needs_frame = true;
		return;
	}
	case NODE_STACKSAVE: {
		ir_ref dst = result(ir, r, 1);
		if (dst)
			move(s, def(reg(s, dst)), use(SP));
		return;
	}
	case NODE_STACKRESTORE: {
		u32 src = input(s, r, 2);
		emit(s, RV_SETSP, 1)->o[0] = use(src);
		return;
	}
	case NODE_CONST: case NODE_PARAM: case NODE_PROJ:
		return;
	default:
		fprintf(stderr, "xcc: internal error: unexpected RV64 IR node %s\n", ir_op_name(n->op));
		abort();
	}
}

static void isel(struct cg *g)
{
	struct rv_sel *s = arena_alloc(&g->arena, sizeof(*s), 8);
	*s = (struct rv_sel) { .g = g };
	g->target_state = s;
	/* The software division expansion uses these as private scratch. */
	if (!(g->riscv_features & RV_M))
		g->allocatable[RC_INT] &= ~(BIT(T4) | BIT(T5));
	for (ir_ref r = 1; r < g->ir->count; r++) {
		if (ir_node(g->ir, r)->op != NODE_ATOMIC)
			continue;
		u32 desc = (u32)ir_node(g->ir, ir_in(g->ir, r, 2))->u.value;
		u32 op = (u8)desc, size = (u8)(desc >> 8);
		if (op == AT_CAS)
			g->allocatable[RC_INT] &= ~BIT(T5);
		if (op >= AT_EXCHANGE && op < AT_FENCE && size < 4)
			g->allocatable[RC_INT] &= ~(BIT(T4) | BIT(T6));
	}
	entry(s);
	for (u32 b = 0; b < g->nblocks; b++) {
		s->block = b;
		for (u32 i = 0; i < g->nsched[b]; i++) {
			ir_ref r = g->sched[b][i];
			g->loc = g->ir->debug && r <= UINT16_MAX ? (u16)r : 0;
			select_node(s, r);
		}
		g->loc = 0;
		const struct mblock *block = &g->blocks[b];
		if (block->nsuccs == 1 && (!block->ninsts || !(block->insts[block->ninsts - 1].flags & MF_BRANCH)))
			jump(g, b, block->succs[0]);
	}
}

/* Machine encoding. T0-T3 are reserved for pseudo-instructions and address expansion. */
struct fixup { u64 at; u32 block; bool table; u64 base; };
struct rv_emitter {
	struct cg *g;
	struct fixup *fixups;
	u32 nfixups, capfixups;
	u32 frame;
	bool has_call;
	i32 ra_off, fp_off, saved[32];
};

static u64 here(struct rv_emitter *e)
{
	return e->g->obj->sec[e->g->text].size;
}

static void word(struct rv_emitter *e, u32 w)
{
	u8 data[4] = { (u8)w, (u8)(w >> 8), (u8)(w >> 16), (u8)(w >> 24) };
	obj_append(e->g->obj, e->g->text, data, 4, 1);
}

static void patch(struct rv_emitter *e, u64 at, u32 w)
{
	u8 *p = e->g->obj->sec[e->g->text].data + at;
	for (u32 i = 0; i < 4; i++)
		p[i] = (u8)(w >> (i * 8));
}

static u32 iword(u32 op, u32 f3, u32 rd, u32 rs, i64 imm)
{
	return ((u32)imm & 4095) << 20 | rs << 15 | f3 << 12 | rd << 7 | op;
}

static void itype(struct rv_emitter *e, u32 op, u32 f3, u32 rd, u32 rs, i64 imm)
{
	word(e, iword(op, f3, rd, rs, imm));
}

static void rtype(struct rv_emitter *e, u32 op, u32 f3, u32 f7, u32 rd, u32 rs, u32 rt)
{
	word(e, f7 << 25 | rt << 20 | rs << 15 | f3 << 12 | rd << 7 | op);
}

static u32 branch_word(u32 f3, u32 rs, u32 rt, i32 offset)
{
	u32 imm = (u32)offset;
	return ((imm >> 12) & 1) << 31 | ((imm >> 5) & 63) << 25 | rt << 20 |
		rs << 15 | f3 << 12 | ((imm >> 1) & 15) << 8 | ((imm >> 11) & 1) << 7 | 0x63;
}

static void branch(struct rv_emitter *e, u32 f3, u32 rs, u32 rt, i32 offset)
{
	word(e, branch_word(f3, rs, rt, offset));
}

static void stype(struct rv_emitter *e, u32 f3, u32 src, u32 addr, i64 off)
{
	u32 n = (u32)off & 4095;
	word(e, (n >> 5) << 25 | src << 20 | addr << 15 | f3 << 12 | (n & 31) << 7 | 0x23);
}

static bool fits12(i64 n)
{
	return n >= -2048 && n <= 2047;
}

static i32 low12(u64 n)
{
	return (i32)((n + 2048) & 4095) - 2048;
}

static void constant(struct rv_emitter *e, u32 dst, i64 n)
{
	if (fits12(n)) {
		itype(e, 0x13, 0, dst, ZERO, n);
		return;
	}
	i32 lo = low12((u64)n);
	if (n == (i32)n) {
		word(e, ((u32)n - (u32)lo) | dst << 7 | 0x37);
		if (lo)
			itype(e, 0x1b, 0, dst, dst, lo);
		return;
	}
	i64 hi = n / 4096 + (n % 4096 - lo) / 4096;
	u32 shift = 12;
	while (!(hi % 2)) {
		hi /= 2;
		shift++;
	}
	constant(e, dst, hi);
	itype(e, 0x13, 1, dst, dst, shift);
	if (lo)
		itype(e, 0x13, 0, dst, dst, lo);
}

static void addimm(struct rv_emitter *e, u32 dst, u32 src, i64 imm)
{
	if (fits12(imm)) {
		if (dst != src || imm)
			itype(e, 0x13, 0, dst, src, imm);
	} else {
		u32 tmp = src == T3 ? T2 : T3;
		constant(e, tmp, imm);
		rtype(e, 0x33, 0, 0, dst, src, tmp);
	}
}

static void align_down(struct rv_emitter *e, u32 dst, u32 align)
{
	if (align <= 2048) {
		itype(e, 0x13, 7, dst, dst, -(i64)align);
	} else {
		constant(e, T2, -(i64)align);
		rtype(e, 0x33, 7, 0, dst, dst, T2);
	}
}

static u32 memory_base(struct rv_emitter *e, const struct mop *m, i64 *off)
{
	u32 base = m->reg;
	*off = m->imm;
	if (m->slot) {
		const struct fslot *frame = &e->g->slots[m->slot - 1];
		base = FP;
		if (frame->align > 16) {
			addimm(e, T3, FP, frame->offset);
			align_down(e, T3, frame->align);
			base = T3;
		} else {
			*off += frame->offset;
		}
	}
	if (!fits12(*off) || !fits12(*off + 7)) {
		addimm(e, T3, base, *off);
		*off = 0;
		return T3;
	}
	return base;
}

static void load(struct rv_emitter *e, u32 dst, const struct mop *src, bool bytes)
{
	i64 off;
	u32 base = memory_base(e, src, &off);
	if (!bytes && (src->size == 1 || src->size == 2 || src->size == 4 || src->size == 8)) {
		itype(e, 0x03, src->size == 8 ? 3 : src->size / 2, dst, base, off);
		return;
	}
	/* Aggregate chunks may have arbitrary byte counts or alignment. */
	itype(e, 0x13, 0, T0, ZERO, 0);
	for (u32 i = 0; i < src->size; i++) {
		itype(e, 0x03, 4, T1, base, off + i);
		if (i)
			itype(e, 0x13, 1, T1, T1, i * 8);
		rtype(e, 0x33, 6, 0, T0, T0, T1);
	}
	addimm(e, dst, T0, 0);
}

static void store(struct rv_emitter *e, const struct mop *dst, u32 src, bool bytes)
{
	i64 off;
	u32 base = memory_base(e, dst, &off);
	if (!bytes && (dst->size == 1 || dst->size == 2 || dst->size == 4 || dst->size == 8)) {
		stype(e, dst->size == 8 ? 3 : dst->size / 2, src, base, off);
		return;
	}
	for (u32 i = 0; i < dst->size; i++) {
		if (i)
			itype(e, 0x13, 5, T1, src, i * 8);
		stype(e, 0, i ? T1 : src, base, off + i);
	}
}

static void extend(struct rv_emitter *e, u32 dst, u32 src, u8 bits, bool sign)
{
	if (bits >= 64) {
		addimm(e, dst, src, 0);
	} else if ((e->g->riscv_features & RV_ZBB) && sign && (bits == 8 || bits == 16)) {
		itype(e, 0x13, 1, dst, src, bits == 8 ? 0x604 : 0x605);
	} else if (bits == 32 && sign) {
		itype(e, 0x1b, 0, dst, src, 0);
	} else if (!sign && bits <= 8) {
		itype(e, 0x13, 7, dst, src, (1 << bits) - 1);
	} else {
		itype(e, 0x13, 1, dst, src, 64 - bits);
		itype(e, 0x13, 5, dst, dst, (sign ? 0x400 : 0) + 64 - bits);
	}
}

static void bits_op(struct rv_emitter *e, u8 op, u8 bits, u32 dst, u32 src)
{
	if (e->g->riscv_features & RV_ZBB) {
		if (op == NODE_BSWAP) {
			word(e, iword(0x13, 5, dst, src, 0x6b8));
			if (bits < 64)
				itype(e, 0x13, 5, dst, dst, 64 - bits);
			extend(e, dst, dst, bits, true);
		} else {
			itype(e, bits == 32 ? 0x1b : 0x13, 1, dst, src,
			      0x600 + (op == NODE_CTZ ? 1 : op == NODE_POPCNT ? 2 : 0));
		}
		return;
	}
	if (op == NODE_BSWAP) {
		addimm(e, T0, src, 0);
		constant(e, T1, 0);
		for (u32 i = 0; i < bits / 8; i++) {
			if (i)
				itype(e, 0x13, 1, T1, T1, 8);
			itype(e, 0x13, 7, T2, T0, 255);
			rtype(e, 0x33, 6, 0, T1, T1, T2);
			itype(e, 0x13, 5, T0, T0, 8);
		}
		extend(e, dst, T1, bits, true);
		return;
	}
	if (op == NODE_CLZ && bits < 64)
		itype(e, 0x13, 1, T0, src, 64 - bits);
	else
		extend(e, T0, src, bits, false);
	constant(e, T1, 0);
	if (op == NODE_POPCNT) {
		branch(e, 0, T0, ZERO, 20);
		addimm(e, T2, T0, -1);
		rtype(e, 0x33, 7, 0, T0, T0, T2);
		addimm(e, T1, T1, 1);
		branch(e, 1, T0, ZERO, -12);
	} else if (op == NODE_CLZ) {
		branch(e, 0, T0, ZERO, 20);
		branch(e, 4, T0, ZERO, 16);
		itype(e, 0x13, 1, T0, T0, 1);
		addimm(e, T1, T1, 1);
		branch(e, 0, ZERO, ZERO, -12);
	} else {
		branch(e, 0, T0, ZERO, 24);
		itype(e, 0x13, 7, T2, T0, 1);
		branch(e, 1, T2, ZERO, 16);
		itype(e, 0x13, 5, T0, T0, 1);
		addimm(e, T1, T1, 1);
		branch(e, 0, ZERO, ZERO, -16);
	}
	addimm(e, dst, T1, 0);
}

/* RV64I has neither multiply nor divide. Keep the C operators available
 * for that ISA without requiring a runtime compiler library. */
static void software_multiply(struct rv_emitter *e, u32 dst, u32 a, u32 b, u8 bits)
{
	addimm(e, T0, a, 0);
	extend(e, T1, b, bits, false);
	constant(e, T2, 0);
	u64 loop = here(e);
	itype(e, 0x13, 7, T3, T1, 1);
	branch(e, 0, T3, ZERO, 8);
	rtype(e, 0x33, 0, 0, T2, T2, T0);
	itype(e, 0x13, 1, T0, T0, 1);
	itype(e, 0x13, 5, T1, T1, 1);
	branch(e, 1, T1, ZERO, (i32)((i64)loop - (i64)here(e)));
	extend(e, dst, T2, bits, true);
}

static void software_divide(struct rv_emitter *e, u32 dst, u32 a, u32 b, u8 bits, u8 op)
{
	bool sign = op == NODE_SDIV || op == NODE_SMOD;
	bool remainder = op == NODE_SMOD || op == NODE_UMOD;
	if (sign) {
		if (remainder)
			addimm(e, T5, a, 0);
		else
			rtype(e, 0x33, 4, 0, T5, a, b);
		addimm(e, T0, a, 0);
		addimm(e, T1, b, 0);
		branch(e, 5, T0, ZERO, 8);
		rtype(e, 0x33, 0, 0x20, T0, ZERO, T0);
		branch(e, 5, T1, ZERO, 8);
		rtype(e, 0x33, 0, 0x20, T1, ZERO, T1);
	} else {
		extend(e, T0, a, bits, false);
		extend(e, T1, b, bits, false);
	}
	/* Restoring division processes one numerator bit per iteration. */
	if (bits < 64)
		itype(e, 0x13, 1, T0, T0, 64 - bits);
	constant(e, T2, 0);
	constant(e, T3, 0);
	constant(e, T4, bits);
	u64 loop = here(e);
	itype(e, 0x13, 5, dst, T0, 63);
	itype(e, 0x13, 1, T0, T0, 1);
	itype(e, 0x13, 1, T3, T3, 1);
	rtype(e, 0x33, 6, 0, T3, T3, dst);
	itype(e, 0x13, 1, T2, T2, 1);
	branch(e, 6, T3, T1, 12);
	rtype(e, 0x33, 0, 0x20, T3, T3, T1);
	itype(e, 0x13, 6, T2, T2, 1);
	addimm(e, T4, T4, -1);
	branch(e, 1, T4, ZERO, (i32)((i64)loop - (i64)here(e)));
	u32 result = remainder ? T3 : T2;
	if (sign) {
		branch(e, 5, T5, ZERO, 8);
		rtype(e, 0x33, 0, 0x20, result, ZERO, result);
	}
	extend(e, dst, result, bits, true);
}

static void integer(struct rv_emitter *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u32 d = o[0].reg, a = o[1].reg, b = o[2].reg;
	u8 bits = (u8)o[3].imm, op = m->cc;
	u32 alu = bits == 32 ? 0x3b : 0x33, imm = bits == 32 ? 0x1b : 0x13;
	bool literal = o[2].kind == MO_IMM;
	i64 k = o[2].imm;
	switch (op) {
	case NODE_TRUNC: case NODE_SEXT: case NODE_ZEXT:
		extend(e, d, a, bits, op != NODE_ZEXT);
		return;
	case NODE_CTZ: case NODE_CLZ: case NODE_POPCNT: case NODE_BSWAP:
		bits_op(e, op, bits, d, a);
		return;
	case NODE_NEG:
		rtype(e, alu, 0, 0x20, d, ZERO, a);
		break;
	case NODE_NOT:
		itype(e, 0x13, 4, d, a, -1);
		break;
	case NODE_ADD: case NODE_SUB:
		if (literal && (op == NODE_ADD || fits12(-k)))
			itype(e, imm, 0, d, a, op == NODE_ADD ? k : -k);
		else {
			if (literal) {
				constant(e, T1, k);
				b = T1;
			}
			rtype(e, alu, 0, op == NODE_SUB ? 0x20 : 0, d, a, b);
		}
		break;
	case NODE_AND: case NODE_OR: case NODE_XOR: {
		u32 f3 = op == NODE_AND ? 7 : op == NODE_OR ? 6 : 4;
		if (literal)
			itype(e, 0x13, f3, d, a, k);
		else
			rtype(e, 0x33, f3, 0, d, a, b);
		break;
	}
	case NODE_SHL: case NODE_SHR: case NODE_SAR: {
		u32 f3 = op == NODE_SHL ? 1 : 5, f7 = op == NODE_SAR ? 0x20 : 0;
		if (bits < 32 && op == NODE_SHR) {
			extend(e, T0, a, bits, false);
			a = T0;
		}
		if (literal)
			itype(e, imm, f3, d, a, (f7 << 5) | ((u32)k & (bits == 32 ? 31 : 63)));
		else
			rtype(e, alu, f3, f7, d, a, b);
		break;
	}
	case NODE_MUL: case NODE_SDIV: case NODE_UDIV: case NODE_SMOD: case NODE_UMOD: {
		static const u8 f3[] = { 0, 4, 5, 6, 7 };
		if (literal) {
			constant(e, T1, k);
			b = T1;
		}
		if (!(e->g->riscv_features & RV_M)) {
			if (op == NODE_MUL)
				software_multiply(e, d, a, b, bits);
			else
				software_divide(e, d, a, b, bits, op);
			return;
		}
		if (bits < 32 && (op == NODE_UDIV || op == NODE_UMOD)) {
			extend(e, T0, a, bits, false);
			extend(e, T1, b, bits, false);
			a = T0;
			b = T1;
		}
		rtype(e, alu, f3[op - NODE_MUL], 1, d, a, b);
		break;
	}
	case NODE_EQ: case NODE_NE:
		if (literal)
			itype(e, 0x13, 4, d, a, k);
		else
			rtype(e, 0x33, 4, 0, d, a, b);
		if (op == NODE_EQ)
			itype(e, 0x13, 3, d, d, 1);
		else
			rtype(e, 0x33, 3, 0, d, ZERO, d);
		return;
	case NODE_SLT: case NODE_SLE: case NODE_ULT: case NODE_ULE: {
		/* The canonical sign extension is monotonic for unsigned ordering too. */
		if (literal) {
			constant(e, T1, k);
			b = T1;
		}
		bool equal = op == NODE_SLE || op == NODE_ULE;
		rtype(e, 0x33, op == NODE_ULT || op == NODE_ULE ? 3 : 2, 0, d, equal ? b : a, equal ? a : b);
		if (equal)
			itype(e, 0x13, 4, d, d, 1);
		return;
	}
	default:
		abort();
	}
	if (bits < 32)
		extend(e, d, d, bits, true);
}

/* LP64 passes FP bit patterns in integer registers. Keep those bit patterns
 * in SSA and use caller-saved f0/f1 only inside the instruction expansion. */
static void floating(struct rv_emitter *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u8 op = m->cc, from = (u8)o[3].imm, to = (u8)o[4].imm;
	u32 dst = o[0].reg, a = o[1].reg, b = o[2].reg;
	u32 fmt = from == 64, to_fmt = to == 64;
	if (op == NODE_SITOFP || op == NODE_UITOFP) {
		bool uns = op == NODE_UITOFP;
		if (uns && from < 32) {
			extend(e, T0, a, from, false);
			a = T0;
		}
		rtype(e, 0x53, 7, 0x68 + to_fmt, 0, a, (from == 64 ? 2 : 0) + uns);
		rtype(e, 0x53, 0, 0x70 + to_fmt, dst, 0, 0);
		return;
	}
	rtype(e, 0x53, 0, 0x78 + fmt, 0, a, 0);
	if (op == NODE_FPTOSI || op == NODE_FPTOUI) {
		rtype(e, 0x53, 1, 0x60 + fmt, dst, 0, (to == 64 ? 2 : 0) + (op == NODE_FPTOUI));
		if (to < 32)
			extend(e, dst, dst, to, true);
		return;
	}
	if (b)
		rtype(e, 0x53, 0, 0x78 + fmt, 1, b, 0);
	switch (op) {
	case NODE_FEQ: case NODE_FNE: case NODE_FLT: case NODE_FLE:
		rtype(e, 0x53, op == NODE_FLT ? 1 : op == NODE_FLE ? 0 : 2, 0x50 + fmt, dst, 0, 1);
		if (op == NODE_FNE)
			itype(e, 0x13, 4, dst, dst, 1);
		return;
	case NODE_FNEG:
		rtype(e, 0x53, 1, 0x10 + fmt, 0, 0, 0);
		break;
	case NODE_FSQRT:
		rtype(e, 0x53, 7, 0x2c + fmt, 0, 0, 0);
		break;
	case NODE_FPEXT: case NODE_FPTRUNC:
		rtype(e, 0x53, 7, 0x20 + to_fmt, 0, 0, fmt);
		break;
	default:
		rtype(e, 0x53, 7, (op - NODE_FADD) * 4 + fmt, 0, 0, 1);
		break;
	}
	rtype(e, 0x53, 0, 0x70 + to_fmt, dst, 0, 0);
}

static void address(struct rv_emitter *e, u32 dst, u32 sym, bool tls)
{
	struct obj *obj = e->g->obj;
	u64 at = here(e);
	if (tls) {
		word(e, dst << 7 | 0x37); /* lui %tprel_hi */
		rtype(e, 0x33, 0, 0, dst, dst, TP);
		itype(e, 0x13, 0, dst, dst, 0); /* addi %tprel_lo */
		obj_reloc(obj, e->g->text, at, sym, 29 /* R_RISCV_TPREL_HI20 */, 0);
		obj_reloc(obj, e->g->text, at + 4, sym, 32 /* R_RISCV_TPREL_ADD */, 0);
		obj_reloc(obj, e->g->text, at + 8, sym, 30 /* R_RISCV_TPREL_LO12_I */, 0);
		return;
	}
	char name[48];
	int len = snprintf(name, sizeof(name), ".Lrv.%u.%" PRIu64, e->g->text, at);
	u32 label = obj_symbol(obj, name, (u32)len);
	obj_define(obj, label, e->g->text, at, 0, OBJ_LOCAL, OBJ_NOTYPE);
	word(e, dst << 7 | 0x17); /* auipc */
	itype(e, 0x13, 0, dst, dst, 0);
	obj_reloc(obj, e->g->text, at, sym, 23 /* R_RISCV_PCREL_HI20 */, 0);
	obj_reloc(obj, e->g->text, at + 4, label, 24 /* R_RISCV_PCREL_LO12_I */, 0);
}

static void fixup(struct rv_emitter *e, u32 block, bool table, u64 base)
{
	if (e->nfixups == e->capfixups) {
		e->capfixups = e->capfixups ? e->capfixups * 2 : 16;
		e->fixups = xrealloc(e->fixups, e->capfixups * sizeof(*e->fixups));
	}
	e->fixups[e->nfixups++] = (struct fixup) { here(e), block, table, base };
}

static void long_jump(struct rv_emitter *e, u32 dst)
{
	fixup(e, dst, false, here(e));
	word(e, T0 << 7 | 0x17);
	itype(e, 0x67, 0, ZERO, T0, 0);
}

static void copy_bytes(struct rv_emitter *e, u32 dst, u32 src, u32 count)
{
	if (!count)
		return;
	if (count <= 8) {
		for (u32 i = 0; i < count; i++) {
			if (src)
				itype(e, 0x03, 4, T2, src, i);
			stype(e, 0, src ? T2 : ZERO, dst, i);
		}
		return;
	}
	addimm(e, T0, dst, 0);
	if (src)
		addimm(e, T1, src, 0);
	constant(e, T2, count);
	u64 loop = here(e);
	if ((e->g->riscv_features & RV_V) && !e->g->general_regs_only && count >= 32) {
		itype(e, 0x57, 7, T3, T2, 0xc3); /* vsetvli t3,t2,e8,m8,ta,ma */
		if (src)
			word(e, 0x02030407);        /* vle8.v v8,(t1) */
		else
			word(e, 0x5e003457);        /* vmv.v.i v8,0 */
		word(e, 0x02028427);                /* vse8.v v8,(t0) */
		rtype(e, 0x33, 0, 0, T0, T0, T3);
		if (src)
			rtype(e, 0x33, 0, 0, T1, T1, T3);
		rtype(e, 0x33, 0, 0x20, T2, T2, T3);
		branch(e, 1, T2, ZERO, (i32)((i64)loop - (i64)here(e)));
		return;
	}
	/* Wide scalar accesses require aligned pointers on RV64I. Use a byte
	 * loop for the general case and a word loop for aligned objects. */
	u64 unaligned = 0, skip_fallback = 0;
	if (count >= 16) {
		rtype(e, 0x33, 6, 0, T3, dst, src);
		itype(e, 0x13, 7, T3, T3, 7);
		unaligned = here(e);
		word(e, 0);
		constant(e, T2, count / 8);
		u64 word_loop = here(e);
		if (src)
			itype(e, 0x03, 3, T3, T1, 0);
		stype(e, 3, src ? T3 : ZERO, T0, 0);
		if (src)
			addimm(e, T1, T1, 8);
		addimm(e, T0, T0, 8);
		addimm(e, T2, T2, -1);
		branch(e, 1, T2, ZERO, (i32)((i64)word_loop - (i64)here(e)));
		for (u32 i = 0; i < count % 8; i++) {
			if (src)
				itype(e, 0x03, 4, T3, T1, i);
			stype(e, 0, src ? T3 : ZERO, T0, i);
		}
		skip_fallback = here(e);
		word(e, 0);
	}
	u64 byte_loop = here(e);
	if (src)
		itype(e, 0x03, 4, T3, T1, 0);
	stype(e, 0, src ? T3 : ZERO, T0, 0);
	if (src)
		addimm(e, T1, T1, 1);
	addimm(e, T0, T0, 1);
	addimm(e, T2, T2, -1);
	branch(e, 1, T2, ZERO, (i32)((i64)byte_loop - (i64)here(e)));
	if (count >= 16) {
		patch(e, unaligned, branch_word(1, T3, ZERO, (i32)(byte_loop - unaligned)));
		patch(e, skip_fallback, branch_word(0, ZERO, ZERO, (i32)(here(e) - skip_fallback)));
	}
}

static void save_restore(struct rv_emitter *e, bool saving, u32 r, i32 offs)
{
	struct mop m = mem(saving ? SP : FP, (i64)offs + (saving ? e->frame : 0), 8);
	if (saving)
		store(e, &m, r, false);
	else
		load(e, r, &m, false);
}

static bool has_acquire(u32 order)
{
	return order == MO_CONSUME || order == MO_ACQUIRE || order == MO_ACQ_REL || order == MO_SEQ_CST;
}

static bool has_release(u32 order)
{
	return order == MO_RELEASE || order == MO_ACQ_REL || order == MO_SEQ_CST;
}

static void fence(struct rv_emitter *e, u32 before, u32 after)
{
	itype(e, 0x0f, 0, ZERO, ZERO, before << 4 | after);
}

static void amo(struct rv_emitter *e, u32 op, u32 width, u32 ordering, u32 dst, u32 addr, u32 src)
{
	rtype(e, 0x2f, width == 8 ? 3 : 2, op << 2 | ordering, dst, addr, src);
}

/* Keep LR/SC loops within the constrained-loop rules. Setup, including the
 * expected value load and the mask for subword RMWs, is outside the loop. */
static void atomic_lrsc(struct rv_emitter *e, u8 op, u32 size, u32 order, u32 failure,
			u32 dst, u32 addr, u32 src, u32 expected)
{
	bool subword = size < 4, cas = op == AT_CAS;
	u32 acquire = has_acquire(order) || (cas && has_acquire(failure));
	u32 release = has_release(order);
	u32 lr = acquire * 2 + (order == MO_SEQ_CST);
	if (cas)
		itype(e, 0x03, size == 1 ? 4 : size == 2 ? 5 : size == 4 ? 2 : 3, T5, expected, 0);
	if (subword) {
		itype(e, 0x13, 7, T0, addr, -4);
		itype(e, 0x13, 7, T1, addr, 3);
		itype(e, 0x13, 1, T1, T1, 3);
		constant(e, T2, size == 1 ? 255 : 65535);
		rtype(e, 0x33, 1, 0, T2, T2, T1);
	} else {
		addimm(e, T0, addr, 0);
	}
	u64 retry = here(e);
	amo(e, 2, subword ? 4 : size, lr, subword ? T3 : dst, T0, ZERO);
	if (subword) {
		rtype(e, 0x33, 5, 0, dst, T3, T1);
		extend(e, dst, dst, size * 8, false);
	}
	u64 failed = 0;
	if (cas) {
		failed = here(e);
		word(e, 0);
	}
	u32 desired = subword ? T4 : T2;
	if (cas || op == AT_EXCHANGE) {
		addimm(e, desired, src, 0);
	} else {
		u32 f3 = op == AT_ADD || op == AT_SUB ? 0 : op == AT_OR ? 6 : op == AT_XOR ? 4 : 7;
		rtype(e, 0x33, f3, op == AT_SUB ? 0x20 : 0, desired, dst, src);
		if (op == AT_NAND)
			itype(e, 0x13, 4, desired, desired, -1);
	}
	if (subword) {
		rtype(e, 0x33, 1, 0, T4, T4, T1);
		rtype(e, 0x33, 7, 0, T4, T4, T2);
		itype(e, 0x13, 4, T6, T2, -1);
		rtype(e, 0x33, 7, 0, T3, T3, T6);
		rtype(e, 0x33, 6, 0, T4, T4, T3);
	}
	amo(e, 3, subword ? 4 : size, release, T3, T0, desired);
	branch(e, 1, T3, ZERO, (i32)((i64)retry - (i64)here(e)));
	if (cas) {
		constant(e, dst, 1);
		branch(e, 0, ZERO, ZERO, 12);
		patch(e, failed, branch_word(1, dst, T5, (i32)(here(e) - failed)));
		stype(e, size == 8 ? 3 : size / 2, dst, expected, 0);
		constant(e, dst, 0);
	} else if (subword) {
		extend(e, dst, dst, size * 8, true);
	}
}

static void encode_atomic(struct rv_emitter *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u32 desc = (u32)o[4].imm, size = (u8)(desc >> 8), order = (u8)(desc >> 16), failure = desc >> 24;
	u32 op = m->cc, dst = o[0].reg, addr = o[1].reg, src = o[2].reg;
	/* RISC-V FENCE masks use bit 1 for reads and bit 0 for writes. */
	if (op == AT_SIGNAL_FENCE)
		return;
	if (op == AT_FENCE) {
		if (order != MO_RELAXED)
			fence(e, has_release(order) ? 3 : 2, has_acquire(order) ? 3 : 1);
		return;
	}
	if (op == AT_LOAD) {
		if (order == MO_SEQ_CST)
			fence(e, 3, 3);
		struct mop ptr = mem(addr, 0, (u8)size);
		load(e, dst, &ptr, false);
		if (has_acquire(order))
			fence(e, 2, 3);
		return;
	}
	if (op == AT_STORE) {
		if (has_release(order))
			fence(e, 3, order == MO_SEQ_CST ? 3 : 1);
		struct mop ptr = mem(addr, 0, (u8)size);
		store(e, &ptr, src, false);
		if (order == MO_SEQ_CST)
			fence(e, 3, 3);
		return;
	}
	if (size < 4 || op == AT_CAS || op == AT_NAND) {
		atomic_lrsc(e, (u8)op, size, order, failure, dst, addr, src, o[3].reg);
		return;
	}
	static const u8 operations[] = {
		[AT_EXCHANGE] = 1, [AT_ADD] = 0, [AT_SUB] = 0, [AT_AND] = 12, [AT_OR] = 8, [AT_XOR] = 4,
	};
	if (op == AT_SUB) {
		rtype(e, 0x33, 0, 0x20, T0, ZERO, src);
		src = T0;
	}
	u32 ordering = has_acquire(order) * 2 + has_release(order);
	amo(e, operations[op], size, ordering, dst, addr, src);
}

static void encode_kernel(struct rv_emitter *e, const struct minst *m)
{
	const struct mop *o = m->o;
	u32 rd = o[0].reg, rs = o[1].reg, csr = (u32)o[4].imm >> 8;
	switch (m->cc) {
	case K_RELAX:
		if (e->g->riscv_features & RV_ZIHINTPAUSE)
			fence(e, 1, 0);
		else
			itype(e, 0x13, 0, ZERO, ZERO, 0);
		break;
	case K_IO_FENCE:
		fence(e, 15, 15);
		break;
	case K_IRQ_SAVE:
		itype(e, 0x73, 7, rd, 2, 0x100); /* csrrci sstatus, SIE */
		break;
	case K_IRQ_RESTORE:
		itype(e, 0x13, 7, T0, rs, 2);
		branch(e, 0, T0, ZERO, 12);
		itype(e, 0x73, 6, ZERO, 2, 0x100);
		branch(e, 0, ZERO, ZERO, 8);
		itype(e, 0x73, 7, ZERO, 2, 0x100);
		break;
	case K_IRQ_DISABLE: case K_IRQ_ENABLE:
		itype(e, 0x73, m->cc == K_IRQ_ENABLE ? 6 : 7, ZERO, 2, 0x100);
		break;
	case K_WAIT:
		word(e, 0x10500073); /* wfi */
		break;
	case K_RV_READ_CSR:
		itype(e, 0x73, 2, rd, ZERO, csr);
		break;
	case K_RV_WRITE_CSR: case K_RV_SET_CSR: case K_RV_CLEAR_CSR:
		itype(e, 0x73, m->cc - K_RV_WRITE_CSR + 1, rd, rs, csr);
		break;
	case K_RV_SFENCE_VMA:
		rtype(e, 0x73, 0, 9, ZERO, rs, o[2].reg);
		break;
	case K_RV_FENCE_I:
		itype(e, 0x0f, 1, ZERO, ZERO, 0);
		break;
	default:
		abort();
	}
}

static void encode(struct rv_emitter *e, const struct minst *m, u32 next)
{
	const struct mop *o = m->o;
	switch (m->op) {
	case MOP_ASM:
		cg_emit_asm(e->g, m);
		break;
	case RV_ATOMIC:
		if (m->cc >= K_RELAX)
			encode_kernel(e, m);
		else
			encode_atomic(e, m);
		break;
	case RV_MOVE:
		if (o[0].kind == MO_MEM) {
			u32 src = o[1].reg;
			if (o[1].kind == MO_IMM) {
				constant(e, T0, o[1].imm);
				src = T0;
			}
			store(e, &o[0], src, false);
		} else if (o[1].kind == MO_MEM) {
			load(e, o[0].reg, &o[1], false);
		} else if (o[1].kind == MO_SYM) {
			address(e, o[0].reg, o[1].sym - 1, o[1].flags & OF_TLS);
		} else if (o[1].kind == MO_ADDR) {
			i64 off;
			u32 base = memory_base(e, &o[1], &off);
			addimm(e, o[0].reg, base, off);
		} else if (o[1].kind == MO_IMM) {
			constant(e, o[0].reg, o[1].imm);
		} else {
			addimm(e, o[0].reg, o[1].reg, 0);
		}
		break;
	case RV_SWAP:
		addimm(e, T0, o[0].reg, 0);
		addimm(e, o[0].reg, o[1].reg, 0);
		addimm(e, o[1].reg, T0, 0);
		break;
	case RV_SCALED_ADD:
		rtype(e, 0x33, m->cc * 2, 0x10, o[0].reg, o[1].reg, o[2].reg);
		break;
	case RV_FLOAT:
		floating(e, m);
		break;
	case RV_OP:
		integer(e, m);
		break;
	case RV_LOAD:
		load(e, o[0].reg, &o[1], m->cc != 0);
		break;
	case RV_STORE:
		store(e, &o[0], o[1].reg, m->cc != 0);
		break;
	case RV_COPY:
		copy_bytes(e, o[0].reg, o[1].reg, (u32)o[2].imm);
		break;
	case RV_CALL:
		if (o[0].kind == MO_SYM) {
			obj_reloc(e->g->obj, e->g->text, here(e), o[0].sym - 1, 19 /* R_RISCV_CALL_PLT */, 0);
			word(e, RA << 7 | 0x17);
			itype(e, 0x67, 0, RA, RA, 0);
		} else {
			itype(e, 0x67, 0, RA, o[0].reg, 0);
		}
		break;
	case RV_RET: {
		bool cfi = e->g->ir->debug && !e->g->ir->interrupt;
		if (e->frame) {
			if (cfi)
				cg_cfi(e->g, here(e), CFI_REMEMBER, 0, 0);
			for (u32 r = 0; r < 32; r++) {
				if (!e->saved[r])
					continue;
				save_restore(e, false, r, e->saved[r]);
				if (cfi)
					cg_cfi(e->g, here(e), CFI_RESTORE, (u8)r, 0);
			}
			if (e->has_call) {
				save_restore(e, false, RA, e->ra_off);
				if (cfi)
					cg_cfi(e->g, here(e), CFI_RESTORE, RA, 0);
			}
			addimm(e, SP, FP, 0);
			if (cfi)
				cg_cfi(e->g, here(e), CFI_CFA, SP, 0);
			save_restore(e, false, FP, e->fp_off);
			if (cfi)
				cg_cfi(e->g, here(e), CFI_RESTORE, FP, 0);
		}
		itype(e, 0x67, 0, ZERO, RA, 0);
		if (cfi && e->frame)
			cg_cfi(e->g, here(e), CFI_RESUME, 0, 0);
		break;
	}
	case RV_JUMP:
		if ((u32)o[0].imm != next)
			long_jump(e, (u32)o[0].imm);
		break;
	case RV_BRANCH: {
		u32 yes = (u32)o[1].imm, no = (u32)o[2].imm;
		if (yes == no) {
			if (yes != next)
				long_jump(e, yes);
		} else if (yes == next) {
			branch(e, 1, o[0].reg, ZERO, 12);
			long_jump(e, no);
		} else {
			branch(e, 0, o[0].reg, ZERO, 12);
			long_jump(e, yes);
			if (no != next)
				long_jump(e, no);
		}
		break;
	}
	case RV_SWITCH: {
		u64 table = here(e) + 28;
		word(e, T0 << 7 | 0x17);
		addimm(e, T0, T0, 28);
		itype(e, 0x13, 1, T1, o[0].reg, 2);
		rtype(e, 0x33, 0, 0, T1, T0, T1);
		itype(e, 0x03, 2, T1, T1, 0);
		rtype(e, 0x33, 0, 0, T1, T1, T0);
		itype(e, 0x67, 0, ZERO, T1, 0);
		for (u32 i = 1; i < m->nops; i++) {
			fixup(e, (u32)o[i].imm, true, table);
			word(e, 0);
		}
		break;
	}
	case RV_TRAP:
		word(e, 0); /* illegal instruction */
		break;
	case RV_ADJSP:
		addimm(e, SP, SP, o[0].imm);
		break;
	case RV_SETSP:
		addimm(e, SP, o[0].reg, 0);
		break;
	case RV_ALLOCA: {
		u32 align = o[2].imm > 16 ? (u32)o[2].imm : 16;
		rtype(e, 0x33, 0, 0x20, SP, SP, o[1].reg);
		align_down(e, SP, align);
		addimm(e, o[0].reg, SP, 0);
		break;
	}
	default:
		abort();
	}
}

static u32 aligned(u32 n, u32 a)
{
	return (n + a - 1) & ~(a - 1);
}

/* The trap vector must enter with a valid kernel stack. Save all
 * caller-saved registers and invoke the body using the ordinary LP64 ABI. */
static void interrupt_entry(struct rv_emitter *e, u8 mode)
{
	static const u32 saved[] = { RA, T0, T1, T2, T3, T4, T5, T6,
				     A0, A1, A2, A3, A4, A5, A6, A7 };
	enum { NSAVED = sizeof(saved) / sizeof(saved[0]), SAVE_BYTES = NSAVED * 8 };
	addimm(e, SP, SP, -SAVE_BYTES);
	for (u32 i = 0; i < NSAVED; i++)
		stype(e, 3, saved[i], SP, i * 8);
	u64 call = here(e);
	word(e, 0);
	for (u32 i = 0; i < NSAVED; i++)
		itype(e, 0x03, 3, saved[i], SP, i * 8);
	addimm(e, SP, SP, SAVE_BYTES);
	word(e, mode == IRQ_RV_SUPERVISOR ? 0x10200073 : 0x30200073); /* sret / mret */
	/* The displacement is positive and fits the low J-immediate field. */
	u32 disp = (u32)(here(e) - call);
	patch(e, call, disp << 20 | RA << 7 | 0x6f);
}

static void emit_function(struct cg *g, u32 sym)
{
	struct rv_sel *s = g->target_state;
	struct rv_emitter e = { .g = g, .has_call = s->has_call, .fp_off = -8, .ra_off = -16 };
	u64 start = obj_append(g->obj, g->text, NULL, 0, 16);
	bool cfi = g->ir->debug && !g->ir->interrupt;
	if (g->ir->interrupt)
		interrupt_entry(&e, g->ir->interrupt);
	if (s->needs_frame || s->has_call || g->nslots || g->used_callee_saved || g->frame_pointer) {
		u32 area = s->saves_varargs ? (8 - s->named_regs) * 8 : 0;
		e.fp_off -= (i32)area;
		e.ra_off -= (i32)area;
		u32 size = area + (s->has_call ? 16 : 8);
		for (u32 r = 0; r < 32; r++) {
			if (!(g->used_callee_saved & CALLEE & BIT(r)))
				continue;
			size += 8;
			e.saved[r] = -(i32)size;
		}
		for (u32 i = 0; i < g->nslots; i++) {
			struct fslot *slot = &g->slots[i];
			if (slot->align > 16) {
				size += slot->size;
				slot->offset = -(i32)size;
				size += slot->align - 1;
			} else {
				size = aligned(size + slot->size, slot->align);
				slot->offset = -(i32)size;
			}
		}
		e.frame = aligned(size, 16);
		addimm(&e, SP, SP, -(i64)e.frame);
		if (cfi)
			cg_cfi(g, here(&e), CFI_CFA, SP, (i32)e.frame);
		save_restore(&e, true, FP, e.fp_off);
		if (cfi)
			cg_cfi(g, here(&e), CFI_SAVE, FP, e.fp_off);
		if (e.has_call) {
			save_restore(&e, true, RA, e.ra_off);
			if (cfi)
				cg_cfi(g, here(&e), CFI_SAVE, RA, e.ra_off);
		}
		for (u32 r = 0; r < 32; r++) {
			if (!e.saved[r])
				continue;
			save_restore(&e, true, r, e.saved[r]);
			if (cfi)
				cg_cfi(g, here(&e), CFI_SAVE, (u8)r, e.saved[r]);
		}
		addimm(&e, FP, SP, e.frame);
		if (cfi)
			cg_cfi(g, here(&e), CFI_CFA, FP, 0);
		if (s->saves_varargs) {
			for (u32 i = s->named_regs; i < 8; i++) {
				struct mop out = mem(FP, -(i64)(8 - i) * 8, 8);
				store(&e, &out, A0 + i, false);
			}
		}
	}
	for (u32 i = 0; i < g->norder; i++) {
		struct mblock *b = &g->blocks[g->order[i]];
		u32 next = i + 1 < g->norder ? g->order[i + 1] : UINT32_MAX;
		b->offset = here(&e);
		for (u32 j = 0; j < b->ninsts; j++) {
			if (g->ir->debug)
				cg_debug_pc(g, here(&e), b->insts[j].loc);
			encode(&e, &b->insts[j], next);
		}
	}
	for (u32 i = 0; i < e.nfixups; i++) {
		const struct fixup *f = &e.fixups[i];
		i64 diff = (i64)g->blocks[f->block].offset - (i64)f->base;
		if (f->table) {
			patch(&e, f->at, (u32)diff);
		} else if (diff >= -(1 << 20) && diff < (1 << 20)) {
			u32 n = (u32)diff;
			patch(&e, f->at, (n & 0x100000) << 11 | (n & 0x7fe) << 20 |
				(n & 0x800) << 9 | (n & 0xff000) | 0x6f);
			patch(&e, f->at + 4, 0x13); /* padding */
		} else {
			i32 lo = low12((u64)diff);
			patch(&e, f->at, ((u32)diff - (u32)lo) | T0 << 7 | 0x17);
			patch(&e, f->at + 4, iword(0x67, 0, ZERO, T0, lo));
		}
	}
	free(e.fixups);
	obj_define(g->obj, sym, g->text, start, here(&e) - start, g->obj->syms[sym].bind, OBJ_FUNC);
}

const struct target target_riscv64 = {
	.name = "riscv64",
	.elf_machine = 243, /* EM_RISCV */
	.abs64_reloc = 2, /* R_RISCV_64 */
	.nregs = 32,
	.reg_names = registers,
	.allocatable = { [RC_INT] = CALLER | CALLEE },
	.caller_saved = CALLER,
	.isel = isel,
	.emit = emit_function,
	.move = rv_move,
	.swap = rv_swap,
	.jump = jump,
	.rematerializable = remat,
	.op_name = rv_name,
};
