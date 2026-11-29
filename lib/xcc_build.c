/*
 * xcc: the runtime of build.c runners. Linked with the project's build.c
 * (by `xcc build`), it calls build(), which records the graph through the
 * API of <xcc/build.h>, then writes the graph for xcc to execute:
 *
 *     runner <graph file> [name=value...]
 *
 * The graph is text, a record per line, fields separated by tabs (\\, \t
 * and \n escaped):
 *
 *     artifact <i> exe|lib <name>       source <i> <path>       include <i> <dir>
 *     define <i> <name=value>           flag <i> <flag>         lib <i> <name>
 *     linkart <i> <library i>           linkflag <i> <flag>     install <i>
 *     step <s> <name> <description>     stepbuild <s> <i>       stepdep <s> <step s>
 *     steprun <s> <i> <args...>         option <name> <description> <fallback> <value>
 *     script <i> <path>                 stepcmd <s> <argv...>      pkgsource <i> <path>
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcc/build.h>

struct xcc_build {
	FILE *out;
	int nartifacts, nsteps;
	int noptions;
	char **values;      /* name=value from the command line */
	int nvalues;
	char **seen;        /* options declared (once each) */
	int nseen, capseen;
};

struct xcc_artifact {
	struct xcc_build *b;
	int index;
};

struct xcc_step {
	struct xcc_build *b;
	int index;
};

static void field(FILE *f, const char *s)
{
	fputc('\t', f);
	for (; s && *s; s++) {
		if (*s == '\\')
			fputs("\\\\", f);
		else if (*s == '\t')
			fputs("\\t", f);
		else if (*s == '\n')
			fputs("\\n", f);
		else
			fputc(*s, f);
	}
}

static void record(struct xcc_build *b, const char *kind, int index, const char *a, const char *c)
{
	fprintf(b->out, "%s\t%d", kind, index);
	if (a)
		field(b->out, a);
	if (c)
		field(b->out, c);
	fputc('\n', b->out);
}

static void *must(void *p)
{
	if (!p) {
		fputs("build: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

static struct xcc_artifact *artifact(struct xcc_build *b, const char *kind, const char *name)
{
	struct xcc_artifact *a = must(malloc(sizeof(*a)));
	a->b = b;
	a->index = b->nartifacts++;
	record(b, "artifact", a->index, kind, name);
	return a;
}

struct xcc_artifact *xcc_executable(struct xcc_build *b, const char *name)
{
	return artifact(b, "exe", name);
}

struct xcc_artifact *xcc_static_library(struct xcc_build *b, const char *name)
{
	return artifact(b, "lib", name);
}

struct xcc_artifact *xcc_kernel(struct xcc_build *b, const char *name)
{
	struct xcc_artifact *a = xcc_executable(b, name);
	xcc_target(a, "x86_64-elf");
	xcc_flag(a, "-mno-red-zone");
	xcc_flag(a, "-mgeneral-regs-only");
	return a;
}

void xcc_target(struct xcc_artifact *a, const char *target)
{
	char *f = must(malloc(strlen(target) + 10));
	sprintf(f, "--target=%s", target);
	xcc_flag(a, f);
	free(f);
}

void xcc_source(struct xcc_artifact *a, const char *path)
{
	record(a->b, "source", a->index, path, NULL);
}

static int by_name(const void *x, const void *y)
{
	return strcmp(*(char *const *)x, *(char *const *)y);
}

void xcc_sources(struct xcc_artifact *a, const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) {
		fprintf(stderr, "build: cannot open the directory '%s'\n", dir);
		exit(1);
	}
	char **names = NULL;
	size_t n = 0, cap = 0;
	for (struct dirent *e; (e = readdir(d));) {
		size_t len = strlen(e->d_name);
		const char *ext = len >= 3 ? e->d_name + len - 2 : "";
		if (strcmp(ext, ".c") != 0 && strcmp(ext, ".S") != 0 && strcmp(ext, ".s") != 0
				&& !(len >= 4 && strcmp(e->d_name + len - 3, ".xc") == 0))
			continue;
		if (n == cap) {
			cap = cap ? 2 * cap : 16;
			names = must(realloc(names, cap * sizeof(*names)));
		}
		names[n] = must(malloc(strlen(dir) + len + 2));
		sprintf(names[n++], "%s/%s", dir, e->d_name);
	}
	closedir(d);
	qsort(names, n, sizeof(*names), by_name); /* (the same order on every machine) */
	for (size_t i = 0; i < n; i++) {
		xcc_source(a, names[i]);
		free(names[i]);
	}
	free(names);
}

static bool is_source(const char *name)
{
	size_t len = strlen(name);
	return (len >= 3 && strcmp(name + len - 2, ".c") == 0) || (len >= 4 && strcmp(name + len - 3, ".xc") == 0);
}

/* Every C and eXtended C source under `dir`, sorted, as library code. */
static void package_sources(struct xcc_artifact *a, const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) {
		fprintf(stderr, "build: cannot open the directory '%s'\n", dir);
		exit(1);
	}
	char **names = NULL;
	size_t n = 0, cap = 0;
	for (struct dirent *e; (e = readdir(d));) {
		if (e->d_name[0] == '.')
			continue;
		if (n == cap) {
			cap = cap ? 2 * cap : 16;
			names = must(realloc(names, cap * sizeof(*names)));
		}
		names[n] = must(malloc(strlen(dir) + strlen(e->d_name) + 2));
		sprintf(names[n++], "%s/%s", dir, e->d_name);
	}
	closedir(d);
	qsort(names, n, sizeof(*names), by_name);
	for (size_t i = 0; i < n; i++) {
		DIR *sub = opendir(names[i]);
		if (sub) {
			closedir(sub);
			package_sources(a, names[i]);
		} else if (is_source(names[i])) {
			record(a->b, "pkgsource", a->index, names[i], NULL);
		}
		free(names[i]);
	}
	free(names);
}

void xcc_package(struct xcc_artifact *a, const char *dir)
{
	xcc_include_dir(a, dir);
	package_sources(a, dir);
}

void xcc_include_dir(struct xcc_artifact *a, const char *dir)
{
	record(a->b, "include", a->index, dir, NULL);
}

void xcc_define(struct xcc_artifact *a, const char *name, const char *value)
{
	char *d = must(malloc(strlen(name) + (value ? strlen(value) : 1) + 2));
	sprintf(d, "%s=%s", name, value ? value : "1");
	record(a->b, "define", a->index, d, NULL);
	free(d);
}

void xcc_flag(struct xcc_artifact *a, const char *flag)
{
	record(a->b, "flag", a->index, flag, NULL);
}

void xcc_link_library(struct xcc_artifact *a, const char *name)
{
	record(a->b, "lib", a->index, name, NULL);
}

void xcc_link_artifact(struct xcc_artifact *a, struct xcc_artifact *library)
{
	char n[16];
	sprintf(n, "%d", library->index);
	record(a->b, "linkart", a->index, n, NULL);
}

void xcc_link_flag(struct xcc_artifact *a, const char *flag)
{
	record(a->b, "linkflag", a->index, flag, NULL);
}

void xcc_linker_script(struct xcc_artifact *a, const char *path)
{
	record(a->b, "script", a->index, path, NULL);
}

void xcc_install(struct xcc_artifact *a)
{
	record(a->b, "install", a->index, NULL, NULL);
}

struct xcc_step *xcc_step(struct xcc_build *b, const char *name, const char *description)
{
	struct xcc_step *s = must(malloc(sizeof(*s)));
	s->b = b;
	s->index = b->nsteps++;
	record(b, "step", s->index, name, description ? description : "");
	return s;
}

void xcc_step_build(struct xcc_step *s, struct xcc_artifact *a)
{
	char n[16];
	sprintf(n, "%d", a->index);
	record(s->b, "stepbuild", s->index, n, NULL);
}

void xcc_step_run(struct xcc_step *s, struct xcc_artifact *exe, const char *const *args)
{
	fprintf(s->b->out, "steprun\t%d\t%d", s->index, exe->index);
	for (; args && *args; args++)
		field(s->b->out, *args);
	fputc('\n', s->b->out);
}

void xcc_step_command(struct xcc_step *s, const char *const *argv)
{
	if (!argv || !*argv)
		return;
	fprintf(s->b->out, "stepcmd\t%d", s->index);
	for (; *argv; argv++)
		field(s->b->out, *argv);
	fputc('\n', s->b->out);
}

void xcc_step_depend(struct xcc_step *s, struct xcc_step *other)
{
	char n[16];
	sprintf(n, "%d", other->index);
	record(s->b, "stepdep", s->index, n, NULL);
}

const char *xcc_option(struct xcc_build *b, const char *name, const char *description, const char *fallback)
{
	const char *value = fallback;
	size_t len = strlen(name);
	for (int i = 0; i < b->nvalues; i++)
		if (strncmp(b->values[i], name, len) == 0 && b->values[i][len] == '=')
			value = b->values[i] + len + 1;
	bool listed = false;
	for (int i = 0; i < b->nseen; i++)
		listed |= strcmp(b->seen[i], name) == 0;
	if (!listed) {
		if (b->nseen == b->capseen) {
			b->capseen = b->capseen ? 2 * b->capseen : 16;
			b->seen = must(realloc(b->seen, b->capseen * sizeof(*b->seen)));
		}
		b->seen[b->nseen++] = must(strdup(name));
		fputs("option", b->out);
		field(b->out, name);
		field(b->out, description ? description : "");
		field(b->out, fallback ? fallback : "");
		field(b->out, value ? value : "");
		fputc('\n', b->out);
	}
	return value;
}

bool xcc_option_bool(struct xcc_build *b, const char *name, const char *description, bool fallback)
{
	const char *v = xcc_option(b, name, description, fallback ? "true" : "false");
	return v && (strcmp(v, "true") == 0 || strcmp(v, "1") == 0 || strcmp(v, "yes") == 0 || strcmp(v, "on") == 0);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fputs("usage: runner <graph file> [name=value...] (run by `xcc build`)\n", stderr);
		return 2;
	}
	struct xcc_build b = { 0 };
	b.out = fopen(argv[1], "w");
	if (!b.out) {
		perror(argv[1]);
		return 1;
	}
	b.values = argv + 2;
	b.nvalues = argc - 2;
	build(&b);
	for (int i = 0; i < b.nvalues; i++) {
		/* an option nobody asked for: a typo, most likely */
		const char *eq = strchr(b.values[i], '=');
		size_t len = eq ? (size_t)(eq - b.values[i]) : strlen(b.values[i]);
		bool known = false;
		for (int k = 0; k < b.nseen; k++)
			known |= strlen(b.seen[k]) == len && strncmp(b.seen[k], b.values[i], len) == 0;
		if (!known)
			fprintf(stderr, "build: warning: unknown option '-D%.*s' (build.c does not ask for it)\n", (int)len, b.values[i]);
	}
	return fclose(b.out) == 0 ? 0 : 1;
}
