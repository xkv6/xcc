#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "compile.h"
#include "mem.h"
#include "ir.h"
#include "diag.h"
#include "cg.h"
#include "obj.h"
#include "dwarf.h"
#include "riscv.h"

bool compile_option(struct compile_options *o, const char *a)
{
	if (strcmp(a, "-Wall") == 0)
		o->parse.wall = true;
	else if (strcmp(a, "-Wextra") == 0)
		o->parse.wextra = true;
	else if (strcmp(a, "-Werror") == 0)
		o->parse.werror = true;
	else if (strcmp(a, "-w") == 0)
		o->parse.no_warnings = true;
	else if (strcmp(a, "-fno-builtin") == 0)
		o->parse.no_builtin = true;
	else if (strcmp(a, "-ffreestanding") == 0)
		o->freestanding = o->parse.no_builtin = true;
	else if (strcmp(a, "-fhosted") == 0) {
		if (!o->riscv)
			o->freestanding = o->no_os = o->parse.no_builtin = false;
	}
	else if (strcmp(a, "-mgeneral-regs-only") == 0)
		o->parse.general_regs_only = true;
	else if (strncmp(a, "--target=", 9) == 0) {
		const char *t = a + 9;
		if (strcmp(t, "x86_64-linux") == 0 || strcmp(t, "x86_64-linux-gnu") == 0 || strcmp(t, "x86_64-pc-linux-gnu") == 0
				|| strcmp(t, "x86_64-unknown-linux-gnu") == 0) {
			o->riscv = o->no_os = false;
		} else if (strcmp(t, "x86_64-elf") == 0 || strcmp(t, "x86_64-none-elf") == 0 || strcmp(t, "x86_64-unknown-none") == 0) {
			o->riscv = false;
			o->no_os = o->freestanding = o->parse.no_builtin = true;
		} else if (!strcmp(t, "riscv64-elf") || !strcmp(t, "riscv64-none-elf") ||
			   !strcmp(t, "riscv64-unknown-elf") || !strcmp(t, "riscv64-linux") ||
			   !strcmp(t, "riscv64-linux-gnu") || !strcmp(t, "riscv64-unknown-linux-gnu")) {
			o->riscv = o->freestanding = o->parse.no_builtin = true;
			o->no_os = strstr(t, "linux") == NULL;
		} else {
			return false;
		}
	}
	else if (strcmp(a, "-fno-inline") == 0)
		o->parse.no_inline = true;
	else if (strncmp(a, "-finline-limit=", 15) == 0)
		o->parse.inline_limit = (u32)atoi(a + 15);
	else if (strcmp(a, "-mno-red-zone") == 0)
		o->parse.no_red_zone = true;
	else if (strcmp(a, "-mred-zone") == 0)
		o->parse.no_red_zone = false;
	else if (strcmp(a, "-fno-omit-frame-pointer") == 0)
		o->frame_pointer = true;
	else if (strcmp(a, "-fomit-frame-pointer") == 0)
		o->frame_pointer = false;
	else if (strncmp(a, "-march=", 7) == 0 || strncmp(a, "-mtune=", 7) == 0) {
		o->cpu = a + 7;
		o->arch = a[2] == 'a'; /* (-march: its instructions too; -mtune: only tuned for it) */
	}
	else if (strcmp(a, "-fno-whole-project") == 0)
		o->no_whole_project = true;
	else if (strcmp(a, "-fwhole-project") == 0)
		o->no_whole_project = false;
	else if (strcmp(a, "--mir") == 0)
		o->mir = true;
	else if (strcmp(a, "--stats") == 0)
		o->stats = true;
	else if (!strcmp(a, "-g0"))
		o->parse.debug = false;
	else if (!strncmp(a, "-g", 2))
		o->parse.debug = true;
	else if (a[0] == '-' && (a[1] == 'O' || strncmp(a, "-std=", 5) == 0))
		; /* accepted for compatibility: xcc always optimizes and uses C11 */
	else
		return false;
	return true;
}

#ifndef XCC_INCLUDE_DIR
#define XCC_INCLUDE_DIR "include"
#endif

const char *const *compile_system_dirs(const struct compile_options *o, u32 *n)
{
	/* xcc's own headers (stddef.h, stdarg.h, xcc/build.h...) come before the system's. */
	static const char *const dirs[] = { XCC_INCLUDE_DIR, "/usr/local/include", "/usr/include/x86_64-linux-gnu", "/usr/include" };
	/* freestanding: the headers C11 4p6 promises (with limits.h and stdint.h of their own), nothing of the host */
	static const char *const bare[] = { XCC_INCLUDE_DIR "/freestanding", XCC_INCLUDE_DIR };
	if (o->freestanding || o->riscv) {
		*n = 2;
		return bare;
	}
	*n = sizeof(dirs) / sizeof(dirs[0]);
	return dirs;
}

bool compile_target_features(const struct compile_options *o, u32 *features)
{
	*features = 0;
	if (o->riscv) {
		*features = RV_DEFAULT;
		return !o->cpu || (o->arch && riscv_isa(o->cpu, features));
	}
	struct cg g = { 0 };
	return !o->cpu || target_x86_64.tune(&g, o->cpu);
}

/* Machine code: each function as soon as it is parsed, the data at the end. */
struct code_output {
	struct obj obj;
	struct cg cg;
	struct dwarf *debug;
	const struct compile_project *proj;
	FILE *diag;
	bool failed;
};

static void code_function(void *ctx, const struct ir *ir, const char *name, u32 name_length, bool is_static)
{
	struct code_output *c = ctx;
	if (!ir->section && c->proj && c->proj->keep && !c->proj->keep(c->proj->ctx, name, name_length, is_static))
		return; /* (no program of the build uses it) */
	if (c->cg.t == &target_riscv64) {
		const char *unsupported = riscv_unsupported(ir, c->cg.riscv_features);
		if (unsupported) {
			fprintf(c->diag, "xcc: error: RV64 function '%.*s': %s\n", (int)name_length, name, unsupported);
			c->failed = true;
			return;
		}
	}
	c->cg.text = ir->section ? obj_named_section(&c->obj, ir->section, OBJ_ALLOC | OBJ_EXEC, false) : SEC_TEXT;
	if (c->cg.text == SEC_UNDEF) {
		fprintf(c->diag, "xcc: error: incompatible ELF section '%s' on '%.*s'\n", ir->section, (int)name_length, name);
		c->failed = true;
		return;
	}
	u32 sym = obj_symbol(&c->obj, name, name_length);
	c->obj.syms[sym].bind = is_static ? OBJ_LOCAL : OBJ_GLOBAL;
	cg_function(&c->cg, ir, sym);
	c->failed |= c->cg.failed;
	if (c->debug && !c->cg.failed)
		dwarf_function(c->debug, &c->cg, sym);
}

static void code_global(void *ctx, const struct global_info *g)
{
	struct code_output *c = ctx;
	if (!g->section && c->proj && c->proj->keep && !c->proj->keep(c->proj->ctx, g->name, g->name_length, g->is_static))
		return;

	struct obj *o = &c->obj;
	u32 s = g->is_thread_local ? (g->data ? SEC_TDATA : SEC_TBSS)
				  : g->is_readonly ? (g->nrelocs ? SEC_RELRO : SEC_RODATA)
				  : g->data ? SEC_DATA : SEC_BSS;
	if (!g->data && (s == SEC_RODATA || s == SEC_RELRO))
		s = SEC_RODATA;
	const u8 *data = g->data;
	if (g->section) {
		bool nobits = !strcmp(g->section, ".bss") || !strncmp(g->section, ".bss.", 5) ||
			      !strcmp(g->section, ".tbss") || !strncmp(g->section, ".tbss.", 6);
		u32 flags = OBJ_ALLOC | (g->is_readonly && !g->nrelocs ? 0 : OBJ_WRITE);
		if (g->is_thread_local)
			flags |= OBJ_WRITE | OBJ_TLS_FLAG;
		if (nobits) {
			bool initialized = g->nrelocs != 0;
			for (u32 i = 0; data && i < g->size && !initialized; i++)
				initialized = data[i] != 0;
			if (initialized) {
				fprintf(c->diag, "xcc: error: nonzero initializer in NOBITS section '%s'\n", g->section);
				c->failed = true;
				return;
			}
			data = NULL;
		}
		s = obj_named_section(o, g->section, flags, nobits);
		if (s == SEC_UNDEF) {
			fprintf(c->diag, "xcc: error: incompatible ELF section '%s' on '%.*s'\n",
				g->section, (int)g->name_length, g->name);
			c->failed = true;
			return;
		}
	}
	u64 at = obj_append(o, s, data, g->size, g->align);
	u32 sym = obj_symbol(o, g->name, g->name_length);
	obj_define(o, sym, s, at, g->size, g->is_static ? OBJ_LOCAL : OBJ_GLOBAL, g->is_thread_local ? OBJ_TLS : OBJ_OBJECT);
	for (u32 i = 0; i < g->nrelocs; i++)
		obj_reloc(o, s, at + g->relocs[i].offset, obj_symbol(o, g->relocs[i].symbol, g->relocs[i].symbol_length),
			  c->cg.t->abs64_reloc, g->relocs[i].addend);
	if (c->debug)
		dwarf_global(c->debug, g, sym);
}

static void code_debug(void *ctx, const struct types *types)
{
	struct code_output *c = ctx;
	if (c->failed)
		return;
	obj_drop_unused_functions(&c->obj);
	if (!dwarf_finish(c->debug, types, &c->obj, c->cg.t->elf_machine, c->cg.t->abs64_reloc)) {
		fprintf(c->diag, "xcc: error: incompatible ELF debug sections\n");
		c->failed = true;
	}
}

static void deps_add(struct compile_deps *d, const char *path)
{
	for (u32 i = 0; i < d->n; i++)
		if (strcmp(d->paths[i], path) == 0)
			return;
	if (d->n == d->cap) {
		d->cap = d->cap ? d->cap * 2 : 32;
		d->paths = xrealloc(d->paths, d->cap * sizeof(*d->paths));
	}
	d->paths[d->n++] = path;
}

/* The front end alone: what each definition refers to. */
static void refs_function(void *ctx, const struct ir *ir, const char *name, u32 name_length, bool is_static)
{
	const struct compile_project *pr = ctx;
	if (!pr->note_def)
		return;
	pr->note_def(pr->ctx, name, name_length, is_static);
	if (pr->note_linker_refs) {
		if (ir->section)
			pr->note_linker_refs(pr->ctx);
		for (u32 i = 0; i < ir->nasms; i++)
			if (*ir->asms[i].text) {
				pr->note_linker_refs(pr->ctx);
				break;
			}
	}
	for (ir_ref r = 1; r < ir->count; r++) {
		const struct ir_node *n = &ir->nodes[r];
		if (n->op == NODE_GLOBAL) {
			const struct ir_symbol *y = &ir->symbols[n->u.value];
			pr->note_ref(pr->ctx, y->name, y->length, y->is_static);
		}
	}
}

static void refs_global(void *ctx, const struct global_info *g)
{
	const struct compile_project *pr = ctx;
	if (!pr->note_def)
		return;
	pr->note_def(pr->ctx, g->name, g->name_length, g->is_static);
	if (pr->note_linker_refs && g->section)
		pr->note_linker_refs(pr->ctx);
	for (u32 i = 0; i < g->nrelocs; i++)
		pr->note_ref(pr->ctx, g->relocs[i].symbol, g->relocs[i].symbol_length, g->relocs[i].is_static);
}

bool compile_file(struct pp_cache *cache, const struct pp_options *ppo, const struct compile_options *co, const char *src,
		  const char *obj, FILE *diag_out, struct compile_deps *deps, const struct compile_project *proj)
{
	struct diag d;
	struct pp_result r;
	diag_init(&d, src, NULL, 0);
	d.out = diag_out;
	u32 features;
	if (!compile_target_features(co, &features)) {
		fprintf(diag_out, "xcc: error: unsupported -march=/-mtune= value '%s'\n", co->cpu);
		diag_free(&d);
		return false;
	}
	struct pp_options pq = *ppo;
	pq.riscv = co->riscv;
	pq.riscv_features = features;
	pq.freestanding = co->riscv || co->freestanding;
	pq.no_os = co->no_os;
	bool ok = pp_run(cache, &pq, src, &d, &r);
	diag_set_source(&d, r.text, r.size);
	if (deps) {
		deps_add(deps, src);
		for (u32 i = 0; i < r.nincludes; i++)
			if (!r.includes[i].skipped && r.includes[i].path)
				deps_add(deps, r.includes[i].path);
	}
	struct options po = co->parse;
	po.riscv = co->riscv;
	if (proj && proj->frontend_only)
		po.debug = false;
	if (proj) {
		po.external_graph = proj->external_graph;
		po.export_graph = proj->export_graph;
		po.note_call = proj->note_call;
		po.project_ctx = proj->ctx;
	}
	if (!r.fatal && proj && proj->frontend_only) {
		ok &= parse_translation_unit(r.text, r.size, &d, &po, refs_function, refs_global, (void *)proj);
	} else if (!r.fatal) {
		struct code_output c;
		obj_init(&c.obj);
		c.proj = proj;
		c.diag = diag_out;
		c.debug = po.debug ? dwarf_new(&d) : NULL;
		if (c.debug)
			po.finish_debug = code_debug;
		c.failed = false;
		cg_init(&c.cg, co->riscv ? &target_riscv64 : &target_x86_64, &c.obj);
		c.cg.riscv_features = features;
		c.cg.diag = &d;
		c.cg.dump = co->mir;
		c.cg.no_red_zone = co->parse.no_red_zone;
		c.cg.general_regs_only = co->parse.general_regs_only;
		c.cg.frame_pointer = po.debug || co->frame_pointer;
		c.cg.arch = co->arch;
		if (co->cpu && !co->riscv && !c.cg.t->tune(&c.cg, co->cpu)) {
			fprintf(diag_out, "xcc: error: unknown processor '%s' in -march=/-mtune=\n", co->cpu);
			ok = false;
		}
		bool parsed = ok && parse_translation_unit(r.text, r.size, &d, &po, code_function, code_global, &c);
		ok &= parsed && !c.failed;
		if (ok && !c.debug)
			obj_drop_unused_functions(&c.obj);
		char arch[RV_ARCH_BUFFER];
		if (co->riscv)
			riscv_elf_arch(arch, features);
		if (ok && !elf_write(&c.obj, c.cg.t->elf_machine, co->riscv ? arch : NULL, obj)) {
			fprintf(diag_out, "xcc: error: cannot write '%s': %s\n", obj, strerror(errno));
			ok = false;
		}
		if (co->stats)
			fprintf(diag_out, "%s: %" PRIu64 " functions, %" PRIu64 " instructions, %" PRIu64 " moves, %" PRIu64
				" spill stores, %" PRIu64 " reloads, %" PRIu64 " allocation rounds\n", src, c.cg.stats.functions,
				c.cg.stats.insts, c.cg.stats.moves, c.cg.stats.spill_stores, c.cg.stats.reloads, c.cg.stats.rounds);
		dwarf_free(c.debug);
		cg_free(&c.cg);
		obj_free(&c.obj);
	} else {
		ok = false;
	}
	pp_result_free(&r);
	diag_free(&d);
	return ok;
}
