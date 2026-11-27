#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "utils.h"
#include "mem.h"
#include "ir.h"
#include "parser.h"

/* Read a whole file into a NUL-terminated heap buffer. */
static char *read_file(const char *path, u32 *size)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		perror(path);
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
};

static void emit_function(void *ctx, const struct ir *ir, const char *name, u32 name_length)
{
	struct dot_output *d = ctx;

	if (d->functions == 0)
		fputs("digraph D {\nbgcolor=\"white\";\nsplines=polyline;\nrankdir=BT;\n"
		      "ordering=\"in\";\nconcentrate=\"true\";\n", d->out);

	fprintf(d->out, "subgraph cluster_%" PRIu32 " {\nlabel=\"%.*s\";\n", d->functions, (int)name_length, name);
	ir_dump_dot(ir, d->out, d->functions);
	fputs("}\n", d->out);
	d->functions += 1;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "test.c";
	u32 size;
	char *source = read_file(path, &size);
	if (!source)
		return 1;

	struct dot_output dot = { .out = stdout, .functions = 0 };
	bool ok = parse_translation_unit(source, size, emit_function, &dot);
	if (dot.functions)
		fputs("}\n", stdout);

	free(source);
	return ok ? 0 : 1;
}
