#ifndef PP_H
#define PP_H

#include <pthread.h>
#include "utils.h"
#include "diag.h"

/*
 * The C preprocessor (C11 6.10), as a pass before parsing: it produces the
 * preprocessed text of a translation unit, which the lexer and parser read
 * as if it were a single file. Text without macros is copied verbatim (so
 * columns in diagnostics stay exact); a line map in `struct diag` maps the
 * output back to files and lines.
 *
 * Built for compiling many translation units in one process:
 *  - `struct pp_cache` holds the files read so far (read and line-spliced
 *    once) and what is known about them (#pragma once, include guards); it
 *    is shared by all translation units;
 *  - each run starts from a fresh macro state (builtins and -D/-U);
 *  - each inclusion records what its output depended on (`struct
 *    pp_include`), so that a header's result can later be reused when those
 *    dependencies are unchanged.
 */

struct pp_options {
	const char *const *include_dirs;  /* -I, searched for "..." and <...> */
	u32 ninclude;
	const char *const *system_dirs;   /* searched after them */
	u32 nsystem;
	const char *const *defines;       /* -D: "NAME" or "NAME=VALUE" */
	u32 ndefines;
	const char *const *undefs;        /* -U: "NAME" */
	u32 nundefs;
	bool freestanding;                /* __STDC_HOSTED__ 0 */
	bool riscv;
	u32 riscv_features;
	bool no_os;                       /* a bare target (x86_64-elf): no __linux__, __unix__ */
};

struct pp_file;

struct pp_cache {
	pthread_mutex_t lock;        /* shared by the threads of a build: lookups, and the facts learnt about a file */
	struct pp_file **files;
	u32 nfiles, cap;
	u32 *table;        /* by path: file index + 1, 0 = empty */
	u32 table_cap;
};

void pp_cache_init(struct pp_cache *c);
void pp_cache_free(struct pp_cache *c);

enum pp_dep_kind {
	PP_DEP_TESTED,     /* in #if/#ifdef/#ifndef/defined, or an include guard */
	PP_DEP_EXPANDED,   /* a macro defined outside the inclusion was expanded */
	PP_DEP_ABSENT,     /* an identifier that was no macro (defining it would change the output) */
};

/* The first lookup of a name in an inclusion, when its macro (if any) came from outside it. */
struct pp_dep {
	const char *name;
	u32 length;
	u8 kind;           /* enum pp_dep_kind */
	u64 hash;          /* of the macro's definition; 0: not defined */
};

/* One inclusion of a file (index 0: the main file). */
struct pp_include {
	u32 file;          /* diag file index (UINT32_MAX if skipped) */
	const char *path;  /* the file (owned by the cache) */
	i32 parent;        /* the inclusion it is in, or -1 */
	u32 line;          /* of the #include in the parent */
	bool skipped;      /* not entered: #pragma once, or its include guard is defined */
	struct pp_dep *deps;
	u32 ndeps, capdeps;
};

struct pp_result {
	char *text;        /* NUL-terminated */
	u32 size;
	struct pp_include *includes;
	u32 nincludes;
	void *arena;       /* owns the strings the above point to (besides the cached files) */
	bool fatal;        /* a fatal error: the text is incomplete, don't parse it */
};

/*
 * Preprocess the file at `path`. Diagnostics go to `d`, which also gets the
 * files and the line map (call diag_set_source() with the result before
 * parsing). Returns false if there were errors; `out` is always filled (and
 * can be parsed unless `out->fatal`).
 */
bool pp_run(struct pp_cache *c, const struct pp_options *o, const char *path, struct diag *d, struct pp_result *out);
void pp_result_free(struct pp_result *r);

#endif
