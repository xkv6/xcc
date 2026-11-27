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

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "test.c";
	u32 size;
	char *source = read_file(path, &size);
	if (!source)
		return 1;

	struct ir ir;
	ir_init(&ir);

	bool ok = ir_parse(&ir, source, size);
	if (ok)
		ir_dump_dot(&ir, stdout);

	ir_free(&ir);
	free(source);

	return ok ? 0 : 1;
}
