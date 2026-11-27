#define _POSIX_C_SOURCE 200809L /* isatty() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "diag.h"

void diag_init(struct diag *d, const char *filename, const char *source, u32 size)
{
	const char *no_color = getenv("NO_COLOR");

	d->filename = filename;
	d->source = source;
	d->size = size;
	d->errors = 0;
	d->warnings = 0;
	d->max_errors = 20;
	d->color = isatty(STDERR_FILENO) && !(no_color && no_color[0]);
	d->cache_offset = 0;
	d->cache_row = 1;
	d->cache_line_start = 0;
}

/* Row of `offset` and the offset where its line starts (1-based rows). */
static void locate(struct diag *d, u32 offset, u32 *row, u32 *line_start)
{
	if (offset > d->size)
		offset = d->size;
	if (offset < d->cache_offset) {
		d->cache_offset = 0;
		d->cache_row = 1;
		d->cache_line_start = 0;
	}
	for (u32 i = d->cache_offset; i < offset; i++) {
		if (d->source[i] == '\n') {
			d->cache_row += 1;
			d->cache_line_start = i + 1;
		}
	}
	d->cache_offset = offset;
	*row = d->cache_row;
	*line_start = d->cache_line_start;
}

#define BOLD(d)   ((d)->color ? "\x1b[1m" : "")
#define RESET(d)  ((d)->color ? "\x1b[0m" : "")
#define GREEN(d)  ((d)->color ? "\x1b[1;32m" : "")

void diag_report(struct diag *d, enum diag_kind kind, u32 offset, u32 length, const char *fmt, va_list ap)
{
	static const char *const names[] = { "error", "warning", "note" };
	static const char *const colors[] = { "\x1b[1;31m", "\x1b[1;35m", "\x1b[1;36m" };
	u32 row, line_start;

	locate(d, offset, &row, &line_start);
	u32 column = offset - line_start + 1;

	fprintf(stderr, "%s%s:%u:%u:%s %s%s:%s ", BOLD(d), d->filename, row, column, RESET(d),
		d->color ? colors[kind] : "", names[kind], RESET(d));
	if (d->color && kind != DIAG_NOTE)
		fputs(BOLD(d), stderr);
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "%s\n", RESET(d));

	/* Source line with the range underlined. */
	u32 line_end = line_start;
	while (line_end < d->size && d->source[line_end] != '\n')
		line_end += 1;
	if (line_start == line_end && offset >= d->size)
		return; /* at end of file on an empty line: nothing to show */

	fprintf(stderr, "%5u | %.*s\n", row, (int)(line_end - line_start), d->source + line_start);

	fputs("      | ", stderr);
	for (u32 i = line_start; i < offset && i < line_end; i++)
		fputc(d->source[i] == '\t' ? '\t' : ' ', stderr);
	fprintf(stderr, "%s^", GREEN(d));
	for (u32 i = offset + 1; i < offset + length && i < line_end; i++)
		fputc('~', stderr);
	fprintf(stderr, "%s\n", RESET(d));

	if (kind == DIAG_ERROR) {
		d->errors += 1;
		if (d->max_errors && d->errors >= d->max_errors) {
			fprintf(stderr, "%s%s:%s %sfatal error:%s too many errors emitted, stopping now\n",
				BOLD(d), d->filename, RESET(d), d->color ? colors[DIAG_ERROR] : "", RESET(d));
			exit(1);
		}
	} else if (kind == DIAG_WARNING) {
		d->warnings += 1;
	}
}

#define DEFINE_DIAG(name, kind) \
	void name(struct diag *d, u32 offset, u32 length, const char *fmt, ...) \
	{ \
		va_list ap; \
		va_start(ap, fmt); \
		diag_report(d, kind, offset, length, fmt, ap); \
		va_end(ap); \
	}

DEFINE_DIAG(diag_error, DIAG_ERROR)
DEFINE_DIAG(diag_warning, DIAG_WARNING)
DEFINE_DIAG(diag_note, DIAG_NOTE)

/*
 * Optimal string alignment distance: Levenshtein plus transpositions of
 * adjacent characters (so "conut" is one edit away from "count").
 */
u32 diag_edit_distance(const char *a, u32 alen, const char *b, u32 blen, u32 max)
{
	u32 rows[3][64];
	u32 *prev2 = rows[0], *prev = rows[1], *cur = rows[2];

	if (alen > 63 || blen > 63)
		return max + 1;
	if ((alen > blen ? alen - blen : blen - alen) > max)
		return max + 1;

	for (u32 j = 0; j <= blen; j++)
		prev[j] = j;
	for (u32 i = 1; i <= alen; i++) {
		u32 best = cur[0] = i;
		for (u32 j = 1; j <= blen; j++) {
			u32 v = prev[j - 1] + (a[i - 1] != b[j - 1]);
			if (prev[j] + 1 < v)
				v = prev[j] + 1;
			if (cur[j - 1] + 1 < v)
				v = cur[j - 1] + 1;
			if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1] && prev2[j - 2] + 1 < v)
				v = prev2[j - 2] + 1;
			cur[j] = v;
			if (v < best)
				best = v;
		}
		if (best > max)
			return max + 1;
		u32 *t = prev2;
		prev2 = prev;
		prev = cur;
		cur = t;
	}
	return prev[blen];
}
