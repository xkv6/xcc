#ifndef DIAG_H
#define DIAG_H

#include <stdarg.h>
#include <stdio.h>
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
	DIAG_FATAL, /* an error after which the translation unit is not compiled further */
};

/* A file the source came from: one entry per inclusion (or #line change). */
struct diag_file {
	const char *name;
	const char *text;       /* its (line-spliced) contents, for diagnostics at file positions */
	u32 size;
	i32 parent;             /* the file that included it, or -1 */
	u32 parent_line;        /* where (presumed line) */
};

/* From output offset `offset` on, lines count from `line` of `file` (`nl`: newlines before `offset`). */
struct diag_line {
	u32 offset;
	u32 nl;
	u32 line;
	u32 file;
};

struct diag {
	const char *filename;   /* without a line map: the name of `source` */
	const char *source;     /* what the parser reads: the preprocessed text */
	u32 size;
	u32 errors;
	u32 warnings;
	u32 max_errors; /* stop after this many errors (0 = unlimited) */
	bool color;
	FILE *out;      /* where diagnostics go (stderr; a build job's buffer) */
	/* Cache of the last computed position, so that consecutive
	 * diagnostics don't rescan the file from the beginning. */
	u32 cache_offset, cache_row, cache_line_start;
	/* Where the preprocessed text came from (empty: `source` is the file). */
	struct diag_file *files;
	u32 nfiles, capfiles;
	struct diag_line *lines;
	u32 nlines, caplines;
	i32 shown_file;         /* the include chain printed last */
	/* Position cache for diagnostics in a file (diag_report_file). */
	u32 fcache_file, fcache_offset, fcache_row, fcache_line_start;
};

void diag_init(struct diag *d, const char *filename, const char *source, u32 size);
void diag_free(struct diag *d);
/* The text diagnostics point into (set once preprocessing produced it). */
void diag_set_source(struct diag *d, const char *source, u32 size);
u32 diag_add_file(struct diag *d, const char *name, const char *text, u32 size, i32 parent, u32 parent_line);
/* Map output offsets from `offset` on to `line` of `file` (`nl`: newlines in the output before `offset`). */
void diag_add_line(struct diag *d, u32 offset, u32 nl, u32 line, u32 file);
/* A diagnostic at a position in one of the files (while preprocessing). */
void diag_report_file(struct diag *d, enum diag_kind kind, u32 file, u32 offset, u32 length, const char *fmt, va_list ap);

struct source_location { u32 file, line, column; }; /* file is a zero-based diagnostic file index */
struct source_location diag_location(struct diag *d, u32 offset);
void diag_report(struct diag *d, enum diag_kind kind, u32 offset, u32 length, const char *fmt, va_list ap);
void diag_error(struct diag *d, u32 offset, u32 length, const char *fmt, ...);
void diag_warning(struct diag *d, u32 offset, u32 length, const char *fmt, ...);
void diag_note(struct diag *d, u32 offset, u32 length, const char *fmt, ...);

/* Edit distance (with transpositions), capped at `max + 1`; for "did you mean" hints. */
u32 diag_edit_distance(const char *a, u32 alen, const char *b, u32 blen, u32 max);

#endif
