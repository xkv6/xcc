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
	ir_ref node;     /* IR_NONE: the constant `imm`; aggregates: their address */
	type_id type;
	u32 var;         /* lvalue: register variable (entity `var - 1`), or 0 */
	ir_ref addr;     /* lvalue in memory (V_LVAL): its address */
	u32 begin, end;  /* source range, for diagnostics */
	u8 flags;
	i64 imm;
};

enum {
	V_ICE = 1,     /* integer constant expression (C11 6.6p6) */
	V_EFFECT = 2,  /* has a side effect (assignment) */
	V_ASSIGN = 4,  /* unparenthesized assignment, for -Wparentheses */
	V_FLIT = 8,    /* a floating literal (allowed in an ICE as a cast operand) */
	V_LVAL = 16,   /* an object in memory at `addr`, not loaded yet (see rvalue()) */
	V_STRING = 32, /* a string literal (an array lvalue) */
	V_NULL = 64,   /* (void *)0: a null pointer constant */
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
	u8 in_memory;   /* VAR: lives at `addr` (address taken, aggregate, volatile, global) */
	u8 is_register;
	i32 global;     /* VAR/FUNCTION with static storage: index in p->globals, or -1 */
	ir_ref addr;    /* VAR in memory with automatic storage: its stack slot (pinned) */
	type_id type;
	u32 decl_offset, decl_length;
	struct value v; /* VAR: current value; ENUM_CONST: its value */
};

/* An object or function with static storage (or a string literal). */
struct reloc {
	u32 offset;
	u32 symbol;  /* global index */
	i64 addend;
};

struct global {
	u32 symbol;          /* index in p->symbols, for the IR */
	type_id type;
	u32 decl_offset, decl_length;
	u8 is_function;
	u8 is_static;
	u8 defined;          /* has a definition (body, initializer or tentative) */
	u8 initialized;
	u8 *data;            /* initial bytes (NULL: all zero) */
	struct reloc *relocs;
	u32 nrelocs, capr;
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
	ir_ref mem;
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

	/* static storage: globals, functions, string literals */
	struct global *globals;
	u32 nglobals, capglobals;
	struct ir_symbol *symbols; /* names for the IR, parallel to globals */
	char *names;               /* current block of synthesized names */
	char *name_blocks;         /* chain of name blocks, for freeing */
	u32 nnames, capnames;
	u32 nstrings;

	/* current function */
	ir_ref ctrl;       /* current control; IR_NONE in unreachable code */
	ir_ref mem;        /* current memory state (pinned) */
	u8 *addr_taken;    /* per symbol: `&name` appears in the current function */
	u32 addr_taken_cap;
	u32 *taken;        /* the symbols marked in addr_taken, to clear them */
	u32 ntaken, captaken;
	struct token *slot_names; /* per stack slot: the variable it holds (for diagnostics) */
	u32 capslotnames;
	type_id fn_type;
	ir_ref sret;       /* struct return: address of the caller's result object */
	type_id ret_type;
	struct token fn_name;
	u32 nreturns;
	struct jump_ctx *jumps;
	u32 cf_depth;      /* nesting of if/loop/switch statements */
	u32 unevaluated;   /* inside sizeof or a short-circuited operand */

	function_callback emit;
	global_callback emit_global;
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
	/* Constants are always held as immediates: a shared constant node may be
	 * deleted by whoever else uses it. */
	if (ir_is_const(&p->ir, r)) {
		i64 imm = ir_node(&p->ir, r)->u.value;
		ir_kill_if_unused(&p->ir, r);
		return imm_value(t, imm, begin, end, flags);
	}
	return (struct value) { .node = r, .type = t, .begin = begin, .end = end, .flags = flags };
}

/* Replace the current memory state (the parser holds it pinned). */
static void set_mem(struct parser *p, ir_ref mem)
{
	ir_ref old = p->mem;
	if (mem)
		ir_keep(&p->ir, mem);
	p->mem = mem;
	if (old) {
		ir_unkeep(&p->ir, old);
		ir_kill_if_unused(&p->ir, old);
	}
}

static void discard(struct parser *p, struct value v)
{
	if (v.node)
		ir_kill_if_unused(&p->ir, v.node);
	if (v.addr && v.addr != v.node)
		ir_kill_if_unused(&p->ir, v.addr);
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
		if (e->kind == ENT_VAR && e->addr) {
			unpin(p, e->addr);
			ir_kill_if_unused(&p->ir, e->addr);
		}
		if (e->kind == ENT_VAR) {
			if (!e->used && !e->is_param && p->opt->wall && e->global < 0)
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
		.global = -1,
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
	if (p->mem == old)
		p->mem = replacement;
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
	struct snapshot s = { .ctrl = ctrl, .mem = p->mem, .base = p->fn_base, .n = p->nents - p->fn_base, .heap = heap };
	pin(p, s.mem);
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
	if (s->mem) {
		unpin(p, s->mem);
		ir_kill_if_unused(&p->ir, s->mem);
		s->mem = IR_NONE;
	}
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
	set_mem(p, s->mem);
	for (u32 i = 0; i < s->n && s->base + i < p->nents; i++)
		if (p->ents[s->base + i].kind == ENT_VAR)
			bind(p, s->base + i, s->vals[i].node, s->vals[i].imm, s->vals[i].init);
}

/* Replace the bindings in `s` by those of `from` (for jumps from a switch). */
static void snapshot_set_values(struct parser *p, struct snapshot *s, const struct snapshot *from)
{
	/* The memory state too: a jump from the switch sees the memory at the switch. */
	pin(p, from->mem);
	unpin(p, s->mem);
	if (s->mem)
		ir_kill_if_unused(&p->ir, s->mem);
	s->mem = from->mem;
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
	if (sn->mem == old)
		sn->mem = replacement;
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

	/* Memory is merged like a variable. */
	bool same_mem = true;
	for (u32 j = 0; j < nlive; j++) {
		vs[j] = s[live_idx[j]].mem;
		same_mem &= vs[j] == vs[0];
	}
	set_mem(p, same_mem ? vs[0] : ir_phi(&p->ir, region, IR_MEM, nlive, vs));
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
	if (type_is_void(ts, to)) {
		discard(p, v);
		r.node = IR_NONE;
		r.imm = 0;
		r.flags &= (u8)~(V_ICE | V_FLIT);
		return r;
	}
	if (type_is_pointer(ts, to) && type_is_pointer(ts, from)) {
		r.flags &= (u8)~V_ICE;
		return r; /* same representation */
	}
	if (type_is_pointer(ts, to)) {
		/* Integer to pointer: widen to 64 bits as the integer's signedness says. */
		r = convert(p, v, type_is_signed(ts, from) ? TY_LONG : TY_ULONG);
		r.type = to;
		r.flags &= (u8)~V_ICE;
		return r;
	}
	if (type_is_pointer(ts, from)) {
		if (!is_imm(v))
			ir_escape(&p->ir, v.node); /* the address is now an ordinary number */
		r.type = TY_ULONG;
		r.flags &= (u8)~V_ICE;
		return convert(p, r, to);
	}
	if (!type_is_arith(ts, from) || !type_is_arith(ts, to))
		return r; /* records: only the same type gets here */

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

/* A null pointer constant (C11 6.3.2.3p3): an integer constant expression 0, maybe cast to void *. */
static bool is_null_constant(struct parser *p, struct value v)
{
	struct types *ts = &p->types;
	if (!is_imm(v) || v.imm != 0)
		return false;
	if (type_is_integer(ts, v.type))
		return v.flags & V_ICE;
	return type_is_pointer(ts, v.type) && type_is_void(ts, type_base(ts, v.type)) && (v.flags & V_NULL);
}

enum conv_context { CONV_INIT, CONV_ASSIGN, CONV_RETURN, CONV_ARG };

/*
 * Implicit conversion as if by assignment (C11 6.5.16.1), with the
 * diagnostics of clang's defaults: errors for incompatible types,
 * warnings for constants whose value changes.
 */
static bool convert_implicit(struct parser *p, struct value *v, type_id to, enum conv_context ctx)
{
	struct types *ts = &p->types;
	char a[128], b[128], what[400];
	type_id from = v->type;
	const char *tn = tname(p, to, a), *fn = tname(p, from, b);

	switch (ctx) {
	case CONV_INIT: snprintf(what, sizeof(what), "initializing '%s' with an expression of type '%s'", tn, fn); break;
	case CONV_ASSIGN: snprintf(what, sizeof(what), "assigning to '%s' from '%s'", tn, fn); break;
	case CONV_RETURN: snprintf(what, sizeof(what), "returning '%s' from a function with result type '%s'", fn, tn); break;
	case CONV_ARG: snprintf(what, sizeof(what), "passing '%s' to parameter of type '%s'", fn, tn); break;
	}

	if (type_is_pointer(ts, to)) {
		if (type_is_pointer(ts, from)) {
			type_id pt = type_base(ts, to), pf = type_base(ts, from);
			bool compatible = type_compatible(ts, type_unqualified(ts, pt), type_unqualified(ts, pf))
				|| type_is_void(ts, pt) || type_is_void(ts, pf);
			if (!compatible)
				warning_at(p, v->begin, v->end - v->begin, "incompatible pointer types %s", what);
			else if (type_get(ts, pf)->quals & ~type_get(ts, pt)->quals)
				warning_at(p, v->begin, v->end - v->begin, "%s discards qualifiers", what);
		} else if (type_is_integer(ts, from)) {
			if (!is_null_constant(p, *v)) {
				error_value(p, *v, "incompatible integer to pointer conversion %s", what);
				return false;
			}
		} else {
			error_value(p, *v, "incompatible type %s", what);
			return false;
		}
		*v = convert(p, *v, to);
		return true;
	}
	if (type_is_record(ts, to) || type_is_record(ts, from)) {
		if (type_unqualified(ts, to) != type_unqualified(ts, from)) {
			error_value(p, *v, "incompatible type %s", what);
			return false;
		}
		v->type = type_unqualified(ts, to);
		return true;
	}
	if (type_is_pointer(ts, from)) {
		if (is_bool_type(p, to)) {
			*v = convert(p, *v, to);
			return true;
		}
		error_value(p, *v, "incompatible pointer to integer conversion %s", what);
		return false;
	}
	if (!type_is_arith(ts, from)) {
		if (ctx == CONV_RETURN)
			error_value(p, *v, "returning '%s' from a function with incompatible result type '%s'", fn, tn);
		else if (ctx == CONV_INIT)
			error_value(p, *v, "initializing '%s' with an expression of incompatible type '%s'", tn, fn);
		else if (ctx == CONV_ARG)
			error_value(p, *v, "passing '%s' to parameter of incompatible type '%s'", fn, tn);
		else
			error_value(p, *v, "assigning to '%s' from incompatible type '%s'", tn, fn);
		return false;
	}

	struct value orig = *v;
	*v = convert(p, *v, to);

	if (is_imm(orig) && !is_bool_type(p, to) && type_unqualified(ts, orig.type) != type_unqualified(ts, to)) {
		char x[48], y[48];
		bool from_float = type_is_float(ts, orig.type), to_float = type_is_float(ts, to);
		if (!is_imm(*v) && from_float && !to_float) {
			warning_at(p, orig.begin, orig.end - orig.begin,
				   "implicit conversion of out of range value from '%s' to '%s' is undefined", fn, tn);
		} else if (is_imm(*v) && !to_float) {
			/* Does converting back give the original value? */
			struct value back = convert(p, *v, orig.type);
			bool changed = !is_imm(back) || back.imm != orig.imm;
			bool narrowing = from_float || irt(p, to).bits < irt(p, orig.type).bits;
			if (changed && narrowing)
				warning_at(p, orig.begin, orig.end - orig.begin,
					   "implicit conversion from '%s' to '%s' changes value from %s to %s", fn, tn,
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
/* Static storage and memory accesses                               */
/* ---------------------------------------------------------------- */

/* A new object or function with static storage; `name` must outlive the parser. */
static u32 new_global(struct parser *p, const char *name, u32 length, type_id type, u32 decl_offset, u32 decl_length)
{
	if (p->nglobals == p->capglobals) {
		p->capglobals = p->capglobals ? p->capglobals * 2 : 32;
		p->globals = xrealloc(p->globals, p->capglobals * sizeof(*p->globals));
		p->symbols = xrealloc(p->symbols, p->capglobals * sizeof(*p->symbols));
		p->ir.symbols = p->symbols;
	}
	u32 g = p->nglobals++;
	p->globals[g] = (struct global) { .symbol = g, .type = type, .decl_offset = decl_offset, .decl_length = decl_length };
	p->symbols[g] = (struct ir_symbol) { name, length };
	return g;
}

/* Storage for a synthesized name (string literals, static locals); stable until the end. */
static const char *keep_name(struct parser *p, const char *text, u32 length)
{
	if (p->nnames + length + 1 > p->capnames) {
		/* Blocks never move (names are referenced by pointer); each starts
		 * with a pointer to the previous one so they can be freed. */
		u32 cap = (u32)sizeof(char *) + length + 1;
		if (cap < 4096)
			cap = 4096;
		char *block = xmalloc(cap);
		memcpy(block, &p->name_blocks, sizeof(char *));
		p->name_blocks = block;
		p->names = block;
		p->nnames = sizeof(char *);
		p->capnames = cap;
	}
	char *out = p->names + p->nnames;
	memcpy(out, text, length);
	out[length] = '\0';
	p->nnames += length + 1;
	return out;
}

static void global_ensure_data(struct parser *p, u32 g)
{
	struct global *gl = &p->globals[g];
	if (!gl->data) {
		u32 size = type_get(&p->types, gl->type)->size;
		gl->data = xcalloc(size ? size : 1, 1);
	}
}

static void global_add_reloc(struct parser *p, u32 g, u32 offset, u32 symbol, i64 addend)
{
	struct global *gl = &p->globals[g];
	if (gl->nrelocs == gl->capr) {
		gl->capr = gl->capr ? gl->capr * 2 : 4;
		gl->relocs = xrealloc(gl->relocs, gl->capr * sizeof(*gl->relocs));
	}
	gl->relocs[gl->nrelocs++] = (struct reloc) { offset, symbol, addend };
}

static bool is_volatile_type(struct parser *p, type_id t)
{
	return type_get(&p->types, t)->quals & Q_VOLATILE;
}

/* Load a scalar of type `t` from `addr` in the current memory state. */
static struct value load_scalar(struct parser *p, ir_ref addr, type_id t, u32 begin, u32 end)
{
	struct ctype it = irt(p, t);
	if (!live(p->ctrl))
		return imm_value(type_unqualified(&p->types, t), 0, begin, end, 0); /* unreachable: any value */
	ir_ref r;
	if (is_volatile_type(p, t)) {
		/* Volatile accesses are ordered in the memory chain and never removed. */
		ir_ref tuple = ir_load_volatile(&p->ir, p->ctrl, p->mem, addr, it);
		set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
		r = ir_proj(&p->ir, tuple, 1, it);
	} else {
		r = ir_load(&p->ir, p->ctrl, p->mem, addr, it);
	}
	return from_node(p, r, type_unqualified(&p->types, t), begin, end, 0);
}

/*
 * Turn an expression into a value (C11 6.3.2.1): load an lvalue in
 * memory, decay arrays and functions to pointers. Aggregates are
 * represented by their address.
 */
static void rvalue(struct parser *p, struct value *v)
{
	v->var = 0;
	if (!(v->flags & V_LVAL))
		return;
	struct types *ts = &p->types;
	type_id t = v->type;
	ir_ref addr = v->addr;
	u8 keep = v->flags & (V_EFFECT | V_ASSIGN);
	v->flags = keep;
	v->addr = IR_NONE;

	switch (type_kind(ts, t)) {
	case TY_ARRAY:
		v->type = type_pointer(ts, type_base(ts, t));
		v->node = addr;
		return;
	case TY_FUNCTION:
		v->type = type_pointer(ts, t);
		v->node = addr;
		return;
	case TY_STRUCT:
	case TY_UNION:
		v->node = addr;
		v->type = type_unqualified(ts, t);
		return;
	default: {
		struct value r = load_scalar(p, addr, t, v->begin, v->end);
		r.flags |= keep;
		*v = r;
	}
	}
}

/* An lvalue in memory at `addr`. */
static struct value lvalue_at(ir_ref addr, type_id t, u32 begin, u32 end)
{
	return (struct value) { .node = IR_NONE, .type = t, .addr = addr, .begin = begin, .end = end, .flags = V_LVAL };
}

/* Store `v` (already converted to `t`) at `addr`; aggregates are copied. */
static void store_to(struct parser *p, ir_ref addr, type_id t, struct value v)
{
	if (!live(p->ctrl))
		return;
	struct types *ts = &p->types;
	if (type_is_record(ts, t)) {
		ir_escape(&p->ir, v.node); /* the source is now reachable through the copy */
		set_mem(p, ir_copy(&p->ir, p->ctrl, p->mem, addr, v.node, type_get(ts, t)->size));
		return;
	}
	ir_ref value = materialize(p, v);
	if (type_is_pointer(ts, t))
		ir_escape(&p->ir, value); /* a stored address may be read back by anyone */
	set_mem(p, ir_store(&p->ir, p->ctrl, p->mem, addr, value, is_volatile_type(p, t)));
}

/* addr + offset, as an i64 address. */
static ir_ref offset_addr(struct parser *p, ir_ref addr, u32 offset)
{
	if (!offset)
		return addr;
	pin(p, addr);
	ir_ref r = ir_binary(&p->ir, NODE_ADD, addr, ir_const(&p->ir, IR_I64, offset));
	unpin(p, addr);
	return r;
}

/* Decode one escape sequence at s[*i] (after the backslash); -1 after an error. */
static i32 decode_escape(struct parser *p, const char *s, u32 *i, u32 len, u32 base_offset)
{
	u32 at = *i - 1;
	u32 c = (u8)s[(*i)++];
	switch (c) {
	case 'n': return '\n';
	case 't': return '\t';
	case 'r': return '\r';
	case 'v': return '\v';
	case 'b': return '\b';
	case 'f': return '\f';
	case 'a': return '\a';
	case '\\': case '\'': case '"': case '?': return (i32)c;
	case 'x': {
		u32 v = 0, digits = 0;
		while (*i < len && digit_value(s[*i]) < 16 && v <= 0xfff) {
			v = (v << 4) | (u32)digit_value(s[(*i)++]);
			digits += 1;
		}
		if (!digits) {
			error_at(p, base_offset + at, 2, "\\x used with no following hex digits");
			return -1;
		}
		if (v > 0xff) {
			error_at(p, base_offset + at, *i - at, "hex escape sequence out of range");
			return -1;
		}
		return (i32)v;
	}
	default:
		if (c >= '0' && c <= '7') {
			u32 v = c - '0';
			for (u32 k = 0; k < 2 && *i < len && s[*i] >= '0' && s[*i] <= '7'; k++)
				v = v * 8 + (u32)(s[(*i)++] - '0');
			if (v > 0xff) {
				error_at(p, base_offset + at, *i - at, "octal escape sequence out of range");
				return -1;
			}
			return (i32)v;
		}
		warning_at(p, base_offset + at, 2, "unknown escape sequence '\\%c'", (char)c);
		return (i32)c;
	}
}

/* String literal(s), concatenated: a char array with static storage (C11 6.4.5). */
static bool parse_string_literal(struct parser *p, struct value *out)
{
	u8 stack[256];
	u8 *buf = stack;
	u32 n = 0, cap = sizeof(stack);
	u32 begin = p->tok.offset - 1;
	bool ok = true;

	while (match_peek(p, TOKEN_STRING)) {
		struct token t = p->tok;
		const char *s = p->lex.source + t.offset;
		for (u32 i = 0; i < t.length;) {
			i32 c;
			if (s[i] == '\\') {
				i += 1;
				c = decode_escape(p, s, &i, t.length, t.offset);
				if (c < 0)
					ok = false;
			} else {
				c = (u8)s[i++];
			}
			if (n + 1 >= cap) {
				cap *= 2;
				if (buf == stack) {
					buf = xmalloc(cap);
					memcpy(buf, stack, n);
				} else {
					buf = xrealloc(buf, cap);
				}
			}
			buf[n++] = (u8)c;
		}
		advance(p);
	}
	buf[n++] = '\0';

	char name[32];
	int len = snprintf(name, sizeof(name), ".str.%u", p->nstrings++);
	type_id t = type_array(&p->types, TY_CHAR, n, true);
	u32 g = new_global(p, keep_name(p, name, (u32)len), (u32)len, t, begin, prev_end(p) - begin);
	struct global *gl = &p->globals[g];
	gl->is_static = gl->defined = gl->initialized = true;
	gl->data = xmalloc(n);
	memcpy(gl->data, buf, n);
	if (buf != stack)
		free(buf);

	*out = lvalue_at(ir_global(&p->ir, g), t, begin, prev_end(p) + 1); /* + the closing quote */
	out->flags |= V_STRING;
	return ok;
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
static bool parse_assignment(struct parser *p, struct value *out);
static bool parse_type_name(struct parser *p, type_id *out);
static void parse_static_assert(struct parser *p);
struct declspec;
static bool parse_declspec(struct parser *p, struct declspec *ds, bool allow_storage);
static bool parse_declarator_for_member(struct parser *p, type_id base, struct token *name, type_id *out);

/* An integer constant expression (C11 6.6). */
static bool parse_ice(struct parser *p, struct value *out, const char *what)
{
	if (!parse_conditional(p, out))
		return false;
	rvalue(p, out);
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


/* A tag in the current scope only, or -1. */
static i32 tag_in_scope(struct parser *p, struct token name)
{
	i32 t = p->syms.syms[symbols_intern(&p->syms, name.offset, name.length)].tag;
	return t >= 0 && p->tags[t].depth == p->scope_depth ? t : -1;
}

/* `struct tag { members }`, `struct tag`, `union ...` (C11 6.7.2.1); the keyword is consumed. */
static bool parse_record(struct parser *p, struct declspec *ds, bool is_union, type_id *out)
{
	struct types *ts = &p->types;
	const char *kw = is_union ? "union" : "struct";
	struct token name = { .offset = p->tok.offset, .length = 0 };
	type_id rec = 0;
	char a[128];

	if (match_peek(p, TOKEN_IDENTIFIER)) {
		name = p->tok;
		advance(p);
	}

	if (!match_peek(p, TOKEN_LCURLY)) {
		if (!name.length) {
			error_expected(p, is_union ? "identifier or '{' after 'union'" : "identifier or '{' after 'struct'");
			return false;
		}
		i32 t = p->syms.syms[symbols_intern(&p->syms, name.offset, name.length)].tag;
		/* `struct s;` always declares a new type in the current scope. */
		if (match_peek(p, TOKEN_SEMICOLON) && (t < 0 || p->tags[t].depth != p->scope_depth))
			t = -1;
		if (t >= 0) {
			type_id existing = p->tags[t].type;
			enum type_kind k = type_kind(ts, existing);
			if (k != (is_union ? TY_UNION : TY_STRUCT)) {
				error_tok(p, name, "use of '%.*s' with tag type that does not match previous declaration", TOK(p, name));
				note_at(p, p->tags[t].offset, p->tags[t].length, "previous use is here");
			}
			*out = existing;
			return true;
		}
		rec = type_struct(ts, is_union, name.offset, name.length);
		bind_tag(p, name, rec, false);
		ds->declared_tag = true;
		*out = rec;
		return true;
	}

	/* A definition. */
	if (name.length) {
		i32 t = tag_in_scope(p, name);
		if (t >= 0 && type_kind(ts, p->tags[t].type) == (is_union ? TY_UNION : TY_STRUCT) && !p->tags[t].defined) {
			rec = p->tags[t].type;
			p->tags[t].defined = true;
		} else if (t >= 0) {
			error_tok(p, name, "redefinition of '%s %.*s'", kw, TOK(p, name));
			note_at(p, p->tags[t].offset, p->tags[t].length, "previous definition is here");
		}
	}
	if (!rec) {
		rec = type_struct(ts, is_union, name.offset, name.length);
		if (name.length)
			bind_tag(p, name, rec, true);
	}
	ds->declared_tag = true;

	struct token open = p->tok;
	advance(p);
	struct member *members = NULL;
	u32 n = 0, cap = 0;
	bool ok = true;

	while (!match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END)) {
		if (match_peek(p, TOKEN_STATIC_ASSERT)) {
			parse_static_assert(p);
			continue;
		}
		struct declspec mds;
		struct token at = p->tok;
		if (!parse_declspec(p, &mds, false)) {
			error_tok(p, p->tok, match_peek(p, TOKEN_IDENTIFIER) ? "unknown type name '%.*s'" : "expected member declaration",
				  TOK(p, p->tok));
			parser_sync(p);
			ok = false;
			continue;
		}
		if (match(p, TOKEN_SEMICOLON)) {
			/* An anonymous struct/union member (C11 6.7.2.1p13). */
			const struct type *mt = type_get(ts, mds.type);
			if (type_is_record(ts, mds.type) && !mt->name_length) {
				if (n == cap) {
					cap = cap ? cap * 2 : 8;
					members = xrealloc(members, cap * sizeof(*members));
				}
				members[n++] = (struct member) { UINT32_MAX, at.offset, 0, mds.type, 0 };
			} else {
				warning_at(p, at.offset, p->prev.offset - at.offset, "declaration does not declare anything");
			}
			continue;
		}
		for (;;) {
			struct token mname;
			type_id mt;
			if (!parse_declarator_for_member(p, mds.type, &mname, &mt)) {
				ok = false;
				break;
			}
			if (match(p, TOKEN_COLON)) {
				error_tok(p, p->prev, "bit-fields are not supported yet");
				struct value w;
				if (parse_ice(p, &w, "bit-field width"))
					discard(p, w);
				ok = false;
			}
			u32 sym = symbols_intern(&p->syms, mname.offset, mname.length);
			bool flexible = type_is_array(ts, mt) && !type_is_complete(ts, mt);
			if (type_kind(ts, mt) == TY_FUNCTION) {
				error_tok(p, mname, "field '%.*s' declared as a function", TOK(p, mname));
				ok = false;
			} else if (!type_is_complete(ts, mt) && !flexible) {
				error_tok(p, mname, "field has incomplete type '%s'", tname(p, mt, a));
				ok = false;
			} else if (type_is_void(ts, mt)) {
				error_tok(p, mname, "field has incomplete type 'void'");
				ok = false;
			}
			for (u32 i = 0; i < n; i++) {
				if (members[i].symbol == sym) {
					error_tok(p, mname, "duplicate member '%.*s'", TOK(p, mname));
					note_at(p, members[i].name_offset, members[i].name_length, "previous declaration is here");
					ok = false;
				}
			}
			if (n == cap) {
				cap = cap ? cap * 2 : 8;
				members = xrealloc(members, cap * sizeof(*members));
			}
			members[n++] = (struct member) { sym, mname.offset, mname.length, mt, 0 };
			if (!match(p, TOKEN_COMMA))
				break;
		}
		if (!expect_semicolon(p, "at end of declaration list"))
			ok = false;
	}
	expect_closing(p, TOKEN_RCURLY, "'}'", open);

	/* A flexible array member must be last, in a struct with other members. */
	for (u32 i = 0; i < n; i++) {
		if (type_is_array(ts, members[i].type) && !type_is_complete(ts, members[i].type)
				&& (is_union || i != n - 1 || n == 1)) {
			error_at(p, members[i].name_offset, members[i].name_length,
				 is_union ? "flexible array member '%.*s' in a union is not allowed"
					  : i != n - 1 ? "flexible array member '%.*s' with type '%s' is not at the end of struct"
						       : "flexible array member '%.*s' not allowed in otherwise empty struct",
				 (int)members[i].name_length, p->lex.source + members[i].name_offset, tname(p, members[i].type, a));
			ok = false;
		}
	}
	if (!type_struct_complete(ts, rec, members, n)) {
		error_tok(p, open, "%s is too large", kw);
		ok = false;
	}
	free(members);
	*out = rec;
	(void)ok;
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
			advance(p);
			if (base) {
				error_tok(p, t, "cannot combine with previous '%.*s' declaration specifier", TOK(p, first));
				return false;
			}
			if (!parse_record(p, ds, t.type == TOKEN_UNION, &other))
				return false;
			base = B_OTHER;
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



/* ---------------------------------------------------------------- */
/* Expressions                                                      */
/* ---------------------------------------------------------------- */

static bool parse_expression(struct parser *p, struct value *out);
static bool parse_cast(struct parser *p, struct value *out);
static void skip_to_rparen(struct parser *p);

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
		if (match_peek(p, TOKEN_LPAREN))
			error_tok(p, name, "call to undeclared function '%.*s'; ISO C99 and later do not support implicit function declarations",
				  TOK(p, name));
		else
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
		/* A function designator (decays to a pointer to the function). */
		*out = lvalue_at(ir_global(&p->ir, (u32)e->global), e->type, begin, end);
		out->var = (u32)index + 1;
		return true;
	default:
		break;
	}

	if (e->in_memory) {
		e->used = true;
		ir_ref addr = e->global >= 0 ? ir_global(&p->ir, (u32)e->global) : e->addr;
		*out = lvalue_at(addr, e->type, begin, end);
		out->var = (u32)index + 1; /* remembered for diagnostics; rvalue() clears it */
		return true;
	}

	/* A register variable read; `x = ...` is a write, not a read. */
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
	out->addr = IR_NONE;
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
		return parse_string_literal(p, out);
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
/* What an assignment writes to: a register variable or memory. */
struct target {
	i32 var;       /* entity, or -1 */
	ir_ref addr;   /* memory address, or IR_NONE */
	type_id type;  /* unqualified: what values are converted to */
	type_id qtype; /* qualified: how the store is done (volatile) */
};

/* Check `v` is a modifiable lvalue (C11 6.3.2.1p1). */
static bool require_modifiable(struct parser *p, struct value v, struct target *t)
{
	struct types *ts = &p->types;
	char a[128];
	const struct entity *e = v.var ? &p->ents[v.var - 1] : NULL;

	if (!(v.flags & V_LVAL) && !(e && e->kind == ENT_VAR && !e->in_memory)) {
		error_value(p, v, "expression is not assignable");
		return false;
	}
	if (type_is_array(ts, v.type)) {
		error_value(p, v, "array type '%s' is not assignable", tname(p, v.type, a));
		return false;
	}
	if (type_kind(ts, v.type) == TY_FUNCTION) {
		error_value(p, v, "non-object type '%s' is not assignable", tname(p, v.type, a));
		return false;
	}
	if (type_get(ts, v.type)->quals & Q_CONST) {
		if (e && e->kind == ENT_VAR) {
			error_value(p, v, "cannot assign to variable '%.*s' with const-qualified type '%s'",
				    (int)e->decl_length, p->lex.source + e->decl_offset, tname(p, v.type, a));
			note_at(p, e->decl_offset, e->decl_length, "variable '%.*s' declared const here",
				(int)e->decl_length, p->lex.source + e->decl_offset);
		} else {
			error_value(p, v, "cannot assign to lvalue with const-qualified type '%s'", tname(p, v.type, a));
		}
		return false;
	}
	t->var = (v.flags & V_LVAL) ? -1 : (i32)(v.var - 1);
	t->addr = (v.flags & V_LVAL) ? v.addr : IR_NONE;
	t->type = type_unqualified(ts, v.type);
	t->qtype = v.type;
	return true;
}

/* Write `value` (converted to the target type) to the target. */
static void assign_to(struct parser *p, struct target *t, struct value value)
{
	if (t->var >= 0)
		bind(p, (u32)t->var, value.node, value.imm, true);
	else
		store_to(p, t->addr, t->qtype, value);
}

/* The current value of a target. */
static struct value target_value(struct parser *p, struct value lv)
{
	struct value v = lv;
	rvalue(p, &v);
	return v;
}

static void combine(struct parser *p, enum token_type op, struct value *lhs, struct value rhs, struct token op_tok);
static void combine_pointers(struct parser *p, enum token_type op, struct value *lhs, struct value rhs,
			     struct token op_tok, bool compare);
static struct value pointer_add(struct parser *p, struct value ptr, struct value idx, bool negate, struct token op_tok);

/* ++x, --x, x++, x--: x = x +/- 1; the value is the new or the old one. */
static bool increment(struct parser *p, struct value *v, struct token op_tok, bool postfix)
{
	struct types *ts = &p->types;
	char a[128];
	bool is_inc = op_tok.type == TOKEN_PLUS_PLUS;
	if (!type_is_arith(ts, v->type) && !type_is_pointer(ts, v->type)) {
		error_value(p, *v, "cannot %s value of type '%s'", is_inc ? "increment" : "decrement", tname(p, v->type, a));
		return false;
	}
	struct target t;
	if (!require_modifiable(p, *v, &t))
		return false;

	u32 begin = postfix ? v->begin : op_tok.offset;
	pin(p, t.addr);
	struct value old = target_value(p, *v);
	old.flags = 0;
	old.type = t.type;

	pin(p, old.node); /* survives the update, for the postfix value */
	struct value next;
	struct value one = imm_value(TY_INT, 1, op_tok.offset, op_tok.offset + op_tok.length, 0);
	if (type_is_pointer(ts, t.type)) {
		next = pointer_add(p, old, one, !is_inc, op_tok);
	} else {
		next = old;
		combine(p, is_inc ? TOKEN_PLUS : TOKEN_MINUS, &next, one, op_tok);
		next = convert(p, next, t.type);
	}
	pin(p, next.node);
	assign_to(p, &t, next);
	unpin(p, next.node);
	unpin(p, old.node);
	unpin(p, t.addr);

	if (postfix) {
		*v = old;
	} else {
		pin(p, next.node); /* old and next may share a node */
		discard(p, old);
		unpin(p, next.node);
		*v = next;
	}
	v->var = 0;
	v->addr = IR_NONE;
	v->flags = V_EFFECT;
	v->begin = begin;
	v->end = prev_end(p);
	return true;
}

/* ptr +/- idx, scaled by the size of the pointee (C11 6.5.6). */
static struct value pointer_add(struct parser *p, struct value ptr, struct value idx, bool negate, struct token op_tok)
{
	struct types *ts = &p->types;
	char a[128];
	type_id pointee = type_base(ts, ptr.type);
	u32 size = type_get(ts, pointee)->size;
	u32 begin = ptr.begin < idx.begin ? ptr.begin : idx.begin, end = ptr.end > idx.end ? ptr.end : idx.end;

	if (type_kind(ts, pointee) == TY_FUNCTION) {
		error_at(p, begin, end - begin, "arithmetic on a pointer to the function type '%s'", tname(p, pointee, a));
		size = 1;
	} else if (type_is_void(ts, pointee)) {
		warning_at(p, op_tok.offset, op_tok.length, "arithmetic on a pointer to void is a GNU extension");
		size = 1;
	} else if (!type_is_complete(ts, pointee)) {
		error_at(p, begin, end - begin, "arithmetic on a pointer to an incomplete type '%s'", tname(p, pointee, a));
		size = 1;
	}

	pin(p, ptr.node);
	struct value off = convert(p, idx, type_is_signed(ts, idx.type) ? TY_LONG : TY_ULONG);
	struct value r;
	if (is_imm(off)) {
		i64 bytes = (i64)((u64)off.imm * size);
		if (negate)
			bytes = (i64)(0 - (u64)bytes);
		if (is_imm(ptr)) {
			r = imm_value(ptr.type, (i64)((u64)ptr.imm + (u64)bytes), begin, end, 0);
		} else {
			ir_ref n = ir_binary(&p->ir, NODE_ADD, ptr.node, ir_const(&p->ir, IR_I64, bytes));
			r = from_node(p, n, ptr.type, begin, end, 0);
		}
	} else {
		ir_ref scaled = size == 1 ? off.node : ir_binary(&p->ir, NODE_MUL, off.node, ir_const(&p->ir, IR_I64, size));
		pin(p, scaled);
		ir_ref base = materialize(p, ptr);
		unpin(p, scaled);
		ir_ref n = ir_binary(&p->ir, negate ? NODE_SUB : NODE_ADD, base, scaled);
		r = from_node(p, n, ptr.type, begin, end, 0);
	}
	unpin(p, ptr.node);
	r.type = type_unqualified(ts, ptr.type);
	return r;
}

/* Member suggestions: the closest name in the record, if any. */
static const struct member *similar_member(struct parser *p, type_id rec, struct token name)
{
	struct types *ts = &p->types;
	const struct type *t = type_get(ts, type_unqualified(ts, rec));
	u32 limit = name.length / 3, best = limit + 1;
	const struct member *found = NULL;
	if (limit > 3)
		limit = 3;
	for (u32 i = 0; limit && i < t->nmembers; i++) {
		const struct member *m = &ts->members[t->members + i];
		if (m->symbol == UINT32_MAX)
			continue;
		u32 d = diag_edit_distance(p->lex.source + name.offset, name.length, p->lex.source + m->name_offset,
					   m->name_length, limit);
		if (d < best) {
			best = d;
			found = m;
		}
	}
	return found;
}

/* `base.name` (arrow: `base->name`). */
static bool parse_member(struct parser *p, struct value *out, bool arrow)
{
	struct types *ts = &p->types;
	struct token op = p->tok;
	char a[128];
	advance(p);
	if (!match_peek(p, TOKEN_IDENTIFIER)) {
		error_expected(p, "member name after '.' or '->'");
		return false;
	}
	struct token name = p->tok;
	advance(p);

	type_id rec;
	ir_ref addr;
	if (arrow) {
		rvalue(p, out);
		if (!type_is_pointer(ts, out->type) || !type_is_record(ts, type_base(ts, out->type))) {
			if (type_is_record(ts, out->type))
				error_tok(p, op, "member reference type '%s' is not a pointer; did you mean to use '.'?", tname(p, out->type, a));
			else
				error_value(p, *out, "member reference type '%s' is not a pointer to a structure or union", tname(p, out->type, a));
			return false;
		}
		rec = type_base(ts, out->type);
		addr = materialize(p, *out);
	} else {
		if (!type_is_record(ts, out->type)) {
			if (type_is_pointer(ts, out->type) && type_is_record(ts, type_base(ts, out->type)))
				error_tok(p, op, "member reference type '%s' is a pointer; did you mean to use '->'?", tname(p, out->type, a));
			else
				error_value(p, *out, "member reference base type '%s' is not a structure or union", tname(p, out->type, a));
			return false;
		}
		rec = out->type;
		addr = (out->flags & V_LVAL) ? out->addr : out->node;
	}
	if (!type_is_complete(ts, rec)) {
		error_value(p, *out, "incomplete definition of type '%s'", tname(p, rec, a));
		return false;
	}

	u32 offset;
	const struct member *m = type_member(ts, rec, symbols_intern(&p->syms, name.offset, name.length), &offset);
	if (!m) {
		const struct member *s = similar_member(p, rec, name);
		if (s) {
			error_tok(p, name, "no member named '%.*s' in '%s'; did you mean '%.*s'?", TOK(p, name), tname(p, rec, a),
				  (int)s->name_length, p->lex.source + s->name_offset);
			note_at(p, s->name_offset, s->name_length, "'%.*s' declared here", (int)s->name_length,
				p->lex.source + s->name_offset);
		} else {
			error_tok(p, name, "no member named '%.*s' in '%s'", TOK(p, name), tname(p, rec, a));
		}
		return false;
	}
	/* The member's type carries the qualifiers of the structure. */
	type_id mt = type_qualified(ts, m->type, type_get(ts, rec)->quals);
	u32 begin = out->begin;
	*out = lvalue_at(offset_addr(p, addr, offset), mt, begin, name.offset + name.length);
	return true;
}

/* `base[index]` is `*(base + index)` (C11 6.5.2.1). */
static bool parse_subscript(struct parser *p, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	char a[128];
	advance(p);
	rvalue(p, out);
	struct value idx;
	pin(p, out->node);
	bool ok = parse_expression(p, &idx);
	unpin(p, out->node);
	if (!ok) {
		discard(p, *out);
		return false;
	}
	rvalue(p, &idx);
	if (!expect_closing(p, TOKEN_RSQUARE, "']'", open)) {
		discard(p, *out);
		discard(p, idx);
		return false;
	}
	struct value base = *out;
	if (type_is_integer(ts, base.type) && type_is_pointer(ts, idx.type)) {
		struct value tmp = base; /* `2[a]` */
		base = idx;
		idx = tmp;
	}
	if (!type_is_pointer(ts, base.type)) {
		error_value(p, base, "subscripted value is not an array or pointer ('%s' invalid)", tname(p, base.type, a));
		return false;
	}
	if (!type_is_integer(ts, idx.type)) {
		error_value(p, idx, "array subscript is not an integer");
		return false;
	}
	type_id elem = type_base(ts, base.type);
	if (type_is_void(ts, elem) || !type_is_complete(ts, elem)) {
		error_value(p, base, "subscript of pointer to incomplete type '%s'", tname(p, elem, a));
		return false;
	}
	u32 begin = out->begin;
	struct value addr = pointer_add(p, base, idx, false, open);
	*out = lvalue_at(materialize(p, addr), elem, begin, prev_end(p));
	return true;
}

/* A function call (C11 6.5.2.2). */
static bool parse_call(struct parser *p, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	char a[128];
	i32 callee_ent = out->var ? (i32)out->var - 1 : -1;
	advance(p);
	rvalue(p, out);

	if (!type_is_pointer(ts, out->type) || type_kind(ts, type_base(ts, out->type)) != TY_FUNCTION) {
		error_value(p, *out, "called object type '%s' is not a function or function pointer", tname(p, out->type, a));
		skip_to_rparen(p);
		match(p, TOKEN_RPAREN);
		return false;
	}
	type_id ft = type_base(ts, out->type);
	const struct type *f = type_get(ts, ft);
	type_id ret = f->base;
	u32 nparams = f->nparams, params = f->params;
	bool prototyped = f->flags & TF_PROTOTYPED, variadic = f->flags & TF_VARIADIC;

	if (type_is_record(ts, ret) && !type_is_complete(ts, ret)) {
		error_value(p, *out, "calling function with incomplete return type '%s'", tname(p, ret, a));
		return false;
	}

	struct value stack_args[8];
	struct value *args = stack_args;
	u32 n = 0, cap = 8;
	bool ok = true;
	pin(p, out->node);
	if (!match_peek(p, TOKEN_RPAREN)) {
		for (;;) {
			struct value v;
			if (!parse_assignment(p, &v)) {
				ok = false;
				break;
			}
			rvalue(p, &v);
			if (prototyped && n < nparams) {
				type_id pt = ts->params[params + n];
				if (!convert_implicit(p, &v, pt, CONV_ARG))
					ok = false;
			} else if (type_is_float(ts, v.type) && irt(p, v.type).bits == 32) {
				v = convert(p, v, TY_DOUBLE); /* default argument promotions */
			} else if (type_is_integer(ts, v.type)) {
				v = convert(p, v, type_promote(ts, v.type));
			}
			if (n == cap) {
				cap *= 2;
				if (args == stack_args) {
					args = xmalloc(cap * sizeof(*args));
					memcpy(args, stack_args, sizeof(stack_args));
				} else {
					args = xrealloc(args, cap * sizeof(*args));
				}
			}
			pin(p, v.node);
			args[n++] = v;
			if (!match(p, TOKEN_COMMA))
				break;
		}
	}
	if (ok && !expect_closing(p, TOKEN_RPAREN, "')'", open))
		ok = false;
	if (ok && prototyped && (n < nparams || (n > nparams && !variadic))) {
		error_at(p, open.offset, prev_end(p) - open.offset, "too %s arguments to function call, expected %s%u, have %u",
			 n < nparams ? "few" : "many", variadic ? "at least " : "", nparams, n);
		if (callee_ent >= 0)
			note_at(p, p->ents[callee_ent].decl_offset, p->ents[callee_ent].decl_length, "'%.*s' declared here",
				(int)p->ents[callee_ent].decl_length, p->lex.source + p->ents[callee_ent].decl_offset);
		ok = false;
	}

	u32 begin = out->begin;
	struct value result = imm_value(type_unqualified(ts, ret), 0, begin, prev_end(p), V_EFFECT);
	if (ok && live(p->ctrl)) {
		u32 extra = type_is_record(ts, ret) ? 1 : 0;
		ir_ref stack_nodes[9];
		ir_ref *nodes = n + extra <= 9 ? stack_nodes : xmalloc((n + extra) * sizeof(*nodes));
		ir_ref sret = IR_NONE;
		if (extra) {
			/* Struct results: the caller passes where to put them. */
			const struct type *rt = type_get(ts, ret);
			sret = ir_slot(&p->ir, rt->size ? rt->size : 1, rt->align);
			nodes[0] = sret;
		}
		for (u32 i = 0; i < n; i++) {
			if (type_is_record(ts, args[i].type)) {
				/* Structs are passed by value: as the address of a copy. */
				const struct type *at = type_get(ts, args[i].type);
				ir_ref tmp = ir_slot(&p->ir, at->size ? at->size : 1, at->align);
				pin(p, tmp);
				store_to(p, tmp, args[i].type, args[i]);
				unpin(p, tmp);
				nodes[extra + i] = tmp;
			} else {
				nodes[extra + i] = materialize(p, args[i]);
			}
			if (type_is_pointer(ts, args[i].type) || type_is_record(ts, args[i].type))
				ir_escape(&p->ir, nodes[extra + i]);
		}
		ir_ref call = ir_call(&p->ir, p->ctrl, p->mem, out->node ? out->node : materialize(p, *out), n + extra, nodes);
		if (nodes != stack_nodes)
			free(nodes);
		p->ctrl = ir_proj(&p->ir, call, 0, IR_CTRL);
		set_mem(p, ir_proj(&p->ir, call, 1, IR_MEM));
		if (extra)
			result.node = sret;
		else if (!type_is_void(ts, ret))
			result.node = ir_proj(&p->ir, call, 2, irt(p, ret));
	} else if (ok && type_is_record(ts, ret)) {
		const struct type *rt = type_get(ts, ret);
		result.node = ir_slot(&p->ir, rt->size ? rt->size : 1, rt->align);
	}
	unpin(p, out->node);
	for (u32 i = 0; i < n; i++) {
		unpin(p, args[i].node);
		discard(p, args[i]);
	}
	if (args != stack_args)
		free(args);
	discard(p, *out);
	*out = result;
	return ok;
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
			if (!parse_call(p, out))
				return false;
			continue;
		case TOKEN_LSQUARE:
			if (!parse_subscript(p, out))
				return false;
			continue;
		case TOKEN_DOT:
		case TOKEN_ARROW:
			if (!parse_member(p, out, t.type == TOKEN_ARROW))
				return false;
			continue;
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
		rvalue(p, &v);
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

	case TOKEN_AND: {
		/* Address-of (C11 6.5.3.2). */
		advance(p);
		struct value v;
		if (!parse_cast(p, &v))
			return false;
		const struct entity *e = v.var ? &p->ents[v.var - 1] : NULL;
		if (e && e->kind == ENT_VAR && e->is_register) {
			error_at(p, t.offset, v.end - t.offset, "address of register variable '%.*s' requested",
				 (int)e->decl_length, p->lex.source + e->decl_offset);
			discard(p, v);
			return false;
		}
		if (!(v.flags & V_LVAL)) {
			error_at(p, t.offset, v.end - t.offset, "cannot take the address of an rvalue of type '%s'",
				 tname(p, v.type, a));
			discard(p, v);
			return false;
		}
		*out = (struct value) { .node = v.addr, .type = type_pointer(&p->types, v.type), .begin = t.offset, .end = v.end };
		return true;
	}

	case TOKEN_STAR: {
		/* Indirection (C11 6.5.3.2). */
		advance(p);
		struct value v;
		if (!parse_cast(p, &v))
			return false;
		rvalue(p, &v);
		if (!type_is_pointer(&p->types, v.type)) {
			error_at(p, t.offset, v.end - t.offset, "indirection requires pointer operand ('%s' invalid)",
				 tname(p, v.type, a));
			discard(p, v);
			return false;
		}
		type_id pointee = type_base(&p->types, v.type);
		if (type_is_void(&p->types, pointee)) {
			warning_at(p, t.offset, v.end - t.offset, "ISO C does not allow indirection on operand of type '%s'",
				   tname(p, v.type, a));
			discard(p, v);
			*out = imm_value(TY_VOID, 0, t.offset, v.end, 0);
			return true;
		}
		*out = lvalue_at(materialize(p, v), pointee, t.offset, v.end);
		return true;
	}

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
	rvalue(p, &v);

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
	bool null = is_null_constant(p, v);
	*out = convert(p, v, t);
	out->begin = open.offset;
	if (null && type_is_pointer(&p->types, t) && type_is_void(&p->types, type_base(&p->types, t)))
		out->flags |= V_NULL;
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

	if ((type_is_pointer(ts, lhs->type) || type_is_pointer(ts, rhs.type)) && !integer_only) {
		combine_pointers(p, op, lhs, rhs, op_tok, compare);
		return;
	}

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


/* Binary operators with a pointer operand (C11 6.5.6, 6.5.8, 6.5.9). */
static void combine_pointers(struct parser *p, enum token_type op, struct value *lhs, struct value rhs,
			     struct token op_tok, bool compare)
{
	struct types *ts = &p->types;
	char a[128], b[128];
	bool lp = type_is_pointer(ts, lhs->type), rp = type_is_pointer(ts, rhs.type);
	u32 begin = lhs->begin, end = rhs.end;

	if (op == TOKEN_PLUS && lp != rp && type_is_integer(ts, lp ? rhs.type : lhs->type)) {
		*lhs = lp ? pointer_add(p, *lhs, rhs, false, op_tok) : pointer_add(p, rhs, *lhs, false, op_tok);
		return;
	}
	if (op == TOKEN_MINUS && lp && !rp && type_is_integer(ts, rhs.type)) {
		*lhs = pointer_add(p, *lhs, rhs, true, op_tok);
		return;
	}
	if (op == TOKEN_MINUS && lp && rp) {
		type_id pl = type_unqualified(ts, type_base(ts, lhs->type)), pr = type_unqualified(ts, type_base(ts, rhs.type));
		if (!type_compatible(ts, pl, pr)) {
			error_at(p, begin, end - begin, "'%s' and '%s' are not pointers to compatible types",
				 tname(p, lhs->type, a), tname(p, rhs.type, b));
			discard(p, *lhs);
			discard(p, rhs);
			*lhs = imm_value(TY_LONG, 0, begin, end, 0);
			return;
		}
		u32 size = type_is_void(ts, pl) ? 1 : type_get(ts, pl)->size;
		ir_ref x = materialize(p, *lhs);
		pin(p, x);
		ir_ref y = materialize(p, rhs);
		unpin(p, x);
		ir_ref diff = ir_binary(&p->ir, NODE_SUB, x, y);
		if (size > 1)
			diff = ir_binary(&p->ir, NODE_SDIV, diff, ir_const(&p->ir, IR_I64, size)); /* exact */
		*lhs = from_node(p, diff, TY_LONG, begin, end, 0);
		return;
	}
	if (compare) {
		bool eq = op == TOKEN_DOUBLE_EQ || op == TOKEN_NOT_EQ;
		if (lp && rp) {
			type_id pl = type_unqualified(ts, type_base(ts, lhs->type)), pr = type_unqualified(ts, type_base(ts, rhs.type));
			if (!type_compatible(ts, pl, pr) && !type_is_void(ts, pl) && !type_is_void(ts, pr))
				warning_at(p, begin, end - begin, "comparison of distinct pointer types ('%s' and '%s')",
					   tname(p, lhs->type, a), tname(p, rhs.type, b));
		} else {
			struct value *ptr = lp ? lhs : &rhs, *num = lp ? &rhs : lhs;
			if (!type_is_integer(ts, num->type)) {
				error_at(p, begin, end - begin, "invalid operands to binary expression ('%s' and '%s')",
					 tname(p, lhs->type, a), tname(p, rhs.type, b));
				discard(p, *lhs);
				discard(p, rhs);
				*lhs = imm_value(TY_INT, 0, begin, end, 0);
				return;
			}
			if (!is_null_constant(p, *num))
				warning_at(p, begin, end - begin, "comparison between pointer and integer ('%s' and '%s')",
					   tname(p, lhs->type, a), tname(p, rhs.type, b));
			else if (!eq)
				warning_at(p, begin, end - begin, "ordered comparison between pointer and zero ('%s' and '%s') is an extension",
					   tname(p, lhs->type, a), tname(p, rhs.type, b));
			pin(p, ptr->node);
			*num = convert(p, *num, ptr->type);
			unpin(p, ptr->node);
		}
		/* Addresses compare as unsigned 64-bit integers. */
		struct value x = *lhs, y = rhs;
		x.type = y.type = TY_ULONG;
		combine(p, op, &x, y, op_tok);
		*lhs = x;
		lhs->begin = begin;
		return;
	}
	error_at(p, begin, end - begin, "invalid operands to binary expression ('%s' and '%s')",
		 tname(p, lhs->type, a), tname(p, rhs.type, b));
	discard(p, *lhs);
	discard(p, rhs);
	*lhs = imm_value(TY_INT, 0, begin, end, 0);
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
			if (ok) {
				rvalue(p, &r);
				discard(p, r);
			}
			end_unevaluated(p, &u);
		} else {
			ok = parse_operand(p, prec, &r);
			if (ok)
				rvalue(p, &r);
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
	if (ok)
		rvalue(p, &r);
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

		rvalue(p, lhs);
		if (op_tok.type == TOKEN_DOUBLE_AND || op_tok.type == TOKEN_OR) {
			if (!parse_logical(p, lhs, op_tok, prec))
				return false;
			continue;
		}

		struct value rhs;
		pin(p, lhs->node); /* nodes built for rhs may share or delete nodes */
		bool ok = parse_operand(p, prec, &rhs);
		if (ok)
			rvalue(p, &rhs);
		unpin(p, lhs->node);
		if (!ok) {
			discard(p, *lhs);
			return false;
		}
		combine(p, op_tok.type, lhs, rhs, op_tok);
	}
}


/* The type of `c ? x : y` when an operand is a pointer (C11 6.5.15p6). */
static type_id conditional_pointer_type(struct parser *p, struct value x, struct value y)
{
	struct types *ts = &p->types;
	char a[128], b[128];
	bool xp = type_is_pointer(ts, x.type), yp = type_is_pointer(ts, y.type);
	if (!xp || !yp) {
		struct value num = xp ? y : x;
		if (!is_null_constant(p, num))
			warning_at(p, x.begin, y.end - x.begin, "pointer/integer type mismatch in conditional expression ('%s' and '%s')",
				   tname(p, x.type, a), tname(p, y.type, b));
		return xp ? x.type : y.type;
	}
	if (is_null_constant(p, x))
		return y.type;
	if (is_null_constant(p, y))
		return x.type;
	type_id px = type_base(ts, x.type), py = type_base(ts, y.type);
	u8 quals = type_get(ts, px)->quals | type_get(ts, py)->quals;
	if (type_is_void(ts, px) || type_is_void(ts, py))
		return type_pointer(ts, type_qualified(ts, TY_VOID, quals));
	if (!type_compatible(ts, type_unqualified(ts, px), type_unqualified(ts, py))) {
		warning_at(p, x.begin, y.end - x.begin, "pointer type mismatch ('%s' and '%s')", tname(p, x.type, a),
			   tname(p, y.type, b));
		return type_pointer(ts, type_qualified(ts, TY_VOID, quals));
	}
	return type_pointer(ts, type_qualified(ts, px, quals));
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
	rvalue(p, out);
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
	if (ok)
		rvalue(p, &x);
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
	if (ok)
		rvalue(p, &y);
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
	} else if (type_is_record(&p->types, x.type) && type_unqualified(&p->types, x.type) == type_unqualified(&p->types, y.type)) {
		t = type_unqualified(&p->types, x.type);
	} else if (type_is_pointer(&p->types, x.type) || type_is_pointer(&p->types, y.type)) {
		t = conditional_pointer_type(p, x, y);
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
	struct types *ts = &p->types;
	if (!parse_conditional(p, out))
		return false;

	struct token op_tok = p->tok;
	enum token_type op = compound_operator(op_tok.type);
	if (op_tok.type != TOKEN_EQ && op == TOKEN_ERROR)
		return true; /* not an assignment: the (possibly lvalue) expression itself */

	struct target t;
	if (!require_modifiable(p, *out, &t)) {
		discard(p, *out);
		parser_sync(p);
		return false;
	}
	advance(p);

	struct value lhs = *out, rhs;
	pin(p, t.addr);
	if (t.var >= 0)
		pin(p, lhs.node); /* the old value is needed after parsing the rhs */
	bool ok = parse_assignment(p, &rhs);
	if (ok)
		rvalue(p, &rhs);
	if (t.var >= 0)
		unpin(p, lhs.node);
	if (!ok) {
		unpin(p, t.addr);
		return false;
	}

	if (op != TOKEN_ERROR) {
		/* E1 op= E2 is E1 = E1 op E2, with E1 evaluated once. */
		pin(p, rhs.node);
		struct value cur = target_value(p, lhs);
		unpin(p, rhs.node);
		if (type_is_pointer(ts, t.type) && (op == TOKEN_PLUS || op == TOKEN_MINUS) && type_is_integer(ts, rhs.type)) {
			cur = pointer_add(p, cur, rhs, op == TOKEN_MINUS, op_tok);
		} else {
			combine(p, op, &cur, rhs, op_tok);
			if (!convert_implicit(p, &cur, t.type, CONV_ASSIGN)) {
				discard(p, cur);
				unpin(p, t.addr);
				return false;
			}
		}
		rhs = cur;
	} else if (!convert_implicit(p, &rhs, t.type, CONV_ASSIGN)) {
		discard(p, rhs);
		unpin(p, t.addr);
		return false;
	}

	pin(p, rhs.node);
	assign_to(p, &t, rhs);
	unpin(p, rhs.node);
	unpin(p, t.addr);
	*out = rhs;
	out->type = t.type;
	out->var = 0;
	out->addr = IR_NONE;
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
		rvalue(p, out);
		u8 effect = out->flags & V_EFFECT;
		u32 begin = out->begin;
		discard(p, *out);
		if (!parse_assignment(p, out))
			return false;
		rvalue(p, out);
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
	rvalue(p, out);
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
	ir_ref mem_phi;  /* header Phi of the memory state */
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
	{
		ir_ref vals[2] = { p->mem, IR_NONE };
		l->mem_phi = ir_phi(&p->ir, l->node, IR_MEM, 2, vals);
		set_mem(p, l->mem_phi);
		pin(p, l->mem_phi);
	}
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
	ir_set_input(&p->ir, l->mem_phi, 2, back ? p->mem : l->mem_phi);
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
	if (l->mem_phi) {
		unpin(p, l->mem_phi);
		if (ir_node(&p->ir, l->mem_phi)->op == NODE_PHI && ir_in(&p->ir, l->mem_phi, 0) == l->node)
			ir_phi_simplify(&p->ir, l->mem_phi);
	}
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
	rvalue(p, &c);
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
			rvalue(p, &v);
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
			rvalue(p, &v);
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
		ir_return(&p->ir, p->ctrl, p->mem, value);
		p->nreturns += 1;
	} else if (value) {
		ir_kill_if_unused(&p->ir, value);
	}
	p->ctrl = IR_NONE;
}

static void parse_return(struct parser *p, struct token kw)
{
	struct types *ts = &p->types;
	struct value v;
	bool void_fn = type_is_void(ts, p->ret_type);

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
	rvalue(p, &v);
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
	if (type_is_record(ts, p->ret_type)) {
		/* Struct results go to the caller's object; its address is returned. */
		store_to(p, p->sret, p->ret_type, v);
		discard(p, v);
		emit_return(p, p->sret);
		return;
	}
	if (type_is_pointer(ts, p->ret_type) && !is_imm(v)) {
		i32 slot = ir_slot_of(&p->ir, v.node);
		if (slot >= 0 && (u32)slot < p->capslotnames && p->slot_names[slot].length)
			warning_at(p, v.begin, v.end - v.begin, "address of stack memory associated with local variable '%.*s' returned",
				   TOK(p, p->slot_names[slot]));
		ir_escape(&p->ir, v.node);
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
	rvalue(p, &v); /* `x;` reads x (it matters for volatile objects) */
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

/* ---------------------------------------------------------------- */
/* Declarators                                                      */
/* ---------------------------------------------------------------- */

struct param {
	struct token name; /* length 0 if unnamed */
	type_id type;      /* adjusted (arrays and functions become pointers) */
};

struct declarator {
	struct token name;    /* length 0 if abstract */
	type_id type;
	bool is_function;     /* the name itself is declared with a parameter list... */
	struct param *params; /* ...these are its parameters (owned, xmalloc) */
	u32 nparams;
	bool variadic, prototyped;
	bool error;
};

enum name_mode { NAME_REQUIRED, NAME_OPTIONAL, NAME_FORBIDDEN };

static type_id parse_declarator_rec(struct parser *p, type_id base, struct declarator *d, enum name_mode mode);
static bool parse_params(struct parser *p, struct declarator *d, struct token open);

/* Parameter types: arrays and functions are adjusted to pointers (C11 6.7.6.3p7-8). */
static type_id adjust_param(struct parser *p, type_id t)
{
	struct types *ts = &p->types;
	if (type_is_array(ts, t))
		return type_qualified(ts, type_pointer(ts, type_base(ts, t)), type_get(ts, t)->quals);
	if (type_kind(ts, t) == TY_FUNCTION)
		return type_pointer(ts, t);
	return t;
}

/* After `(`: a nested declarator `(*p)`, or a parameter list `(int)`? */
static bool nested_declarator(struct parser *p, enum name_mode mode)
{
	struct lex_state s = save_lex(p);
	advance(p);
	bool nested;
	switch (p->tok.type) {
	case TOKEN_STAR:
	case TOKEN_LPAREN:
		nested = true;
		break;
	case TOKEN_IDENTIFIER:
		nested = mode != NAME_FORBIDDEN && !is_typedef_name(p, p->tok);
		break;
	default:
		nested = false;
	}
	restore_lex(p, s);
	return nested;
}

/* Array and function suffixes, applied right to left: `a[2][3]` is an array of 2 arrays of 3. */
static type_id parse_suffixes(struct parser *p, type_id base, struct declarator *d, bool record)
{
	struct types *ts = &p->types;
	char a[128];

	if (match_peek(p, TOKEN_LSQUARE)) {
		struct token open = p->tok;
		advance(p);
		u32 count = 0;
		bool complete = false;
		while (match(p, TOKEN_STATIC) || match(p, TOKEN_CONST) || match(p, TOKEN_VOLATILE) || match(p, TOKEN_RESTRICT))
			;
		if (!match_peek(p, TOKEN_RSQUARE)) {
			struct value v;
			if (!parse_conditional(p, &v)) {
				d->error = true;
				return base;
			}
			rvalue(p, &v);
			if (!type_is_integer(ts, v.type)) {
				error_value(p, v, "size of array has non-integer type '%s'", tname(p, v.type, a));
				d->error = true;
			} else if (!(v.flags & V_ICE) || !is_imm(v)) {
				error_value(p, v, "variable length arrays are not supported yet");
				d->error = true;
			} else if (type_is_signed(ts, v.type) && v.imm < 0) {
				error_value(p, v, "array has negative size");
				d->error = true;
			} else if ((u64)v.imm > UINT32_MAX) {
				error_value(p, v, "array is too large");
				d->error = true;
			} else {
				count = (u32)v.imm;
				complete = true;
			}
			discard(p, v);
		}
		if (!expect_closing(p, TOKEN_RSQUARE, "']'", open)) {
			d->error = true;
			return base;
		}
		type_id elem = parse_suffixes(p, base, d, false);
		if (type_kind(ts, elem) == TY_FUNCTION) {
			error_tok(p, d->name.length ? d->name : open, "'%.*s' declared as array of functions",
				  TOK(p, d->name));
			d->error = true;
			return elem;
		}
		if (!type_is_complete(ts, elem)) {
			error_tok(p, open, "array has incomplete element type '%s'", tname(p, elem, a));
			d->error = true;
			return elem;
		}
		if (complete && (u64)count * type_get(ts, elem)->size > UINT32_MAX) {
			error_tok(p, open, "array is too large");
			d->error = true;
			return elem;
		}
		return type_array(ts, elem, count, complete);
	}

	if (match_peek(p, TOKEN_LPAREN)) {
		struct token open = p->tok;
		advance(p);
		struct declarator fd;
		memset(&fd, 0, sizeof(fd));
		if (!parse_params(p, &fd, open)) {
			free(fd.params);
			d->error = true;
			return base;
		}
		type_id ret = parse_suffixes(p, base, d, false);
		if (type_kind(ts, ret) == TY_FUNCTION || type_kind(ts, ret) == TY_ARRAY) {
			error_tok(p, open, "function cannot return %s type '%s'",
				  type_kind(ts, ret) == TY_FUNCTION ? "function" : "array", tname(p, ret, a));
			d->error = true;
			ret = TY_INT;
		}
		type_id pt[64];
		type_id *pts = fd.nparams <= 64 ? pt : xmalloc(fd.nparams * sizeof(*pts));
		for (u32 i = 0; i < fd.nparams; i++)
			pts[i] = type_unqualified(ts, fd.params[i].type);
		type_id ft = type_function(ts, type_unqualified(ts, ret), fd.nparams, pts,
					   (u8)((fd.variadic ? TF_VARIADIC : 0) | (fd.prototyped ? TF_PROTOTYPED : 0)));
		if (pts != pt)
			free(pts);
		if (record && !d->is_function) {
			d->is_function = true;
			d->params = fd.params;
			d->nparams = fd.nparams;
			d->variadic = fd.variadic;
			d->prototyped = fd.prototyped;
		} else {
			free(fd.params);
		}
		return ft;
	}
	return base;
}

/* `* const p`, `(*f)(int)`, `a[3]`, ... around `base` (C11 6.7.6). */
static type_id parse_declarator_rec(struct parser *p, type_id base, struct declarator *d, enum name_mode mode)
{
	struct types *ts = &p->types;

	while (match(p, TOKEN_STAR)) {
		u8 q = 0;
		for (;;) {
			if (match(p, TOKEN_CONST))
				q |= Q_CONST;
			else if (match(p, TOKEN_VOLATILE))
				q |= Q_VOLATILE;
			else if (match(p, TOKEN_RESTRICT))
				q |= Q_RESTRICT;
			else
				break;
		}
		base = type_qualified(ts, type_pointer(ts, base), q);
	}

	if (match_peek(p, TOKEN_LPAREN) && nested_declarator(p, mode)) {
		/* The suffixes after the parentheses apply first: skip the group, parse
		 * them, then come back for the inner declarator. */
		struct token open = p->tok;
		struct lex_state inner = save_lex(p);
		skip_group(p);
		base = parse_suffixes(p, base, d, false);
		struct lex_state after = save_lex(p);
		restore_lex(p, inner);
		advance(p);
		base = parse_declarator_rec(p, base, d, mode);
		if (!d->error && !match(p, TOKEN_RPAREN)) {
			error_tok(p, p->tok, "expected ')'");
			note_at(p, open.offset, 1, "to match this '('");
			d->error = true;
		}
		restore_lex(p, after);
		return base;
	}

	if (match_peek(p, TOKEN_IDENTIFIER) && mode != NAME_FORBIDDEN) {
		d->name = p->tok;
		advance(p);
		return parse_suffixes(p, base, d, true);
	}
	if (mode == NAME_REQUIRED) {
		error_expected(p, "identifier");
		d->error = true;
		return base;
	}
	return parse_suffixes(p, base, d, false);
}

static bool parse_declarator(struct parser *p, const struct declspec *ds, struct declarator *d, enum name_mode mode);

static bool parse_declarator_for_member(struct parser *p, type_id base, struct token *name, type_id *out)
{
	struct declspec ds = { .type = base };
	struct declarator d;
	if (!parse_declarator(p, &ds, &d, NAME_REQUIRED))
		return false;
	free(d.params);
	*name = d.name;
	*out = d.type;
	return true;
}

static bool parse_declarator(struct parser *p, const struct declspec *ds, struct declarator *d, enum name_mode mode)
{
	memset(d, 0, sizeof(*d));
	d->type = parse_declarator_rec(p, ds->type, d, mode);
	if (d->error) {
		free(d->params);
		d->params = NULL;
		return false;
	}
	return true;
}

/* A type name for casts, sizeof, _Alignof: specifiers and an abstract declarator. */
static bool parse_type_name(struct parser *p, type_id *out)
{
	struct declspec ds;
	if (!parse_declspec(p, &ds, false)) {
		error_expected(p, "type name");
		return false;
	}
	struct declarator d;
	if (!parse_declarator(p, &ds, &d, NAME_FORBIDDEN))
		return false;
	free(d.params);
	*out = d.type;
	return true;
}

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
		struct declarator pd;
		if (!parse_declarator(p, &ds, &pd, NAME_OPTIONAL))
			return false;
		free(pd.params);
		if (type_is_void(&p->types, pd.type)) {
			error_at(p, at.offset, prev_end(p) - at.offset, "'void' must be the first and only parameter if specified");
			return false;
		}
		if (d->nparams == cap) {
			cap *= 2;
			d->params = xrealloc(d->params, cap * sizeof(*d->params));
		}
		d->params[d->nparams++] = (struct param) { pd.name, adjust_param(p, pd.type) };
		if (!match(p, TOKEN_COMMA))
			break;
	}
	return expect_closing(p, TOKEN_RPAREN, "')'", open);
}

/* ---------------------------------------------------------------- */
/* Functions                                                        */
/* ---------------------------------------------------------------- */

/* The entity of the same name at file scope, if any (for linkage). */
static i32 file_scope_entity(struct parser *p, struct token name)
{
	for (i32 e = lookup(p, name); e >= 0; e = p->ents[e].prev)
		if (p->ents[e].depth == 0)
			return e;
	return -1;
}

/* Declare (or redeclare) a function; returns its entity or -1. */
static i32 declare_function(struct parser *p, struct declarator *d, bool definition, bool is_static)
{
	i32 prev = lookup(p, d->name);
	i32 linked = prev >= 0 && p->ents[prev].kind == ENT_FUNCTION ? prev : file_scope_entity(p, d->name);
	char a[128], b[128];

	if (linked >= 0 && p->ents[linked].kind == ENT_FUNCTION) {
		struct entity *e = &p->ents[linked];
		if (!type_compatible(&p->types, e->type, d->type)) {
			error_tok(p, d->name, "conflicting types for '%.*s'", TOK(p, d->name));
			note_at(p, e->decl_offset, e->decl_length, "previous declaration is here (type '%s', now '%s')",
				tname(p, e->type, a), tname(p, d->type, b));
			return -1;
		}
		struct global *g = &p->globals[e->global];
		if (definition && g->defined) {
			error_tok(p, d->name, "redefinition of '%.*s'", TOK(p, d->name));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			return -1;
		}
		/* Keep the prototype if this declaration has none. */
		if (type_get(&p->types, d->type)->flags & TF_PROTOTYPED)
			e->type = g->type = d->type;
		if (definition) {
			g->defined = true;
			e->decl_offset = d->name.offset;
		}
		if (e->depth == p->scope_depth)
			return linked;
		i32 idx = declare(p, d->name, ENT_FUNCTION, e->type);
		if (idx >= 0)
			p->ents[idx].global = p->ents[linked].global;
		return idx;
	}

	i32 idx = declare(p, d->name, ENT_FUNCTION, d->type);
	if (idx < 0)
		return -1;
	u32 g = new_global(p, p->lex.source + d->name.offset, d->name.length, d->type, d->name.offset, d->name.length);
	p->globals[g].is_function = true;
	p->globals[g].is_static = is_static;
	p->globals[g].defined = definition;
	p->ents[idx].global = (i32)g;
	return idx;
}

static void mark_address_taken(struct parser *p, u32 sym)
{
	if (sym >= p->addr_taken_cap) {
		u32 cap = p->addr_taken_cap ? p->addr_taken_cap : 256;
		while (cap <= sym)
			cap *= 2;
		p->addr_taken = xrealloc(p->addr_taken, cap);
		memset(p->addr_taken + p->addr_taken_cap, 0, cap - p->addr_taken_cap);
		p->addr_taken_cap = cap;
	}
	if (!p->addr_taken[sym]) {
		p->addr_taken[sym] = 1;
		if (p->ntaken == p->captaken) {
			p->captaken = p->captaken ? p->captaken * 2 : 16;
			p->taken = xrealloc(p->taken, p->captaken * sizeof(*p->taken));
		}
		p->taken[p->ntaken++] = sym;
	}
}

static bool address_taken(struct parser *p, u32 sym)
{
	return sym < p->addr_taken_cap && p->addr_taken[sym];
}

/*
 * Before parsing a function body, find the names whose address is
 * taken (`&name`, `&(name)`): only those variables (and aggregates) live
 * in memory; all others stay values in the graph. Over-approximates
 * (by name, regardless of scope), which is safe.
 */
static void scan_address_taken(struct parser *p)
{
	/*
	 * A character scan, much cheaper than lexing the body twice: skip
	 * comments and literals, track braces, and decide unary vs. binary `&`
	 * from the previous significant character. Ambiguous cases count as
	 * unary, which only over-approximates.
	 */
	const char *src = p->lex.source;
	u32 i = p->tok.offset, size = p->lex.size, depth = 1;
	char prev = '{';

	while (i < size) {
		char c = src[i];
		if (c == '/' && src[i + 1] == '/') {
			while (i < size && src[i] != '\n')
				i++;
			continue;
		}
		if (c == '/' && src[i + 1] == '*') {
			i += 2;
			while (i < size && !(src[i] == '*' && src[i + 1] == '/'))
				i++;
			i += 2;
			continue;
		}
		if (c == '"' || c == '\'') {
			for (i++; i < size && src[i] != c && src[i] != '\n'; i++)
				if (src[i] == '\\')
					i++;
			i++;
			prev = c;
			continue;
		}
		if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
			i++;
			continue;
		}
		if (c == '{')
			depth++;
		if (c == '}' && --depth == 0)
			return;
		if (c == '&' && src[i + 1] != '&' && src[i + 1] != '=') {
			bool binary = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') || (prev >= '0' && prev <= '9')
				|| prev == '_' || prev == ')' || prev == ']' || prev == '"' || prev == '\'';
			i++;
			if (!binary) {
				while (i < size && (src[i] == '(' || src[i] == ' ' || src[i] == '\t' || src[i] == '\n'))
					i++;
				u32 start = i;
				while (i < size && ((src[i] >= 'a' && src[i] <= 'z') || (src[i] >= 'A' && src[i] <= 'Z')
						|| (src[i] >= '0' && src[i] <= '9') || src[i] == '_'))
					i++;
				if (i > start && !(src[start] >= '0' && src[start] <= '9'))
					mark_address_taken(p, symbols_intern(&p->syms, start, i - start));
			}
			prev = '&';
			continue;
		}
		if (c == '&' && src[i + 1] == '&') {
			i += 2;
			prev = '&';
			continue;
		}
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
			/* A word: after a keyword like `return`, an `&` is unary. */
			u32 start = i;
			while (i < size && ((src[i] >= 'a' && src[i] <= 'z') || (src[i] >= 'A' && src[i] <= 'Z')
					|| (src[i] >= '0' && src[i] <= '9') || src[i] == '_'))
				i++;
			static const char *const unary_before[] = { "return", "sizeof", "case", "else", "do", "_Alignof" };
			u32 len = i - start;
			prev = 'a';
			if (len >= 2 && len <= 8 && strchr("rsced_", src[start])) {
				for (u32 k = 0; k < sizeof(unary_before) / sizeof(*unary_before); k++)
					if (strlen(unary_before[k]) == len && !memcmp(src + start, unary_before[k], len))
						prev = '(';
			}
			continue;
		}
		prev = c;
		i++;
	}
}

static void clear_address_taken(struct parser *p)
{
	for (u32 i = 0; i < p->ntaken; i++)
		p->addr_taken[p->taken[i]] = 0;
	p->ntaken = 0;
}

/* Must a variable of type `t` named `sym` live in memory? */
static bool needs_memory(struct parser *p, type_id t, u32 sym)
{
	struct types *ts = &p->types;
	return address_taken(p, sym) || type_is_array(ts, t) || type_is_record(ts, t) || is_volatile_type(p, t);
}

/* A stack slot for a local variable (remembered for diagnostics). */
static ir_ref local_slot(struct parser *p, type_id t, struct token name)
{
	const struct type *ty = type_get(&p->types, t);
	ir_ref slot = ir_slot(&p->ir, ty->size ? ty->size : 1, ty->align);
	u32 index = (u32)ir_node(&p->ir, slot)->u.value;
	if (index >= p->capslotnames) {
		p->capslotnames = p->capslotnames ? p->capslotnames * 2 : 16;
		while (p->capslotnames <= index)
			p->capslotnames *= 2;
		p->slot_names = xrealloc(p->slot_names, p->capslotnames * sizeof(*p->slot_names));
	}
	p->slot_names[index] = name;
	return slot;
}

static void parse_function_body(struct parser *p, struct declarator *d, struct token open)
{
	struct ir *ir = &p->ir;
	struct types *ts = &p->types;
	u32 errors_before = p->d->errors;
	char a[128];

	ir_reset(ir);
	p->ctrl = ir_start(ir);
	p->mem = IR_NONE;
	set_mem(p, ir_initial_memory(ir));
	p->fn_type = d->type;
	p->ret_type = type_get(ts, d->type)->base;
	p->fn_name = d->name;
	p->nreturns = 0;
	p->cf_depth = 0;
	p->jumps = NULL;
	p->sret = IR_NONE;

	if (d->variadic)
		error_tok(p, d->name, "variadic function definitions are not supported yet");
	if (type_is_record(ts, p->ret_type) && !type_is_complete(ts, p->ret_type))
		error_tok(p, d->name, "incomplete result type '%s' in function definition", tname(p, p->ret_type, a));

	scan_address_taken(p);

	/* Parameters share the scope of the function's outermost block. */
	p->fn_base = p->nents;
	scope_push(p);
	u32 index = 0;
	if (type_is_record(ts, p->ret_type))
		p->sret = ir_param(ir, IR_I64, index++); /* hidden: where to put the result */
	pin(p, p->sret);
	for (u32 i = 0; i < d->nparams; i++, index++) {
		struct param *pm = &d->params[i];
		if (type_is_record(ts, pm->type) && !type_is_complete(ts, pm->type)) {
			error_tok(p, pm->name.length ? pm->name : d->name, "variable has incomplete type '%s'",
				  tname(p, pm->type, a));
			continue;
		}
		if (!pm->name.length)
			continue; /* unnamed parameters are allowed since C23 */
		i32 idx = declare(p, pm->name, ENT_VAR, pm->type);
		if (idx < 0)
			continue;
		struct entity *e = &p->ents[idx];
		e->is_param = true;
		e->init = true;
		u32 sym = e->symbol;
		if (type_is_record(ts, pm->type)) {
			/* Structs are passed as the address of the caller's copy. */
			e->in_memory = true;
			e->addr = ir_param(ir, IR_I64, index);
			pin(p, e->addr);
		} else if (needs_memory(p, pm->type, sym)) {
			ir_ref value = ir_param(ir, irt(p, pm->type), index);
			e = &p->ents[idx];
			e->in_memory = true;
			e->addr = local_slot(p, pm->type, pm->name);
			pin(p, e->addr);
			store_to(p, e->addr, pm->type, (struct value) { .node = value, .type = pm->type });
		} else {
			bind(p, (u32)idx, ir_param(ir, irt(p, pm->type), index), 0, true);
		}
	}

	parse_compound(p, open, false);

	if (live(p->ctrl)) {
		/* Control reaches the closing brace. */
		if (type_is_void(ts, p->ret_type))
			ir_return(ir, p->ctrl, p->mem, IR_NONE);
		else if (d->name.length == 4 && memcmp(p->lex.source + d->name.offset, "main", 4) == 0)
			ir_return(ir, p->ctrl, p->mem, ir_const(ir, irt(p, p->ret_type), 0)); /* C11 5.1.2.2.3 */
		else
			warning_at(p, p->prev.offset, 1, p->nreturns
				   ? "non-void function does not return a value in all control paths"
				   : "non-void function does not return a value");
	}
	scope_pop(p);
	unpin(p, p->sret);
	set_mem(p, IR_NONE);
	p->fn_base = p->nents;
	clear_address_taken(p);
	ir_prune_unreachable(ir);
	ir_simplify_control(ir);
	ir_optimize_memory(ir);

	if (p->d->errors == errors_before && p->d->errors == 0)
		p->emit(p->emit_ctx, ir, p->lex.source + d->name.offset, d->name.length);
}

/* ---------------------------------------------------------------- */
/* Initializers                                                     */
/* ---------------------------------------------------------------- */

/* One scalar (or string, or struct copy) stored at `offset` in the object. */
struct init_item {
	u32 offset;
	type_id type;     /* of the initialized subobject */
	struct value v;   /* converted value; strings: the string lvalue; structs: the source address */
	u32 length;       /* strings: bytes to copy */
};

struct init_list {
	struct init_item *v;
	u32 n, cap;
	bool is_static;
	struct value pending; /* an expression parsed ahead (brace elision), used by the next leaf */
	bool has_pending;
};

static void init_add(struct parser *p, struct init_list *l, struct init_item it)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 16;
		l->v = xrealloc(l->v, l->cap * sizeof(*l->v));
	}
	pin(p, it.v.node);
	pin(p, it.v.addr);
	l->v[l->n++] = it;
}

static void init_release(struct parser *p, struct init_list *l)
{
	for (u32 i = 0; i < l->n; i++) {
		unpin(p, l->v[i].v.node);
		unpin(p, l->v[i].v.addr);
		discard(p, l->v[i].v);
	}
	free(l->v);
	l->v = NULL;
	l->n = 0;
}

static bool is_char_array(struct parser *p, type_id t)
{
	struct types *ts = &p->types;
	if (!type_is_array(ts, t))
		return false;
	enum type_kind k = type_kind(ts, type_unqualified(ts, type_base(ts, t)));
	return k == TY_CHAR || k == TY_SCHAR || k == TY_UCHAR;
}

static bool init_braced(struct parser *p, type_id *t, u32 offset, struct init_list *l);
static bool init_fill(struct parser *p, type_id *t, u32 offset, struct init_list *l, bool braced);

/* The next initializer expression (or the one parsed ahead). */
static bool next_init_expr(struct parser *p, struct init_list *l, struct value *v)
{
	if (l->has_pending) {
		*v = l->pending;
		l->has_pending = false;
		return true;
	}
	return parse_assignment(p, v);
}

/* A single expression initializing a subobject of type *t. */
static bool init_expr(struct parser *p, type_id *t, u32 offset, struct init_list *l)
{
	struct types *ts = &p->types;
	struct value v;
	char a[128], b[128];

	if (!next_init_expr(p, l, &v))
		return false;

	if (is_char_array(p, *t) && (v.flags & V_STRING)) {
		u32 length = type_get(ts, v.type)->count; /* including the NUL */
		if (!type_is_complete(ts, *t))
			*t = type_array(ts, type_base(ts, *t), length, true);
		u32 size = type_get(ts, *t)->count;
		if (length > size + 1)
			warning_at(p, v.begin, v.end - v.begin, "initializer-string for char array is too long");
		init_add(p, l, (struct init_item) { offset, *t, v, length < size ? length : size });
		return true;
	}
	if (type_is_array(ts, *t)) {
		error_value(p, v, "array initializer must be an initializer list%s",
			    is_char_array(p, *t) ? " or string literal" : "");
		discard(p, v);
		return true;
	}
	rvalue(p, &v);
	if (type_is_record(ts, *t)) {
		if (type_unqualified(ts, v.type) != type_unqualified(ts, *t)) {
			error_value(p, v, "initializing '%s' with an expression of incompatible type '%s'",
				    tname(p, *t, a), tname(p, v.type, b));
			discard(p, v);
			return true;
		}
		init_add(p, l, (struct init_item) { offset, *t, v, 0 });
		return true;
	}
	if (!convert_implicit(p, &v, *t, CONV_INIT)) {
		discard(p, v);
		return true;
	}
	init_add(p, l, (struct init_item) { offset, *t, v, 0 });
	return true;
}

/* A subobject inside a braced list: braced itself, or brace-elided (C11 6.7.9p20). */
static bool init_sub(struct parser *p, type_id t, u32 offset, struct init_list *l)
{
	struct types *ts = &p->types;
	if (!l->has_pending && match_peek(p, TOKEN_LCURLY))
		return init_braced(p, &t, offset, l);
	if (!type_is_array(ts, t) && !type_is_record(ts, t))
		return init_expr(p, &t, offset, l);

	/* An aggregate without braces: a string or a struct value initializes it
	 * whole; anything else starts the initializers of its first member. */
	if (!l->has_pending) {
		if (is_char_array(p, t) && match_peek(p, TOKEN_STRING))
			return init_expr(p, &t, offset, l);
		struct value v;
		if (!parse_assignment(p, &v))
			return false;
		l->pending = v;
		l->has_pending = true;
	}
	struct value *v = &l->pending;
	if ((is_char_array(p, t) && (v->flags & V_STRING))
			|| (type_is_record(ts, t) && type_unqualified(ts, v->type) == type_unqualified(ts, t)))
		return init_expr(p, &t, offset, l);
	return init_fill(p, &t, offset, l, false);
}

/* Skip the rest of a list after excess elements (still checking them). */
static void skip_excess(struct parser *p, struct init_list *l)
{
	while (!match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END)) {
		struct value v;
		if (l->has_pending) {
			discard(p, l->pending);
			l->has_pending = false;
		} else if (match_peek(p, TOKEN_LCURLY)) {
			skip_group(p);
		} else if (parse_assignment(p, &v)) {
			discard(p, v);
		} else {
			return;
		}
		if (!match(p, TOKEN_COMMA))
			return;
	}
}

/*
 * Designators `.member` / `[index]` select a subobject; a chain descends
 * (`.a.b[2] = 1`). Returns false after an error.
 */
static bool init_designated(struct parser *p, type_id t, u32 offset, struct init_list *l)
{
	struct types *ts = &p->types;
	char a[128];

	if (match_peek(p, TOKEN_EQ)) {
		advance(p);
		return init_sub(p, t, offset, l);
	}
	if (match(p, TOKEN_LSQUARE)) {
		struct token open = p->prev;
		struct value v;
		if (!parse_ice(p, &v, "array designator value"))
			return false;
		if (!expect_closing(p, TOKEN_RSQUARE, "']'", open))
			return false;
		if (!type_is_array(ts, t)) {
			error_value(p, v, "array designator cannot initialize non-array type '%s'", tname(p, t, a));
			return false;
		}
		const struct type *at = type_get(ts, t);
		if (v.imm < 0 || ((at->flags & TF_COMPLETE) && (u64)v.imm >= at->count)) {
			error_value(p, v, "array designator index (%" PRId64 ") exceeds array bounds (%u)", v.imm, at->count);
			return false;
		}
		type_id e = type_base(ts, t);
		return init_designated(p, e, offset + (u32)v.imm * type_get(ts, e)->size, l);
	}
	if (match(p, TOKEN_DOT)) {
		if (!match_peek(p, TOKEN_IDENTIFIER)) {
			error_expected(p, "a field designator, such as '.field = 4'");
			return false;
		}
		struct token name = p->tok;
		advance(p);
		if (!type_is_record(ts, t)) {
			error_tok(p, name, "field designator cannot initialize a non-struct, non-union type '%s'", tname(p, t, a));
			return false;
		}
		u32 off;
		const struct member *m = type_member(ts, t, symbols_intern(&p->syms, name.offset, name.length), &off);
		if (!m) {
			error_tok(p, name, "field designator '%.*s' does not refer to any field in type '%s'", TOK(p, name),
				  tname(p, t, a));
			return false;
		}
		return init_designated(p, m->type, offset + off, l);
	}
	error_expected(p, "'=' after designator");
	return false;
}

/* The member (or element) index that a top-level designator selects, for continuing positionally. */
static i64 designator_position(struct parser *p, type_id t)
{
	struct types *ts = &p->types;
	struct lex_state s = save_lex(p);
	i64 pos = -1;
	if (match(p, TOKEN_LSQUARE)) {
		struct value v;
		if (parse_ice(p, &v, "array designator value"))
			pos = v.imm;
	} else if (match(p, TOKEN_DOT) && match_peek(p, TOKEN_IDENTIFIER) && type_is_record(ts, t)) {
		u32 sym = symbols_intern(&p->syms, p->tok.offset, p->tok.length);
		const struct type *rt = type_get(ts, type_unqualified(ts, t));
		for (u32 i = 0; i < rt->nmembers; i++)
			if (ts->members[rt->members + i].symbol == sym)
				pos = i;
	}
	restore_lex(p, s);
	return pos;
}

/* The members/elements of an aggregate from a list (braced, or the rest of the enclosing one). */
static bool init_fill(struct parser *p, type_id *tp, u32 offset, struct init_list *l, bool braced)
{
	struct types *ts = &p->types;
	type_id t = *tp;
	bool is_array = type_is_array(ts, t);
	const struct type *ty = type_get(ts, type_unqualified(ts, t));
	bool complete = ty->flags & TF_COMPLETE;
	u32 capacity = is_array ? (complete ? ty->count : UINT32_MAX) : (ty->kind == TY_UNION ? 1 : ty->nmembers);
	u32 index = 0, max = 0;

	for (;;) {
		if (!l->has_pending && (match_peek(p, TOKEN_RCURLY) || match_peek(p, TOKEN_END)))
			break;
		if (!l->has_pending && (match_peek(p, TOKEN_LSQUARE) || match_peek(p, TOKEN_DOT))) {
			if (!braced)
				break; /* a designator belongs to the enclosing braced list */
			i64 pos = designator_position(p, t);
			if (!init_designated(p, t, offset, l))
				return false;
			index = pos >= 0 ? (u32)pos + 1 : index;
			if (ty->kind == TY_UNION)
				index = capacity;
		} else {
			if (index >= capacity) {
				if (!braced)
					break;
				warning_at(p, p->tok.offset, p->tok.length, "excess elements in %s initializer",
					   is_array ? "array" : ty->kind == TY_UNION ? "union" : "struct");
				skip_excess(p, l);
				break;
			}
			type_id sub;
			u32 off;
			if (is_array) {
				sub = type_base(ts, t);
				off = offset + index * type_get(ts, sub)->size;
			} else {
				const struct member *m = &ts->members[ty->members + index];
				sub = type_qualified(ts, m->type, type_get(ts, t)->quals);
				off = offset + m->offset;
			}
			if (!init_sub(p, sub, off, l))
				return false;
			index += 1;
		}
		if (index > max)
			max = index;
		if (!braced && index >= capacity)
			break;
		if (!match(p, TOKEN_COMMA))
			break;
	}
	if (is_array && !complete)
		*tp = type_array(ts, type_base(ts, t), max, true);
	return true;
}

static bool init_braced(struct parser *p, type_id *t, u32 offset, struct init_list *l)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	advance(p);

	if (!type_is_array(ts, *t) && !type_is_record(ts, *t)) {
		/* A scalar in braces: `int x = { 1 };` (`{}` is zero since C23). */
		if (!match_peek(p, TOKEN_RCURLY)) {
			if (match_peek(p, TOKEN_LCURLY))
				warning_at(p, p->tok.offset, 1, "too many braces around scalar initializer");
			if (!init_sub(p, *t, offset, l))
				return false;
			if (match(p, TOKEN_COMMA) && !match_peek(p, TOKEN_RCURLY)) {
				warning_at(p, p->tok.offset, p->tok.length, "excess elements in scalar initializer");
				skip_excess(p, l);
			}
		} else {
			init_add(p, l, (struct init_item) { offset, *t, imm_value(type_unqualified(ts, *t), 0, open.offset, open.offset, V_ICE), 0 });
		}
		return expect_closing(p, TOKEN_RCURLY, "'}'", open);
	}
	if (!init_fill(p, t, offset, l, true))
		return false;
	return expect_closing(p, TOKEN_RCURLY, "'}'", open);
}

/* `= initializer` for an object of type *t (an incomplete array gets completed). */
static bool parse_initializer(struct parser *p, type_id *t, struct init_list *l)
{
	l->has_pending = false;
	if (match_peek(p, TOKEN_LCURLY))
		return init_braced(p, t, 0, l);
	return init_expr(p, t, 0, l);
}

/* Is `r` an address constant: a global (plus a constant offset)? */
static bool address_constant(struct parser *p, ir_ref r, u32 *global, i64 *offset)
{
	*offset = 0;
	while (ir_node(&p->ir, r)->op == NODE_ADD && ir_is_const(&p->ir, ir_in(&p->ir, r, 1))) {
		*offset += ir_node(&p->ir, ir_in(&p->ir, r, 1))->u.value;
		r = ir_in(&p->ir, r, 0);
	}
	if (ir_node(&p->ir, r)->op != NODE_GLOBAL)
		return false;
	*global = (u32)ir_node(&p->ir, r)->u.value;
	return true;
}

/* Static initializers become bytes and relocations; they must be constant. */
static void emit_static_init(struct parser *p, u32 g, struct init_list *l)
{
	struct types *ts = &p->types;
	global_ensure_data(p, g);
	for (u32 i = 0; i < l->n; i++) {
		struct init_item *it = &l->v[i];
		u8 *data = p->globals[g].data + it->offset;
		if (it->length) {
			u32 sg, dummy;
			i64 off;
			(void)dummy;
			if (address_constant(p, it->v.addr, &sg, &off))
				memcpy(data, p->globals[sg].data + off, it->length);
			continue;
		}
		if (type_is_record(ts, it->type)) {
			error_value(p, it->v, "initializer element is not a compile-time constant");
			continue;
		}
		u32 size = type_get(ts, it->type)->size;
		if (is_imm(it->v)) {
			i64 bits = it->v.imm;
			if (irt(p, it->type).kind == IRT_FLOAT && irt(p, it->type).bits == 32) {
				float f = (float)ir_bits_double(bits);
				u32 fb;
				memcpy(&fb, &f, 4);
				bits = fb;
			}
			for (u32 b = 0; b < size && b < 8; b++)
				data[b] = (u8)((u64)bits >> (8 * b)); /* little endian */
			continue;
		}
		u32 sym;
		i64 off;
		if (type_is_pointer(ts, it->type) && address_constant(p, it->v.node, &sym, &off)) {
			global_add_reloc(p, g, it->offset, sym, off);
			continue;
		}
		error_value(p, it->v, "initializer element is not a compile-time constant");
	}
}

/* Automatic aggregates: zero everything, then store the initialized parts. */
static void emit_local_init(struct parser *p, ir_ref base, type_id t, struct init_list *l)
{
	struct types *ts = &p->types;
	if (!live(p->ctrl))
		return;
	if (type_is_array(ts, t) || type_is_record(ts, t))
		set_mem(p, ir_clear(&p->ir, p->ctrl, p->mem, base, type_get(ts, t)->size));
	for (u32 i = 0; i < l->n; i++) {
		struct init_item *it = &l->v[i];
		ir_ref addr = offset_addr(p, base, it->offset);
		pin(p, addr);
		if (it->length)
			set_mem(p, ir_copy(&p->ir, p->ctrl, p->mem, addr, it->v.addr, it->length));
		else
			store_to(p, addr, it->type, it->v);
		unpin(p, addr);
	}
}

static void skip_initializer(struct parser *p)
{
	if (!match(p, TOKEN_EQ))
		return;
	struct init_list l = { 0 };
	type_id t = TY_INT;
	if (match_peek(p, TOKEN_LCURLY))
		skip_group(p);
	else
		parse_initializer(p, &t, &l);
	init_release(p, &l);
}

/* ---------------------------------------------------------------- */
/* Declarations                                                     */
/* ---------------------------------------------------------------- */

/* A variable with static storage: file scope, `static` or `extern` (C11 6.2.2, 6.9.2). */
static void declare_static_object(struct parser *p, struct declspec *ds, struct declarator *d, bool file_scope)
{
	struct types *ts = &p->types;
	char a[128], b[128];
	bool is_extern = ds->storage == SC_EXTERN;
	bool internal = ds->storage == SC_STATIC;
	i32 idx = -1;

	/* Redeclaration of a linked object (same scope, or a block-scope extern). */
	i32 prev = lookup(p, d->name);
	if (prev >= 0 && p->ents[prev].depth != p->scope_depth)
		prev = -1;
	if (prev < 0 && is_extern && !file_scope)
		prev = file_scope_entity(p, d->name);
	if (prev >= 0 && p->ents[prev].kind == ENT_VAR && p->ents[prev].global >= 0) {
		struct entity *e = &p->ents[prev];
		if (!type_compatible(ts, type_unqualified(ts, e->type), type_unqualified(ts, d->type))
				|| type_get(ts, e->type)->quals != type_get(ts, d->type)->quals) {
			error_tok(p, d->name, "redefinition of '%.*s' with a different type: '%s' vs '%s'", TOK(p, d->name),
				  tname(p, d->type, a), tname(p, e->type, b));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			skip_initializer(p);
			return;
		}
		if (!type_is_complete(ts, e->type) && type_is_complete(ts, d->type))
			e->type = p->globals[e->global].type = d->type; /* `int a[]; int a[3];` */
		idx = prev;
		if (e->depth != p->scope_depth) {
			i32 n = declare(p, d->name, ENT_VAR, e->type);
			if (n < 0)
				return;
			p->ents[n].in_memory = true;
			p->ents[n].global = e->global;
			p->ents[n].init = true;
			idx = n;
		}
	} else {
		idx = declare(p, d->name, ENT_VAR, d->type);
		if (idx < 0) {
			skip_initializer(p);
			return;
		}
		const char *name = p->lex.source + d->name.offset;
		u32 length = d->name.length;
		if (!file_scope && internal) {
			/* A static local: give it a unique name, `function.variable`. */
			char buf[256];
			int n = snprintf(buf, sizeof(buf), "%.*s.%.*s", TOK(p, p->fn_name), TOK(p, d->name));
			if (n < 0 || n >= (int)sizeof(buf))
				n = (int)sizeof(buf) - 1;
			name = keep_name(p, buf, (u32)n);
			length = (u32)n;
		}
		u32 g = new_global(p, name, length, d->type, d->name.offset, d->name.length);
		p->globals[g].is_static = internal;
		struct entity *e = &p->ents[idx];
		e->in_memory = true;
		e->global = (i32)g;
		e->init = true;
	}

	struct entity *e = &p->ents[idx];
	struct global *gl = &p->globals[e->global];
	if (!is_extern || match_peek(p, TOKEN_EQ))
		gl->defined = true;

	if (!match(p, TOKEN_EQ))
		return;
	if (is_extern && !file_scope) {
		error_tok(p, d->name, "declaration of block scope identifier with linkage cannot have an initializer");
		struct init_list l = { 0 };
		type_id t = d->type;
		parse_initializer(p, &t, &l);
		init_release(p, &l);
		return;
	}
	if (gl->initialized) {
		error_tok(p, d->name, "redefinition of '%.*s'", TOK(p, d->name));
		note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
		skip_initializer(p);
		return;
	}

	/* Constant expressions are evaluated with the IR: at file scope, use it as scratch. */
	ir_ref saved_ctrl = p->ctrl;
	if (file_scope) {
		ir_reset(&p->ir);
		p->ctrl = IR_NONE;
	}
	struct init_list l = { .is_static = true };
	type_id t = e->type;
	bool ok = parse_initializer(p, &t, &l);
	e = &p->ents[idx];
	gl = &p->globals[e->global];
	if (ok) {
		if (t != e->type)
			e->type = gl->type = t;
		gl->initialized = true;
		emit_static_init(p, (u32)e->global, &l);
	}
	init_release(p, &l);
	if (file_scope)
		p->ctrl = saved_ctrl;
}

/* A local variable with automatic storage. False after a syntax error (resynchronized). */
static bool declare_auto_object(struct parser *p, struct declspec *ds, struct declarator *d)
{
	struct types *ts = &p->types;
	char a[128];
	bool has_init = match_peek(p, TOKEN_EQ);
	type_id t = d->type;

	if (!type_is_complete(ts, t) && !(type_is_array(ts, t) && has_init)) {
		error_tok(p, d->name, "variable has incomplete type '%s'", tname(p, t, a));
		skip_initializer(p);
		return true;
	}

	/* The scope of a variable starts at its declarator (C11 6.2.1p7):
	 * in `int x = x;` the initializer sees the new, uninitialized x. */
	i32 idx = declare(p, d->name, ENT_VAR, t);
	if (idx < 0) {
		skip_initializer(p);
		return true;
	}
	struct entity *e = &p->ents[idx];
	e->is_register = ds->storage == SC_REGISTER;

	if (!needs_memory(p, t, e->symbol)) {
		if (!match(p, TOKEN_EQ))
			return true;
		struct init_list l = { 0 };
		bool ok = parse_initializer(p, &t, &l);
		e = &p->ents[idx];
		if (ok && l.n)
			bind(p, (u32)idx, l.v[l.n - 1].v.node, l.v[l.n - 1].v.imm, true);
		else
			e->init = true; /* don't cascade into "uninitialized" warnings */
		init_release(p, &l);
		if (!ok)
			parser_sync(p);
		return ok;
	}

	e->in_memory = true;
	e->init = true;
	if (type_is_complete(ts, t)) {
		e->addr = local_slot(p, t, d->name);
		pin(p, e->addr);
	}
	if (!match(p, TOKEN_EQ))
		return true;
	struct init_list l = { 0 };
	bool ok = parse_initializer(p, &t, &l);
	e = &p->ents[idx];
	if (!e->addr) {
		/* `int a[] = {...}`: the size comes from the initializer. */
		e->type = t;
		e->addr = local_slot(p, t, d->name);
		pin(p, e->addr);
	}
	if (ok)
		emit_local_init(p, e->addr, t, &l);
	init_release(p, &l);
	if (!ok)
		parser_sync(p);
	return ok;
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
	struct types *ts = &p->types;
	if (match(p, TOKEN_SEMICOLON)) {
		if (!ds.declared_tag)
			warning_at(p, start.offset, p->prev.offset - start.offset, "declaration does not declare anything");
		return;
	}
	if (file_scope && (ds.storage == SC_AUTO || ds.storage == SC_REGISTER))
		error_at(p, ds.storage_offset, ds.storage_length, "illegal storage class on file-scoped variable");

	for (bool first = true;; first = false) {
		struct declarator d;
		if (!parse_declarator(p, &ds, &d, NAME_REQUIRED)) {
			if (file_scope)
				sync_top(p);
			return;
		}

		if (type_kind(ts, d.type) == TY_FUNCTION) {
			if (ds.storage == SC_TYPEDEF) {
				declare(p, d.name, ENT_TYPEDEF, d.type);
				free(d.params);
			} else {
				if (ds.storage == SC_AUTO || ds.storage == SC_REGISTER)
					error_at(p, ds.storage_offset, ds.storage_length, "illegal storage class on function");
				if (!file_scope && ds.storage == SC_STATIC)
					error_at(p, ds.storage_offset, ds.storage_length,
						 "function declared in block scope cannot have 'static' storage class");
				const struct type *rt = type_get(ts, type_get(ts, d.type)->base);
				if (rt->quals)
					warning_at(p, ds.offset, d.name.offset - ds.offset, "'%s' type qualifier on return type has no effect",
						   rt->quals & Q_CONST ? "const" : "volatile");
				bool definition = match_peek(p, TOKEN_LCURLY);
				if (definition && (!file_scope || !first || !d.is_function)) {
					error_tok(p, p->tok, !file_scope ? "function definition is not allowed here"
							     : !first ? "expected ';' after top level declarator"
								      : "function definitions need a parameter list right after the name");
					free(d.params);
					sync_top(p);
					return;
				}
				declare_function(p, &d, definition, ds.storage == SC_STATIC);
				if (definition) {
					struct token open = p->tok;
					advance(p);
					parse_function_body(p, &d, open); /* checked even after a conflict */
					free(d.params);
					return;
				}
				free(d.params);
			}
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
			if (type_is_void(ts, d.type)) {
				error_tok(p, d.name, "variable has incomplete type 'void'");
				skip_initializer(p);
			} else if (file_scope || ds.storage == SC_STATIC || ds.storage == SC_EXTERN) {
				declare_static_object(p, &ds, &d, file_scope);
			} else if (!declare_auto_object(p, &ds, &d)) {
				return;
			}
		}
		if (!match(p, TOKEN_COMMA))
			break;
	}
	expect_semicolon(p, file_scope ? "after top level declarator" : "at end of declaration");
}

/* Hand the objects with static storage to the back end. */
static void emit_globals(struct parser *p)
{
	struct types *ts = &p->types;
	for (u32 g = 0; g < p->nglobals; g++) {
		struct global *gl = &p->globals[g];
		if (gl->is_function || !gl->defined)
			continue;
		const struct type *t = type_get(ts, gl->type);
		u32 size = t->size;
		if (type_is_array(ts, gl->type) && !(t->flags & TF_COMPLETE)) {
			/* A tentative `int a[];` becomes one element (C11 6.9.2p5). */
			warning_at(p, gl->decl_offset, gl->decl_length, "tentative array definition assumed to have one element");
			size = type_get(ts, type_base(ts, gl->type))->size;
		} else if (!(t->flags & TF_COMPLETE)) {
			error_at(p, gl->decl_offset, gl->decl_length, "tentative definition has type '%s' that is never completed",
				 type_name(ts, gl->type, (char[128]) { 0 }, 128));
			continue;
		}
		struct global_reloc rs[16];
		struct global_reloc *relocs = gl->nrelocs <= 16 ? rs : xmalloc(gl->nrelocs * sizeof(*relocs));
		for (u32 i = 0; i < gl->nrelocs; i++)
			relocs[i] = (struct global_reloc) { gl->relocs[i].offset, p->symbols[gl->relocs[i].symbol].name,
							    p->symbols[gl->relocs[i].symbol].length, gl->relocs[i].addend };
		if (p->d->errors == 0 && p->emit_global)
			p->emit_global(p->emit_ctx, p->symbols[g].name, p->symbols[g].length, size, t->align ? t->align : 1,
				       gl->data, relocs, gl->nrelocs, gl->is_static);
		if (relocs != rs)
			free(relocs);
	}
}

bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, global_callback emit_global, void *ctx)
{
	struct parser p;
	memset(&p, 0, sizeof(p));
	p.d = d;
	p.opt = opt;
	p.emit = emit;
	p.emit_global = emit_global;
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
	emit_globals(&p);

	for (u32 g = 0; g < p.nglobals; g++) {
		free(p.globals[g].data);
		free(p.globals[g].relocs);
	}
	while (p.name_blocks) {
		char *next;
		memcpy(&next, p.name_blocks, sizeof(next));
		free(p.name_blocks);
		p.name_blocks = next;
	}
	ir_free(&p.ir);
	types_free(&p.types);
	symbols_free(&p.syms);
	arena_deinit(&p.arena);
	free(p.ents);
	free(p.tags);
	free(p.globals);
	free(p.symbols);
	free(p.addr_taken);
	free(p.taken);
	free(p.slot_names);
	return d->errors == 0;
}
