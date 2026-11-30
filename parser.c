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
	u8 bit_offset;   /* a bit-field lvalue (bit_width > 0): the bits within the unit at `addr` */
	u8 bit_width;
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
	V_STRING_CHOICE = 128, /* a decayed string literal selected by ?: or comma */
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
	u8 dropped;          /* a string literal only used to initialize a char array: not emitted */
	u8 is_thread_local;
	u8 is_string;
	u8 interrupt;
	const char *section;
	u32 align;           /* _Alignas (0: the type's) */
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
	u32 *decls; /* goto: the entity of each value (its decl_offset), or NULL */
	u32 vla_seq; /* goto: VLA objects declared before it */
	u32 at;      /* goto: where it is (offset of the label name) */
};

/* Control that will reach a Region input only later (switch default). */
#define CTRL_PLACEHOLDER ((ir_ref)0xffffffffu)

/*
 * The largest function (live nodes of its optimized graph) inlined at
 * its calls by default: tiny ones (accessors, wrappers). Larger limits
 * grow the code faster than they speed it up (measured on xcc itself).
 */
#define INLINE_LIMIT 15

struct parser;
static const struct ir_saved *inline_lookup(void *ctx, u32 sym);

struct snaplist {
	struct snapshot *v;
	u32 n, cap;
};

struct case_label {
	i64 value;
	u32 offset, length;
	ir_ref region;         /* the label's merge, whose input `slot` the dispatch fills */
	u32 slot;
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
	struct case_label *cases;
	u32 ncases, capcases;
	u32 scope_depth;       /* where the statement is: jumps out free deeper VLAs */
	u32 vla_seq;           /* switch: VLA objects declared before it */
};

/*
 * A label of the current function. Gotos before its definition are
 * snapshots merged where it is defined. If gotos follow the definition
 * (counted by the prescan), it becomes a merge with a Phi per variable,
 * like a loop header, and every later goto appends an input; the last
 * input is an IR_NONE placeholder until the end of the function.
 */
struct label {
	u32 symbol;
	struct token name;        /* definition, or the first goto */
	bool defined, used;
	u32 total, seen;          /* gotos in the function (prescan) / parsed so far */
	struct snaplist pending;  /* forward gotos */
	ir_ref region;            /* backward gotos: the merge (IR_NONE: none expected) */
	ir_ref mem_phi;
	ir_ref *phis;             /* per entity from fn_base (IR_NONE: none) */
	u32 *decls;               /* the entity each Phi is for */
	u32 nphis;
};

/* A lexer position to come back to (for steps, trial parses). */
struct lex_state {
	struct lexer lex;
	struct token tok, prev;
};

/* The length (in elements) of a variable length array type, by `type.count`. */
struct vla_length {
	struct value count;      /* TY_ULONG: a constant, or a pinned node */
	bool deferred;           /* a parameter's: evaluated when the function body starts */
	bool known;              /* has a value (a deferred one once evaluated; `[*]` never) */
	u32 proto_depth;         /* parameter list nesting it was declared in */
	struct lex_state expr;   /* deferred: where the length expression is */
};

/* A block that allocated VLAs: the stack position to go back to when it ends. */
struct vla_scope {
	u32 depth;
	ir_ref save;             /* pinned; IR_NONE if unreachable */
};

/* A VLA object in scope, for jumps into its scope (C11 6.8.6.1p1, 6.8.4.2p2). */
struct vla_object {
	u32 seq;
	u32 depth;
	struct token name;
};

/* eXtended C: `import a::b as x;` in a file. */
struct alias {
	u32 file;          /* diag file */
	u32 name, module;  /* symbols */
};

struct parser {
	/* eXtended C modules: per diag file, its module (SYM_NONE) and kind (0: not known yet, 1: C, 2: .xc) */
	u32 *file_module;
	u8 *file_kind;
	u32 capfiles;
	struct alias *aliases;
	u32 naliases;
	bool has_modules;  /* some file of the translation unit is eXtended C (else no module lookups at all) */
	u32 at_lo, at_hi, at_file; /* the last offset range file_at found */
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
	struct ir_saved **inlinable; /* per global: the graph of a small function defined so far, to inline */
	u32 capinlinable;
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
	u32 debug_depth;
	bool asm_memory;   /* this function contains a memory operand */
	u32 asm_write_only; /* offset + 1 of a direct write-only operand name */
	bool in_function;
	i32 last_param;    /* entity of the last named parameter, or -1 (va_start) */
	u32 nparams_ir;    /* Params of the function, including a hidden struct return pointer */
	i32 func_global;   /* __func__ of the current function (global index), or -1 */
	u32 ncompound;     /* file-scope compound literals, for their names */
	struct jump_ctx *jumps;
	struct label *labels;
	u32 nlabels, caplabels;
	u32 *label_of;     /* per symbol: label index + 1, or 0 */
	u32 label_of_cap;
	u32 unevaluated;   /* inside sizeof or a short-circuited operand */
	u32 silent;        /* diagnostics are counted, not reported (a trial parse) */
	u32 silenced;
	char tnames[4][128]; /* see tname() */
	u32 *litbuf;       /* code units of the string literal being parsed */
	u32 litcap;
	u32 tname_next;

	/* variable length arrays */
	struct vla_length *vlas;
	u32 nvlas, capvlas;
	u32 vla_serial;    /* changes after each function: tells stale VLA types apart */
	u32 proto_depth;   /* > 0 inside a parameter list */
	u32 member_depth;  /* > 0 inside a struct/union member declarator */
	struct vla_scope *vscopes;
	u32 nvscopes, capvscopes;
	struct vla_object *vobjs;
	u32 nvobjs, capvobjs;
	u32 vla_seq;       /* VLA objects declared so far in the function */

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
	if (p->silent) {
		p->silenced += 1;
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, offset, length, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

static void warning_at(struct parser *p, u32 offset, u32 length, const char *fmt, ...)
{
	if (p->silent) {
		p->silenced += 1;
		return;
	}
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
	if (p->silent) {
		p->silenced += 1;
		return;
	}
	if (p->suppress_notes)
		return;
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_NOTE, offset, length, fmt, ap);
	va_end(ap);
}

static void error_tok(struct parser *p, struct token t, const char *fmt, ...)
{
	if (p->silent) {
		p->silenced += 1;
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, t.offset, t.length ? t.length : 1, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

static void error_value(struct parser *p, struct value v, const char *fmt, ...)
{
	if (p->silent) {
		p->silenced += 1;
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	diag_report(p->d, DIAG_ERROR, v.begin, v.end > v.begin ? v.end - v.begin : 1, fmt, ap);
	va_end(ap);
	p->suppress_notes = false;
}

/* A type's spelling for a message; NULL `buf`: one of a few rotating buffers (no big locals on deep paths). */
static const char *tname(struct parser *p, type_id t, char *buf)
{
	if (!buf) {
		buf = p->tnames[p->tname_next];
		p->tname_next = (p->tname_next + 1) % 4;
	}
	return type_name(&p->types, t, buf, 128);
}

/* Spell a constant of type `t` for messages. */
static const char *imm_text(struct parser *p, type_id t, i64 imm, char *buf)
{
	if (type_is_float(&p->types, t)) {
		snprintf(buf, 48, "%Lg", ir_float_value(type_ir(&p->types, t), imm));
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
	if (p->ir.debug)
		p->ir.source_offset = p->prev.offset + 1;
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

static struct lex_state save_lex(struct parser *p)
{
	return (struct lex_state) { p->lex, p->tok, p->prev };
}

static void restore_lex(struct parser *p, struct lex_state s)
{
	p->lex = s.lex;
	p->tok = s.tok;
	p->prev = s.prev;
	if (p->ir.debug)
		p->ir.source_offset = s.prev.offset + 1;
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

/*
 * After a failed expression statement: to the `;` that ends it, groups
 * balanced (a compound literal's `}` is not the end of the block), or up
 * to an unmatched `}` (the block's).
 */
static void sync_expression_statement(struct parser *p)
{
	if (p->prev.type == TOKEN_SEMICOLON)
		return; /* (the error already resynchronized: past the end of the statement) */
	if (p->prev.type != TOKEN_RCURLY) {
		parser_sync(p);
		return;
	}
	u32 depth = 0;
	while (p->tok.type != TOKEN_END) {
		enum token_type k = p->tok.type;
		if (k == TOKEN_LPAREN || k == TOKEN_LSQUARE || k == TOKEN_LCURLY) {
			depth++;
		} else if (k == TOKEN_RPAREN || k == TOKEN_RSQUARE || k == TOKEN_RCURLY) {
			if (!depth && k == TOKEN_RCURLY)
				return;
			if (depth)
				depth--;
		} else if (k == TOKEN_SEMICOLON && !depth) {
			advance(p);
			return;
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

static void vla_scope_exit(struct parser *p);
static void vla_restore(struct parser *p, u32 depth);
static bool vla_jump_ok(struct parser *p, u32 seq, u32 at, u32 at_len, const char *what);

static void scope_pop(struct parser *p)
{
	vla_scope_exit(p);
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

/* ---------------------------------------------------------------- */
/* eXtended C: modules and qualified names                          */
/* ---------------------------------------------------------------- */

/* The diag file (inclusion) a preprocessed offset comes from. */
static u32 file_at(struct parser *p, u32 offset)
{
	const struct diag *d = p->d;
	if (!d->nlines)
		return 0;
	if (offset >= p->at_lo && offset < p->at_hi)
		return p->at_file;
	u32 lo = 0, hi = d->nlines;
	while (hi - lo > 1) {
		u32 mid = (lo + hi) / 2;
		if (d->lines[mid].offset <= offset)
			lo = mid;
		else
			hi = mid;
	}
	p->at_lo = d->lines[lo].offset;
	p->at_hi = lo + 1 < d->nlines ? d->lines[lo + 1].offset : UINT32_MAX;
	p->at_file = d->lines[lo].file;
	return p->at_file;
}

static void grow_files(struct parser *p, u32 file)
{
	if (file < p->capfiles)
		return;
	u32 cap = file + 16;
	p->file_module = xrealloc(p->file_module, cap * sizeof(u32));
	p->file_kind = xrealloc(p->file_kind, cap);
	for (u32 i = p->capfiles; i < cap; i++) {
		p->file_module[i] = SYM_NONE;
		p->file_kind[i] = 0;
	}
	p->capfiles = cap;
}

/* Is this (diag) file eXtended C? */
static bool extended_file(struct parser *p, u32 file)
{
	grow_files(p, file);
	if (!p->file_kind[file]) {
		const char *name = file < p->d->nfiles ? p->d->files[file].name : p->d->filename;
		usize n = name ? strlen(name) : 0;
		p->file_kind[file] = n > 3 && strcmp(name + n - 3, ".xc") == 0 ? 2 : 1;
	}
	return p->file_kind[file] == 2;
}

/* The module whose file this offset is in (SYM_NONE: none). */
static u32 module_at(struct parser *p, u32 offset)
{
	if (!p->has_modules)
		return SYM_NONE;
	u32 f = file_at(p, offset);
	return f < p->capfiles ? p->file_module[f] : SYM_NONE;
}

/*
 * Is this offset in a module another file imports (not the translation
 * unit's own file)? There only declarations count: function bodies and
 * initializers are skipped, static definitions (private) ignored.
 */
static bool imported_at(struct parser *p, u32 offset)
{
	if (!p->has_modules)
		return false;
	u32 f = file_at(p, offset);
	return f != 0 && extended_file(p, f);
}

/* An initializer in an imported module, as tokens only: up to the next ',' or ';' outside brackets. */
static void skip_import_initializer(struct parser *p)
{
	if (!match(p, TOKEN_EQ))
		return;
	u32 depth = 0;
	while (!match_peek(p, TOKEN_END)) {
		enum token_type t = p->tok.type;
		if (depth == 0 && (t == TOKEN_COMMA || t == TOKEN_SEMICOLON))
			return;
		if (t == TOKEN_LPAREN || t == TOKEN_LSQUARE || t == TOKEN_LCURLY)
			depth++;
		else if ((t == TOKEN_RPAREN || t == TOKEN_RSQUARE || t == TOKEN_RCURLY) && depth)
			depth--;
		advance(p);
	}
}

static bool is_qualified(struct parser *p, struct token t)
{
	return t.type == TOKEN_IDENTIFIER && t.length > 2 && memchr(p->lex.source + t.offset, ':', t.length);
}

/*
 * `a::b::c`: the first part is an alias of the file (`import a::b as x`)
 * or a top-level module name; each `::` qualifies the symbol further.
 * `absolute`: no aliases (module and import statements name modules in full).
 */
static u32 qualified_symbol(struct parser *p, struct token t, bool absolute)
{
	const char *s = p->lex.source;
	u32 end = t.offset + t.length, at = t.offset, sym = SYM_NONE;
	u32 file = file_at(p, t.offset);
	if (!extended_file(p, file)) {
		error_tok(p, t, "qualified names are eXtended C (only in .xc files)");
	}
	bool first = true;
	while (at < end) {
		u32 b = at;
		while (at < end && s[at] != ':' && s[at] != ' ' && s[at] != '\t')
			at++;
		u32 part = symbols_intern(&p->syms, b, at - b);
		if (first) {
			sym = part;
			for (u32 i = 0; !absolute && i < p->naliases; i++)
				if (p->aliases[i].file == file && p->aliases[i].name == part)
					sym = p->aliases[i].module;
		} else {
			sym = symbols_qualify(&p->syms, sym, part, true);
		}
		first = false;
		while (at < end && (s[at] == ':' || s[at] == ' ' || s[at] == '\t'))
			at++;
	}
	return sym;
}

/* The symbol a declaration of `name` in the current scope binds (file scope of a module's file: module::name). */
static u32 decl_symbol(struct parser *p, struct token name)
{
	if (is_qualified(p, name))
		return qualified_symbol(p, name, false);
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	if (p->scope_depth == 0) {
		u32 m = module_at(p, name.offset);
		if (m != SYM_NONE)
			sym = symbols_qualify(&p->syms, m, sym, true);
	}
	return sym;
}

/*
 * The symbol to look `name` up by: a local binding first, then the
 * module of the file the name is in (module::name), then file scope.
 */
static u32 lookup_symbol(struct parser *p, struct token name, bool tag)
{
	if (is_qualified(p, name))
		return qualified_symbol(p, name, false);
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	if (!p->has_modules)
		return sym;
	i32 b = tag ? p->syms.syms[sym].tag : p->syms.syms[sym].binding;
	if (b >= 0 && (tag ? p->tags[b].depth : p->ents[b].depth) > 0)
		return sym;
	u32 m = module_at(p, name.offset);
	if (m == SYM_NONE)
		return sym;
	u32 q = symbols_qualify(&p->syms, m, sym, false);
	if (q != SYM_NONE && (tag ? p->syms.syms[q].tag : p->syms.syms[q].binding) >= 0)
		return q;
	return sym;
}

/* The link name of a symbol: `a__b__name` for `a::b::name` (in `buf`; its length). */
static u32 link_name(struct parser *p, u32 sym, char *buf, u32 cap)
{
	const struct symbol *y = &p->syms.syms[sym];
	u32 n = y->module != SYM_NONE ? link_name(p, y->module, buf, cap) : 0;
	if (y->module != SYM_NONE && n + 2 < cap) {
		buf[n++] = '_';
		buf[n++] = '_';
	}
	u32 len = y->length < cap - n ? y->length : cap - n;
	memcpy(buf + n, p->lex.source + y->offset, len);
	return n + len;
}

static const char *keep_name(struct parser *p, const char *text, u32 length);
static bool spelled(struct parser *p, struct token t, const char *word);
static void sync_top(struct parser *p);

/* The name a global declared as `name` gets in the object: its own, or the module's mangled one. */
static const char *global_name(struct parser *p, struct token name, u32 *length)
{
	u32 sym = decl_symbol(p, name);
	if (p->syms.syms[sym].module == SYM_NONE) {
		*length = name.length;
		return p->lex.source + name.offset;
	}
	char buf[512]; /* (declarations only: not on the recursive expression path) */
	*length = link_name(p, sym, buf, sizeof(buf));
	return keep_name(p, buf, *length);
}

/* `module a::b;` (this file's declarations are a::b::...) or `import a::b [as x];` (the preprocessor read a/b.xc: its declarations follow). */
static bool parse_module_statement(struct parser *p)
{
	if (!match_peek(p, TOKEN_IDENTIFIER) || !(spelled(p, p->tok, "module") || spelled(p, p->tok, "import")))
		return false;
	u32 file = file_at(p, p->tok.offset);
	if (!extended_file(p, file))
		return false;
	struct token kw = p->tok;
	bool import = spelled(p, kw, "import");
	advance(p);
	if (!match_peek(p, TOKEN_IDENTIFIER)) {
		error_expected(p, "a module name");
		return true;
	}
	struct token name = p->tok;
	advance(p);
	u32 m = is_qualified(p, name) ? qualified_symbol(p, name, true) : symbols_intern(&p->syms, name.offset, name.length);
	p->has_modules = true;
	grow_files(p, file);
	if (!import) {
		if (p->file_module[file] != SYM_NONE)
			error_tok(p, kw, "a file has one module statement");
		else
			p->file_module[file] = m;
	} else if (match_peek(p, TOKEN_IDENTIFIER) && spelled(p, p->tok, "as")) {
		advance(p);
		struct token alias = p->tok;
		if (!match_peek(p, TOKEN_IDENTIFIER) || is_qualified(p, alias)) {
			error_expected(p, "an alias name");
			return true;
		}
		advance(p);
		p->aliases = xrealloc(p->aliases, (p->naliases + 1) * sizeof(*p->aliases));
		p->aliases[p->naliases++] = (struct alias) { file, symbols_intern(&p->syms, alias.offset, alias.length), m };
	}
	expect_semicolon(p, import ? "import statement" : "module statement");
	return true;
}

static i32 lookup(struct parser *p, struct token name)
{
	u32 sym = lookup_symbol(p, name, false); /* (first: it may grow p->syms.syms) */
	return p->syms.syms[sym].binding;
}

/*
 * Bind `name` in the current scope. Returns the entity index, or -1
 * after reporting a conflicting redefinition.
 */
static i32 declare(struct parser *p, struct token name, u8 kind, type_id type)
{
	u32 sym = decl_symbol(p, name);
	i32 prev = p->syms.syms[sym].binding;

	if (prev >= 0 && p->ents[prev].depth == p->scope_depth) {
		struct entity *e = &p->ents[prev];
		if (e->kind != kind) {
			error_tok(p, name, "redefinition of '%.*s' as different kind of symbol", TOK(p, name));
			note_at(p, e->decl_offset, e->decl_length, "previous definition is here");
			return -1;
		}
		if (kind == ENT_TYPEDEF && type == e->type)
			return prev; /* C11 allows repeating an identical typedef */
		if (kind == ENT_TYPEDEF) {
			error_tok(p, name, "typedef redefinition with different types ('%s' vs '%s')",
				  tname(p, type, NULL), tname(p, e->type, NULL));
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
/* For calls made direct inside an inlined body: the IR symbol's global (they are parallel). */
static u32 new_global(struct parser *p, const char *name, u32 length, type_id type, u32 decl_offset, u32 decl_length);
static void sync_symbol(struct parser *p, u32 g);
static const char *keep_name(struct parser *p, const char *text, u32 length);

/* The graph to inline for a call to global `g`: its own (defined earlier here), else another translation unit's. */
static const struct ir_saved *graph_of(struct parser *p, u32 g)
{
	if (!p->globals[g].is_function)
		return NULL;
	if (g < p->capinlinable && p->inlinable[g])
		return p->inlinable[g];
	if (p->opt->external_graph && !p->globals[g].defined && !p->globals[g].is_static && !p->opt->no_inline)
		return p->opt->external_graph(p->opt->project_ctx, p->symbols[g].name, p->symbols[g].length);
	return NULL;
}

static const struct ir_saved *inline_lookup(void *ctx, u32 sym)
{
	return graph_of(ctx, sym);
}

/*
 * Another translation unit's symbol, for one of its graphs inlined here:
 * the global of that name (not a static one: that is a different object)
 * or a new external declaration.
 */
static u32 symbol_lookup(void *ctx, const char *name, u32 length, bool is_function, bool is_tls)
{
	struct parser *p = ctx;
	for (u32 g = 0; g < p->nglobals; g++) {
		if (p->symbols[g].length == length && memcmp(p->symbols[g].name, name, length) == 0) {
			if (p->globals[g].is_static)
				return UINT32_MAX;
			if (p->globals[g].is_function == is_function && p->globals[g].is_thread_local == is_tls)
				return g;
		}
	}
	u32 g = new_global(p, keep_name(p, name, length), length, TY_INT, 0, 0);
	p->globals[g].is_function = is_function;
	p->globals[g].is_thread_local = is_tls;
	sync_symbol(p, g);
	return g;
}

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
	for (u32 i = 0; i < p->nlabels; i++) {
		struct label *l = &p->labels[i];
		follow_in_list(&l->pending, old, replacement);
		/* (a label's Phis are pinned by it: the pins moved, the references follow) */
		if (l->region) {
			if (l->mem_phi == old)
				l->mem_phi = replacement;
			for (u32 k = 0; k < l->nphis; k++)
				if (l->phis[k] == old)
					l->phis[k] = replacement;
		}
	}
	for (u32 i = 0; i < p->nvlas; i++)
		if (p->vlas[i].count.node == old)
			p->vlas[i].count.node = replacement;
	for (u32 i = 0; i < p->nvscopes; i++)
		if (p->vscopes[i].save == old)
			p->vscopes[i].save = replacement;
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
	free(s->decls);
	s->decls = NULL;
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
	r.flags &= (u8)~(V_ASSIGN | V_STRING_CHOICE);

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
			r.imm = fi.kind == IRT_FLOAT ? ir_float_value(fi, v.imm) != 0 : v.imm != 0;
			return r;
		}
		ir_ref zero = ir_const(&p->ir, fi, 0); /* (+0.0 for floats too) */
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

static void rvalue(struct parser *p, struct value *v);
static bool slice_array_parts(struct parser *p, type_id to, struct value v, struct value parts[2]);
static struct value make_slice(struct parser *p, type_id t, struct value ptr, struct value len,
			       u32 begin, u32 end, u8 flags);

/*
 * Implicit conversion as if by assignment (C11 6.5.16.1), with the
 * diagnostics of clang's defaults: errors for incompatible types,
 * warnings for constants whose value changes.
 */
static bool convert_implicit(struct parser *p, struct value *v, type_id to, enum conv_context ctx)
{
	struct types *ts = &p->types;
	if (type_kind(ts, to) == TY_SLICE) {
		struct value parts[2];
		if (slice_array_parts(p, to, *v, parts)) {
			*v = make_slice(p, to, parts[0], parts[1], v->begin, v->end, v->flags);
			return true;
		}
	}
	rvalue(p, v);
	char what[400];
	type_id from = v->type;
	const char *tn = tname(p, to, NULL), *fn = tname(p, from, NULL);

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
		bool b = t.kind == IRT_FLOAT ? ir_float_value(t, v.imm) != 0 : v.imm != 0;
		return imm_value(TY_INT, b, v.begin, v.end, flags);
	}
	ir_ref zero = ir_const(&p->ir, t, 0); /* (+0.0 for floats too) */
	ir_ref r = ir_binary(&p->ir, t.kind == IRT_FLOAT ? NODE_FNE : NODE_NE, v.node, zero);
	return from_node(p, r, TY_INT, v.begin, v.end, flags);
}

static bool require_scalar(struct parser *p, struct value v, const char *what)
{
	if (type_is_scalar(&p->types, v.type))
		return true;
	error_value(p, v, "%s requires expression of scalar type ('%s' invalid)", what, tname(p, v.type, NULL));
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
		if (p->opt->riscv) {
			error_tok(p, t, "long double is not implemented on RV64");
			return false;
		}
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
	long double d = type == TY_LDOUBLE ? strtold(buf, &end) : (long double)strtod(buf, &end);
	if (end != buf + len) {
		u32 at = (u32)(end - buf);
		error_at(p, t.offset + at, t.length - at, "invalid suffix '%.*s' on floating constant",
			 (int)(t.length - at), s + at);
		return false;
	}

	i64 bits = ir_float_bits(irt(p, type), type == TY_FLOAT ? (long double)strtof(buf, &end) : d);
	long double v = ir_float_value(irt(p, type), bits);
	if (v - v != 0) /* infinite */
		warning_at(p, t.offset, t.length, "magnitude of floating-point constant too large for type '%s'",
			   type == TY_FLOAT ? "float" : type == TY_DOUBLE ? "double" : "long double");

	*out = imm_value(type, bits, t.offset, t.offset + t.length, V_FLIT);
	return true;
}

/* Character constants (C11 6.4.4.4): type int, plain char is signed. */
/* Encoding prefixes of string and character literals (C11 6.4.4.4, 6.4.5). */
enum encoding { ENC_PLAIN, ENC_UTF8, ENC_UTF16, ENC_UTF32, ENC_WIDE };

static bool ident_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* The prefix of a string/character token (its lexeme starts after the opening quote). */
static enum encoding literal_encoding(struct parser *p, struct token t)
{
	const char *s = p->lex.source;
	u32 q = t.offset - 1; /* the quote */
	if (q >= 2 && s[q - 2] == 'u' && s[q - 1] == '8' && (q == 2 || !ident_char(s[q - 3])))
		return ENC_UTF8;
	if (q >= 1 && (q == 1 || !ident_char(s[q - 2]))) {
		switch (s[q - 1]) {
		case 'L': return ENC_WIDE;
		case 'u': return ENC_UTF16;
		case 'U': return ENC_UTF32;
		}
	}
	return ENC_PLAIN;
}

static u32 prefix_length(enum encoding e)
{
	return e == ENC_PLAIN ? 0 : e == ENC_UTF8 ? 2 : 1;
}

/* The element type of a literal with this encoding (Linux: wchar_t is int). */
static type_id encoding_type(enum encoding e, bool is_char)
{
	switch (e) {
	case ENC_UTF8: return is_char ? TY_UCHAR : TY_CHAR;
	case ENC_UTF16: return TY_USHORT;
	case ENC_UTF32: return TY_UINT;
	case ENC_WIDE: return TY_INT;
	default: return is_char ? TY_INT : TY_CHAR;
	}
}

static u32 encoding_unit(enum encoding e)
{
	return e == ENC_UTF16 ? 2 : e == ENC_UTF32 || e == ENC_WIDE ? 4 : 1;
}

/*
 * One character of a literal at s[*i]: an escape sequence or a source
 * character (UTF-8 decoded unless `raw`). *ucn is set for a code point
 * (a source character or \u/\U), cleared for a code unit (\x, octal, and
 * the simple escapes, which are both). Returns -1 after an error.
 */
static i64 literal_char(struct parser *p, const char *s, u32 *i, u32 len, u32 base, u32 max_unit, bool raw, bool *ucn)
{
	u32 at = *i;
	u32 c = (u8)s[(*i)++];
	*ucn = false;
	if (c != '\\') {
		if (raw || c < 0x80)
			return c;
		/* UTF-8 in the source. */
		u32 n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
		u32 cp = n == 3 ? c & 7 : n == 2 ? c & 15 : c & 31;
		for (u32 k = 0; k < n; k++) {
			if (*i >= len || ((u8)s[*i] & 0xc0) != 0x80) {
				error_at(p, base + at, 1, "illegal UTF-8 encoding in literal");
				return -1;
			}
			cp = (cp << 6) | ((u8)s[(*i)++] & 0x3f);
		}
		if (!n) {
			error_at(p, base + at, 1, "illegal UTF-8 encoding in literal");
			return -1;
		}
		*ucn = true;
		return cp;
	}
	c = (u8)s[(*i)++];
	switch (c) {
	case 'n': return '\n';
	case 't': return '\t';
	case 'r': return '\r';
	case 'v': return '\v';
	case 'b': return '\b';
	case 'f': return '\f';
	case 'a': return '\a';
	case '\\': case '\'': case '"': case '?': return c;
	case 'x': {
		u64 v = 0;
		u32 digits = 0;
		while (*i < len && digit_value(s[*i]) < 16) {
			if (v <= 0xffffffffu)
				v = (v << 4) | (u32)digit_value(s[*i]);
			(*i)++;
			digits += 1;
		}
		if (!digits) {
			error_at(p, base + at, 2, "\\x used with no following hex digits");
			return -1;
		}
		if (v > max_unit) {
			error_at(p, base + at, *i - at, "hex escape sequence out of range");
			return -1;
		}
		return (i64)v;
	}
	case 'u':
	case 'U': {
		u32 want = c == 'u' ? 4 : 8, cp = 0;
		for (u32 k = 0; k < want; k++, (*i)++) {
			if (*i >= len || digit_value(s[*i]) >= 16) {
				error_at(p, base + at, *i - at, "incomplete universal character name");
				return -1;
			}
			cp = (cp << 4) | (u32)digit_value(s[*i]);
		}
		if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
			error_at(p, base + at, *i - at, "invalid universal character");
			return -1;
		}
		if (cp < 0xa0 && cp != '$' && cp != '@' && cp != '`') {
			if (cp >= 0x20 && cp < 0x7f)
				error_at(p, base + at, *i - at, "character '%c' cannot be specified by a universal character name", (char)cp);
			else
				error_at(p, base + at, *i - at, "universal character name refers to a control character");
			return -1;
		}
		*ucn = true;
		return cp;
	}
	default:
		if (c >= '0' && c <= '7') {
			u32 v = c - '0';
			for (u32 k = 0; k < 2 && *i < len && s[*i] >= '0' && s[*i] <= '7'; k++)
				v = v * 8 + (u32)(s[(*i)++] - '0');
			if (v > max_unit) {
				error_at(p, base + at, *i - at, "octal escape sequence out of range");
				return -1;
			}
			return v;
		}
		warning_at(p, base + at, 2, "unknown escape sequence '\\%c'", (char)c);
		return c;
	}
}

/* Encode code point `cp` as UTF-8 (1..4 bytes); returns the length. */
static u32 utf8_encode(u32 cp, u8 *out)
{
	if (cp < 0x80) {
		out[0] = (u8)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (u8)(0xc0 | cp >> 6);
		out[1] = (u8)(0x80 | (cp & 0x3f));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (u8)(0xe0 | cp >> 12);
		out[1] = (u8)(0x80 | ((cp >> 6) & 0x3f));
		out[2] = (u8)(0x80 | (cp & 0x3f));
		return 3;
	}
	out[0] = (u8)(0xf0 | cp >> 18);
	out[1] = (u8)(0x80 | ((cp >> 12) & 0x3f));
	out[2] = (u8)(0x80 | ((cp >> 6) & 0x3f));
	out[3] = (u8)(0x80 | (cp & 0x3f));
	return 4;
}

/* The code units of one literal character in encoding `e`; returns their number (up to 4). */
static u32 encode_char(enum encoding e, u32 c, bool ucn, u32 *units)
{
	if (!ucn) {
		units[0] = c; /* a code unit as written */
		return 1;
	}
	switch (e) {
	case ENC_UTF16:
		if (c >= 0x10000) {
			units[0] = 0xd800 + ((c - 0x10000) >> 10);
			units[1] = 0xdc00 + ((c - 0x10000) & 0x3ff);
			return 2;
		}
		units[0] = c;
		return 1;
	case ENC_UTF32:
	case ENC_WIDE:
		units[0] = c;
		return 1;
	default: {
		u8 b[4];
		u32 n = utf8_encode(c, b);
		for (u32 k = 0; k < n; k++)
			units[k] = b[k];
		return n;
	}
	}
}

static bool parse_char_literal(struct parser *p, struct token t, struct value *out)
{
	enum encoding e = literal_encoding(p, t);
	const char *s = p->lex.source + t.offset;
	u32 begin = t.offset - 1 - prefix_length(e), end = t.offset + t.length + 1;
	type_id type = encoding_type(e, true);
	u32 bits = encoding_unit(e) * 8;
	u32 max_unit = bits >= 32 ? 0xffffffffu : (1u << bits) - 1;
	u32 n = 0;
	i64 value = 0;

	for (u32 i = 0; i < t.length;) {
		bool ucn;
		u32 at = i;
		i64 c = literal_char(p, s, &i, t.length, t.offset, max_unit, false, &ucn);
		if (c < 0)
			c = 0; /* reported: go on with some value */
		u32 units[4];
		u32 k = encode_char(e, (u32)c, ucn, units);
		if (e != ENC_PLAIN && (k > 1 || (e == ENC_UTF8 && ucn && c >= 0x80))) {
			error_at(p, t.offset + at, i - at, "character too large for enclosing character literal type");
			k = 1;
			units[0] = 0;
		}
		if (e != ENC_PLAIN && n == 1) {
			warning_at(p, t.offset + at, t.length - at, "extraneous characters in character constant ignored");
			break;
		}
		for (u32 j = 0; j < k; j++, n++)
			value = e == ENC_PLAIN ? (value << 8) | (i64)(units[j] & 0xff) : (i64)units[j];
	}

	if (e == ENC_PLAIN) {
		if (n == 1)
			value = (i64)(signed char)(u8)value; /* plain char is signed */
		else
			warning_at(p, begin, end - begin, "multi-character character constant");
	}
	*out = imm_value(type, ir_normalize(type_ir(&p->types, type), value), begin, end, V_ICE);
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
	p->symbols[g] = (struct ir_symbol) { .name = name, .length = length };
	return g;
}

/* Keep the IR's view of a global's linkage in sync (the back end needs it while parsing goes on). */
static void sync_symbol(struct parser *p, u32 g)
{
	p->symbols[g].is_static = p->globals[g].is_static;
	p->symbols[g].is_function = p->globals[g].is_function;
	p->symbols[g].is_thread_local = p->globals[g].is_thread_local;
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

static bool is_atomic_type(struct parser *p, type_id t)
{
	return type_get(&p->types, t)->quals & Q_ATOMIC;
}

static ir_ref atomic_effect(struct parser *p, u32 desc, ir_ref addr, ir_ref value, ir_ref expected, struct ctype result)
{
	ir_ref tuple = ir_atomic(&p->ir, p->ctrl, p->mem, desc, addr, value, expected);
	set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
	return result.kind == IRT_NONE ? IR_NONE : ir_proj(&p->ir, tuple, 1, result);
}

/* Load a scalar of type `t` from `addr` in the current memory state. */
static struct value load_scalar(struct parser *p, ir_ref addr, type_id t, u32 begin, u32 end)
{
	struct ctype it = irt(p, t);
	if (!live(p->ctrl))
		return imm_value(type_unqualified(&p->types, t), 0, begin, end, 0); /* unreachable: any value */
	ir_ref r;
	if (is_atomic_type(p, t)) {
		r = atomic_effect(p, ir_atomic_desc(AT_LOAD, it.bits / 8, MO_SEQ_CST), addr, IR_NONE, IR_NONE, it);
	} else if (is_volatile_type(p, t)) {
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
 * The type a bit-field reads as (C11 6.3.1.1p2): narrower than int, or
 * of int's rank and width, it promotes to int (unsigned int for a full
 * 32-bit unsigned one); wider declared types keep their type (GCC).
 */
static type_id bitfield_type(struct parser *p, type_id declared, u32 width)
{
	struct types *ts = &p->types;
	type_id t = type_unqualified(ts, declared);
	if (type_kind(ts, t) == TY_BOOL || type_get(ts, t)->size > 4)
		return t;
	if (width < 32 || type_is_signed(ts, t))
		return TY_INT;
	return TY_UINT;
}

/* The low `width` bits of `v` (of type `declared`), sign- or zero-extended, as the bit-field reads them. */
static struct value bitfield_truncate(struct parser *p, struct value v, type_id declared, u32 width)
{
	struct types *ts = &p->types;
	type_id t = type_unqualified(ts, declared);
	u32 bits = type_get(ts, t)->size * 8;
	bool sgn = type_is_signed(ts, t);
	type_id rt = bitfield_type(p, t, width);
	if (width < bits) {
		struct ctype ct = irt(p, t);
		u32 sh = bits - width;
		if (is_imm(v)) {
			u64 field = (1ull << width) - 1, low = (u64)v.imm & field;
			if (sgn && width && (low >> (width - 1)) & 1)
				low |= ~field;
			v.imm = ir_normalize(ct, (i64)low);
		} else {
			ir_ref x = ir_binary(&p->ir, NODE_SHL, v.node, ir_const(&p->ir, ct, sh));
			x = ir_binary(&p->ir, sgn ? NODE_SAR : NODE_SHR, x, ir_const(&p->ir, ct, sh));
			v = from_node(p, x, t, v.begin, v.end, v.flags);
		}
	}
	v.type = t;
	return convert(p, v, rt);
}

/* Read the bit-field at `addr` (its storage unit). */
static struct value load_bitfield(struct parser *p, ir_ref addr, type_id declared, u32 off, u32 width, u32 begin, u32 end)
{
	struct types *ts = &p->types;
	if (!live(p->ctrl))
		return imm_value(bitfield_type(p, declared, width), 0, begin, end, 0);
	struct value unit = load_scalar(p, addr, declared, begin, end);
	type_id t = type_unqualified(ts, declared);
	if (off) {
		/* Move the field to the low bits; truncation then extends it. */
		struct ctype ct = irt(p, t);
		if (is_imm(unit)) {
			unit.imm = ir_normalize(ct, (i64)((u64)unit.imm >> off));
		} else {
			ir_ref x = ir_binary(&p->ir, NODE_SHR, unit.node, ir_const(&p->ir, ct, off));
			unit = from_node(p, x, t, begin, end, 0);
		}
	}
	return bitfield_truncate(p, unit, t, width);
}

static void store_to(struct parser *p, ir_ref addr, type_id t, struct value v);

/* Write `v` (converted to the bit-field's declared type) into the bits of the unit at `addr`. */
static void store_bitfield(struct parser *p, ir_ref addr, type_id declared, u32 off, u32 width, struct value v)
{
	struct types *ts = &p->types;
	if (!live(p->ctrl))
		return;
	type_id t = type_unqualified(ts, declared);
	struct ctype ct = irt(p, t);
	u32 bits = type_get(ts, t)->size * 8;
	u64 field = width >= 64 ? ~0ull : (1ull << width) - 1;
	u64 mask = field << off;
	pin(p, addr);
	struct value unit = load_scalar(p, addr, declared, 0, 0);
	/* (one node per statement: the order nodes are made in must not depend on the host compiler) */
	ir_ref kept = IR_NONE;
	if (width == bits) {
		discard(p, unit);
	} else {
		ir_ref u = materialize(p, unit);
		pin(p, u);
		ir_ref keep_mask = ir_const(&p->ir, ct, ir_normalize(ct, (i64)~mask));
		unpin(p, u);
		kept = ir_binary(&p->ir, NODE_AND, u, keep_mask);
	}
	pin(p, kept);
	ir_ref val = materialize(p, v);
	pin(p, val);
	ir_ref field_mask = ir_const(&p->ir, ct, ir_normalize(ct, (i64)field));
	unpin(p, val);
	ir_ref bitsv = ir_binary(&p->ir, NODE_AND, val, field_mask);
	if (off)
		bitsv = ir_binary(&p->ir, NODE_SHL, bitsv, ir_const(&p->ir, ct, off));
	unpin(p, kept);
	ir_ref merged = kept ? ir_binary(&p->ir, NODE_OR, kept, bitsv) : bitsv;
	store_to(p, addr, declared, from_node(p, merged, t, 0, 0, 0));
	unpin(p, addr);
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
	case TY_SLICE:
		v->node = addr;
		v->type = type_unqualified(ts, t);
		return;
	default: {
		struct value r = v->bit_width ? load_bitfield(p, addr, t, v->bit_offset, v->bit_width, v->begin, v->end)
					      : load_scalar(p, addr, t, v->begin, v->end);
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
		/* (the contents are copied, not the source's address: pointers in them escaped when stored) */
		set_mem(p, ir_copy(&p->ir, p->ctrl, p->mem, addr, v.node, type_get(ts, t)->size));
		return;
	}
	ir_ref value = materialize(p, v);
	if (type_is_pointer(ts, t))
		ir_escape(&p->ir, value); /* a stored address may be read back by anyone */
	if (is_atomic_type(p, t))
		atomic_effect(p, ir_atomic_desc(AT_STORE, irt(p, t).bits / 8, MO_SEQ_CST), addr, value, IR_NONE, (struct ctype){0});
	else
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

static struct value make_slice(struct parser *p, type_id t, struct value ptr, struct value len,
			       u32 begin, u32 end, u8 flags)
{
	type_id ptr_type = type_pointer(&p->types, type_base(&p->types, t));
	t = type_unqualified(&p->types, t);
	ir_ref slot = ir_slot(&p->ir, 16, 8);
	pin(p, slot);
	pin(p, len.node);
	store_to(p, slot, ptr_type, ptr);
	unpin(p, len.node);
	ir_ref len_addr = offset_addr(p, slot, 8);
	store_to(p, len_addr, TY_ULONG, len);
	if (!live(p->ctrl)) {
		discard(p, ptr);
		discard(p, len);
		ir_kill_if_unused(&p->ir, len_addr);
	}
	unpin(p, slot);
	return from_node(p, slot, t, begin, end, flags & V_EFFECT);
}

/*
 * String literal(s), concatenated (C11 6.4.5): an array with static
 * storage, of char, or of char16_t/char32_t/wchar_t for u"", U"", L"".
 * A prefix applies to the unprefixed pieces of the concatenation.
 */
static bool parse_string_literal(struct parser *p, struct value *out)
{
	u32 *buf = p->litbuf; /* the parser's: no big buffer on the (deep) expression stack */
	u32 n = 0, cap = p->litcap;
	enum encoding e = ENC_PLAIN;
	u32 begin = p->tok.offset - 1 - prefix_length(literal_encoding(p, p->tok));
	bool ok = true;

	/* The encoding of the whole: the prefixes must agree. */
	struct lex_state at = save_lex(p);
	struct token first_prefixed = { 0 };
	for (; match_peek(p, TOKEN_STRING); advance(p)) {
		enum encoding pe = literal_encoding(p, p->tok);
		if (pe == ENC_PLAIN)
			continue;
		if (e == ENC_PLAIN) {
			e = pe;
			first_prefixed = p->tok;
		} else if (pe != e) {
			error_tok(p, p->tok, "unsupported non-standard concatenation of string literals");
			note_at(p, first_prefixed.offset, first_prefixed.length, "previous literal is here");
			ok = false;
		}
	}
	restore_lex(p, at);

	u32 unit = encoding_unit(e);
	u32 max_unit = unit == 4 ? 0xffffffffu : unit == 2 ? 0xffff : 0xff;
	while (match_peek(p, TOKEN_STRING)) {
		struct token t = p->tok;
		const char *s = p->lex.source + t.offset;
		for (u32 i = 0; i < t.length;) {
			bool ucn;
			/* Plain and u8 strings keep the source bytes as they are. */
			i64 c = literal_char(p, s, &i, t.length, t.offset, max_unit, unit == 1, &ucn);
			if (c < 0)
				continue; /* reported; the literal is still usable */
			u32 units[4];
			u32 k = encode_char(e, (u32)c, ucn, units);
			if (n + k + 1 >= cap) {
				cap = cap ? cap * 2 : 256;
				buf = p->litbuf = xrealloc(buf, cap * sizeof(*buf));
				p->litcap = cap;
			}
			for (u32 j = 0; j < k; j++)
				buf[n++] = units[j];
		}
		advance(p);
	}
	if (n + 1 >= cap) {
		cap = cap ? cap * 2 : 256;
		buf = p->litbuf = xrealloc(buf, cap * sizeof(*buf));
		p->litcap = cap;
	}
	buf[n++] = 0;

	char name[32];
	int len = snprintf(name, sizeof(name), ".str.%u", p->nstrings++);
	type_id t = type_array(&p->types, encoding_type(e, false), n, true);
	u32 g = new_global(p, keep_name(p, name, (u32)len), (u32)len, t, begin, prev_end(p) - begin);
	struct global *gl = &p->globals[g];
	gl->is_static = gl->defined = gl->initialized = gl->is_string = true;
	sync_symbol(p, g);
	gl->data = xmalloc(n * unit);
	for (u32 i = 0; i < n; i++)
		for (u32 b = 0; b < unit; b++)
			gl->data[i * unit + b] = (u8)(buf[i] >> (8 * b)); /* little endian */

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
	u8 storage, interrupt;
	const char *section;
	u32 storage_offset, storage_length;
	bool is_inline, is_noreturn, is_thread_local;
	u32 align;          /* _Alignas (0: none) */
	struct token align_tok, thread_tok;
	u32 offset;
	bool declared_tag; /* `enum e { ... }` or `enum e;` declares something */
};

static bool spelled(struct parser *p, struct token t, const char *word)
{
	usize n = strlen(word);
	return t.length == n && !memcmp(p->lex.source + t.offset, word, n);
}

static bool is_attribute(struct parser *p, struct token t)
{
	return t.type == TOKEN_IDENTIFIER && (spelled(p, t, "__attribute__") || spelled(p, t, "__attribute"));
}

/* Decode adjacent ordinary strings without emitting a C string object. */
static const char *attribute_string(struct parser *p)
{
	if (p->tok.type != TOKEN_STRING) {
		error_expected(p, "string literal");
		return NULL;
	}
	struct lex_state start = save_lex(p);
	size_t capacity = 1;
	while (p->tok.type == TOKEN_STRING) {
		capacity += p->tok.length;
		advance(p);
	}
	restore_lex(p, start);
	char *value = xmalloc(capacity);
	u32 length = 0;
	bool ok = true;
	while (p->tok.type == TOKEN_STRING) {
		struct token t = p->tok;
		const char *bytes = p->lex.source + t.offset;
		if (literal_encoding(p, t) != ENC_PLAIN) {
			error_tok(p, t, "expected an ordinary string literal");
			ok = false;
		}
		for (u32 i = 0; ok && i < t.length;) {
			bool ucn;
			i64 c = literal_char(p, bytes, &i, t.length, t.offset, 255, true, &ucn);
			if (c <= 0) {
				if (!c)
					error_tok(p, t, "embedded null in string literal");
				ok = false;
			} else if (ucn) {
				length += utf8_encode((u32)c, (u8 *)value + length);
			} else {
				value[length++] = (char)c;
			}
		}
		advance(p);
	}
	const char *out = ok ? keep_name(p, value, length) : NULL;
	free(value);
	return out;
}

static bool parse_attribute(struct parser *p, struct declspec *ds)
{
	advance(p);
	if (!expect(p, TOKEN_LPAREN, "'('") || !expect(p, TOKEN_LPAREN, "'('"))
		return false;
	do {
		struct token attr = p->tok;
		if (spelled(p, attr, "section") || spelled(p, attr, "__section__")) {
			advance(p);
			if (!expect(p, TOKEN_LPAREN, "'('"))
				return false;
			const char *section = attribute_string(p);
			if (!section || !expect(p, TOKEN_RPAREN, "')'"))
				return false;
			if (!*section || (ds->section && strcmp(ds->section, section))) {
				error_tok(p, attr, "invalid or conflicting section attribute");
				return false;
			}
			ds->section = section;
		} else if (spelled(p, attr, "interrupt") || spelled(p, attr, "__interrupt__")) {
			advance(p);
			u8 mode = p->opt->riscv ? IRQ_RV_MACHINE : IRQ_X86;
			if (match(p, TOKEN_LPAREN)) {
				if (!p->opt->riscv || p->tok.type != TOKEN_STRING ||
				    (!spelled(p, p->tok, "machine") && !spelled(p, p->tok, "supervisor"))) {
					error_tok(p, p->tok, "interrupt mode must be 'machine' or 'supervisor' on RV64");
					parser_sync(p);
					return false;
				}
				mode = spelled(p, p->tok, "machine") ? IRQ_RV_MACHINE : IRQ_RV_SUPERVISOR;
				advance(p);
				if (!expect(p, TOKEN_RPAREN, "')'"))
					return false;
			}
			if (ds->interrupt && ds->interrupt != mode) {
				error_tok(p, attr, "conflicting interrupt attributes");
				return false;
			}
			ds->interrupt = mode;
		} else {
			error_tok(p, attr, "unsupported GNU attribute '%.*s'", TOK(p, attr));
			parser_sync(p);
			return false;
		}
	} while (match(p, TOKEN_COMMA));
	return expect(p, TOKEN_RPAREN, "')'") && expect(p, TOKEN_RPAREN, "')'");
}

static void set_section(struct parser *p, struct global *g, const char *section, struct token name)
{
	if (!section)
		return;
	if (g->section && strcmp(g->section, section))
		error_tok(p, name, "conflicting section attributes for '%.*s'", TOK(p, name));
	else
		g->section = section;
}

static u32 member_symbol(struct parser *p, type_id t, struct token name)
{
	if (type_kind(&p->types, t) == TY_SLICE) {
		if (spelled(p, name, "ptr"))
			return MEMBER_SLICE_PTR;
		if (spelled(p, name, "len"))
			return MEMBER_SLICE_LEN;
	}
	return symbols_intern(&p->syms, name.offset, name.length);
}

static type_id builtin_va_type(struct parser *p)
{
	struct types *ts = &p->types;
	if (!p->opt->riscv)
		return type_va_list(ts);
	if (!ts->va_list_tag)
		ts->va_list_tag = type_struct(ts, false, 0, 0);
	/* A distinct pointer type lets the parser keep va_list objects addressable. */
	return type_pointer(ts, ts->va_list_tag);
}

/* `__builtin_va_list` is a predefined type name (unless redeclared). */
static bool is_builtin_va_list(struct parser *p, struct token t)
{
	return t.length == 17 && spelled(p, t, "__builtin_va_list") && lookup(p, t) < 0;
}

static bool is_typedef_name(struct parser *p, struct token t)
{
	if (t.type != TOKEN_IDENTIFIER)
		return false;
	i32 e = lookup(p, t);
	return (e >= 0 && p->ents[e].kind == ENT_TYPEDEF) || (e < 0 && is_builtin_va_list(p, t));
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
	case TOKEN_LSQUARE:
		return extended_file(p, file_at(p, p->tok.offset));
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
	u32 sym = decl_symbol(p, name);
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
		u32 tsym = lookup_symbol(p, name, true); /* may move p->syms.syms */
		i32 t = p->syms.syms[tsym].tag;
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
		u32 tsym = decl_symbol(p, name); /* may move p->syms.syms */
		i32 t = p->syms.syms[tsym].tag;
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
	u32 sym = decl_symbol(p, name); /* may move p->syms.syms */
	i32 t = p->syms.syms[sym].tag;
	return t >= 0 && p->tags[t].depth == p->scope_depth ? t : -1;
}

/* `struct tag { members }`, `struct tag`, `union ...` (C11 6.7.2.1); the keyword is consumed. */
/* `: width` after a member declarator (C11 6.7.2.1p4-5). */
static bool parse_bitfield_width(struct parser *p, struct token name, type_id t, struct member *bf)
{
	struct types *ts = &p->types;
	struct value w;
	char what[160];
	if (name.length)
		snprintf(what, sizeof(what), "bit-field '%.*s'", TOK(p, name));
	else
		snprintf(what, sizeof(what), "anonymous bit-field");
	if (!parse_ice(p, &w, "bit-field width"))
		return false;
	if (!type_is_integer(ts, t)) {
		error_tok(p, name.length ? name : p->prev, "%s has non-integral type '%s'", what, tname(p, t, NULL));
		return false;
	}
	u32 bits = type_kind(ts, type_unqualified(ts, t)) == TY_BOOL ? 1 : type_get(ts, t)->size * 8;
	if (w.imm < 0) {
		error_value(p, w, "%s has negative width (%" PRId64 ")", what, w.imm);
		return false;
	}
	if ((u64)w.imm > bits) {
		error_value(p, w, "width of %s (%" PRId64 " bits) exceeds the width of its type (%u bit%s)", what, w.imm, bits,
			    bits == 1 ? "" : "s");
		return false;
	}
	if (w.imm == 0 && name.length) {
		error_tok(p, name, "named bit-field '%.*s' has zero width", TOK(p, name));
		return false;
	}
	bf->bit_width = (u8)w.imm;
	bf->flags = MF_BITFIELD;
	return true;
}

static bool parse_record(struct parser *p, struct declspec *ds, bool is_union, type_id *out)
{
	struct types *ts = &p->types;
	const char *kw = is_union ? "union" : "struct";
	struct token name = { .offset = p->tok.offset, .length = 0 };
	type_id rec = 0;

	if (match_peek(p, TOKEN_IDENTIFIER)) {
		name = p->tok;
		advance(p);
	}

	if (!match_peek(p, TOKEN_LCURLY)) {
		if (!name.length) {
			error_expected(p, is_union ? "identifier or '{' after 'union'" : "identifier or '{' after 'struct'");
			return false;
		}
		u32 tsym = lookup_symbol(p, name, true); /* may move p->syms.syms */
		i32 t = p->syms.syms[tsym].tag;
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
			if (match_peek(p, TOKEN_SEMICOLON))
				ds->declared_tag = true; /* `struct s;` again: a redeclaration, not "nothing" */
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
			if ((mt->kind == TY_STRUCT || mt->kind == TY_UNION) && !mt->name_length) {
				if (n == cap) {
					cap = cap ? cap * 2 : 8;
					members = xrealloc(members, cap * sizeof(*members));
				}
				members[n++] = (struct member) { MEMBER_ANONYMOUS, at.offset, 0, mds.type, 0, .align = mds.align };
			} else {
				warning_at(p, at.offset, p->prev.offset - at.offset, "declaration does not declare anything");
			}
			continue;
		}
		for (;;) {
			struct token mname = { .offset = p->tok.offset, .length = 0 };
			type_id mt = mds.type;
			/* `int : 3;` is an unnamed bit-field: no declarator. */
			p->member_depth += 1;
			bool declared = match_peek(p, TOKEN_COLON) || parse_declarator_for_member(p, mds.type, &mname, &mt);
			p->member_depth -= 1;
			if (!declared) {
				ok = false;
				break;
			}
			struct member bf = { 0 };
			if (match(p, TOKEN_COLON)) {
				if (is_atomic_type(p, mt)) {
					error_tok(p, mname, "bit-field cannot have atomic type");
					ok = false;
				}
				if (!parse_bitfield_width(p, mname, mt, &bf))
					ok = false;
			}
			if (!mname.length) {
				if (!(bf.flags & MF_BITFIELD))
					break; /* reported by parse_bitfield_width */
				bf.symbol = MEMBER_UNNAMED;
				bf.name_offset = mname.offset;
				bf.type = mt;
				if (n == cap) {
					cap = cap ? cap * 2 : 8;
					members = xrealloc(members, cap * sizeof(*members));
				}
				members[n++] = bf;
				if (!match(p, TOKEN_COMMA))
					break;
				continue;
			}
			u32 sym = symbols_intern(&p->syms, mname.offset, mname.length);
			bool flexible = type_is_array(ts, mt) && !type_is_complete(ts, mt);
			if (type_kind(ts, mt) == TY_FUNCTION) {
				error_tok(p, mname, "field '%.*s' declared as a function", TOK(p, mname));
				ok = false;
			} else if (!type_is_complete(ts, mt) && !flexible) {
				error_tok(p, mname, "field has incomplete type '%s'", tname(p, mt, NULL));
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
			members[n++] = (struct member) { sym, mname.offset, mname.length, mt, 0, .align = mds.align,
							  .bit_width = bf.bit_width, .flags = bf.flags };
			if (mds.align && (bf.flags & MF_BITFIELD)) {
				error_tok(p, mname, "'_Alignas' attribute cannot be applied to a bit-field");
				ok = false;
			}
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
				 (int)members[i].name_length, p->lex.source + members[i].name_offset, tname(p, members[i].type, NULL));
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

static bool parse_type_name(struct parser *p, type_id *out);
static bool parse_unevaluated_operand(struct parser *p, struct value *v);

/* `_Alignas(type-name)` or `_Alignas(constant-expression)` (C11 6.7.5). */
static bool parse_alignas(struct parser *p, struct token kw, u32 *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	if (!expect(p, TOKEN_LPAREN, "'(' after '_Alignas'"))
		return false;
	*out = 0;
	if (starts_type_name(p)) {
		type_id t;
		if (!parse_type_name(p, &t))
			return false;
		if (!type_is_complete(ts, t) || type_kind(ts, t) == TY_FUNCTION) {
			error_tok(p, kw, "invalid application of '_Alignas' to an incomplete type '%s'", tname(p, t, NULL));
		} else {
			*out = type_get(ts, t)->align;
		}
	} else {
		struct value v;
		if (!parse_ice(p, &v, "alignment"))
			return false;
		if (v.imm < 0 || (v.imm & (v.imm - 1)) || v.imm > (1 << 15)) {
			error_value(p, v, v.imm > (1 << 15) && !(v.imm & (v.imm - 1)) ? "requested alignment must be %d bytes or smaller"
				    : "requested alignment is not a power of 2", 1 << 15);
		} else {
			*out = (u32)v.imm;
		}
	}
	return expect_closing(p, TOKEN_RPAREN, "')'", open);
}

/* `typeof(expression or type-name)`, `typeof_unqual(...)` (C23 6.7.2.5). */
static bool parse_typeof(struct parser *p, struct token kw, type_id *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	if (!expect(p, TOKEN_LPAREN, "'(' after 'typeof'"))
		return false;
	type_id t;
	if (starts_type_name(p)) {
		if (!parse_type_name(p, &t))
			return false;
	} else {
		/* The type of the expression as written: no lvalue conversion, not evaluated. */
		struct value v;
		if (!parse_unevaluated_operand(p, &v))
			return false;
		if (v.bit_width) {
			error_value(p, v, "'typeof' applied to a bit-field");
			return false;
		}
		t = v.type;
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		return false;
	*out = kw.type == TOKEN_TYPEOF_UNQUAL ? type_unqualified(ts, t) : t;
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
		case TOKEN_LSQUARE: {
			if (base || nlong || nshort || nsigned || nunsigned
					|| !extended_file(p, file_at(p, t.offset)))
				goto done;
			advance(p);
			if (!expect_closing(p, TOKEN_RSQUARE, "']'", t))
				return false;
			struct token open = p->tok;
			if (!expect(p, TOKEN_LPAREN, "'(' after '[]'") || !enter(p))
				return false;
			type_id elem;
			bool ok = parse_type_name(p, &elem);
			leave(p);
			if (!ok || !expect_closing(p, TOKEN_RPAREN, "')'", open))
				return false;
			if (!type_is_complete(&p->types, elem) || type_is_vm(&p->types, elem)
					|| type_is_void(&p->types, elem) || type_kind(&p->types, elem) == TY_FUNCTION) {
				error_tok(p, t, "slice element type must be a complete, fixed-size object type");
				elem = TY_INT;
			}
			other = type_slice(&p->types, elem);
			base = B_OTHER;
			first = t;
			continue;
		}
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
		case TOKEN_THREAD_LOCAL:
			advance(p);
			if (!allow_storage) {
				error_tok(p, t, "type name does not allow storage class to be specified");
				continue;
			}
			if (ds->is_thread_local)
				warning_at(p, t.offset, t.length, "duplicate '%.*s' declaration specifier", TOK(p, t));
			ds->is_thread_local = true;
			ds->thread_tok = t;
			continue;
		case TOKEN_ALIGNAS: {
			advance(p);
			u32 al;
			if (!parse_alignas(p, t, &al))
				return false;
			if (al > ds->align)
				ds->align = al;
			ds->align_tok = t;
			continue;
		}
		case TOKEN_ATOMIC:
			advance(p);
			if (!match_peek(p, TOKEN_LPAREN)) {
				quals |= Q_ATOMIC;
				continue;
			}
			if (base) {
				error_tok(p, t, "cannot combine '_Atomic(type)' with another type specifier");
				return false;
			}
			struct token open = p->tok;
			advance(p);
			if (!parse_type_name(p, &other) || !expect_closing(p, TOKEN_RPAREN, "')'", open))
				return false;
			if (type_get(&p->types, other)->quals)
				error_tok(p, t, "'_Atomic(type)' requires an unqualified type");
			quals |= Q_ATOMIC;
			base = B_OTHER;
			first = t;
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
		case TOKEN_TYPEOF: case TOKEN_TYPEOF_UNQUAL:
			advance(p);
			if (base) {
				error_tok(p, t, "cannot combine with previous '%.*s' declaration specifier", TOK(p, first));
				return false;
			}
			if (!parse_typeof(p, t, &other))
				return false;
			base = B_OTHER;
			first = t;
			continue;
		case TOKEN_COMPLEX: case TOKEN_IMAGINARY: case TOKEN_BITINT:
			error_tok(p, t, "'%.*s' is not supported yet", TOK(p, t));
			advance(p);
			if (match_peek(p, TOKEN_LPAREN))
				skip_group(p); /* typeof(...), _BitInt(N) */
			continue;
		case TOKEN_IDENTIFIER:
			if (is_attribute(p, t)) {
				if (!parse_attribute(p, ds))
					return false;
				continue;
			}
			if (!base && !nlong && !nshort && !nsigned && !nunsigned && is_typedef_name(p, t)) {
				i32 e = lookup(p, t);
				other = e >= 0 ? p->ents[e].type : builtin_va_type(p);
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
		if (!quals && !ds->storage && !ds->is_inline && !ds->is_noreturn && !ds->is_thread_local && !ds->align)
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
		if (nlong && p->opt->riscv)
			error_tok(p, first, "long double is not implemented on RV64");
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

	if ((quals & Q_ATOMIC) && !type_is_integer(&p->types, t) && !type_is_pointer(&p->types, t)) {
		error_tok(p, first, "'_Atomic' requires a supported integer or pointer type");
		quals &= ~Q_ATOMIC;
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

static bool parse_unevaluated(struct parser *p, struct value *v);
static struct ir_arg arg_of(struct parser *p, type_id t);

static bool is_vla(struct parser *p, type_id t);

/*
 * `__builtin_offsetof(type, member-designator)` (what <stddef.h>'s offsetof
 * expands to): an integer constant expression of type size_t (C11 7.19p3).
 */
static bool parse_offsetof(struct parser *p, struct token kw, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	advance(p);
	type_id t;
	if (!parse_type_name(p, &t) || !expect(p, TOKEN_COMMA, "','")) {
		parser_sync(p);
		return false;
	}
	u64 offset = 0;
	bool first = true;
	for (;;) {
		if (first || match(p, TOKEN_DOT)) {
			first = false;
			if (!match_peek(p, TOKEN_IDENTIFIER)) {
				error_expected(p, "identifier");
				return false;
			}
			struct token name = p->tok;
			advance(p);
			if (!type_is_record(ts, t) || !type_is_complete(ts, t)) {
				error_tok(p, name, type_is_record(ts, t) ? "offsetof of incomplete type '%s'"
						 : "offsetof requires struct, union, or class type, '%s' invalid", tname(p, t, NULL));
				parser_sync(p);
				return false;
			}
			u32 off;
			const struct member *m = type_member(ts, t, member_symbol(p, t, name), &off);
			if (!m) {
				error_tok(p, name, "no member named '%.*s' in '%s'", TOK(p, name), tname(p, t, NULL));
				parser_sync(p);
				return false;
			}
			if (m->flags & MF_BITFIELD) {
				error_tok(p, name, "cannot compute offset of bit-field '%.*s'", TOK(p, name));
				parser_sync(p);
				return false;
			}
			offset += off;
			t = m->type;
		} else if (match_peek(p, TOKEN_LSQUARE)) {
			struct token lb = p->tok;
			advance(p);
			struct value v;
			if (!parse_ice(p, &v, "array index") || !expect_closing(p, TOKEN_RSQUARE, "']'", lb)) {
				parser_sync(p);
				return false;
			}
			if (!type_is_array(ts, t) || is_vla(p, t)) {
				error_value(p, v, "subscripted value is not an array");
				return false;
			}
			t = type_base(ts, t);
			offset += (u64)v.imm * type_get(ts, t)->size;
		} else {
			break;
		}
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		return false;
	*out = imm_value(TY_ULONG, (i64)offset, kw.offset, prev_end(p), V_ICE);
	return true;
}

/* GCC's bit builtins (and __builtin_expect): name after "__builtin_", operation, argument type. */
static const struct {
	const char *name;
	u8 op;            /* NODE_*, or NODE_DEAD for expect */
	type_id arg;
} bit_builtins[] = {
	{ "ctz", NODE_CTZ, TY_UINT }, { "ctzl", NODE_CTZ, TY_ULONG }, { "ctzll", NODE_CTZ, TY_ULLONG },
	{ "clz", NODE_CLZ, TY_UINT }, { "clzl", NODE_CLZ, TY_ULONG }, { "clzll", NODE_CLZ, TY_ULLONG },
	{ "popcount", NODE_POPCNT, TY_UINT }, { "popcountl", NODE_POPCNT, TY_ULONG }, { "popcountll", NODE_POPCNT, TY_ULLONG },
	{ "bswap16", NODE_BSWAP, TY_USHORT }, { "bswap32", NODE_BSWAP, TY_UINT }, { "bswap64", NODE_BSWAP, TY_ULONG },
	{ "expect", NODE_DEAD, TY_LONG },
};

static i32 bit_builtin(struct parser *p, struct token name)
{
	for (u32 i = 0; i < sizeof(bit_builtins) / sizeof(bit_builtins[0]); i++) {
		usize n = strlen(bit_builtins[i].name);
		if (name.length == 10 + n && !memcmp(p->lex.source + name.offset + 10, bit_builtins[i].name, n))
			return (i32)i;
	}
	return -1;
}

/*
 * __builtin_ctz(x) and its kin: one operation (bsf, bsr, popcnt, bswap),
 * folded for a constant (an integer constant expression then, as in GCC;
 * ctz/clz of 0 are undefined and stay operations). __builtin_expect(x, c)
 * is x (no profile is used).
 */
static bool parse_bit_builtin(struct parser *p, struct token name, struct value *out)
{
	struct types *ts = &p->types;
	i32 k = bit_builtin(p, name);
	enum ir_op op = (enum ir_op)bit_builtins[k].op;
	type_id arg = bit_builtins[k].arg;
	struct token open = p->tok;
	advance(p);
	struct value v;
	if (!parse_assignment(p, &v))
		return false;
	rvalue(p, &v);
	if (!type_is_integer(ts, v.type)) {
		error_value(p, v, "passing '%s' to parameter of incompatible type '%s'", tname(p, v.type, NULL), tname(p, arg, NULL));
		parser_sync(p);
		return false;
	}
	v = convert(p, v, arg);
	if (op == NODE_DEAD) {
		/* __builtin_expect(x, c): the hint is evaluated (it is an expression) and dropped */
		if (!is_imm(v))
			pin(p, v.node);
		struct value c;
		bool ok = expect(p, TOKEN_COMMA, "','") && parse_assignment(p, &c);
		if (!is_imm(v))
			unpin(p, v.node);
		if (!ok) {
			parser_sync(p);
			return false;
		}
		rvalue(p, &c);
		discard(p, c);
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		return false;
	u32 begin = name.offset, end = prev_end(p);
	if (op == NODE_DEAD) {
		v.begin = begin;
		v.end = end;
		*out = v;
		return true;
	}
	type_id rt = op == NODE_BSWAP ? arg : TY_INT;
	struct ctype at = irt(p, arg), t = irt(p, rt);
	if (op == NODE_BSWAP && at.bits == 16) {
		/* (a 16-bit swap: of the 32-bit value, shifted back) */
		struct value w = convert(p, v, TY_UINT);
		ir_ref x = materialize(p, w);
		ir_ref s = ir_unary(&p->ir, NODE_BSWAP, IR_I32, x);
		ir_ref r = ir_binary(&p->ir, NODE_SHR, s, ir_const(&p->ir, IR_I32, 16));
		struct value sv = from_node(p, r, TY_UINT, begin, end, is_imm(v) ? v.flags & V_ICE : 0);
		*out = convert(p, sv, TY_USHORT);
		out->begin = begin;
		out->end = end;
		return true;
	}
	i64 folded;
	if (is_imm(v) && ir_fold(op, at, t, v.imm, 0, &folded)) {
		*out = imm_value(rt, folded, begin, end, v.flags & V_ICE);
		return true;
	}
	*out = from_node(p, ir_unary(&p->ir, op, t, materialize(p, v)), rt, begin, end, 0);
	return true;
}

/* The va_list argument of a va_* builtin: its address (the array decays). */
static bool va_list_arg(struct parser *p, struct token builtin, ir_ref *addr)
{
	struct types *ts = &p->types;
	struct value v;
	if (!parse_assignment(p, &v))
		return false;
	type_id va_type = builtin_va_type(p);
	if (!p->opt->riscv)
		rvalue(p, &v);
	bool valid = p->opt->riscv
		? (v.flags & V_LVAL) && type_unqualified(ts, v.type) == va_type
		: type_is_pointer(ts, v.type) && type_unqualified(ts, type_base(ts, v.type)) == ts->va_list_tag;
	if (!valid) {
		error_value(p, v, "passing '%s' to parameter of incompatible type '__builtin_va_list' in '%.*s'",
			    tname(p, v.type, NULL), TOK(p, builtin));
		discard(p, v);
		return false;
	}
	*addr = p->opt->riscv ? v.addr : materialize(p, v);
	ir_escape(&p->ir, *addr); /* the target code reads and writes it */
	return true;
}

/*
 * __builtin_va_start(ap, last), __builtin_va_arg(ap, type),
 * __builtin_va_end(ap), __builtin_va_copy(dst, src): what <stdarg.h>'s
 * macros expand to.
 */
static bool parse_va_builtin(struct parser *p, struct token name, struct value *out)
{
	struct types *ts = &p->types;
	enum { VA_START, VA_ARG, VA_END, VA_COPY } which;
	if (spelled(p, name, "__builtin_va_start"))
		which = VA_START;
	else if (spelled(p, name, "__builtin_va_arg"))
		which = VA_ARG;
	else if (spelled(p, name, "__builtin_va_end"))
		which = VA_END;
	else if (spelled(p, name, "__builtin_va_copy"))
		which = VA_COPY;
	else {
		error_tok(p, name, "use of unknown builtin '%.*s'", TOK(p, name));
		parser_sync(p);
		return false;
	}
	struct token open = p->tok;
	advance(p);
	ir_ref ap = IR_NONE;
	if (!va_list_arg(p, name, &ap)) {
		parser_sync(p);
		return false;
	}
	pin(p, ap);
	bool ok = true;
	*out = imm_value(TY_VOID, 0, name.offset, name.offset, V_EFFECT);

	switch (which) {
	case VA_START:
		if (!p->in_function || !(type_get(ts, p->fn_type)->flags & TF_VARIADIC)) {
			error_tok(p, name, "'va_start' used in function with fixed args");
			ok = false;
		}
		if (match(p, TOKEN_COMMA)) {
			/* C23 makes the parameter name optional; it must be the last one. */
			struct token last = p->tok;
			struct value v;
			if (!parse_unevaluated(p, &v)) {
				ok = false;
				break;
			}
			i32 e = last.type == TOKEN_IDENTIFIER ? lookup(p, last) : -1;
			if (ok && (e < 0 || e != p->last_param))
				warning_at(p, v.begin, v.end - v.begin, "second argument to 'va_start' is not the last named parameter");
		}
		if (ok && live(p->ctrl))
			set_mem(p, ir_va_start(&p->ir, p->ctrl, p->mem, ap, p->nparams_ir));
		break;
	case VA_ARG: {
		if (!expect(p, TOKEN_COMMA, "','")) {
			ok = false;
			break;
		}
		struct token at = p->tok;
		type_id t;
		if (!parse_type_name(p, &t)) {
			ok = false;
			break;
		}
		u32 end = prev_end(p);
		t = type_unqualified(ts, t);
		if (!type_is_complete(ts, t) || type_kind(ts, t) == TY_FUNCTION || type_is_array(ts, t)) {
			error_at(p, at.offset, end - at.offset, "second argument to 'va_arg' is of %s type '%s'",
				 type_is_array(ts, t) ? "array" : "incomplete", tname(p, t, NULL));
			ok = false;
			break;
		}
		if (type_is_record(ts, t)) {
			/* Copied out of the variable arguments into a temporary, which is the result. */
			const struct type *rt = type_get(ts, t);
			ir_ref tmp = ir_slot(&p->ir, rt->size ? rt->size : 1, rt->align);
			pin(p, tmp);
			if (live(p->ctrl)) {
				u32 arg = ir_add_arg(&p->ir, arg_of(p, t));
				set_mem(p, ir_va_arg_aggregate(&p->ir, p->ctrl, p->mem, ap, tmp, arg));
			}
			unpin(p, tmp);
			*out = lvalue_at(tmp, t, name.offset, end);
			break;
		}
		type_id promoted = type_is_float(ts, t) && type_kind(ts, t) == TY_FLOAT ? TY_DOUBLE : type_promote(ts, t);
		if (promoted != t)
			warning_at(p, at.offset, end - at.offset,
				   "second argument to 'va_arg' is of promotable type '%s'; this va_arg has undefined behavior "
				   "because arguments will be promoted to '%s'", tname(p, t, NULL), tname(p, promoted, NULL));
		*out = imm_value(t, 0, name.offset, end, 0);
		if (live(p->ctrl)) {
			ir_ref tuple = ir_va_arg(&p->ir, p->ctrl, p->mem, ap, irt(p, t));
			set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
			*out = from_node(p, ir_proj(&p->ir, tuple, 1, irt(p, t)), t, name.offset, end, 0);
		}
		break;
	}
	case VA_END:
		break;
	case VA_COPY: {
		if (!expect(p, TOKEN_COMMA, "','")) {
			ok = false;
			break;
		}
		ir_ref src;
		if (!va_list_arg(p, name, &src)) {
			ok = false;
			break;
		}
		if (live(p->ctrl))
			set_mem(p, ir_copy(&p->ir, p->ctrl, p->mem, ap, src, type_get(ts, p->opt->riscv ? builtin_va_type(p) : ts->va_list_tag)->size));
		else
			ir_kill_if_unused(&p->ir, src);
		break;
	}
	}
	unpin(p, ap);
	ir_kill_if_unused(&p->ir, ap);
	if (!ok) {
		parser_sync(p);
		return false;
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open)) {
		discard(p, *out);
		return false;
	}
	out->begin = name.offset;
	out->end = prev_end(p);
	if (which != VA_ARG)
		out->flags = V_EFFECT;
	return true;
}

/* `__func__`: `static const char __func__[] = "name";` in every function (C11 6.4.2.2). */
static bool func_name(struct parser *p, struct token tok, struct value *out)
{
	struct types *ts = &p->types;
	u32 end = tok.offset + tok.length;
	if (!p->in_function) {
		warning_at(p, tok.offset, tok.length, "predefined identifier is only valid inside function");
		*out = lvalue_at(IR_NONE, type_array(ts, type_qualified(ts, TY_CHAR, Q_CONST), 1, true), tok.offset, end);
		if (p->func_global < 0) {
			/* An empty string, like clang. */
			u32 g = new_global(p, "__func__", 8, out->type, tok.offset, tok.length);
			p->globals[g].is_static = p->globals[g].defined = p->globals[g].initialized = true;
			sync_symbol(p, g);
			p->globals[g].is_string = true;
			p->globals[g].data = xcalloc(1, 1);
			p->func_global = (i32)g;
		}
		out->addr = ir_global(&p->ir, (u32)p->func_global);
		return true;
	}
	u32 n = p->fn_name.length;
	type_id t = type_array(ts, type_qualified(ts, TY_CHAR, Q_CONST), n + 1, true);
	if (p->func_global < 0) {
		char buf[256];
		int len = snprintf(buf, sizeof(buf), "__func__.%.*s", TOK(p, p->fn_name));
		if (len < 0 || len >= (int)sizeof(buf))
			len = (int)sizeof(buf) - 1;
		u32 g = new_global(p, keep_name(p, buf, (u32)len), (u32)len, t, tok.offset, tok.length);
		struct global *gl = &p->globals[g];
		gl->is_static = gl->defined = gl->initialized = gl->is_string = true;
		sync_symbol(p, g);
		gl->data = xcalloc(n + 1, 1);
		memcpy(gl->data, p->lex.source + p->fn_name.offset, n);
		p->func_global = (i32)g;
	}
	*out = lvalue_at(ir_global(&p->ir, (u32)p->func_global), t, tok.offset, end);
	return true;
}

static struct value pointer_add(struct parser *p, struct value ptr, struct value idx, bool negate, struct token op_tok);

/* Scalar GCC-compatible builtins. The parser keeps every operand live until
 * the argument list is complete, including operands with side effects. */
static const struct atomic_builtin {
	const char *name;
	u8 op, nargs;
	bool return_new;
	bool scale_pointer;
} atomic_builtins[] = {
	{ "load_n", AT_LOAD, 2, false, false }, { "store_n", AT_STORE, 3, false, false },
	{ "exchange_n", AT_EXCHANGE, 3, false, false }, { "compare_exchange_n", AT_CAS, 6, false, false },
	{ "fetch_add", AT_ADD, 3, false, false }, { "fetch_sub", AT_SUB, 3, false, false },
	{ "fetch_and", AT_AND, 3, false, false }, { "fetch_or", AT_OR, 3, false, false },
	{ "fetch_xor", AT_XOR, 3, false, false }, { "fetch_nand", AT_NAND, 3, false, false },
	{ "add_fetch", AT_ADD, 3, true, false }, { "sub_fetch", AT_SUB, 3, true, false },
	{ "and_fetch", AT_AND, 3, true, false }, { "or_fetch", AT_OR, 3, true, false },
	{ "xor_fetch", AT_XOR, 3, true, false }, { "nand_fetch", AT_NAND, 3, true, false },
	{ "thread_fence", AT_FENCE, 1, false, false }, { "signal_fence", AT_SIGNAL_FENCE, 1, false, false },
	{ "c_fetch_add", AT_ADD, 3, false, true }, { "c_fetch_sub", AT_SUB, 3, false, true },
};

static u8 atomic_binary(u8 op)
{
	static const u8 operators[] = {
		[AT_ADD] = NODE_ADD, [AT_SUB] = NODE_SUB, [AT_AND] = NODE_AND,
		[AT_OR] = NODE_OR, [AT_XOR] = NODE_XOR, [AT_NAND] = NODE_AND,
	};
	return operators[op];
}

static bool atomic_order(struct parser *p, struct value v, u32 *order)
{
	if (!type_is_integer(&p->types, v.type)) {
		error_value(p, v, "atomic memory order must have integer type");
		return false;
	}
	if (is_imm(v) && (u64)v.imm > MO_SEQ_CST) {
		error_value(p, v, "invalid atomic memory order");
		return false;
	}
	*order = is_imm(v) ? (u32)v.imm : MO_SEQ_CST;
	return true;
}

static bool parse_atomic_builtin(struct parser *p, struct token name, const struct atomic_builtin *builtin, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	advance(p);
	struct value args[6];
	u32 n = 0, order, failure = MO_RELAXED;
	bool ok = false, cas = builtin->op == AT_CAS, fence = builtin->op >= AT_FENCE;
	for (; n < builtin->nargs;) {
		if ((n && !expect(p, TOKEN_COMMA, "','")) || !parse_assignment(p, &args[n]))
			goto done;
		rvalue(p, &args[n]);
		pin(p, args[n++].node);
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		goto done;
	u32 oi = cas ? 4 : n - 1;
	if (!atomic_order(p, args[oi], &order) || (cas && !atomic_order(p, args[5], &failure)))
		goto done;
	if ((builtin->op == AT_LOAD && (order == MO_RELEASE || order == MO_ACQ_REL)) ||
	    (builtin->op == AT_STORE && (order == MO_CONSUME || order == MO_ACQUIRE || order == MO_ACQ_REL)) ||
	    (cas && (failure == MO_RELEASE || failure == MO_ACQ_REL ||
		     (is_imm(args[oi]) && is_imm(args[5]) &&
		      (failure > order || (order == MO_RELEASE && failure != MO_RELAXED)))))) {
		error_tok(p, name, "invalid memory order for atomic operation");
		goto done;
	}
	if (cas && !type_is_scalar(ts, args[3].type)) {
		error_value(p, args[3], "weak compare-exchange argument must have scalar type");
		goto done;
	}
	if (cas && (!is_imm(args[oi]) || !is_imm(args[5])))
		order = failure = MO_SEQ_CST;
	type_id t = TY_VOID, result = TY_VOID;
	ir_ref addr = IR_NONE, operand = IR_NONE, expected = IR_NONE;
	struct value desired = { 0 };
	u32 bytes = 0;
	if (!fence) {
		if (!type_is_pointer(ts, args[0].type)) {
			error_value(p, args[0], "atomic operation requires a pointer");
			goto done;
		}
		type_id qualified = type_base(ts, args[0].type);
		t = type_unqualified(ts, qualified);
		if ((!type_is_integer(ts, t) && !type_is_pointer(ts, t)) ||
		    (builtin->op != AT_LOAD && (type_get(ts, qualified)->quals & Q_CONST))) {
			error_value(p, args[0], "atomic operation requires a suitable integer or pointer object");
			goto done;
		}
		if (builtin->op >= AT_AND && builtin->op <= AT_NAND && !type_is_integer(ts, t)) {
			error_value(p, args[0], "atomic bitwise operation requires an integer object");
			goto done;
		}
		if (t == TY_BOOL && (builtin->op == AT_ADD || builtin->op == AT_SUB || builtin->op == AT_NAND)) {
			error_value(p, args[0], "operation is unsupported on a boolean atomic object");
			goto done;
		}
		bytes = type_get(ts, t)->size;
		result = cas ? TY_BOOL : builtin->op == AT_STORE ? TY_VOID : t;
		addr = materialize(p, args[0]);
		pin(p, addr);
		if (cas) {
			if (!type_is_pointer(ts, args[1].type) ||
			    type_unqualified(ts, type_base(ts, args[1].type)) != t ||
			    (type_get(ts, type_base(ts, args[1].type))->quals & (Q_CONST | Q_ATOMIC))) {
				error_value(p, args[1], "compare exchange requires a writable pointer to the expected value");
				goto release;
			}
			expected = materialize(p, args[1]);
			pin(p, expected);
		}
		if (builtin->op != AT_LOAD) {
			desired = args[cas ? 2 : 1];
			type_id input = type_is_pointer(ts, t) && (builtin->op == AT_ADD || builtin->op == AT_SUB) ? TY_ULONG : t;
			if (!convert_implicit(p, &desired, input, CONV_ASSIGN))
				goto release;
			if (input != t && builtin->scale_pointer) {
				struct value zero = imm_value(t, 0, args[0].begin, args[0].end, 0);
				desired = pointer_add(p, zero, desired, false, name);
			}
			operand = materialize(p, desired);
			if (type_is_pointer(ts, t))
				ir_escape(&p->ir, operand);
		}
	}
	if (live(p->ctrl)) {
		if (builtin->return_new)
			pin(p, operand);
		u32 desc = ir_atomic_desc(builtin->op, bytes, order) | failure << 24;
		struct ctype it = result == TY_VOID ? (struct ctype){0} : irt(p, result);
		ir_ref r = atomic_effect(p, desc, addr, operand, expected, it);
		if (builtin->return_new) {
			unpin(p, operand);
			r = ir_binary(&p->ir, atomic_binary(builtin->op), r, operand);
			if (builtin->op == AT_NAND)
				r = ir_unary(&p->ir, NODE_NOT, it, r);
		}
		*out = r ? from_node(p, r, result, name.offset, prev_end(p), V_EFFECT)
			 : imm_value(TY_VOID, 0, name.offset, prev_end(p), V_EFFECT);
	} else {
		*out = imm_value(result, 0, name.offset, prev_end(p), V_EFFECT);
	}
	ok = true;
release:
	unpin(p, expected);
	unpin(p, addr);
done:
	while (n) {
		unpin(p, args[--n].node);
		if (!ok)
			discard(p, args[n]);
	}
	return ok;
}

static const struct kernel_builtin {
	const char *name;
	u8 op, nargs, target, width;
	type_id result, args[2]; /* TY_VOID denotes an immediate selector */
} kernel_builtins[] = {
	{ "cpu_relax", K_RELAX, 0, 0, 0, TY_VOID, { 0 } },
	{ "io_fence", K_IO_FENCE, 0, 0, 0, TY_VOID, { 0 } },
	{ "irq_save", K_IRQ_SAVE, 0, 0, 0, TY_ULONG, { 0 } },
	{ "irq_restore", K_IRQ_RESTORE, 1, 0, 0, TY_VOID, { TY_ULONG } },
	{ "irq_disable", K_IRQ_DISABLE, 0, 0, 0, TY_VOID, { 0 } },
	{ "irq_enable", K_IRQ_ENABLE, 0, 0, 0, TY_VOID, { 0 } },
	{ "wait_for_interrupt", K_WAIT, 0, 0, 0, TY_VOID, { 0 } },
	{ "in8", K_X86_IN, 1, 1, 1, TY_UCHAR, { TY_USHORT } },
	{ "in16", K_X86_IN, 1, 1, 2, TY_USHORT, { TY_USHORT } },
	{ "in32", K_X86_IN, 1, 1, 4, TY_UINT, { TY_USHORT } },
	{ "out8", K_X86_OUT, 2, 1, 1, TY_VOID, { TY_USHORT, TY_UCHAR } },
	{ "out16", K_X86_OUT, 2, 1, 2, TY_VOID, { TY_USHORT, TY_USHORT } },
	{ "out32", K_X86_OUT, 2, 1, 4, TY_VOID, { TY_USHORT, TY_UINT } },
	{ "read_cr", K_X86_READ_CR, 1, 1, 0, TY_ULONG, { TY_VOID } },
	{ "write_cr", K_X86_WRITE_CR, 2, 1, 0, TY_VOID, { TY_VOID, TY_ULONG } },
	{ "invlpg", K_X86_INVLPG, 1, 1, 0, TY_VOID, { TY_ULONG } },
	{ "read_msr", K_X86_RDMSR, 1, 1, 0, TY_ULONG, { TY_UINT } },
	{ "write_msr", K_X86_WRMSR, 2, 1, 0, TY_VOID, { TY_UINT, TY_ULONG } },
	{ "read_csr", K_RV_READ_CSR, 1, 2, 0, TY_ULONG, { TY_VOID } },
	{ "write_csr", K_RV_WRITE_CSR, 2, 2, 0, TY_VOID, { TY_VOID, TY_ULONG } },
	{ "set_csr", K_RV_SET_CSR, 2, 2, 0, TY_ULONG, { TY_VOID, TY_ULONG } },
	{ "clear_csr", K_RV_CLEAR_CSR, 2, 2, 0, TY_ULONG, { TY_VOID, TY_ULONG } },
	{ "sfence_vma", K_RV_SFENCE_VMA, 2, 2, 0, TY_VOID, { TY_ULONG, TY_ULONG } },
	{ "fence_i", K_RV_FENCE_I, 0, 2, 0, TY_VOID, { 0 } },
};

static bool parse_kernel_builtin(struct parser *p, struct token name, const struct kernel_builtin *builtin, struct value *out)
{
	struct token open = p->tok;
	advance(p);
	if (builtin->target && builtin->target != (p->opt->riscv ? 2 : 1)) {
		error_tok(p, name, "kernel builtin is unavailable on this target");
		parser_sync(p);
		return false;
	}
	u32 immediate = builtin->width, n = 0;
	ir_ref inputs[2] = { 0 };
	bool ok = false;
	for (u32 i = 0; i < builtin->nargs; i++) {
		struct value v;
		if (i && !expect(p, TOKEN_COMMA, "','"))
			goto done;
		if (builtin->args[i] == TY_VOID) {
			if (!parse_ice(p, &v, "register number"))
				goto done;
			if ((u64)v.imm > 4095 || (builtin->target == 1 && v.imm != 0 && v.imm != 2 &&
			    v.imm != 3 && v.imm != 4 && v.imm != 8)) {
				error_value(p, v, "invalid control register number");
				goto done;
			}
			immediate = (u32)v.imm;
		} else {
			if (!parse_assignment(p, &v))
				goto done;
			if (!convert_implicit(p, &v, builtin->args[i], CONV_ARG)) {
				discard(p, v);
				goto done;
			}
			inputs[n] = materialize(p, v);
			pin(p, inputs[n++]);
		}
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		goto done;
	*out = imm_value(builtin->result, 0, name.offset, prev_end(p), V_EFFECT);
	if (live(p->ctrl)) {
		struct ctype type = builtin->result == TY_VOID ? (struct ctype){0} : irt(p, builtin->result);
		ir_ref r = atomic_effect(p, builtin->op | immediate << 8, inputs[0], inputs[1], IR_NONE, type);
		if (r)
			*out = from_node(p, r, builtin->result, name.offset, prev_end(p), V_EFFECT);
	}
	ok = true;
done:
	while (n) {
		unpin(p, inputs[--n]);
		if (!ok)
			ir_kill_if_unused(&p->ir, inputs[n]);
	}
	return ok;
}

static bool parse_identifier(struct parser *p, struct value *out)
{
	struct token name = p->tok;
	advance(p);

	i32 index = lookup(p, name);
	if (index < 0 && name.length == 8 && !memcmp(p->lex.source + name.offset, "__func__", 8))
		return func_name(p, name, out);
	if (index < 0 && name.length > 13 && !memcmp(p->lex.source + name.offset, "__builtin_va_", 13)
			&& match_peek(p, TOKEN_LPAREN))
		return parse_va_builtin(p, name, out);
	if (index < 0 && spelled(p, name, "__builtin_offsetof") && match_peek(p, TOKEN_LPAREN))
		return parse_offsetof(p, name, out);
	if (index < 0 && name.length > 10 && !memcmp(p->lex.source + name.offset, "__builtin_", 10) && match_peek(p, TOKEN_LPAREN)
			&& bit_builtin(p, name) >= 0)
		return parse_bit_builtin(p, name, out);
	if (index < 0 && name.length > 9 && !memcmp(p->lex.source + name.offset, "__atomic_", 9) && match_peek(p, TOKEN_LPAREN)) {
		const char *suffix = p->lex.source + name.offset + 9;
		for (u32 i = 0; i < sizeof(atomic_builtins) / sizeof(atomic_builtins[0]); i++) {
			const struct atomic_builtin *builtin = &atomic_builtins[i];
			if (strlen(builtin->name) == name.length - 9 && !memcmp(suffix, builtin->name, name.length - 9))
				return parse_atomic_builtin(p, name, builtin, out);
		}
	}

	if (index < 0 && name.length > 14 && !memcmp(p->lex.source + name.offset, "__builtin_xcc_", 14) && match_peek(p, TOKEN_LPAREN)) {
		const char *suffix = p->lex.source + name.offset + 14;
		for (u32 i = 0; i < sizeof(kernel_builtins) / sizeof(kernel_builtins[0]); i++) {
			const struct kernel_builtin *builtin = &kernel_builtins[i];
			if (strlen(builtin->name) == name.length - 14 && !memcmp(suffix, builtin->name, name.length - 14))
				return parse_kernel_builtin(p, name, builtin, out);
		}
	}

	if (index < 0 && (spelled(p, name, "__builtin_trap") || spelled(p, name, "__builtin_unreachable")) &&
	    match_peek(p, TOKEN_LPAREN)) {
		struct token open = p->tok;
		advance(p);
		if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
			return false;
		if (live(p->ctrl)) {
			ir_trap(&p->ir, p->ctrl, p->mem);
			p->ctrl = IR_NONE;
		}
		*out = imm_value(TY_VOID, 0, name.offset, prev_end(p), V_EFFECT);
		return true;
	}

	if (index < 0 && is_qualified(p, name)) {
		/* (in a C file, the qualified name itself was the error) */
		if (extended_file(p, file_at(p, name.offset)))
			error_tok(p, name, "use of undeclared identifier '%.*s'", TOK(p, name));
		parser_sync(p);
		return false;
	}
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
	if (!match_peek(p, TOKEN_EQ) && p->asm_write_only != begin + 1) {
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

static bool parse_type_name(struct parser *p, type_id *out);
static bool parse_assignment(struct parser *p, struct value *out);

/* An expression whose type is wanted as written (typeof): not evaluated, no lvalue conversion. */
static bool parse_unevaluated_operand(struct parser *p, struct value *v)
{
	struct uneval u;
	begin_unevaluated(p, &u);
	bool ok = parse_expression(p, v);
	if (ok)
		discard(p, *v);
	end_unevaluated(p, &u);
	return ok;
}

/* Parse an expression without evaluating it (only its type matters, or it is not selected). */
static bool parse_unevaluated(struct parser *p, struct value *v)
{
	struct uneval u;
	begin_unevaluated(p, &u);
	bool ok = parse_assignment(p, v);
	if (ok) {
		rvalue(p, v);
		discard(p, *v);
	}
	end_unevaluated(p, &u);
	return ok;
}

/*
 * `_Generic(controlling, type: expr, ..., default: expr)` (C11 6.5.1.1):
 * the association whose type is compatible with the (lvalue-converted,
 * unqualified) type of the controlling expression is the result; the
 * others are checked but not evaluated. `default` may come before the
 * match, so it is first parsed silently and parsed again if selected.
 */
static bool parse_generic(struct parser *p, struct token kw, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	if (!expect(p, TOKEN_LPAREN, "'(' after '_Generic'"))
		return false;

	struct value c;
	if (!parse_unevaluated(p, &c)) {
		parser_sync(p);
		return false;
	}
	type_id ctype = type_unqualified(ts, c.type);

	struct assoc { type_id type; struct token tok; } seen[16], *types = seen;
	u32 ntypes = 0, cap = 16;
	bool have_default = false, selected = false, ok = true;
	struct token default_tok = { 0 };
	struct lex_state default_at = { 0 };
	u32 default_silenced = 0;

	while (match(p, TOKEN_COMMA)) {
		struct token at = p->tok;
		bool is_default = match(p, TOKEN_DEFAULT);
		type_id t = 0;
		if (is_default) {
			if (have_default) {
				error_tok(p, at, "duplicate default generic association");
				note_at(p, default_tok.offset, default_tok.length, "previous default generic association is here");
				ok = false;
			}
			have_default = true;
			default_tok = at;
		} else {
			if (!parse_type_name(p, &t)) {
				ok = false;
				break;
			}
			u32 end = prev_end(p);
			if (type_kind(ts, t) == TY_FUNCTION || !type_is_complete(ts, t)) {
				error_at(p, at.offset, end - at.offset, "type '%s' in generic association %s", tname(p, t, NULL),
					 type_kind(ts, t) == TY_FUNCTION ? "not an object type" : "incomplete");
				ok = false;
			}
			for (u32 i = 0; i < ntypes; i++) {
				if (type_compatible(ts, types[i].type, t)) {
					error_at(p, at.offset, end - at.offset,
						 "type '%s' in generic association compatible with previously specified type '%s'",
						 tname(p, t, NULL), tname(p, types[i].type, NULL));
					note_at(p, types[i].tok.offset, types[i].tok.length, "compatible type '%s' specified here",
						tname(p, types[i].type, NULL));
					ok = false;
					break;
				}
			}
			if (ntypes == cap) {
				cap *= 2;
				types = types == seen ? memcpy(xmalloc(cap * sizeof(*types)), seen, sizeof(seen))
						      : xrealloc(types, cap * sizeof(*types));
			}
			types[ntypes++] = (struct assoc) { t, { at.offset, end - at.offset, TOKEN_IDENTIFIER } };
		}
		if (!expect(p, TOKEN_COLON, "':'")) {
			ok = false;
			break;
		}
		struct value v;
		if (!is_default && !selected && type_compatible(ts, ctype, t)) {
			selected = true;
			if (!parse_assignment(p, &v)) {
				ok = false;
				break;
			}
			*out = v;
			continue;
		}
		if (is_default) {
			default_at = save_lex(p);
			p->silent += 1;
			u32 before = p->silenced;
			bool parsed = parse_unevaluated(p, &v);
			p->silent -= 1;
			default_silenced = p->silenced - before;
			p->silenced = before;
			if (!parsed) {
				/* Report the errors now. */
				restore_lex(p, default_at);
				parse_unevaluated(p, &v);
				ok = false;
				break;
			}
			continue;
		}
		if (!parse_unevaluated(p, &v)) {
			ok = false;
			break;
		}
	}
	if (types != seen)
		free(types);
	if (!ok) {
		if (selected)
			discard(p, *out);
		parser_sync(p);
		return false;
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open)) {
		if (selected)
			discard(p, *out);
		return false;
	}
	if (!selected && have_default) {
		/* The default is the result: parse it again, evaluated (and reporting). */
		struct lex_state after = save_lex(p);
		restore_lex(p, default_at);
		if (!parse_assignment(p, out))
			return false;
		restore_lex(p, after);
		selected = true;
	} else if (default_silenced) {
		/* Not selected, but its problems must still be reported. */
		struct lex_state after = save_lex(p);
		struct value v;
		restore_lex(p, default_at);
		parse_unevaluated(p, &v);
		restore_lex(p, after);
	}
	if (!selected) {
		error_value(p, c, "controlling expression type '%s' not compatible with any generic association type",
			    tname(p, ctype, NULL));
		return false;
	}
	out->begin = kw.offset;
	out->end = prev_end(p);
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
		advance(p);
		return parse_generic(p, t, out);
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
	type_id type;  /* unqualified: what values are converted to (a bit-field: the type it reads as) */
	type_id qtype; /* qualified: how the store is done (volatile); a bit-field: its declared type */
	u8 bit_offset, bit_width;
};

/* Check `v` is a modifiable lvalue (C11 6.3.2.1p1). */
static bool require_modifiable(struct parser *p, struct value v, struct target *t)
{
	struct types *ts = &p->types;
	const struct entity *e = v.var ? &p->ents[v.var - 1] : NULL;

	if (!(v.flags & V_LVAL) && !(e && e->kind == ENT_VAR && !e->in_memory)) {
		error_value(p, v, "expression is not assignable");
		return false;
	}
	if (type_is_array(ts, v.type)) {
		error_value(p, v, "array type '%s' is not assignable", tname(p, v.type, NULL));
		return false;
	}
	if (type_kind(ts, v.type) == TY_FUNCTION) {
		error_value(p, v, "non-object type '%s' is not assignable", tname(p, v.type, NULL));
		return false;
	}
	if (type_get(ts, v.type)->quals & Q_CONST) {
		if (e && e->kind == ENT_VAR) {
			error_value(p, v, "cannot assign to variable '%.*s' with const-qualified type '%s'",
				    (int)e->decl_length, p->lex.source + e->decl_offset, tname(p, v.type, NULL));
			note_at(p, e->decl_offset, e->decl_length, "variable '%.*s' declared const here",
				(int)e->decl_length, p->lex.source + e->decl_offset);
		} else {
			error_value(p, v, "cannot assign to lvalue with const-qualified type '%s'", tname(p, v.type, NULL));
		}
		return false;
	}
	t->var = (v.flags & V_LVAL) ? -1 : (i32)(v.var - 1);
	t->addr = (v.flags & V_LVAL) ? v.addr : IR_NONE;
	t->type = v.bit_width ? bitfield_type(p, v.type, v.bit_width) : type_unqualified(ts, v.type);
	t->qtype = v.type;
	t->bit_offset = v.bit_offset;
	t->bit_width = v.bit_width;
	return true;
}

/*
 * Write `value` (converted to the target type) to the target. Returns the
 * value of the assignment: `value`, or for a bit-field the truncated bits.
 */
static struct value assign_to(struct parser *p, struct target *t, struct value value)
{
	if (t->bit_width) {
		char x[48], y[48];
		type_id decl = type_unqualified(&p->types, t->qtype);
		struct value c = convert(p, value, decl);
		pin(p, c.node);
		store_bitfield(p, t->addr, t->qtype, t->bit_offset, t->bit_width, c);
		unpin(p, c.node);
		struct value r = bitfield_truncate(p, c, decl, t->bit_width);
		if (is_imm(c) && is_imm(value) && convert(p, r, decl).imm != c.imm)
			warning_at(p, value.begin, value.end - value.begin,
				   "implicit truncation from '%s' to bit-field changes value from %s to %s",
				   tname(p, value.type, NULL), imm_text(p, value.type, value.imm, x), imm_text(p, r.type, r.imm, y));
		r.begin = value.begin;
		r.end = value.end;
		return r;
	}
	if (t->var >= 0)
		bind(p, (u32)t->var, value.node, value.imm, true);
	else
		store_to(p, t->addr, t->qtype, value);
	return value;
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

static bool atomic_update(struct parser *p, const struct target *t, struct value rhs, struct token tok,
			  enum token_type op, bool postfix, struct value *out);

/* ++x, --x, x++, x--: x = x +/- 1; the value is the new or the old one. */
static bool increment(struct parser *p, struct value *v, struct token op_tok, bool postfix)
{
	struct types *ts = &p->types;
	bool is_inc = op_tok.type == TOKEN_PLUS_PLUS;
	if (!type_is_arith(ts, v->type) && !type_is_pointer(ts, v->type)) {
		error_value(p, *v, "cannot %s value of type '%s'", is_inc ? "increment" : "decrement", tname(p, v->type, NULL));
		return false;
	}
	struct target t;
	if (!require_modifiable(p, *v, &t))
		return false;

	if (is_atomic_type(p, t.qtype)) {
		struct value one = imm_value(TY_INT, 1, op_tok.offset, op_tok.offset + op_tok.length, 0);
		enum token_type op = t.type == TY_BOOL ? (is_inc ? TOKEN_PIPE : TOKEN_HAT)
						      : (is_inc ? TOKEN_PLUS : TOKEN_MINUS);
		pin(p, t.addr);
		bool ok = atomic_update(p, &t, one, op_tok, op, postfix, v);
		unpin(p, t.addr);
		if (ok)
			v->flags = V_EFFECT;
		return ok;
	}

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
	struct value stored = assign_to(p, &t, next);
	unpin(p, next.node);
	if (stored.node != next.node) {
		pin(p, stored.node);
		discard(p, next);
		unpin(p, stored.node);
	}
	next = stored;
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

/* A new VLA length; `count` (TY_ULONG) is pinned by the table. */
static u32 new_vla(struct parser *p, struct value count, bool known)
{
	if (p->nvlas == p->capvlas) {
		p->capvlas = p->capvlas ? p->capvlas * 2 : 8;
		p->vlas = xrealloc(p->vlas, p->capvlas * sizeof(*p->vlas));
	}
	pin(p, count.node);
	p->vlas[p->nvlas] = (struct vla_length) { .count = count, .known = known, .proto_depth = p->proto_depth };
	return p->nvlas++;
}

/* The number of elements of VLA type `t`. */
static struct value vla_count(struct parser *p, type_id t)
{
	const struct type *ty = type_get(&p->types, t);
	if (ty->nparams != p->vla_serial || ty->count >= p->nvlas || !p->vlas[ty->count].known)
		return imm_value(TY_ULONG, 1, 0, 0, 0); /* a prototype's `[*]` or `[n]`: never needed */
	struct value v = p->vlas[ty->count].count;
	v.flags = 0;
	return v;
}

static struct value array_count(struct parser *p, struct value v)
{
	const struct type *t = type_get(&p->types, v.type);
	if (t->flags & TF_VLA)
		return vla_count(p, v.type);
	return imm_value(TY_ULONG, t->count - !!(v.flags & V_STRING), v.begin, v.end, V_ICE);
}

/* A conditional's length follows the same incoming edges as its pointer. */
static ir_ref string_choice_length(struct parser *p, ir_ref ptr)
{
	struct ir *ir = &p->ir;
	const struct ir_node *n = ir_node(ir, ptr);
	if (n->op == NODE_GLOBAL) {
		type_id t = p->globals[(u32)n->u.value].type;
		return ir_const(ir, IR_I64, type_get(&p->types, t)->count - 1);
	}
	/* Only conditionals combining literal-derived pointers carry the flag. */
	ir_ref ctrl = ir_in(ir, ptr, 0);
	ir_ref lengths[2];
	lengths[0] = string_choice_length(p, ir_in(ir, ptr, 1));
	pin(p, lengths[0]);
	lengths[1] = string_choice_length(p, ir_in(ir, ptr, 2));
	unpin(p, lengths[0]);
	return ir_phi_simplify(ir, ir_phi(ir, ctrl, IR_I64, 2, lengths));
}

/* Preserve the array bound before the usual array-to-pointer conversion. */
static bool slice_array_parts(struct parser *p, type_id to, struct value v, struct value parts[2])
{
	struct types *ts = &p->types;
	bool choice = v.flags & V_STRING_CHOICE;
	if (!choice && (!type_is_array(ts, v.type) || !type_is_complete(ts, v.type)))
		return false;
	type_id from = type_base(ts, v.type), elem = type_base(ts, to);
	bool literal = v.flags & (V_STRING | V_STRING_CHOICE);
	u8 quals = type_get(ts, from)->quals | (literal ? Q_CONST : 0);
	type_id src = type_unqualified(ts, from), dst = type_unqualified(ts, elem);
	bool byte_string = literal && src == TY_CHAR && (dst == TY_SCHAR || dst == TY_UCHAR);
	if ((quals & ~type_get(ts, elem)->quals) || (src != dst && !byte_string))
		return false;
	if (choice) {
		ir_ref length = string_choice_length(p, v.node);
		parts[1] = from_node(p, length, TY_ULONG, v.begin, v.end, 0);
	} else {
		parts[1] = array_count(p, v);
	}
	rvalue(p, &v);
	v.type = type_pointer(ts, elem);
	parts[0] = v;
	return true;
}

/* sizeof(t) as a value: a constant, or computed at run time for a VLA (C11 6.5.3.4p2). */
static struct value size_value(struct parser *p, type_id t, u32 begin, u32 end)
{
	struct types *ts = &p->types;
	const struct type *ty = type_get(ts, t);
	if (!(ty->flags & TF_VLA))
		return imm_value(TY_ULONG, ty->size, begin, end, V_ICE);
	struct value elem = size_value(p, type_base(ts, t), begin, end);
	struct value n = vla_count(p, t);
	pin(p, elem.node);
	struct token op = { begin, end - begin, TOKEN_STAR };
	combine(p, TOKEN_STAR, &n, elem, op);
	unpin(p, elem.node);
	n.begin = begin;
	n.end = end;
	n.flags = 0;
	return n;
}

static bool is_vla(struct parser *p, type_id t)
{
	return type_get(&p->types, t)->flags & TF_VLA;
}

/* ptr +/- idx, scaled by the size of the pointee (C11 6.5.6). */
static struct value pointer_add(struct parser *p, struct value ptr, struct value idx, bool negate, struct token op_tok)
{
	struct types *ts = &p->types;
	type_id pointee = type_base(ts, ptr.type);
	u32 size = type_get(ts, pointee)->size;
	u32 begin = ptr.begin < idx.begin ? ptr.begin : idx.begin, end = ptr.end > idx.end ? ptr.end : idx.end;

	if (type_kind(ts, pointee) == TY_FUNCTION) {
		error_at(p, begin, end - begin, "arithmetic on a pointer to the function type '%s'", tname(p, pointee, NULL));
		size = 1;
	} else if (type_is_void(ts, pointee)) {
		warning_at(p, op_tok.offset, op_tok.length, "arithmetic on a pointer to void is a GNU extension");
		size = 1;
	} else if (!type_is_complete(ts, pointee)) {
		error_at(p, begin, end - begin, "arithmetic on a pointer to an incomplete type '%s'", tname(p, pointee, NULL));
		size = 1;
	}

	pin(p, ptr.node);
	struct value off = convert(p, idx, type_is_signed(ts, idx.type) ? TY_LONG : TY_ULONG);
	struct value r;
	if (is_vla(p, pointee)) {
		/* The element size is only known at run time. */
		pin(p, off.node);
		struct value sz = size_value(p, pointee, begin, end);
		unpin(p, off.node);
		off.type = TY_ULONG;
		combine(p, TOKEN_STAR, &off, sz, op_tok);
		pin(p, off.node);
		ir_ref base = materialize(p, ptr);
		unpin(p, off.node);
		ir_ref n = ir_binary(&p->ir, negate ? NODE_SUB : NODE_ADD, base, materialize(p, off));
		r = from_node(p, n, ptr.type, begin, end, 0);
	} else if (is_imm(off)) {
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
		if (m->symbol == MEMBER_ANONYMOUS || m->symbol == MEMBER_UNNAMED || !m->name_length)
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
				error_tok(p, op, "member reference type '%s' is not a pointer; did you mean to use '.'?", tname(p, out->type, NULL));
			else
				error_value(p, *out, "member reference type '%s' is not a pointer to a structure or union", tname(p, out->type, NULL));
			return false;
		}
		rec = type_base(ts, out->type);
		addr = materialize(p, *out);
	} else {
		if (!type_is_record(ts, out->type)) {
			if (type_is_pointer(ts, out->type) && type_is_record(ts, type_base(ts, out->type)))
				error_tok(p, op, "member reference type '%s' is a pointer; did you mean to use '->'?", tname(p, out->type, NULL));
			else
				error_value(p, *out, "member reference base type '%s' is not a structure or union", tname(p, out->type, NULL));
			return false;
		}
		rec = out->type;
		addr = (out->flags & V_LVAL) ? out->addr : out->node;
	}
	if (!type_is_complete(ts, rec)) {
		error_value(p, *out, "incomplete definition of type '%s'", tname(p, rec, NULL));
		return false;
	}

	u32 offset;
	const struct member *m = type_member(ts, rec, member_symbol(p, rec, name), &offset);
	if (!m) {
		const struct member *s = similar_member(p, rec, name);
		if (s) {
			error_tok(p, name, "no member named '%.*s' in '%s'; did you mean '%.*s'?", TOK(p, name), tname(p, rec, NULL),
				  (int)s->name_length, p->lex.source + s->name_offset);
			note_at(p, s->name_offset, s->name_length, "'%.*s' declared here", (int)s->name_length,
				p->lex.source + s->name_offset);
		} else {
			error_tok(p, name, "no member named '%.*s' in '%s'", TOK(p, name), tname(p, rec, NULL));
		}
		return false;
	}
	/* The member's type carries the qualifiers of the structure. */
	type_id mt = type_qualified(ts, m->type, type_get(ts, rec)->quals);
	u32 begin = out->begin;
	*out = lvalue_at(offset_addr(p, addr, offset), mt, begin, name.offset + name.length);
	if (m->flags & MF_BITFIELD) {
		out->bit_offset = m->bit_offset;
		out->bit_width = m->bit_width;
	}
	return true;
}

static struct value slice_field(struct parser *p, struct value slice, bool length)
{
	struct types *ts = &p->types;
	type_id t = length ? TY_ULONG : type_pointer(ts, type_base(ts, slice.type));
	t = type_qualified(ts, t, type_get(ts, slice.type)->quals);
	ir_ref addr = slice.flags & V_LVAL ? slice.addr : slice.node;
	return load_scalar(p, offset_addr(p, addr, length ? 8 : 0), t, slice.begin, slice.end);
}

/* The caller pins any operands it will use after the check. */
static void check_slice_bound(struct parser *p, struct value lhs, enum token_type op,
			      struct value rhs, struct token tok)
{
	combine(p, op, &lhs, rhs, tok);
	ir_ref pass, fail;
	branch(p, lhs, &pass, &fail);
	if (live(fail))
		ir_trap(&p->ir, fail, p->mem);
	p->ctrl = pass;
}

/* Widen bounds to size_t while rejecting negative signed values. */
static struct value slice_bound(struct parser *p, struct value v, struct token tok)
{
	if (type_is_signed(&p->types, v.type)) {
		pin(p, v.node);
		struct value zero = imm_value(v.type, 0, v.begin, v.end, V_ICE);
		check_slice_bound(p, v, TOKEN_GREATER_EQ, zero, tok);
		unpin(p, v.node);
	}
	return convert(p, v, TY_ULONG);
}

/* An eXtended C half-open range. A pointer needs an explicit upper bound. */
static bool parse_slice_range(struct parser *p, struct value *out, struct value low,
			      struct token open, bool array, struct value count)
{
	struct types *ts = &p->types;
	bool slice = type_kind(ts, out->type) == TY_SLICE;
	ir_ref base = out->flags & V_LVAL ? out->addr : out->node;
	struct value high;
	bool omitted = match_peek(p, TOKEN_RSQUARE);
	bool ok;
	pin(p, base);
	pin(p, low.node);
	if (omitted) {
		ok = array || slice;
		if (slice)
			high = slice_field(p, *out, true);
		else if (array)
			high = count;
		else
			error_tok(p, p->tok, "slice range on a pointer requires an upper bound");
	} else {
		ok = parse_expression(p, &high);
		if (ok)
			rvalue(p, &high);
	}
	unpin(p, low.node);
	unpin(p, base);
	if (!ok || !expect_closing(p, TOKEN_RSQUARE, "']'", open))
		return false;
	if (!type_is_integer(ts, low.type) || !type_is_integer(ts, high.type)) {
		error_tok(p, open, "slice range bounds must have integer type");
		return false;
	}
	if (!slice && !type_is_pointer(ts, out->type)) {
		error_value(p, *out, "slice range requires an array, pointer, or slice");
		return false;
	}
	type_id elem = type_base(ts, out->type);
	if (!type_is_complete(ts, elem) || type_is_vm(ts, elem)
			|| type_kind(ts, elem) == TY_FUNCTION || type_is_void(ts, elem)) {
		error_value(p, *out, "slice element type must be a complete, fixed-size object type");
		return false;
	}
	pin(p, base);
	pin(p, low.node);
	high = slice_bound(p, high, open);
	pin(p, high.node);
	unpin(p, low.node);
	low = slice_bound(p, low, open);
	pin(p, low.node);
	check_slice_bound(p, low, TOKEN_LESS_EQ, high, open);
	if (!omitted && (array || slice)) {
		struct value length = slice ? slice_field(p, *out, true) : count;
		check_slice_bound(p, high, TOKEN_LESS_EQ, length, open);
	}
	struct value ptr = slice ? slice_field(p, *out, false) : *out;
	ptr = pointer_add(p, ptr, low, false, open);
	pin(p, ptr.node);
	unpin(p, low.node);
	unpin(p, high.node);
	unpin(p, base);
	combine(p, TOKEN_MINUS, &high, low, open);
	type_id t = type_slice(ts, elem);
	*out = make_slice(p, t, ptr, high, out->begin, prev_end(p), out->flags | low.flags | high.flags);
	unpin(p, ptr.node);
	ir_kill_if_unused(&p->ir, base);
	return true;
}

/* `base[index]` is `*(base + index)` (C11 6.5.2.1). */
static bool parse_subscript(struct parser *p, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	advance(p);
	bool slice = type_kind(ts, out->type) == TY_SLICE;
	type_id source_type = out->type;
	u8 source_flags = out->flags;
	if (!slice)
		rvalue(p, out);
	struct value idx;
	ir_ref base_ref = out->flags & V_LVAL ? out->addr : out->node;
	pin(p, base_ref);
	bool ok = true;
	if (match_peek(p, TOKEN_COLON) && extended_file(p, file_at(p, open.offset)))
		idx = imm_value(TY_ULONG, 0, open.offset, open.offset + 1, V_ICE);
	else
		ok = parse_expression(p, &idx);
	if (ok)
		rvalue(p, &idx);
	unpin(p, base_ref);
	if (!ok) {
		discard(p, *out);
		return false;
	}
	if (match_peek(p, TOKEN_COLON) && extended_file(p, file_at(p, open.offset))) {
		advance(p);
		bool array = type_is_array(ts, source_type) && type_is_complete(ts, source_type);
		struct value count = { 0 };
		if (array) {
			struct value source = *out;
			source.type = source_type;
			source.flags = source_flags;
			count = array_count(p, source);
		}
		if (source_flags & V_STRING) {
			type_id elem = type_qualified(ts, type_base(ts, out->type), Q_CONST);
			out->type = type_pointer(ts, elem);
		}
		return parse_slice_range(p, out, idx, open, array, count);
	}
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
	if (!slice && !type_is_pointer(ts, base.type)) {
		error_value(p, base, "subscripted value is not an array or pointer ('%s' invalid)", tname(p, base.type, NULL));
		return false;
	}
	if (!type_is_integer(ts, idx.type)) {
		error_value(p, idx, "array subscript is not an integer");
		return false;
	}
	if (slice) {
		pin(p, base_ref);
		idx = slice_bound(p, idx, open);
		pin(p, idx.node);
		struct value length = slice_field(p, base, true);
		check_slice_bound(p, idx, TOKEN_LESS_THAN, length, open);
		base = slice_field(p, base, false);
		unpin(p, idx.node);
		unpin(p, base_ref);
		if (base.node != base_ref && idx.node != base_ref)
			ir_kill_if_unused(&p->ir, base_ref);
	}
	type_id elem = type_base(ts, base.type);
	if (type_is_void(ts, elem) || !type_is_complete(ts, elem)) {
		error_value(p, base, "subscript of pointer to incomplete type '%s'", tname(p, elem, NULL));
		return false;
	}
	u32 begin = out->begin;
	struct value addr = pointer_add(p, base, idx, false, open);
	*out = lvalue_at(materialize(p, addr), elem, begin, prev_end(p));
	return true;
}

/* A function call (C11 6.5.2.2). */
/* The scalar fields of an aggregate at `base` (for the target's classification). */
static void add_fields(struct parser *p, type_id t, u32 base)
{
	struct types *ts = &p->types;
	t = type_unqualified(ts, t);
	if (type_is_array(ts, t)) {
		type_id e = type_base(ts, t);
		u32 size = type_get(ts, e)->size, n = type_get(ts, t)->count;
		for (u32 i = 0; i < n; i++)
			add_fields(p, e, base + i * size);
	} else if (type_is_record(ts, t)) {
		const struct type *rt = type_get(ts, t);
		for (u32 i = 0; i < rt->nmembers; i++) {
			const struct member *m = &ts->members[rt->members + i];
			if (m->symbol == MEMBER_UNNAMED && !m->bit_width)
				continue;
			add_fields(p, m->type, base + m->offset);
		}
	} else if (type_is_scalar(ts, t)) {
		ir_add_field(&p->ir, base, irt(p, t));
	}
}

/* How a value of C type `t` is passed, for the target. */
static struct ir_arg arg_of(struct parser *p, type_id t)
{
	struct types *ts = &p->types;
	if (type_is_void(ts, t))
		return (struct ir_arg) { .kind = IR_PASS_VOID };
	if (!type_is_record(ts, t))
		return (struct ir_arg) { .kind = IR_PASS_SCALAR, .type = irt(p, t),
			.is_unsigned = type_is_integer(ts, t) && !type_is_signed(ts, t) };
	const struct type *ty = type_get(ts, t);
	struct ir_arg a = { .kind = IR_PASS_AGGREGATE, .size = ty->size, .align = ty->align ? ty->align : 1 };
	a.fields = p->ir.nfields;
	if (ty->size <= 16)
		add_fields(p, t, 0);
	a.nfields = p->ir.nfields - a.fields;
	return a;
}

/* A signature: result `ret`, and the C types of the `n` parameters/arguments. */
static u32 make_sig(struct parser *p, type_id ret, u32 n, const type_id *types, u32 nfixed, bool variadic)
{
	struct ir_sig sig = { .nparams = n, .nfixed = nfixed, .variadic = variadic };
	sig.ret = arg_of(p, ret);
	sig.sret = sig.ret.kind == IR_PASS_AGGREGATE;
	sig.params = p->ir.nargs;
	for (u32 i = 0; i < n; i++)
		ir_add_arg(&p->ir, arg_of(p, types[i]));
	sig.params = p->ir.nargs - n;
	return ir_add_sig(&p->ir, sig);
}

/*
 * A call to sqrt/sqrtf (the library's, with its prototype): the
 * instruction, and the call only when the result is NaN (a negative
 * argument: the library sets errno), as GCC does.
 */
static bool builtin_sqrt(struct parser *p, i32 callee_ent, type_id ret, u32 nargs, const struct value *args)
{
	struct types *ts = &p->types;
	if (p->opt->no_builtin || callee_ent < 0 || nargs != 1 || p->ents[callee_ent].kind != ENT_FUNCTION
			|| p->ents[callee_ent].global < 0)
		return false;
	u32 gi = (u32)p->ents[callee_ent].global;
	if (p->globals[gi].is_static)
		return false;
	const struct ir_symbol *sym = &p->symbols[p->globals[gi].symbol];
	bool d = sym->length == 4 && !memcmp(sym->name, "sqrt", 4), f = sym->length == 5 && !memcmp(sym->name, "sqrtf", 5);
	type_id want = d ? TY_DOUBLE : TY_FLOAT;
	return (d || f) && type_unqualified(ts, ret) == want && type_unqualified(ts, args[0].type) == want;
}

/* Squares and sums of nonnegative values cannot incur sqrt's domain error.
 * NaNs still propagate through the hardware instruction. Bound the walk over
 * shared arithmetic DAGs. */
static bool sqrt_domain_ok(const struct ir *ir, ir_ref x, u32 *budget)
{
	if (!*budget)
		return false;
	(*budget)--;
	const struct ir_node *n = ir_node(ir, x);
	switch (n->op) {
	case NODE_CONST:
		return ir_float_value(n->type, n->u.value) >= 0;
	case NODE_FMUL:
		return ir_in(ir, x, 0) == ir_in(ir, x, 1);
	case NODE_FADD:
		return sqrt_domain_ok(ir, ir_in(ir, x, 0), budget) && sqrt_domain_ok(ir, ir_in(ir, x, 1), budget);
	case NODE_UITOFP:
	case NODE_FSQRT:
		return true;
	default:
		return false;
	}
}

static ir_ref emit_sqrt(struct parser *p, ir_ref callee, u32 sig, ir_ref x, struct ctype t)
{
	u32 budget = 16;
	if (sqrt_domain_ok(&p->ir, x, &budget))
		return ir_unary(&p->ir, NODE_FSQRT, t, x);
	pin(p, callee);
	pin(p, x);
	ir_ref r = ir_unary(&p->ir, NODE_FSQRT, t, x);
	pin(p, r);
	ir_ref ok = ir_binary(&p->ir, NODE_FEQ, r, r); /* (false only for NaN) */
	ir_ref iff = ir_if(&p->ir, p->ctrl, ok);
	ir_ref fast = ir_cproj(&p->ir, iff, 0), slow = ir_cproj(&p->ir, iff, 1);
	pin(p, fast);
	ir_ref call = ir_call(&p->ir, slow, p->mem, callee, sig, 1, &x);
	ir_ref cs[2] = { fast, ir_proj(&p->ir, call, 0, IR_CTRL) };
	ir_ref region = ir_region(&p->ir, 2, cs);
	unpin(p, fast);
	ir_ref mems[2] = { p->mem, ir_proj(&p->ir, call, 1, IR_MEM) };
	ir_ref mem = ir_phi(&p->ir, region, IR_MEM, 2, mems);
	ir_ref vals[2] = { r, ir_proj(&p->ir, call, 2, t) };
	ir_ref v = ir_phi(&p->ir, region, t, 2, vals);
	unpin(p, r);
	unpin(p, x);
	unpin(p, callee);
	p->ctrl = region;
	set_mem(p, mem);
	return v;
}

static bool parse_call(struct parser *p, struct value *out)
{
	struct types *ts = &p->types;
	struct token open = p->tok;
	i32 callee_ent = out->var ? (i32)out->var - 1 : -1;
	advance(p);
	rvalue(p, out);

	if (out->node && ir_node(&p->ir, out->node)->op == NODE_GLOBAL &&
	    p->globals[ir_node(&p->ir, out->node)->u.value].interrupt) {
		error_value(p, *out, "interrupt handler cannot be called as an ordinary function");
		skip_to_rparen(p);
		match(p, TOKEN_RPAREN);
		return false;
	}

	if (!type_is_pointer(ts, out->type) || type_kind(ts, type_base(ts, out->type)) != TY_FUNCTION) {
		error_value(p, *out, "called object type '%s' is not a function or function pointer", tname(p, out->type, NULL));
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
		error_value(p, *out, "calling function with incomplete return type '%s'", tname(p, ret, NULL));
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
			if (prototyped && n < nparams) {
				type_id pt = ts->params[params + n];
				if (!convert_implicit(p, &v, pt, CONV_ARG))
					ok = false;
			} else {
				rvalue(p, &v);
				if (type_is_float(ts, v.type) && irt(p, v.type).bits == 32)
					v = convert(p, v, TY_DOUBLE); /* default argument promotions */
				else if (type_is_integer(ts, v.type))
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
		type_id stack_types[8] = { 0 };
		type_id *types = n <= 8 ? stack_types : xmalloc(n * sizeof(*types));
		for (u32 i = 0; i < n; i++)
			types[i] = args[i].type;
		/* Calls without a prototype may reach a variadic function: say so (the target may care). */
		u32 sig = make_sig(p, ret, n, types, prototyped ? nparams : 0, variadic || !prototyped);
		if (types != stack_types)
			free(types);
		ir_ref callee = out->node ? out->node : materialize(p, *out);
		const struct ir_saved *inl = NULL;
		if (callee_ent >= 0 && prototyped && !variadic && n == nparams && p->ents[callee_ent].kind == ENT_FUNCTION
				&& p->ents[callee_ent].global >= 0 && ir_node(&p->ir, callee)->op == NODE_GLOBAL) {
			u32 g = (u32)p->ents[callee_ent].global;
			inl = graph_of(p, g);
			if (p->opt->note_call && !p->globals[g].is_static)
				p->opt->note_call(p->opt->project_ctx, p->symbols[g].name, p->symbols[g].length);
		}
		ir_ref ic, im, iv;
		if (inl && ir_inline(&p->ir, inl, p->ctrl, p->mem, n + extra, nodes, &ic, &im, &iv)) {
			/* the function's body, here */
			if (nodes != stack_nodes)
				free(nodes);
			p->ctrl = ic;
			set_mem(p, im);
			if (extra)
				result.node = sret;
			else if (!type_is_void(ts, ret))
				result.node = iv;
		} else if (!extra && builtin_sqrt(p, callee_ent, ret, n, args)) {
			result.node = emit_sqrt(p, callee, sig, nodes[0], irt(p, ret));
			if (nodes != stack_nodes)
				free(nodes);
		} else {
		ir_ref call = ir_call(&p->ir, p->ctrl, p->mem, callee, sig, n + extra, nodes);
		if (nodes != stack_nodes)
			free(nodes);
		p->ctrl = ir_proj(&p->ir, call, 0, IR_CTRL);
		set_mem(p, ir_proj(&p->ir, call, 1, IR_MEM));
		if (extra)
			result.node = sret;
		else if (!type_is_void(ts, ret))
			result.node = ir_proj(&p->ir, call, 2, irt(p, ret));
		}
	} else if (ok && type_is_record(ts, ret)) {
		const struct type *rt = type_get(ts, ret);
		result.node = ir_slot(&p->ir, rt->size ? rt->size : 1, rt->align);
	}
	unpin(p, out->node);
	pin(p, result.node); /* (an inlined function may return an argument itself) */
	for (u32 i = 0; i < n; i++) {
		unpin(p, args[i].node);
		discard(p, args[i]);
	}
	unpin(p, result.node);
	if (args != stack_args)
		free(args);
	discard(p, *out);
	*out = result;
	return ok;
}

static bool parse_postfix_tail(struct parser *p, struct value *out)
{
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

static bool parse_postfix(struct parser *p, struct value *out)
{
	return parse_primary(p, out) && parse_postfix_tail(p, out);
}

/* sizeof expr, sizeof(type), _Alignof(type). */
static bool parse_sizeof(struct parser *p, struct value *out, struct token kw)
{
	bool is_align = kw.type == TOKEN_ALIGNOF;
	type_id t;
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
			if (match_peek(p, TOKEN_LCURLY)) {
				/* sizeof (type){ ... }: the operand is a compound literal. */
				restore_lex(p, s);
				have = false;
			}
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
		if (v.bit_width) {
			error_at(p, kw.offset, prev_end(p) - kw.offset, "invalid application of '%.*s' to bit-field", TOK(p, kw));
			return false;
		}
		t = v.type;
	}

	u32 len = prev_end(p) - kw.offset;
	if (type_kind(&p->types, t) == TY_FUNCTION) {
		error_at(p, kw.offset, len, "invalid application of '%.*s' to a function type", TOK(p, kw));
		return false;
	}
	if (!type_is_complete(&p->types, t)) {
		error_at(p, kw.offset, len, "invalid application of '%.*s' to an incomplete type '%s'",
			 TOK(p, kw), tname(p, t, NULL));
		return false;
	}
	const struct type *ty = type_get(&p->types, t);
	if (!is_align && is_vla(p, t)) {
		*out = size_value(p, t, kw.offset, prev_end(p));
		return true;
	}
	*out = imm_value(TY_ULONG, is_align ? ty->align : ty->size, kw.offset, prev_end(p), V_ICE);
	return true;
}

static bool parse_unary(struct parser *p, struct value *out)
{
	struct token t = p->tok;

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
			error_at(p, begin, end - begin, "invalid argument type '%s' to unary expression", tname(p, v.type, NULL));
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
					   imm_text(p, pt, r, x), tname(p, pt, NULL));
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
				 tname(p, v.type, NULL));
			discard(p, v);
			return false;
		}
		if (v.bit_width) {
			error_at(p, t.offset, v.end - t.offset, "address of bit-field requested");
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
				 tname(p, v.type, NULL));
			discard(p, v);
			return false;
		}
		type_id pointee = type_base(&p->types, v.type);
		if (type_is_void(&p->types, pointee)) {
			warning_at(p, t.offset, v.end - t.offset, "ISO C does not allow indirection on operand of type '%s'",
				   tname(p, v.type, NULL));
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
struct init_list;
static bool parse_initializer(struct parser *p, type_id *t, struct init_list *l);
static void emit_compound_literal(struct parser *p, type_id *t, struct token open, struct value *out, bool *ok);

/*
 * `(type){ initializers }`: an unnamed object, automatic in a function
 * (a stack slot), static at file scope (C11 6.5.2.5).
 */
static bool parse_compound_literal(struct parser *p, type_id t, struct token open, struct value *out)
{
	struct types *ts = &p->types;
	if (type_kind(ts, t) == TY_FUNCTION) {
		error_at(p, open.offset, prev_end(p) - open.offset, "compound literal has function type '%s'", tname(p, t, NULL));
		skip_group(p);
		return false;
	}
	if (!type_is_complete(ts, t) && !type_is_array(ts, t)) {
		error_at(p, open.offset, prev_end(p) - open.offset, "variable has incomplete type '%s'", tname(p, t, NULL));
		skip_group(p);
		return false;
	}
	if (is_vla(p, t)) {
		error_at(p, open.offset, prev_end(p) - open.offset, "compound literal cannot be of variable-length array type");
		skip_group(p);
		return false;
	}
	bool ok = true;
	emit_compound_literal(p, &t, open, out, &ok);
	return ok;
}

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
	if (!parse_type_name(p, &t) || !expect_closing(p, TOKEN_RPAREN, "')'", open))
		return false;
	if (match_peek(p, TOKEN_LCURLY))
		return parse_compound_literal(p, t, open, out) && parse_postfix_tail(p, out);
	struct value v;
	if (!parse_cast(p, &v))
		return false;
	if (type_kind(&p->types, t) == TY_SLICE) {
		if (!convert_implicit(p, &v, t, CONV_INIT)) {
			discard(p, v);
			return false;
		}
		v.begin = open.offset;
		*out = v;
		return true;
	}
	rvalue(p, &v);

	bool to_void = type_kind(&p->types, t) == TY_VOID;
	if (!to_void && !type_is_scalar(&p->types, t)) {
		error_at(p, open.offset, v.end - open.offset, "used type '%s' where arithmetic or pointer type is required",
			 tname(p, t, NULL));
		discard(p, v);
		return false;
	}
	if (!to_void && !type_is_scalar(&p->types, v.type)) {
		error_at(p, open.offset, v.end - open.offset, "operand of type '%s' where arithmetic or pointer type is required",
			 tname(p, v.type, NULL));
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
			 tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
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
					   tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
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
					   imm_text(p, t, r, v), tname(p, t, NULL));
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
				 tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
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
		if (is_vla(p, pl)) {
			pin(p, diff);
			struct value sz = size_value(p, pl, begin, end);
			unpin(p, diff);
			diff = ir_binary(&p->ir, NODE_SDIV, diff, materialize(p, sz));
		} else if (size > 1) {
			diff = ir_binary(&p->ir, NODE_SDIV, diff, ir_const(&p->ir, IR_I64, size)); /* exact */
		}
		*lhs = from_node(p, diff, TY_LONG, begin, end, 0);
		return;
	}
	if (compare) {
		bool eq = op == TOKEN_DOUBLE_EQ || op == TOKEN_NOT_EQ;
		if (lp && rp) {
			type_id pl = type_unqualified(ts, type_base(ts, lhs->type)), pr = type_unqualified(ts, type_base(ts, rhs.type));
			if (!type_compatible(ts, pl, pr) && !type_is_void(ts, pl) && !type_is_void(ts, pr))
				warning_at(p, begin, end - begin, "comparison of distinct pointer types ('%s' and '%s')",
					   tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
		} else {
			struct value *ptr = lp ? lhs : &rhs, *num = lp ? &rhs : lhs;
			if (!type_is_integer(ts, num->type)) {
				error_at(p, begin, end - begin, "invalid operands to binary expression ('%s' and '%s')",
					 tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
				discard(p, *lhs);
				discard(p, rhs);
				*lhs = imm_value(TY_INT, 0, begin, end, 0);
				return;
			}
			if (!is_null_constant(p, *num))
				warning_at(p, begin, end - begin, "comparison between pointer and integer ('%s' and '%s')",
					   tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
			else if (!eq)
				warning_at(p, begin, end - begin, "ordered comparison between pointer and zero ('%s' and '%s') is an extension",
					   tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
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
		 tname(p, lhs->type, NULL), tname(p, rhs.type, NULL));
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

	if (!type_is_scalar(&p->types, lhs->type)) {
		error_value(p, *lhs, "invalid operand to '%s' of type '%s'", name, tname(p, lhs->type, NULL));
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
			error_value(p, r, "invalid operand to '%s' of type '%s'", name, tname(p, r.type, NULL));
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
		error_value(p, r, "invalid operand to '%s' of type '%s'", name, tname(p, r.type, NULL));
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
	bool xp = type_is_pointer(ts, x.type), yp = type_is_pointer(ts, y.type);
	if (!xp || !yp) {
		struct value num = xp ? y : x;
		if (!is_null_constant(p, num))
			warning_at(p, x.begin, y.end - x.begin, "pointer/integer type mismatch in conditional expression ('%s' and '%s')",
				   tname(p, x.type, NULL), tname(p, y.type, NULL));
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
		warning_at(p, x.begin, y.end - x.begin, "pointer type mismatch ('%s' and '%s')", tname(p, x.type, NULL),
			   tname(p, y.type, NULL));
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
	bool x_string = ok && (x.flags & (V_STRING | V_STRING_CHOICE));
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
	bool y_string = ok && (y.flags & (V_STRING | V_STRING_CHOICE));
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
			 tname(p, x.type, NULL), tname(p, y.type, NULL));
		discard(p, x);
		discard(p, y);
		conditional_cleanup(p, &then, &entry, mark);
		return false;
	}

	u8 ice = c.flags & x.flags & y.flags & V_ICE;
	u8 effect = (c.flags | x.flags | y.flags) & V_EFFECT;
	u8 string = x_string && y_string && x.type == y.type ? V_STRING_CHOICE : 0;
	if (constant) {
		struct value chosen = c.imm ? x : y;
		/* With value numbering both arms may be the same node: keep the chosen one alive. */
		pin(p, chosen.node);
		discard(p, c.imm ? y : x);
		unpin(p, chosen.node);
		*out = convert(p, chosen, t);
		out->begin = begin;
		out->end = y.end;
		out->flags = (u8)(effect | string | (ice && (out->flags & V_ICE) ? V_ICE : 0));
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
			struct ctype repr = type_kind(&p->types, t) == TY_SLICE ? IR_I64 : irt(p, t);
			result = ir_phi_simplify(&p->ir, ir_phi(&p->ir, p->ctrl, repr, 2, vals));
		} else {
			result = nlive == 1 && order[0] == 0 ? xn : yn;
		}
		*out = from_node(p, result, t, begin, y.end, effect | string);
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
static bool atomic_update(struct parser *p, const struct target *t, struct value rhs, struct token tok,
			  enum token_type op, bool postfix, struct value *out)
{
	struct types *ts = &p->types;
	struct ir *ir = &p->ir;
	struct ctype it = irt(p, t->type);
	bool ptr = type_is_pointer(ts, t->type), integer = type_is_integer(ts, rhs.type);
	u8 rmw = op == TOKEN_PLUS ? AT_ADD : op == TOKEN_MINUS ? AT_SUB :
		 op == TOKEN_AND ? AT_AND : op == TOKEN_PIPE ? AT_OR : op == TOKEN_HAT ? AT_XOR : AT_LOAD;
	bool fast = rmw != AT_LOAD && integer && (!ptr || rmw == AT_ADD || rmw == AT_SUB) &&
		    (t->type != TY_BOOL || (rmw >= AT_AND && rmw <= AT_XOR && rhs.type == TY_BOOL) ||
		     tok.type == TOKEN_PLUS_PLUS || tok.type == TOKEN_MINUS_MINUS);
	if (!live(p->ctrl)) {
		*out = imm_value(t->type, 0, rhs.begin, rhs.end, 0);
		if (ptr && integer && (op == TOKEN_PLUS || op == TOKEN_MINUS))
			*out = pointer_add(p, *out, rhs, op == TOKEN_MINUS, tok);
		else
			combine(p, op, out, rhs, tok);
		return convert_implicit(p, out, t->type, CONV_ASSIGN);
	}
	if (fast) {
		if (ptr) {
			struct value zero = imm_value(t->type, 0, rhs.begin, rhs.end, 0);
			rhs = pointer_add(p, zero, rhs, false, tok);
		} else {
			rhs = convert(p, rhs, t->type);
		}
		ir_ref delta = materialize(p, rhs);
		if (!postfix)
			pin(p, delta);
		ir_ref r = atomic_effect(p, ir_atomic_desc(rmw, it.bits / 8, MO_SEQ_CST),
					 t->addr, delta, IR_NONE, it);
		if (!postfix) {
			unpin(p, delta);
			r = ir_binary(ir, atomic_binary(rmw), r, delta);
		}
		*out = from_node(p, r, t->type, rhs.begin, rhs.end, V_EFFECT);
		return true;
	}

	/* Promotions and arithmetic without a hardware RMW operation use a
	 * compare-exchange retry loop. Evaluate the right-hand operand once. */
	pin(p, rhs.node);
	ir_ref expected = ir_slot(ir, it.bits / 8, it.bits / 8);
	pin(p, expected);
	ir_ref initial = atomic_effect(p, ir_atomic_desc(AT_LOAD, it.bits / 8, MO_RELAXED),
				       t->addr, IR_NONE, IR_NONE, it);
	set_mem(p, ir_store(ir, p->ctrl, p->mem, expected, initial, false));
	ir_ref loop = ir_loop(ir, p->ctrl);
	ir_ref inputs[2] = { p->mem, IR_NONE };
	ir_ref mem = ir_phi(ir, loop, IR_MEM, 2, inputs);
	set_mem(p, mem);
	p->ctrl = loop;
	ir_ref cur = ir_load(ir, loop, mem, expected, it);
	struct value v = from_node(p, cur, t->type, rhs.begin, rhs.end, 0);
	combine(p, op, &v, rhs, tok);
	unpin(p, rhs.node);
	if (!convert_implicit(p, &v, t->type, CONV_ASSIGN)) {
		unpin(p, expected);
		return false;
	}
	ir_ref desired = materialize(p, v);
	if (ptr)
		ir_escape(ir, desired);
	ir_ref result = atomic_effect(p, ir_atomic_desc(AT_CAS, it.bits / 8, MO_SEQ_CST),
				      t->addr, desired, expected, IR_I8);
	unpin(p, expected);
	ir_ref test = ir_if(ir, p->ctrl, result);
	p->ctrl = ir_cproj(ir, test, 0);
	ir_ref retry = ir_cproj(ir, test, 1);
	ir_set_input(ir, loop, 1, retry);
	ir_set_input(ir, mem, 2, p->mem);
	*out = from_node(p, desired, t->type, rhs.begin, rhs.end, V_EFFECT);
	return true;
}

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
	if (ok && (op != TOKEN_ERROR || type_kind(ts, t.type) != TY_SLICE))
		rvalue(p, &rhs);
	if (t.var >= 0)
		unpin(p, lhs.node);
	if (!ok) {
		unpin(p, t.addr);
		return false;
	}

	if (op != TOKEN_ERROR && is_atomic_type(p, t.qtype)) {
		bool updated = atomic_update(p, &t, rhs, op_tok, op, false, out);
		unpin(p, t.addr);
		if (updated) {
			out->begin = lhs.begin;
			out->flags = V_EFFECT;
		}
		return updated;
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
	struct value stored = assign_to(p, &t, rhs);
	unpin(p, rhs.node);
	if (stored.node != rhs.node) {
		pin(p, stored.node);
		discard(p, rhs);
		unpin(p, stored.node);
	}
	unpin(p, t.addr);
	*out = stored;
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
		u8 string = out->flags & (V_STRING | V_STRING_CHOICE) ? V_STRING_CHOICE : 0;
		rvalue(p, out);
		out->begin = begin;
		out->var = 0;
		out->flags = (u8)((out->flags & V_EFFECT) | effect | string); /* not an ICE */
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
	warn_empty_body(p, close, "if statement");
	parse_statement(p);
	struct snapshot then = snapshot_take(p, p->ctrl);

	snapshot_restore(p, &entry);
	p->ctrl = entry.ctrl;
	if (match(p, TOKEN_ELSE))
		parse_statement(p);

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

static struct jump_ctx *innermost_switch(struct parser *p);

/*
 * In unreachable code: can a jump enter the code ahead, up to the end of
 * the enclosing block? (A case label of the current switch, or a label
 * some goto targets.) Over-approximates; only used to decide whether an
 * unreachable loop still needs its header.
 */
static bool label_ahead(struct parser *p)
{
	if (!p->nlabels && !innermost_switch(p))
		return false;
	struct lexer lx = p->lex;
	struct token t = p->tok, prev = { 0 };
	u32 depth = 0;
	bool in_switch = innermost_switch(p) != NULL;
	for (; t.type != TOKEN_END; prev = t, t = lexer_next(&lx)) {
		if (t.type == TOKEN_LCURLY) {
			depth++;
		} else if (t.type == TOKEN_RCURLY) {
			if (depth-- == 0)
				return false;
		} else if ((t.type == TOKEN_CASE || t.type == TOKEN_DEFAULT) && in_switch) {
			return true;
		} else if (t.type == TOKEN_COLON && prev.type == TOKEN_IDENTIFIER) {
			u32 sym = symbols_intern(&p->syms, prev.offset, prev.length);
			if (sym < p->label_of_cap && p->label_of[sym])
				return true;
		}
	}
	return false;
}

static void loop_begin(struct parser *p, struct loop *l)
{
	memset(l, 0, sizeof(*l));
	l->ctx.kind = JUMP_LOOP;
	l->ctx.scope_depth = p->scope_depth;
	l->ctx.outer = p->jumps;
	p->jumps = &l->ctx;

	l->base = p->fn_base;
	l->nphis = p->nents - l->base;
	l->phis = xcalloc(l->nphis ? l->nphis : 1, sizeof(*l->phis));
	/* Unreachable, unless a label inside can be jumped to (goto, case). */
	if (!live(p->ctrl) && !label_ahead(p))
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
	vla_restore(p, j->scope_depth);
	snaplist_add(p, is_break ? &j->breaks : &j->continues, p->ctrl);
	p->ctrl = IR_NONE;
	expect_semicolon(p, is_break ? "after 'break'" : "after 'continue'");
}

/* Case order by value (for the search), under the selector's signedness. */
static bool case_less(const struct case_label *a, const struct case_label *b, bool is_signed)
{
	return is_signed ? a->value < b->value : (u64)a->value < (u64)b->value;
}

/*
 * The dispatch of a switch, built once all its cases are known: a binary
 * search on the case values, with short chains of equality tests at the
 * leaves. The jumps to the cases fill their labels' inputs; the paths that
 * matched nothing are returned (at most 64: they are few, one per leaf).
 */
/* The span of the (sorted) cases idx[0..n), as an unsigned count of values, in the selector's width. */
static u64 case_span(struct parser *p, struct jump_ctx *sw, const u32 *idx, u32 n)
{
	struct ctype t = irt(p, sw->sel_type);
	u64 d = (u64)sw->cases[idx[n - 1]].value - (u64)sw->cases[idx[0]].value;
	if (t.bits < 64)
		d &= (1ull << t.bits) - 1;
	return d;
}

/*
 * A jump table for the cases idx[0..n): one unsigned test of the range
 * (sel - lo <= hi - lo), then an entry per value; the values without a
 * case go to no match.
 */
static void switch_table(struct parser *p, struct jump_ctx *sw, const u32 *idx, u32 n, ir_ref ctrl, ir_ref *nomatch,
			 u32 *nnomatch, u64 span)
{
	struct ctype t = irt(p, sw->sel_type);
	i64 lo = sw->cases[idx[0]].value;
	ir_ref k = ir_const(&p->ir, t, lo);
	ir_ref diff = ir_binary(&p->ir, NODE_SUB, sw->sel, k);
	pin(p, diff);
	ir_ref limit = ir_const(&p->ir, t, ir_normalize(t, (i64)span));
	ir_ref in_range = ir_binary(&p->ir, NODE_ULE, diff, limit);
	ir_ref iff = ir_if(&p->ir, ctrl, in_range);
	ir_ref yes = ir_cproj(&p->ir, iff, 0);
	nomatch[(*nnomatch)++] = ir_cproj(&p->ir, iff, 1);
	unpin(p, diff);
	ir_ref index = t.bits < 64 ? ir_unary(&p->ir, NODE_ZEXT, IR_I64, diff) : diff;

	/* targets: one per case (in order), then "no case" if the range has holes */
	u32 count = (u32)span + 1, hole = n;
	u32 *entries = xmalloc(count * sizeof(*entries));
	for (u32 i = 0; i < count; i++)
		entries[i] = hole;
	for (u32 i = 0; i < n; i++) {
		u64 at = (u64)sw->cases[idx[i]].value - (u64)lo;
		if (t.bits < 64)
			at &= (1ull << t.bits) - 1;
		entries[at] = i;
	}
	bool holes = count > n;
	ir_ref jt = ir_jumptable(&p->ir, yes, index, count, entries, n + (holes ? 1 : 0));
	free(entries);
	for (u32 i = 0; i < n; i++) {
		const struct case_label *c = &sw->cases[idx[i]];
		ir_set_input(&p->ir, c->region, c->slot, ir_cproj(&p->ir, jt, i));
	}
	if (holes)
		nomatch[(*nnomatch)++] = ir_cproj(&p->ir, jt, hole);
}

/* A run of consecutive sorted cases: a table when dense, else single cases. */
struct case_cluster {
	u32 first, n;
	bool table;
};

/* Binary search over clusters cl[0..n); single cases at the leaves are tested in chains of up to 3. */
static void switch_tree(struct parser *p, struct jump_ctx *sw, const u32 *idx, const struct case_cluster *cl, u32 n,
			ir_ref ctrl, ir_ref *nomatch, u32 *nnomatch, bool is_signed)
{
	struct ctype t = irt(p, sw->sel_type);
	if (n == 1 && cl[0].table) {
		switch_table(p, sw, idx + cl[0].first, cl[0].n, ctrl, nomatch, nnomatch, case_span(p, sw, idx + cl[0].first, cl[0].n));
		return;
	}
	if (n <= 3 || *nnomatch >= 60) {
		bool simple = true;
		for (u32 i = 0; i < n; i++)
			simple &= !cl[i].table;
		if (simple || *nnomatch >= 60) {
			for (u32 i = 0; i < n; i++) {
				for (u32 j = 0; j < cl[i].n; j++) {
					const struct case_label *c = &sw->cases[idx[cl[i].first + j]];
					ir_ref k = ir_const(&p->ir, t, c->value);
					ir_ref cmp = ir_binary(&p->ir, NODE_EQ, sw->sel, k);
					ir_ref iff = ir_if(&p->ir, ctrl, cmp);
					ir_set_input(&p->ir, c->region, c->slot, ir_cproj(&p->ir, iff, 0));
					ctrl = ir_cproj(&p->ir, iff, 1);
				}
			}
			nomatch[(*nnomatch)++] = ctrl;
			return;
		}
	}
	u32 mid = n / 2;
	ir_ref k = ir_const(&p->ir, t, sw->cases[idx[cl[mid].first]].value);
	ir_ref cmp = ir_binary(&p->ir, is_signed ? NODE_SLT : NODE_ULT, sw->sel, k);
	ir_ref iff = ir_if(&p->ir, ctrl, cmp);
	ir_ref below = ir_cproj(&p->ir, iff, 0), above = ir_cproj(&p->ir, iff, 1);
	switch_tree(p, sw, idx, cl, mid, below, nomatch, nnomatch, is_signed);
	switch_tree(p, sw, idx, cl + mid, n - mid, above, nomatch, nnomatch, is_signed);
}

static u32 switch_dispatch(struct parser *p, struct jump_ctx *sw, ir_ref *nomatch)
{
	u32 nnomatch = 0;
	if (!live(sw->dispatch)) {
		for (u32 i = 0; i < sw->ncases; i++)
			if (sw->cases[i].region)
				ir_region_remove_input(&p->ir, sw->cases[i].region, sw->cases[i].slot);
		return 0;
	}
	if (!sw->sel) {
		/* a constant selector: straight to its case */
		ir_ref ctrl = sw->dispatch;
		for (u32 i = 0; i < sw->ncases; i++) {
			if (sw->cases[i].value == sw->sel_imm && sw->cases[i].region) {
				ir_set_input(&p->ir, sw->cases[i].region, sw->cases[i].slot, ctrl);
				ctrl = IR_NONE;
			}
		}
		if (ctrl)
			nomatch[nnomatch++] = ctrl;
		return nnomatch;
	}
	bool is_signed = type_is_signed(&p->types, sw->sel_type);
	u32 *idx = xmalloc((sw->ncases + 1) * sizeof(*idx));
	for (u32 i = 0; i < sw->ncases; i++) {
		/* insertion sort: switches are small, and mostly in order already */
		u32 j = i;
		while (j > 0 && case_less(&sw->cases[i], &sw->cases[idx[j - 1]], is_signed)) {
			idx[j] = idx[j - 1];
			j--;
		}
		idx[j] = i;
	}
	/*
	 * Clusters, greedily from the smallest value: the longest run of 4 or
	 * more cases where at least a third of the values have one is a table
	 * (an indirect jump); the other cases stand alone.
	 */
	struct case_cluster *cl = xmalloc((sw->ncases + 1) * sizeof(*cl));
	u32 ncl = 0;
	for (u32 i = 0; i < sw->ncases;) {
		u32 best = 1;
		for (u32 j = i + 3; j < sw->ncases; j++) {
			u64 span = case_span(p, sw, idx + i, j - i + 1);
			if (span < 4096 && span + 1 <= 3 * (u64)(j - i + 1))
				best = j - i + 1;
		}
		cl[ncl++] = (struct case_cluster) { i, best, best >= 4 };
		i += best;
	}
	switch_tree(p, sw, idx, cl, ncl, sw->dispatch, nomatch, &nnomatch, is_signed);
	free(cl);
	free(idx);
	return nnomatch;
}

static void parse_switch(struct parser *p)
{
	struct value sel;
	if (!parse_condition(p, &sel, "switch"))
		return;
	if (!type_is_integer(&p->types, sel.type)) {
		error_value(p, sel, "statement requires expression of integer type ('%s' invalid)", tname(p, sel.type, NULL));
		discard(p, sel);
		parser_sync(p);
		return;
	}

	struct jump_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.kind = JUMP_SWITCH;
	ctx.scope_depth = p->scope_depth;
	ctx.vla_seq = p->vla_seq;
	ctx.outer = p->jumps;
	ctx.sel_type = type_promote(&p->types, sel.type);
	sel = convert(p, sel, ctx.sel_type);
	ctx.sel = sel.node;
	ctx.sel_imm = sel.imm;
	pin(p, ctx.sel);
	ctx.entry = take(p, p->ctrl, true);
	ctx.dispatch = p->ctrl;
	p->jumps = &ctx;

	if (!match_peek(p, TOKEN_LCURLY))
		warning_at(p, p->tok.offset, p->tok.length, "switch body is not a compound statement");
	p->ctrl = IR_NONE; /* the body is only reachable through its labels */
	parse_statement(p);

	/* Falling off the end leaves the switch; so does "no case matched" without a default. */
	snaplist_add(p, &ctx.breaks, p->ctrl);
	ir_ref nomatch[64];
	u32 nnomatch = switch_dispatch(p, &ctx, nomatch);
	if (ctx.has_default) {
		if (nnomatch) {
			/* (the paths that matched nothing all have the bindings at the switch: no Phis) */
			ir_ref c = nnomatch == 1 ? nomatch[0] : ir_region(&p->ir, nnomatch, nomatch);
			ir_set_input(&p->ir, ctx.default_region, ctx.default_slot, c);
		} else { /* every value has a case: the default is only reached by falling through */
			ir_region_remove_input(&p->ir, ctx.default_region, ctx.default_slot);
		}
	} else {
		for (u32 i = 0; i < nnomatch; i++) {
			snaplist_add(p, &ctx.breaks, nomatch[i]);
			snapshot_set_values(p, &ctx.breaks.v[ctx.breaks.n - 1], &ctx.entry);
		}
	}
	merge_list(p, &ctx.breaks);

	p->jumps = ctx.outer;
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

/* A label: merge falling through with a jump from the switch (bindings at the switch), filled in at its end. */
static void enter_label(struct parser *p, struct jump_ctx *sw, ir_ref taken, ir_ref *region, u32 *region_slot)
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
		*region = p->ctrl;
		*region_slot = slot;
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
	struct case_label *c = &sw->cases[sw->ncases++];
	*c = (struct case_label) { v.imm, orig.begin, orig.end - orig.begin, IR_NONE, 0 };
	vla_jump_ok(p, sw->vla_seq, kw.offset, kw.length, "cannot jump from switch statement to this case label");

	/*
	 * The jump from the dispatch: built when all the cases are known (end
	 * of the switch). With a constant selector only its case is reached
	 * (no placeholder to remove later: removing inputs re-simplifies Phis
	 * that labels and loops may still hold).
	 */
	if (live(sw->dispatch) && (sw->sel || sw->sel_imm == v.imm)) {
		ir_ref region = IR_NONE;
		u32 slot = 0;
		enter_label(p, sw, CTRL_PLACEHOLDER, &region, &slot);
		sw->cases[sw->ncases - 1].region = region;
		sw->cases[sw->ncases - 1].slot = slot;
	}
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
	sw->has_default = true;
	sw->default_offset = kw.offset;
	vla_jump_ok(p, sw->vla_seq, kw.offset, kw.length, "cannot jump from switch statement to this case label");
	/* "Nothing matched" reaches the label once all the cases are known. */
	enter_label(p, sw, CTRL_PLACEHOLDER, &sw->default_region, &sw->default_slot);
}

/* ---------------------------------------------------------------- */
/* Variable length arrays: allocation and scopes                    */
/* ---------------------------------------------------------------- */

/* End of a function: forget its VLA lengths (types made so far become stale). */
static void release_vlas(struct parser *p)
{
	for (u32 i = 0; i < p->nvlas; i++)
		unpin(p, p->vlas[i].count.node);
	p->nvlas = 0;
	p->vla_serial += 1;
	p->nvscopes = 0;
	p->nvobjs = 0;
	p->vla_seq = 0;
}

/* Before the first VLA of a block: remember the stack position to restore at its end. */
static void vla_scope_enter(struct parser *p)
{
	if (p->nvscopes && p->vscopes[p->nvscopes - 1].depth == p->scope_depth)
		return;
	if (p->nvscopes == p->capvscopes) {
		p->capvscopes = p->capvscopes ? p->capvscopes * 2 : 8;
		p->vscopes = xrealloc(p->vscopes, p->capvscopes * sizeof(*p->vscopes));
	}
	ir_ref save = IR_NONE;
	if (live(p->ctrl)) {
		ir_ref tuple = ir_stack_save(&p->ir, p->ctrl, p->mem);
		set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
		save = ir_proj(&p->ir, tuple, 1, IR_I64);
		pin(p, save);
	}
	p->vscopes[p->nvscopes++] = (struct vla_scope) { p->scope_depth, save };
}

/* Free the VLAs of the blocks deeper than `depth` (leaving them by a jump or at their end). */
static void vla_restore(struct parser *p, u32 depth)
{
	for (u32 i = 0; i < p->nvscopes; i++) {
		if (p->vscopes[i].depth > depth) {
			if (live(p->ctrl) && p->vscopes[i].save)
				set_mem(p, ir_stack_restore(&p->ir, p->ctrl, p->mem, p->vscopes[i].save));
			return;
		}
	}
}

/* Leaving a block: its VLA scope (and objects) end. */
static void vla_scope_exit(struct parser *p)
{
	while (p->nvobjs && p->vobjs[p->nvobjs - 1].depth >= p->scope_depth)
		p->nvobjs -= 1;
	if (!p->nvscopes || p->vscopes[p->nvscopes - 1].depth != p->scope_depth)
		return;
	struct vla_scope *vs = &p->vscopes[--p->nvscopes];
	if (live(p->ctrl) && vs->save)
		set_mem(p, ir_stack_restore(&p->ir, p->ctrl, p->mem, vs->save));
	unpin(p, vs->save);
}

/* A VLA object: allocated on the stack when its declaration is reached. */
static ir_ref vla_allocate(struct parser *p, type_id t, struct token name)
{
	vla_scope_enter(p);
	if (p->nvobjs == p->capvobjs) {
		p->capvobjs = p->capvobjs ? p->capvobjs * 2 : 8;
		p->vobjs = xrealloc(p->vobjs, p->capvobjs * sizeof(*p->vobjs));
	}
	p->vobjs[p->nvobjs++] = (struct vla_object) { p->vla_seq++, p->scope_depth, name };
	struct value size = size_value(p, t, name.offset, name.offset + name.length);
	if (!live(p->ctrl)) {
		discard(p, size);
		return ir_const(&p->ir, IR_I64, 0); /* unreachable: any address */
	}
	u32 align = type_get(&p->types, t)->align;
	ir_ref tuple = ir_alloca(&p->ir, p->ctrl, p->mem, materialize(p, size), align < 16 ? 16 : align);
	set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
	return ir_proj(&p->ir, tuple, 1, IR_I64);
}

/* A jump to a label must not enter the scope of a VLA declared since `seq` (C11 6.8.6.1p1). */
static bool vla_jump_ok(struct parser *p, u32 seq, u32 at, u32 at_len, const char *what)
{
	for (u32 i = 0; i < p->nvobjs; i++) {
		if (p->vobjs[i].seq >= seq) {
			error_at(p, at, at_len, "%s", what);
			note_at(p, p->vobjs[i].name.offset, p->vobjs[i].name.length, "jump bypasses initialization of variable length array");
			return false;
		}
	}
	return true;
}

/* ---------------------------------------------------------------- */
/* Labels and goto                                                  */
/* ---------------------------------------------------------------- */

static u32 label_index(struct parser *p, u32 sym, struct token name)
{
	if (sym >= p->label_of_cap) {
		u32 cap = p->label_of_cap ? p->label_of_cap : 256;
		while (cap <= sym)
			cap *= 2;
		p->label_of = xrealloc(p->label_of, cap * sizeof(*p->label_of));
		memset(p->label_of + p->label_of_cap, 0, (cap - p->label_of_cap) * sizeof(*p->label_of));
		p->label_of_cap = cap;
	}
	if (!p->label_of[sym]) {
		if (p->nlabels == p->caplabels) {
			p->caplabels = p->caplabels ? p->caplabels * 2 : 8;
			p->labels = xrealloc(p->labels, p->caplabels * sizeof(*p->labels));
		}
		p->labels[p->nlabels] = (struct label) { .name = name, .symbol = sym };
		p->label_of[sym] = ++p->nlabels;
	}
	return p->label_of[sym] - 1;
}

/* The entity of each variable binding, to tell which ones are still in scope at the label. */
static u32 *entity_decls(struct parser *p, u32 n)
{
	u32 *d = xmalloc((n ? n : 1) * sizeof(*d));
	for (u32 i = 0; i < n; i++)
		d[i] = p->ents[p->fn_base + i].decl_offset;
	return d;
}

static bool same_entity(struct parser *p, u32 index, u32 decl)
{
	return index < p->nents && p->ents[index].kind == ENT_VAR && p->ents[index].decl_offset == decl;
}

/* Gotos are expected after the definition: a merge with a Phi per variable. */
static void label_open(struct parser *p, struct label *l)
{
	ir_ref ins[2];
	u32 n = 0;
	bool reachable = live(p->ctrl);
	if (reachable)
		ins[n++] = p->ctrl;
	ins[n++] = IR_NONE; /* the next goto */
	l->region = ir_region(&p->ir, n, ins);

	ins[0] = p->mem;
	ins[1] = IR_NONE;
	ins[n - 1] = IR_NONE;
	l->mem_phi = ir_phi(&p->ir, l->region, IR_MEM, n, ins);
	set_mem(p, l->mem_phi);
	pin(p, l->mem_phi);

	l->nphis = p->nents - p->fn_base;
	l->phis = xcalloc(l->nphis ? l->nphis : 1, sizeof(*l->phis));
	l->decls = entity_decls(p, l->nphis);
	for (u32 i = 0; i < l->nphis; i++) {
		struct entity *e = &p->ents[p->fn_base + i];
		if (e->kind != ENT_VAR || e->in_memory || (type_get(&p->types, e->type)->quals & Q_CONST))
			continue;
		ir_ref vals[2] = { IR_NONE, IR_NONE };
		if (reachable)
			vals[0] = materialize(p, e->v);
		ir_ref phi = ir_phi(&p->ir, l->region, irt(p, e->type), n, vals);
		bind(p, p->fn_base + i, phi, 0, p->ents[p->fn_base + i].init);
		pin(p, phi); /* held until the last goto */
		l->phis[i] = phi;
	}
	p->ctrl = l->region;
}

/*
 * End of the function: release the Phis. The placeholder input stays:
 * ir_prune_unreachable() removes it (simplifying the Phis) only if the
 * label is reachable. Simplifying first would be wrong for a label that
 * only its own gotos reach: `x = Phi(x + 1)` would become `x = x + 1`.
 */
static void label_close(struct parser *p, struct label *l)
{
	ir_ref region = l->region;
	if (!region)
		return;
	l->region = IR_NONE;
	unpin(p, l->mem_phi);
	for (u32 i = 0; i < l->nphis; i++)
		unpin(p, l->phis[i]);
	for (u32 i = 0; i <= l->nphis; i++) {
		ir_ref phi = i < l->nphis ? l->phis[i] : l->mem_phi;
		if (phi && ir_node(&p->ir, phi)->op == NODE_PHI && ir_in(&p->ir, phi, 0) == region)
			ir_kill_if_unused(&p->ir, phi);
	}
	free(l->phis);
	free(l->decls);
	l->phis = NULL;
	l->decls = NULL;
}

static void define_label(struct parser *p, struct token name)
{
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	u32 li = label_index(p, sym, name);
	struct label *l = &p->labels[li];
	if (l->defined) {
		error_tok(p, name, "redefinition of label '%.*s'", TOK(p, name));
		note_at(p, l->name.offset, l->name.length, "previous definition is here");
		return;
	}
	l->defined = true;
	l->name = name;

	if (l->pending.n) {
		/* Variables whose scope the gotos were not in are indeterminate here. */
		bool reported = false;
		for (u32 k = 0; k < l->pending.n; k++) {
			struct snapshot *sn = &l->pending.v[k];
			if (!reported)
				reported = !vla_jump_ok(p, sn->vla_seq, sn->at, name.length, "cannot jump from this goto statement to its label");
			for (u32 i = 0; i < sn->n; i++) {
				if (same_entity(p, sn->base + i, sn->decls[i]))
					continue;
				if (sn->vals[i].node) {
					unpin(p, sn->vals[i].node);
					ir_kill_if_unused(&p->ir, sn->vals[i].node);
				}
				sn->vals[i] = (struct var_state) { IR_NONE, 0, 0 };
			}
		}
		snaplist_add(p, &l->pending, p->ctrl); /* falling through */
		merge_list(p, &l->pending);
		snaplist_release(p, &l->pending);
	}
	if (l->total > l->seen)
		label_open(p, l);
}

static void goto_label(struct parser *p, struct token name)
{
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	u32 li = label_index(p, sym, name);
	struct label *l = &p->labels[li];
	if (!l->used && !l->defined)
		l->name = name; /* for "undeclared label" */
	l->used = true;
	l->seen += 1;

	if (!l->defined) {
		/* Forward: merged where the label is defined. */
		if (live(p->ctrl)) {
			snaplist_add(p, &l->pending, p->ctrl);
			struct snapshot *sn = &l->pending.v[l->pending.n - 1];
			sn->decls = entity_decls(p, sn->n);
			sn->vla_seq = p->vla_seq;
			sn->at = name.offset;
		} else {
			/* Still checked for jumps into VLA scopes. */
			snaplist_add(p, &l->pending, IR_NONE);
			struct snapshot *sn = &l->pending.v[l->pending.n - 1];
			sn->decls = entity_decls(p, sn->n);
			sn->vla_seq = p->vla_seq;
			sn->at = name.offset;
		}
	} else if (l->region) {
		/*
		 * Backward: fill the placeholder input and add one for the next
		 * goto. The Phis stay incomplete (never simplified) until the end
		 * of the function: statement snapshots may hold them.
		 */
		ir_ref region = l->region;
		if (live(p->ctrl)) {
			u32 k = ir_node(&p->ir, region)->nin - 1;
			ir_set_input(&p->ir, region, k, p->ctrl);
			ir_set_input(&p->ir, l->mem_phi, k + 1, p->mem);
			for (u32 i = 0; i < l->nphis; i++) {
				ir_ref phi = l->phis[i];
				if (!phi)
					continue;
				u32 e = p->fn_base + i;
				ir_set_input(&p->ir, phi, k + 1,
					     same_entity(p, e, l->decls[i]) ? materialize(p, p->ents[e].v) : phi);
			}
			ir_add_input(&p->ir, region, IR_NONE);
			ir_add_input(&p->ir, l->mem_phi, IR_NONE);
			for (u32 i = 0; i < l->nphis; i++)
				if (l->phis[i])
					ir_add_input(&p->ir, l->phis[i], IR_NONE);
		}
	}
	p->ctrl = IR_NONE;
}

static void parse_goto(struct parser *p)
{
	if (!match_peek(p, TOKEN_IDENTIFIER)) {
		if (match_peek(p, TOKEN_STAR))
			error_tok(p, p->tok, "indirect goto (a GNU extension) is not supported");
		else
			error_expected(p, "identifier");
		parser_sync(p);
		return;
	}
	struct token name = p->tok;
	advance(p);
	goto_label(p, name);
	expect_semicolon(p, "after goto statement");
}

/* The statement after a label (C23 also allows a declaration, or nothing). */
static void parse_labeled(struct parser *p)
{
	if (match_peek(p, TOKEN_RCURLY)) {
		warning_at(p, p->tok.offset, 1, "label at end of compound statement is a C23 extension");
		return;
	}
	if (starts_declaration(p)) {
		warning_at(p, p->tok.offset, p->tok.length, "label followed by a declaration is a C23 extension");
		parse_declaration(p, false);
		return;
	}
	parse_statement(p);
}

/* End of the function: close the labels, report the undeclared and unused ones. */
static void finish_labels(struct parser *p)
{
	for (u32 i = 0; i < p->nlabels; i++) {
		struct label *l = &p->labels[i];
		label_close(p, l);
		if (!l->defined && l->used)
			error_tok(p, l->name, "use of undeclared label '%.*s'", TOK(p, l->name));
		else if (l->defined && !l->used && p->opt->wall)
			warning_at(p, l->name.offset, l->name.length, "unused label '%.*s'", TOK(p, l->name));
		snaplist_release(p, &l->pending);
		p->label_of[l->symbol] = 0;
	}
	p->nlabels = 0;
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
	if (void_fn) {
		rvalue(p, &v);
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
		if (slot >= 0 && (u32)slot < p->capslotnames && p->slot_names[slot].type == TOKEN_LPAREN)
			warning_at(p, v.begin, v.end - v.begin, "address of stack memory associated with a compound literal returned");
		else if (slot >= 0 && (u32)slot < p->capslotnames && p->slot_names[slot].length)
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

struct asm_parse {
	struct ir_asm as;
	struct target outputs[IR_ASM_MAX];
	ir_ref args[IR_ASM_MAX];
	struct token labels[IR_ASM_MAX];
	u8 nargs;
};

static bool asm_keyword(struct parser *p, struct token t)
{
	return t.type == TOKEN_IDENTIFIER && (spelled(p, t, "__asm__") || spelled(p, t, "__asm"));
}

static bool asm_qualifier(struct parser *p, struct token t)
{
	return t.type == TOKEN_VOLATILE || t.type == TOKEN_INLINE ||
		spelled(p, t, "__volatile__") || spelled(p, t, "__volatile") ||
		spelled(p, t, "__inline__") || spelled(p, t, "__inline");
}

static struct token asm_open(struct parser *p, struct lexer *lex)
{
	struct token t = lexer_next(lex);
	while (asm_qualifier(p, t))
		t = lexer_next(lex);
	return t;
}

static bool asm_statement(struct parser *p, struct token t)
{
	if (asm_keyword(p, t))
		return true;
	if (t.type != TOKEN_IDENTIFIER || !spelled(p, t, "asm") || lookup(p, t) >= 0)
		return false;
	struct lexer look = p->lex;
	struct token next = asm_open(p, &look);
	return next.type == TOKEN_GOTO ||
		(next.type == TOKEN_LPAREN && lexer_next(&look).type == TOKEN_STRING);
}

static bool asm_immediate(struct parser *p, char c, i64 v)
{
	switch (c) {
	case 'n': case 'i': case 'g': return true;
	case 'I': return p->opt->riscv ? v >= -2048 && v <= 2047 : v >= 0 && v <= 31;
	case 'J': return p->opt->riscv ? !v : v >= 0 && v <= 63;
	case 'K': return p->opt->riscv ? v >= 0 && v <= 31 : v >= -128 && v <= 127;
	case 'N': return !p->opt->riscv && v >= 0 && v <= 255;
	default: return false;
	}
}

static bool asm_operand(struct parser *p, struct asm_parse *pasm, bool output)
{
	struct ir_asm *as = &pasm->as;
	struct token at = p->tok;
	if (as->nops == IR_ASM_MAX) {
		error_tok(p, at, "too many inline assembly operands");
		return false;
	}
	struct ir_asm_operand *op = &as->operands[as->nops];
	op->output = output;
	op->tie = -1;
	if (match(p, TOKEN_LSQUARE)) {
		if (p->tok.type != TOKEN_IDENTIFIER) {
			error_expected(p, "operand name");
			return false;
		}
		op->name = keep_name(p, p->lex.source + p->tok.offset, p->tok.length);
		advance(p);
		if (!expect(p, TOKEN_RSQUARE, "']'"))
			return false;
		for (u32 i = 0; i < as->nops; i++) {
			if (as->operands[i].name && !strcmp(as->operands[i].name, op->name)) {
				error_tok(p, at, "duplicate inline assembly operand name");
				return false;
			}
		}
	}
	const char *constraint = attribute_string(p);
	if (!constraint || !expect(p, TOKEN_LPAREN, "'('"))
		return false;
	bool read = !output || *constraint == '+';
	op->read_write = output && read;
	if (output) {
		if (*constraint != '=' && *constraint != '+') {
			error_tok(p, at, "inline assembly output constraint requires '=' or '+'");
			return false;
		}
		constraint++;
		if (*constraint == '&')
			constraint++; /* all independent registers are allocated distinctly */
	}
	struct value v;
	u32 saved_write = p->asm_write_only;
	if (!read) {
		struct lexer lex = p->lex;
		struct token name = p->tok;
		u32 groups = 0;
		while (name.type == TOKEN_LPAREN) {
			groups++;
			name = lexer_next(&lex);
		}
		if (name.type == TOKEN_IDENTIFIER) {
			struct token end = lexer_next(&lex);
			while (groups && end.type == TOKEN_RPAREN) {
				groups--;
				end = lexer_next(&lex);
			}
			if (!groups && end.type == TOKEN_RPAREN)
				p->asm_write_only = name.offset + 1;
		}
	}
	bool parsed = parse_expression(p, &v);
	p->asm_write_only = saved_write;
	if (!parsed)
		return false;
	pin(p, v.node);
	pin(p, v.addr);
	bool ok = false;
	if (!expect(p, TOKEN_RPAREN, "')'"))
		goto finish;
	if (!output && ((*constraint >= '0' && *constraint <= '9') || *constraint == '[')) {
		i32 tie = -1;
		if (*constraint == '[') {
			size_t n = strlen(constraint);
			for (u32 i = 0; n >= 3 && constraint[n - 1] == ']' && i < as->nops; i++)
				if (as->operands[i].name && strlen(as->operands[i].name) == n - 2 &&
				    !memcmp(as->operands[i].name, constraint + 1, n - 2))
					tie = (i32)i;
		} else {
			char *end;
			long i = strtol(constraint, &end, 10);
			if (!*end && i >= 0 && i < as->nops)
				tie = (i32)i;
		}
		if (tie < 0 || !as->operands[tie].output || as->operands[tie].input ||
		    as->operands[tie].constraint == 'm') {
			error_tok(p, at, "invalid matching inline assembly constraint");
			goto finish;
		}
		for (u32 i = 0; i < as->nops; i++) {
			if (as->operands[i].tie == tie) {
				error_tok(p, at, "duplicate matching inline assembly constraint");
				goto finish;
			}
		}
		op->tie = (i8)tie;
		op->constraint = as->operands[tie].constraint;
	}
	struct target *out = &pasm->outputs[as->nops];
	if (output && !require_modifiable(p, v, out))
		goto finish;
	/* A memory operand preserves its C lvalue and passes its address. */
	if (op->tie < 0 && !strcmp(constraint, "m")) {
		if (!(v.flags & V_LVAL) || !v.addr || v.bit_width) {
			error_value(p, v, "inline assembly memory operand requires an addressable lvalue");
			goto finish;
		}
		op->constraint = 'm';
		op->input = 3 + pasm->nargs;
		pasm->args[pasm->nargs++] = v.addr;
		pin(p, v.addr);
		ir_escape(&p->ir, v.addr);
		ok = true;
		goto finish;
	}
	struct value val = v;
	if (read)
		rvalue(p, &val);
	pin(p, val.node);
	type_id t = output ? out->type : val.type;
	struct types *ts = &p->types;
	if (!type_is_integer(ts, t) && !type_is_pointer(ts, t)) {
		error_value(p, v, "inline assembly register and immediate operands require integer or pointer type");
		goto reg_done;
	}
	op->size = (u8)type_get(ts, t)->size;
	if (op->tie >= 0 && op->size != as->operands[op->tie].size) {
		error_value(p, v, "inline assembly matching operands have different widths");
		goto reg_done;
	}
	if (op->tie < 0) {
		u32 sym;
		i64 addend;
		bool symbolic = !is_imm(val) && val.node && ir_address_constant(&p->ir, val.node, &sym, &addend)
			&& !p->ir.symbols[sym].is_thread_local;
		for (const char *c = constraint; !output && *c; c++) {
			if ((is_imm(val) && asm_immediate(p, *c, val.imm)) ||
			    (symbolic && (*c == 'i' || *c == 's'))) {
				op->constraint = 'i';
				break;
			}
		}
		for (const char *c = constraint; !op->constraint && *c; c++) {
			if (*c == 'r' || *c == 'g' || (!p->opt->riscv && strchr("abcdSDq", *c))) {
				op->constraint = *c == 'g' ? 'r' : *c;
				break;
			}
		}
	}
	if (!op->constraint || strchr(constraint, ',')) {
		error_tok(p, at, "unsupported inline assembly constraint '%s'", constraint);
		goto reg_done;
	}
	if (output)
		pin(p, out->addr);
	if (read) {
		op->input = 3 + pasm->nargs;
		ir_ref arg = materialize(p, val);
		pasm->args[pasm->nargs++] = arg;
		pin(p, arg);
		ir_escape(&p->ir, arg);
	}
	ok = true;
reg_done:
	unpin(p, val.node);
finish:
	unpin(p, v.addr);
	unpin(p, v.node);
	if (ok)
		as->nops++;
	return ok;
}

static void parse_inline_asm(struct parser *p)
{
	struct token kw = p->tok;
	advance(p);
	while (asm_qualifier(p, p->tok))
		advance(p);
	bool jumps = match(p, TOKEN_GOTO);
	struct token open = p->tok;
	if (!expect(p, TOKEN_LPAREN, "'('"))
		return;
	struct asm_parse *pasm = xcalloc(1, sizeof(*pasm));
	struct ir_asm *as = &pasm->as;
	as->offset = kw.offset;
	as->text = attribute_string(p);
	if (!as->text)
		goto done;
	for (u32 list = 0; list < 3 && match(p, TOKEN_COLON); list++) {
		as->extended = true;
		if (match_peek(p, TOKEN_COLON) || match_peek(p, TOKEN_RPAREN))
			continue;
		do {
			if (list < 2) {
				if (!asm_operand(p, pasm, list == 0))
					goto done;
			} else {
				if (as->nclobbers == IR_ASM_MAX) {
					error_tok(p, p->tok, "too many inline assembly clobbers");
					goto done;
				}
				const char *x = attribute_string(p);
				if (!x)
					goto done;
				as->clobbers[as->nclobbers++] = x;
			}
		} while (match(p, TOKEN_COMMA));
	}
	if (jumps) {
		if (!expect(p, TOKEN_COLON, "':' before asm goto labels"))
			goto done;
		do {
			struct token label = p->tok;
			if (!match(p, TOKEN_IDENTIFIER)) {
				error_tok(p, label, "expected label in asm goto");
				goto done;
			}
			if (as->nlabels == IR_ASM_MAX) {
				error_tok(p, label, "too many asm goto labels");
				goto done;
			}
			const char *name = keep_name(p, p->lex.source + label.offset, label.length);
			for (u32 i = 0; i < as->nlabels; i++) {
				if (!strcmp(name, as->labels[i])) {
					error_tok(p, label, "duplicate asm goto label");
					goto done;
				}
			}
			pasm->labels[as->nlabels] = label;
			as->labels[as->nlabels++] = name;
		} while (match(p, TOKEN_COMMA));
	}
	if (!expect_closing(p, TOKEN_RPAREN, "')'", open))
		goto done;
	if (live(p->ctrl)) {
		ir_ref tuple = ir_asm(&p->ir, p->ctrl, p->mem, as, pasm->args, pasm->nargs);
		pin(p, tuple);
		set_mem(p, ir_proj(&p->ir, tuple, 0, IR_MEM));
		for (u32 i = 0; i < as->nops; i++) {
			struct ir_asm_operand *op = &as->operands[i];
			if (!op->output || op->constraint == 'm')
				continue;
			struct target *t = &pasm->outputs[i];
			ir_ref r = ir_proj(&p->ir, tuple, i + 1, irt(p, t->type));
			assign_to(p, t, from_node(p, r, t->type, kw.offset, prev_end(p), 0));
		}
		if (as->nlabels) {
			ir_ref selector = ir_proj(&p->ir, tuple, as->nops + 1, IR_I32);
			pin(p, selector);
			for (u32 i = 0; i < as->nlabels; i++) {
				ir_ref eq = ir_binary(&p->ir, NODE_EQ, selector, ir_const(&p->ir, IR_I32, i + 1));
				ir_ref test = ir_if(&p->ir, p->ctrl, eq);
				p->ctrl = ir_cproj(&p->ir, test, 0);
				goto_label(p, pasm->labels[i]);
				p->ctrl = ir_cproj(&p->ir, test, 1);
			}
			unpin(p, selector);
		}
		unpin(p, tuple);
	} else {
		for (u32 i = 0; i < as->nlabels; i++)
			goto_label(p, pasm->labels[i]);
	}
	expect_semicolon(p, "after inline assembly");
done:
	for (u32 i = 0; i < as->nops; i++)
		if (as->operands[i].output && as->operands[i].constraint != 'm')
			unpin(p, pasm->outputs[i].addr);
	while (pasm->nargs)
		unpin(p, pasm->args[--pasm->nargs]);
	free(pasm);
}

static void parse_statement_inner(struct parser *p)
{
	struct token t = p->tok;
	struct value v;

	if (asm_statement(p, t)) {
		parse_inline_asm(p);
		return;
	}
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
		parse_labeled(p);
		return;
	case TOKEN_DEFAULT:
		advance(p);
		parse_default(p, t);
		parse_labeled(p);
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
		advance(p);
		parse_goto(p);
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
			advance(p);
			advance(p);
			define_label(p, t);
			parse_labeled(p);
			return;
		}
		if (next == TOKEN_IDENTIFIER && recover_unknown_type(p, false))
			return;
	}

	if (!parse_expression(p, &v)) {
		sync_expression_statement(p);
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
	u32 vla_mark;         /* VLA lengths from here on were created by this declarator */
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

/* Skip to the `]` closing the current bracket (not consumed). */
static void skip_to_rsquare(struct parser *p)
{
	u32 depth = 0;
	while (!match_peek(p, TOKEN_END)) {
		enum token_type t = p->tok.type;
		if (t == TOKEN_LSQUARE || t == TOKEN_LPAREN || t == TOKEN_LCURLY)
			depth += 1;
		else if (t == TOKEN_RSQUARE || t == TOKEN_RPAREN || t == TOKEN_RCURLY) {
			if (!depth)
				return;
			depth -= 1;
		}
		advance(p);
	}
}

/* Array and function suffixes, applied right to left: `a[2][3]` is an array of 2 arrays of 3. */
static type_id parse_suffixes(struct parser *p, type_id base, struct declarator *d, bool record)
{
	struct types *ts = &p->types;

	if (match_peek(p, TOKEN_LSQUARE)) {
		struct token open = p->tok;
		advance(p);
		u32 count = 0;
		bool complete = false;
		i32 vla = -1; /* a variable length: its index */
		while (match(p, TOKEN_STATIC) || match(p, TOKEN_CONST) || match(p, TOKEN_VOLATILE) || match(p, TOKEN_RESTRICT))
			;
		if (match_peek(p, TOKEN_STAR)) {
			/* `[*]`: a VLA of unspecified length, only in prototypes. */
			struct lex_state s = save_lex(p);
			advance(p);
			if (match_peek(p, TOKEN_RSQUARE)) {
				if (!p->proto_depth)
					error_tok(p, p->prev, "star modifier used outside of function prototype");
				vla = (i32)new_vla(p, imm_value(TY_ULONG, 1, 0, 0, 0), false);
			} else {
				restore_lex(p, s);
			}
		}
		if (vla < 0 && !match_peek(p, TOKEN_RSQUARE)) {
			struct value v;
			struct lex_state at = save_lex(p);
			bool trial_ok = true;
			if (p->proto_depth) {
				/*
				 * In a parameter list, the length may use earlier parameters,
				 * which only exist in the function body: try it as a constant
				 * (silently, unevaluated); otherwise it is evaluated on entry.
				 */
				struct uneval u;
				u32 before = p->silenced;
				p->silent += 1;
				begin_unevaluated(p, &u);
				trial_ok = parse_conditional(p, &v);
				if (trial_ok)
					rvalue(p, &v);
				end_unevaluated(p, &u);
				p->silent -= 1;
				trial_ok = trial_ok && p->silenced == before && type_is_integer(ts, v.type) && (v.flags & V_ICE) && is_imm(v);
				p->silenced = before;
				if (!trial_ok) {
					restore_lex(p, at);
					skip_to_rsquare(p);
					vla = (i32)new_vla(p, imm_value(TY_ULONG, 1, 0, 0, 0), false);
					p->vlas[vla].deferred = true;
					p->vlas[vla].expr = at;
				}
			} else if (!parse_conditional(p, &v)) {
				d->error = true;
				return base;
			} else {
				rvalue(p, &v);
			}
			if (vla >= 0) {
				/* deferred */
			} else if (!type_is_integer(ts, v.type)) {
				error_value(p, v, "size of array has non-integer type '%s'", tname(p, v.type, NULL));
				d->error = true;
			} else if (!(v.flags & V_ICE) || !is_imm(v)) {
				if (!p->in_function || p->member_depth) {
					error_value(p, v, p->member_depth ? "fields must have a constant size: 'variable length array in structure' extension will never be supported"
									  : "variable length array declaration not allowed at file scope");
					d->error = true;
				} else {
					vla = (i32)new_vla(p, convert(p, v, TY_ULONG), true);
					v.node = IR_NONE;
				}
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
			if (vla < 0 || !p->proto_depth)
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
			error_tok(p, open, "array has incomplete element type '%s'", tname(p, elem, NULL));
			d->error = true;
			return elem;
		}
		if (vla < 0 && complete && is_vla(p, elem)) /* an array of VLAs is a VLA */
			vla = (i32)new_vla(p, imm_value(TY_ULONG, count, 0, 0, 0), true);
		if (vla >= 0)
			return type_vla(ts, elem, (u32)vla, p->vla_serial);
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
				  type_kind(ts, ret) == TY_FUNCTION ? "function" : "array", tname(p, ret, NULL));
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
			else if (match(p, TOKEN_ATOMIC))
				q |= Q_ATOMIC;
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
	d->vla_mark = p->nvlas;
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
static bool parse_params_inner(struct parser *p, struct declarator *d, struct token open);

static bool parse_params(struct parser *p, struct declarator *d, struct token open)
{
	p->proto_depth += 1;
	bool ok = parse_params_inner(p, d, open);
	p->proto_depth -= 1;
	return ok;
}

static bool parse_params_inner(struct parser *p, struct declarator *d, struct token open)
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

	if (linked >= 0 && p->ents[linked].kind == ENT_FUNCTION) {
		struct entity *e = &p->ents[linked];
		if (!type_compatible(&p->types, e->type, d->type)) {
			error_tok(p, d->name, "conflicting types for '%.*s'", TOK(p, d->name));
			note_at(p, e->decl_offset, e->decl_length, "previous declaration is here (type '%s', now '%s')",
				tname(p, e->type, NULL), tname(p, d->type, NULL));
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
	u32 glen;
	const char *gname = global_name(p, d->name, &glen);
	u32 g = new_global(p, gname, glen, d->type, d->name.offset, d->name.length);
	p->globals[g].is_function = true;
	p->globals[g].is_static = is_static;
	sync_symbol(p, g);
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
/* Character classes for scan_address_taken(). */
enum { SC_OTHER, SC_IDENT, SC_SPACE, SC_QUOTE, SC_SLASH, SC_LBRACE, SC_RBRACE, SC_AMP, SC_CLOSE, SC_END };

static const u8 scan_class[256] = {
	['a'] = SC_IDENT, ['b'] = SC_IDENT, ['c'] = SC_IDENT, ['d'] = SC_IDENT, ['e'] = SC_IDENT, ['f'] = SC_IDENT,
	['g'] = SC_IDENT, ['h'] = SC_IDENT, ['i'] = SC_IDENT, ['j'] = SC_IDENT, ['k'] = SC_IDENT, ['l'] = SC_IDENT,
	['m'] = SC_IDENT, ['n'] = SC_IDENT, ['o'] = SC_IDENT, ['p'] = SC_IDENT, ['q'] = SC_IDENT, ['r'] = SC_IDENT,
	['s'] = SC_IDENT, ['t'] = SC_IDENT, ['u'] = SC_IDENT, ['v'] = SC_IDENT, ['w'] = SC_IDENT, ['x'] = SC_IDENT,
	['y'] = SC_IDENT, ['z'] = SC_IDENT, ['A'] = SC_IDENT, ['B'] = SC_IDENT, ['C'] = SC_IDENT, ['D'] = SC_IDENT,
	['E'] = SC_IDENT, ['F'] = SC_IDENT, ['G'] = SC_IDENT, ['H'] = SC_IDENT, ['I'] = SC_IDENT, ['J'] = SC_IDENT,
	['K'] = SC_IDENT, ['L'] = SC_IDENT, ['M'] = SC_IDENT, ['N'] = SC_IDENT, ['O'] = SC_IDENT, ['P'] = SC_IDENT,
	['Q'] = SC_IDENT, ['R'] = SC_IDENT, ['S'] = SC_IDENT, ['T'] = SC_IDENT, ['U'] = SC_IDENT, ['V'] = SC_IDENT,
	['W'] = SC_IDENT, ['X'] = SC_IDENT, ['Y'] = SC_IDENT, ['Z'] = SC_IDENT, ['0'] = SC_IDENT, ['1'] = SC_IDENT,
	['2'] = SC_IDENT, ['3'] = SC_IDENT, ['4'] = SC_IDENT, ['5'] = SC_IDENT, ['6'] = SC_IDENT, ['7'] = SC_IDENT,
	['8'] = SC_IDENT, ['9'] = SC_IDENT, ['_'] = SC_IDENT,
	[' '] = SC_SPACE, ['\t'] = SC_SPACE, ['\n'] = SC_SPACE, ['\r'] = SC_SPACE, ['\v'] = SC_SPACE, ['\f'] = SC_SPACE,
	['"'] = SC_QUOTE, ['\''] = SC_QUOTE, ['/'] = SC_SLASH, ['{'] = SC_LBRACE, ['}'] = SC_RBRACE, ['&'] = SC_AMP,
	[')'] = SC_CLOSE, [']'] = SC_CLOSE, ['\0'] = SC_END,
};

/* After `word`, is a `&` the unary address-of? (After an identifier or literal it is binary.) */
static bool unary_after(const char *word, u32 len)
{
	static const char *const keywords[] = { "return", "sizeof", "case", "else", "do", "_Alignof" };
	if (len < 2 || len > 8 || !strchr("rsced_", word[0]))
		return false;
	for (u32 k = 0; k < sizeof(keywords) / sizeof(*keywords); k++)
		if (strlen(keywords[k]) == len && !memcmp(word, keywords[k], len))
			return true;
	return false;
}

static void scan_asm(struct parser *p, u32 after)
{
	struct lexer lex = p->lex;
	lex.pos = after;
	struct token open = asm_open(p, &lex);
	bool jumps = open.type == TOKEN_GOTO;
	if (jumps)
		open = lexer_next(&lex);
	if (open.type != TOKEN_LPAREN || lexer_next(&lex).type != TOKEN_STRING)
		return;
	u32 depth = 1, list = 0;
	while (depth && list < (jumps ? 5u : 3u)) {
		struct token t = lexer_next(&lex);
		switch (t.type) {
		case TOKEN_LPAREN: depth++; break;
		case TOKEN_RPAREN: depth--; break;
		case TOKEN_COLON: list += depth == 1; break;
		case TOKEN_STRING:
			if (depth == 1 && (list == 1 || list == 2)) {
				const char *s = lex.source + t.offset;
				if (memchr(s, 'm', t.length) || memchr(s, '\\', t.length))
					p->asm_memory = true;
			}
			break;
		case TOKEN_IDENTIFIER:
			if (depth == 1 && list == 4) {
				u32 sym = symbols_intern(&p->syms, t.offset, t.length);
				u32 li = label_index(p, sym, t);
				p->labels[li].total++;
			}
			break;
		case TOKEN_END: case TOKEN_ERROR: return;
		default: break;
		}
	}
}

static void scan_address_taken(struct parser *p)
{
	/*
	 * A character scan, much cheaper than lexing the body twice: skip
	 * comments and literals, track braces, and decide unary vs. binary `&`
	 * from what precedes it. Ambiguous cases count as unary, which only
	 * over-approximates. The source is NUL-terminated (SC_END). Also counts
	 * the gotos to each label.
	 */
	p->asm_memory = false;
	const char *src = p->lex.source;
	u32 i = p->tok.offset, depth = 1;
	bool binary = false; /* would a `&` here be the binary operator? */

	for (;;) {
		u8 c = (u8)src[i];
		switch (scan_class[c]) {
		case SC_END:
			return;
		case SC_SPACE:
			i++;
			continue;
		case SC_SLASH:
			if (src[i + 1] == '/') {
				while (src[i] && src[i] != '\n')
					i++;
				continue;
			}
			if (src[i + 1] == '*') {
				for (i += 2; src[i] && !(src[i] == '*' && src[i + 1] == '/'); i++)
					;
				if (src[i])
					i += 2;
				continue;
			}
			break;
		case SC_QUOTE:
			for (i++; src[i] && src[i] != (char)c && src[i] != '\n'; i++)
				if (src[i] == '\\' && src[i + 1])
					i++;
			if (src[i])
				i++;
			binary = true;
			continue;
		case SC_LBRACE:
			depth++;
			break;
		case SC_RBRACE:
			if (--depth == 0)
				return;
			break;
		case SC_CLOSE:
			i++;
			binary = true;
			continue;
		case SC_AMP:
			if (src[i + 1] == '&' || src[i + 1] == '=') {
				i += 2;
				binary = false;
				continue;
			}
			i++;
			if (!binary) {
				while (src[i] == '(' || scan_class[(u8)src[i]] == SC_SPACE)
					i++;
				u32 start = i;
				while (scan_class[(u8)src[i]] == SC_IDENT)
					i++;
				/* `&p->x`, `&p[i]`: the address of what p points to, not of p (an array is in memory anyway) */
				u32 after = i;
				while (scan_class[(u8)src[after]] == SC_SPACE)
					after++;
				bool through = (src[after] == '-' && src[after + 1] == '>') || src[after] == '[';
				if (i > start && !through && !(src[start] >= '0' && src[start] <= '9'))
					mark_address_taken(p, symbols_intern(&p->syms, start, i - start));
			}
			binary = false;
			continue;
		case SC_IDENT: {
			u32 start = i;
			while (scan_class[(u8)src[i]] == SC_IDENT)
				i++;
			u32 len = i - start;
			if ((len == 7 && !memcmp(src + start, "__asm__", 7)) ||
			    (len == 5 && !memcmp(src + start, "__asm", 5)) ||
			    (len == 3 && !memcmp(src + start, "asm", 3)))
				scan_asm(p, i);
			binary = !unary_after(src + start, len);
			if (len == 4 && !memcmp(src + start, "goto", 4)) {
				/* Count the gotos per label: the ones after its definition jump back. */
				while (scan_class[(u8)src[i]] == SC_SPACE)
					i++;
				u32 name = i;
				while (scan_class[(u8)src[i]] == SC_IDENT)
					i++;
				if (i > name) {
					struct token t = { .offset = name, .length = i - name, .type = TOKEN_IDENTIFIER };
					u32 li = label_index(p, symbols_intern(&p->syms, name, i - name), t);
					p->labels[li].total += 1;
				}
			}
			continue;
		}
		default:
			break;
		}
		binary = false;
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
	if (p->opt->riscv && ts->va_list_tag && type_unqualified(ts, t) == builtin_va_type(p))
		return true;
	return (p->ir.debug && p->scope_depth == p->debug_depth) || p->asm_memory || address_taken(p, sym) || type_is_array(ts, t) || type_is_record(ts, t) || is_volatile_type(p, t) || is_atomic_type(p, t);
}

/* A stack slot for a local variable (remembered for diagnostics); `align` 0: the type's. */
static ir_ref local_slot_aligned(struct parser *p, type_id t, struct token name, u32 align)
{
	const struct type *ty = type_get(&p->types, t);
	ir_ref slot = ir_slot(&p->ir, ty->size ? ty->size : 1, align > ty->align ? align : ty->align);
	u32 index = (u32)ir_node(&p->ir, slot)->u.value;
	if (index >= p->capslotnames) {
		u32 old = p->capslotnames;
		p->capslotnames = p->capslotnames ? p->capslotnames * 2 : 16;
		while (p->capslotnames <= index)
			p->capslotnames *= 2;
		p->slot_names = xrealloc(p->slot_names, p->capslotnames * sizeof(*p->slot_names));
		memset(p->slot_names + old, 0, (p->capslotnames - old) * sizeof(*p->slot_names));
	}
	if (p->ir.debug && p->scope_depth == p->debug_depth && name.length && ty->align <= 16 && align <= 16) {
		struct ir *ir = &p->ir;
		if (ir->ndebug_vars == ir->capdebug_vars) {
			ir->capdebug_vars = ir->capdebug_vars ? ir->capdebug_vars * 2 : 16;
			ir->debug_vars = xrealloc(ir->debug_vars, ir->capdebug_vars * sizeof(*ir->debug_vars));
		}
		i32 e = lookup(p, name);
		ir->debug_vars[ir->ndebug_vars++] = (struct ir_debug_var) {
			name.offset, name.length, t, index, e >= 0 && p->ents[e].is_param
		};
		ir_escape(ir, slot);
	}
	p->slot_names[index] = name;
	return slot;
}

static ir_ref local_slot(struct parser *p, type_id t, struct token name)
{
	return local_slot_aligned(p, t, name, 0);
}

/*
 * The parameters' VLA lengths (`int a[n][m]`) are evaluated when the
 * function is entered, now that the parameters exist (C11 6.9.1p10).
 */
static void eval_param_vlas(struct parser *p, struct declarator *d)
{
	struct types *ts = &p->types;
	bool any = false;
	for (u32 i = d->vla_mark; i < p->nvlas; i++)
		any |= p->vlas[i].deferred && p->vlas[i].proto_depth == 1;
	if (!any)
		return;
	struct lex_state body = save_lex(p);
	for (u32 i = d->vla_mark; i < p->nvlas; i++) {
		struct vla_length *vl = &p->vlas[i];
		if (!vl->deferred || vl->proto_depth != 1)
			continue;
		restore_lex(p, vl->expr);
		struct value v;
		if (!parse_conditional(p, &v))
			continue;
		rvalue(p, &v);
		if (!type_is_integer(ts, v.type)) {
			error_value(p, v, "size of array has non-integer type '%s'", tname(p, v.type, NULL));
			discard(p, v);
			continue;
		}
		v = convert(p, v, TY_ULONG);
		pin(p, v.node);
		p->vlas[i].count = v;
		p->vlas[i].known = true;
	}
	restore_lex(p, body);
}

static bool valid_interrupt_signature(struct parser *p, struct declarator *d, u8 mode)
{
	struct types *ts = &p->types;
	bool valid = type_is_void(ts, type_get(ts, d->type)->base) && !d->variadic;
	if (mode == IRQ_X86) {
		valid = valid && (d->nparams == 1 || d->nparams == 2) && type_is_pointer(ts, d->params[0].type);
		if (valid && d->nparams == 2) {
			type_id code = d->params[1].type;
			valid = type_is_integer(ts, code) && !type_is_signed(ts, code) && type_get(ts, code)->size == 8;
		}
	} else {
		valid = valid && d->nparams == 0;
	}
	if (!valid)
		error_tok(p, d->name, "invalid interrupt handler signature");
	return valid;
}

static void parse_function_body(struct parser *p, struct declarator *d, struct token open, u8 interrupt, const char *section)
{
	struct ir *ir = &p->ir;
	struct types *ts = &p->types;
	u32 errors_before = p->d->errors;

	ir_reset(ir);
	ir->section = section;
	ir->debug_decl = d->name.offset;
	ir->debug_name_length = d->name.length;
	ir->debug_type = d->type;
	ir->source_offset = open.offset + 1;
	if (interrupt) {
		if (!p->opt->general_regs_only || (!p->opt->riscv && !p->opt->no_red_zone))
			error_tok(p, d->name, "interrupt handler requires %s",
				  p->opt->riscv ? "-mgeneral-regs-only" : "-mgeneral-regs-only and -mno-red-zone");
		if (valid_interrupt_signature(p, d, interrupt))
			ir->interrupt = interrupt == IRQ_X86 && d->nparams == 2 ? IRQ_X86_ERROR : interrupt;
	}
	p->ctrl = ir_start(ir);
	p->mem = IR_NONE;
	set_mem(p, ir_initial_memory(ir));
	p->fn_type = d->type;
	p->ret_type = type_get(ts, d->type)->base;
	p->fn_name = d->name;
	p->nreturns = 0;
	p->in_function = true;
	p->func_global = -1;
	if (p->capslotnames) /* temporaries have no name: clear the previous function's */
		memset(p->slot_names, 0, p->capslotnames * sizeof(*p->slot_names));
	p->jumps = NULL;
	p->sret = IR_NONE;

	ir->is_variadic = d->variadic;
	p->last_param = -1;
	{
		/* The function's own signature is ir->sigs[0]. */
		type_id stack_types[8] = { 0 };
		type_id *types = d->nparams <= 8 ? stack_types : xmalloc(d->nparams * sizeof(*types));
		for (u32 i = 0; i < d->nparams; i++)
			types[i] = d->params[i].type;
		make_sig(p, p->ret_type, d->nparams, types, d->nparams, d->variadic);
		if (types != stack_types)
			free(types);
	}
	if (type_is_record(ts, p->ret_type) && !type_is_complete(ts, p->ret_type))
		error_tok(p, d->name, "incomplete result type '%s' in function definition", tname(p, p->ret_type, NULL));

	scan_address_taken(p);

	/* Parameters share the scope of the function's outermost block. */
	p->fn_base = p->nents;
	scope_push(p);
	p->debug_depth = p->scope_depth;
	u32 index = 0;
	if (type_is_record(ts, p->ret_type))
		p->sret = ir_param(ir, IR_I64, index++); /* hidden: where to put the result */
	pin(p, p->sret);
	for (u32 i = 0; i < d->nparams; i++, index++) {
		struct param *pm = &d->params[i];
		if (type_is_record(ts, pm->type) && !type_is_complete(ts, pm->type)) {
			error_tok(p, pm->name.length ? pm->name : d->name, "variable has incomplete type '%s'",
				  tname(p, pm->type, NULL));
			continue;
		}
		if (!pm->name.length)
			continue; /* unnamed parameters are allowed since C23 */
		i32 idx = declare(p, pm->name, ENT_VAR, pm->type);
		if (idx < 0)
			continue;
		if (i == d->nparams - 1)
			p->last_param = idx;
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

	p->nparams_ir = index;
	eval_param_vlas(p, d);
	parse_compound(p, open, false);
	finish_labels(p);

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
	p->in_function = false;
	p->func_global = -1;
	release_vlas(p);
	ir_prune_unreachable(ir);
	ir_simplify_control(ir);
	ir_thread_jumps(ir);
	ir_simplify_control(ir);
	ir_optimize_memory(ir);
	ir_remove_dead(ir);
	ir_hoist_calls(ir);
	ir_strength_reduce(ir);
	ir_remove_dead(ir);
	if (p->opt->general_regs_only && p->d->errors == errors_before) {
		/* An unused ABI parameter or an aggregate passed in SSE can touch
		 * floating-point state without leaving a live floating-point node. */
		bool fp = false;
		for (u32 a = 0; !fp && a < ir->nargs; a++)
			fp = ir->args[a].type.kind == IRT_FLOAT;
		for (u32 a = 0; !fp && a < ir->nsigs; a++)
			fp = ir->sigs[a].ret.type.kind == IRT_FLOAT;
		for (u32 a = 0; !fp && a < ir->nfields; a++)
			fp = ir->fields[a].type.kind == IRT_FLOAT;
		for (ir_ref r = 1; !fp && r < ir->count; r++) {
			const struct ir_node *n = ir_node(ir, r);
			fp = n->op != NODE_DEAD && (n->type.kind == IRT_FLOAT || (n->op == NODE_VLOAD && n->type.bits == 80));
		}
		if (fp)
			error_tok(p, d->name, "'%.*s' uses floating point, which -mgeneral-regs-only forbids",
				  (int)d->name.length, p->lex.source + d->name.offset);
	}

	if (p->d->errors == errors_before && p->d->errors == 0) {
		i32 e = file_scope_entity(p, d->name);
		if (e >= 0 && p->ents[e].global >= 0) {
			u32 g = (u32)p->ents[e].global;
			p->symbols[g].readonly_integer = p->globals[g].is_static && ir_readonly_integer(ir);
		}
		/* small enough to inline at the calls that follow */
		if (e >= 0 && p->ents[e].global >= 0 && !p->opt->no_inline && !ir->interrupt) {
			u32 gi = (u32)p->ents[e].global;
			if (gi >= p->capinlinable) {
				u32 cap = gi + 64;
				p->inlinable = xrealloc(p->inlinable, cap * sizeof(*p->inlinable));
				memset(p->inlinable + p->capinlinable, 0, (cap - p->capinlinable) * sizeof(*p->inlinable));
				p->capinlinable = cap;
			}
			ir_saved_free(p->inlinable[gi]);
			p->inlinable[gi] = ir_save(ir, p->opt->inline_limit ? p->opt->inline_limit : INLINE_LIMIT);
			/* (and to the other translation units of the project) */
			if (p->inlinable[gi] && p->opt->export_graph && !p->globals[gi].is_static && ir_saved_exportable(p->inlinable[gi]))
				p->opt->export_graph(p->opt->project_ctx, p->symbols[gi].name, p->symbols[gi].length, p->inlinable[gi]);
		}
		bool is_static = e >= 0 && p->ents[e].global >= 0 && p->globals[p->ents[e].global].is_static;
		/* (by its link name: a module's functions are mangled) */
		const struct ir_symbol *y = e >= 0 && p->ents[e].global >= 0 ? &p->symbols[p->globals[p->ents[e].global].symbol] : NULL;
		p->emit(p->emit_ctx, ir, y ? y->name : p->lex.source + d->name.offset, y ? y->length : d->name.length, is_static);
	}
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
	u8 bit_offset, bit_width; /* a bit-field (in the unit at `offset`) */
};

struct init_list {
	struct init_item *v;
	u32 n, cap;
	struct value pending; /* an expression parsed ahead (brace elision), used by the next leaf */
	bool has_pending;
	u8 bf_offset, bf_width; /* the next leaf is this bit-field */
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

/* An array of wchar_t, char16_t or char32_t (int, unsigned short, unsigned int on Linux). */
static bool is_wide_array(struct parser *p, type_id t)
{
	struct types *ts = &p->types;
	if (!type_is_array(ts, t))
		return false;
	enum type_kind k = type_kind(ts, type_unqualified(ts, type_base(ts, t)));
	return k == TY_INT || k == TY_USHORT || k == TY_UINT;
}

/* An array a string literal can initialize (C11 6.7.9p14-15). */
static bool is_string_array(struct parser *p, type_id t)
{
	return is_char_array(p, t) || is_wide_array(p, t);
}

/* Can string literal `v` initialize array `t`? Reports why not. */
static bool string_fits(struct parser *p, type_id t, struct value v)
{
	struct types *ts = &p->types;
	type_id se = type_unqualified(ts, type_base(ts, v.type));
	type_id ae = type_unqualified(ts, type_base(ts, t));
	bool wide = se != TY_CHAR;
	if (!wide && is_char_array(p, t))
		return true;
	if (wide && ae == se)
		return true;
	if (wide && is_char_array(p, t))
		error_value(p, v, "initializing char array with wide string literal");
	else if (!wide)
		error_value(p, v, "initializing wide char array with non-wide string literal");
	else
		error_value(p, v, "initializing wide char array with incompatible wide string literal");
	return false;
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

	if (!next_init_expr(p, l, &v))
		return false;

	if (is_string_array(p, *t) && (v.flags & V_STRING)) {
		u32 length = type_get(ts, v.type)->count; /* including the NUL */
		if (!string_fits(p, *t, v)) {
			if (!type_is_complete(ts, *t)) /* no follow-up "incomplete type" errors */
				*t = type_array(ts, type_base(ts, *t), length, true);
			discard(p, v);
			return true;
		}
		if (!type_is_complete(ts, *t))
			*t = type_array(ts, type_base(ts, *t), length, true);
		u32 size = type_get(ts, *t)->count;
		u32 unit = type_get(ts, type_base(ts, *t))->size;
		if (length > size + 1)
			warning_at(p, v.begin, v.end - v.begin, "initializer-string for char array is too long");
		init_add(p, l, (struct init_item) { .offset = offset, .type = *t, .v = v,
						    .length = (length < size ? length : size) * unit });
		return true;
	}
	if (type_is_array(ts, *t)) {
		error_value(p, v, "array initializer must be an initializer list%s",
			    is_char_array(p, *t) ? " or string literal" : "");
		discard(p, v);
		return true;
	}
	if (type_kind(ts, *t) == TY_SLICE) {
		struct value parts[2];
		if (slice_array_parts(p, *t, v, parts)) {
			init_add(p, l, (struct init_item) { .offset = offset, .type = parts[0].type, .v = parts[0] });
			init_add(p, l, (struct init_item) { .offset = offset + 8, .type = TY_ULONG, .v = parts[1] });
		} else if (convert_implicit(p, &v, *t, CONV_INIT)) {
			init_add(p, l, (struct init_item) { .offset = offset, .type = *t, .v = v });
		} else {
			discard(p, v);
		}
		return true;
	}
	rvalue(p, &v);
	if (type_is_record(ts, *t)) {
		if (type_unqualified(ts, v.type) != type_unqualified(ts, *t)) {
			error_value(p, v, "initializing '%s' with an expression of incompatible type '%s'",
				    tname(p, *t, NULL), tname(p, v.type, NULL));
			discard(p, v);
			return true;
		}
		init_add(p, l, (struct init_item) { .offset = offset, .type = *t, .v = v });
		return true;
	}
	u8 bf_offset = l->bf_offset, bf_width = l->bf_width;
	l->bf_offset = l->bf_width = 0;
	if (!convert_implicit(p, &v, *t, CONV_INIT)) {
		discard(p, v);
		return true;
	}
	if (bf_width && is_imm(v)) {
		char x[48], y[48];
		struct value r = bitfield_truncate(p, v, *t, bf_width);
		if (convert(p, r, *t).imm != v.imm)
			warning_at(p, v.begin, v.end - v.begin, "implicit truncation from '%s' to bit-field changes value from %s to %s",
				   tname(p, v.type, NULL), imm_text(p, v.type, v.imm, x), imm_text(p, r.type, r.imm, y));
	}
	init_add(p, l, (struct init_item) { offset, *t, v, 0, bf_offset, bf_width });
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
		if (is_string_array(p, t) && match_peek(p, TOKEN_STRING))
			return init_expr(p, &t, offset, l);
		struct value v;
		if (!parse_assignment(p, &v))
			return false;
		l->pending = v;
		l->has_pending = true;
	}
	struct value *v = &l->pending;
	if ((is_string_array(p, t) && (v->flags & V_STRING))
			|| (type_kind(ts, t) == TY_SLICE && (type_is_array(ts, v->type) || (v->flags & V_STRING_CHOICE)))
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
			error_value(p, v, "array designator cannot initialize non-array type '%s'", tname(p, t, NULL));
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
			error_tok(p, name, "field designator cannot initialize a non-struct, non-union type '%s'", tname(p, t, NULL));
			return false;
		}
		u32 off;
		const struct member *m = type_member(ts, t, member_symbol(p, t, name), &off);
		if (!m) {
			error_tok(p, name, "field designator '%.*s' does not refer to any field in type '%s'", TOK(p, name),
				  tname(p, t, NULL));
			return false;
		}
		if (m->flags & MF_BITFIELD) {
			l->bf_offset = m->bit_offset;
			l->bf_width = m->bit_width;
		}
		bool ok = init_designated(p, m->type, offset + off, l);
		l->bf_offset = l->bf_width = 0;
		return ok;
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
		u32 sym = member_symbol(p, t, p->tok);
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
	struct type ty = *type_get(ts, type_unqualified(ts, t));
	bool complete = ty.flags & TF_COMPLETE;
	u32 capacity = is_array ? (complete ? ty.count : UINT32_MAX) : (ty.kind == TY_UNION ? 1 : ty.nmembers);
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
			if (ty.kind == TY_UNION)
				index = capacity;
		} else {
			/* Unnamed bit-fields are padding: not initialized (C11 6.7.9p9). */
			while (!is_array && index < capacity && ts->members[ty.members + index].symbol == MEMBER_UNNAMED)
				index += 1;
			if (index >= capacity) {
				if (!braced)
					break;
				warning_at(p, p->tok.offset, p->tok.length, "excess elements in %s initializer",
					   is_array ? "array" : ty.kind == TY_UNION ? "union" : "struct");
				skip_excess(p, l);
				break;
			}
			type_id sub;
			u32 off;
			if (is_array) {
				sub = type_base(ts, t);
				off = offset + index * type_get(ts, sub)->size;
			} else {
				const struct member *m = &ts->members[ty.members + index];
				sub = type_qualified(ts, m->type, type_get(ts, t)->quals);
				off = offset + m->offset;
				if (m->flags & MF_BITFIELD) {
					l->bf_offset = m->bit_offset;
					l->bf_width = m->bit_width;
				}
			}
			bool sub_ok = init_sub(p, sub, off, l);
			l->bf_offset = l->bf_width = 0;
			if (!sub_ok)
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

/*
 * After an error inside a braced list: up to and including its closing
 * token (nested groups skipped whole), so that the statement around it
 * resynchronizes where it should, not at this list's `}`.
 */
static void skip_to_close(struct parser *p, enum token_type close)
{
	u32 depth = 0;
	while (!match_peek(p, TOKEN_END)) {
		enum token_type k = p->tok.type;
		if (k == TOKEN_LCURLY || k == TOKEN_LPAREN || k == TOKEN_LSQUARE) {
			depth++;
		} else if (k == TOKEN_RCURLY || k == TOKEN_RPAREN || k == TOKEN_RSQUARE) {
			if (!depth) {
				if (k == close)
					advance(p);
				return;
			}
			depth--;
		}
		advance(p);
	}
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
			if (!init_sub(p, *t, offset, l)) {
				skip_to_close(p, TOKEN_RCURLY);
				return false;
			}
			if (match(p, TOKEN_COMMA) && !match_peek(p, TOKEN_RCURLY)) {
				warning_at(p, p->tok.offset, p->tok.length, "excess elements in scalar initializer");
				skip_excess(p, l);
			}
		} else {
			init_add(p, l, (struct init_item) { .offset = offset, .type = *t, .v = imm_value(type_unqualified(ts, *t), 0, open.offset, open.offset, V_ICE) });
		}
		return expect_closing(p, TOKEN_RCURLY, "'}'", open);
	}
	if (!init_fill(p, t, offset, l, true)) {
		skip_to_close(p, TOKEN_RCURLY);
		return false;
	}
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

/* Static initializers become bytes and relocations; they must be constant. */
static void emit_static_init(struct parser *p, u32 g, struct init_list *l)
{
	struct types *ts = &p->types;
	global_ensure_data(p, g);
	for (u32 i = 0; i < l->n; i++) {
		struct init_item *it = &l->v[i];
		u8 *data = p->globals[g].data + it->offset;
		if (it->length) {
			u32 sg;
			i64 off;
			if (ir_address_constant(&p->ir, it->v.addr, &sg, &off)) {
				memcpy(data, p->globals[sg].data + off, it->length);
				p->globals[sg].dropped = true;
			}
			continue;
		}
		if (type_is_record(ts, it->type)) {
			error_value(p, it->v, "initializer element is not a compile-time constant");
			continue;
		}
		u32 size = type_get(ts, it->type)->size;
		if (it->bit_width && is_imm(it->v)) {
			u64 unit = 0, field = it->bit_width >= 64 ? ~0ull : (1ull << it->bit_width) - 1;
			for (u32 b = 0; b < size && b < 8; b++)
				unit |= (u64)data[b] << (8 * b);
			unit = (unit & ~(field << it->bit_offset)) | (((u64)it->v.imm & field) << it->bit_offset);
			for (u32 b = 0; b < size && b < 8; b++)
				data[b] = (u8)(unit >> (8 * b));
			continue;
		}
		if (is_imm(it->v)) {
			i64 bits = it->v.imm;
			if (irt(p, it->type).kind == IRT_FLOAT) {
				ir_float_bytes(irt(p, it->type), bits, data);
				continue;
			}
			for (u32 b = 0; b < size && b < 8; b++)
				data[b] = (u8)((u64)bits >> (8 * b)); /* little endian */
			continue;
		}
		u32 sym;
		i64 off;
		if (type_is_pointer(ts, it->type) && ir_address_constant(&p->ir, it->v.node, &sym, &off)) {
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
		u32 sg;
		i64 off;
		if (it->length && it->length <= 64 && ir_address_constant(&p->ir, it->v.addr, &sg, &off)) {
			/* A short string: store its bytes (8 at a time; the zeros are already there). */
			const u8 *bytes = p->globals[sg].data + off;
			p->globals[sg].dropped = true;
			for (u32 at = 0; at < it->length;) {
				u32 n = it->length - at >= 8 ? 8 : it->length - at >= 4 ? 4 : it->length - at >= 2 ? 2 : 1;
				u64 word = 0;
				for (u32 b = 0; b < n; b++)
					word |= (u64)bytes[at + b] << (8 * b);
				if (word) {
					struct ctype ct = { IRT_INT, (u8)(8 * n) };
					ir_ref addr = offset_addr(p, base, it->offset + at);
					set_mem(p, ir_store(&p->ir, p->ctrl, p->mem, addr, ir_const(&p->ir, ct, (i64)word), false));
				}
				at += n;
			}
			continue;
		}
		ir_ref addr = offset_addr(p, base, it->offset);
		pin(p, addr);
		if (it->length)
			set_mem(p, ir_copy(&p->ir, p->ctrl, p->mem, addr, it->v.addr, it->length));
		else if (it->bit_width)
			store_bitfield(p, addr, it->type, it->bit_offset, it->bit_width, it->v);
		else
			store_to(p, addr, it->type, it->v);
		unpin(p, addr);
	}
}

static void emit_compound_literal(struct parser *p, type_id *t, struct token open, struct value *out, bool *ok)
{
	struct init_list l = { 0 };
	*ok = parse_initializer(p, t, &l);
	u32 end = prev_end(p);
	if (!p->in_function) {
		char name[32];
		int len = snprintf(name, sizeof(name), ".compoundliteral.%u", p->ncompound++);
		u32 g = new_global(p, keep_name(p, name, (u32)len), (u32)len, *t, open.offset, end - open.offset);
		struct global *gl = &p->globals[g];
		gl->is_static = gl->defined = gl->initialized = true;
		sync_symbol(p, g);
		if (*ok)
			emit_static_init(p, g, &l);
		init_release(p, &l);
		*out = lvalue_at(ir_global(&p->ir, g), *t, open.offset, end);
		return;
	}
	struct token mark = open; /* names the slot in diagnostics: a compound literal */
	ir_ref slot = local_slot(p, *t, mark);
	pin(p, slot);
	if (*ok)
		emit_local_init(p, slot, *t, &l);
	init_release(p, &l);
	unpin(p, slot);
	*out = lvalue_at(slot, *t, open.offset, end);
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
	if (type_is_vm(ts, d->type)) {
		error_tok(p, d->name, file_scope ? "variably modified type '%s' not allowed at file scope"
				      : ds->storage == SC_EXTERN ? "variably modified type '%s' cannot have linkage"
					: "variable length array declaration cannot have 'static' storage duration",
			  tname(p, d->type, NULL));
		skip_initializer(p);
		return;
	}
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
				  tname(p, d->type, NULL), tname(p, e->type, NULL));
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
		u32 length;
		const char *name = global_name(p, d->name, &length);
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
		p->globals[g].is_thread_local = ds->is_thread_local;
		sync_symbol(p, (u32)g);
		struct entity *e = &p->ents[idx];
		e->in_memory = true;
		e->global = (i32)g;
		e->init = true;
	}

	struct entity *e = &p->ents[idx];
	struct global *gl = &p->globals[e->global];
	set_section(p, gl, ds->section, d->name);
	if (!is_extern || match_peek(p, TOKEN_EQ))
		gl->defined = true;
	if (ds->align > gl->align)
		gl->align = ds->align;
	if (gl->is_thread_local != ds->is_thread_local && prev >= 0) {
		error_tok(p, d->name, ds->is_thread_local ? "thread-local declaration of '%.*s' follows non-thread-local declaration"
							  : "non-thread-local declaration of '%.*s' follows thread-local declaration",
			  TOK(p, d->name));
		note_at(p, e->decl_offset, e->decl_length, "previous declaration is here");
	}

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
	struct init_list l = { 0 };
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
	bool has_init = match_peek(p, TOKEN_EQ);
	type_id t = d->type;

	if (!type_is_complete(ts, t) && !(type_is_array(ts, t) && has_init)) {
		error_tok(p, d->name, "variable has incomplete type '%s'", tname(p, t, NULL));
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

	if (is_vla(p, t)) {
		if (has_init) {
			error_tok(p, p->tok, "variable-sized object may not be initialized");
			skip_initializer(p);
		}
		ir_ref addr = vla_allocate(p, t, d->name);
		e = &p->ents[idx];
		e->in_memory = true;
		e->init = true;
		e->addr = addr;
		pin(p, addr);
		return true;
	}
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
		e->addr = local_slot_aligned(p, t, d->name, ds->align);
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
		e->addr = local_slot_aligned(p, t, d->name, ds->align);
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

/* _Alignas and _Thread_local only apply to (some) objects (C11 6.7.1p3, 6.7.5p2); dropped after an error. */
static bool check_object_specifiers(struct parser *p, struct declspec *ds, struct declarator *d, bool file_scope)
{
	struct types *ts = &p->types;
	bool ok = true;
	bool object = type_kind(ts, d->type) != TY_FUNCTION && ds->storage != SC_TYPEDEF;
	if (ds->is_thread_local) {
		if (!object) {
			error_tok(p, ds->thread_tok, "'_Thread_local' is only allowed on variable declarations");
			ok = false;
		}
		if (!file_scope && ds->storage != SC_STATIC && ds->storage != SC_EXTERN) {
			error_tok(p, ds->thread_tok, "'_Thread_local' variables must have global storage");
			ok = false;
		}
	}
	if (ds->align) {
		if (!object) {
			error_tok(p, ds->align_tok, "'_Alignas' attribute only applies to variables and fields");
			ok = false;
		}
		if (ds->storage == SC_REGISTER) {
			error_tok(p, ds->align_tok, "'_Alignas' attribute cannot be applied to a variable with 'register' storage class");
			ok = false;
		}
		u32 natural = type_get(ts, d->type)->align;
		if (type_is_complete(ts, d->type) && ds->align < natural) {
			error_tok(p, ds->align_tok, "requested alignment is less than minimum alignment of %u for type '%s'",
				  natural, tname(p, d->type, NULL));
			ok = false;
		}
	}
	if (!ok) {
		/* Declare it all the same, without the specifiers: no follow-up errors. */
		ds->is_thread_local = false;
		ds->align = 0;
	}
	return ok;
}

static void parse_init_declarators(struct parser *p, struct declspec *ds_in, bool file_scope, struct token start)
{
	struct declspec ds = *ds_in;
	const struct declspec original = ds;
	struct types *ts = &p->types;
	if (match(p, TOKEN_SEMICOLON)) {
		if (!ds.declared_tag)
			warning_at(p, start.offset, p->prev.offset - start.offset, "declaration does not declare anything");
		return;
	}
	if (file_scope && (ds.storage == SC_AUTO || ds.storage == SC_REGISTER))
		error_at(p, ds.storage_offset, ds.storage_length, "illegal storage class on file-scoped variable");

	for (bool first = true;; first = false) {
		ds = original;
		struct declarator d;
		if (!parse_declarator(p, &ds, &d, NAME_REQUIRED)) {
			if (file_scope)
				sync_top(p);
			return;
		}
		while (is_attribute(p, p->tok)) {
			if (!parse_attribute(p, &ds)) {
				free(d.params);
				return;
			}
		}
		u8 interrupt = ds.interrupt;
		if (ds.section && (ds.storage == SC_TYPEDEF ||
		    (type_kind(ts, d.type) != TY_FUNCTION && !file_scope && ds.storage != SC_STATIC && ds.storage != SC_EXTERN)))
			error_tok(p, d.name, "section attribute requires a function or an object with static storage");
		if (interrupt && (type_kind(ts, d.type) != TY_FUNCTION || ds.storage == SC_TYPEDEF))
			error_tok(p, d.name, "interrupt attribute applies only to functions");
		check_object_specifiers(p, &ds, &d, file_scope);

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
				if (file_scope && imported_at(p, d.name.offset)) {
					/* an imported module's function: its prototype (a static one is private) */
					if (ds.storage != SC_STATIC)
						declare_function(p, &d, false, false);
					free(d.params);
					if (definition) {
						skip_group(p);
						return;
					}
					if (!match(p, TOKEN_COMMA))
						break;
					continue;
				}
				if (definition && (!file_scope || !first || !d.is_function)) {
					error_tok(p, p->tok, !file_scope ? "function definition is not allowed here"
							     : !first ? "expected ';' after top level declarator"
								      : "function definitions need a parameter list right after the name");
					free(d.params);
					sync_top(p);
					return;
				}
				i32 declared = declare_function(p, &d, definition, ds.storage == SC_STATIC);
				if (declared >= 0) {
					struct global *fn = &p->globals[p->ents[declared].global];
					if (interrupt && fn->interrupt && interrupt != fn->interrupt)
						error_tok(p, d.name, "conflicting interrupt attributes");
					if (interrupt)
						fn->interrupt = interrupt;
					interrupt = fn->interrupt;
					set_section(p, fn, ds.section, d.name);
					ds.section = fn->section;
				}
				if (definition) {
					struct token open = p->tok;
					advance(p);
					parse_function_body(p, &d, open, interrupt, ds.section); /* checked even after a conflict */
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
			} else if (file_scope && imported_at(p, d.name.offset)) {
				/* an imported module's object: declared extern (a static one is private) */
				skip_import_initializer(p);
				if (ds.storage != SC_STATIC) {
					struct declspec ext = ds;
					ext.storage = SC_EXTERN;
					declare_static_object(p, &ext, &d, file_scope);
				}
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
		if (gl->is_function || !gl->defined || gl->dropped)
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
							    p->symbols[gl->relocs[i].symbol].length, gl->relocs[i].addend,
							    p->symbols[gl->relocs[i].symbol].is_static };
		u32 align = t->align ? t->align : 1;
		if (gl->align > align)
			align = gl->align;
		type_id elem = gl->type;
		while (type_is_array(ts, elem))
			elem = type_base(ts, elem);
		struct global_info info = {
			.name = p->symbols[g].name, .name_length = p->symbols[g].length,
			.size = size, .align = align, .data = gl->data, .relocs = relocs, .nrelocs = gl->nrelocs,
			.is_static = gl->is_static, .is_thread_local = gl->is_thread_local,
			.section = gl->section,
			.debug_type = gl->type, .debug_decl = gl->decl_offset,
			.debug_name_length = gl->is_string ? 0 : gl->decl_length,
			.is_readonly = gl->is_string || (type_get(ts, elem)->quals & Q_CONST),
		};
		if (p->d->errors == 0 && p->emit_global)
			p->emit_global(p->emit_ctx, &info);
		if (relocs != rs)
			free(relocs);
	}
}

bool parse_translation_unit(const char *source, u32 size, struct diag *d, const struct options *opt,
			    function_callback emit, global_callback emit_global, void *ctx)
{
	struct parser p;
	memset(&p, 0, sizeof(p));
	p.func_global = -1;
	p.d = d;
	p.opt = opt;
	p.emit = emit;
	p.emit_global = emit_global;
	p.emit_ctx = ctx;

	lexer_init(&p.lex, source, size);
	symbols_init(&p.syms, source);
	types_init(&p.types, source);
	ir_init(&p.ir);
	p.ir.debug = opt->debug;
	p.ir.on_subsume = on_subsume;
	p.ir.on_subsume_ctx = &p;
	p.ir.inline_lookup = inline_lookup;
	p.ir.inline_ctx = &p;
	p.ir.inline_owner = &p;
	p.ir.symbol_lookup = symbol_lookup;
	p.arena = arena_init(64 * 1024);
	advance(&p);

	while (!match_peek(&p, TOKEN_END)) {
		u32 before = p.tok.offset;
		if (parse_module_statement(&p))
			continue;
		parse_declaration(&p, true);
		if (p.tok.offset == before && !match_peek(&p, TOKEN_END))
			advance(&p); /* guarantee progress after an error */
	}
	emit_globals(&p);
	if (!d->errors && opt->finish_debug)
		opt->finish_debug(ctx, &p.types);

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
	free(p.file_module);
	free(p.file_kind);
	free(p.aliases);
	free(p.globals);
	free(p.symbols);
	for (u32 i = 0; i < p.capinlinable; i++)
		ir_saved_free(p.inlinable[i]);
	free(p.inlinable);
	free(p.addr_taken);
	free(p.labels);
	free(p.label_of);
	free(p.vlas);
	free(p.litbuf);
	free(p.vscopes);
	free(p.vobjs);
	free(p.taken);
	free(p.slot_names);
	return d->errors == 0;
}
