#ifndef DIAG_H
#define DIAG_H

#include <stdarg.h>
#include "utils.h"

/*
 * Compiler diagnostics in the format editors and tools understand:
 *
 *   file.c:3:12: error: use of undeclared identifier 'y'
 *       3 |     return y + 1;
 *         |            ^
 *
 * Each message points at a source range [offset, offset + length),
 * which is underlined (`^~~~`). Notes attach extra context to the
 * previous error or warning.
 */
enum diag_kind {
	DIAG_ERROR,
	DIAG_WARNING,
	DIAG_NOTE,
};

struct diag {
	const char *filename;
	const char *source;
	u32 size;
	u32 errors;
	u32 warnings;
	u32 max_errors; /* stop after this many errors (0 = unlimited) */
	bool color;
	/* Cache of the last computed position, so that consecutive
	 * diagnostics don't rescan the file from the beginning. */
	u32 cache_offset, cache_row, cache_line_start;
};

void diag_init(struct diag *d, const char *filename, const char *source, u32 size);

void diag_report(struct diag *d, enum diag_kind kind, u32 offset, u32 length, const char *fmt, va_list ap);
void diag_error(struct diag *d, u32 offset, u32 length, const char *fmt, ...);
void diag_warning(struct diag *d, u32 offset, u32 length, const char *fmt, ...);
void diag_note(struct diag *d, u32 offset, u32 length, const char *fmt, ...);

/* Edit distance (with transpositions), capped at `max + 1`; for "did you mean" hints. */
u32 diag_edit_distance(const char *a, u32 alen, const char *b, u32 blen, u32 max);

#endif
