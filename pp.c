#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "pp.h"
#include "riscv.h"
#include "mem.h"

/*
 * Overview
 *
 * Each file is tokenized on the fly (`lex`), straight from its text. The
 * output is the input text, copied in chunks (`flush`), except where:
 *  - a directive was: its line is left empty (the newline is kept);
 *  - a conditional group was skipped: nothing is copied, and the line map
 *    gets an entry so that later lines keep their numbers;
 *  - a macro was expanded: its invocation is replaced by the expansion,
 *    written token by token with spaces around (so that no two tokens can
 *    run into one).
 *
 * Macro expansion follows the standard algorithm with hide sets (Prosser's):
 * every token carries the set of macros whose expansion produced it, and a
 * macro is not expanded again inside its own expansion. Expansions are
 * pushed on a stack of pending tokens (`pend`), read before the file, so
 * that rescanning sees the rest of the input.
 */

/* ---------------------------------------------------------------- */
/* Files                                                            */
/* ---------------------------------------------------------------- */

struct pp_file {
	char *path;
	char *text;        /* line-spliced, NUL-terminated */
	u32 size;
	u32 *splices;      /* offsets in `text` where a backslash-newline was removed */
	u32 nsplices;
	bool missing;      /* could not be opened (a cached failed lookup) */
	bool once;         /* #pragma once */
	char *guard;       /* the include guard macro, once known */
	u32 index;         /* in the cache */
};

static u32 hash_bytes(const char *s, u32 len)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < len; i++)
		h = (h ^ (u8)s[i]) * 16777619u;
	return h;
}

void pp_cache_init(struct pp_cache *c)
{
	memset(c, 0, sizeof(*c));
	c->table_cap = 64;
	c->table = xcalloc(c->table_cap, sizeof(*c->table));
	pthread_mutex_init(&c->lock, NULL);
}

void pp_cache_free(struct pp_cache *c)
{
	for (u32 i = 0; i < c->nfiles; i++) {
		free(c->files[i]->path);
		free(c->files[i]->text);
		free(c->files[i]->splices);
		free(c->files[i]->guard);
		free(c->files[i]);
	}
	free(c->files);
	free(c->table);
	memset(c, 0, sizeof(*c));
	pthread_mutex_destroy(&c->lock);
}

/* Read a file; remove the backslash-newlines (translation phase 2), remembering where. */
static void load_file(struct pp_file *f)
{
	FILE *fp = fopen(f->path, "rb");
	if (!fp) {
		f->missing = true;
		return;
	}
	usize cap = 4096, n = 0;
	char *buf = xmalloc(cap);
	for (;;) {
		if (n + 4096 + 1 > cap) {
			cap *= 2;
			buf = xrealloc(buf, cap);
		}
		usize got = fread(buf + n, 1, cap - n - 1, fp);
		n += got;
		if (got == 0)
			break;
	}
	fclose(fp);
	if (n >= UINT32_MAX - 1) {
		free(buf);
		f->missing = true;
		return;
	}
	u32 *splices = NULL, nsplices = 0, capsplices = 0;
	usize w = 0, r = 0;
	buf[n] = '\0';
	for (;;) {
		/* Copy up to the next backslash at once (usually there is none). */
		char *bs = memchr(buf + r, '\\', n - r);
		usize stop = bs ? (usize)(bs - buf) : n;
		if (w != r)
			memmove(buf + w, buf + r, stop - r);
		w += stop - r;
		r = stop;
		if (r >= n)
			break;
		if (r + 1 < n && (buf[r + 1] == '\n' || (buf[r + 1] == '\r' && r + 2 < n && buf[r + 2] == '\n'))) {
			r += buf[r + 1] == '\r' ? 3 : 2;
			if (nsplices == capsplices) {
				capsplices = capsplices ? capsplices * 2 : 16;
				splices = xrealloc(splices, capsplices * sizeof(*splices));
			}
			splices[nsplices++] = (u32)w;
			continue;
		}
		buf[w++] = buf[r++];
	}
	buf[w] = '\0';
	f->text = buf;
	f->size = (u32)w;
	f->splices = splices;
	f->nsplices = nsplices;
}

static struct pp_file *cache_get_locked(struct pp_cache *c, const char *path);

/* The file at `path` (read on first use; NULL if it does not exist). Its text never changes once read. */
static struct pp_file *cache_get(struct pp_cache *c, const char *path)
{
	pthread_mutex_lock(&c->lock);
	struct pp_file *f = cache_get_locked(c, path);
	pthread_mutex_unlock(&c->lock);
	return f;
}

static struct pp_file *cache_get_locked(struct pp_cache *c, const char *path)
{
	u32 len = (u32)strlen(path);
	u32 h = hash_bytes(path, len);
	u32 mask = c->table_cap - 1;
	for (u32 i = h & mask;; i = (i + 1) & mask) {
		u32 e = c->table[i];
		if (!e)
			break;
		struct pp_file *f = c->files[e - 1];
		if (strcmp(f->path, path) == 0)
			return f->missing ? NULL : f;
	}
	if (c->nfiles == c->cap) {
		c->cap = c->cap ? c->cap * 2 : 16;
		c->files = xrealloc(c->files, c->cap * sizeof(*c->files));
	}
	struct pp_file *f = xcalloc(1, sizeof(*f));
	f->path = xmalloc(len + 1);
	memcpy(f->path, path, len + 1);
	f->index = c->nfiles;
	load_file(f);
	c->files[c->nfiles++] = f;
	if (2 * c->nfiles > c->table_cap) {
		free(c->table);
		c->table_cap *= 2;
		c->table = xcalloc(c->table_cap, sizeof(*c->table));
		for (u32 k = 0; k < c->nfiles; k++) {
			u32 hk = hash_bytes(c->files[k]->path, (u32)strlen(c->files[k]->path));
			u32 j = hk & (c->table_cap - 1);
			while (c->table[j])
				j = (j + 1) & (c->table_cap - 1);
			c->table[j] = k + 1;
		}
	} else {
		u32 j = h & mask;
		while (c->table[j])
			j = (j + 1) & mask;
		c->table[j] = c->nfiles;
	}
	return f->missing ? NULL : f;
}

static u32 cache_index(struct pp_cache *c, struct pp_file *f)
{
	(void)c;
	return f->index;
}

/* ---------------------------------------------------------------- */
/* Tokens                                                           */
/* ---------------------------------------------------------------- */

enum { PT_EOF, PT_IDENT, PT_NUMBER, PT_STRING, PT_CHAR, PT_PUNCT, PT_OTHER, PT_PLACEMARKER };

enum {
	PF_SPACE = 1,      /* whitespace before it */
	PF_BOL = 2,        /* first on its line */
	PF_NOEXPAND = 4,   /* an identifier that can never be expanded (painted blue) */
	PF_FILE = 8,       /* read from the current file (not from an expansion) */
	PF_PASTE = 16,     /* a `##` of a macro body: the operator */
};

struct hideset {
	u32 macro;
	struct hideset *next;
};

struct ptok {
	const char *text;
	u32 len;
	u32 pos;           /* file tokens: offset in the file; macro bodies: parameter index + 1 */
	u32 line;
	u8 kind;
	u8 flags;
	struct hideset *hs;
};

static bool tok_is_n(const struct ptok *t, const char *s, u32 n)
{
	return t->len == n && t->text[0] == s[0] && (t->kind == PT_PUNCT || t->kind == PT_IDENT) && memcmp(t->text, s, n) == 0;
}

/* Is `t` the punctuator (or identifier) spelled `lit` (a string literal)? */
#define tok_is(t, lit) tok_is_n(t, lit, (u32)sizeof(lit) - 1)

struct tokvec {
	struct ptok *v;
	u32 n, cap;
};

static void tv_push(struct tokvec *tv, struct ptok t)
{
	if (tv->n == tv->cap) {
		tv->cap = tv->cap ? tv->cap * 2 : 16;
		tv->v = xrealloc(tv->v, tv->cap * sizeof(*tv->v));
	}
	tv->v[tv->n++] = t;
}

static void tv_free(struct tokvec *tv)
{
	free(tv->v);
	tv->v = NULL;
	tv->n = tv->cap = 0;
}

/* ---------------------------------------------------------------- */
/* State                                                            */
/* ---------------------------------------------------------------- */

struct name {
	const char *s;
	u32 len;
	u32 hash;
	i32 macro;         /* index in pp->macros, or -1 */
	u32 seen;          /* inclusion + 1 that last recorded a dependency on it */
};

enum { M_OBJECT, M_FUNCTION, M_FILE, M_LINE, M_COUNTER, M_DATE, M_TIME, M_INCLUDE_LEVEL, M_BASE_FILE };

struct macro {
	u32 name;
	u8 kind;
	bool variadic;
	u32 nparams;       /* including __VA_ARGS__ (last) */
	u32 *params;
	struct ptok *body;
	u32 nbody;
	u64 hash;
	u32 file, pos;     /* definition, for notes (file UINT32_MAX: builtin) */
	u32 inc;           /* inclusion that defined it (UINT32_MAX: predefined, command line) */
};

struct cursor {
	u32 pos, line, splice;
	bool bol;
};

enum { G_START, G_OPEN, G_CLOSED, G_NONE };

/* A file being read. */
struct src {
	struct pp_file *f;
	const char *text;
	u32 size;
	const u32 *splices;
	u32 nsplices;
	struct cursor c;
	u32 copy;          /* text copied to the output up to here */
	u32 file;          /* diag file */
	u32 inc;           /* inclusion record */
	u32 cond_base;
	u32 dir;           /* index of the search directory it was found in (UINT32_MAX: none) */
	bool silent;       /* predefined macros, command line: no output */
	u8 guard;          /* include guard detection: G_* */
	u32 guard_name, guard_cond;
	i32 *saved_macros; /* a module: the macros before it (its own are dropped at its end) */
	u32 nsaved;
	char *module;      /* an imported module: its name as imported ("a::b"), until its module line is seen */
	u32 import_pos, import_len; /* (the import, in the parent: for messages) */
	bool named;        /* its module line was seen */
};

enum { C_TRUE, C_SEEKING, C_DONE };

struct cond {
	u8 state;
	bool seen_else;
	u32 file, pos;     /* the #if, for messages */
};

struct pp {
	struct pp_cache *cache;
	const struct pp_options *opt;
	struct diag *d;
	struct arena arena;

	char *out;
	u32 nout, capout;
	u32 out_nl;
	bool last_synthetic;
	bool remap_pending;
	u32 remap_file, remap_line;
	u32 map_file, map_line, map_nl;
	bool mapped;

	struct src *srcs;
	u32 nsrcs, capsrcs;
	struct ptok *pend;
	u32 npend, cappend;
	bool no_file;      /* expanding a macro argument: only the pending tokens */
	u32 consumed;      /* file tokens consumed (by an expansion) end here */
	u32 consumed_line;
	bool consumed_any;
	u32 inv_file, inv_pos, inv_len; /* the outermost invocation, for messages */

	struct cond *conds;
	u32 nconds, capconds;

	struct name *names;
	u32 nnames, capnames;
	u32 *ntable;
	u32 ntable_cap;
	struct macro **macros;
	u32 nmacros, capmacros;
	u32 maybe_macro[256]; /* by first character: bit (length % 32) if some macro (ever) had that shape */

	struct pp_include *incs;
	u32 nincs, capincs;
	u8 *included;      /* per cache file: entered in this translation unit */
	u32 capincluded;

	u32 counter;
	char date[24], time_[24];
	u32 errors;
	bool fatal;        /* stop: the rest would only produce follow-up errors */
	u32 id_defined, id_has_include, id_has_include_next, id_va_args, id_va_opt, id_pragma, id_include_level;
};

/* ---------------------------------------------------------------- */
/* Diagnostics                                                      */
/* ---------------------------------------------------------------- */

static void report(struct pp *pp, enum diag_kind kind, u32 file, u32 pos, u32 len, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (file == UINT32_MAX) /* predefined: no position */
		file = pp->srcs[0].file;
	diag_report_file(pp->d, kind, file, pos, len ? len : 1, fmt, ap);
	va_end(ap);
	if (kind == DIAG_ERROR || kind == DIAG_FATAL)
		pp->errors += 1;
	if (kind == DIAG_FATAL)
		pp->fatal = true;
}

static struct src *top(struct pp *pp)
{
	return &pp->srcs[pp->nsrcs - 1];
}

/* Where a token is, for messages: its own position, or the invocation it came from. */
static void where(struct pp *pp, const struct ptok *t, u32 *file, u32 *pos, u32 *len)
{
	if (t->flags & PF_FILE) {
		*file = top(pp)->file;
		*pos = t->pos;
		*len = t->len;
	} else {
		*file = pp->inv_file;
		*pos = pp->inv_pos;
		*len = pp->inv_len;
	}
}

static void error_tok(struct pp *pp, const struct ptok *t, const char *fmt, ...)
{
	u32 file, pos, len;
	where(pp, t, &file, &pos, &len);
	va_list ap;
	va_start(ap, fmt);
	diag_report_file(pp->d, DIAG_ERROR, file, pos, len ? len : 1, fmt, ap);
	va_end(ap);
	pp->errors += 1;
}

/* ---------------------------------------------------------------- */
/* Names and macros                                                 */
/* ---------------------------------------------------------------- */

static u32 intern(struct pp *pp, const char *s, u32 len)
{
	u32 h = hash_bytes(s, len);
	u32 mask = pp->ntable_cap - 1;
	u32 i = h & mask;
	for (;; i = (i + 1) & mask) {
		u32 e = pp->ntable[i];
		if (!e)
			break;
		const struct name *n = &pp->names[e - 1];
		if (n->hash == h && n->len == len && memcmp(n->s, s, len) == 0)
			return e - 1;
	}
	if (pp->nnames == pp->capnames) {
		pp->capnames = pp->capnames ? pp->capnames * 2 : 1024;
		pp->names = xrealloc(pp->names, pp->capnames * sizeof(*pp->names));
	}
	u32 id = pp->nnames++;
	pp->names[id] = (struct name) { s, len, h, -1, 0 };
	pp->ntable[i] = id + 1;
	if (2 * pp->nnames > pp->ntable_cap) {
		free(pp->ntable);
		pp->ntable_cap *= 2;
		pp->ntable = xcalloc(pp->ntable_cap, sizeof(*pp->ntable));
		for (u32 k = 0; k < pp->nnames; k++) {
			u32 j = pp->names[k].hash & (pp->ntable_cap - 1);
			while (pp->ntable[j])
				j = (j + 1) & (pp->ntable_cap - 1);
			pp->ntable[j] = k + 1;
		}
	}
	return id;
}

static u32 tok_name(struct pp *pp, const struct ptok *t)
{
	return intern(pp, t->text, t->len);
}

static struct macro *macro_of(struct pp *pp, u32 name)
{
	i32 m = pp->names[name].macro;
	return m >= 0 ? pp->macros[m] : NULL;
}

static u32 cur_inc(struct pp *pp)
{
	return top(pp)->inc;
}

/*
 * A lookup of `name` in the current inclusion, as a dependency: the first
 * one of each name is recorded, unless the macro was defined inside the
 * inclusion itself (then the outside cannot affect it).
 */
static struct macro *lookup(struct pp *pp, u32 name, enum pp_dep_kind kind)
{
	struct macro *m = macro_of(pp, name);
	u32 inc = cur_inc(pp);
	struct name *n = &pp->names[name];
	if (n->seen == inc + 1 || top(pp)->silent || inc == 0)
		return m; /* the main file is not a reusable unit: no dependencies */
	n->seen = inc + 1;
	if (m && m->inc != UINT32_MAX && m->inc >= inc)
		return m; /* defined inside this inclusion */
	if (m && m->kind != M_OBJECT && m->kind != M_FUNCTION && m->kind != M_COUNTER)
		return m; /* __FILE__, __LINE__...: not a property of the context */
	struct pp_include *r = &pp->incs[inc];
	if (r->ndeps == r->capdeps) {
		r->capdeps = r->capdeps ? r->capdeps * 2 : 8;
		r->deps = xrealloc(r->deps, r->capdeps * sizeof(*r->deps));
	}
	u8 k = m ? (kind == PP_DEP_TESTED ? PP_DEP_TESTED : PP_DEP_EXPANDED) : (kind == PP_DEP_TESTED ? PP_DEP_TESTED : PP_DEP_ABSENT);
	r->deps[r->ndeps++] = (struct pp_dep) { n->s, n->len, k, m ? (m->kind == M_COUNTER ? UINT64_MAX : m->hash) : 0 };
	return m;
}

static void *alloc(struct pp *pp, usize size)
{
	return arena_alloc(&pp->arena, size ? size : 1, 8);
}

static const char *copy_text(struct pp *pp, const char *s, u32 len)
{
	char *p = alloc(pp, len + 1);
	memcpy(p, s, len);
	p[len] = '\0';
	return p;
}

/* ---------------------------------------------------------------- */
/* Lexing                                                           */
/* ---------------------------------------------------------------- */

static bool is_ident_start(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static bool is_ident_char(char c)
{
	return is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

/* Lines are counted at newlines and at removed backslash-newlines. */
static void pass_splices(struct src *s)
{
	while (s->c.splice < s->nsplices && s->splices[s->c.splice] <= s->c.pos) {
		s->c.splice += 1;
		s->c.line += 1;
	}
}

/*
 * Skip whitespace and comments. With `in_line`, stop at a newline (a
 * directive ends there). Returns whether anything was skipped.
 */
static bool skip_space(struct pp *pp, struct src *s, bool in_line)
{
	const char *t = s->text;
	bool any = false;
	for (;;) {
		char c = t[s->c.pos];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
			s->c.pos++;
		} else if (c == '\n') {
			if (in_line)
				break;
			s->c.pos++;
			s->c.line++;
			s->c.bol = true;
		} else if (c == '/' && t[s->c.pos + 1] == '/') {
			while (t[s->c.pos] && t[s->c.pos] != '\n')
				s->c.pos++;
			if (!t[s->c.pos] && s->c.pos < s->size) {
				s->c.pos++;
				continue;
			}
		} else if (c == '/' && t[s->c.pos + 1] == '*') {
			u32 start = s->c.pos;
			s->c.pos += 2;
			while (s->c.pos < s->size && !(t[s->c.pos] == '*' && t[s->c.pos + 1] == '/')) {
				if (t[s->c.pos] == '\n')
					s->c.line++;
				s->c.pos++;
			}
			if (s->c.pos >= s->size) {
				if (!s->silent)
					report(pp, DIAG_FATAL, s->file, start, 2, "unterminated /* comment");
				s->c.pos = s->size;
			} else {
				s->c.pos += 2;
			}
		} else {
			break;
		}
		any = true;
		pass_splices(s);
	}
	pass_splices(s);
	return any;
}

/* A literal from `start` (its opening quote at `q`) to the closing quote on the same line. */
static u32 scan_quoted(const char *t, u32 q, u32 size)
{
	char quote = t[q];
	u32 i = q + 1;
	while (i < size && t[i] != quote && t[i] != '\n') {
		if (t[i] == '\\' && i + 1 < size && t[i + 1] != '\n')
			i++;
		i++;
	}
	return i < size && t[i] == quote ? i + 1 : 0; /* 0: unterminated */
}

/* The length of the punctuator at `t` (C11 6.4.6), 0 if there is none. */
static u32 punct_length(const char *t)
{
	char c = t[0], n = t[1];
	switch (c) {
	case '[': case ']': case '(': case ')': case '{': case '}': case '~': case '?': case ';': case ',':
		return 1;
	case '.':
		return n == '.' && t[2] == '.' ? 3 : 1;
	case '-':
		return n == '>' || n == '-' || n == '=' ? 2 : 1;
	case '+': case '&': case '|':
		return n == c || n == '=' ? 2 : 1;
	case '*': case '/': case '!': case '=': case '^':
		return n == '=' ? 2 : 1;
	case '<': case '>':
		if (n == c)
			return t[2] == '=' ? 3 : 2;
		return n == '=' || (c == '<' && (n == ':' || n == '%')) ? 2 : 1;
	case '%':
		if (n == ':')
			return t[2] == '%' && t[3] == ':' ? 4 : 2;
		return n == '=' || n == '>' ? 2 : 1;
	case ':':
		return n == '>' || n == ':' ? 2 : 1; /* (`::`: C23, and eXtended C's qualified names) */
	case '#':
		return n == '#' ? 2 : 1;
	default:
		return 0;
	}
}

/* The next token of `s` (PT_EOF at its end). `in_line`: only on the current line (else PT_EOF). */
static struct ptok lex_from(struct pp *pp, struct src *s, bool in_line)
{
	bool space = skip_space(pp, s, in_line);
	struct ptok tok = { 0 };
	const char *t = s->text;
	u32 p = s->c.pos;
	tok.pos = p;
	tok.line = s->c.line;
	tok.text = t + p;
	tok.flags = PF_FILE | (space ? PF_SPACE : 0) | (s->c.bol ? PF_BOL : 0);
	if (p >= s->size || (in_line && t[p] == '\n')) {
		tok.kind = PT_EOF;
		return tok;
	}
	s->c.bol = false;
	char c = t[p];
	u32 e = p + 1;
	if (is_ident_start(c)) {
		while (is_ident_char(t[e]))
			e++;
		/* Encoding prefixes: L"", u"", U"", u8"" (and character constants). */
		bool prefix = (e - p == 1 && (c == 'L' || c == 'u' || c == 'U')) || (e - p == 2 && c == 'u' && t[p + 1] == '8');
		if (prefix && (t[e] == '"' || t[e] == '\'')) {
			u32 end = scan_quoted(t, e, s->size);
			tok.kind = t[e] == '"' ? PT_STRING : PT_CHAR;
			if (!end) {
				end = e + 1;
				tok.kind = PT_OTHER;
			}
			e = end;
		} else {
			tok.kind = PT_IDENT;
		}
	} else if (is_digit(c) || (c == '.' && is_digit(t[p + 1]))) {
		/* A preprocessing number (C11 6.4.8). */
		for (;;) {
			if ((t[e] == '+' || t[e] == '-') && (t[e - 1] == 'e' || t[e - 1] == 'E' || t[e - 1] == 'p' || t[e - 1] == 'P'))
				e++;
			else if (is_ident_char(t[e]) || t[e] == '.')
				e++;
			else
				break;
		}
		tok.kind = PT_NUMBER;
	} else if (c == '"' || c == '\'') {
		u32 end = scan_quoted(t, p, s->size);
		tok.kind = c == '"' ? PT_STRING : PT_CHAR;
		if (!end) { /* left to the lexer to report (it may be in a skipped group) */
			end = p + 1;
			tok.kind = PT_OTHER;
		}
		e = end;
	} else {
		tok.kind = PT_PUNCT;
		e = p + punct_length(t + p);
		if (e == p)
			e = p + 1, tok.kind = PT_OTHER;
	}
	tok.len = e - p;
	s->c.pos = e;
	pass_splices(s);
	/* Digraphs are spelled as the token they stand for. */
	if (tok.kind == PT_PUNCT && tok.len <= 4 && (c == '%' || c == '<' || c == ':')) {
		static const char *const di[][2] = { { "<:", "[" }, { ":>", "]" }, { "<%", "{" }, { "%>", "}" },
						     { "%:", "#" }, { "%:%:", "##" } };
		for (u32 k = 0; k < 6; k++) {
			if (tok.len == strlen(di[k][0]) && memcmp(tok.text, di[k][0], tok.len) == 0) {
				tok.text = di[k][1]; /* copied verbatim when output; this is for the preprocessor */
				tok.len = (u32)strlen(di[k][1]);
				break;
			}
		}
	}
	return tok;
}

/* ---------------------------------------------------------------- */
/* Output                                                           */
/* ---------------------------------------------------------------- */

static void out_reserve(struct pp *pp, u32 n)
{
	if (pp->nout + n + 1 > pp->capout) {
		while (pp->nout + n + 1 > pp->capout)
			pp->capout = pp->capout ? pp->capout * 2 : 65536;
		pp->out = xrealloc(pp->out, pp->capout);
	}
}

static void out_bytes(struct pp *pp, const char *s, u32 n)
{
	out_reserve(pp, n);
	memcpy(pp->out + pp->nout, s, n);
	for (const char *q = s, *end = s + n; (q = memchr(q, '\n', (usize)(end - q))); q++)
		pp->out_nl++;
	pp->nout += n;
}

/* From here on, the output continues at `line` of `file`. */
static void remap(struct pp *pp, u32 file, u32 line)
{
	pp->remap_pending = true;
	pp->remap_file = file;
	pp->remap_line = line;
}

static void apply_remap(struct pp *pp)
{
	if (!pp->remap_pending)
		return;
	pp->remap_pending = false;
	if (pp->mapped && pp->map_file == pp->remap_file && pp->map_line + (pp->out_nl - pp->map_nl) == pp->remap_line)
		return; /* already right */
	diag_add_line(pp->d, pp->nout, pp->out_nl, pp->remap_line, pp->remap_file);
	pp->mapped = true;
	pp->map_file = pp->remap_file;
	pp->map_line = pp->remap_line;
	pp->map_nl = pp->out_nl;
}

/* Copy the text of `s` up to `to`. */
static void flush(struct pp *pp, struct src *s, u32 to)
{
	if (s->silent || to <= s->copy) {
		if (to > s->copy)
			s->copy = to;
		return;
	}
	apply_remap(pp);
	char c = s->text[s->copy];
	if (pp->last_synthetic && c != ' ' && c != '\t' && c != '\n')
		out_bytes(pp, " ", 1);
	pp->last_synthetic = false;
	out_bytes(pp, s->text + s->copy, to - s->copy);
	s->copy = to;
}

/* A token that is not a verbatim copy of the file (from an expansion). */
static void out_token(struct pp *pp, const struct ptok *t)
{
	if (top(pp)->silent)
		return;
	if (pp->nout && pp->out[pp->nout - 1] != ' ' && pp->out[pp->nout - 1] != '\n' && pp->out[pp->nout - 1] != '\t')
		out_bytes(pp, " ", 1);
	out_bytes(pp, t->text, t->len);
	pp->last_synthetic = true;
}

/* ---------------------------------------------------------------- */
/* Reading tokens: pending ones first, then the file                */
/* ---------------------------------------------------------------- */

static void push_pending(struct pp *pp, const struct ptok *t, u32 n)
{
	if (pp->npend + n > pp->cappend) {
		while (pp->npend + n > pp->cappend)
			pp->cappend = pp->cappend ? pp->cappend * 2 : 64;
		pp->pend = xrealloc(pp->pend, pp->cappend * sizeof(*pp->pend));
	}
	for (u32 i = n; i-- > 0;)
		pp->pend[pp->npend++] = t[i];
}

/* The next token; false at the end of the current file (or of an argument). */
static bool next(struct pp *pp, struct ptok *t)
{
	if (pp->npend) {
		*t = pp->pend[--pp->npend];
		return t->kind != PT_EOF;
	}
	if (pp->no_file)
		return false;
	struct src *s = top(pp);
	struct cursor saved = s->c;
	*t = lex_from(pp, s, false);
	if (t->kind == PT_EOF)
		return false;
	if ((t->flags & PF_BOL) && tok_is(t, "#")) {
		/* A directive can't be part of a macro invocation: leave it. */
		s->c = saved;
		t->kind = PT_EOF;
		return false;
	}
	pp->consumed = t->pos + t->len;
	pp->consumed_line = s->c.line;
	pp->consumed_any = true;
	return true;
}

/* Is the next token `(`? (Without consuming it.) */
static bool next_is_lparen(struct pp *pp)
{
	if (pp->npend)
		return tok_is(&pp->pend[pp->npend - 1], "(");
	if (pp->no_file)
		return false;
	struct src *s = top(pp);
	struct cursor saved = s->c;
	struct ptok t = lex_from(pp, s, false);
	s->c = saved;
	return t.kind != PT_EOF && !((t.flags & PF_BOL) && tok_is(&t, "#")) && tok_is(&t, "(");
}

/* ---------------------------------------------------------------- */
/* Hide sets                                                        */
/* ---------------------------------------------------------------- */

static bool hs_has(const struct hideset *hs, u32 m)
{
	for (; hs; hs = hs->next)
		if (hs->macro == m)
			return true;
	return false;
}

static struct hideset *hs_add(struct pp *pp, struct hideset *hs, u32 m)
{
	if (hs_has(hs, m))
		return hs;
	struct hideset *n = alloc(pp, sizeof(*n));
	n->macro = m;
	n->next = hs;
	return n;
}

static struct hideset *hs_union(struct pp *pp, struct hideset *a, const struct hideset *b)
{
	for (; b; b = b->next)
		a = hs_add(pp, a, b->macro);
	return a;
}

static struct hideset *hs_inter(struct pp *pp, const struct hideset *a, const struct hideset *b)
{
	struct hideset *r = NULL;
	for (; a; a = a->next)
		if (hs_has(b, a->macro))
			r = hs_add(pp, r, a->macro);
	return r;
}

/* ---------------------------------------------------------------- */
/* Macro expansion                                                  */
/* ---------------------------------------------------------------- */

static bool expand(struct pp *pp, struct ptok *t, struct macro *m);

/* `#arg`: the spelling of the argument as a string literal (C11 6.10.3.2). */
static struct ptok stringify(struct pp *pp, const struct ptok *a, u32 n, const struct ptok *at)
{
	u32 cap = 3;
	for (u32 i = 0; i < n; i++)
		cap += 2 * a[i].len + 1;
	char *s = alloc(pp, cap);
	u32 k = 0;
	s[k++] = '"';
	for (u32 i = 0; i < n; i++) {
		if (a[i].kind == PT_PLACEMARKER)
			continue;
		if (k > 1 && (a[i].flags & PF_SPACE))
			s[k++] = ' ';
		bool quote = a[i].kind == PT_STRING || a[i].kind == PT_CHAR;
		for (u32 j = 0; j < a[i].len; j++) {
			char c = a[i].text[j];
			if (quote && (c == '"' || c == '\\'))
				s[k++] = '\\';
			s[k++] = c;
		}
	}
	s[k++] = '"';
	s[k] = '\0';
	struct ptok r = { .text = s, .len = k, .kind = PT_STRING, .line = at->line, .flags = at->flags & PF_SPACE };
	return r;
}

/* `a ## b`: one token spelled as both (C11 6.10.3.3). */
static struct ptok paste(struct pp *pp, const struct ptok *a, const struct ptok *b)
{
	if (a->kind == PT_PLACEMARKER)
		return *b;
	if (b->kind == PT_PLACEMARKER)
		return *a;
	u32 len = a->len + b->len;
	char *s = alloc(pp, len + 1);
	memcpy(s, a->text, a->len);
	memcpy(s + a->len, b->text, b->len);
	s[len] = '\0';
	struct src tmp = { .text = s, .size = len, .silent = true };
	struct ptok r = lex_from(pp, &tmp, false);
	if (r.kind == PT_EOF || tmp.c.pos != len || r.len != len) {
		error_tok(pp, a, "pasting formed '%.*s', an invalid preprocessing token", (int)len, s);
		return *a;
	}
	r.flags = a->flags & PF_SPACE;
	r.line = a->line;
	r.pos = 0;
	r.hs = NULL;
	return r;
}

/* Fully macro-expand a list of tokens (an argument), in isolation. */
static void expand_list(struct pp *pp, const struct ptok *in, u32 n, struct tokvec *out)
{
	u32 base = pp->npend;
	bool saved_no_file = pp->no_file;
	struct ptok end = { .kind = PT_EOF };
	push_pending(pp, &end, 1);
	push_pending(pp, in, n);
	pp->no_file = true;
	struct ptok t;
	while (pp->npend > base) {
		t = pp->pend[--pp->npend];
		if (t.kind == PT_EOF)
			break;
		if (t.kind == PT_IDENT && !(t.flags & PF_NOEXPAND)) {
			u32 name = tok_name(pp, &t);
			struct macro *m = lookup(pp, name, PP_DEP_EXPANDED);
			if (m && hs_has(t.hs, (u32)pp->names[name].macro)) {
				t.flags |= PF_NOEXPAND;
			} else if (m && expand(pp, &t, m)) {
				continue;
			}
		}
		tv_push(out, t);
	}
	pp->npend = base;
	pp->no_file = saved_no_file;
}

struct args {
	struct tokvec toks;   /* all argument tokens */
	u32 *start;           /* argument i: toks[start[i] .. start[i + 1]) */
	u32 n;
	struct tokvec *expanded; /* per argument, computed when first needed */
	bool *done;
};

/* The arguments of an invocation, after its `(`; false after an error. */
static bool collect_args(struct pp *pp, struct macro *m, const struct ptok *name, struct args *a, struct ptok *rparen)
{
	struct ptok t;
	u32 depth = 0;
	u32 cap = m->nparams + 2;
	a->start = xmalloc((cap + 1) * sizeof(*a->start));
	a->start[0] = 0;
	a->n = 1;
	for (;;) {
		if (!next(pp, &t)) {
			error_tok(pp, name, "unterminated function-like macro invocation");
			if (m->file != UINT32_MAX)
				report(pp, DIAG_NOTE, m->file, m->pos, pp->names[m->name].len, "macro '%.*s' defined here",
				       (int)pp->names[m->name].len, pp->names[m->name].s);
			return false;
		}
		if (depth == 0 && tok_is(&t, ")")) {
			*rparen = t;
			break;
		}
		if (depth == 0 && tok_is(&t, ",") && !(m->variadic && a->n == m->nparams)) {
			if (a->n == cap) {
				cap *= 2;
				a->start = xrealloc(a->start, (cap + 1) * sizeof(*a->start));
			}
			a->start[a->n++] = a->toks.n;
			continue;
		}
		if (tok_is(&t, "("))
			depth++;
		else if (tok_is(&t, ")"))
			depth--;
		tv_push(&a->toks, t);
	}
	a->start[a->n] = a->toks.n;
	/* `f()` passes one empty argument, which is no argument for `#define f()`. */
	if (m->nparams == 0 && a->n == 1 && a->toks.n == 0)
		a->n = 0;
	/* `g(x)` for `#define g(x, ...)`: the variable arguments are empty. */
	if (m->variadic && a->n == m->nparams - 1) {
		a->start[a->n + 1] = a->start[a->n];
		a->n++;
	}
	if (a->n != m->nparams) {
		error_tok(pp, name, a->n > m->nparams ? "too many arguments provided to function-like macro invocation"
						    : "too few arguments provided to function-like macro invocation");
		if (m->file != UINT32_MAX)
			report(pp, DIAG_NOTE, m->file, m->pos, pp->names[m->name].len, "macro '%.*s' defined here",
			       (int)pp->names[m->name].len, pp->names[m->name].s);
		return false;
	}
	a->expanded = xcalloc(a->n ? a->n : 1, sizeof(*a->expanded));
	a->done = xcalloc(a->n ? a->n : 1, sizeof(*a->done));
	return true;
}

static void args_free(struct args *a)
{
	for (u32 i = 0; a->expanded && i < a->n; i++)
		tv_free(&a->expanded[i]);
	free(a->expanded);
	free(a->done);
	free(a->start);
	tv_free(&a->toks);
}

static const struct tokvec *arg_expanded(struct pp *pp, struct args *a, u32 i)
{
	if (!a->done[i]) {
		a->done[i] = true;
		expand_list(pp, a->toks.v + a->start[i], a->start[i + 1] - a->start[i], &a->expanded[i]);
	}
	return &a->expanded[i];
}

static bool is_param(const struct macro *m, const struct ptok *b)
{
	return m->kind == M_FUNCTION && b->kind == PT_IDENT && b->pos;
}

/* Append argument tokens; the first one takes the spacing of the parameter it replaces. */
static void put_arg(struct tokvec *r, const struct ptok *v, u32 n, const struct ptok *param)
{
	for (u32 i = 0; i < n; i++) {
		struct ptok t = v[i];
		t.flags &= (u8)~(PF_FILE | PF_BOL);
		if (i == 0)
			t.flags = (u8)((t.flags & ~PF_SPACE) | (param->flags & PF_SPACE));
		tv_push(r, t);
	}
}

/* Substitute the parameters in body[from .. to) (C11 6.10.3.1), pastes still to do. */
static void substitute(struct pp *pp, struct macro *m, struct args *a, u32 from, u32 to, struct tokvec *r)
{
	const struct ptok *body = m->body;
	for (u32 i = from; i < to; i++) {
		const struct ptok *b = &body[i];
		bool paste_before = i > from && (body[i - 1].flags & PF_PASTE);
		bool paste_after = i + 1 < to && (body[i + 1].flags & PF_PASTE);
		if (m->kind == M_FUNCTION && tok_is(b, "#") && !(b->flags & PF_PASTE) && i + 1 < to && is_param(m, &body[i + 1])) {
			u32 p = body[i + 1].pos - 1;
			tv_push(r, stringify(pp, a->toks.v + a->start[p], a->start[p + 1] - a->start[p], b));
			i++;
			continue;
		}
		if (m->variadic && b->kind == PT_IDENT && b->len == 10 && memcmp(b->text, "__VA_OPT__", 10) == 0) {
			/* __VA_OPT__(tokens): the tokens if the variable arguments are not empty. */
			u32 j = i + 2, depth = 1;
			while (j < to && depth) {
				if (tok_is(&body[j], "("))
					depth++;
				else if (tok_is(&body[j], ")"))
					depth--;
				j++;
			}
			const struct tokvec *va = arg_expanded(pp, a, m->nparams - 1);
			u32 before = r->n;
			if (va->n)
				substitute(pp, m, a, i + 2, j - 1, r);
			if (r->n == before && (paste_before || (j < to && (body[j].flags & PF_PASTE))))
				tv_push(r, (struct ptok) { .kind = PT_PLACEMARKER });
			else if (r->n > before)
				r->v[before].flags = (u8)((r->v[before].flags & ~PF_SPACE) | (b->flags & PF_SPACE));
			i = j - 1;
			continue;
		}
		if (tok_is(b, ",") && i + 2 < to && (body[i + 1].flags & PF_PASTE) && is_param(m, &body[i + 2])
				&& m->variadic && body[i + 2].pos == m->nparams) {
			/* GNU `, ## __VA_ARGS__`: the comma goes away with empty arguments. */
			u32 p = m->nparams - 1;
			u32 n = a->start[p + 1] - a->start[p];
			if (n) {
				tv_push(r, *b);
				put_arg(r, a->toks.v + a->start[p], n, &body[i + 2]);
			}
			i += 2;
			continue;
		}
		if (is_param(m, b)) {
			u32 p = b->pos - 1;
			if (paste_before || paste_after) {
				u32 n = a->start[p + 1] - a->start[p];
				if (!n)
					tv_push(r, (struct ptok) { .kind = PT_PLACEMARKER, .flags = b->flags & PF_SPACE });
				put_arg(r, a->toks.v + a->start[p], n, b);
			} else {
				const struct tokvec *e = arg_expanded(pp, a, p);
				put_arg(r, e->v, e->n, b);
			}
			continue;
		}
		tv_push(r, *b);
	}
}

/*
 * Expand macro `m` named by `t` (C11 6.10.3.4): its replacement goes on
 * the pending tokens, to be rescanned with the rest of the input. False if
 * it is not an invocation (a function-like macro without `(`).
 */
static bool expand(struct pp *pp, struct ptok *t, struct macro *m)
{
	u32 mid = (u32)pp->names[m->name].macro;
	bool outermost = t->flags & PF_FILE;
	if (outermost) {
		pp->inv_file = top(pp)->file;
		pp->inv_pos = t->pos;
		pp->inv_len = t->len;
	}

	char buf[64];
	struct ptok single = { .kind = PT_NUMBER, .line = t->line, .flags = t->flags & PF_SPACE };
	switch (m->kind) {
	case M_FILE: case M_BASE_FILE: {
		const char *name = pp->d->files[m->kind == M_FILE ? top(pp)->file : pp->srcs[0].file].name;
		u32 n = (u32)strlen(name);
		char *s = alloc(pp, 2 * n + 3);
		u32 k = 0;
		s[k++] = '"';
		for (u32 i = 0; i < n; i++) {
			if (name[i] == '"' || name[i] == '\\')
				s[k++] = '\\';
			s[k++] = name[i];
		}
		s[k++] = '"';
		single.kind = PT_STRING;
		single.text = s;
		single.len = k;
		push_pending(pp, &single, 1);
		return true;
	}
	case M_LINE: case M_COUNTER: case M_INCLUDE_LEVEL: {
		u32 v = m->kind == M_LINE ? t->line /* expansions carry the line of the outermost invocation */
			: m->kind == M_COUNTER ? pp->counter++ : pp->nsrcs - 1;
		int n = snprintf(buf, sizeof(buf), "%u", v);
		single.text = copy_text(pp, buf, (u32)n);
		single.len = (u32)n;
		push_pending(pp, &single, 1);
		return true;
	}
	case M_DATE: case M_TIME:
		single.kind = PT_STRING;
		single.text = m->kind == M_DATE ? pp->date : pp->time_;
		single.len = (u32)strlen(single.text);
		push_pending(pp, &single, 1);
		return true;
	default:
		break;
	}

	struct hideset *hs;
	struct args a = { 0 };
	struct tokvec r = { 0 }, f = { 0 };
	if (m->kind == M_FUNCTION) {
		if (!next_is_lparen(pp))
			return false;
		struct ptok lp, rp;
		next(pp, &lp);
		if (!collect_args(pp, m, t, &a, &rp)) {
			args_free(&a);
			return true; /* reported; the invocation is dropped */
		}
		hs = hs_add(pp, hs_inter(pp, t->hs, rp.hs), mid);
		substitute(pp, m, &a, 0, m->nbody, &r);
	} else {
		hs = hs_add(pp, t->hs, mid);
		substitute(pp, m, &a, 0, m->nbody, &r);
	}

	/* `##` (C11 6.10.3.3), then the placemarkers go. */
	for (u32 i = 0; i < r.n; i++) {
		if ((r.v[i].flags & PF_PASTE) && f.n && i + 1 < r.n) {
			f.v[f.n - 1] = paste(pp, &f.v[f.n - 1], &r.v[i + 1]);
			i++;
			continue;
		}
		tv_push(&f, r.v[i]);
	}
	u32 n = 0;
	for (u32 i = 0; i < f.n; i++) {
		if (f.v[i].kind == PT_PLACEMARKER)
			continue;
		struct ptok x = f.v[i];
		x.hs = hs_union(pp, x.hs ? x.hs : NULL, hs);
		x.line = t->line;
		x.flags &= (u8)~(PF_FILE | PF_BOL | PF_PASTE);
		if (n == 0)
			x.flags = (u8)((x.flags & ~PF_SPACE) | (t->flags & PF_SPACE));
		f.v[n++] = x;
	}
	push_pending(pp, f.v, n);
	tv_free(&r);
	tv_free(&f);
	args_free(&a);
	return true;
}

/* ---------------------------------------------------------------- */
/* #define and #undef                                               */
/* ---------------------------------------------------------------- */

static u64 hash_macro(const struct macro *m)
{
	u64 h = 1469598103934665603ull;
#define MIX(x) (h = (h ^ (u64)(x)) * 1099511628211ull)
	MIX(m->kind);
	MIX(m->nparams);
	MIX(m->variadic);
	for (u32 i = 0; i < m->nbody; i++) {
		const struct ptok *b = &m->body[i];
		MIX(b->kind);
		MIX(b->flags & (PF_SPACE | PF_PASTE));
		MIX(b->pos);
		for (u32 k = 0; k < b->len; k++)
			MIX((u8)b->text[k]);
	}
#undef MIX
	return h ? h : 1;
}

static bool same_definition(const struct macro *a, const struct macro *b)
{
	if (a->kind != b->kind || a->nparams != b->nparams || a->variadic != b->variadic || a->nbody != b->nbody)
		return false;
	for (u32 i = 0; i < a->nparams; i++)
		if (a->params[i] != b->params[i])
			return false;
	for (u32 i = 0; i < a->nbody; i++) {
		const struct ptok *x = &a->body[i], *y = &b->body[i];
		if (x->len != y->len || memcmp(x->text, y->text, x->len) || (i && (x->flags & PF_SPACE) != (y->flags & PF_SPACE)))
			return false;
	}
	return true;
}

static void set_macro(struct pp *pp, u32 name, struct macro *m)
{
	if (pp->nmacros == pp->capmacros) {
		pp->capmacros = pp->capmacros ? pp->capmacros * 2 : 256;
		pp->macros = xrealloc(pp->macros, pp->capmacros * sizeof(*pp->macros));
	}
	pp->macros[pp->nmacros] = m;
	pp->names[name].macro = (i32)pp->nmacros++;
	const struct name *n = &pp->names[name];
	pp->maybe_macro[(u8)n->s[0]] |= 1u << (n->len % 32);
}

/* Read the rest of the directive line. */
static void line_tokens(struct pp *pp, struct src *s, struct tokvec *v)
{
	for (;;) {
		struct ptok t = lex_from(pp, s, true);
		if (t.kind == PT_EOF)
			return;
		tv_push(v, t);
	}
}

static void skip_line(struct pp *pp, struct src *s)
{
	while (lex_from(pp, s, true).kind != PT_EOF)
		;
}

static bool is_builtin(const struct macro *m)
{
	return m && m->kind != M_OBJECT && m->kind != M_FUNCTION;
}

static void do_define(struct pp *pp, struct src *s)
{
	struct ptok name = lex_from(pp, s, true);
	if (name.kind == PT_EOF) {
		report(pp, DIAG_ERROR, s->file, name.pos, 1, "macro name missing");
		return;
	}
	if (name.kind != PT_IDENT) {
		report(pp, DIAG_ERROR, s->file, name.pos, name.len, "macro name must be an identifier");
		skip_line(pp, s);
		return;
	}
	u32 id = tok_name(pp, &name);
	if (id == pp->id_defined) {
		report(pp, DIAG_ERROR, s->file, name.pos, name.len, "'defined' cannot be used as a macro name");
		skip_line(pp, s);
		return;
	}
	struct macro *m = alloc(pp, sizeof(*m));
	memset(m, 0, sizeof(*m));
	m->name = id;
	m->kind = M_OBJECT;
	m->file = s->file;
	m->pos = name.pos;
	m->inc = s->silent ? UINT32_MAX : s->inc;

	u32 params[256], np = 0;
	/* Function-like: `(` right after the name. */
	if (s->text[s->c.pos] == '(') {
		lex_from(pp, s, true);
		m->kind = M_FUNCTION;
		struct ptok p = lex_from(pp, s, true);
		if (!tok_is(&p, ")")) {
			for (;;) {
				if (tok_is(&p, "...")) {
					m->variadic = true;
					params[np++] = pp->id_va_args;
					p = lex_from(pp, s, true);
					if (!tok_is(&p, ")")) {
						report(pp, DIAG_ERROR, s->file, p.pos, p.len, "missing ')' in macro parameter list");
						skip_line(pp, s);
						return;
					}
					break;
				}
				if (p.kind != PT_IDENT) {
					report(pp, DIAG_ERROR, s->file, p.pos, p.len, "invalid token in macro parameter list");
					skip_line(pp, s);
					return;
				}
				u32 pid = tok_name(pp, &p);
				for (u32 k = 0; k < np; k++) {
					if (params[k] == pid) {
						report(pp, DIAG_ERROR, s->file, p.pos, p.len, "duplicate macro parameter name '%.*s'",
						       (int)p.len, p.text);
						skip_line(pp, s);
						return;
					}
				}
				if (np == 255) {
					report(pp, DIAG_ERROR, s->file, p.pos, p.len, "too many macro parameters");
					skip_line(pp, s);
					return;
				}
				params[np++] = pid;
				p = lex_from(pp, s, true);
				if (tok_is(&p, ")"))
					break;
				if (!tok_is(&p, ",")) {
					report(pp, DIAG_ERROR, s->file, p.pos, p.len ? p.len : 1, "expected comma in macro parameter list");
					skip_line(pp, s);
					return;
				}
				p = lex_from(pp, s, true);
			}
		}
	} else if (!(s->text[s->c.pos] == ' ' || s->text[s->c.pos] == '\t' || s->text[s->c.pos] == '\n'
		     || s->text[s->c.pos] == '\r' || s->text[s->c.pos] == '/' || !s->text[s->c.pos])) {
		report(pp, DIAG_WARNING, s->file, s->c.pos, 1, "whitespace required after macro name");
	}
	m->nparams = np;
	m->params = alloc(pp, np * sizeof(*m->params));
	memcpy(m->params, params, np * sizeof(*params));

	struct tokvec body = { 0 };
	line_tokens(pp, s, &body);
	for (u32 i = 0; i < body.n; i++) {
		struct ptok *b = &body.v[i];
		b->flags &= (u8)~(PF_FILE | PF_BOL);
		if (i == 0)
			b->flags &= (u8)~PF_SPACE;
		b->pos = 0;
		if (tok_is(b, "##")) {
			if (i == 0 || i + 1 == body.n) {
				report(pp, DIAG_ERROR, s->file, (u32)(b->text - s->text), 2,
				       "'##' cannot appear at %s of macro expansion", i == 0 ? "start" : "end");
				tv_free(&body);
				return;
			}
			b->flags |= PF_PASTE;
		} else if (b->kind == PT_IDENT) {
			u32 bid = tok_name(pp, b);
			for (u32 k = 0; k < np; k++)
				if (params[k] == bid)
					b->pos = k + 1;
			if (bid == pp->id_va_args && !m->variadic)
				report(pp, DIAG_WARNING, s->file, (u32)(b->text - s->text), b->len,
				       "__VA_ARGS__ can only appear in the expansion of a C99 variadic macro");
		}
	}
	if (m->kind == M_FUNCTION) {
		for (u32 i = 0; i < body.n; i++) {
			if (tok_is(&body.v[i], "#") && !(body.v[i].flags & PF_PASTE)
					&& (i + 1 == body.n || !body.v[i + 1].pos || body.v[i + 1].kind != PT_IDENT)) {
				bool vaopt = i + 1 < body.n && body.v[i + 1].len == 10 && memcmp(body.v[i + 1].text, "__VA_OPT__", 10) == 0;
				if (!vaopt) {
					report(pp, DIAG_ERROR, s->file, (u32)(body.v[i].text - s->text), 1,
					       "'#' is not followed by a macro parameter");
					tv_free(&body);
					return;
				}
			}
		}
	}
	m->nbody = body.n;
	m->body = alloc(pp, body.n * sizeof(*m->body));
	if (body.n)
		memcpy(m->body, body.v, body.n * sizeof(*body.v));
	tv_free(&body);
	m->hash = hash_macro(m);

	struct macro *old = macro_of(pp, id);
	if (old) {
		if (is_builtin(old)) {
			report(pp, DIAG_WARNING, s->file, name.pos, name.len, "redefining builtin macro");
		} else if (!same_definition(old, m)) {
			report(pp, DIAG_WARNING, s->file, name.pos, name.len, "'%.*s' macro redefined", (int)name.len, name.text);
			if (old->file != UINT32_MAX)
				report(pp, DIAG_NOTE, old->file, old->pos, name.len, "previous definition is here");
		}
	}
	set_macro(pp, id, m);
}

static void do_undef(struct pp *pp, struct src *s)
{
	struct ptok name = lex_from(pp, s, true);
	if (name.kind != PT_IDENT) {
		report(pp, DIAG_ERROR, s->file, name.pos, name.len ? name.len : 1,
		       name.kind == PT_EOF ? "macro name missing" : "macro name must be an identifier");
		skip_line(pp, s);
		return;
	}
	u32 id = tok_name(pp, &name);
	struct macro *m = lookup(pp, id, PP_DEP_TESTED);
	if (is_builtin(m))
		report(pp, DIAG_WARNING, s->file, name.pos, name.len, "undefining builtin macro");
	pp->names[id].macro = -1;
	struct ptok extra = lex_from(pp, s, true);
	if (extra.kind != PT_EOF) {
		report(pp, DIAG_WARNING, s->file, extra.pos, extra.len, "extra tokens at end of #undef directive");
		skip_line(pp, s);
	}
}

/* ---------------------------------------------------------------- */
/* #if expressions                                                  */
/* ---------------------------------------------------------------- */

struct pval {
	u64 v;
	bool u;  /* unsigned (uintmax_t) */
};

struct pexpr {
	struct pp *pp;
	const struct ptok *t;
	u32 n, i;
	bool failed;
	u32 file, pos; /* the directive, for messages */
};

static void expr_error(struct pexpr *e, const struct ptok *at, const char *msg)
{
	if (e->failed)
		return;
	e->failed = true;
	if (at && (at->flags & PF_FILE))
		report(e->pp, DIAG_ERROR, e->file, at->pos, at->len, "%s", msg);
	else
		report(e->pp, DIAG_ERROR, e->file, e->pos, 1, "%s", msg);
}

static struct pval expr_cond(struct pexpr *e, bool eval);

static bool parse_ppnumber(const struct ptok *t, struct pval *out)
{
	const char *s = t->text;
	u32 n = t->len, i = 0;
	u64 v = 0;
	u32 base = 10;
	if (n > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		i = 2;
	} else if (n > 1 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
		base = 2;
		i = 2;
	} else if (s[0] == '0') {
		base = 8;
	}
	u32 digits = 0;
	for (; i < n; i++) {
		char c = s[i];
		u32 d = c >= '0' && c <= '9' ? (u32)(c - '0') : c >= 'a' && c <= 'f' ? (u32)(c - 'a' + 10)
			: c >= 'A' && c <= 'F' ? (u32)(c - 'A' + 10) : 99;
		if (c == '\'')
			continue;
		if (d >= base)
			break;
		v = v * base + d;
		digits++;
	}
	if (!digits && base != 8)
		return false;
	bool u = false;
	u32 l = 0;
	for (; i < n; i++) {
		char c = s[i];
		if ((c == 'u' || c == 'U') && !u)
			u = true;
		else if ((c == 'l' || c == 'L') && l < 2)
			l++;
		else
			return false;
	}
	out->v = v;
	out->u = u || v > INT64_MAX;
	return true;
}

static struct pval char_value(struct pexpr *e, const struct ptok *t)
{
	const char *s = t->text;
	u32 i = 0;
	bool wide = false;
	while (s[i] != '\'') {
		wide = true;
		i++;
	}
	i++;
	i64 v = 0;
	u32 count = 0;
	while (i < t->len && s[i] != '\'') {
		u32 c = (u8)s[i++];
		if (c == '\\' && i < t->len) {
			c = (u8)s[i++];
			switch (c) {
			case 'n': c = '\n'; break;
			case 't': c = '\t'; break;
			case 'r': c = '\r'; break;
			case 'a': c = '\a'; break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'v': c = '\v'; break;
			case 'x': {
				u32 x = 0;
				while (i < t->len && strchr("0123456789abcdefABCDEF", s[i]) && s[i])
					x = x * 16 + (u32)(s[i] <= '9' ? s[i] - '0' : (s[i] | 32) - 'a' + 10), i++;
				c = x;
				break;
			}
			default:
				if (c >= '0' && c <= '7') {
					u32 o = c - '0';
					for (u32 k = 0; k < 2 && i < t->len && s[i] >= '0' && s[i] <= '7'; k++)
						o = o * 8 + (u32)(s[i++] - '0');
					c = o;
				}
			}
		}
		v = wide ? (i64)c : (v << 8) | (i64)(c & 0xff);
		count++;
	}
	(void)e;
	if (!wide && count == 1)
		v = (i64)(signed char)v; /* plain char is signed */
	return (struct pval) { (u64)v, false };
}

static struct pval expr_primary(struct pexpr *e, bool eval)
{
	if (e->i >= e->n) {
		expr_error(e, NULL, "expected value in expression");
		return (struct pval) { 0, false };
	}
	const struct ptok *t = &e->t[e->i++];
	struct pval v = { 0, false };
	if (tok_is(t, "(")) {
		v = expr_cond(e, eval);
		if (e->i < e->n && tok_is(&e->t[e->i], ")"))
			e->i++;
		else
			expr_error(e, e->i < e->n ? &e->t[e->i] : t, "missing ')' in expression");
		return v;
	}
	if (tok_is(t, "-") || tok_is(t, "+") || tok_is(t, "~") || tok_is(t, "!")) {
		v = expr_primary(e, eval);
		switch (t->text[0]) {
		case '-': v.v = 0 - v.v; break;
		case '~': v.v = ~v.v; break;
		case '!': v.v = !v.v; v.u = false; break;
		default: break;
		}
		return v;
	}
	if (t->kind == PT_NUMBER) {
		if (!parse_ppnumber(t, &v)) {
			bool fl = memchr(t->text, '.', t->len) || ((t->text[0] != '0' || t->len < 2 || (t->text[1] | 32) != 'x')
				   && (memchr(t->text, 'e', t->len) || memchr(t->text, 'E', t->len)));
			expr_error(e, t, fl ? "floating point literal in preprocessor expression"
					    : "invalid integer constant in preprocessor expression");
		}
		return v;
	}
	if (t->kind == PT_CHAR)
		return char_value(e, t);
	if (t->kind == PT_IDENT) {
		/* `defined` from a macro expansion, and identifiers left after expansion (0). */
		u32 id = tok_name(e->pp, t);
		if (id == e->pp->id_defined) {
			bool paren = e->i < e->n && tok_is(&e->t[e->i], "(");
			if (paren)
				e->i++;
			if (e->i >= e->n || e->t[e->i].kind != PT_IDENT) {
				expr_error(e, t, "macro name missing");
				return v;
			}
			v.v = lookup(e->pp, tok_name(e->pp, &e->t[e->i++]), PP_DEP_TESTED) != NULL;
			if (paren && !(e->i < e->n && tok_is(&e->t[e->i++], ")")))
				expr_error(e, t, "missing ')' after 'defined'");
			return v;
		}
		lookup(e->pp, id, PP_DEP_TESTED);
		if (e->i < e->n && tok_is(&e->t[e->i], "(")) {
			expr_error(e, t, "function-like macro is not defined");
			return v;
		}
		return v;
	}
	expr_error(e, t, "invalid token at start of a preprocessor expression");
	return v;
}

static int bin_prec(const struct ptok *t)
{
	static const struct { const char *op; int prec; } ops[] = {
		{ "*", 10 }, { "/", 10 }, { "%", 10 }, { "+", 9 }, { "-", 9 }, { "<<", 8 }, { ">>", 8 },
		{ "<", 7 }, { ">", 7 }, { "<=", 7 }, { ">=", 7 }, { "==", 6 }, { "!=", 6 }, { "&", 5 },
		{ "^", 4 }, { "|", 3 }, { "&&", 2 }, { "||", 1 },
	};
	if (t->kind != PT_PUNCT)
		return 0;
	for (u32 i = 0; i < sizeof(ops) / sizeof(*ops); i++)
		if (tok_is_n(t, ops[i].op, (u32)strlen(ops[i].op)))
			return ops[i].prec;
	return 0;
}

static struct pval expr_binary(struct pexpr *e, int min, bool eval)
{
	struct pval x = expr_primary(e, eval);
	for (;;) {
		if (e->i >= e->n)
			return x;
		const struct ptok *op = &e->t[e->i];
		int prec = bin_prec(op);
		if (!prec || prec < min)
			return x;
		e->i++;
		if (tok_is(op, "&&") || tok_is(op, "||")) {
			bool is_and = op->text[0] == '&';
			bool short_circuit = is_and ? !x.v : x.v != 0;
			struct pval y = expr_binary(e, prec + 1, eval && !short_circuit);
			x.v = is_and ? (x.v && y.v) : (x.v || y.v);
			x.u = false;
			continue;
		}
		struct pval y = expr_binary(e, prec + 1, eval);
		bool u = x.u || y.u;
		const char *o = op->text;
		u32 ol = op->len;
		if (ol == 1 && (o[0] == '/' || o[0] == '%')) {
			if (!y.v) {
				if (eval)
					expr_error(e, op, o[0] == '/' ? "division by zero in preprocessor expression"
								      : "remainder by zero in preprocessor expression");
				x.v = 0;
			} else if (u) {
				x.v = o[0] == '/' ? x.v / y.v : x.v % y.v;
			} else if ((i64)y.v == -1) {
				x.v = o[0] == '/' ? 0 - x.v : 0;
			} else {
				x.v = (u64)(o[0] == '/' ? (i64)x.v / (i64)y.v : (i64)x.v % (i64)y.v);
			}
			x.u = u;
			continue;
		}
		bool cmp = false;
		switch (o[0]) {
		case '*': x.v *= y.v; break;
		case '+': x.v += y.v; break;
		case '-': x.v -= y.v; break;
		case '&': x.v &= y.v; break;
		case '^': x.v ^= y.v; break;
		case '|': x.v |= y.v; break;
		case '<':
		case '>':
			if (ol == 2 && o[1] == o[0]) { /* shifts */
				u32 sh = y.v >= 64 ? 63 : (u32)y.v;
				if (o[0] == '<')
					x.v <<= sh;
				else
					x.v = x.u ? x.v >> sh : (u64)((i64)x.v >> sh);
				continue;
			}
			cmp = true;
			if (o[0] == '<' && ol == 1)
				x.v = u ? x.v < y.v : (i64)x.v < (i64)y.v;
			else if (o[0] == '<')
				x.v = u ? x.v <= y.v : (i64)x.v <= (i64)y.v;
			else if (ol == 1)
				x.v = u ? x.v > y.v : (i64)x.v > (i64)y.v;
			else
				x.v = u ? x.v >= y.v : (i64)x.v >= (i64)y.v;
			break;
		case '=': x.v = x.v == y.v; cmp = true; break;
		case '!': x.v = x.v != y.v; cmp = true; break;
		}
		x.u = cmp ? false : u;
	}
}

static struct pval expr_cond(struct pexpr *e, bool eval)
{
	struct pval c = expr_binary(e, 1, eval);
	if (e->i < e->n && tok_is(&e->t[e->i], "?")) {
		e->i++;
		struct pval a = expr_cond(e, eval && c.v);
		if (!(e->i < e->n && tok_is(&e->t[e->i], ":"))) {
			expr_error(e, e->i < e->n ? &e->t[e->i] : NULL, "expected ':' in conditional expression");
			return a;
		}
		e->i++;
		struct pval b = expr_cond(e, eval && !c.v);
		struct pval r = c.v ? a : b;
		r.u = a.u || b.u;
		return r;
	}
	return c;
}

static bool resolve_include(struct pp *pp, const char *name, u32 len, bool angled, u32 from_dir, char **path, u32 *dir);

/* `__has_include(...)` in #if: the operand is a header name. */
static bool has_include(struct pp *pp, struct src *s, const struct tokvec *v, u32 *i, bool next_dir, bool *ok)
{
	*ok = false;
	if (*i >= v->n || !tok_is(&v->v[*i], "("))
		return false;
	(*i)++;
	char name[1024];
	u32 n = 0;
	bool angled = false;
	if (*i < v->n && v->v[*i].kind == PT_STRING && v->v[*i].text[0] == '"') {
		n = v->v[*i].len - 2;
		if (n >= sizeof(name))
			return false;
		memcpy(name, v->v[*i].text + 1, n);
		(*i)++;
	} else if (*i < v->n && tok_is(&v->v[*i], "<")) {
		angled = true;
		for ((*i)++; *i < v->n && !tok_is(&v->v[*i], ">"); (*i)++) {
			if (n + v->v[*i].len + 1 >= sizeof(name))
				return false;
			if (n && (v->v[*i].flags & PF_SPACE))
				name[n++] = ' ';
			memcpy(name + n, v->v[*i].text, v->v[*i].len);
			n += v->v[*i].len;
		}
		(*i)++;
	} else {
		return false;
	}
	if (*i >= v->n || !tok_is(&v->v[*i], ")"))
		return false;
	(*i)++;
	*ok = true;
	char *path;
	u32 dir;
	bool found = resolve_include(pp, name, n, angled, next_dir ? s->dir + 1 : 0, &path, &dir);
	if (found)
		free(path);
	return found;
}

/* Evaluate a #if / #elif condition (rest of the line). */
static bool eval_condition(struct pp *pp, struct src *s, struct ptok directive)
{
	struct tokvec raw = { 0 }, pre = { 0 }, ex = { 0 };
	line_tokens(pp, s, &raw);
	if (!raw.n) {
		report(pp, DIAG_ERROR, s->file, directive.pos, directive.len, "#%.*s with no expression",
		       (int)directive.len, directive.text);
		return false;
	}
	/* `defined X`, `defined(X)` and `__has_include` before expansion. */
	for (u32 i = 0; i < raw.n; i++) {
		struct ptok t = raw.v[i];
		u32 id = t.kind == PT_IDENT ? tok_name(pp, &t) : UINT32_MAX;
		if (id == pp->id_defined) {
			u32 j = i + 1;
			bool paren = j < raw.n && tok_is(&raw.v[j], "(");
			if (paren)
				j++;
			if (j >= raw.n || raw.v[j].kind != PT_IDENT) {
				report(pp, DIAG_ERROR, s->file, t.pos, t.len, "macro name missing");
				tv_free(&raw);
				tv_free(&pre);
				return false;
			}
			bool def = lookup(pp, tok_name(pp, &raw.v[j]), PP_DEP_TESTED) != NULL;
			if (paren && !(j + 1 < raw.n && tok_is(&raw.v[j + 1], ")"))) {
				report(pp, DIAG_ERROR, s->file, t.pos, t.len, "missing ')' after 'defined'");
				tv_free(&raw);
				tv_free(&pre);
				return false;
			}
			i = j + (paren ? 1 : 0);
			tv_push(&pre, (struct ptok) { .text = def ? "1" : "0", .len = 1, .kind = PT_NUMBER, .flags = t.flags });
			continue;
		}
		if (id == pp->id_has_include || id == pp->id_has_include_next) {
			u32 j = i + 1;
			bool ok;
			bool found = has_include(pp, s, &raw, &j, id == pp->id_has_include_next, &ok);
			if (!ok) {
				report(pp, DIAG_ERROR, s->file, t.pos, t.len, "expected a header name in '%.*s'", (int)t.len, t.text);
				tv_free(&raw);
				tv_free(&pre);
				return false;
			}
			i = j - 1;
			tv_push(&pre, (struct ptok) { .text = found ? "1" : "0", .len = 1, .kind = PT_NUMBER, .flags = t.flags });
			continue;
		}
		tv_push(&pre, t);
	}
	pp->inv_file = s->file;
	pp->inv_pos = directive.pos;
	pp->inv_len = directive.len;
	expand_list(pp, pre.v, pre.n, &ex);
	struct pexpr e = { pp, ex.v, ex.n, 0, false, s->file, directive.pos };
	struct pval v = expr_cond(&e, true);
	if (!e.failed && e.i < e.n)
		expr_error(&e, &ex.v[e.i], "token is not a valid binary operator in a preprocessor subexpression");
	tv_free(&raw);
	tv_free(&pre);
	tv_free(&ex);
	return !e.failed && v.v != 0;
}

/* ---------------------------------------------------------------- */
/* Conditional groups                                               */
/* ---------------------------------------------------------------- */

static void push_cond(struct pp *pp, u8 state, u32 file, u32 pos)
{
	if (pp->nconds == pp->capconds) {
		pp->capconds = pp->capconds ? pp->capconds * 2 : 16;
		pp->conds = xrealloc(pp->conds, pp->capconds * sizeof(*pp->conds));
	}
	pp->conds[pp->nconds++] = (struct cond) { state, false, file, pos };
}

static bool directive_name_n(const struct ptok *t, const char *name, u32 n)
{
	return t->kind == PT_IDENT && t->len == n && memcmp(t->text, name, n) == 0;
}

#define directive_name(t, lit) directive_name_n(t, lit, (u32)sizeof(lit) - 1)

static void end_guard(struct src *s, u32 cond_index)
{
	if (s->guard == G_OPEN && cond_index == s->guard_cond)
		s->guard = G_CLOSED;
}

/*
 * Skip a group whose condition is false, up to the #elif/#else/#endif
 * that ends it at this level, and act on that directive (which may start
 * another skipped group). Nothing is copied; the line map resumes after.
 */
static void skip_group(struct pp *pp, struct src *s)
{
	u32 depth = 0;
	for (;;) {
		struct ptok t = lex_from(pp, s, false);
		if (t.kind == PT_EOF)
			break; /* "unterminated conditional directive", at the end of the file */
		if (!((t.flags & PF_BOL) && tok_is(&t, "#"))) {
			continue;
		}
		struct ptok d = lex_from(pp, s, true);
		if (directive_name(&d, "if") || directive_name(&d, "ifdef") || directive_name(&d, "ifndef")) {
			depth++;
		} else if (directive_name(&d, "endif")) {
			if (depth) {
				depth--;
			} else {
				end_guard(s, pp->nconds - 1);
				pp->nconds--;
				skip_line(pp, s);
				break;
			}
		} else if (depth == 0 && (directive_name(&d, "elif") || directive_name(&d, "else"))) {
			struct cond *c = &pp->conds[pp->nconds - 1];
			if (s->guard == G_OPEN && pp->nconds - 1 == s->guard_cond)
				s->guard = G_NONE;
			if (c->seen_else) {
				report(pp, DIAG_ERROR, s->file, d.pos, d.len, "#%.*s after #else", (int)d.len, d.text);
				skip_line(pp, s);
				continue;
			}
			if (directive_name(&d, "else")) {
				c->seen_else = true;
				skip_line(pp, s);
				if (c->state == C_SEEKING) {
					c->state = C_TRUE;
					break;
				}
				continue;
			}
			if (c->state == C_SEEKING && eval_condition(pp, s, d)) {
				c->state = C_TRUE;
				break;
			}
			skip_line(pp, s);
			continue;
		}
		skip_line(pp, s);
	}
	s->copy = s->c.pos;
	remap(pp, s->file, s->c.line);
}

/* ---------------------------------------------------------------- */
/* #include                                                         */
/* ---------------------------------------------------------------- */

static u32 ndirs(struct pp *pp)
{
	return pp->opt->ninclude + pp->opt->nsystem;
}

static const char *dir_at(struct pp *pp, u32 i)
{
	return i < pp->opt->ninclude ? pp->opt->include_dirs[i] : pp->opt->system_dirs[i - pp->opt->ninclude];
}

static char *join_path(const char *dir, u32 dlen, const char *name, u32 nlen)
{
	char *p = xmalloc(dlen + nlen + 2);
	u32 k = 0;
	if (dlen) {
		memcpy(p, dir, dlen);
		k = dlen;
		if (p[k - 1] != '/')
			p[k++] = '/';
	}
	memcpy(p + k, name, nlen);
	p[k + nlen] = '\0';
	/* "./x" is "x": one spelling per file in the cache. */
	if (p[0] == '.' && p[1] == '/' && p[2])
		memmove(p, p + 2, strlen(p + 2) + 1);
	return p;
}

/* Find a header: "..." first next to the including file, then the search directories. */
static bool resolve_include(struct pp *pp, const char *name, u32 len, bool angled, u32 from_dir, char **path, u32 *dir)
{
	if (len && name[0] == '/') {
		char *p = join_path("", 0, name, len);
		if (cache_get(pp->cache, p)) {
			*path = p;
			*dir = UINT32_MAX;
			return true;
		}
		free(p);
		return false;
	}
	if (!angled && from_dir == 0) {
		const char *cur = top(pp)->f ? top(pp)->f->path : "";
		const char *slash = strrchr(cur, '/');
		char *p = join_path(cur, slash ? (u32)(slash - cur + 1) : 0, name, len);
		if (cache_get(pp->cache, p)) {
			*path = p;
			*dir = UINT32_MAX;
			return true;
		}
		free(p);
	}
	for (u32 i = from_dir; i < ndirs(pp); i++) {
		const char *d = dir_at(pp, i);
		char *p = join_path(d, (u32)strlen(d), name, len);
		if (cache_get(pp->cache, p)) {
			*path = p;
			*dir = i;
			return true;
		}
		free(p);
	}
	return false;
}

static u32 new_include(struct pp *pp, u32 file, i32 parent, u32 line)
{
	if (pp->nincs == pp->capincs) {
		pp->capincs = pp->capincs ? pp->capincs * 2 : 16;
		pp->incs = xrealloc(pp->incs, pp->capincs * sizeof(*pp->incs));
	}
	pp->incs[pp->nincs] = (struct pp_include) { .file = file, .parent = parent, .line = line };
	return pp->nincs++;
}

static void push_src(struct pp *pp, struct pp_file *f, const char *text, u32 size, u32 file, u32 inc, u32 dir, bool silent)
{
	if (pp->nsrcs == pp->capsrcs) {
		pp->capsrcs = pp->capsrcs ? pp->capsrcs * 2 : 16;
		pp->srcs = xrealloc(pp->srcs, pp->capsrcs * sizeof(*pp->srcs));
	}
	struct src *s = &pp->srcs[pp->nsrcs++];
	memset(s, 0, sizeof(*s));
	s->f = f;
	s->text = text;
	s->size = size;
	s->splices = f ? f->splices : NULL;
	s->nsplices = f ? f->nsplices : 0;
	s->c.line = 1;
	s->c.bol = true;
	s->file = file;
	s->inc = inc;
	s->cond_base = pp->nconds;
	s->dir = dir;
	s->silent = silent;
	s->guard = G_START;
	if (!silent)
		remap(pp, file, 1);
}

/* Make room for cache file `idx` in the "entered in this translation unit" table (and set it). */
static void mark_included(struct pp *pp, u32 idx, bool set)
{
	if (idx >= pp->capincluded) {
		u32 cap = pp->capincluded ? pp->capincluded : 64;
		while (cap <= idx)
			cap *= 2;
		pp->included = xrealloc(pp->included, cap);
		memset(pp->included + pp->capincluded, 0, cap - pp->capincluded);
		pp->capincluded = cap;
	}
	if (set)
		pp->included[idx] = 1;
}

static void do_include(struct pp *pp, struct src *s, struct ptok directive, bool next_dir)
{
	const char *t = s->text;
	char *name = NULL;
	u32 len = 0;
	bool angled = false;
	u32 line = s->c.line;

	/* `<...>` is a header name (raw characters); otherwise tokens, maybe from macros. */
	skip_space(pp, s, true);
	if (t[s->c.pos] == '<') {
		u32 b = s->c.pos + 1, e = b;
		while (e < s->size && t[e] != '>' && t[e] != '\n')
			e++;
		if (t[e] != '>') {
			report(pp, DIAG_ERROR, s->file, s->c.pos, 1, "expected '>'");
			skip_line(pp, s);
			return;
		}
		name = xmalloc(e - b + 1);
		memcpy(name, t + b, e - b);
		len = e - b;
		angled = true;
		s->c.pos = e + 1;
		pass_splices(s);
	} else {
		struct tokvec raw = { 0 }, ex = { 0 };
		line_tokens(pp, s, &raw);
		pp->inv_file = s->file;
		pp->inv_pos = directive.pos;
		pp->inv_len = directive.len;
		expand_list(pp, raw.v, raw.n, &ex);
		if (ex.n >= 1 && ex.v[0].kind == PT_STRING && ex.v[0].text[0] == '"') {
			len = ex.v[0].len - 2;
			name = xmalloc(len + 1);
			memcpy(name, ex.v[0].text + 1, len);
		} else if (ex.n >= 2 && tok_is(&ex.v[0], "<")) {
			angled = true;
			name = xmalloc(1024);
			u32 i;
			for (i = 1; i < ex.n && !tok_is(&ex.v[i], ">") && len + ex.v[i].len + 1 < 1024; i++) {
				if (i > 1 && (ex.v[i].flags & PF_SPACE))
					name[len++] = ' ';
				memcpy(name + len, ex.v[i].text, ex.v[i].len);
				len += ex.v[i].len;
			}
		}
		tv_free(&raw);
		tv_free(&ex);
		if (!name) {
			report(pp, DIAG_ERROR, s->file, directive.pos, directive.len, "expected \"FILENAME\" or <FILENAME>");
			return;
		}
	}
	name[len] = '\0';
	struct ptok extra = lex_from(pp, s, true);
	if (extra.kind != PT_EOF) {
		report(pp, DIAG_WARNING, s->file, extra.pos, extra.len, "extra tokens at end of #include directive");
		skip_line(pp, s);
	}
	s->copy = s->c.pos;

	if (pp->nsrcs > 200) {
		report(pp, DIAG_FATAL, s->file, directive.pos, directive.len, "#include nested too deeply");
		free(name);
		return;
	}
	char *path;
	u32 dir;
	if (!resolve_include(pp, name, len, angled, next_dir && s->dir != UINT32_MAX ? s->dir + 1 : 0, &path, &dir)) {
		u32 at = directive.pos + directive.len;
		while (at < s->size && t[at] != '\n' && t[at] != (angled ? '<' : '"'))
			at++;
		if (at >= s->size || t[at] == '\n')
			at = directive.pos;
		report(pp, DIAG_FATAL, s->file, at, len + 2, "'%s' file not found", name);
		free(name);
		return;
	}
	free(name);
	struct pp_file *f = cache_get(pp->cache, path);
	free(path);
	u32 idx = cache_index(pp->cache, f);
	mark_included(pp, idx, false);

	/* Not entered again: #pragma once, or an include guard that is defined. */
	pthread_mutex_lock(&pp->cache->lock);
	bool once = f->once;
	const char *guard = f->guard; /* (set once, never changed) */
	pthread_mutex_unlock(&pp->cache->lock);
	bool skip = once && pp->included[idx];
	if (!skip && guard && lookup(pp, intern(pp, guard, (u32)strlen(guard)), PP_DEP_TESTED))
		skip = true;
	if (skip) {
		u32 r = new_include(pp, s->file, (i32)s->inc, line);
		pp->incs[r].skipped = true;
		pp->incs[r].file = UINT32_MAX;
		pp->incs[r].path = f->path;
		return;
	}
	mark_included(pp, idx, true);
	u32 file = diag_add_file(pp->d, f->path, f->text, f->size, (i32)s->file, line);
	u32 inc = new_include(pp, file, (i32)s->inc, line);
	pp->incs[inc].path = f->path;
	push_src(pp, f, f->text, f->size, file, inc, dir, false);
}

/* ---------------------------------------------------------------- */
/* Other directives                                                 */
/* ---------------------------------------------------------------- */

/* `#pragma once`, or the text of a _Pragma: other pragmas are ignored for now. */
static void do_pragma_text(struct pp *pp, struct src *s, const char *text, u32 len)
{
	(void)pp;
	while (len && (*text == ' ' || *text == '\t')) {
		text++;
		len--;
	}
	while (len && (text[len - 1] == ' ' || text[len - 1] == '\t'))
		len--;
	if (len == 4 && memcmp(text, "once", 4) == 0 && s->f) {
		pthread_mutex_lock(&pp->cache->lock);
		s->f->once = true;
		pthread_mutex_unlock(&pp->cache->lock);
	}
}

static void do_line(struct pp *pp, struct src *s, struct ptok directive)
{
	struct tokvec raw = { 0 }, ex = { 0 };
	line_tokens(pp, s, &raw);
	pp->inv_file = s->file;
	pp->inv_pos = directive.pos;
	pp->inv_len = directive.len;
	expand_list(pp, raw.v, raw.n, &ex);
	struct pval v;
	if (!ex.n || ex.v[0].kind != PT_NUMBER || !parse_ppnumber(&ex.v[0], &v) || ex.v[0].text[0] < '0'
			|| ex.v[0].text[0] > '9' || v.v == 0 || v.v > 2147483647u) {
		report(pp, DIAG_ERROR, s->file, directive.pos, directive.len, "#line directive requires a positive integer argument");
	} else {
		if (ex.n > 1 && ex.v[1].kind == PT_STRING && ex.v[1].text[0] == '"') {
			const struct diag_file *cur = &pp->d->files[s->file];
			const char *name = copy_text(pp, ex.v[1].text + 1, ex.v[1].len - 2);
			s->file = diag_add_file(pp->d, name, cur->text, cur->size, cur->parent, cur->parent_line);
		}
		s->c.line = (u32)v.v - 1; /* the next line is v */
	}
	tv_free(&raw);
	tv_free(&ex);
}

/* A directive: the `#` at the start of a line has been read. */
static void directive(struct pp *pp, struct src *s, struct ptok hash)
{
	flush(pp, s, hash.pos);
	struct ptok d = lex_from(pp, s, true);
	if (d.kind == PT_EOF) {
		s->copy = s->c.pos;
		return; /* the null directive */
	}

	/* Include guard: `#ifndef X` must come first, and nothing after its #endif. */
	bool guard_start = s->guard == G_START && directive_name(&d, "ifndef");
	if (s->guard == G_START && !guard_start)
		s->guard = G_NONE;
	else if (s->guard == G_CLOSED)
		s->guard = G_NONE;

	if (directive_name(&d, "define")) {
		do_define(pp, s);
	} else if (directive_name(&d, "undef")) {
		do_undef(pp, s);
	} else if (directive_name(&d, "include")) {
		do_include(pp, s, d, false);
		return;
	} else if (directive_name(&d, "include_next")) {
		do_include(pp, s, d, true);
		return;
	} else if (directive_name(&d, "ifdef") || directive_name(&d, "ifndef")) {
		struct ptok n = lex_from(pp, s, true);
		bool def = false;
		if (n.kind != PT_IDENT) {
			report(pp, DIAG_ERROR, s->file, n.kind == PT_EOF ? d.pos : n.pos, n.kind == PT_EOF ? d.len : n.len,
			       n.kind == PT_EOF ? "macro name missing" : "macro name must be an identifier");
		} else {
			u32 id = tok_name(pp, &n);
			def = lookup(pp, id, PP_DEP_TESTED) != NULL;
			if (guard_start) {
				s->guard = G_OPEN;
				s->guard_name = id;
				s->guard_cond = pp->nconds;
			}
		}
		struct ptok extra = lex_from(pp, s, true);
		if (extra.kind != PT_EOF) {
			report(pp, DIAG_WARNING, s->file, extra.pos, extra.len, "extra tokens at end of #%.*s directive",
			       (int)d.len, d.text);
			skip_line(pp, s);
		}
		bool cond = directive_name(&d, "ifdef") ? def : !def;
		push_cond(pp, cond ? C_TRUE : C_SEEKING, s->file, d.pos);
		if (!cond) {
			skip_group(pp, s);
			return;
		}
	} else if (directive_name(&d, "if")) {
		bool cond = eval_condition(pp, s, d);
		push_cond(pp, cond ? C_TRUE : C_SEEKING, s->file, d.pos);
		if (!cond) {
			skip_group(pp, s);
			return;
		}
	} else if (directive_name(&d, "elif") || directive_name(&d, "else")) {
		if (pp->nconds <= s->cond_base) {
			report(pp, DIAG_ERROR, s->file, d.pos, d.len, "#%.*s without #if", (int)d.len, d.text);
			skip_line(pp, s);
		} else {
			struct cond *c = &pp->conds[pp->nconds - 1];
			if (c->seen_else) {
				report(pp, DIAG_ERROR, s->file, d.pos, d.len, "#%.*s after #else", (int)d.len, d.text);
				skip_line(pp, s);
			} else {
				/* The group before was taken: everything up to #endif is skipped. */
				if (s->guard == G_OPEN && pp->nconds - 1 == s->guard_cond)
					s->guard = G_NONE;
				c->seen_else = directive_name(&d, "else");
				c->state = C_DONE;
				skip_line(pp, s);
				skip_group(pp, s);
				return;
			}
		}
	} else if (directive_name(&d, "endif")) {
		if (pp->nconds <= s->cond_base) {
			report(pp, DIAG_ERROR, s->file, d.pos, d.len, "#endif without #if");
		} else {
			end_guard(s, pp->nconds - 1);
			pp->nconds--;
		}
		struct ptok extra = lex_from(pp, s, true);
		if (extra.kind != PT_EOF) {
			report(pp, DIAG_WARNING, s->file, extra.pos, extra.len, "extra tokens at end of #endif directive");
			skip_line(pp, s);
		}
	} else if (directive_name(&d, "line")) {
		do_line(pp, s, d);
	} else if (directive_name(&d, "error") || directive_name(&d, "warning")) {
		skip_space(pp, s, true);
		u32 b = s->c.pos;
		skip_line(pp, s);
		u32 e = s->c.pos;
		while (e > b && (s->text[e - 1] == ' ' || s->text[e - 1] == '\t' || s->text[e - 1] == '\r'))
			e--;
		bool err = directive_name(&d, "error");
		report(pp, err ? DIAG_ERROR : DIAG_WARNING, s->file, d.pos, d.len, "%.*s", (int)(e - b), s->text + b);
	} else if (directive_name(&d, "pragma")) {
		skip_space(pp, s, true);
		u32 b = s->c.pos;
		skip_line(pp, s);
		do_pragma_text(pp, s, s->text + b, s->c.pos - b);
	} else if (directive_name(&d, "ident") || directive_name(&d, "sccs")) {
		skip_line(pp, s);
	} else {
		report(pp, DIAG_ERROR, s->file, d.pos, d.len, "invalid preprocessing directive");
		skip_line(pp, s);
	}
	s->copy = s->c.pos;
	remap(pp, s->file, s->c.line);
}

/* `_Pragma("...")` (C11 6.10.9): the string, destringized, is a #pragma. */
static void do_pragma_operator(struct pp *pp, struct ptok *kw)
{
	struct ptok lp, str, rp;
	if (!next(pp, &lp) || !tok_is(&lp, "(") || !next(pp, &str) || str.kind != PT_STRING || !next(pp, &rp)
			|| !tok_is(&rp, ")")) {
		error_tok(pp, kw, "_Pragma takes a parenthesized string literal");
		return;
	}
	char buf[256];
	u32 n = 0;
	u32 b = str.text[0] == '"' ? 1 : (u32)(strchr(str.text, '"') - str.text) + 1;
	for (u32 i = b; i + 1 < str.len && n + 1 < sizeof(buf); i++) {
		if (str.text[i] == '\\' && (str.text[i + 1] == '"' || str.text[i + 1] == '\\'))
			i++;
		buf[n++] = str.text[i];
	}
	do_pragma_text(pp, top(pp), buf, n);
}

/* ---------------------------------------------------------------- */
/* Files: entering and leaving                                      */
/* ---------------------------------------------------------------- */

static void finish_src(struct pp *pp)
{
	struct src *s = top(pp);
	flush(pp, s, s->size);
	while (pp->nconds > s->cond_base) {
		struct cond *c = &pp->conds[--pp->nconds];
		report(pp, DIAG_ERROR, c->file, c->pos, 2, "unterminated conditional directive");
	}
	if (s->guard == G_CLOSED && s->f) {
		pthread_mutex_lock(&pp->cache->lock);
		if (!s->f->guard) {
			const struct name *n = &pp->names[s->guard_name];
			char *g = xmalloc(n->len + 1);
			memcpy(g, n->s, n->len);
			g[n->len] = '\0';
			s->f->guard = g;
		}
		pthread_mutex_unlock(&pp->cache->lock);
	}
	if (s->module) {
		if (!s->named)
			report(pp, DIAG_ERROR, pp->srcs[pp->nsrcs - 2].file, s->import_pos, s->import_len,
			       "'%s' has no 'module %s;' line", s->f->path, s->module);
		free(s->module);
	}
	if (s->saved_macros) {
		/* a module exports no macros: those it defined itself go (those of the C headers it included stay, like their guards) */
		for (u32 i = 0; i < pp->nnames; i++) {
			i32 m = pp->names[i].macro;
			if (m >= 0 && pp->macros[m]->inc == s->inc)
				pp->names[i].macro = i < s->nsaved ? s->saved_macros[i] : -1;
		}
		free(s->saved_macros);
	}
	pp->nsrcs--;
	if (pp->nsrcs && !s->silent) {
		struct src *parent = top(pp);
		/* The parent continues after its #include line (with that line's newline). */
		remap(pp, parent->file, parent->c.line);
	}
}

/* eXtended C files (.xc): `import a::b [as x];` and `module a::b;` lines. */
static bool is_extended(const struct src *s)
{
	if (!s->f)
		return false;
	usize n = strlen(s->f->path);
	return n > 3 && strcmp(s->f->path + n - 3, ".xc") == 0;
}

/*
 * `import a::b [as x];` reads the module a/b.xc (searched like
 * "a/b.xc", once per translation unit) right after the statement, which
 * the parser reads too: it takes only the module's declarations. A
 * module names itself with `module a::b;` (checked against the import);
 * an import of a module being imported is a cycle. The rest of the line
 * is not touched.
 */
static void module_line(struct pp *pp, struct src *s, struct ptok kw)
{
	bool import = tok_is(&kw, "import");
	char path[1024], name[1024];
	u32 n = 0, nn = 0;
	bool ok = true;
	struct ptok t = lex_from(pp, s, true);
	for (;;) {
		if (t.kind != PT_IDENT || n + t.len + 5 >= sizeof(path)) {
			ok = false;
			break;
		}
		memcpy(path + n, t.text, t.len);
		memcpy(name + nn, t.text, t.len);
		n += t.len;
		nn += t.len;
		t = lex_from(pp, s, true);
		if (!tok_is(&t, "::"))
			break;
		path[n++] = '/';
		name[nn++] = ':';
		name[nn++] = ':';
		t = lex_from(pp, s, true);
	}
	name[nn] = '\0';
	if (ok && import && tok_is(&t, "as")) {
		t = lex_from(pp, s, true);
		ok = t.kind == PT_IDENT;
		t = lex_from(pp, s, true);
	}
	if (!ok || !tok_is(&t, ";")) {
		/* (the parser reports it, with the statement) */
		return;
	}
	if (!import) {
		/* a module naming itself: as it was imported? */
		if (s->module && !s->named && strcmp(s->module, name) != 0)
			report(pp, DIAG_ERROR, s->file, kw.pos, t.pos + 1 - kw.pos, "module '%s' is imported as '%s' (from its path)",
			       name, s->module);
		s->named = true;
		return;
	}
	memcpy(path + n, ".xc", 4);
	n += 3;
	char *found;
	u32 dir;
	if (!resolve_include(pp, path, n, false, 0, &found, &dir)) {
		if (import)
			report(pp, DIAG_FATAL, s->file, kw.pos, t.pos + 1 - kw.pos, "module not found (no '%s' in the include path)", path);
		return;
	}
	struct pp_file *f = cache_get(pp->cache, found);
	free(found);
	for (u32 i = 0; i < pp->nsrcs; i++) {
		if (pp->srcs[i].f == f) {
			report(pp, DIAG_FATAL, s->file, kw.pos, t.pos + 1 - kw.pos, "import cycle: '%s' is already being imported%s", name,
			       i == 0 ? " (it is the file being compiled)" : "");
			return;
		}
	}
	u32 idx = cache_index(pp->cache, f);
	mark_included(pp, idx, false);
	if (pp->included[idx])
		return;
	mark_included(pp, idx, true);
	u32 import_pos = kw.pos, import_len = t.pos + 1 - kw.pos;
	flush(pp, s, t.pos + 1);
	u32 line = s->c.line;
	u32 file = diag_add_file(pp->d, f->path, f->text, f->size, (i32)s->file, line);
	u32 inc = new_include(pp, file, (i32)s->inc, line);
	pp->incs[inc].path = f->path;
	i32 *saved = xmalloc((pp->nnames + 1) * sizeof(i32));
	for (u32 i = 0; i < pp->nnames; i++)
		saved[i] = pp->names[i].macro;
	u32 nsaved = pp->nnames;
	push_src(pp, f, f->text, f->size, file, inc, dir, false);
	struct src *m = top(pp);
	m->saved_macros = saved;
	m->nsaved = nsaved;
	m->module = xmalloc(nn + 1);
	memcpy(m->module, name, nn + 1);
	m->import_pos = import_pos;
	m->import_len = import_len;
}

/* Process the top source to its end (and the files it includes). */
static void run(struct pp *pp, u32 until)
{
	while (pp->nsrcs > until && !pp->fatal) {
		struct src *s = top(pp);
		struct ptok t;
		if (pp->npend) {
			t = pp->pend[--pp->npend];
		} else {
			t = lex_from(pp, s, false);
			if (t.kind == PT_EOF) {
				finish_src(pp);
				continue;
			}
			if ((t.flags & PF_BOL) && tok_is(&t, "#")) {
				directive(pp, s, t);
				continue;
			}
			if (s->guard == G_START || s->guard == G_CLOSED)
				s->guard = G_NONE;
			if ((t.flags & PF_BOL) && t.kind == PT_IDENT && (tok_is(&t, "import") || tok_is(&t, "module"))
					&& is_extended(s)) {
				module_line(pp, s, t);
				continue;
			}
		}
		if (t.kind == PT_IDENT && !(t.flags & PF_NOEXPAND)
				&& (s->inc != 0 || (pp->maybe_macro[(u8)t.text[0]] >> (t.len % 32) & 1)
				    || (t.len == 7 && t.text[0] == '_'))) {
			/* (In the main file, names that can't be macros are not even looked up.) */
			u32 name = tok_name(pp, &t);
			if (name == pp->id_pragma) {
				if (t.flags & PF_FILE)
					flush(pp, s, t.pos);
				do_pragma_operator(pp, &t);
				if (pp->consumed_any) {
					s->copy = pp->consumed;
					pp->consumed_any = false;
				}
				continue;
			}
			struct macro *m = lookup(pp, name, PP_DEP_ABSENT);
			if (m && hs_has(t.hs, (u32)pp->names[name].macro)) {
				t.flags |= PF_NOEXPAND;
			} else if (m) {
				if (t.flags & PF_FILE)
					flush(pp, s, t.pos);
				pp->consumed_any = false;
				if (expand(pp, &t, m)) {
					if (t.flags & PF_FILE)
						s->copy = t.pos + t.len;
					if (pp->consumed_any) {
						/* The invocation went on with file tokens (maybe on later lines). */
						s->copy = pp->consumed;
						remap(pp, s->file, pp->consumed_line);
						pp->consumed_any = false;
					}
					continue;
				}
			}
		}
		/* File tokens stay where they are: the text is copied in chunks, up to the
		 * next expansion or directive (or the end of the file). */
		if (!(t.flags & PF_FILE))
			out_token(pp, &t);
	}
}

/* ---------------------------------------------------------------- */
/* Predefined macros                                                */
/* ---------------------------------------------------------------- */

static const char predefined[] =
	"#define __STDC__ 1\n"
	"#define __STDC_VERSION__ 201112L\n"
	"#define __STDC_UTF_16__ 1\n"
	"#define __STDC_UTF_32__ 1\n"
	"#define __STDC_NO_COMPLEX__ 1\n"
	"#define __STDC_NO_THREADS__ 1\n"
	"#define __xcc__ 1\n"
	"#define __ATOMIC_RELAXED 0\n"
	"#define __ATOMIC_CONSUME 1\n"
	"#define __ATOMIC_ACQUIRE 2\n"
	"#define __ATOMIC_RELEASE 3\n"
	"#define __ATOMIC_ACQ_REL 4\n"
	"#define __ATOMIC_SEQ_CST 5\n"
	"#define __ELF__ 1\n"
	"#define __LP64__ 1\n"
	"#define _LP64 1\n"
	"#define __CHAR_BIT__ 8\n"
	"#define __SIZEOF_SHORT__ 2\n"
	"#define __SIZEOF_INT__ 4\n"
	"#define __SIZEOF_LONG__ 8\n"
	"#define __SIZEOF_LONG_LONG__ 8\n"
	"#define __SIZEOF_POINTER__ 8\n"
	"#define __SIZEOF_FLOAT__ 4\n"
	"#define __SIZEOF_DOUBLE__ 8\n"
	"#define __SIZEOF_LONG_DOUBLE__ 16\n"
	"#define __SIZEOF_SIZE_T__ 8\n"
	"#define __SIZEOF_WCHAR_T__ 4\n"
	"#define __SIZEOF_PTRDIFF_T__ 8\n"
	"#define __ORDER_LITTLE_ENDIAN__ 1234\n"
	"#define __ORDER_BIG_ENDIAN__ 4321\n"
	"#define __BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__\n"
	"#define __SIZE_TYPE__ unsigned long\n"
	"#define __PTRDIFF_TYPE__ long\n"
	"#define __WCHAR_TYPE__ int\n"
	"#define __CHAR16_TYPE__ unsigned short\n"
	"#define __CHAR32_TYPE__ unsigned int\n"
	"#define __INTMAX_TYPE__ long\n"
	"#define __UINTMAX_TYPE__ unsigned long\n"
	"#define __INTPTR_TYPE__ long\n"
	"#define __UINTPTR_TYPE__ unsigned long\n"
	"#define __SCHAR_MAX__ 127\n"
	"#define __SHRT_MAX__ 32767\n"
	"#define __INT_MAX__ 2147483647\n"
	"#define __LONG_MAX__ 9223372036854775807L\n"
	"#define __LONG_LONG_MAX__ 9223372036854775807LL\n"
	"#define __WCHAR_MAX__ 2147483647\n"
	"#define __SIZE_MAX__ 18446744073709551615UL\n"
	"#define __INTMAX_MAX__ 9223372036854775807L\n"
	"#define __PTRDIFF_MAX__ 9223372036854775807L\n";

static const char predefined_x86[] =
	"#define __x86_64__ 1\n"
	"#define __x86_64 1\n"
	"#define __amd64__ 1\n"
	"#define __amd64 1\n";

static const char predefined_riscv[] =
	"#define __riscv 1\n"
	"#define __riscv_xlen 64\n"
	"#define __riscv_float_abi_soft 1\n";

static const char predefined_linux[] =
	"#define __linux__ 1\n"
	"#define __linux 1\n"
	"#define __gnu_linux__ 1\n"
	"#define __unix__ 1\n"
	"#define __unix 1\n";

static void define_builtin(struct pp *pp, const char *name, u8 kind)
{
	struct macro *m = alloc(pp, sizeof(*m));
	memset(m, 0, sizeof(*m));
	m->name = intern(pp, name, (u32)strlen(name));
	m->kind = kind;
	m->file = UINT32_MAX;
	m->inc = UINT32_MAX;
	set_macro(pp, m->name, m);
}

/* Run some text (predefined macros, -D) as a silent source. */
static void run_text(struct pp *pp, const char *name, const char *text, u32 size)
{
	u32 file = diag_add_file(pp->d, name, text, size, -1, 0);
	push_src(pp, NULL, text, size, file, 0, UINT32_MAX, true);
	run(pp, pp->nsrcs - 1);
}

bool pp_run(struct pp_cache *c, const struct pp_options *o, const char *path, struct diag *d, struct pp_result *out)
{
	struct pp pp;
	memset(&pp, 0, sizeof(pp));
	pp.cache = c;
	pp.opt = o;
	pp.d = d;
	pp.arena = arena_init(1 << 16);
	pp.ntable_cap = 1024;
	pp.ntable = xcalloc(pp.ntable_cap, sizeof(*pp.ntable));
	pp.id_defined = intern(&pp, "defined", 7);
	pp.id_has_include = intern(&pp, "__has_include", 13);
	pp.id_has_include_next = intern(&pp, "__has_include_next", 18);
	pp.id_va_args = intern(&pp, "__VA_ARGS__", 11);
	pp.id_va_opt = intern(&pp, "__VA_OPT__", 10);
	pp.id_pragma = intern(&pp, "_Pragma", 7);
	memset(out, 0, sizeof(*out));

	time_t now = time(NULL);
	struct tm tm_now;
	struct tm *tm = localtime_r(&now, &tm_now); /* (not localtime: build threads run this at once) */
	static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
					      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	if (tm) {
		snprintf(pp.date, sizeof(pp.date), "\"%s %2d %d\"", months[tm->tm_mon % 12], tm->tm_mday, tm->tm_year + 1900);
		snprintf(pp.time_, sizeof(pp.time_), "\"%02d:%02d:%02d\"", tm->tm_hour, tm->tm_min, tm->tm_sec);
	} else {
		strcpy(pp.date, "\"??? ?? ????\"");
		strcpy(pp.time_, "\"??:??:??\"");
	}

	struct pp_file *f = cache_get(c, path);
	if (!f) {
		fprintf(stderr, "xcc: error: cannot open '%s': %s\n", path, strerror(errno ? errno : ENOENT));
		free(pp.ntable);
		arena_deinit(&pp.arena);
		out->text = xcalloc(1, 1);
		return false;
	}

	/* The main file's inclusion record comes first; predefined text runs inside it, silently. */
	u32 main_file = diag_add_file(d, f->path, f->text, f->size, -1, 0);
	pp.incs = NULL;
	new_include(&pp, main_file, -1, 0);
	pp.incs[0].path = f->path;
	pp.srcs = xmalloc(16 * sizeof(*pp.srcs));
	pp.capsrcs = 16;
	push_src(&pp, f, f->text, f->size, main_file, 0, UINT32_MAX, false);
	pp.remap_pending = false;

	define_builtin(&pp, "__FILE__", M_FILE);
	define_builtin(&pp, "__LINE__", M_LINE);
	define_builtin(&pp, "__COUNTER__", M_COUNTER);
	define_builtin(&pp, "__DATE__", M_DATE);
	define_builtin(&pp, "__TIME__", M_TIME);
	define_builtin(&pp, "__INCLUDE_LEVEL__", M_INCLUDE_LEVEL);
	define_builtin(&pp, "__BASE_FILE__", M_BASE_FILE);
	run_text(&pp, "<built-in>", predefined, sizeof(predefined) - 1);
	const char *target = o->riscv ? predefined_riscv : predefined_x86;
	run_text(&pp, "<built-in>", target, (u32)strlen(target));
	if (o->riscv) {
		if (!(o->riscv_features & RV_A)) {
			static const char no_atomics[] = "#define __STDC_NO_ATOMICS__ 1\n";
			run_text(&pp, "<built-in>", no_atomics, sizeof(no_atomics) - 1);
		}
		static const struct { u32 bit; const char *text; } features[] = {
			{ RV_M, "#define __riscv_mul 1\n#define __riscv_div 1\n#define __riscv_m 2000000\n" },
			{ RV_A, "#define __riscv_a 2001000\n#define __riscv_atomic 1\n" },
			{ RV_C, "#define __riscv_c 2000000\n#define __riscv_compressed 1\n" },
			{ RV_ZIHINTPAUSE, "#define __riscv_zihintpause 2000000\n" },
			{ RV_ZICSR, "#define __riscv_zicsr 2000000\n" },
			{ RV_ZIFENCEI, "#define __riscv_zifencei 2000000\n" },
			{ RV_ZBA, "#define __riscv_zba 1000000\n" },
			{ RV_ZBS, "#define __riscv_zbs 1000000\n" },
			{ RV_ZBB, "#define __riscv_zbb 1000000\n" },
			{ RV_F, "#define __riscv_f 2002000\n" },
			{ RV_D, "#define __riscv_d 2002000\n" },
			{ RV_V, "#define __riscv_v 1000000\n#define __riscv_vector 1\n" },
		};
		for (u32 i = 0; i < sizeof(features) / sizeof(features[0]); i++)
			if (o->riscv_features & features[i].bit)
				run_text(&pp, "<built-in>", features[i].text, (u32)strlen(features[i].text));
	}
	if (o->freestanding)
		run_text(&pp, "<built-in>", "#define __STDC_HOSTED__ 0\n", 26);
	else
		run_text(&pp, "<built-in>", "#define __STDC_HOSTED__ 1\n", 26);
	if (!o->no_os)
		run_text(&pp, "<built-in>", predefined_linux, sizeof(predefined_linux) - 1);

	/* -D and -U, in order of kind (-D first, then -U, like GCC for distinct names). */
	usize cl = 1;
	for (u32 i = 0; i < o->ndefines; i++)
		cl += strlen(o->defines[i]) + 16;
	for (u32 i = 0; i < o->nundefs; i++)
		cl += strlen(o->undefs[i]) + 16;
	char *cmd = alloc(&pp, cl);
	usize k = 0;
	for (u32 i = 0; i < o->ndefines; i++) {
		const char *def = o->defines[i], *eq = strchr(def, '=');
		if (eq)
			k += (usize)sprintf(cmd + k, "#define %.*s %s\n", (int)(eq - def), def, eq + 1);
		else
			k += (usize)sprintf(cmd + k, "#define %s 1\n", def);
	}
	for (u32 i = 0; i < o->nundefs; i++)
		k += (usize)sprintf(cmd + k, "#undef %s\n", o->undefs[i]);
	cmd[k] = '\0';
	if (k)
		run_text(&pp, "<command line>", cmd, (u32)k);

	remap(&pp, main_file, 1);
	mark_included(&pp, cache_index(c, f), true);
	run(&pp, 0);

	out_reserve(&pp, 1);
	pp.out[pp.nout] = '\0';
	out->text = pp.out;
	out->size = pp.nout;
	out->includes = pp.incs;
	out->nincludes = pp.nincs;
	out->fatal = pp.fatal;
	/* Names (of dependencies, of #line files) and pasted spellings live in the arena. */
	out->arena = xmalloc(sizeof(struct arena));
	*(struct arena *)out->arena = pp.arena;

	tv_free(&(struct tokvec) { pp.pend, pp.npend, pp.cappend });
	for (u32 i = 0; i < pp.nsrcs; i++) {
		/* (left by a fatal error) */
		free(pp.srcs[i].saved_macros);
		free(pp.srcs[i].module);
	}
	free(pp.srcs);
	free(pp.conds);
	free(pp.names);
	free(pp.ntable);
	free(pp.macros);
	free(pp.included);
	return pp.errors == 0;
}

void pp_result_free(struct pp_result *r)
{
	for (u32 i = 0; i < r->nincludes; i++)
		free(r->includes[i].deps);
	free(r->includes);
	free(r->text);
	if (r->arena) {
		arena_deinit(r->arena);
		free(r->arena);
	}
	memset(r, 0, sizeof(*r));
}
