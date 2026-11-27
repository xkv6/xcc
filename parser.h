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

/*
 * Parse a translation unit (`source` is NUL-terminated, `size` bytes)
 * reporting through `d`. Returns false if there were errors.
 */
bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, void *ctx);

#endif
