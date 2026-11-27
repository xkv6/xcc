#include <inttypes.h>
#include <stdalign.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "parser.h"
#include "lexer.h"
#include "symbol.h"
#include "types.h"
#include "mem.h"

/*
 * Recursive-descent parser and semantic analysis, building the Sea of
 * Nodes graph directly (no AST).
 *
 * Values: an expression is a `struct value`: either an IR node, or a
 * compile-time constant `imm` (node == IR_NONE) that only becomes a
 * node when it meets a non-constant operand. `imm` is stored the way
 * the IR stores constants of the value's type (integers sign-extended
 * from their width, floats as double bits).
 *
 * Variables: a local variable is not memory, it is a name bound to the
 * node holding its current value; assignment re-binds it. Control flow
 * snapshots the bindings at a split and merges them at the join,
 * creating Phi nodes where they differ. Loops create a Phi per variable
 * at the header and remove the ones that turn out to be invariant.
 */

struct value {
	ir_ref node;     /* IR_NONE: the constant `imm` */
	type_id type;
	u32 var;         /* lvalue read from entity `var - 1`, or 0 */
	u32 begin, end;  /* source range, for diagnostics */
	u8 flags;
	i64 imm;
};

enum {
	V_ICE = 1,     /* integer constant expression (C11 6.6p6) */
	V_EFFECT = 2,  /* has a side effect (assignment) */
	V_ASSIGN = 4,  /* unparenthesized assignment, for -Wparentheses */
	V_FLIT = 8,    /* a floating literal (allowed in an ICE as a cast operand) */
};

enum ent_kind {
	ENT_VAR,
	ENT_TYPEDEF,
	ENT_ENUM_CONST,
	ENT_FUNCTION,
};

/* An ordinary identifier in scope (C11 6.2.3). */
struct entity {
	u32 symbol;
	i32 prev;       /* previous binding of the same symbol, -1 if none */
	u32 depth;      /* scope depth it was declared at */
	u8 kind;
	u8 init;        /* VAR: has been assigned */
	u8 used;        /* VAR: has been read */
	u8 defined;     /* FUNCTION: has a body */
	u8 is_param;
	type_id type;
	u32 decl_offset, decl_length;
	struct value v; /* VAR: current value; ENUM_CONST: its value */
};

/* A struct/union/enum tag in scope. */
struct tag {
	u32 symbol;
	i32 prev;
	u32 depth;
	type_id type;
	u32 offset, length;
	bool defined;
};

/* Variable bindings at a point in the program, for control-flow merges. */
struct var_state {
	ir_ref node;
	u8 init;
	i64 imm;
};

struct snapshot {
	ir_ref ctrl;
	u32 base;   /* vals[i] is entity base + i (the current function's variables) */
	u32 n;
	bool heap;  /* vals from xmalloc (outlives nested statements) vs. the arena */
	struct var_state *vals;
};

/* Control that will reach a Region input only later (switch default). */
#define CTRL_PLACEHOLDER ((ir_ref)0xffffffffu)

struct snaplist {
	struct snapshot *v;
	u32 n, cap;
};

struct case_label {
	i64 value;
	u32 offset, length;
};

enum { JUMP_LOOP, JUMP_SWITCH };

struct jump_ctx {
	struct jump_ctx *outer;
	u8 kind;
	struct snaplist breaks;
	struct snaplist continues;
	/* switch */
	ir_ref sel;            /* selector node, or IR_NONE when constant */
	i64 sel_imm;
	type_id sel_type;
	struct snapshot entry; /* bindings at the switch, for jumps to labels */
	ir_ref dispatch;       /* control of "no case matched so far" */
	ir_ref default_region;
	u32 default_slot;
	u32 default_offset;
	bool has_default;
	u32 cf_depth;          /* labels must be at this control-flow depth */
	struct case_label *cases;
	u32 ncases, capcases;
};

struct parser {
	struct lexer lex;
	struct token tok;  /* current token, not yet consumed */
	struct token prev; /* last consumed token */
	struct diag *d;
	const struct options *opt;
	bool suppress_notes;
	u32 depth;         /* syntactic nesting, bounded to protect the C stack */

	struct types types;
	struct symbols syms;
	struct ir ir;
	struct arena arena; /* temporary snapshots, freed in LIFO order */

	struct entity *ents;
	u32 nents, entcap;
	u32 fn_base;       /* first entity of the current function: snapshots start here */
	u32 scope_depth;
	struct tag *tags;
	u32 ntags, tagcap;

	/* current function */
	ir_ref ctrl;       /* current control; IR_NONE in unreachable code */
	type_id ret_type;
	struct token fn_name;
	u32 nreturns;
	struct jump_ctx *jumps;
	u32 cf_depth;      /* nesting of if/loop/switch statements */
	u32 unevaluated;   /* inside sizeof or a short-circuited operand */

	function_callback emit;
	void *emit_ctx;
};

#define MAX_NESTING 2048
#define TOK(p, t) (int)(t).length, (p)->lex.source + (t).offset

/* ---------------------------------------------------------------- */
/* Diagnostics                                                      */
/* ---------------------------------------------------------------- */

static void error_at(struct parser *p, u32 offset, u32 length, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, offset, length, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

static void warning_at(struct parser *p, u32 offset, u32 length, const char *fmt, ...)
{
	p->suppress_notes = p->opt->no_warnings;
	if (p->opt->no_warnings)
		return;
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, p->opt->werror ? DIAG_ERROR : DIAG_WARNING, offset, length, fmt, ap);
	va_end(ap);
}

static void note_at(struct parser *p, u32 offset, u32 length, const char *fmt, ...)
{
	if (p->suppress_notes)
		return;
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_NOTE, offset, length, fmt, ap);
	va_end(ap);
}

static void error_tok(struct parser *p, struct token t, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, t.offset, t.length ? t.length : 1, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

static void error_value(struct parser *p, struct value v, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, v.begin, v.end > v.begin ? v.end - v.begin : 1, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

static const char *tname(struct parser *p, type_id t, char *buf)
{
	return type_name(&p->types, t, buf, 128);
}

/* Spell a constant of type `t` for messages. */
static const char *imm_text(struct parser *p, type_id t, i64 imm, char *buf)
{
	if (type_is_float(&p->types, t)) {
		snprintf(buf, 48, "%g", ir_bits_double(imm));
	} else if (type_is_signed(&p->types, t)) {
		snprintf(buf, 48, "%" PRId64, imm);
	} else {
		u32 bits = type_ir(&p->types, t).bits;
		u64 u = bits >= 64 ? (u64)imm : (u64)imm & ((1ull << bits) - 1);
		snprintf(buf, 48, "%" PRIu64, u);
	}
	return buf;
}

/* ---------------------------------------------------------------- */
/* Tokens                                                           */
/* ---------------------------------------------------------------- */

static void advance(struct parser *p)
{
	p->prev = p->tok;
	for (;;) {
		p->tok = lexer_next(&p->lex);
		if (p->tok.type != TOKEN_ERROR)
			break;
		if (strcmp(p->lex.error, "unexpected character") == 0) {
			u8 c = (u8)p->lex.source[p->tok.offset];
			if (c >= 0x20 && c < 0x7f)
				error_tok(p, p->tok, "unexpected character '%c'", c);
			else
				error_tok(p, p->tok, "unexpected character <0x%02X>", c);
		} else {
			error_tok(p, p->tok, "%s", p->lex.error);
		}
	}
}

static bool match_peek(struct parser *p, enum token_type type)
{
	return p->tok.type == type;
}

static bool match(struct parser *p, enum token_type type)
{
	if (p->tok.type == type) {
		advance(p);
		return true;
	}
	return false;
}

static u32 prev_end(struct parser *p)
{
	return p->prev.offset + p->prev.length;
}

static void skip_group(struct parser *p);
static bool recover_unknown_type(struct parser *p, bool file_scope);

/* Lexer position, for one-token lookahead and re-parsing (for-loop steps). */
struct lex_state {
	struct lexer lex;
	struct token tok, prev;
};

static struct lex_state save_lex(struct parser *p)
{
	return (struct lex_state) { p->lex, p->tok, p->prev };
}

static void restore_lex(struct parser *p, struct lex_state s)
{
	p->lex = s.lex;
	p->tok = s.tok;
	p->prev = s.prev;
}

/*
 * When an error is encountered, skip to a token that can start an
 * independent part of the program, so that more than one error can be
 * reported per run.
 */
static void parser_sync(struct parser *p)
{
	u32 parens = 0;
	while (p->tok.type != TOKEN_END) {
		if (!parens && (p->prev.type == TOKEN_SEMICOLON || p->prev.type == TOKEN_RCURLY))
			return;
		switch (p->tok.type) {
		case TOKEN_LPAREN:
			parens += 1;
			break;
		case TOKEN_RPAREN:
			if (parens)
				parens -= 1;
			break;
		case TOKEN_IF: case TOKEN_WHILE: case TOKEN_DO: case TOKEN_FOR: case TOKEN_RETURN:
		case TOKEN_SWITCH: case TOKEN_CASE: case TOKEN_DEFAULT: case TOKEN_BREAK: case TOKEN_CONTINUE:
		case TOKEN_RCURLY: case TOKEN_LCURLY:
			return;
		default:
			break;
		}
		advance(p);
	}
}

/* Report "expected X" at the current token and resynchronize. */
static void error_expected(struct parser *p, const char *what)
{
	if (p->tok.type == TOKEN_END)
		error_at(p, p->tok.offset, 1, "expected %s at end of input", what);
	else
		error_tok(p, p->tok, "expected %s", what);
	parser_sync(p);
}

static bool expect(struct parser *p, enum token_type type, const char *what)
{
	if (match(p, type))
		return true;
	error_expected(p, what);
	return false;
}

/* A closing token, with a note pointing at the opening one. */
static bool expect_closing(struct parser *p, enum token_type type, const char *what, struct token open)
{
	if (match(p, type))
		return true;
	error_expected(p, what);
	note_at(p, open.offset, 1, "to match this '%.*s'", TOK(p, open));
	return false;
}

/* `;` is reported right after the previous token, where it is missing. */
static bool expect_semicolon(struct parser *p, const char *after)
{
	if (match(p, TOKEN_SEMICOLON))
		return true;
	error_at(p, prev_end(p), 1, "expected ';' %s", after);
	parser_sync(p);
	return false;
}

static bool enter(struct parser *p)
{
	if (p->depth >= MAX_NESTING) {
		error_tok(p, p->tok, "nesting too deep (maximum %d levels)", MAX_NESTING);
		parser_sync(p);
		return false;
	}
	p->depth += 1;
	return true;
}

static void leave(struct parser *p)
{
	p->depth -= 1;
}

static bool newline_between(struct parser *p, u32 a, u32 b)
{
	for (u32 i = a; i < b; i++)
		if (p->lex.source[i] == '\n')
			return true;
	return false;
}

/* ---------------------------------------------------------------- */
/* Values                                                           */
/* ---------------------------------------------------------------- */

static struct value imm_value(type_id t, i64 imm, u32 begin, u32 end, u8 flags)
{
	return (struct value) { .node = IR_NONE, .type = t, .begin = begin, .end = end, .flags = flags, .imm = imm };
}

static bool is_imm(struct value v)
{
	return v.node == IR_NONE;
}

static struct ctype irt(struct parser *p, type_id t)
{
	return type_ir(&p->types, t);
}

static ir_ref materialize(struct parser *p, struct value v)
{
	return v.node ? v.node : ir_const(&p->ir, irt(p, v.type), v.imm);
}

/* Wrap a constructor result, turning an unused constant node back into an immediate. */
static struct value from_node(struct parser *p, ir_ref r, type_id t, u32 begin, u32 end, u8 flags)
{
	if (ir_is_const(&p->ir, r) && ir_node(&p->ir, r)->nout == 0) {
		i64 imm = ir_node(&p->ir, r)->u.value;
		ir_kill_if_unused(&p->ir, r);
		return imm_value(t, imm, begin, end, flags);
	}
	return (struct value) { .node = r, .type = t, .begin = begin, .end = end, .flags = flags };
}

static void discard(struct parser *p, struct value v)
{
	if (v.node)
		ir_kill_if_unused(&p->ir, v.node);
}

static void pin(struct parser *p, ir_ref r)
{
	if (r)
		ir_keep(&p->ir, r);
}

static void unpin(struct parser *p, ir_ref r)
{
	if (r)
		ir_unkeep(&p->ir, r);
}

static bool is_void(struct parser *p, struct value v)
{
	return type_kind(&p->types, v.type) == TY_VOID;
}

/* ---------------------------------------------------------------- */
/* Scopes                                                           */
/* ---------------------------------------------------------------- */

static void scope_push(struct parser *p)
{
	p->scope_depth += 1;
}

static void scope_pop(struct parser *p)
{
	while (p->nents && p->ents[p->nents - 1].depth == p->scope_depth) {
		struct entity *e = &p->ents[--p->nents];
		p->syms.syms[e->symbol].binding = e->prev;
		if (e->kind == ENT_VAR) {
			if (!e->used && !e->is_param && p->opt->wall)
				warning_at(p, e->decl_offset, e->decl_length, "unused variable '%.*s'",
					   (int)e->decl_length, p->lex.source + e->decl_offset);
			unpin(p, e->v.node);
			discard(p, e->v);
		}
	}
	while (p->ntags && p->tags[p->ntags - 1].depth == p->scope_depth) {
		struct tag *t = &p->tags[--p->ntags];
		p->syms.syms[t->symbol].tag = t->prev;
	}
	p->scope_depth -= 1;
}

static i32 lookup(struct parser *p, struct token name)
{
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	return p->syms.syms[sym].binding;
}

/*
 * Bind `name` in the current scope. Returns the entity index, or -1
 * after reporting a conflicting redefinition.
 */
static i32 declare(struct parser *p, struct token name, u8 kind, type_id type)
{
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	i32 prev = p->syms.syms[sym].binding;

	if (prev >= 0 && p->ents[prev].depth == p->scope_depth) {
		struct entity *e = &p->ents[prev];
		char a[128], b[128];
		if (e->kind != kind) {
			error_tok(p, name, "redefinition of '%.*s' as different kind of symbol", TOK(p, name));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			return -1;
		}
		if (kind == ENT_TYPEDEF && type == e->type)
			return prev; /* C11 allows repeating an identical typedef */
		if (kind == ENT_TYPEDEF) {
			error_tok(p, name, "typedef redefinition with different types ('%s' vs '%s')",
				  tname(p, type, a), tname(p, e->type, b));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			return -1;
		}
		if (kind == ENT_FUNCTION)
			return prev; /* compatibility is checked by the caller */
		error_tok(p, name, "redefinition of '%.*s'", TOK(p, name));
		note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
		return -1;
	}

	if (p->nents == p->entcap) {
		p->entcap = p->entcap ? p->entcap * 2 : 64;
		p->ents = xrealloc(p->ents, p->entcap * sizeof(*p->ents));
	}
	p->ents[p->nents] = (struct entity) {
		.symbol = sym,
		.prev = prev,
		.depth = p->scope_depth,
		.kind = kind,
		.type = type,
		.decl_offset = name.offset,
		.decl_length = name.length,
		.v = imm_value(type, 0, name.offset, name.offset + name.length, 0),
	};
	p->syms.syms[sym].binding = (i32)p->nents;
	return (i32)p->nents++;
}

/* Re-bind variable `index` (the node, if any, gets pinned by the binding). */
static void bind(struct parser *p, u32 index, ir_ref node, i64 imm, bool init)
{
	struct entity *e = &p->ents[index];
	struct value old = e->v;

	pin(p, node);
	e->v.node = node;
	e->v.imm = imm;
	e->init = init;
	unpin(p, old.node);
	discard(p, old);
}

static void follow_in_list(struct snaplist *l, ir_ref old, ir_ref replacement);
static void follow_in_snapshot(struct snapshot *sn, ir_ref old, ir_ref replacement);

/*
 * A node was replaced (ir_subsume): every reference held by the parser
 * must follow, since the old node is deleted and its slot recycled. The
 * pins moved with the uses, so only the references need updating: the
 * variable bindings and the snapshots pending in break/continue lists.
 */
static void on_subsume(void *ctx, ir_ref old, ir_ref replacement)
{
	struct parser *p = ctx;
	for (u32 i = p->fn_base; i < p->nents; i++)
		if (p->ents[i].kind == ENT_VAR && p->ents[i].v.node == old)
			p->ents[i].v.node = replacement;
	for (struct jump_ctx *j = p->jumps; j; j = j->outer) {
		follow_in_list(&j->breaks, old, replacement);
		follow_in_list(&j->continues, old, replacement);
		if (j->kind == JUMP_SWITCH)
			follow_in_snapshot(&j->entry, old, replacement);
	}
}

/* ---------------------------------------------------------------- */
/* Snapshots and merges                                             */
/* ---------------------------------------------------------------- */

static struct snapshot take(struct parser *p, ir_ref ctrl, bool heap)
{
	struct snapshot s = { .ctrl = ctrl, .base = p->fn_base, .n = p->nents - p->fn_base, .heap = heap };
	usize bytes = (s.n ? s.n : 1) * sizeof(*s.vals);
	s.vals = heap ? xmalloc(bytes) : arena_alloc(&p->arena, bytes, alignof(struct var_state));
	for (u32 i = 0; i < s.n; i++) {
		struct entity *e = &p->ents[s.base + i];
		s.vals[i] = (struct var_state) { .node = IR_NONE, .init = e->init, .imm = e->v.imm };
		if (e->kind == ENT_VAR) {
			s.vals[i].node = e->v.node;
			pin(p, e->v.node);
		}
	}
	return s;
}

/* A snapshot that lives only within the current statement. */
static struct snapshot snapshot_take(struct parser *p, ir_ref ctrl)
{
	return take(p, ctrl, false);
}

static void snapshot_release(struct parser *p, struct snapshot *s)
{
	for (u32 i = 0; i < s->n; i++) {
		if (s->vals[i].node) {
			unpin(p, s->vals[i].node);
			ir_kill_if_unused(&p->ir, s->vals[i].node);
		}
	}
	if (s->heap)
		free(s->vals);
	s->vals = NULL;
	s->n = 0;
}

static void snapshot_restore(struct parser *p, const struct snapshot *s)
{
	for (u32 i = 0; i < s->n && s->base + i < p->nents; i++)
		if (p->ents[s->base + i].kind == ENT_VAR)
			bind(p, s->base + i, s->vals[i].node, s->vals[i].imm, s->vals[i].init);
}

/* Replace the bindings in `s` by those of `from` (for jumps from a switch). */
static void snapshot_set_values(struct parser *p, struct snapshot *s, const struct snapshot *from)
{
	for (u32 i = 0; i < s->n; i++) {
		unpin(p, s->vals[i].node);
		s->vals[i] = i < from->n ? from->vals[i] : (struct var_state) { IR_NONE, 0, 0 };
		pin(p, s->vals[i].node);
	}
}

/* break/continue lists outlive nested statements: their snapshots are on the heap. */
static void snaplist_add(struct parser *p, struct snaplist *l, ir_ref ctrl)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 4;
		l->v = xrealloc(l->v, l->cap * sizeof(*l->v));
	}
	l->v[l->n++] = take(p, ctrl, true);
}

static void follow_in_snapshot(struct snapshot *sn, ir_ref old, ir_ref replacement)
{
	for (u32 i = 0; i < sn->n; i++)
		if (sn->vals[i].node == old)
			sn->vals[i].node = replacement;
}

static void follow_in_list(struct snaplist *l, ir_ref old, ir_ref replacement)
{
	for (u32 k = 0; k < l->n; k++)
		follow_in_snapshot(&l->v[k], old, replacement);
}

static void snaplist_release(struct parser *p, struct snaplist *l)
{
	for (u32 i = 0; i < l->n; i++)
		snapshot_release(p, &l->v[i]);
	free(l->v);
	l->v = NULL;
	l->n = l->cap = 0;
}

static bool live(ir_ref ctrl)
{
	return ctrl != IR_NONE;
}

/*
 * Join the control flow of `n` snapshots: the current control becomes a
 * Region of the live ones (a CTRL_PLACEHOLDER input is left empty, its
 * slot returned in *placeholder_slot) and every variable whose binding
 * differs gets a Phi. `live_idx` (n entries) receives the indices of the
 * live snapshots in Region input order. Returns the number of live inputs.
 */
static u32 merge(struct parser *p, struct snapshot *s, u32 n, u32 *live_idx, u32 *placeholder_slot)
{
	u32 nlive = 0;
	bool placeholder = false;
	ir_ref ctrls[64];
	ir_ref *cs = n <= 64 ? ctrls : xmalloc(n * sizeof(*cs));

	for (u32 i = 0; i < n; i++) {
		if (live(s[i].ctrl)) {
			if (s[i].ctrl == CTRL_PLACEHOLDER) {
				placeholder = true;
				*placeholder_slot = nlive;
			}
			cs[nlive] = s[i].ctrl == CTRL_PLACEHOLDER ? IR_NONE : s[i].ctrl;
			live_idx[nlive++] = i;
		}
	}

	if (nlive == 0 || (nlive == 1 && !placeholder)) {
		const struct snapshot *src = &s[nlive ? live_idx[0] : 0];
		if (n)
			snapshot_restore(p, src);
		p->ctrl = nlive ? src->ctrl : IR_NONE;
		if (cs != ctrls)
			free(cs);
		return nlive;
	}

	ir_ref region = ir_region(&p->ir, nlive, cs);
	if (cs != ctrls)
		free(cs);

	ir_ref vals[64];
	ir_ref *vs = nlive <= 64 ? vals : xmalloc(nlive * sizeof(*vs));
	for (u32 i = p->fn_base; i < p->nents; i++) {
		struct entity *e = &p->ents[i];
		if (e->kind != ENT_VAR)
			continue;

		bool same = true, init = false;
		const struct var_state *first = NULL;
		static const struct var_state undef = { IR_NONE, 0, 0 };
		for (u32 j = 0; j < nlive; j++) {
			const struct snapshot *sn = &s[live_idx[j]];
			const struct var_state *v = i - sn->base < sn->n ? &sn->vals[i - sn->base] : &undef;
			init |= v->init;
			if (!first)
				first = v;
			else if (v->node != first->node || (!v->node && v->imm != first->imm))
				same = false;
		}
		if (same) {
			bind(p, i, first->node, first->imm, init);
			continue;
		}

		struct ctype t = irt(p, e->type);
		for (u32 j = 0; j < nlive; j++) {
			const struct snapshot *sn = &s[live_idx[j]];
			const struct var_state *v = i - sn->base < sn->n ? &sn->vals[i - sn->base] : &undef;
			vs[j] = v->node ? v->node : ir_const(&p->ir, t, v->imm);
		}
		ir_ref phi = ir_phi(&p->ir, region, t, nlive, vs);
		bind(p, i, phi, 0, init);
	}
	if (vs != vals)
		free(vs);

	p->ctrl = region;
	return nlive;
}

/* Merge snapshot `first` with the current state (if/else, &&, ?:). */
static u32 merge2(struct parser *p, struct snapshot *first, u32 *live_idx)
{
	struct snapshot both[2];
	u32 slot;
	both[0] = *first;
	both[1] = snapshot_take(p, p->ctrl);
	u32 n = merge(p, both, 2, live_idx, &slot);
	snapshot_release(p, &both[1]);
	return n;
}

static void merge_list(struct parser *p, struct snaplist *l)
{
	u32 order[64], slot;
	u32 *ord = l->n <= 64 ? order : xmalloc(l->n * sizeof(*ord));
	merge(p, l->v, l->n, ord, &slot);
	if (ord != order)
		free(ord);
}

/* An operand that must not run (sizeof, short-circuit): its effects are undone. */
struct uneval {
	struct snapshot s;
	struct arena_mark mark;
};

static void begin_unevaluated(struct parser *p, struct uneval *u)
{
	u->mark = arena_snapshot(&p->arena);
	u->s = snapshot_take(p, p->ctrl);
	p->ctrl = IR_NONE;
	p->unevaluated += 1;
}

static void end_unevaluated(struct parser *p, struct uneval *u)
{
	p->unevaluated -= 1;
	snapshot_restore(p, &u->s);
	p->ctrl = u->s.ctrl;
	snapshot_release(p, &u->s);
	arena_restore(&p->arena, u->mark);
}

/* ---------------------------------------------------------------- */
/* Conversions                                                      */
/* ---------------------------------------------------------------- */

static bool is_bool_type(struct parser *p, type_id t)
{
	t = type_unqualified(&p->types, t);
	return type_kind(&p->types, t) == TY_BOOL;
}

/* Explicit conversion of an arithmetic value (C11 6.3.1). No diagnostics. */
static struct value convert(struct parser *p, struct value v, type_id to)
{
	struct types *ts = &p->types;
	type_id from = type_unqualified(ts, v.type);
	to = type_unqualified(ts, to);
	struct value r = v;
	r.type = to;
	r.var = 0;
	r.flags &= (u8)~V_ASSIGN;

	if (from == to)
		return r;
	if (type_kind(ts, to) == TY_VOID) {
		discard(p, v);
		r.node = IR_NONE;
		r.imm = 0;
		r.flags &= (u8)~(V_ICE | V_FLIT);
		return r;
	}

	struct ctype fi = irt(p, from), ti = irt(p, to);
	bool ice = (v.flags & V_ICE) || (v.flags & V_FLIT);
	r.flags = (u8)((v.flags & V_EFFECT) | (ice && type_is_integer(ts, to) ? V_ICE : 0));

	if (is_bool_type(p, to)) {
		/* Conversion to _Bool compares with zero (C11 6.3.1.2). */
		if (is_imm(v)) {
			r.imm = fi.kind == IRT_FLOAT ? ir_bits_double(v.imm) != 0.0 : v.imm != 0;
			return r;
		}
		ir_ref zero = ir_const(&p->ir, fi, fi.kind == IRT_FLOAT ? ir_double_bits(0.0) : 0);
		ir_ref t = ir_binary(&p->ir, fi.kind == IRT_FLOAT ? NODE_FNE : NODE_NE, v.node, zero);
		t = ir_unary(&p->ir, NODE_TRUNC, ti, t);
		return from_node(p, t, to, v.begin, v.end, r.flags);
	}

	enum ir_op op;
	if (fi.kind == IRT_INT && ti.kind == IRT_INT) {
		if (ti.bits == fi.bits)
			return r; /* same representation */
		op = ti.bits < fi.bits ? NODE_TRUNC : type_is_signed(ts, from) ? NODE_SEXT : NODE_ZEXT;
	} else if (fi.kind == IRT_INT) {
		op = type_is_signed(ts, from) ? NODE_SITOFP : NODE_UITOFP;
	} else if (ti.kind == IRT_INT) {
		op = type_is_signed(ts, to) ? NODE_FPTOSI : NODE_FPTOUI;
	} else {
		if (ti.bits == fi.bits)
			return r; /* double and long double share a representation */
		op = ti.bits > fi.bits ? NODE_FPEXT : NODE_FPTRUNC;
	}

	if (is_imm(v)) {
		i64 out;
		if (ir_fold(op, fi, ti, v.imm, 0, &out)) {
			r.imm = out;
			return r;
		}
	}
	return from_node(p, ir_unary(&p->ir, op, ti, materialize(p, v)), to, v.begin, v.end, r.flags & (u8)~V_ICE);
}

enum conv_context { CONV_INIT, CONV_ASSIGN, CONV_RETURN };

/*
 * Implicit conversion as if by assignment (C11 6.5.16.1), with the
 * diagnostics of clang's defaults: errors for incompatible types,
 * warnings for constants whose value changes.
 */
static bool convert_implicit(struct parser *p, struct value *v, type_id to, enum conv_context ctx)
{
	struct types *ts = &p->types;
	char a[128], b[128];

	if (!type_is_arith(ts, v->type)) {
		if (ctx == CONV_RETURN)
			error_value(p, *v, "returning '%s' from a function with incompatible result type '%s'",
				    tname(p, v->type, a), tname(p, to, b));
		else if (ctx == CONV_INIT)
			error_value(p, *v, "initializing '%s' with an expression of incompatible type '%s'",
				    tname(p, to, b), tname(p, v->type, a));
		else
			error_value(p, *v, "assigning to '%s' from incompatible type '%s'",
				    tname(p, to, b), tname(p, v->type, a));
		return false;
	}

	struct value orig = *v;
	*v = convert(p, *v, to);

	if (is_imm(orig) && !is_bool_type(p, to) && type_unqualified(ts, orig.type) != type_unqualified(ts, to)) {
		char x[48], y[48];
		bool from_float = type_is_float(ts, orig.type), to_float = type_is_float(ts, to);
		if (!is_imm(*v) && from_float && !to_float) {
			warning_at(p, orig.begin, orig.end - orig.begin,
				   "implicit conversion of out of range value from '%s' to '%s' is undefined",
				   tname(p, orig.type, a), tname(p, to, b));
		} else if (is_imm(*v) && !to_float) {
			/* Does converting back give the original value? */
			struct value back = convert(p, *v, orig.type);
			bool changed = !is_imm(back) || back.imm != orig.imm;
			bool narrowing = from_float || irt(p, to).bits < irt(p, orig.type).bits;
			if (changed && narrowing)
				warning_at(p, orig.begin, orig.end - orig.begin,
					   "implicit conversion from '%s' to '%s' changes value from %s to %s",
					   tname(p, orig.type, a), tname(p, to, b),
					   imm_text(p, orig.type, orig.imm, x), imm_text(p, to, v->imm, y));
		}
	}
	return true;
}

/* An int 0/1 truth value of a scalar (for !, &&, ||, conditions). */
static struct value truth(struct parser *p, struct value v)
{
	struct ctype t = irt(p, v.type);
	u8 flags = v.flags & (V_ICE | V_EFFECT);

	if (is_imm(v)) {
		bool b = t.kind == IRT_FLOAT ? ir_bits_double(v.imm) != 0.0 : v.imm != 0;
		return imm_value(TY_INT, b, v.begin, v.end, flags);
	}
	ir_ref zero = ir_const(&p->ir, t, t.kind == IRT_FLOAT ? ir_double_bits(0.0) : 0);
	ir_ref r = ir_binary(&p->ir, t.kind == IRT_FLOAT ? NODE_FNE : NODE_NE, v.node, zero);
	return from_node(p, r, TY_INT, v.begin, v.end, flags);
}

static bool require_scalar(struct parser *p, struct value v, const char *what)
{
	if (type_is_scalar(&p->types, v.type))
		return true;
	char a[128];
	error_value(p, v, "%s requires expression of scalar type ('%s' invalid)", what, tname(p, v.type, a));
	return false;
}

/* Split control on a truth value: *t / *f get the true/false control. */
static void branch(struct parser *p, struct value cond, ir_ref *t, ir_ref *f)
{
	if (!live(p->ctrl)) {
		discard(p, cond);
		*t = *f = IR_NONE;
		return;
	}
	if (is_imm(cond)) {
		*t = cond.imm ? p->ctrl : IR_NONE;
		*f = cond.imm ? IR_NONE : p->ctrl;
		return;
	}
	ir_ref iff = ir_if(&p->ir, p->ctrl, cond.node);
	*t = ir_cproj(&p->ir, iff, 0);
	*f = ir_cproj(&p->ir, iff, 1);
}

/* ---------------------------------------------------------------- */
/* Literals                                                         */
/* ---------------------------------------------------------------- */

static int digit_value(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return 99;
}

static bool fits(struct parser *p, type_id t, u64 n)
{
	u32 bits = irt(p, t).bits;
	u64 max = type_is_signed(&p->types, t) ? (1ull << (bits - 1)) - 1
		: bits >= 64 ? UINT64_MAX : (1ull << bits) - 1;
	return n <= max;
}

/* Integer constants and their type (C11 6.4.4.1). */
static bool parse_integer_literal(struct parser *p, struct token t, struct value *out)
{
	const char *s = p->lex.source + t.offset;
	u32 len = t.length, i = 0, base = 10;

	if (len > 1 && s[0] == '0') {
		if (s[1] == 'x' || s[1] == 'X') { base = 16; i = 2; }
		else if (s[1] == 'b' || s[1] == 'B') { base = 2; i = 2; }
		else { base = 8; i = 1; }
	}

	u32 digits = i;
	u64 n = 0;
	bool overflow = false;
	int d;
	while (i < len && (d = digit_value(s[i])) < 16) {
		if (d >= (int)base) {
			if (d < 10 && base < 10) {
				error_at(p, t.offset + i, 1, "invalid digit '%c' in %s constant", s[i],
					 base == 8 ? "octal" : "binary");
				return false;
			}
			break; /* the start of a suffix, e.g. 10f */
		}
		if (n > (UINT64_MAX - (u64)d) / base)
			overflow = true;
		n = n * base + (u64)d;
		i += 1;
	}
	if (i == digits && base != 8) {
		error_tok(p, t, "invalid integer constant '%.*s'", TOK(p, t));
		return false;
	}

	/* Suffix: u and l/ll in either order and either case (not lL). */
	bool u = false;
	u32 l = 0;
	u32 sfx = i;
	while (i < len) {
		if ((s[i] == 'u' || s[i] == 'U') && !u) {
			u = true;
			i += 1;
		} else if ((s[i] == 'l' || s[i] == 'L') && !l) {
			l = (i + 1 < len && s[i + 1] == s[i]) ? 2 : 1;
			i += l;
		} else {
			error_at(p, t.offset + sfx, len - sfx, "invalid suffix '%.*s' on integer constant",
				 (int)(len - sfx), s + sfx);
			return false;
		}
	}

	if (overflow) {
		error_tok(p, t, "integer literal is too large to be represented in any integer type");
		return false;
	}

	/* The first type in the list that can represent the value. */
	static const type_id signed_list[] = { TY_INT, TY_LONG, TY_LLONG };
	static const type_id unsigned_list[] = { TY_UINT, TY_ULONG, TY_ULLONG };
	type_id type = TY_ULLONG;
	bool found = false;
	for (u32 k = l; k < 3 && !found; k++) {
		if (!u && fits(p, signed_list[k], n)) {
			type = signed_list[k];
			found = true;
		} else if ((u || base != 10) && fits(p, unsigned_list[k], n)) {
			type = unsigned_list[k];
			found = true;
		}
	}
	if (!found)
		warning_at(p, t.offset, t.length,
			   "integer literal is too large to be represented in a signed integer type, interpreting as unsigned");

	*out = imm_value(type, ir_normalize(irt(p, type), (i64)n), t.offset, t.offset + t.length, V_ICE);
	return true;
}

/* Floating constants (C11 6.4.4.2), including hexadecimal ones. */
static bool parse_float_literal(struct parser *p, struct token t, struct value *out)
{
	const char *s = p->lex.source + t.offset;
	char buf[256];
	u32 len = t.length;
	type_id type = TY_DOUBLE;
	bool hex = len > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');

	if (len >= sizeof(buf)) {
		error_tok(p, t, "floating constant is too long");
		return false;
	}
	char last = s[len - 1];
	if ((last == 'f' || last == 'F') && !hex) {
		type = TY_FLOAT;
		len -= 1;
	} else if ((last == 'f' || last == 'F') && hex && (memchr(s, 'p', len) || memchr(s, 'P', len))) {
		type = TY_FLOAT;
		len -= 1;
	} else if (last == 'l' || last == 'L') {
		type = TY_LDOUBLE;
		len -= 1;
	}
	memcpy(buf, s, len);
	buf[len] = '\0';

	if (hex && !memchr(buf, 'p', len) && !memchr(buf, 'P', len)) {
		error_tok(p, t, "hexadecimal floating constant requires an exponent");
		return false;
	}
	char *end;
	double d = strtod(buf, &end);
	if (end != buf + len) {
		u32 at = (u32)(end - buf);
		error_at(p, t.offset + at, t.length - at, "invalid suffix '%.*s' on floating constant",
			 (int)(t.length - at), s + at);
		return false;
	}

	i64 bits = ir_normalize(irt(p, type), ir_double_bits(d));
	double v = ir_bits_double(bits);
	if (v - v != 0.0) /* infinite */
		warning_at(p, t.offset, t.length, "magnitude of floating-point constant too large for type '%s'",
			   type == TY_FLOAT ? "float" : type == TY_DOUBLE ? "double" : "long double");

	*out = imm_value(type, bits, t.offset, t.offset + t.length, V_FLIT);
	return true;
}

/* Character constants (C11 6.4.4.4): type int, plain char is signed. */
static bool parse_char_literal(struct parser *p, struct token t, struct value *out)
{
	const char *s = p->lex.source + t.offset;
	u32 n = 0;
	i64 value = 0;

	for (u32 i = 0; i < t.length;) {
		u32 at = i;
		u32 c = (u8)s[i++];
		if (c == '\\') {
			c = (u8)s[i++];
			switch (c) {
			case 'n': c = '\n'; break;
			case 't': c = '\t'; break;
			case 'r': c = '\r'; break;
			case 'v': c = '\v'; break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'a': c = '\a'; break;
			case '\\': case '\'': case '"': case '?': break;
			case 'x': {
				u32 v = 0, digits = 0;
				while (i < t.length && digit_value(s[i]) < 16 && v <= 0xfff) {
					v = (v << 4) | (u32)digit_value(s[i++]);
					digits += 1;
				}
				if (!digits) {
					error_at(p, t.offset + at, 2, "\\x used with no following hex digits");
					return false;
				}
				if (v > 0xff) {
					error_at(p, t.offset + at, i - at, "hex escape sequence out of range");
					return false;
				}
				c = v;
				break;
			}
			default:
				if (c >= '0' && c <= '7') {
					u32 v = c - '0';
					for (u32 k = 0; k < 2 && i < t.length && s[i] >= '0' && s[i] <= '7'; k++)
						v = v * 8 + (u32)(s[i++] - '0');
					if (v > 0xff) {
						error_at(p, t.offset + at, i - at, "octal escape sequence out of range");
						return false;
					}
					c = v;
				} else {
					warning_at(p, t.offset + at, 2, "unknown escape sequence '\\%c'", (char)c);
				}
			}
		}
		value = (value << 8) | (i64)(u8)c;
		n += 1;
	}

	if (n == 1)
		value = (i64)(signed char)(u8)value; /* plain char is signed */
	else
		warning_at(p, t.offset - 1, t.length + 2, "multi-character character constant");

	*out = imm_value(TY_INT, ir_normalize(IR_I32, value), t.offset - 1, t.offset + t.length + 1, V_ICE);
	return true;
}

/* ---------------------------------------------------------------- */
/* Declaration specifiers and type names                            */
/* ---------------------------------------------------------------- */

enum storage {
	SC_NONE,
	SC_TYPEDEF,
	SC_EXTERN,
	SC_STATIC,
	SC_AUTO,
	SC_REGISTER,
};

struct declspec {
	type_id type;
	u8 storage;
	u32 storage_offset, storage_length;
	bool is_inline, is_noreturn;
	u32 offset;
	bool declared_tag; /* `enum e { ... }` or `enum e;` declares something */
};

static bool is_typedef_name(struct parser *p, struct token t)
{
	if (t.type != TOKEN_IDENTIFIER)
		return false;
	i32 e = lookup(p, t);
	return e >= 0 && p->ents[e].kind == ENT_TYPEDEF;
}

static bool starts_type_name(struct parser *p)
{
	switch (p->tok.type) {
	case TOKEN_VOID: case TOKEN_CHAR: case TOKEN_SHORT: case TOKEN_INT: case TOKEN_LONG:
	case TOKEN_FLOAT: case TOKEN_DOUBLE: case TOKEN_SIGNED: case TOKEN_UNSIGNED: case TOKEN_BOOL:
	case TOKEN_COMPLEX: case TOKEN_IMAGINARY: case TOKEN_STRUCT: case TOKEN_UNION: case TOKEN_ENUM:
	case TOKEN_CONST: case TOKEN_VOLATILE: case TOKEN_RESTRICT: case TOKEN_ATOMIC:
	case TOKEN_TYPEOF: case TOKEN_TYPEOF_UNQUAL: case TOKEN_BITINT:
		return true;
	case TOKEN_IDENTIFIER:
		return is_typedef_name(p, p->tok);
	default:
		return false;
	}
}

static bool starts_declaration(struct parser *p)
{
	switch (p->tok.type) {
	case TOKEN_TYPEDEF: case TOKEN_EXTERN: case TOKEN_STATIC: case TOKEN_AUTO: case TOKEN_REGISTER:
	case TOKEN_INLINE: case TOKEN_NORETURN: case TOKEN_THREAD_LOCAL: case TOKEN_ALIGNAS:
	case TOKEN_STATIC_ASSERT:
		return true;
	default:
		return starts_type_name(p);
	}
}

static bool parse_conditional(struct parser *p, struct value *out);

/* An integer constant expression (C11 6.6). */
static bool parse_ice(struct parser *p, struct value *out, const char *what)
{
	if (!parse_conditional(p, out))
		return false;
	if (!type_is_integer(&p->types, out->type) || !(out->flags & V_ICE) || !is_imm(*out)) {
		error_value(p, *out, "%s is not an integer constant expression", what);
		discard(p, *out);
		return false;
	}
	return true;
}

static void bind_tag(struct parser *p, struct token name, type_id type, bool defined)
{
	if (p->ntags == p->tagcap) {
		p->tagcap = p->tagcap ? p->tagcap * 2 : 16;
		p->tags = xrealloc(p->tags, p->tagcap * sizeof(*p->tags));
	}
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	p->tags[p->ntags] = (struct tag) { sym, p->syms.syms[sym].tag, p->scope_depth, type,
					   name.offset, name.length, defined };
	p->syms.syms[sym].tag = (i32)p->ntags++;
}

/* `enum tag { A, B = 2 }` or `enum tag` (the `enum` is consumed). */
static bool parse_enum(struct parser *p, struct declspec *ds, type_id *out)
{
	struct token name = { .offset = p->tok.offset, .length = 0 };
	type_id e = 0;
	bool have = false;

	if (match_peek(p, TOKEN_IDENTIFIER)) {
		name = p->tok;
		advance(p);
	}

	if (!match_peek(p, TOKEN_LCURLY)) {
		if (!name.length) {
			error_expected(p, "identifier or '{' after 'enum'");
			return false;
		}
		i32 t = p->syms.syms[symbols_intern(&p->syms, name.offset, name.length)].tag;
		if (t >= 0) {
			*out = p->tags[t].type;
			return true;
		}
		/* A forward reference (GNU extension): an incomplete enum type. */
		e = type_enum(&p->types, name.offset, name.length);
		bind_tag(p, name, e, false);
		ds->declared_tag = true;
		*out = e;
		return true;
	}

	if (name.length) {
		i32 t = p->syms.syms[symbols_intern(&p->syms, name.offset, name.length)].tag;
		if (t >= 0 && p->tags[t].depth == p->scope_depth) {
			if (p->tags[t].defined) {
				error_tok(p, name, "redefinition of 'enum %.*s'", TOK(p, name));
				note_at(p, p->tags[t].offset, p->tags[t].length, "previous definition is here");
			}
			e = p->tags[t].type;
			p->tags[t].defined = true;
			have = true;
		}
	}
	if (!have) {
		e = type_enum(&p->types, name.offset, name.length);
		if (name.length)
			bind_tag(p, name, e, true);
	}

	struct token open = p->tok;
	advance(p);
	ds->declared_tag = true;

	i64 next = 0, min = 0;
	bool any = false;
	while (!match_peek(p, TOKEN_RCURLY)) {
		if (!match_peek(p, TOKEN_IDENTIFIER)) {
			error_expected(p, "identifier");
			return false;
		}
		struct token c = p->tok;
		advance(p);
		i64 value = next;
		if (match(p, TOKEN_EQ)) {
			struct value v;
			if (!parse_ice(p, &v, "enumerator value"))
				return false;
			value = v.imm;
			if (!type_is_signed(&p->types, v.type) && irt(p, v.type).bits == 64 && value < 0)
				value = INT64_MAX; /* a huge unsigned value: out of range below */
		} else if (any && next > INT32_MAX) {
			error_tok(p, c, "overflow in enumeration value");
			value = 0;
		}
		if (value < INT32_MIN || value > INT32_MAX) {
			char x[48];
			snprintf(x, sizeof(x), "%" PRId64, value);
			error_tok(p, c, "enumerator value %s is not representable in the underlying type 'int'", x);
			value = 0;
		}
		i32 idx = declare(p, c, ENT_ENUM_CONST, TY_INT);
		if (idx >= 0)
			p->ents[idx].v = imm_value(TY_INT, value, c.offset, c.offset + c.length, V_ICE);
		if (!any || value < min)
			min = value;
		any = true;
		next = value + 1;
		if (!match(p, TOKEN_COMMA))
			break;
	}
	if (!expect_closing(p, TOKEN_RCURLY, "'}'", open))
		return false;
	if (!any)
		error_at(p, open.offset, 1, "use of empty enum");

	/* Like GCC: unsigned int unless some value is negative. */
	type_enum_complete(&p->types, e, min < 0 ? TY_INT : TY_UINT);
	*out = e;
	return true;
}

/* Declaration specifiers (C11 6.7). `allow_storage` is false for type names. */
static bool parse_declspec(struct parser *p, struct declspec *ds, bool allow_storage)
{
	enum { B_VOID = 1, B_CHAR, B_INT, B_FLOAT, B_DOUBLE, B_BOOL, B_OTHER };
	u32 base = 0, nlong = 0, nshort = 0, nsigned = 0, nunsigned = 0;
	u8 quals = 0;
	struct token first = { 0 };
	type_id other = TY_INT;

	memset(ds, 0, sizeof(*ds));
	ds->offset = p->tok.offset;

	for (;;) {
		struct token t = p->tok;
		u32 add = 0;
		u8 q = 0;

		switch (t.type) {
		case TOKEN_CONST: q = Q_CONST; break;
		case TOKEN_VOLATILE: q = Q_VOLATILE; break;
		case TOKEN_RESTRICT: q = Q_RESTRICT; break;
		case TOKEN_TYPEDEF: case TOKEN_EXTERN: case TOKEN_STATIC: case TOKEN_AUTO: case TOKEN_REGISTER: {
			advance(p);
			if (!allow_storage) {
				error_tok(p, t, "type name does not allow storage class to be specified");
				continue;
			}
			u8 sc = t.type == TOKEN_TYPEDEF ? SC_TYPEDEF : t.type == TOKEN_EXTERN ? SC_EXTERN
				: t.type == TOKEN_STATIC ? SC_STATIC : t.type == TOKEN_AUTO ? SC_AUTO : SC_REGISTER;
			if (ds->storage == sc) {
				warning_at(p, t.offset, t.length, "duplicate '%.*s' declaration specifier", TOK(p, t));
			} else if (ds->storage) {
				error_tok(p, t, "cannot combine with previous '%.*s' declaration specifier",
					  (int)ds->storage_length, p->lex.source + ds->storage_offset);
			} else {
				ds->storage = sc;
				ds->storage_offset = t.offset;
				ds->storage_length = t.length;
			}
			continue;
		}
		case TOKEN_INLINE:
			ds->is_inline = true;
			advance(p);
			continue;
		case TOKEN_NORETURN:
			ds->is_noreturn = true;
			advance(p);
			continue;
		case TOKEN_THREAD_LOCAL: case TOKEN_ALIGNAS: case TOKEN_ATOMIC:
			error_tok(p, t, "'%.*s' is not supported yet", TOK(p, t));
			advance(p);
			continue;
		case TOKEN_VOID: add = B_VOID; break;
		case TOKEN_CHAR: add = B_CHAR; break;
		case TOKEN_INT: add = B_INT; break;
		case TOKEN_FLOAT: add = B_FLOAT; break;
		case TOKEN_DOUBLE: add = B_DOUBLE; break;
		case TOKEN_BOOL: add = B_BOOL; break;
		case TOKEN_SHORT:
			advance(p);
			if (nshort || nlong)
				error_tok(p, t, "cannot combine with previous '%s' declaration specifier", nshort ? "short" : "long");
			else
				nshort = 1;
			continue;
		case TOKEN_LONG:
			advance(p);
			if (nshort)
				error_tok(p, t, "cannot combine with previous 'short' declaration specifier");
			else if (nlong == 2)
				error_tok(p, t, "'long long long' is invalid");
			else
				nlong += 1;
			continue;
		case TOKEN_SIGNED:
		case TOKEN_UNSIGNED: {
			advance(p);
			bool is_signed = t.type == TOKEN_SIGNED;
			if ((is_signed && nsigned) || (!is_signed && nunsigned))
				warning_at(p, t.offset, t.length, "duplicate '%.*s' declaration specifier", TOK(p, t));
			else if (nsigned || nunsigned)
				error_tok(p, t, "cannot combine with previous '%s' declaration specifier",
					  nsigned ? "signed" : "unsigned");
			else if (is_signed)
				nsigned = 1;
			else
				nunsigned = 1;
			continue;
		}
		case TOKEN_ENUM:
			advance(p);
			if (base) {
				error_tok(p, t, "cannot combine with previous '%.*s' declaration specifier", TOK(p, first));
				return false;
			}
			if (!parse_enum(p, ds, &other))
				return false;
			base = B_OTHER;
			first = t;
			continue;
		case TOKEN_STRUCT:
		case TOKEN_UNION:
			/* Not supported yet: skip `struct tag { ... }` and continue as int. */
			error_tok(p, t, "%s types are not supported yet", t.type == TOKEN_STRUCT ? "struct" : "union");
			advance(p);
			match(p, TOKEN_IDENTIFIER);
			if (match_peek(p, TOKEN_LCURLY))
				skip_group(p);
			ds->declared_tag = true;
			if (!base)
				base = B_INT;
			first = t;
			continue;
		case TOKEN_COMPLEX: case TOKEN_IMAGINARY: case TOKEN_BITINT: case TOKEN_TYPEOF: case TOKEN_TYPEOF_UNQUAL:
			error_tok(p, t, "'%.*s' is not supported yet", TOK(p, t));
			advance(p);
			if (match_peek(p, TOKEN_LPAREN))
				skip_group(p); /* typeof(...), _BitInt(N) */
			continue;
		case TOKEN_IDENTIFIER:
			if (!base && !nlong && !nshort && !nsigned && !nunsigned && is_typedef_name(p, t)) {
				other = p->ents[lookup(p, t)].type;
				base = B_OTHER;
				first = t;
				advance(p);
				continue;
			}
			goto done;
		default:
			goto done;
		}

		advance(p);
		if (q) {
			if (quals & q)
				warning_at(p, t.offset, t.length, "duplicate '%.*s' declaration specifier", TOK(p, t));
			quals |= q;
			continue;
		}
		if (base) {
			error_tok(p, t, "cannot combine with previous '%.*s' declaration specifier", TOK(p, first));
			continue;
		}
		base = add;
		first = t;
	}

done:;
	bool sized = nlong || nshort, sign = nsigned || nunsigned;
	if (!base && !sized && !sign) {
		if (!quals && !ds->storage && !ds->is_inline && !ds->is_noreturn)
			return false; /* not a declaration */
		error_at(p, p->tok.offset, p->tok.length ? p->tok.length : 1,
			 "type specifier missing, defaults to 'int'; ISO C99 and later do not support implicit int");
		base = B_INT;
	}

	type_id t;
	switch (base) {
	case B_VOID: case B_FLOAT: case B_BOOL: case B_OTHER:
		if (sign || sized) {
			const char *spec = nunsigned ? "unsigned" : nsigned ? "signed" : nshort ? "short" : "long";
			const char *ty = base == B_VOID ? "void" : base == B_FLOAT ? "float" : base == B_BOOL ? "_Bool" : NULL;
			if (ty)
				error_tok(p, first, "'%s %s' is invalid", spec, ty);
			else
				error_tok(p, first, "cannot combine with previous '%s' declaration specifier", spec);
		}
		t = base == B_VOID ? TY_VOID : base == B_FLOAT ? TY_FLOAT : base == B_BOOL ? TY_BOOL : other;
		break;
	case B_DOUBLE:
		if (sign || nshort || nlong > 1)
			error_tok(p, first, "'%s double' is invalid", sign ? (nunsigned ? "unsigned" : "signed")
								      : nshort ? "short" : "long long");
		t = nlong ? TY_LDOUBLE : TY_DOUBLE;
		break;
	case B_CHAR:
		if (sized)
			error_tok(p, first, "'%s char' is invalid", nshort ? "short" : "long");
		t = nunsigned ? TY_UCHAR : nsigned ? TY_SCHAR : TY_CHAR;
		break;
	default: /* int, or int implied by short/long/signed/unsigned */
		if (nshort)
			t = nunsigned ? TY_USHORT : TY_SHORT;
		else if (nlong == 1)
			t = nunsigned ? TY_ULONG : TY_LONG;
		else if (nlong == 2)
			t = nunsigned ? TY_ULLONG : TY_LLONG;
		else
			t = nunsigned ? TY_UINT : TY_INT;
	}

	ds->type = type_qualified(&p->types, t, quals);
	return true;
}

/* Skip a balanced (), [] or {} group starting at the current token. */
static void skip_group(struct parser *p)
{
	u32 depth = 0;
	do {
		enum token_type t = p->tok.type;
		if (t == TOKEN_LPAREN || t == TOKEN_LSQUARE || t == TOKEN_LCURLY)
			depth += 1;
		else if (t == TOKEN_RPAREN || t == TOKEN_RSQUARE || t == TOKEN_RCURLY)
			depth -= 1;
		advance(p);
	} while (depth && !match_peek(p, TOKEN_END));
}

/*
 * Pointer and array declarators are not supported yet: report them once
 * and skip them, keeping the base type, so that the rest of the program
 * is still checked without a cascade of follow-up errors.
 */
static void skip_derived(struct parser *p)
{
	bool reported = false;
	while (match_peek(p, TOKEN_STAR) || match_peek(p, TOKEN_LSQUARE)) {
		if (!reported) {
			error_tok(p, p->tok, "%s types are not supported yet", match_peek(p, TOKEN_STAR) ? "pointer" : "array");
			reported = true;
		}
		if (match(p, TOKEN_STAR)) {
			while (match(p, TOKEN_CONST) || match(p, TOKEN_VOLATILE) || match(p, TOKEN_RESTRICT))
				;
		} else {
			skip_group(p);
		}
	}
}

/* A type name for casts, sizeof and _Alignof (no abstract declarators yet). */
static bool parse_type_name(struct parser *p, type_id *out)
{
	struct declspec ds;
	if (!parse_declspec(p, &ds, false)) {
		error_expected(p, "type name");
		return false;
	}
	skip_derived(p);
	*out = ds.type;
	return true;
}

/* ---------------------------------------------------------------- */
/* Expressions                                                      */
/* ---------------------------------------------------------------- */

static bool parse_expression(struct parser *p, struct value *out);
static bool parse_assignment(struct parser *p, struct value *out);
static bool parse_cast(struct parser *p, struct value *out);

/* "use of undeclared identifier", with a suggestion when a visible name is close. */
static void report_undeclared(struct parser *p, struct token name)
{
	const char *s = p->lex.source + name.offset;
	/* Allow one edit per three characters (none for 1-2 letter names), at most 3. */
	u32 limit = name.length / 3;
	if (limit > 3)
		limit = 3;
	if (!limit) {
		error_tok(p, name, "use of undeclared identifier '%.*s'", TOK(p, name));
		return;
	}
	u32 best = limit + 1, best_i = UINT32_MAX;

	for (u32 i = p->nents; i-- > 0;) {
		const struct entity *e = &p->ents[i];
		if (p->syms.syms[e->symbol].binding != (i32)i)
			continue; /* shadowed */
		u32 d = diag_edit_distance(s, name.length, p->lex.source + e->decl_offset, e->decl_length, limit);
		if (d < best) {
			best = d;
			best_i = i;
		}
	}
	if (best_i != UINT32_MAX) {
		const struct entity *e = &p->ents[best_i];
		error_tok(p, name, "use of undeclared identifier '%.*s'; did you mean '%.*s'?", TOK(p, name),
			  (int)e->decl_length, p->lex.source + e->decl_offset);
		note_at(p, e->decl_offset, e->decl_length, "'%.*s' declared here", (int)e->decl_length,
			p->lex.source + e->decl_offset);
		return;
	}
	error_tok(p, name, "use of undeclared identifier '%.*s'", TOK(p, name));
}

static bool parse_identifier(struct parser *p, struct value *out)
{
	struct token name = p->tok;
	advance(p);

	i32 index = lookup(p, name);
	if (index < 0) {
		report_undeclared(p, name);
		parser_sync(p);
		return false;
	}

	struct entity *e = &p->ents[index];
	u32 begin = name.offset, end = name.offset + name.length;
	switch (e->kind) {
	case ENT_ENUM_CONST:
		*out = e->v;
		out->begin = begin;
		out->end = end;
		return true;
	case ENT_TYPEDEF:
		error_tok(p, name, "unexpected type name '%.*s': expected expression", TOK(p, name));
		parser_sync(p);
		return false;
	case ENT_FUNCTION:
		if (match_peek(p, TOKEN_LPAREN))
			error_tok(p, name, "function calls are not supported yet");
		else
			error_tok(p, name, "functions cannot be used as values yet");
		parser_sync(p);
		return false;
	default:
		break;
	}

	/* A variable read; `x = ...` is a write, not a read. */
	if (!match_peek(p, TOKEN_EQ)) {
		e->used = true;
		if (!e->init && !p->unevaluated && live(p->ctrl)) {
			warning_at(p, begin, name.length, "variable '%.*s' is uninitialized when used here", TOK(p, name));
			note_at(p, e->decl_offset, e->decl_length, "variable '%.*s' is declared here", TOK(p, name));
			e->init = true; /* warn once; the value is indeterminate, use 0 */
		}
	}

	*out = e->v;
	out->type = e->type;
	out->var = (u32)index + 1;
	out->begin = begin;
	out->end = end;
	out->flags = 0;
	return true;
}

static bool parse_primary(struct parser *p, struct value *out)
{
	struct token t = p->tok;

	switch (t.type) {
	case TOKEN_INTEGER:
		advance(p);
		return parse_integer_literal(p, t, out);
	case TOKEN_REAL:
		advance(p);
		return parse_float_literal(p, t, out);
	case TOKEN_CHARACTER:
		advance(p);
		return parse_char_literal(p, t, out);
	case TOKEN_TRUE:
	case TOKEN_FALSE:
		advance(p);
		*out = imm_value(TY_BOOL, t.type == TOKEN_TRUE, t.offset, t.offset + t.length, V_ICE);
		return true;
	case TOKEN_STRING:
		error_at(p, t.offset - 1, t.length + 2, "string literals are not supported yet");
		advance(p);
		return false;
	case TOKEN_IDENTIFIER:
		return parse_identifier(p, out);
	case TOKEN_LPAREN:
		advance(p);
		if (!parse_expression(p, out))
			return false;
		if (!expect_closing(p, TOKEN_RPAREN, "')'", t)) {
			discard(p, *out);
			return false;
		}
		out->begin = t.offset;
		out->end = prev_end(p);
		out->flags &= (u8)~V_ASSIGN; /* parenthesized: no -Wparentheses */
		return true;
	case TOKEN_GENERIC:
		error_tok(p, t, "'_Generic' is not supported yet");
		parser_sync(p);
		return false;
	default:
		error_expected(p, "expression");
		return false;
	}
}

/* Check `v` designates a modifiable variable. Returns its entity index or -1. */
static i32 require_modifiable(struct parser *p, struct value v)
{
	if (!v.var) {
		error_value(p, v, "expression is not assignable");
		return -1;
	}
	struct entity *e = &p->ents[v.var - 1];
	if (type_get(&p->types, e->type)->quals & Q_CONST) {
		char a[128];
		error_value(p, v, "cannot assign to variable '%.*s' with const-qualified type '%s'",
			    (int)e->decl_length, p->lex.source + e->decl_offset, tname(p, e->type, a));
		note_at(p, e->decl_offset, e->decl_length, "variable '%.*s' declared const here",
			(int)e->decl_length, p->lex.source + e->decl_offset);
		return -1;
	}
	return (i32)(v.var - 1);
}

static void combine(struct parser *p, enum token_type op, struct value *lhs, struct value rhs, struct token op_tok);

/* ++x, --x, x++, x--: x = x +/- 1; the value is the new or the old one. */
static bool increment(struct parser *p, struct value *v, struct token op_tok, bool postfix)
{
	char a[128];
	if (!type_is_arith(&p->types, v->type)) {
		error_value(p, *v, "cannot %s value of type '%s'",
			    op_tok.type == TOKEN_PLUS_PLUS ? "increment" : "decrement", tname(p, v->type, a));
		return false;
	}
	i32 index = require_modifiable(p, *v);
	if (index < 0)
		return false;

	type_id t = type_unqualified(&p->types, v->type);
	struct value old = *v;
	old.var = 0;
	old.flags = 0;
	old.type = t;

	pin(p, old.node); /* survives the re-binding, for the postfix value */
	struct value next = old;
	struct value one = imm_value(TY_INT, 1, op_tok.offset, op_tok.offset + op_tok.length, 0);
	combine(p, op_tok.type == TOKEN_PLUS_PLUS ? TOKEN_PLUS : TOKEN_MINUS, &next, one, op_tok);
	next = convert(p, next, t);
	bind(p, (u32)index, next.node, next.imm, true);
	unpin(p, old.node);

	u32 begin = postfix ? v->begin : op_tok.offset;
	if (postfix) {
		*v = old;
	} else {
		pin(p, next.node); /* old and next may share a node */
		discard(p, old);
		unpin(p, next.node);
		*v = next;
	}
	v->var = 0;
	v->flags = V_EFFECT;
	v->begin = begin;
	v->end = prev_end(p);
	return true;
}

static bool parse_postfix(struct parser *p, struct value *out)
{
	if (!parse_primary(p, out))
		return false;

	for (;;) {
		struct token t = p->tok;
		switch (t.type) {
		case TOKEN_PLUS_PLUS:
		case TOKEN_MINUS_MINUS:
			advance(p);
			if (!increment(p, out, t, true))
				return false;
			continue;
		case TOKEN_LPAREN:
			error_tok(p, t, "called object is not a function or function pointer");
			parser_sync(p);
			return false;
		case TOKEN_LSQUARE:
			error_tok(p, t, "subscripted value is not an array or pointer");
			parser_sync(p);
			return false;
		case TOKEN_DOT:
		case TOKEN_ARROW:
			error_tok(p, t, "member access is not supported yet");
			parser_sync(p);
			return false;
		default:
			return true;
		}
	}
}

/* sizeof expr, sizeof(type), _Alignof(type). */
static bool parse_sizeof(struct parser *p, struct value *out, struct token kw)
{
	bool is_align = kw.type == TOKEN_ALIGNOF;
	type_id t;
	char a[128];
	bool have = false;

	if (match_peek(p, TOKEN_LPAREN)) {
		/* `(` followed by a type name: sizeof(type) */
		struct lex_state s = save_lex(p);
		struct token open = p->tok;
		advance(p);
		if (starts_type_name(p)) {
			if (!parse_type_name(p, &t) || !expect_closing(p, TOKEN_RPAREN, "')'", open))
				return false;
			have = true;
		} else {
			restore_lex(p, s);
		}
	}
	if (!have) {
		if (is_align) {
			error_expected(p, "'(' and a type name after '_Alignof'");
			return false;
		}
		/* sizeof expression: the operand is not evaluated. */
		struct uneval u;
		struct value v;
		begin_unevaluated(p, &u);
		bool ok = parse_cast(p, &v);
		if (ok)
			discard(p, v);
		end_unevaluated(p, &u);
		if (!ok)
			return false;
		t = v.type;
	}

	u32 len = prev_end(p) - kw.offset;
	if (type_kind(&p->types, t) == TY_FUNCTION) {
		error_at(p, kw.offset, len, "invalid application of '%.*s' to a function type", TOK(p, kw));
		return false;
	}
	if (!type_is_complete(&p->types, t)) {
		error_at(p, kw.offset, len, "invalid application of '%.*s' to an incomplete type '%s'",
			 TOK(p, kw), tname(p, t, a));
		return false;
	}
	const struct type *ty = type_get(&p->types, t);
	*out = imm_value(TY_ULONG, is_align ? ty->align : ty->size, kw.offset, prev_end(p), V_ICE);
	return true;
}

static bool parse_unary(struct parser *p, struct value *out)
{
	struct token t = p->tok;
	char a[128];

	switch (t.type) {
	case TOKEN_PLUS_PLUS:
	case TOKEN_MINUS_MINUS:
		advance(p);
		if (!parse_cast(p, out))
			return false;
		return increment(p, out, t, false);

	case TOKEN_PLUS:
	case TOKEN_MINUS:
	case TOKEN_TILDE:
	case TOKEN_BANG: {
		advance(p);
		struct value v;
		if (!parse_cast(p, &v))
			return false;
		u32 begin = t.offset, end = v.end;
		bool ok = t.type == TOKEN_TILDE ? type_is_integer(&p->types, v.type)
			: t.type == TOKEN_BANG ? type_is_scalar(&p->types, v.type)
			: type_is_arith(&p->types, v.type);
		if (!ok) {
			error_at(p, begin, end - begin, "invalid argument type '%s' to unary expression", tname(p, v.type, a));
			discard(p, v);
			return false;
		}
		if (t.type == TOKEN_BANG) {
			struct value tv = truth(p, v);
			if (is_imm(tv)) {
				*out = imm_value(TY_INT, !tv.imm, begin, end, tv.flags & V_ICE);
				return true;
			}
			ir_ref r = ir_binary(&p->ir, NODE_EQ, tv.node, ir_const(&p->ir, IR_I32, 0));
			*out = from_node(p, r, TY_INT, begin, end, 0);
			return true;
		}
		type_id pt = type_promote(&p->types, v.type);
		v = convert(p, v, pt);
		if (t.type == TOKEN_PLUS) {
			*out = v;
			out->begin = begin;
			return true;
		}
		struct ctype it = irt(p, pt);
		enum ir_op op = t.type == TOKEN_TILDE ? NODE_NOT : it.kind == IRT_FLOAT ? NODE_FNEG : NODE_NEG;
		u8 flags = v.flags & V_ICE;
		if (is_imm(v)) {
			i64 r;
			ir_fold(op, it, it, v.imm, 0, &r);
			if (op == NODE_NEG && type_is_signed(&p->types, pt) && v.imm != 0 && r == v.imm) {
				char x[48];
				warning_at(p, begin, end - begin, "overflow in expression; result is %s with type '%s'",
					   imm_text(p, pt, r, x), tname(p, pt, a));
			}
			*out = imm_value(pt, r, begin, end, flags);
			return true;
		}
		*out = from_node(p, ir_unary(&p->ir, op, it, v.node), pt, begin, end, flags);
		return true;
	}

	case TOKEN_SIZEOF:
	case TOKEN_ALIGNOF:
		advance(p);
		return parse_sizeof(p, out, t);

	case TOKEN_AND:
	case TOKEN_STAR:
		error_tok(p, t, "pointers are not supported yet");
		parser_sync(p);
		return false;

	default:
		return parse_postfix(p, out);
	}
}

/* Cast expression: `(type-name) cast-expression`, or a unary expression. */
static bool parse_cast_inner(struct parser *p, struct value *out)
{
	if (!match_peek(p, TOKEN_LPAREN))
		return parse_unary(p, out);

	struct lex_state s = save_lex(p);
	struct token open = p->tok;
	advance(p);
	if (!starts_type_name(p)) {
		restore_lex(p, s);
		return parse_unary(p, out);
	}

	type_id t;
	char a[128];
	if (!parse_type_name(p, &t) || !expect_closing(p, TOKEN_RPAREN, "')'", open))
		return false;
	if (match_peek(p, TOKEN_LCURLY)) {
		error_tok(p, p->tok, "compound literals are not supported yet");
		parser_sync(p);
		return false;
	}
	struct value v;
	if (!parse_cast(p, &v))
		return false;

	bool to_void = type_kind(&p->types, t) == TY_VOID;
	if (!to_void && !type_is_scalar(&p->types, t)) {
		error_at(p, open.offset, v.end - open.offset, "used type '%s' where arithmetic or pointer type is required",
			 tname(p, t, a));
		discard(p, v);
		return false;
	}
	if (!to_void && !type_is_scalar(&p->types, v.type)) {
		error_at(p, open.offset, v.end - open.offset, "operand of type '%s' where arithmetic or pointer type is required",
			 tname(p, v.type, a));
		discard(p, v);
		return false;
	}
	u8 effect = v.flags & V_EFFECT;
	*out = convert(p, v, t);
	out->begin = open.offset;
	/* (void)x marks a value as deliberately unused. */
	out->flags |= to_void ? V_EFFECT : effect;
	return true;
}

static bool parse_cast(struct parser *p, struct value *out)
{
	if (!enter(p))
		return false;
	bool ok = parse_cast_inner(p, out);
	leave(p);
	return ok;
}

/* Exact signed overflow check when folding constants of a signed type. */
static bool signed_overflow(enum ir_op op, u32 bits, i64 x, i64 y)
{
	if (bits < 64) {
		/* Exact in 64 bits: the operands fit in 32. */
		i64 r = op == NODE_ADD ? x + y : op == NODE_SUB ? x - y : x * y;
		i64 lim = (i64)1 << (bits - 1);
		return r < -lim || r >= lim;
	}
	switch (op) {
	case NODE_ADD:
		return (y > 0 && x > INT64_MAX - y) || (y < 0 && x < INT64_MIN - y);
	case NODE_SUB:
		return (y < 0 && x > INT64_MAX + y) || (y > 0 && x < INT64_MIN + y);
	case NODE_MUL:
		if (x == 0 || y == 0)
			return false;
		if (x == -1)
			return y == INT64_MIN;
		if (y == -1)
			return x == INT64_MIN;
		if (x > 0)
			return y > 0 ? x > INT64_MAX / y : y < INT64_MIN / x;
		return y > 0 ? x < INT64_MIN / y : x < INT64_MAX / y;
	default:
		return false;
	}
}

/*
 * `*lhs op rhs` for the arithmetic, bitwise, shift and comparison
 * operators (C11 6.5.5 - 6.5.10), with the usual arithmetic
 * conversions; consumes both operands. Constants fold without nodes.
 * On a type error, reports it and sets *lhs to a placeholder int 0.
 */
static void combine(struct parser *p, enum token_type op, struct value *lhs, struct value rhs, struct token op_tok)
{
	struct types *ts = &p->types;
	char a[128], b[128];
	u32 begin = lhs->begin, end = rhs.end;
	bool integer_only = op == TOKEN_PERC || op == TOKEN_LSHIFT || op == TOKEN_RSHIFT
		|| op == TOKEN_AND || op == TOKEN_HAT || op == TOKEN_PIPE;
	bool compare = op == TOKEN_LESS_THAN || op == TOKEN_GREATER_THAN || op == TOKEN_LESS_EQ
		|| op == TOKEN_GREATER_EQ || op == TOKEN_DOUBLE_EQ || op == TOKEN_NOT_EQ;

	bool ok = integer_only ? type_is_integer(ts, lhs->type) && type_is_integer(ts, rhs.type)
			       : type_is_arith(ts, lhs->type) && type_is_arith(ts, rhs.type);
	if (!ok) {
		error_at(p, begin, end - begin, "invalid operands to binary expression ('%s' and '%s')",
			 tname(p, lhs->type, a), tname(p, rhs.type, b));
		discard(p, *lhs);
		discard(p, rhs);
		*lhs = imm_value(TY_INT, 0, begin, end, 0);
		return;
	}

	u8 flags = (u8)((lhs->flags & rhs.flags & V_ICE) | ((lhs->flags | rhs.flags) & V_EFFECT));
	type_id t, rt;
	if (op == TOKEN_LSHIFT || op == TOKEN_RSHIFT) {
		t = type_promote(ts, lhs->type);
		rt = type_promote(ts, rhs.type);
	} else {
		if (compare && p->opt->wextra && type_is_integer(ts, lhs->type) && type_is_integer(ts, rhs.type)) {
			type_id pl = type_promote(ts, lhs->type), pr = type_promote(ts, rhs.type);
			bool sl = type_is_signed(ts, pl), sr = type_is_signed(ts, pr);
			/* Non-negative constants and narrower unsigned operands convert safely. */
			bool safe = (sl && is_imm(*lhs) && lhs->imm >= 0) || (sr && is_imm(rhs) && rhs.imm >= 0)
				|| (!sl && type_get(ts, pl)->size < type_get(ts, pr)->size)
				|| (!sr && type_get(ts, pr)->size < type_get(ts, pl)->size);
			if (sl != sr && !safe)
				warning_at(p, begin, end - begin, "comparison of integers of different signs: '%s' and '%s'",
					   tname(p, lhs->type, a), tname(p, rhs.type, b));
		}
		t = rt = type_usual_arith(ts, lhs->type, rhs.type);
	}
	/* With value numbering both operands may be one node: converting one
	 * must not delete the other, so each is pinned while the other converts. */
	pin(p, rhs.node);
	struct value x = convert(p, *lhs, t);
	pin(p, x.node);
	unpin(p, rhs.node);
	struct value y = convert(p, rhs, rt);
	unpin(p, x.node);
	struct ctype it = irt(p, t);
	bool fl = it.kind == IRT_FLOAT, sgn = type_is_signed(ts, t);
	bool swap = false;
	enum ir_op iop;

	switch (op) {
	case TOKEN_STAR: iop = fl ? NODE_FMUL : NODE_MUL; break;
	case TOKEN_SLASH: iop = fl ? NODE_FDIV : sgn ? NODE_SDIV : NODE_UDIV; break;
	case TOKEN_PERC: iop = sgn ? NODE_SMOD : NODE_UMOD; break;
	case TOKEN_PLUS: iop = fl ? NODE_FADD : NODE_ADD; break;
	case TOKEN_MINUS: iop = fl ? NODE_FSUB : NODE_SUB; break;
	case TOKEN_LSHIFT: iop = NODE_SHL; break;
	case TOKEN_RSHIFT: iop = sgn ? NODE_SAR : NODE_SHR; break;
	case TOKEN_AND: iop = NODE_AND; break;
	case TOKEN_HAT: iop = NODE_XOR; break;
	case TOKEN_PIPE: iop = NODE_OR; break;
	case TOKEN_DOUBLE_EQ: iop = fl ? NODE_FEQ : NODE_EQ; break;
	case TOKEN_NOT_EQ: iop = fl ? NODE_FNE : NODE_NE; break;
	case TOKEN_LESS_THAN: iop = fl ? NODE_FLT : sgn ? NODE_SLT : NODE_ULT; break;
	case TOKEN_LESS_EQ: iop = fl ? NODE_FLE : sgn ? NODE_SLE : NODE_ULE; break;
	case TOKEN_GREATER_THAN: iop = fl ? NODE_FLT : sgn ? NODE_SLT : NODE_ULT; swap = true; break;
	case TOKEN_GREATER_EQ: iop = fl ? NODE_FLE : sgn ? NODE_SLE : NODE_ULE; swap = true; break;
	default: iop = NODE_ADD;
	}

	/* Diagnostics on constant operands. */
	if ((iop == NODE_SDIV || iop == NODE_UDIV || iop == NODE_SMOD || iop == NODE_UMOD) && is_imm(y) && y.imm == 0)
		warning_at(p, op_tok.offset, end - op_tok.offset, "%s by zero is undefined",
			   op == TOKEN_PERC ? "remainder" : "division");
	if ((iop == NODE_SHL || iop == NODE_SAR || iop == NODE_SHR) && is_imm(y)) {
		if (type_is_signed(ts, rt) && y.imm < 0)
			warning_at(p, y.begin, y.end - y.begin, "shift count is negative");
		else if ((u64)y.imm >= it.bits)
			warning_at(p, y.begin, y.end - y.begin, "shift count >= width of type");
	}

	type_id result = compare ? TY_INT : t;
	if (is_imm(x) && is_imm(y)) {
		i64 r;
		i64 l = swap ? y.imm : x.imm, rr = swap ? x.imm : y.imm;
		if (ir_fold(iop, it, irt(p, result), l, rr, &r)) {
			if (sgn && !fl && (iop == NODE_ADD || iop == NODE_SUB || iop == NODE_MUL)
					&& signed_overflow(iop, it.bits, x.imm, y.imm)) {
				char v[48];
				warning_at(p, begin, end - begin, "overflow in expression; result is %s with type '%s'",
					   imm_text(p, t, r, v), tname(p, t, a));
			}
			*lhs = imm_value(result, r, begin, end, flags);
			return;
		}
		flags &= (u8)~V_ICE; /* undefined: not a constant */
	}

	ir_ref xn = materialize(p, x);
	ir_ref yn = materialize(p, y); /* ir_const() never deletes nodes */
	ir_ref r = swap ? ir_binary(&p->ir, iop, yn, xn) : ir_binary(&p->ir, iop, xn, yn);
	*lhs = from_node(p, r, result, begin, end, flags & (u8)~V_ICE);
}

static int binary_precedence(enum token_type t)
{
	switch (t) {
	case TOKEN_STAR: case TOKEN_SLASH: case TOKEN_PERC: return 10;
	case TOKEN_PLUS: case TOKEN_MINUS: return 9;
	case TOKEN_LSHIFT: case TOKEN_RSHIFT: return 8;
	case TOKEN_LESS_THAN: case TOKEN_GREATER_THAN: case TOKEN_LESS_EQ: case TOKEN_GREATER_EQ: return 7;
	case TOKEN_DOUBLE_EQ: case TOKEN_NOT_EQ: return 6;
	case TOKEN_AND: return 5;
	case TOKEN_HAT: return 4;
	case TOKEN_PIPE: return 3;
	case TOKEN_DOUBLE_AND: return 2;
	case TOKEN_OR: return 1;
	default: return 0;
	}
}

static bool parse_binary(struct parser *p, int min_prec, struct value *lhs);

/* Right operand of a binary operator of precedence `prec`. */
static bool parse_operand(struct parser *p, int prec, struct value *out)
{
	if (!parse_cast(p, out))
		return false;
	return parse_binary(p, prec + 1, out);
}

/* `lhs && rhs` / `lhs || rhs`: rhs is only evaluated when needed (C11 6.5.13). */
static bool parse_logical(struct parser *p, struct value *lhs, struct token op_tok, int prec)
{
	bool is_and = op_tok.type == TOKEN_DOUBLE_AND;
	const char *name = is_and ? "&&" : "||";
	char a[128];

	if (!type_is_scalar(&p->types, lhs->type)) {
		error_value(p, *lhs, "invalid operand to '%s' of type '%s'", name, tname(p, lhs->type, a));
		discard(p, *lhs);
		return false;
	}
	struct value l = truth(p, *lhs);
	u32 begin = lhs->begin;
	struct value r;

	if (is_imm(l)) {
		bool short_circuit = is_and ? !l.imm : l.imm;
		bool ok;
		if (short_circuit) {
			struct uneval u;
			begin_unevaluated(p, &u);
			ok = parse_operand(p, prec, &r);
			if (ok)
				discard(p, r);
			end_unevaluated(p, &u);
		} else {
			ok = parse_operand(p, prec, &r);
		}
		if (!ok)
			return false;
		if (!type_is_scalar(&p->types, r.type)) {
			error_value(p, r, "invalid operand to '%s' of type '%s'", name, tname(p, r.type, a));
			if (!short_circuit)
				discard(p, r);
			return false;
		}
		u8 flags = (u8)((l.flags & r.flags & V_ICE) | (short_circuit ? 0 : r.flags & V_EFFECT));
		if (short_circuit) {
			*lhs = imm_value(TY_INT, !is_and, begin, r.end, flags);
		} else {
			*lhs = truth(p, r);
			lhs->begin = begin;
			lhs->flags = flags;
		}
		return true;
	}

	struct arena_mark mark = arena_snapshot(&p->arena);
	ir_ref ct, cf;
	branch(p, l, &ct, &cf);
	struct snapshot shortcut = snapshot_take(p, is_and ? cf : ct);
	p->ctrl = is_and ? ct : cf;

	bool ok = parse_operand(p, prec, &r);
	if (ok && !type_is_scalar(&p->types, r.type)) {
		error_value(p, r, "invalid operand to '%s' of type '%s'", name, tname(p, r.type, a));
		discard(p, r);
		ok = false;
	}
	if (!ok) {
		snapshot_restore(p, &shortcut);
		snapshot_release(p, &shortcut);
		arena_restore(&p->arena, mark);
		return false;
	}

	struct value rt = truth(p, r);
	ir_ref rn = materialize(p, rt);
	pin(p, rn);

	u32 order[2];
	u32 nlive = merge2(p, &shortcut, order); /* order: 0 = short-circuit path */
	ir_ref shortval = ir_const(&p->ir, IR_I32, !is_and);
	ir_ref result;
	if (nlive == 2) {
		ir_ref vals[2] = { order[0] == 0 ? shortval : rn, order[1] == 0 ? shortval : rn };
		result = ir_phi_simplify(&p->ir, ir_phi(&p->ir, p->ctrl, IR_I32, 2, vals));
	} else {
		result = nlive == 1 && order[0] == 1 ? rn : shortval;
	}
	*lhs = from_node(p, result, TY_INT, begin, r.end, r.flags & V_EFFECT);
	unpin(p, rn);
	if (result != rn)
		ir_kill_if_unused(&p->ir, rn);
	if (lhs->node != shortval)
		ir_kill_if_unused(&p->ir, shortval);
	snapshot_release(p, &shortcut);
	arena_restore(&p->arena, mark);
	return true;
}

/* Precedence climbing over the binary operators. */
static bool parse_binary(struct parser *p, int min_prec, struct value *lhs)
{
	for (;;) {
		struct token op_tok = p->tok;
		int prec = binary_precedence(op_tok.type);
		if (prec == 0 || prec < min_prec)
			return true;
		advance(p);

		if (op_tok.type == TOKEN_DOUBLE_AND || op_tok.type == TOKEN_OR) {
			if (!parse_logical(p, lhs, op_tok, prec))
				return false;
			continue;
		}

		struct value rhs;
		pin(p, lhs->node); /* nodes built for rhs may share or delete nodes */
		bool ok = parse_operand(p, prec, &rhs);
		unpin(p, lhs->node);
		if (!ok) {
			discard(p, *lhs);
			return false;
		}
		combine(p, op_tok.type, lhs, rhs, op_tok);
	}
}

/* Release the temporaries of a failed `?:`. */
static void conditional_cleanup(struct parser *p, struct snapshot *then, struct snapshot *entry, struct arena_mark mark)
{
	if (then->vals)
		snapshot_release(p, then);
	snapshot_release(p, entry);
	arena_restore(&p->arena, mark);
}

/* `c ? a : b` (C11 6.5.15). */
static bool parse_conditional_inner(struct parser *p, struct value *out)
{
	if (!parse_cast(p, out) || !parse_binary(p, 1, out))
		return false;
	if (!match_peek(p, TOKEN_QUESTION))
		return true;

	struct token q = p->tok;
	char a[128], b[128];
	advance(p);
	if (!require_scalar(p, *out, "condition of '?:'")) {
		discard(p, *out);
		return false;
	}

	struct value c = truth(p, *out);
	u32 begin = out->begin;
	bool constant = is_imm(c);
	struct arena_mark mark = arena_snapshot(&p->arena);
	struct value x, y;
	struct uneval u;
	ir_ref ct, cf;

	branch(p, c, &ct, &cf);
	struct snapshot entry = snapshot_take(p, cf);
	struct snapshot then = { 0 };

	/* Second operand: the true path (not evaluated if the condition is false). */
	if (constant && !c.imm)
		begin_unevaluated(p, &u);
	else
		p->ctrl = ct;
	bool ok = parse_expression(p, &x);
	if (constant && !c.imm)
		end_unevaluated(p, &u);
	if (ok && !match(p, TOKEN_COLON)) {
		error_expected(p, "':'");
		note_at(p, q.offset, 1, "to match this '?'");
		discard(p, x);
		ok = false;
	}
	if (!ok) {
		conditional_cleanup(p, &then, &entry, mark);
		return false;
	}
	pin(p, x.node);
	if (!constant) {
		then = snapshot_take(p, p->ctrl);
		snapshot_restore(p, &entry);
		p->ctrl = cf;
	}

	/* Third operand: the false path. */
	if (constant && c.imm)
		begin_unevaluated(p, &u);
	ok = parse_conditional(p, &y);
	if (constant && c.imm)
		end_unevaluated(p, &u);
	unpin(p, x.node);
	if (!ok) {
		discard(p, x);
		conditional_cleanup(p, &then, &entry, mark);
		return false;
	}

	/* Result type: usual arithmetic conversions, or void if both are void. */
	type_id t;
	if (is_void(p, x) && is_void(p, y)) {
		t = TY_VOID;
	} else if (type_is_arith(&p->types, x.type) && type_is_arith(&p->types, y.type)) {
		t = type_usual_arith(&p->types, x.type, y.type);
	} else {
		error_at(p, x.begin, y.end - x.begin, "incompatible operand types ('%s' and '%s')",
			 tname(p, x.type, a), tname(p, y.type, b));
		discard(p, x);
		discard(p, y);
		conditional_cleanup(p, &then, &entry, mark);
		return false;
	}

	u8 ice = c.flags & x.flags & y.flags & V_ICE;
	u8 effect = (c.flags | x.flags | y.flags) & V_EFFECT;
	if (constant) {
		struct value chosen = c.imm ? x : y;
		/* With value numbering both arms may be the same node: keep the chosen one alive. */
		pin(p, chosen.node);
		discard(p, c.imm ? y : x);
		unpin(p, chosen.node);
		*out = convert(p, chosen, t);
		out->begin = begin;
		out->end = y.end;
		out->flags = (u8)(effect | (ice && (out->flags & V_ICE) ? V_ICE : 0));
		conditional_cleanup(p, &then, &entry, mark);
		return true;
	}

	ir_ref xn = IR_NONE, yn = IR_NONE;
	if (t != TY_VOID) {
		/* Conversions are pure nodes: they can be built after the fact.
		 * The arms may share a node: pin each while the other converts. */
		pin(p, y.node);
		xn = materialize(p, convert(p, x, t));
		pin(p, xn);
		unpin(p, y.node);
		yn = materialize(p, convert(p, y, t));
		pin(p, yn);
	} else {
		discard(p, x);
		discard(p, y);
	}
	u32 order[2];
	u32 nlive = merge2(p, &then, order); /* order: 0 = true path */
	if (t == TY_VOID) {
		*out = imm_value(TY_VOID, 0, begin, y.end, effect);
	} else {
		ir_ref result;
		if (nlive == 2) {
			ir_ref vals[2] = { order[0] == 0 ? xn : yn, order[1] == 0 ? xn : yn };
			result = ir_phi_simplify(&p->ir, ir_phi(&p->ir, p->ctrl, irt(p, t), 2, vals));
		} else {
			result = nlive == 1 && order[0] == 0 ? xn : yn;
		}
		*out = from_node(p, result, t, begin, y.end, effect);
		unpin(p, xn);
		unpin(p, yn);
		if (result != xn)
			ir_kill_if_unused(&p->ir, xn);
		if (result != yn)
			ir_kill_if_unused(&p->ir, yn);
	}
	conditional_cleanup(p, &then, &entry, mark);
	return true;
}

static bool parse_conditional(struct parser *p, struct value *out)
{
	if (!enter(p))
		return false;
	bool ok = parse_conditional_inner(p, out);
	leave(p);
	return ok;
}

static enum token_type compound_operator(enum token_type t)
{
	switch (t) {
	case TOKEN_PLUS_EQ: return TOKEN_PLUS;
	case TOKEN_MINUS_EQ: return TOKEN_MINUS;
	case TOKEN_STAR_EQ: return TOKEN_STAR;
	case TOKEN_SLASH_EQ: return TOKEN_SLASH;
	case TOKEN_PERC_EQ: return TOKEN_PERC;
	case TOKEN_AND_EQ: return TOKEN_AND;
	case TOKEN_HAT_EQ: return TOKEN_HAT;
	case TOKEN_PIPE_EQ: return TOKEN_PIPE;
	case TOKEN_LSHIFT_EQ: return TOKEN_LSHIFT;
	case TOKEN_RSHIFT_EQ: return TOKEN_RSHIFT;
	default: return TOKEN_ERROR;
	}
}

/* `=` and compound assignment (right-associative, C11 6.5.16). */
static bool parse_assignment_inner(struct parser *p, struct value *out)
{
	if (!parse_conditional(p, out))
		return false;

	struct token op_tok = p->tok;
	enum token_type op = compound_operator(op_tok.type);
	if (op_tok.type != TOKEN_EQ && op == TOKEN_ERROR)
		return true;

	i32 index = require_modifiable(p, *out);
	if (index < 0) {
		discard(p, *out);
		parser_sync(p);
		return false;
	}
	advance(p);

	struct value lhs = *out, rhs;
	type_id t = type_unqualified(&p->types, p->ents[index].type);
	pin(p, lhs.node); /* the old value is needed after parsing the rhs */
	bool ok = parse_assignment(p, &rhs);
	unpin(p, lhs.node);
	if (!ok)
		return false;

	if (op != TOKEN_ERROR) {
		lhs.var = 0;
		combine(p, op, &lhs, rhs, op_tok);
		rhs = convert(p, lhs, t);
	} else if (!convert_implicit(p, &rhs, t, CONV_ASSIGN)) {
		discard(p, rhs);
		return false;
	}

	bind(p, (u32)index, rhs.node, rhs.imm, true);
	*out = rhs;
	out->type = t;
	out->var = 0;
	out->begin = lhs.begin;
	out->flags = V_EFFECT | (op_tok.type == TOKEN_EQ ? V_ASSIGN : 0);
	return true;
}

static bool parse_assignment(struct parser *p, struct value *out)
{
	if (!enter(p))
		return false;
	bool ok = parse_assignment_inner(p, out);
	leave(p);
	return ok;
}

/* Comma expression. */
static bool parse_expression(struct parser *p, struct value *out)
{
	if (!parse_assignment(p, out))
		return false;
	while (match(p, TOKEN_COMMA)) {
		u8 effect = out->flags & V_EFFECT;
		u32 begin = out->begin;
		discard(p, *out);
		if (!parse_assignment(p, out))
			return false;
		out->begin = begin;
		out->var = 0;
		out->flags = (u8)((out->flags & V_EFFECT) | effect); /* not an ICE */
	}
	return true;
}

/* ---------------------------------------------------------------- */
/* Statements                                                       */
/* ---------------------------------------------------------------- */

static void parse_statement(struct parser *p);
static void parse_declaration(struct parser *p, bool file_scope);
static void parse_compound(struct parser *p, struct token open, bool new_scope);

/* `( expression )` after if/while/switch. */
static bool parse_condition(struct parser *p, struct value *out, const char *keyword)
{
	struct token open = p->tok;
	if (!match(p, TOKEN_LPAREN)) {
		if (p->tok.type == TOKEN_END)
			error_at(p, p->tok.offset, 1, "expected '(' after '%s'", keyword);
		else
			error_tok(p, p->tok, "expected '(' after '%s'", keyword);
		parser_sync(p);
		return false;
	}
	if (!parse_expression(p, out)) {
		parser_sync(p);
		return false;
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open)) {
		discard(p, *out);
		return false;
	}
	if (out->flags & V_ASSIGN) {
		warning_at(p, out->begin, out->end - out->begin,
			   "using the result of an assignment as a condition without parentheses");
		note_at(p, out->begin, out->end - out->begin, "place parentheses around the assignment to silence this warning");
	}
	return true;
}

static void warn_empty_body(struct parser *p, struct token close, const char *what)
{
	if (match_peek(p, TOKEN_SEMICOLON) && !newline_between(p, close.offset, p->tok.offset)) {
		warning_at(p, p->tok.offset, 1, "%s has empty body", what);
		note_at(p, p->tok.offset, 1, "put the semicolon on a separate line to silence this warning");
	}
}

static void parse_if(struct parser *p)
{
	struct value c;
	if (!parse_condition(p, &c, "if"))
		return;
	struct token close = p->prev;
	if (!require_scalar(p, c, "statement")) {
		discard(p, c);
		parser_sync(p);
		return;
	}

	struct arena_mark mark = arena_snapshot(&p->arena);
	ir_ref ct, cf;
	branch(p, truth(p, c), &ct, &cf);
	struct snapshot entry = snapshot_take(p, cf);

	p->ctrl = ct;
	p->cf_depth += 1;
	warn_empty_body(p, close, "if statement");
	parse_statement(p);
	struct snapshot then = snapshot_take(p, p->ctrl);

	snapshot_restore(p, &entry);
	p->ctrl = entry.ctrl;
	if (match(p, TOKEN_ELSE))
		parse_statement(p);
	p->cf_depth -= 1;

	u32 order[2];
	merge2(p, &then, order);
	snapshot_release(p, &then);
	snapshot_release(p, &entry);
	arena_restore(&p->arena, mark);
}

/* Loop scaffolding shared by while, do and for. */
struct loop {
	ir_ref node;     /* the Loop, or IR_NONE when unreachable */
	ir_ref *phis;    /* header Phi per entity from `base` (IR_NONE: none) */
	u32 base, nphis;
	struct jump_ctx ctx;
};

static void loop_begin(struct parser *p, struct loop *l)
{
	memset(l, 0, sizeof(*l));
	l->ctx.kind = JUMP_LOOP;
	l->ctx.outer = p->jumps;
	p->jumps = &l->ctx;
	p->cf_depth += 1;

	l->base = p->fn_base;
	l->nphis = p->nents - l->base;
	l->phis = xcalloc(l->nphis ? l->nphis : 1, sizeof(*l->phis));
	if (!live(p->ctrl))
		return;

	l->node = ir_loop(&p->ir, p->ctrl);
	/* A Phi for every mutable variable: the invariant ones are removed at the end. */
	for (u32 i = 0; i < l->nphis; i++) {
		struct entity *e = &p->ents[l->base + i];
		if (e->kind != ENT_VAR || (type_get(&p->types, e->type)->quals & Q_CONST))
			continue;
		ir_ref vals[2] = { materialize(p, e->v), IR_NONE };
		ir_ref phi = ir_phi(&p->ir, l->node, irt(p, e->type), 2, vals);
		bind(p, l->base + i, phi, 0, e->init);
		/* The loop holds the Phi until its back edge is connected, even if the
		 * body re-binds the variable before reading it. */
		pin(p, phi);
		l->phis[i] = phi;
	}
	p->ctrl = l->node;
}

/* `continue` statements and the end of the body join (before the step or condition). */
static void loop_join_continues(struct parser *p, struct loop *l)
{
	snaplist_add(p, &l->ctx.continues, p->ctrl);
	merge_list(p, &l->ctx.continues);
	snaplist_release(p, &l->ctx.continues);
}

/* The current state flows back to the loop header. */
static void loop_backedge(struct parser *p, struct loop *l)
{
	if (!l->node)
		return;
	bool back = live(p->ctrl);
	if (back)
		ir_set_input(&p->ir, l->node, 1, p->ctrl);
	for (u32 i = 0; i < l->nphis; i++) {
		if (!l->phis[i])
			continue;
		/* Without a back edge the Phi only merges itself and collapses. */
		ir_ref v = back ? materialize(p, p->ents[l->base + i].v) : l->phis[i];
		ir_set_input(&p->ir, l->phis[i], 2, v);
	}
}

/* Join the exits (false condition, breaks), then drop the invariant Phis. */
static void loop_end(struct parser *p, struct loop *l)
{
	if (l->ctx.breaks.n)
		merge_list(p, &l->ctx.breaks);
	else
		p->ctrl = IR_NONE; /* no way out: an infinite loop */
	snaplist_release(p, &l->ctx.breaks);
	snaplist_release(p, &l->ctx.continues);

	for (u32 i = 0; i < l->nphis; i++)
		unpin(p, l->phis[i]);
	for (u32 i = 0; i < l->nphis; i++) {
		ir_ref phi = l->phis[i];
		/* Earlier simplifications may have removed it (only value nodes get recycled). */
		if (!phi || ir_node(&p->ir, phi)->op != NODE_PHI || ir_in(&p->ir, phi, 0) != l->node)
			continue;
		if (ir_node(&p->ir, phi)->nout == 0)
			ir_kill_if_unused(&p->ir, phi); /* never read: the variable was overwritten first */
		else
			ir_phi_simplify(&p->ir, phi);
	}
	free(l->phis);

	p->jumps = l->ctx.outer;
	p->cf_depth -= 1;
}

/* The loop condition: the false path leaves the loop. */
static bool loop_condition(struct parser *p, struct loop *l, struct value c)
{
	if (!require_scalar(p, c, "statement")) {
		discard(p, c);
		return false;
	}
	ir_ref ct, cf;
	branch(p, truth(p, c), &ct, &cf);
	snaplist_add(p, &l->ctx.breaks, cf);
	p->ctrl = ct;
	return true;
}

static void parse_while(struct parser *p)
{
	struct loop l;
	loop_begin(p, &l);

	struct value c;
	if (parse_condition(p, &c, "while") && loop_condition(p, &l, c)) {
		warn_empty_body(p, p->prev, "while loop");
		parse_statement(p);
	} else {
		p->ctrl = IR_NONE;
	}
	loop_join_continues(p, &l);
	loop_backedge(p, &l);
	loop_end(p, &l);
}

static void parse_do(struct parser *p)
{
	struct loop l;
	loop_begin(p, &l);

	parse_statement(p);
	loop_join_continues(p, &l); /* `continue` jumps to the condition */

	struct value c;
	if (expect(p, TOKEN_WHILE, "'while' in do/while loop") && parse_condition(p, &c, "while")
			&& loop_condition(p, &l, c))
		expect_semicolon(p, "after do/while statement");
	else
		p->ctrl = IR_NONE;
	loop_backedge(p, &l);
	loop_end(p, &l);
}

/* Skip tokens up to (not including) the `)` closing the current parenthesis. */
static void skip_to_rparen(struct parser *p)
{
	u32 depth = 0;
	while (!match_peek(p, TOKEN_END)) {
		if (match_peek(p, TOKEN_LPAREN)) {
			depth += 1;
		} else if (match_peek(p, TOKEN_RPAREN)) {
			if (!depth)
				return;
			depth -= 1;
		} else if (match_peek(p, TOKEN_LCURLY) || match_peek(p, TOKEN_SEMICOLON)) {
			return;
		}
		advance(p);
	}
}

static void parse_for(struct parser *p)
{
	struct token open = p->tok;
	if (!match(p, TOKEN_LPAREN)) {
		error_tok(p, p->tok, "expected '(' after 'for'");
		parser_sync(p);
		return;
	}

	scope_push(p); /* a declaration in the first clause is scoped to the loop */
	struct value v;
	if (starts_declaration(p)) {
		parse_declaration(p, false);
	} else if (!match(p, TOKEN_SEMICOLON)) {
		if (parse_expression(p, &v)) {
			if (!(v.flags & V_EFFECT) && !is_void(p, v))
				warning_at(p, v.begin, v.end - v.begin, "expression result unused");
			discard(p, v);
			expect_semicolon(p, "in 'for' statement specifier");
		}
	}

	struct loop l;
	loop_begin(p, &l);

	bool ok = true;
	if (!match(p, TOKEN_SEMICOLON)) {
		ok = parse_expression(p, &v) && loop_condition(p, &l, v);
		if (ok)
			ok = expect_semicolon(p, "in 'for' statement specifier");
	}

	/* The step runs after the body: remember where it is and parse it later. */
	struct lex_state step = save_lex(p);
	if (ok) {
		skip_to_rparen(p);
		ok = expect_closing(p, TOKEN_RPAREN, "')'", open);
	}
	if (ok) {
		warn_empty_body(p, p->prev, "for loop");
		parse_statement(p);
		loop_join_continues(p, &l); /* `continue` jumps to the step */

		struct lex_state after = save_lex(p);
		restore_lex(p, step);
		if (!match_peek(p, TOKEN_RPAREN) && parse_expression(p, &v)) {
			if (!(v.flags & V_EFFECT) && !is_void(p, v))
				warning_at(p, v.begin, v.end - v.begin, "expression result unused");
			discard(p, v);
		}
		restore_lex(p, after);
	} else {
		p->ctrl = IR_NONE;
	}

	loop_backedge(p, &l);
	loop_end(p, &l);
	scope_pop(p);
}

static void parse_break_continue(struct parser *p, struct token kw)
{
	bool is_break = kw.type == TOKEN_BREAK;
	struct jump_ctx *j = p->jumps;
	while (j && !is_break && j->kind != JUMP_LOOP)
		j = j->outer;
	if (!j) {
		error_tok(p, kw, "'%s' statement not in loop%s statement", is_break ? "break" : "continue",
			  is_break ? " or switch" : "");
		parser_sync(p);
		return;
	}
	snaplist_add(p, is_break ? &j->breaks : &j->continues, p->ctrl);
	p->ctrl = IR_NONE;
	expect_semicolon(p, is_break ? "after 'break'" : "after 'continue'");
}

static void parse_switch(struct parser *p)
{
	struct value sel;
	char a[128];
	if (!parse_condition(p, &sel, "switch"))
		return;
	if (!type_is_integer(&p->types, sel.type)) {
		error_value(p, sel, "statement requires expression of integer type ('%s' invalid)", tname(p, sel.type, a));
		discard(p, sel);
		parser_sync(p);
		return;
	}

	struct jump_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.kind = JUMP_SWITCH;
	ctx.outer = p->jumps;
	ctx.sel_type = type_promote(&p->types, sel.type);
	sel = convert(p, sel, ctx.sel_type);
	ctx.sel = sel.node;
	ctx.sel_imm = sel.imm;
	pin(p, ctx.sel);
	ctx.entry = take(p, p->ctrl, true);
	ctx.dispatch = p->ctrl;
	p->cf_depth += 1;
	ctx.cf_depth = p->cf_depth;
	p->jumps = &ctx;

	if (!match_peek(p, TOKEN_LCURLY))
		warning_at(p, p->tok.offset, p->tok.length, "switch body is not a compound statement");
	p->ctrl = IR_NONE; /* the body is only reachable through its labels */
	parse_statement(p);

	/* Falling off the end leaves the switch; so does "no case matched" without a default. */
	snaplist_add(p, &ctx.breaks, p->ctrl);
	if (ctx.has_default) {
		if (live(ctx.dispatch))
			ir_set_input(&p->ir, ctx.default_region, ctx.default_slot, ctx.dispatch);
		else /* every value has a case: the default is only reached by falling through */
			ir_region_remove_input(&p->ir, ctx.default_region, ctx.default_slot);
	} else {
		snaplist_add(p, &ctx.breaks, ctx.dispatch);
		snapshot_set_values(p, &ctx.breaks.v[ctx.breaks.n - 1], &ctx.entry);
	}
	merge_list(p, &ctx.breaks);

	p->jumps = ctx.outer;
	p->cf_depth -= 1;
	snaplist_release(p, &ctx.breaks);
	snapshot_release(p, &ctx.entry);
	unpin(p, ctx.sel);
	if (ctx.sel)
		ir_kill_if_unused(&p->ir, ctx.sel);
	free(ctx.cases);
}

static struct jump_ctx *innermost_switch(struct parser *p)
{
	for (struct jump_ctx *j = p->jumps; j; j = j->outer)
		if (j->kind == JUMP_SWITCH)
			return j;
	return NULL;
}

/* A label: merge falling through with a jump from the switch (bindings at the switch). */
static void enter_label(struct parser *p, struct jump_ctx *sw, ir_ref taken)
{
	struct arena_mark mark = arena_snapshot(&p->arena);
	struct snapshot s[2];
	u32 order[2], slot = 0;
	s[0] = snapshot_take(p, p->ctrl);
	s[1] = snapshot_take(p, taken);
	/* Variables declared after the switch were skipped: indeterminate. */
	snapshot_set_values(p, &s[1], &sw->entry);
	merge(p, s, 2, order, &slot);
	if (taken == CTRL_PLACEHOLDER) {
		sw->default_region = p->ctrl;
		sw->default_slot = slot;
	}
	snapshot_release(p, &s[0]);
	snapshot_release(p, &s[1]);
	arena_restore(&p->arena, mark);
}

static void parse_case(struct parser *p, struct token kw)
{
	struct jump_ctx *sw = innermost_switch(p);
	struct value v;
	char x[48], y[48];

	if (!parse_ice(p, &v, "case value")) {
		parser_sync(p);
		return;
	}
	if (!sw) {
		error_tok(p, kw, "'case' statement not in switch statement");
		match(p, TOKEN_COLON);
		return;
	}
	struct value orig = v;
	v = convert(p, v, sw->sel_type);
	struct value back = convert(p, v, orig.type);
	if (back.imm != orig.imm)
		warning_at(p, orig.begin, orig.end - orig.begin,
			   "overflow converting case value to switch condition type (%s to %s)",
			   imm_text(p, orig.type, orig.imm, x), imm_text(p, sw->sel_type, v.imm, y));
	if (!match(p, TOKEN_COLON)) {
		error_at(p, prev_end(p), 1, "expected ':' after 'case'");
		parser_sync(p);
		return;
	}

	for (u32 i = 0; i < sw->ncases; i++) {
		if (sw->cases[i].value == v.imm) {
			error_value(p, orig, "duplicate case value '%s'", imm_text(p, sw->sel_type, v.imm, x));
			note_at(p, sw->cases[i].offset, sw->cases[i].length, "previous case defined here");
			return;
		}
	}
	if (sw->ncases == sw->capcases) {
		sw->capcases = sw->capcases ? sw->capcases * 2 : 16;
		sw->cases = xrealloc(sw->cases, sw->capcases * sizeof(*sw->cases));
	}
	sw->cases[sw->ncases++] = (struct case_label) { v.imm, orig.begin, orig.end - orig.begin };
	if (p->cf_depth != sw->cf_depth) {
		error_tok(p, kw, "'case' label inside a nested statement of the switch is not supported yet");
		return;
	}

	/* Dispatch: test this value on the "nothing matched yet" path. */
	ir_ref taken = IR_NONE;
	if (live(sw->dispatch)) {
		if (!sw->sel) {
			if (sw->sel_imm == v.imm) {
				taken = sw->dispatch;
				sw->dispatch = IR_NONE;
			}
		} else {
			ir_ref cmp = ir_binary(&p->ir, NODE_EQ, sw->sel, ir_const(&p->ir, irt(p, sw->sel_type), v.imm));
			ir_ref iff = ir_if(&p->ir, sw->dispatch, cmp);
			taken = ir_cproj(&p->ir, iff, 0);
			sw->dispatch = ir_cproj(&p->ir, iff, 1);
		}
	}
	enter_label(p, sw, taken);
}

static void parse_default(struct parser *p, struct token kw)
{
	struct jump_ctx *sw = innermost_switch(p);
	if (!match(p, TOKEN_COLON)) {
		error_at(p, prev_end(p), 1, "expected ':' after 'default'");
		parser_sync(p);
		return;
	}
	if (!sw) {
		error_tok(p, kw, "'default' statement not in switch statement");
		return;
	}
	if (sw->has_default) {
		error_tok(p, kw, "multiple default labels in one switch");
		note_at(p, sw->default_offset, 7, "previous case defined here");
		return;
	}
	if (p->cf_depth != sw->cf_depth) {
		error_tok(p, kw, "'default' label inside a nested statement of the switch is not supported yet");
		return;
	}
	sw->has_default = true;
	sw->default_offset = kw.offset;
	/* "Nothing matched" reaches the label once all the cases are known. */
	enter_label(p, sw, CTRL_PLACEHOLDER);
}

static void emit_return(struct parser *p, ir_ref value)
{
	if (live(p->ctrl)) {
		ir_return(&p->ir, p->ctrl, value);
		p->nreturns += 1;
	} else if (value) {
		ir_kill_if_unused(&p->ir, value);
	}
	p->ctrl = IR_NONE;
}

static void parse_return(struct parser *p, struct token kw)
{
	struct value v;
	bool void_fn = type_kind(&p->types, p->ret_type) == TY_VOID;

	if (match(p, TOKEN_SEMICOLON)) {
		if (!void_fn) {
			error_tok(p, kw, "non-void function '%.*s' should return a value", TOK(p, p->fn_name));
			p->ctrl = IR_NONE;
			return;
		}
		emit_return(p, IR_NONE);
		return;
	}

	bool ok = parse_expression(p, &v);
	if (!ok)
		parser_sync(p);
	else if (!expect_semicolon(p, "after return statement")) {
		discard(p, v);
		ok = false;
	}
	if (!ok) {
		p->ctrl = IR_NONE; /* a return all the same: no "control reaches end" follow-up */
		return;
	}
	if (void_fn) {
		if (!is_void(p, v))
			error_value(p, v, "void function '%.*s' should not return a value", TOK(p, p->fn_name));
		discard(p, v);
		emit_return(p, IR_NONE);
		return;
	}
	if (!convert_implicit(p, &v, p->ret_type, CONV_RETURN)) {
		discard(p, v);
		p->ctrl = IR_NONE;
		return;
	}
	emit_return(p, materialize(p, v));
}

/* `_Static_assert(expr, "message");` (the message is optional since C23). */
static void parse_static_assert(struct parser *p)
{
	struct token kw = p->tok;
	advance(p);
	struct token open = p->tok;
	if (!expect(p, TOKEN_LPAREN, "'(' after '_Static_assert'"))
		return;
	struct value v;
	if (!parse_ice(p, &v, "static assertion expression")) {
		parser_sync(p);
		return;
	}
	struct token msg = { 0 };
	if (match(p, TOKEN_COMMA)) {
		if (!match_peek(p, TOKEN_STRING)) {
			error_expected(p, "string literal");
			return;
		}
		msg = p->tok;
		advance(p);
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		return;
	expect_semicolon(p, "after static_assert");
	if (!v.imm) {
		if (msg.type == TOKEN_STRING)
			error_at(p, kw.offset, prev_end(p) - kw.offset, "static assertion failed: %.*s", TOK(p, msg));
		else
			error_at(p, kw.offset, prev_end(p) - kw.offset, "static assertion failed");
	}
}

static void parse_compound(struct parser *p, struct token open, bool new_scope)
{
	if (new_scope)
		scope_push(p);
	while (!match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END)) {
		u32 before = p->tok.offset;
		if (starts_declaration(p))
			parse_declaration(p, false);
		else
			parse_statement(p);
		if (p->tok.offset == before && !match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END))
			advance(p); /* guarantee progress after an error */
	}
	if (new_scope)
		scope_pop(p);
	expect_closing(p, TOKEN_RCURLY, "'}'", open);
}

static void parse_statement_inner(struct parser *p)
{
	struct token t = p->tok;
	struct value v;

	switch (t.type) {
	case TOKEN_SEMICOLON:
		advance(p);
		return;
	case TOKEN_LCURLY:
		advance(p);
		parse_compound(p, t, true);
		return;
	case TOKEN_IF:
		advance(p);
		parse_if(p);
		return;
	case TOKEN_WHILE:
		advance(p);
		parse_while(p);
		return;
	case TOKEN_DO:
		advance(p);
		parse_do(p);
		return;
	case TOKEN_FOR:
		advance(p);
		parse_for(p);
		return;
	case TOKEN_SWITCH:
		advance(p);
		parse_switch(p);
		return;
	case TOKEN_CASE:
		advance(p);
		parse_case(p, t);
		parse_statement(p);
		return;
	case TOKEN_DEFAULT:
		advance(p);
		parse_default(p, t);
		parse_statement(p);
		return;
	case TOKEN_BREAK:
	case TOKEN_CONTINUE:
		advance(p);
		parse_break_continue(p, t);
		return;
	case TOKEN_RETURN:
		advance(p);
		parse_return(p, t);
		return;
	case TOKEN_GOTO:
		error_tok(p, t, "'goto' is not supported yet");
		parser_sync(p);
		return;
	case TOKEN_RCURLY:
		error_tok(p, t, "expected statement");
		return;
	case TOKEN_ELSE:
		error_tok(p, t, "'else' without a previous 'if'");
		advance(p);
		return;
	default:
		break;
	}

	if (starts_declaration(p)) {
		/* `if (x) int y;` */
		error_tok(p, t, "expected expression");
		note_at(p, t.offset, t.length, "a declaration is not a statement; wrap it in braces");
		parse_declaration(p, false);
		return;
	}
	if (t.type == TOKEN_IDENTIFIER) {
		/* `name:` is a label; `name name` an unknown type name. */
		struct lex_state s = save_lex(p);
		advance(p);
		enum token_type next = p->tok.type;
		restore_lex(p, s);
		if (next == TOKEN_COLON) {
			error_tok(p, t, "labels are not supported yet");
			parser_sync(p);
			return;
		}
		if (next == TOKEN_IDENTIFIER && recover_unknown_type(p, false))
			return;
	}

	if (!parse_expression(p, &v)) {
		parser_sync(p);
		return;
	}
	if (!(v.flags & V_EFFECT) && !is_void(p, v))
		warning_at(p, v.begin, v.end - v.begin, "expression result unused");
	discard(p, v);
	expect_semicolon(p, "after expression");
}

static void parse_statement(struct parser *p)
{
	if (!enter(p))
		return;
	parse_statement_inner(p);
	leave(p);
}

/* ---------------------------------------------------------------- */
/* Declarations and functions                                       */
/* ---------------------------------------------------------------- */

struct param {
	struct token name; /* length 0 if unnamed */
	type_id type;
};

struct declarator {
	struct token name;
	bool is_function;
	type_id type;      /* the declared type (a function type for functions) */
	struct param *params;
	u32 nparams;
	bool variadic;
	bool prototyped;
};

/* Parameter list after the `(` (C11 6.7.6.3). */
static bool parse_params(struct parser *p, struct declarator *d, struct token open)
{
	u32 cap = 8;
	d->nparams = 0;
	d->variadic = false;
	d->prototyped = true;
	d->params = NULL;

	if (match(p, TOKEN_RPAREN)) {
		d->prototyped = false; /* `f()`: no information about the parameters (C11) */
		return true;
	}
	if (match_peek(p, TOKEN_VOID)) {
		struct lex_state s = save_lex(p);
		advance(p);
		if (match(p, TOKEN_RPAREN))
			return true;
		restore_lex(p, s);
	}

	d->params = xmalloc(cap * sizeof(*d->params));
	for (;;) {
		if (match(p, TOKEN_TRIPLE_DOT)) {
			if (!d->nparams)
				error_tok(p, p->prev, "ISO C requires a named parameter before '...'");
			d->variadic = true;
			break;
		}
		struct declspec ds;
		struct token at = p->tok;
		if (!parse_declspec(p, &ds, true)) {
			if (!match_peek(p, TOKEN_IDENTIFIER)) {
				error_tok(p, p->tok, "expected parameter declarator");
				parser_sync(p);
				return false;
			}
			/* An unknown type name: report it and continue as int. */
			error_tok(p, p->tok, "unknown type name '%.*s'", TOK(p, p->tok));
			advance(p);
			ds = (struct declspec) { .type = TY_INT };
		}
		if (ds.storage && ds.storage != SC_REGISTER)
			error_at(p, ds.storage_offset, ds.storage_length, "invalid storage class specifier in function declarator");
		skip_derived(p);
		struct token name = { .offset = p->tok.offset, .length = 0 };
		if (match_peek(p, TOKEN_IDENTIFIER)) {
			name = p->tok;
			advance(p);
		}
		if (type_kind(&p->types, ds.type) == TY_VOID) {
			error_at(p, at.offset, prev_end(p) - at.offset, "'void' must be the first and only parameter if specified");
			return false;
		}
		if (d->nparams == cap) {
			cap *= 2;
			d->params = xrealloc(d->params, cap * sizeof(*d->params));
		}
		d->params[d->nparams++] = (struct param) { name, ds.type };
		if (!match(p, TOKEN_COMMA))
			break;
	}
	return expect_closing(p, TOKEN_RPAREN, "')'", open);
}

/* A declarator: an identifier, optionally followed by a parameter list. */
static bool parse_declarator(struct parser *p, const struct declspec *ds, struct declarator *d)
{
	char a[128];
	memset(d, 0, sizeof(*d));
	skip_derived(p);
	if (match_peek(p, TOKEN_LPAREN)) {
		error_tok(p, p->tok, "parenthesized declarators are not supported yet");
		parser_sync(p);
		return false;
	}
	if (!match_peek(p, TOKEN_IDENTIFIER)) {
		error_expected(p, "identifier");
		return false;
	}
	d->name = p->tok;
	advance(p);
	d->type = ds->type;
	skip_derived(p); /* `x[10]` */
	if (!match_peek(p, TOKEN_LPAREN))
		return true;

	struct token open = p->tok;
	advance(p);
	if (!parse_params(p, d, open))
		return false;
	d->is_function = true;

	type_id ret = ds->type;
	if (!type_is_arith(&p->types, ret) && type_kind(&p->types, ret) != TY_VOID)
		error_tok(p, d->name, "invalid function return type '%s'", tname(p, ret, a));
	if (type_get(&p->types, ret)->quals)
		warning_at(p, ds->offset, d->name.offset - ds->offset, "'%s' type qualifier on return type has no effect",
			   type_get(&p->types, ret)->quals & Q_CONST ? "const" : "volatile");
	type_id pt[64];
	type_id *pts = d->nparams <= 64 ? pt : xmalloc(d->nparams * sizeof(*pts));
	for (u32 i = 0; i < d->nparams; i++)
		pts[i] = type_unqualified(&p->types, d->params[i].type);
	d->type = type_function(&p->types, type_unqualified(&p->types, ret), d->nparams, pts,
				(u8)((d->variadic ? TF_VARIADIC : 0) | (d->prototyped ? TF_PROTOTYPED : 0)));
	if (pts != pt)
		free(pts);

	if (match_peek(p, TOKEN_LSQUARE) || match_peek(p, TOKEN_LPAREN)) {
		error_tok(p, p->tok, "function cannot return %s type", match_peek(p, TOKEN_LSQUARE) ? "array" : "function");
		parser_sync(p);
		return false;
	}
	return true;
}

/* Declare (or redeclare) a function; returns its entity or -1. */
static i32 declare_function(struct parser *p, struct declarator *d, bool definition)
{
	i32 prev = lookup(p, d->name);

	if (prev >= 0 && p->ents[prev].kind == ENT_FUNCTION) {
		struct entity *e = &p->ents[prev];
		if (!type_compatible(&p->types, e->type, d->type)) {
			char a[128], b[128];
			error_tok(p, d->name, "conflicting types for '%.*s'", TOK(p, d->name));
			note_at(p, e->decl_offset, e->decl_length, "previous declaration is here (type '%s', now '%s')",
				tname(p, e->type, a), tname(p, d->type, b));
			return -1;
		}
		if (definition && e->defined) {
			error_tok(p, d->name, "redefinition of '%.*s'", TOK(p, d->name));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			return -1;
		}
		/* Keep the prototype if this declaration has none. */
		if (type_get(&p->types, d->type)->flags & TF_PROTOTYPED)
			e->type = d->type;
		if (e->depth == p->scope_depth) {
			if (definition) {
				e->defined = true;
				e->decl_offset = d->name.offset;
			}
			return prev;
		}
	}

	i32 idx = declare(p, d->name, ENT_FUNCTION, d->type);
	if (idx >= 0 && definition)
		p->ents[idx].defined = true;
	return idx;
}

static void parse_function_body(struct parser *p, struct declarator *d, struct token open)
{
	struct ir *ir = &p->ir;
	u32 errors_before = p->d->errors;

	ir_reset(ir);
	p->ctrl = ir_start(ir);
	p->ret_type = type_get(&p->types, d->type)->base;
	p->fn_name = d->name;
	p->nreturns = 0;
	p->cf_depth = 0;
	p->jumps = NULL;

	if (d->variadic)
		error_tok(p, d->name, "variadic function definitions are not supported yet");

	/* Parameters share the scope of the function's outermost block. */
	p->fn_base = p->nents;
	scope_push(p);
	for (u32 i = 0; i < d->nparams; i++) {
		if (!d->params[i].name.length)
			continue; /* unnamed parameters are allowed since C23 */
		i32 idx = declare(p, d->params[i].name, ENT_VAR, d->params[i].type);
		if (idx < 0)
			continue;
		bind(p, (u32)idx, ir_param(ir, irt(p, d->params[i].type), i), 0, true);
		p->ents[idx].is_param = true;
	}

	parse_compound(p, open, false);

	if (live(p->ctrl)) {
		/* Control reaches the closing brace. */
		if (type_kind(&p->types, p->ret_type) == TY_VOID)
			ir_return(ir, p->ctrl, IR_NONE);
		else if (d->name.length == 4 && memcmp(p->lex.source + d->name.offset, "main", 4) == 0)
			ir_return(ir, p->ctrl, ir_const(ir, irt(p, p->ret_type), 0)); /* C11 5.1.2.2.3 */
		else
			warning_at(p, p->prev.offset, 1, p->nreturns
				   ? "non-void function does not return a value in all control paths"
				   : "non-void function does not return a value");
	}
	scope_pop(p);
	p->fn_base = p->nents;
	ir_prune_unreachable(ir);
	ir_simplify_control(ir);

	if (p->d->errors == errors_before && p->d->errors == 0)
		p->emit(p->emit_ctx, ir, p->lex.source + d->name.offset, d->name.length);
}

/* `= value` or `= { value }` for a scalar variable. False after a syntax error (resynchronized). */
static bool parse_initializer(struct parser *p, u32 index)
{
	struct token brace = p->tok;
	bool braced = match(p, TOKEN_LCURLY);
	struct value v;

	if (!parse_assignment(p, &v)) {
		p->ents[index].init = true; /* don't cascade into "uninitialized" warnings */
		parser_sync(p);
		return false;
	}
	if (braced) {
		match(p, TOKEN_COMMA);
		if (!expect_closing(p, TOKEN_RCURLY, "'}'", brace)) {
			discard(p, v);
			return false;
		}
	}
	if (!convert_implicit(p, &v, p->ents[index].type, CONV_INIT)) {
		discard(p, v);
		p->ents[index].init = true;
		return true;
	}
	bind(p, index, v.node, v.imm, true);
	return true;
}

static void skip_initializer(struct parser *p)
{
	struct value v;
	if (match(p, TOKEN_EQ) && parse_assignment(p, &v))
		discard(p, v);
}

static void parse_init_declarators(struct parser *p, struct declspec *ds, bool file_scope, struct token start);

/* Skip to the end of the current top-level construct (`;` or a balanced `{...}`). */
static void sync_top(struct parser *p)
{
	while (!match_peek(p, TOKEN_END)) {
		if (match_peek(p, TOKEN_LCURLY)) {
			skip_group(p);
			return;
		}
		if (match(p, TOKEN_SEMICOLON))
			return;
		advance(p);
	}
}

/* `foo x;` with an unknown type name: report it, then declare as if it were int. */
static bool recover_unknown_type(struct parser *p, bool file_scope)
{
	if (!match_peek(p, TOKEN_IDENTIFIER))
		return false;
	struct lex_state s = save_lex(p);
	struct token name = p->tok;
	advance(p);
	bool declarator = match_peek(p, TOKEN_IDENTIFIER) || match_peek(p, TOKEN_STAR);
	restore_lex(p, s);
	if (!declarator || lookup(p, name) >= 0)
		return false;

	error_tok(p, name, "unknown type name '%.*s'", TOK(p, name));
	advance(p);
	struct declspec ds = { .type = TY_INT, .offset = name.offset };
	parse_init_declarators(p, &ds, file_scope, name);
	return true;
}

static void parse_declaration(struct parser *p, bool file_scope)
{
	if (match_peek(p, TOKEN_STATIC_ASSERT)) {
		parse_static_assert(p);
		return;
	}

	struct declspec ds;
	struct token start = p->tok;
	if (!parse_declspec(p, &ds, true)) {
		if (recover_unknown_type(p, file_scope))
			return;
		if (p->tok.type == TOKEN_END)
			error_at(p, p->tok.offset, 1, "expected %s at end of input", file_scope ? "external declaration" : "declaration");
		else
			error_tok(p, p->tok, "expected %s", file_scope ? "external declaration" : "declaration");
		if (file_scope)
			sync_top(p);
		else
			parser_sync(p);
		return;
	}
	parse_init_declarators(p, &ds, file_scope, start);
}

static void parse_init_declarators(struct parser *p, struct declspec *ds_in, bool file_scope, struct token start)
{
	struct declspec ds = *ds_in;
	char a[128];
	if (match(p, TOKEN_SEMICOLON)) {
		if (!ds.declared_tag)
			warning_at(p, start.offset, p->prev.offset - start.offset, "declaration does not declare anything");
		return;
	}

	for (bool first = true;; first = false) {
		struct declarator d;
		if (!parse_declarator(p, &ds, &d)) {
			free(d.params);
			if (file_scope)
				sync_top(p);
			return;
		}

		if (d.is_function) {
			if (ds.storage == SC_TYPEDEF) {
				error_tok(p, d.name, "function typedefs are not supported yet");
			} else {
				if (ds.storage == SC_AUTO || ds.storage == SC_REGISTER)
					error_at(p, ds.storage_offset, ds.storage_length, "illegal storage class on function");
				bool definition = match_peek(p, TOKEN_LCURLY);
				if (definition && (!file_scope || !first)) {
					error_tok(p, p->tok, !file_scope ? "function definition is not allowed here"
									 : "expected ';' after top level declarator");
					free(d.params);
					parser_sync(p);
					return;
				}
				declare_function(p, &d, definition);
				if (definition) {
					struct token open = p->tok;
					advance(p);
					parse_function_body(p, &d, open); /* checked even after a conflict */
					free(d.params);
					return;
				}
			}
			free(d.params);
		} else if (ds.storage == SC_TYPEDEF) {
			declare(p, d.name, ENT_TYPEDEF, d.type);
			if (match_peek(p, TOKEN_EQ)) {
				error_tok(p, p->tok, "illegal initializer (only variables can be initialized)");
				skip_initializer(p);
			}
		} else {
			if (ds.is_inline)
				error_tok(p, start, "'inline' can only appear on functions");
			if (ds.is_noreturn)
				error_tok(p, start, "'_Noreturn' can only appear on functions");
			if (type_kind(&p->types, d.type) == TY_VOID) {
				error_tok(p, d.name, "variable has incomplete type 'void'");
				skip_initializer(p);
			} else if (!type_is_complete(&p->types, d.type)) {
				error_tok(p, d.name, "variable has incomplete type '%s'", tname(p, d.type, a));
				skip_initializer(p);
			} else if (file_scope) {
				error_tok(p, d.name, "global variables are not supported yet");
				skip_initializer(p);
			} else if (ds.storage == SC_STATIC || ds.storage == SC_EXTERN) {
				error_at(p, ds.storage_offset, ds.storage_length, "'%s' local variables are not supported yet",
					 ds.storage == SC_STATIC ? "static" : "extern");
				skip_initializer(p);
			} else {
				/*
				 * The scope of a variable starts at its declarator (C11 6.2.1p7):
				 * in `int x = x;` the initializer sees the new, uninitialized x.
				 */
				i32 idx = declare(p, d.name, ENT_VAR, d.type);
				if (idx >= 0 && match(p, TOKEN_EQ)) {
					if (!parse_initializer(p, (u32)idx))
						return;
				} else if (idx < 0) {
					skip_initializer(p);
				}
			}
		}
		if (!match(p, TOKEN_COMMA))
			break;
	}
	expect_semicolon(p, file_scope ? "after top level declarator" : "at end of declaration");
}

bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, void *ctx)
{
	struct parser p;
	memset(&p, 0, sizeof(p));
	p.d = d;
	p.opt = opt;
	p.emit = emit;
	p.emit_ctx = ctx;

	lexer_init(&p.lex, source, size);
	symbols_init(&p.syms, source);
	types_init(&p.types, source);
	ir_init(&p.ir);
	p.ir.on_subsume = on_subsume;
	p.ir.on_subsume_ctx = &p;
	p.arena = arena_init(64 * 1024);
	advance(&p);

	while (!match_peek(&p, TOKEN_END)) {
		u32 before = p.tok.offset;
		parse_declaration(&p, true);
		if (p.tok.offset == before && !match_peek(&p, TOKEN_END))
			advance(&p); /* guarantee progress after an error */
	}

	ir_free(&p.ir);
	types_free(&p.types);
	symbols_free(&p.syms);
	arena_deinit(&p.arena);
	free(p.ents);
	free(p.tags);
	return d->errors == 0;
}
