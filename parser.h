#ifndef PARSER_H
#define PARSER_H

#include "utils.h"
#include "ir.h"

/*
 * Called once per function definition, right after it is parsed and
 * optimized (and only while no errors have been reported). The graph
 * is only valid during the call: its memory is reused for the next
 * function.
 */
typedef void (*function_callback)(void *ctx, const struct ir *ir, const char *name, u32 name_length);

/*
 * Parse `source` (NUL-terminated, `size` bytes), a sequence of
 * function definitions and prototypes. Diagnostics go to stderr.
 * Returns false if there were errors.
 */
bool parse_translation_unit(const char *source, u32 size, function_callback emit, void *ctx);

#endif
