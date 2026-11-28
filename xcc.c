#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils.h"
#include "mem.h"
#include "ir.h"
#include "diag.h"
#include "parser.h"
#include "pp.h"
#include "cg.h"
#include "obj.h"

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

static void emit_function(void *ctx, const struct ir *ir, const char *name, u32 name_length, bool is_static)
{
	struct dot_output *d = ctx;
	(void)is_static;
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

/* Machine code: each function as soon as it is parsed, the data at the end. */
struct code_output {
	struct obj obj;
	struct cg cg;
};

static void code_function(void *ctx, const struct ir *ir, const char *name, u32 name_length, bool is_static)
{
	struct code_output *c = ctx;
	u32 sym = obj_symbol(&c->obj, name, name_length);
	c->obj.syms[sym].bind = is_static ? OBJ_LOCAL : OBJ_GLOBAL;
	cg_function(&c->cg, ir, sym);
}

static void code_global(void *ctx, const struct global_info *g)
{
	struct code_output *c = ctx;
	struct obj *o = &c->obj;
	enum obj_section_kind s = g->is_thread_local ? (g->data ? SEC_TDATA : SEC_TBSS)
				  : g->is_readonly ? (g->nrelocs ? SEC_RELRO : SEC_RODATA)
				  : g->data ? SEC_DATA : SEC_BSS;
	if (!g->data && (s == SEC_RODATA || s == SEC_RELRO))
		s = SEC_RODATA;
	u64 at = obj_append(o, s, g->data, g->size, g->align);
	u32 sym = obj_symbol(o, g->name, g->name_length);
	obj_define(o, sym, s, at, g->size, g->is_static ? OBJ_LOCAL : OBJ_GLOBAL, g->is_thread_local ? OBJ_TLS : OBJ_OBJECT);
	for (u32 i = 0; i < g->nrelocs; i++)
		obj_reloc(o, s, at + g->relocs[i].offset, obj_symbol(o, g->relocs[i].symbol, g->relocs[i].symbol_length),
			  c->cg.t->abs64_reloc, g->relocs[i].addend);
}

/* Run a program (the linker) and wait for it. */
static bool run_program(char *const *argv)
{
	pid_t pid;
	extern char **environ;
	if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) {
		fprintf(stderr, "xcc: error: cannot run '%s': %s\n", argv[0], strerror(errno));
		return false;
	}
	int status;
	if (waitpid(pid, &status, 0) < 0)
		return false;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void usage(FILE *out)
{
	fputs("usage: xcc [options] file.c...\n"
	      "Compile and link C files (x86-64 Linux; the system's cc links).\n"
	      "\n"
	      "  -o file       the output (default: a.out; with -c, file.o)\n"
	      "  -c            compile to object files, do not link\n"
	      "  -l lib, -L dir  passed to the linker (and any file not ending in .c)\n"
	      "  --dot         print the optimized Sea of Nodes graphs (Graphviz) instead\n"
	      "  --mir         print the machine code before and after register allocation\n"
	      "  --stats       print register allocation statistics (to stderr)\n"
	      "  -fno-builtin  no inline expansion of library functions (sqrt)\n"
	      "  -fno-inline   no inlining of small functions defined earlier\n"
	      "  -finline-limit=N  inline functions of up to N graph nodes (default 15)\n"
	      "  -mno-red-zone do not use the 128 bytes below the stack pointer (kernel code)\n"
	      "  -fno-omit-frame-pointer  keep rbp as the frame pointer in every function\n"
	      "  -march=cpu, -mtune=cpu  tune the code for a processor (e.g. skylake, cometlake, znver3; native)\n"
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
	struct strs files = { 0 }, incs = { 0 }, defs = { 0 }, undefs = { 0 }, sys = { 0 }, link = { 0 };
	bool only_pp = false, deps = false, nostdinc = false, dot_mode = false, mir = false, stats = false, no_red_zone = false, frame_pointer = false, compile_only = false;
	const char *output = NULL, *cpu = NULL;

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
		} else if (strcmp(a, "-c") == 0) {
			compile_only = true;
		} else if (strcmp(a, "--dot") == 0) {
			dot_mode = true;
		} else if (strcmp(a, "--mir") == 0) {
			mir = true;
		} else if (strcmp(a, "--stats") == 0) {
			stats = true;
		} else if (strcmp(a, "-fno-builtin") == 0) {
			opt.no_builtin = true;
		} else if (strcmp(a, "-fno-inline") == 0) {
			opt.no_inline = true;
		} else if (strncmp(a, "-finline-limit=", 15) == 0) {
			opt.inline_limit = (u32)atoi(a + 15);
		} else if (strcmp(a, "-mno-red-zone") == 0) {
			no_red_zone = true;
		} else if (strcmp(a, "-mred-zone") == 0) {
			no_red_zone = false;
		} else if (strncmp(a, "-march=", 7) == 0 || strncmp(a, "-mtune=", 7) == 0) {
			cpu = a + 7; /* (-mtune and -march: the same for now, no instruction set extension is used) */
		} else if (strcmp(a, "-fno-omit-frame-pointer") == 0) {
			frame_pointer = true;
		} else if (strcmp(a, "-fomit-frame-pointer") == 0) {
			frame_pointer = false;
		} else if (strcmp(a, "--pp-deps") == 0) {
			deps = true;
		} else if (strcmp(a, "-nostdinc") == 0) {
			nostdinc = true;
		} else if (strcmp(a, "-o") == 0) {
			if (i + 1 >= argc) {
				fprintf(stderr, "xcc: error: argument to '-o' is missing\n");
				return 1;
			}
			output = argv[++i];
		} else if (a[0] == '-' && (a[1] == 'O' || a[1] == 'g' || strncmp(a, "-std=", 5) == 0)) {
			/* accepted for compatibility: xcc always optimizes, has no debug info yet, is C11 */
		} else if (a[0] == '-' && (a[1] == 'l' || a[1] == 'L')) {
			if (!a[2] && i + 1 < argc) {
				strs_add(&link, a);
				strs_add(&link, argv[++i]);
			} else {
				strs_add(&link, a);
			}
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
			size_t n = strlen(a);
			if (n > 2 && strcmp(a + n - 2, ".c") == 0)
				strs_add(&files, a);
			else
				strs_add(&link, a); /* objects, archives: for the linker */
		}
	}
	if (!files.n)
		strs_add(&files, "test.c");
	if (compile_only && output && files.n > 1) {
		fprintf(stderr, "xcc: error: cannot specify '-o' with '-c' and several files\n");
		return 1;
	}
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
	bool code = !only_pp && !dot_mode;
	struct strs objects = { 0 };
	char **temps = xcalloc(files.n + 1, sizeof(*temps));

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
		} else if (!r.fatal && dot_mode) {
			ok &= parse_translation_unit(r.text, r.size, &d, &opt, emit_function, emit_global, &dot);
		} else if (!r.fatal) {
			struct code_output c;
			obj_init(&c.obj);
			cg_init(&c.cg, &target_x86_64, &c.obj);
			c.cg.dump = mir;
			c.cg.no_red_zone = no_red_zone;
			c.cg.frame_pointer = frame_pointer;
			if (cpu && !c.cg.t->tune(&c.cg, cpu)) {
				fprintf(stderr, "xcc: error: unknown processor '%s' in -march=/-mtune=\n", cpu);
				return 1;
			}
			bool parsed = parse_translation_unit(r.text, r.size, &d, &opt, code_function, code_global, &c);
			ok &= parsed;
			if (parsed && pp_ok) {
				/* the object file: given, next to the source (-c), or temporary (linking) */
				char *path;
				if (compile_only) {
					const char *src = files.v[i], *slash = strrchr(src, '/');
					const char *base = slash ? slash + 1 : src;
					size_t n = strlen(base);
					path = xmalloc(n + 1);
					memcpy(path, base, n + 1);
					path[n - 1] = 'o';
					if (output) {
						free(path);
						path = xmalloc(strlen(output) + 1);
						strcpy(path, output);
					}
				} else {
					const char *tmp = getenv("TMPDIR");
					if (!tmp || !*tmp)
						tmp = "/tmp";
					path = xmalloc(strlen(tmp) + 32);
					sprintf(path, "%s/xcc-XXXXXX", tmp);
					int fd = mkstemp(path);
					if (fd < 0) {
						fprintf(stderr, "xcc: error: cannot create a temporary file: %s\n", strerror(errno));
						return 1;
					}
					close(fd);
					temps[i] = path;
				}
				if (!elf_write(&c.obj, c.cg.t->elf_machine, path)) {
					fprintf(stderr, "xcc: error: cannot write '%s': %s\n", path, strerror(errno));
					ok = false;
				}
				strs_add(&objects, path);
				if (compile_only)
					free(path);
			}
			if (stats)
				fprintf(stderr, "%s: %" PRIu64 " functions, %" PRIu64 " instructions, %" PRIu64 " moves, %" PRIu64
					" spill stores, %" PRIu64 " reloads, %" PRIu64 " allocation rounds\n", files.v[i], c.cg.stats.functions,
					c.cg.stats.insts, c.cg.stats.moves, c.cg.stats.spill_stores, c.cg.stats.reloads, c.cg.stats.rounds);
			cg_free(&c.cg);
			obj_free(&c.obj);
		}
		ok &= pp_ok;
		pp_result_free(&r);
		diag_free(&d);
	}
	if (dot.started)
		fputs("}\n", stdout);

	if (ok && code && !compile_only) {
		/* cc -o output objects... link options */
		const char **argv2 = xmalloc((objects.n + link.n + 8) * sizeof(*argv2));
		u32 n = 0;
		argv2[n++] = "cc";
		argv2[n++] = "-o";
		argv2[n++] = output ? output : "a.out";
		for (u32 i = 0; i < objects.n; i++)
			argv2[n++] = objects.v[i];
		for (u32 i = 0; i < link.n; i++)
			argv2[n++] = link.v[i];
		argv2[n] = NULL;
		ok = run_program((char *const *)argv2);
		free(argv2);
	}
	for (u32 i = 0; i < files.n; i++) {
		if (temps[i]) {
			remove(temps[i]);
			free(temps[i]);
		}
	}
	free(temps);
	pp_cache_free(&cache);
	free(files.v);
	free(incs.v);
	free(defs.v);
	free(undefs.v);
	free(sys.v);
	free(link.v);
	free(objects.v);
	return ok ? 0 : 1;
}
