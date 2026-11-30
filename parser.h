#ifndef PARSER_H
#define PARSER_H

#include "utils.h"
#include "ir.h"
#include "diag.h"

struct types;

struct options {
	bool debug;
	void (*finish_debug)(void *ctx, const struct types *types);
	bool wall;        /* -Wall: unused variables */
	bool wextra;      /* -Wextra: sign comparisons */
	bool werror;      /* -Werror: warnings are errors */
	bool no_warnings; /* -w */
	bool no_builtin;  /* -fno-builtin: library functions are plain calls (no inline sqrt) */
	bool no_inline;   /* -fno-inline: no function is inlined */
	u32 inline_limit; /* -finline-limit=N: the largest function inlined (graph nodes; 0: the default) */
	bool riscv;       /* RV64 uses a different long double format */
	bool no_red_zone;
	bool general_regs_only; /* -mgeneral-regs-only: floating point is an error (kernels: no SSE state touched) */
	/*
	 * Whole projects (xcc build): the graphs of other translation units'
	 * functions to inline (by name; NULL: none), and what this one offers
	 * and calls. Any of them may be NULL.
	 */
	const struct ir_saved *(*external_graph)(void *ctx, const char *name, u32 length);
	void (*export_graph)(void *ctx, const char *name, u32 length, const struct ir_saved *graph);
	void (*note_call)(void *ctx, const char *name, u32 length);
	void *project_ctx;
};

/*
 * Called once per function definition, right after it is parsed and
 * optimized (and only while no errors have been reported). The graph
 * is only valid during the call: its memory is reused for the next
 * function.
 */
typedef void (*function_callback)(void *ctx, const struct ir *ir, const char *name, u32 name_length, bool is_static);

/* A pointer stored in initialized static data: `symbol + addend` at `offset`. */
struct global_reloc {
	u32 offset;
	const char *symbol;
	u32 symbol_length;
	i64 addend;
	bool is_static;               /* the symbol has internal linkage */
};

/* An object with static storage that is defined (or a string literal). */
struct global_info {
	const char *section;
	u32 debug_type, debug_decl, debug_name_length;
	const char *name;
	u32 name_length;
	u32 size, align;
	const u8 *data;               /* initial bytes; NULL when all zero */
	const struct global_reloc *relocs;
	u32 nrelocs;
	bool is_static;               /* internal linkage */
	bool is_thread_local;         /* _Thread_local: one per thread */
	bool is_readonly;             /* const object or string literal: may live in read-only memory */
};

/* Called once per defined object with static storage, at the end of the translation unit. */
typedef void (*global_callback)(void *ctx, const struct global_info *g);

/*
 * Parse a translation unit (`source` is NUL-terminated, `size` bytes)
 * reporting through `d`. Returns false if there were errors.
 */
bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, global_callback emit_global, void *ctx);

#endif
