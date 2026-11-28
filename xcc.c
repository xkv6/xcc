#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils.h"
#include "mem.h"
#include "ir.h"
#include "diag.h"
#include "parser.h"
#include "pp.h"

/* Print each function's graph as a cluster of one digraph, as soon as it is built. */
struct dot_output {
	FILE *out;
	u32 functions;
	u32 globals;
	bool started;
};

static void dot_start(struct dot_output *d)
{
	if (!d->started)
		fputs("digraph D {\nbgcolor=\"white\";\nsplines=polyline;\nrankdir=BT;\n"
		      "ordering=\"in\";\nconcentrate=\"true\";\n", d->out);
	d->started = true;
}

static void emit_function(void *ctx, const struct ir *ir, const char *name, u32 name_length)
{
	struct dot_output *d = ctx;
	dot_start(d);
	fprintf(d->out, "subgraph cluster_%" PRIu32 " {\nlabel=\"%.*s\";\n", d->functions, (int)name_length, name);
	ir_dump_dot(ir, d->out, d->functions);
	fputs("}\n", d->out);
	d->functions += 1;
}

/* Static data: one node per object, with its bytes and relocations. */
static void emit_global(void *ctx, const struct global_info *g)
{
	struct dot_output *d = ctx;
	dot_start(d);
	fprintf(d->out, "g%" PRIu32 " [shape=note label=\"%s%s%s%.*s: %" PRIu32 " bytes, align %" PRIu32,
		d->globals, g->is_static ? "static " : "", g->is_thread_local ? "thread_local " : "",
		g->is_readonly ? "const " : "", (int)g->name_length, g->name, g->size, g->align);
	if (g->data) {
		fputs("\\n", d->out);
		for (u32 i = 0; i < g->size && i < 64; i++)
			fprintf(d->out, "%02x%s", g->data[i], i + 1 < g->size ? " " : "");
		if (g->size > 64)
			fputs("...", d->out);
	} else {
		fputs("\\nzero", d->out);
	}
	for (u32 i = 0; i < g->nrelocs; i++)
		fprintf(d->out, "\\n+%" PRIu32 ": &%.*s%+" PRId64, g->relocs[i].offset, (int)g->relocs[i].symbol_length,
			g->relocs[i].symbol, g->relocs[i].addend);
	fputs("\"]\n", d->out);
	d->globals += 1;
}

static void usage(FILE *out)
{
	fputs("usage: xcc [options] file.c...\n"
	      "Compile C files and print their optimized Sea of Nodes graphs (Graphviz dot).\n"
	      "\n"
	      "  -I dir        search dir for #include files (before the system directories)\n"
	      "  -D name[=v]   define a macro (value 1 by default)\n"
	      "  -U name       undefine a macro\n"
	      "  -nostdinc     do not search the system include directories\n"
	      "  -E            only preprocess: print the preprocessed text\n"
	      "  --pp-deps     print what each #include depended on (to stderr)\n"
	      "  -Wall         also warn about unused variables and labels\n"
	      "  -Wextra       also warn about comparisons between signed and unsigned integers\n"
	      "  -Werror       treat warnings as errors\n"
	      "  -w            disable all warnings\n"
	      "  -h            show this help\n"
	      "\n"
	      "Several files are compiled in one process, sharing what was read of their headers.\n"
	      "Without a file, ./test.c is compiled. Set NO_COLOR to disable colors.\n", out);
}

#ifndef XCC_INCLUDE_DIR
#define XCC_INCLUDE_DIR "include"
#endif

/* Lists of option strings (pointers into argv). */
struct strs {
	const char **v;
	u32 n, cap;
};

static void strs_add(struct strs *s, const char *x)
{
	if (s->n == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 8;
		s->v = xrealloc(s->v, s->cap * sizeof(*s->v));
	}
	s->v[s->n++] = x;
}

static const char *const dep_kinds[] = { "tested", "expanded", "absent" };

/* --pp-deps: each inclusion and the macros of its context it depended on. */
static void print_deps(const struct diag *d, const struct pp_result *r)
{
	for (u32 i = 0; i < r->nincludes; i++) {
		const struct pp_include *inc = &r->includes[i];
		u32 depth = 0;
		for (i32 p = inc->parent; p >= 0; p = r->includes[p].parent)
			depth++;
		fprintf(stderr, "%*s", (int)(2 * depth), "");
		if (inc->skipped) {
			fprintf(stderr, "%s (line %u): skipped (#pragma once or include guard)\n", inc->path, inc->line);
			continue;
		}
		u32 absent = 0;
		fprintf(stderr, "%s", d->files[inc->file].name);
		if (inc->parent >= 0)
			fprintf(stderr, " (line %u)", inc->line);
		fputc(':', stderr);
		for (u32 k = 0; k < inc->ndeps; k++) {
			const struct pp_dep *dep = &inc->deps[k];
			if (dep->kind == PP_DEP_ABSENT) {
				absent++;
				continue;
			}
			fprintf(stderr, " %.*s(%s, %s)", (int)dep->length, dep->name, dep_kinds[dep->kind],
				dep->hash ? "defined" : "undefined");
		}
		fprintf(stderr, " +%u identifiers\n", absent);
	}
}

int main(int argc, char **argv)
{
	struct options opt = { 0 };
	struct strs files = { 0 }, incs = { 0 }, defs = { 0 }, undefs = { 0 }, sys = { 0 };
	bool only_pp = false, deps = false, nostdinc = false;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "-Wall") == 0) {
			opt.wall = true;
		} else if (strcmp(a, "-Wextra") == 0) {
			opt.wextra = true;
		} else if (strcmp(a, "-Werror") == 0) {
			opt.werror = true;
		} else if (strcmp(a, "-w") == 0) {
			opt.no_warnings = true;
		} else if (strcmp(a, "-E") == 0) {
			only_pp = true;
		} else if (strcmp(a, "--pp-deps") == 0) {
			deps = true;
		} else if (strcmp(a, "-nostdinc") == 0) {
			nostdinc = true;
		} else if (a[0] == '-' && (a[1] == 'I' || a[1] == 'D' || a[1] == 'U')) {
			const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
			if (!v) {
				fprintf(stderr, "xcc: error: argument to '%s' is missing\n", a);
				return 1;
			}
			strs_add(a[1] == 'I' ? &incs : a[1] == 'D' ? &defs : &undefs, v);
		} else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			usage(stdout);
			return 0;
		} else if (a[0] == '-' && a[1]) {
			fprintf(stderr, "xcc: error: unknown option '%s'\n", a);
			usage(stderr);
			return 1;
		} else {
			strs_add(&files, a);
		}
	}
	if (!files.n)
		strs_add(&files, "test.c");
	if (!nostdinc) {
		/* xcc's own headers (stddef.h, stdarg.h...) come before the system's. */
		strs_add(&sys, XCC_INCLUDE_DIR);
		strs_add(&sys, "/usr/local/include");
		strs_add(&sys, "/usr/include/x86_64-linux-gnu");
		strs_add(&sys, "/usr/include");
	}

	struct pp_options ppo = {
		.include_dirs = incs.v, .ninclude = incs.n, .system_dirs = sys.v, .nsystem = sys.n,
		.defines = defs.v, .ndefines = defs.n, .undefs = undefs.v, .nundefs = undefs.n,
	};
	struct pp_cache cache;
	pp_cache_init(&cache);
	struct dot_output dot = { .out = stdout };
	bool ok = true;

	for (u32 i = 0; i < files.n; i++) {
		struct diag d;
		struct pp_result r;
		diag_init(&d, files.v[i], NULL, 0);
		bool pp_ok = pp_run(&cache, &ppo, files.v[i], &d, &r);
		diag_set_source(&d, r.text, r.size);
		if (deps)
			print_deps(&d, &r);
		if (only_pp) {
			fwrite(r.text, 1, r.size, stdout);
		} else if (!r.fatal) {
			ok &= parse_translation_unit(r.text, r.size, &d, &opt, emit_function, emit_global, &dot);
		}
		ok &= pp_ok;
		pp_result_free(&r);
		diag_free(&d);
	}
	if (dot.started)
		fputs("}\n", stdout);

	pp_cache_free(&cache);
	free(files.v);
	free(incs.v);
	free(defs.v);
	free(undefs.v);
	free(sys.v);
	return ok ? 0 : 1;
}
