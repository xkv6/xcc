#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "diag.h"
#include "inlineasm.h"
#include "mem.h"
#include "riscv.h"

extern char **environ;

#define REG_BIT(r) (UINT64_C(1) << (r))

static const char *const x86_regs[][4] = {
	{ "", "", "", "" },
	{ "al", "ax", "eax", "rax" }, { "cl", "cx", "ecx", "rcx" },
	{ "dl", "dx", "edx", "rdx" }, { "bl", "bx", "ebx", "rbx" },
	{ "spl", "sp", "esp", "rsp" }, { "bpl", "bp", "ebp", "rbp" },
	{ "sil", "si", "esi", "rsi" }, { "dil", "di", "edi", "rdi" },
	{ "r8b", "r8w", "r8d", "r8" }, { "r9b", "r9w", "r9d", "r9" },
	{ "r10b", "r10w", "r10d", "r10" }, { "r11b", "r11w", "r11d", "r11" },
	{ "r12b", "r12w", "r12d", "r12" }, { "r13b", "r13w", "r13d", "r13" },
	{ "r14b", "r14w", "r14d", "r14" }, { "r15b", "r15w", "r15d", "r15" },
};

static bool asm_error(struct cg *g, const struct ir_asm *as, const char *msg)
{
	diag_error(g->diag, as->offset, 3, "%s", msg);
	g->failed = true;
	return false;
}

static u32 reg_number(struct cg *g, const char *name)
{
	if (*name == '%')
		name++;
	for (u32 r = 1; r <= g->t->nregs && r < 64; r++) {
		if (g->t == &target_riscv64 && r == 32)
			break;
		if (!strcmp(name, g->t->reg_names[r]))
			return r;
	}
	if (g->t == &target_x86_64) {
		for (u32 r = 1; r < sizeof(x86_regs) / sizeof(x86_regs[0]); r++)
			for (u32 i = 0; i < 4; i++)
				if (!strcmp(name, x86_regs[r][i]))
					return r;
		if (strlen(name) == 2 && name[1] == 'h') {
			static const char high[] = "acdb";
			const char *r = strchr(high, name[0]);
			if (r)
				return (u32)(r - high) + 1;
		}
	} else if (*name == 'x') {
		char *end;
		unsigned long r = strtoul(name + 1, &end, 10);
		if (!*end && r < 32)
			return (u32)r;
	}
	return 0;
}

static u32 fixed_choice(char constraint)
{
	switch (constraint) {
	case 'a': return 1;
	case 'b': return 4;
	case 'c': return 2;
	case 'd': return 3;
	case 'S': return 7;
	case 'D': return 8;
	default: return 0;
	}
}

static u32 fixed(struct cg *g, u32 phys)
{
	u32 r = cg_vreg(g, RC_INT, 8);
	cg_v(g, r)->allowed = REG_BIT(phys);
	cg_v(g, r)->no_spill = true;
	return r;
}

struct mop cg_asm_constant(struct cg *g, ir_ref arg)
{
	u32 id;
	i64 offset;
	if (!ir_address_constant(g->ir, arg, &id, &offset))
		return mimm(ir_node(g->ir, arg)->u.value, 8);
	const struct ir_symbol *s = &g->ir->symbols[id];
	u32 sym = obj_symbol(g->obj, s->name, s->length);
	return (struct mop) { .kind = MO_SYM, .sym = sym + 1, .imm = offset };
}

void cg_select_asm(struct cg *g, u32 block, const struct ir_asm *as,
		   const struct mop *inputs, const u32 *outputs, u32 selector)
{
	u64 clobber = 0;
	for (u32 i = 0; i < as->nclobbers; i++) {
		const char *name = as->clobbers[i];
		if (!strcmp(name, "memory") || !strcmp(name, "cc"))
			continue;
		if (!strcmp(name, "redzone")) {
			g->asm_no_red_zone = true;
			continue;
		}
		u32 reg = reg_number(g, name);
		u64 allowed = g->t->allocatable[RC_INT];
		if (!g->general_regs_only)
			allowed |= g->t->allocatable[RC_FLOAT];
		if (g->t == &target_riscv64)
			allowed |= REG_BIT(1) | REG_BIT(5) | REG_BIT(6) | REG_BIT(7) | REG_BIT(28);
		if (!reg || !(allowed & REG_BIT(reg))) {
			char msg[160];
			snprintf(msg, sizeof(msg), "unsupported inline assembly clobber '%s'", name);
			asm_error(g, as, msg);
			return;
		}
		clobber |= REG_BIT(reg);
	}
	g->asm_clobbers |= clobber;
	u64 available = g->allocatable[RC_INT] & ~clobber;
	u32 phys[IR_ASM_MAX] = { 0 };
	for (u32 i = 0; i < as->nops; i++) {
		const struct ir_asm_operand *op = &as->operands[i];
		if (op->tie >= 0)
			continue;
		u32 choice = fixed_choice(op->constraint);
		if (choice) {
			if (!(available & REG_BIT(choice))) {
				asm_error(g, as, "conflicting fixed registers in inline assembly");
				return;
			}
			phys[i] = choice;
			available &= ~REG_BIT(choice);
		}
	}
	for (u32 i = 0; i < as->nops; i++) {
		const struct ir_asm_operand *op = &as->operands[i];
		if (op->tie >= 0 || phys[i] || op->constraint == 'i')
			continue;
		if (!available) {
			asm_error(g, as, "too many registers in inline assembly");
			return;
		}
		u32 r = 1;
		while (!(available & REG_BIT(r)))
			r++;
		phys[i] = r;
		available &= ~REG_BIT(r);
	}

	struct mop operands[2 * IR_ASM_MAX + 2] = { 0 };
	struct mop copies[2 * IR_ASM_MAX];
	u32 ncopies = 0, ni = as->nops + 2;
	operands[as->nops] = mimm(as - g->ir->asms, 4);
	if (as->nlabels) {
		if (!available) {
			asm_error(g, as, "no register available for asm goto");
			return;
		}
		u32 r = 1;
		while (!(available & REG_BIT(r)))
			r++;
		operands[as->nops + 1] = mreg(fixed(g, r), 4, OF_DEF);
	}
	for (u32 i = 0; i < as->nops; i++) {
		const struct ir_asm_operand *op = &as->operands[i];
		if (op->constraint == 'i') {
			operands[i] = inputs[i];
			continue;
		}
		u32 physical = op->tie >= 0 ? phys[(u32)op->tie] : phys[i];
		u32 src = 0;
		if (op->input) {
			src = fixed(g, physical);
			copies[ncopies++] = mreg(src, 8, OF_DEF);
			copies[ncopies++] = inputs[i];
			if (operands[i].kind == MO_NONE)
				operands[i] = mreg(src, op->size, OF_USE);
		}
		if (op->constraint == 'm') {
			operands[i] = (struct mop) { .kind = MO_MEM, .reg = src, .size = op->size };
		} else if (op->output) {
			operands[i] = mreg(fixed(g, physical), op->size, OF_DEF);
			if (src)
				operands[ni++] = mreg(src, op->size, OF_USE);
		}
	}
	if (ncopies) {
		struct minst *copy = cg_emit(g, block, MOP_PCOPY, (u16)ncopies);
		memcpy(copy->o, copies, ncopies * sizeof(*copies));
	}
	struct minst *m = cg_emit(g, block, MOP_ASM, (u16)ni);
	m->cc = as->nops;
	m->clobbers = clobber;
	memcpy(m->o, operands, ni * sizeof(*operands));
	for (u32 i = 0; i < as->nops; i++) {
		if (!outputs[i])
			continue;
		u8 size = as->operands[i].size;
		struct minst *move = cg_emit(g, block, MOP_COPY, 2);
		move->o[0] = mreg(outputs[i], size, OF_DEF);
		move->o[1] = mreg(operands[i].reg, size, OF_USE);
	}
	if (selector) {
		struct minst *move = cg_emit(g, block, MOP_COPY, 2);
		move->o[0] = mreg(selector, 4, OF_DEF);
		move->o[1] = mreg(operands[as->nops + 1].reg, 4, OF_USE);
	}
}

static bool render_operand(FILE *out, struct cg *g, struct mop op, char mod)
{
	bool x86 = g->t == &target_x86_64;
	if (op.kind == MO_SYM) {
		if (mod && mod != 'c' && (!x86 || mod != 'P'))
			return false;
		if (x86 && !mod)
			fputc('$', out);
		fputs(g->obj->syms[op.sym - 1].name, out);
		if (op.imm)
			fprintf(out, "%+" PRId64, op.imm);
		return true;
	}
	if (op.kind == MO_IMM) {
		if (mod == 'z' && !x86 && !op.imm) {
			fputs("zero", out);
			return true;
		}
		if (mod && mod != 'c' && mod != 'n')
			return false;
		if (x86 && mod != 'c' && mod != 'n')
			fputc('$', out);
		if (mod == 'n')
			fprintf(out, "%" PRId64, (i64)(0 - (u64)op.imm));
		else
			fprintf(out, "%" PRId64, op.imm);
		return true;
	}
	if (!op.reg || (op.kind != MO_MEM && op.kind != MO_REG))
		return false;
	if (!x86) {
		if (mod)
			return false;
		if (op.kind == MO_MEM)
			fprintf(out, "0(%s)", g->t->reg_names[op.reg]);
		else
			fputs(g->t->reg_names[op.reg], out);
		return true;
	}
	if (op.reg >= sizeof(x86_regs) / sizeof(x86_regs[0]))
		return false;
	if (op.kind == MO_MEM) {
		if (mod)
			return false;
		fprintf(out, "(%%%s)", x86_regs[op.reg][3]);
		return true;
	}
	if (mod == 'h') {
		if (op.reg > 4)
			return false;
		fprintf(out, "%%%ch", " acdb"[op.reg]);
		return true;
	}
	u32 width = op.size == 1 ? 0 : op.size == 2 ? 1 : op.size == 4 ? 2 : 3;
	switch (mod) {
	case 'b': width = 0; break;
	case 'w': width = 1; break;
	case 'k': width = 2; break;
	case 'q': width = 3; break;
	case 0: break;
	default: return false;
	}
	fprintf(out, "%%%s", x86_regs[op.reg][width]);
	return true;
}

/* A fragment can branch to these local labels. Each exit puts its edge
 * number in a private output register for dispatch through the C CFG. */
static void render_exits(FILE *out, struct cg *g, const struct ir_asm *as, const struct minst *m, u32 site)
{
	bool x86 = g->t == &target_x86_64;
	u32 reg = m->o[as->nops + 1].reg;
	for (u32 i = 0; i <= as->nlabels; i++) {
		if (i)
			fprintf(out, "\n.Lxcc_exit_%u_%u:", site, i - 1);
		if (x86)
			fprintf(out, "\n\tmovl $%u, %%%s", i, x86_regs[reg][2]);
		else
			fprintf(out, "\n\tli %s, %u", g->t->reg_names[reg], i);
		if (i < as->nlabels)
			fprintf(out, "\n\t%s .Lxcc_done_%u", x86 ? "jmp" : "j", site);
	}
	fprintf(out, "\n.Lxcc_done_%u:\n", site);
}

static bool render(FILE *out, struct cg *g, const struct ir_asm *as, const struct minst *m, u32 site)
{
	if (!as->extended) {
		fputs(as->text, out);
		return true;
	}
	u32 first_label = as->nops;
	for (u32 i = 0; i < as->nops; i++) {
		const struct ir_asm_operand *op = &as->operands[i];
		first_label += op->read_write;
	}
	for (const char *p = as->text; *p; p++) {
		if (*p != '%') {
			fputc(*p, out);
			continue;
		}
		p++;
		if (*p == '%') {
			fputc('%', out);
			continue;
		}
		if (*p == '=') {
			fprintf(out, "%u", site);
			continue;
		}
		char mod = 0;
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))
			mod = *p++;
		bool label = mod == 'l' && as->nlabels;
		u32 count = label ? as->nlabels : as->nops;
		u32 index = count;
		if (*p == '[') {
			const char *end = strchr(p + 1, ']');
			if (end) {
				size_t n = (size_t)(end - p - 1);
				for (u32 i = 0; i < count; i++) {
					const char *name = label ? as->labels[i] : as->operands[i].name;
					if (name && strlen(name) == n && !memcmp(p + 1, name, n))
						index = i;
				}
				p = end;
			}
		} else if (*p >= '0' && *p <= '9') {
			char *end;
			unsigned long n = strtoul(p, &end, 10);
			if (label && n >= first_label && n - first_label < count)
				index = (u32)(n - first_label);
			else if (!label && n < count)
				index = (u32)n;
			p = end - 1;
		}
		if (index >= count)
			return asm_error(g, as, "invalid inline assembly operand reference or modifier");
		if (label)
			fprintf(out, ".Lxcc_exit_%u_%u", site, index);
		else if (!render_operand(out, g, m->o[index], mod))
			return asm_error(g, as, "invalid inline assembly operand reference or modifier");
	}
	if (as->nlabels)
		render_exits(out, g, as, m, site);
	return true;
}

struct asm_fragment {
	struct asm_fragment *next;
	char *text;
	u8 *elf;
	size_t size;
};

static bool assemble(struct cg *g, const struct ir_asm *as, struct asm_fragment *f)
{
	const char *tmp = getenv("TMPDIR");
	if (!tmp || !*tmp)
		tmp = "/tmp";
	size_t length = strlen(tmp) + sizeof("/xcc-asm-XXXXXX");
	char *directory = xmalloc(length);
	snprintf(directory, length, "%s/xcc-asm-XXXXXX", tmp);
	if (!mkdtemp(directory)) {
		free(directory);
		return asm_error(g, as, "cannot create inline assembly temporary directory");
	}
	size_t path_size = length + sizeof("/output.o");
	char *paths = xmalloc(3 * path_size);
	char *source = paths, *object = source + path_size, *errors = object + path_size;
	snprintf(source, path_size, "%s/input.s", directory);
	snprintf(object, path_size, "%s/output.o", directory);
	snprintf(errors, path_size, "%s/errors", directory);
	FILE *stream = fopen(source, "w");
	bool ok = false;
	const char *failure = "could not prepare inline assembly";
	if (!stream)
		goto done;
	const bool rv = g->t == &target_riscv64;
	fputs(".text\n", stream);
	if (rv)
		fputs(".option norelax\n", stream);
	fputs(f->text, stream);
	fputc('\n', stream);
	if (fclose(stream))
		goto done;
	char march[RV_ARCH_BUFFER];
	char *argv[12] = { "clang", rv ? "--target=riscv64-none-elf" : "--target=x86_64-linux-gnu" };
	u32 n = 2;
	if (rv) {
		riscv_arch_option(march, g->riscv_features);
		argv[n++] = march;
		argv[n++] = "-mabi=lp64";
	}
	argv[n++] = "-c";
	argv[n++] = source;
	argv[n++] = "-o";
	argv[n++] = object;
	argv[n] = NULL;
	posix_spawn_file_actions_t actions;
	if (posix_spawn_file_actions_init(&actions))
		goto done;
	/* Capture diagnostics in a file, including when xcc builds in parallel. */
	int err = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, errors, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	pid_t pid;
	if (!err)
		err = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&actions);
	failure = err == ENOENT ? "inline assembly requires clang on PATH" : "could not start the inline assembler";
	if (err)
		goto done;
	int status = 0;
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			goto done;
	failure = "Clang rejected the inline assembly";
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		goto done;
	failure = "could not read the assembled ELF fragment";
	stream = fopen(object, "rb");
	if (!stream)
		goto done;
	if (!fseek(stream, 0, SEEK_END)) {
		long size = ftell(stream);
		if (size > 0 && !fseek(stream, 0, SEEK_SET)) {
			f->elf = xmalloc((size_t)size);
			f->size = (size_t)size;
			ok = fread(f->elf, 1, f->size, stream) == f->size;
		}
	}
	fclose(stream);
done:
	if (!ok) {
		asm_error(g, as, failure);
		stream = fopen(errors, "r");
		if (stream) {
			char buf[512];
			while (fgets(buf, sizeof(buf), stream))
				fputs(buf, g->diag->out ? g->diag->out : stderr);
			fclose(stream);
		}
	}
	unlink(errors);
	unlink(object);
	unlink(source);
	rmdir(directory);
	free(paths);
	free(directory);
	return ok;
}

static u64 read_le(const u8 *p, u32 n)
{
	u64 v = 0;
	for (u32 i = 0; i < n; i++)
		v |= (u64)p[i] << (i * 8);
	return v;
}

static bool fits(const struct asm_fragment *f, u64 off, u64 size)
{
	return off <= f->size && size <= f->size - off;
}

static const u8 *section_data(const struct asm_fragment *f, const u8 *section)
{
	u64 off = read_le(section + 24, 8), size = read_le(section + 32, 8);
	return fits(f, off, size) ? f->elf + off : NULL;
}

static const char *string_at(const u8 *table, u64 size, u64 offset)
{
	return table && offset < size && memchr(table + offset, 0, size - offset)
		? (const char *)table + offset : NULL;
}

static bool import(struct cg *g, const struct ir_asm *as, const struct asm_fragment *f, u32 site)
{
	const u8 *file = f->elf;
	if (!fits(f, 0, 64) || memcmp(file, "\177ELF\2\1", 6) || read_le(file + 18, 2) != g->t->elf_machine)
		return asm_error(g, as, "invalid ELF object from inline assembler");
	u64 shoff = read_le(file + 40, 8);
	u32 count = (u32)read_le(file + 60, 2), names = (u32)read_le(file + 62, 2);
	if (read_le(file + 58, 2) != 64 || names >= count || !fits(f, shoff, (u64)count * 64))
		return asm_error(g, as, "invalid ELF section table from inline assembler");
	const u8 *sections = file + shoff, *shnames = sections + 64 * names;
	const u8 *strings = section_data(f, shnames);
	u64 names_size = read_le(shnames + 32, 8);
	u32 text = 0;
	for (u32 i = 1; i < count; i++) {
		const u8 *sh = sections + 64 * i;
		const char *name = string_at(strings, names_size, read_le(sh, 4));
		if (name && !strcmp(name, ".text"))
			text = i;
		else if ((read_le(sh + 8, 8) & OBJ_ALLOC) && read_le(sh + 32, 8))
			return asm_error(g, as, "inline assembly may only emit code into .text");
	}
	if (!text)
		return asm_error(g, as, "inline assembler emitted no .text section");
	const u8 *code = sections + 64 * text, *bytes = section_data(f, code);
	u64 size = read_le(code + 32, 8), align = read_le(code + 48, 8);
	bool rv = g->t == &target_riscv64;
	u32 step = rv ? (g->riscv_features & RV_C ? 2 : 4) : 1;
	if (!bytes || align > 4096 || (align & (align - 1)) || size % step)
		return asm_error(g, as, "unsupported inline assembly size or alignment");
	struct obj *o = g->obj;
	if (rv)
		o->elf_flags |= (u32)read_le(file + 48, 4) & 1; /* EF_RISCV_RVC */
	u64 at = o->sec[g->text].size;
	if (align > o->sec[g->text].align)
		o->sec[g->text].align = (u32)align;
	while (align && at % align) {
		const u8 nop[] = { 0x90 }, cnop[] = { 1, 0 }, rnop[] = { 0x13, 0, 0, 0 };
		obj_append(o, g->text, rv ? step == 2 ? cnop : rnop : nop, step, 1);
		at += step;
	}
	obj_append(o, g->text, bytes, size, 1);
	for (u32 i = 1; i < count; i++) {
		const u8 *sh = sections + 64 * i;
		if (read_le(sh + 4, 4) != 4 || read_le(sh + 44, 4) != text)
			continue;
		u32 symtab = (u32)read_le(sh + 40, 4);
		const u8 *rs = section_data(f, sh);
		if (!rs || symtab >= count || read_le(sh + 56, 8) != 24)
			return asm_error(g, as, "invalid inline assembly relocations");
		const u8 *sy = sections + 64 * symtab, *symbols = section_data(f, sy);
		u32 st = (u32)read_le(sy + 40, 4);
		if (!symbols || st >= count || read_le(sy + 56, 8) != 24)
			return asm_error(g, as, "invalid inline assembly symbol table");
		const u8 *names_sh = sections + 64 * st, *names_data = section_data(f, names_sh);
		u64 nsym = read_le(sy + 32, 8) / 24;
		for (u64 r = 0; r < read_le(sh + 32, 8) / 24; r++) {
			const u8 *rel = rs + 24 * r;
			u64 offset = read_le(rel, 8), info = read_le(rel + 8, 8);
			u32 index = (u32)(info >> 32), type = (u32)info;
			if (!type)
				continue;
			if (index >= nsym || offset >= size || (rv && (type == 43 || type == 51)))
				return asm_error(g, as, "unsupported inline assembly relocation");
			const u8 *sym = symbols + 24 * index;
			u32 kind = (u32)read_le(sym + 6, 2), dest;
			if (kind == text) {
				char label[96];
				int len = snprintf(label, sizeof(label), ".Lxcc.asm.%u.%u.%u", g->function_symbol, site, index);
				dest = obj_symbol(o, label, (u32)len);
				obj_define(o, dest, g->text, at + read_le(sym + 8, 8), 0, OBJ_LOCAL, OBJ_NOTYPE);
			} else if (!kind) {
				const char *name = string_at(names_data, read_le(names_sh + 32, 8), read_le(sym, 4));
				if (!name || !*name)
					return asm_error(g, as, "unnamed inline assembly relocation symbol");
				dest = obj_symbol(o, name, (u32)strlen(name));
			} else {
				return asm_error(g, as, "inline assembly relocation references an unsupported section");
			}
			obj_reloc(o, g->text, at + offset, dest, type, (i64)read_le(rel + 16, 8));
		}
	}
	return true;
}

void cg_emit_asm(struct cg *g, const struct minst *m)
{
	if (g->failed)
		return;
	const struct ir_asm *as = &g->ir->asms[m->o[m->cc].imm];
	if (!*as->text && !as->nlabels)
		return;
	char *text = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&text, &size);
	if (!out) {
		asm_error(g, as, "cannot format inline assembly");
		return;
	}
	u32 site = g->asm_site++;
	bool ok = render(out, g, as, m, site);
	if (fclose(out) || !ok) {
		if (!g->failed)
			asm_error(g, as, "cannot format inline assembly");
		free(text);
		return;
	}
	struct asm_fragment *f = g->asm_cache;
	while (f && strcmp(text, f->text))
		f = f->next;
	if (f) {
		free(text);
	} else {
		f = xcalloc(1, sizeof(*f));
		f->next = g->asm_cache;
		g->asm_cache = f;
		f->text = text;
		if (!assemble(g, as, f))
			return;
	}
	import(g, as, f, site);
}

void cg_free_asm(struct cg *g)
{
	while (g->asm_cache) {
		struct asm_fragment *f = g->asm_cache;
		g->asm_cache = f->next;
		free(f->text);
		free(f->elf);
		free(f);
	}
}
