#ifndef PARSER_H
#define PARSER_H

#include "utils.h"
#include "ir.h"

/*
 * Parse `source` (NUL-terminated, `size` bytes) into `ir`.
 * Diagnostics go to stderr. Returns false if there were errors.
 */
bool ir_parse(struct ir *ir, const char *source, u32 size);

#endif
