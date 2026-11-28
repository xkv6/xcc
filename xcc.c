#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils.h"
#include "mem.h"
#include "ir.h"
#include "diag.h"
#include "parser.h"

/* Read a whole file into a NUL-terminated heap buffer. */
static char *read_file(const char *path, u32 *size)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		fprintf(stderr, "xcc: error: cannot open '%s': %s\n", path, strerror(errno));
		return NULL;
	}

	long len = -1;
	if (fseek(fp, 0, SEEK_END) == 0)
		len = ftell(fp);
	if (len < 0 || (unsigned long)len >= UINT32_MAX || fseek(fp, 0, SEEK_SET) != 0) {
		fprintf(stderr, "%s: cannot read file (unseekable or larger than 4 GiB)\n", path);
		fclose(fp);
		return NULL;
	}

	char *source = xmalloc((usize)len + 1);
	if (fread(source, 1, (usize)len, fp) != (usize)len) {
		perror(path);
		fclose(fp);
		free(source);
		return NULL;
	}
	source[len] = '\0';
	fclose(fp);

	*size = (u32)len;
	return source;
}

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
	fputs("usage: xcc [options] [file.c]\n"
	      "Compile a C file and print its optimized Sea of Nodes graph (Graphviz dot).\n"
	      "\n"
	      "  -Wall      also warn about unused variables\n"
	      "  -Wextra    also warn about comparisons between signed and unsigned integers\n"
	      "  -Werror    treat warnings as errors\n"
	      "  -w         disable all warnings\n"
	      "  -h         show this help\n"
	      "\n"
	      "Without a file, ./test.c is compiled. Set NO_COLOR to disable colors.\n", out);
}

int main(int argc, char **argv)
{
	struct options opt = { 0 };
	const char *path = NULL;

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
		} else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			usage(stdout);
			return 0;
		} else if (a[0] == '-' && a[1]) {
			fprintf(stderr, "xcc: error: unknown option '%s'\n", a);
			usage(stderr);
			return 1;
		} else if (path) {
			fprintf(stderr, "xcc: error: only one input file is supported ('%s' and '%s')\n", path, a);
			return 1;
		} else {
			path = a;
		}
	}
	if (!path)
		path = "test.c";

	u32 size;
	char *source = read_file(path, &size);
	if (!source)
		return 1;

	struct diag d;
	diag_init(&d, path, source, size);

	struct dot_output dot = { .out = stdout };
	bool ok = parse_translation_unit(source, size, &d, &opt, emit_function, emit_global, &dot);
	if (dot.started)
		fputs("}\n", stdout);

	free(source);
	return ok ? 0 : 1;
}
