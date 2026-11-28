#ifndef PARSER_H
#define PARSER_H

#include "utils.h"
#include "ir.h"
#include "diag.h"

struct options {
	bool wall;        /* -Wall: unused variables */
	bool wextra;      /* -Wextra: sign comparisons */
	bool werror;      /* -Werror: warnings are errors */
	bool no_warnings; /* -w */
};

/*
 * Called once per function definition, right after it is parsed and
 * optimized (and only while no errors have been reported). The graph
 * is only valid during the call: its memory is reused for the next
 * function.
 */
typedef void (*function_callback)(void *ctx, const struct ir *ir, const char *name, u32 name_length);

/* A pointer stored in initialized static data: `symbol + addend` at `offset`. */
struct global_reloc {
	u32 offset;
	const char *symbol;
	u32 symbol_length;
	i64 addend;
};

/*
 * Called once per object with static storage that is defined (at the end
 * of the translation unit). `data` is NULL when all bytes are zero.
 */
typedef void (*global_callback)(void *ctx, const char *name, u32 name_length, u32 size, u32 align,
				const u8 *data, const struct global_reloc *relocs, u32 nrelocs, bool is_static);

/*
 * Parse a translation unit (`source` is NUL-terminated, `size` bytes)
 * reporting through `d`. Returns false if there were errors.
 */
bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, global_callback emit_global, void *ctx);

#endif
