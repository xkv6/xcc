#define _POSIX_C_SOURCE 200809L /* isatty() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "diag.h"
#include "mem.h"

void diag_init(struct diag *d, const char *filename, const char *source, u32 size)
{
	const char *no_color = getenv("NO_COLOR");

	memset(d, 0, sizeof(*d));
	d->filename = filename;
	d->source = source;
	d->size = size;
	d->max_errors = 20;
	d->color = isatty(STDERR_FILENO) && !(no_color && no_color[0]);
	d->out = stderr;
	d->cache_row = 1;
	d->shown_file = -1;
	d->fcache_file = UINT32_MAX;
}

void diag_free(struct diag *d)
{
	free(d->files);
	free(d->lines);
	d->files = NULL;
	d->lines = NULL;
	d->nfiles = d->nlines = 0;
}

void diag_set_source(struct diag *d, const char *source, u32 size)
{
	d->source = source;
	d->size = size;
	d->cache_offset = 0;
	d->cache_row = 1;
	d->cache_line_start = 0;
}

u32 diag_add_file(struct diag *d, const char *name, const char *text, u32 size, i32 parent, u32 parent_line)
{
	if (d->nfiles == d->capfiles) {
		d->capfiles = d->capfiles ? d->capfiles * 2 : 16;
		d->files = xrealloc(d->files, d->capfiles * sizeof(*d->files));
	}
	d->files[d->nfiles] = (struct diag_file) { name, text, size, parent, parent_line };
	return d->nfiles++;
}

void diag_add_line(struct diag *d, u32 offset, u32 nl, u32 line, u32 file)
{
	if (d->nlines && d->lines[d->nlines - 1].offset == offset) {
		d->lines[d->nlines - 1] = (struct diag_line) { offset, nl, line, file };
		return;
	}
	if (d->nlines == d->caplines) {
		d->caplines = d->caplines ? d->caplines * 2 : 64;
		d->lines = xrealloc(d->lines, d->caplines * sizeof(*d->lines));
	}
	d->lines[d->nlines++] = (struct diag_line) { offset, nl, line, file };
}

/* Row of `offset` in `text` and the offset where its line starts (1-based rows), from a cached position. */
static void locate_in(const char *text, u32 size, u32 offset, u32 *c_offset, u32 *c_row, u32 *c_start,
		      u32 *row, u32 *line_start)
{
	if (offset > size)
		offset = size;
	if (offset < *c_offset) {
		*c_offset = 0;
		*c_row = 1;
		*c_start = 0;
	}
	for (u32 i = *c_offset; i < offset; i++) {
		if (text[i] == '\n') {
			*c_row += 1;
			*c_start = i + 1;
		}
	}
	*c_offset = offset;
	*row = *c_row;
	*line_start = *c_start;
}

#define BOLD(d)   ((d)->color ? "\x1b[1m" : "")
#define RESET(d)  ((d)->color ? "\x1b[0m" : "")
#define GREEN(d)  ((d)->color ? "\x1b[1;32m" : "")

/* "In file included from a.c:3:" for each file around `file`, outermost first (when it changed). */
static void print_include_chain(struct diag *d, i32 file)
{
	if (file == d->shown_file)
		return;
	d->shown_file = file;
	i32 chain[64];
	u32 n = 0;
	for (i32 f = file; f >= 0 && d->files[f].parent >= 0 && n < 64; f = d->files[f].parent)
		chain[n++] = f;
	while (n--) {
		const struct diag_file *f = &d->files[chain[n]];
		fprintf(d->out, "In file included from %s:%u:\n", d->files[f->parent].name, f->parent_line);
	}
}

static void print(struct diag *d, enum diag_kind kind, const char *name, u32 row, const char *text, u32 size,
		  u32 line_start, u32 offset, u32 length, const char *fmt, va_list ap)
{
	static const char *const names[] = { "error", "warning", "note", "fatal error" };
	static const char *const colors[] = { "\x1b[1;31m", "\x1b[1;35m", "\x1b[1;36m", "\x1b[1;31m" };
	u32 column = offset - line_start + 1;

	fprintf(d->out, "%s%s:%u:%u:%s %s%s:%s ", BOLD(d), name, row, column, RESET(d),
		d->color ? colors[kind] : "", names[kind], RESET(d));
	if (d->color && kind != DIAG_NOTE)
		fputs(BOLD(d), d->out);
	vfprintf(d->out, fmt, ap);
	fprintf(d->out, "%s\n", RESET(d));

	/* Source line with the range underlined. */
	u32 line_end = line_start;
	while (line_end < size && text[line_end] != '\n')
		line_end += 1;
	if (!(line_start == line_end && offset >= size)) { /* at end of file on an empty line: nothing to show */
		fprintf(d->out, "%5u | %.*s\n", row, (int)(line_end - line_start), text + line_start);
		fputs("      | ", d->out);
		for (u32 i = line_start; i < offset && i < line_end; i++)
			fputc(text[i] == '\t' ? '\t' : ' ', d->out);
		fprintf(d->out, "%s^", GREEN(d));
		for (u32 i = offset + 1; i < offset + length && i < line_end; i++)
			fputc('~', d->out);
		fprintf(d->out, "%s\n", RESET(d));
	}

	if (kind == DIAG_ERROR || kind == DIAG_FATAL) {
		d->errors += 1;
		if (d->max_errors && d->errors >= d->max_errors) {
			fprintf(d->out, "%s%s:%s %sfatal error:%s too many errors emitted, stopping now\n",
				BOLD(d), name, RESET(d), d->color ? colors[DIAG_ERROR] : "", RESET(d));
			exit(1);
		}
	} else if (kind == DIAG_WARNING) {
		d->warnings += 1;
	}
}

struct source_location diag_location(struct diag *d, u32 offset)
{
	u32 row, line_start;
	locate_in(d->source, d->size, offset, &d->cache_offset, &d->cache_row, &d->cache_line_start, &row, &line_start);
	u32 column = (offset < d->size ? offset : d->size) - line_start + 1;
	if (!d->nlines)
		return (struct source_location) { 0, row, column };
	u32 lo = 0, hi = d->nlines;
	while (hi - lo > 1) {
		u32 mid = (lo + hi) / 2;
		if (d->lines[mid].offset <= offset)
			lo = mid;
		else
			hi = mid;
	}
	const struct diag_line *e = &d->lines[lo];
	return (struct source_location) { e->file, e->line + (row - 1 - e->nl), column };
}

void diag_report(struct diag *d, enum diag_kind kind, u32 offset, u32 length, const char *fmt, va_list ap)
{
	struct source_location loc = diag_location(d, offset);
	if (offset > d->size)
		offset = d->size;
	if (d->nlines)
		print_include_chain(d, (i32)loc.file);
	print(d, kind, d->nlines ? d->files[loc.file].name : d->filename, loc.line,
	      d->source, d->size, offset - loc.column + 1, offset, length, fmt, ap);
}

void diag_report_file(struct diag *d, enum diag_kind kind, u32 file, u32 offset, u32 length, const char *fmt, va_list ap)
{
	const struct diag_file *f = &d->files[file];
	if (d->fcache_file != file) {
		d->fcache_file = file;
		d->fcache_offset = 0;
		d->fcache_row = 1;
		d->fcache_line_start = 0;
	}
	u32 row, line_start;
	locate_in(f->text, f->size, offset, &d->fcache_offset, &d->fcache_row, &d->fcache_line_start, &row, &line_start);
	if (offset > f->size)
		offset = f->size;
	print_include_chain(d, (i32)file);
	print(d, kind, f->name, row, f->text, f->size, line_start, offset, length, fmt, ap);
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
