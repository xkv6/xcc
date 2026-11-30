#ifndef COMPILE_H
#define COMPILE_H

#include <stdio.h>
#include "utils.h"
#include "parser.h"
#include "pp.h"

/*
 * One translation unit, from the source file to an object file: what the
 * driver does per file, and what a build job does. Thread-safe: several
 * may run at once on one pp_cache (each has its own state; diagnostics go
 * to the given stream).
 */
struct compile_options {
	struct options parse;      /* warnings, -fno-builtin, inlining */
	bool mir, stats;           /* --mir, --stats (to the diagnostics stream) */
	bool frame_pointer;
	const char *cpu;           /* -march=/-mtune=, or NULL */
	bool arch;                 /* it was -march: its instruction set may be used */
	bool no_whole_project;     /* -fno-whole-project: xcc build inlines nothing from other files */
	bool freestanding;         /* -ffreestanding (or a bare target): no hosted library assumed */
	bool riscv;                /* RV64 target with LP64 ABI */
	bool no_os;                /* --target=x86_64-elf: no operating system (implies freestanding) */
};

/* Whole projects: the other translation units' graphs, and what this one exports and calls (see struct options). */
struct compile_project {
	const struct ir_saved *(*external_graph)(void *ctx, const char *name, u32 length);
	void (*export_graph)(void *ctx, const char *name, u32 length, const struct ir_saved *graph);
	void (*note_call)(void *ctx, const char *name, u32 length);
	void *ctx;
	bool frontend_only;        /* no object: only what it exports and calls */
	/* Front end: each function and object defined, then the symbols it refers to (after optimization). */
	void (*note_def)(void *ctx, const char *name, u32 length, bool is_static);
	void (*note_ref)(void *ctx, const char *name, u32 length, bool is_static);
	void (*note_linker_refs)(void *ctx);
	/* Objects: only the definitions this says to keep (NULL: all). */
	bool (*keep)(void *ctx, const char *name, u32 length, bool is_static);
};

/* Parse a code generation or front end option shared by the driver and build.c's flags. False if not one. */
bool compile_option(struct compile_options *o, const char *arg);

struct compile_deps {
	const char **paths;        /* the files read: the source first, then each header once (owned by the cache) */
	u32 n, cap;
};

/*
 * Compile `src` to the object file `obj`. False on errors (reported to
 * `diag_out`) or if the object could not be written. `deps`, if not NULL,
 * receives the files the preprocessor read.
 */
bool compile_file(struct pp_cache *cache, const struct pp_options *ppo, const struct compile_options *co, const char *src,
		  const char *obj, FILE *diag_out, struct compile_deps *deps, const struct compile_project *proj);

/* The system include directories for these options (xcc's own headers first; freestanding: only those). */
const char *const *compile_system_dirs(const struct compile_options *o, u32 *n);

/* Run a program and wait for it (the linker...): true if it exited with 0. */
bool run_program(char *const *argv);

/* Is `cpu` a processor -march=/-mtune= knows? */
bool compile_target_features(const struct compile_options *o, u32 *features);

#endif
