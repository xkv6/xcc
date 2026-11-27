#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "parser.h"
#include "lexer.h"
#include "symbol.h"
#include "mem.h"

/*
 * An expression value: either an IR node, or (when `node` is
 * IR_NONE) the compile-time constant `imm`. Constants are only
 * turned into IR nodes when they meet a non-constant operand, so
 * constant subexpressions never touch the graph.
 *
 * `var` is non-zero (variable index + 1) when the value was read
 * directly from a variable, i.e. the expression is an lvalue.
 */
struct value {
	ir_ref node;
	u32 var;
	i64 imm;
};

/*
 * A variable binding. In Sea of Nodes a local variable is not a
 * memory location: it is just a name for the node holding its
 * current value, so assignment re-binds the name. Bound nodes are
 * pinned (ir_keep) while the binding holds them.
 */
struct var {
	u32 symbol;
	i32 prev;   /* previous binding of the same symbol, -1 if none */
	u32 depth;  /* scope depth it was declared at */
	bool init;
	struct value v;
};

struct parser {
	struct lexer lex;
	struct token tok;  /* current token, not yet consumed */
	struct token prev; /* last consumed token */
	u32 errors;
	u32 depth;         /* syntactic nesting, bounded to protect the C stack */

	struct ir ir;
	ir_ref ctrl;       /* current control node; IR_NONE after a return */
	bool returns_void;

	struct symbols syms;
	struct var *vars;  /* scope stack */
	u32 nvars, varcap;
	u32 scope_depth;

	struct token *params;
	u32 nparams, paramcap;

	function_callback emit;
	void *emit_ctx;
};

#define MAX_NESTING 4096

/* ---------------------------------------------------------------- */
/* Diagnostics and token handling                                   */
/* ---------------------------------------------------------------- */

static void vreport(struct parser *p, struct token at, const char *kind, const char *fmt, va_list ap)
{
	struct source_pos pos = lexer_position(p->lex.source, at.offset);
	fprintf(stderr, "\x1b[1m%s\x1b[0m\x1b[1m:%" PRIu32 ":%" PRIu32 ":\x1b[0m ", kind, pos.row, pos.column);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
}

/* Report an error at `at` without resynchronizing. */
static void error_at(struct parser *p, struct token at, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vreport(p, at, "\x1b[31merror", fmt, ap);
	va_end(ap);
	p->errors += 1;
}

static void warning(struct parser *p, struct token at, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vreport(p, at, "\x1b[35mwarning", fmt, ap);
	va_end(ap);
}

/* Consume a token. Lexer errors are reported here and skipped. */
static void advance(struct parser *p)
{
	p->prev = p->tok;
	for (;;) {
		p->tok = lexer_next(&p->lex);
		if (p->tok.type != TOKEN_ERROR)
			break;
		error_at(p, p->tok, "%s", p->lex.error);
	}
}

/*
 * Check if the current token type is the same as `type`,
 * without consuming it.
 */
static bool match_peek(struct parser *p, enum token_type type)
{
	return p->tok.type == type;
}

/* Same as `match_peek()` but it consumes the token. */
static bool match(struct parser *p, enum token_type type)
{
	if (p->tok.type == type) {
		advance(p);
		return true;
	}
	return false;
}

/*
 * When an error is encountered, try to find a
 * token that could define a part of the code
 * which doesn't depend on the one giving the
 * error. This is needed to print multiple errors
 * instead of just failing at the first one.
 */
static void parser_sync(struct parser *p)
{
	while (p->tok.type != TOKEN_END) {
		if (p->prev.type == TOKEN_SEMICOLON || p->prev.type == TOKEN_RCURLY)
			return;

		switch (p->tok.type) {
			case TOKEN_STRUCT:
			case TOKEN_ENUM:
			case TOKEN_UNION:
			case TOKEN_IF:
			case TOKEN_WHILE:
			case TOKEN_DO:
			case TOKEN_FOR:
			case TOKEN_RETURN:
			case TOKEN_SWITCH:
			case TOKEN_INT:
			case TOKEN_VOID:
			case TOKEN_RCURLY:
				return;
			default:
				advance(p);
		}
	}
}

/* Report an error at the current token and resynchronize. */
static void error(struct parser *p, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vreport(p, p->tok, "\x1b[31merror", fmt, ap);
	va_end(ap);
	p->errors += 1;
	parser_sync(p);
}

static bool expect(struct parser *p, enum token_type type, const char *what)
{
	if (match(p, type))
		return true;
	error(p, "expected %s.", what);
	return false;
}

static bool enter(struct parser *p)
{
	if (p->depth >= MAX_NESTING) {
		error(p, "nested too deeply.");
		return false;
	}
	p->depth += 1;
	return true;
}

static void leave(struct parser *p)
{
	p->depth -= 1;
}

/* ---------------------------------------------------------------- */
/* Values and scopes                                                */
/* ---------------------------------------------------------------- */

static struct value imm_value(i64 imm)
{
	return (struct value) { .node = IR_NONE, .var = 0, .imm = imm };
}

static bool value_is_const(struct value v)
{
	return v.node == IR_NONE;
}

/* The IR node for `v`, creating a constant node if needed. */
static ir_ref materialize(struct parser *p, struct value v)
{
	return v.node ? v.node : ir_const(&p->ir, v.imm);
}

/* Wrap a constructor result, turning an unused constant node back into an immediate. */
static struct value from_node(struct parser *p, ir_ref r)
{
	if (ir_is_const(&p->ir, r) && ir_node(&p->ir, r)->nout == 0) {
		i64 imm = ir_node(&p->ir, r)->u.value;
		ir_kill_if_unused(&p->ir, r);
		return imm_value(imm);
	}
	return (struct value) { .node = r, .var = 0, .imm = 0 };
}

/* Throw away an expression result (deleting its node if nothing uses it). */
static void discard(struct parser *p, struct value v)
{
	if (v.node)
		ir_kill_if_unused(&p->ir, v.node);
}

static void pin(struct parser *p, struct value v)
{
	if (v.node)
		ir_keep(&p->ir, v.node);
}

static void unpin(struct parser *p, struct value v)
{
	if (v.node)
		ir_unkeep(&p->ir, v.node);
}

static void scope_push(struct parser *p)
{
	p->scope_depth += 1;
}

static void scope_pop(struct parser *p)
{
	while (p->nvars && p->vars[p->nvars - 1].depth == p->scope_depth) {
		struct var *v = &p->vars[--p->nvars];
		p->syms.syms[v->symbol].binding = v->prev;
		unpin(p, v->v);
		discard(p, v->v);
	}
	p->scope_depth -= 1;
}

static bool declare(struct parser *p, struct token name, struct value v, bool init)
{
	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	i32 prev = p->syms.syms[sym].binding;

	if (prev >= 0 && p->vars[prev].depth == p->scope_depth) {
		error_at(p, name, "redefinition of `%.*s`.", (int)name.length, p->lex.source + name.offset);
		discard(p, v);
		return false;
	}

	if (p->nvars == p->varcap) {
		p->varcap = p->varcap ? p->varcap * 2 : 32;
		p->vars = xrealloc(p->vars, p->varcap * sizeof(*p->vars));
	}

	v.var = 0;
	pin(p, v);
	p->vars[p->nvars] = (struct var) { sym, prev, p->scope_depth, init, v };
	p->syms.syms[sym].binding = (i32)p->nvars;
	p->nvars += 1;
	return true;
}

/* Re-bind variable `index` to `v`. */
static void assign(struct parser *p, u32 index, struct value v)
{
	v.var = 0;
	pin(p, v);
	struct value old = p->vars[index].v;
	p->vars[index].v = v;
	p->vars[index].init = true;
	unpin(p, old);
	discard(p, old);
}

/* ---------------------------------------------------------------- */
/* Expressions                                                      */
/* ---------------------------------------------------------------- */

static int digit_value(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return 99;
}

/*
 * Decode a decimal, octal (0...), hexadecimal (0x...) or binary
 * (0b...) integer constant with an optional u/l suffix.
 */
static bool parse_integer(struct parser *p, struct token t, u64 *out)
{
	const char *s = p->lex.source + t.offset;
	u32 len = t.length, i = 0;
	u32 base = 10;

	if (len > 1 && s[0] == '0') {
		if (s[1] == 'x' || s[1] == 'X') {
			base = 16;
			i = 2;
		} else if (s[1] == 'b' || s[1] == 'B') {
			base = 2;
			i = 2;
		} else {
			base = 8;
			i = 1;
		}
	}

	u32 digits_start = i;
	u64 n = 0;
	bool overflow = false;
	int d;

	while (i < len && (d = digit_value(s[i])) < (int)base) {
		if (n > (UINT64_MAX - (u64)d) / base)
			overflow = true;
		n = n * base + (u64)d;
		i += 1;
	}

	if (i == digits_start && base != 8) {
		error(p, "invalid integer constant.");
		return false;
	}

	/* Suffix: any combination of u/U and l/L/ll/LL, at most 3 characters. */
	u32 suffix = len - i;
	for (u32 j = i; j < len; j++) {
		char c = s[j];
		if (suffix > 3 || (c != 'u' && c != 'U' && c != 'l' && c != 'L')) {
			error(p, "invalid integer constant.");
			return false;
		}
	}

	if (overflow)
		warning(p, t, "integer constant is too large for its type.");

	*out = n;
	return true;
}

/*
 * Compute `*lhs op rhs` into `*lhs`, consuming both. Constants are
 * folded here without creating nodes; `op_tok` locates diagnostics.
 */
static void combine(struct parser *p, enum ir_op op, struct value *lhs, struct value rhs, struct token op_tok)
{
	lhs->var = 0;

	if (op == NODE_DIV && value_is_const(rhs) && rhs.imm == 0)
		warning(p, op_tok, "division by zero.");

	if (value_is_const(*lhs) && value_is_const(rhs) && ir_fold(op, lhs->imm, rhs.imm, &lhs->imm))
		return;

	ir_ref a = materialize(p, *lhs);
	ir_ref b = materialize(p, rhs); /* ir_const() never deletes nodes */
	*lhs = from_node(p, ir_binary(&p->ir, op, a, b));
}

static bool parse_expression(struct parser *p, struct value *out);
static bool parse_assignment(struct parser *p, struct value *out);
static bool parse_unary(struct parser *p, struct value *out);

static bool parse_identifier(struct parser *p, struct value *out)
{
	struct token name = p->tok;
	advance(p);

	u32 sym = symbols_intern(&p->syms, name.offset, name.length);
	i32 index = p->syms.syms[sym].binding;
	if (index < 0) {
		error_at(p, name, "use of undeclared identifier `%.*s`.", (int)name.length, p->lex.source + name.offset);
		parser_sync(p);
		return false;
	}

	struct var *v = &p->vars[index];
	/* Reading before any assignment; `x = ...` is not a read. */
	if (!v->init && !match_peek(p, TOKEN_EQ)) {
		warning(p, name, "variable `%.*s` is uninitialized when used here.",
			(int)name.length, p->lex.source + name.offset);
		v->init = true; /* warn once; the value is indeterminate, use 0 */
	}

	*out = v->v;
	out->var = (u32)index + 1;
	return true;
}

static bool parse_primary(struct parser *p, struct value *out)
{
	struct token t = p->tok;
	u64 n;

	switch (t.type) {
		case TOKEN_INTEGER:
			if (!parse_integer(p, t, &n))
				return false;
			advance(p);
			*out = imm_value((i64)n);
			return true;
		case TOKEN_IDENTIFIER:
			return parse_identifier(p, out);
		case TOKEN_LPAREN:
			advance(p);
			if (!parse_expression(p, out))
				return false;
			return expect(p, TOKEN_RPAREN, "`)`");
		default:
			error(p, "expected expression.");
			return false;
	}
}

/* `x++` / `x--`: re-bind x, the result is the old value. */
static bool parse_postfix(struct parser *p, struct value *out)
{
	if (!parse_primary(p, out))
		return false;

	while (match_peek(p, TOKEN_PLUS_PLUS) || match_peek(p, TOKEN_MINUS_MINUS)) {
		struct token op_tok = p->tok;
		if (!out->var) {
			error(p, "expression is not assignable.");
			return false;
		}
		advance(p);

		u32 index = out->var - 1;
		struct value old = *out;
		old.var = 0;

		pin(p, old); /* survives the re-binding */
		struct value next = old;
		combine(p, op_tok.type == TOKEN_PLUS_PLUS ? NODE_ADD : NODE_SUB, &next, imm_value(1), op_tok);
		assign(p, index, next);
		unpin(p, old);

		*out = old;
	}
	return true;
}

static bool parse_unary_inner(struct parser *p, struct value *out)
{
	struct token t = p->tok;
	struct value v;

	switch (t.type) {
		case TOKEN_MINUS:
			advance(p);
			if (!parse_unary(p, &v))
				return false;
			if (value_is_const(v) && ir_fold(NODE_MINUS, v.imm, 0, &out->imm)) {
				out->node = IR_NONE;
				out->var = 0;
				return true;
			}
			*out = from_node(p, ir_unary(&p->ir, NODE_MINUS, materialize(p, v)));
			return true;
		case TOKEN_PLUS:
			advance(p);
			if (!parse_unary(p, out))
				return false;
			out->var = 0; /* +x is not an lvalue */
			return true;
		case TOKEN_PLUS_PLUS:
		case TOKEN_MINUS_MINUS:
			/* `++x` / `--x`: re-bind x, the result is the new value. */
			advance(p);
			if (!parse_unary(p, &v))
				return false;
			if (!v.var) {
				error_at(p, t, "expression is not assignable.");
				discard(p, v);
				return false;
			}
			u32 index = v.var - 1;
			combine(p, t.type == TOKEN_PLUS_PLUS ? NODE_ADD : NODE_SUB, &v, imm_value(1), t);
			assign(p, index, v);
			*out = v;
			out->var = 0;
			return true;
		default:
			return parse_postfix(p, out);
	}
}

static bool parse_unary(struct parser *p, struct value *out)
{
	if (!enter(p))
		return false;
	bool ok = parse_unary_inner(p, out);
	leave(p);
	return ok;
}

/* Parse the right operand of `op` (the current token) and combine it with `lhs`. */
static bool parse_binary_rhs(struct parser *p, enum ir_op op, struct value *lhs,
		bool (*operand)(struct parser *, struct value *))
{
	struct token op_tok = p->tok;
	struct value rhs;
	advance(p);

	/*
	 * With value numbering, nodes built while parsing the rhs may
	 * share or delete nodes, so pin lhs until it gets a real use.
	 */
	pin(p, *lhs);
	bool ok = operand(p, &rhs);
	unpin(p, *lhs);
	if (!ok)
		return false;

	combine(p, op, lhs, rhs, op_tok);
	return true;
}

static bool parse_term(struct parser *p, struct value *out)
{
	if (!parse_unary(p, out))
		return false;

	for (;;) {
		if (match_peek(p, TOKEN_STAR)) {
			if (!parse_binary_rhs(p, NODE_MUL, out, parse_unary))
				return false;
		} else if (match_peek(p, TOKEN_SLASH)) {
			if (!parse_binary_rhs(p, NODE_DIV, out, parse_unary))
				return false;
		} else {
			return true;
		}
	}
}

static bool parse_addition(struct parser *p, struct value *out)
{
	if (!parse_term(p, out))
		return false;

	for (;;) {
		if (match_peek(p, TOKEN_PLUS)) {
			if (!parse_binary_rhs(p, NODE_ADD, out, parse_term))
				return false;
		} else if (match_peek(p, TOKEN_MINUS)) {
			if (!parse_binary_rhs(p, NODE_SUB, out, parse_term))
				return false;
		} else {
			return true;
		}
	}
}

/* `=` and compound assignment (right-associative). */
static bool parse_assignment_inner(struct parser *p, struct value *out)
{
	if (!parse_addition(p, out))
		return false;

	enum ir_op op;
	switch (p->tok.type) {
		case TOKEN_EQ: op = NODE_DEAD; break; /* plain assignment */
		case TOKEN_PLUS_EQ: op = NODE_ADD; break;
		case TOKEN_MINUS_EQ: op = NODE_SUB; break;
		case TOKEN_STAR_EQ: op = NODE_MUL; break;
		case TOKEN_SLASH_EQ: op = NODE_DIV; break;
		default: return true;
	}

	struct token op_tok = p->tok;
	if (!out->var) {
		error(p, "expression is not assignable.");
		return false;
	}
	advance(p);

	u32 index = out->var - 1;
	struct value lhs = *out;
	struct value rhs;

	if (op != NODE_DEAD)
		pin(p, lhs); /* the old value is needed after parsing the rhs */
	bool ok = parse_assignment(p, &rhs);
	if (op != NODE_DEAD)
		unpin(p, lhs);
	if (!ok)
		return false;

	if (op != NODE_DEAD) {
		combine(p, op, &lhs, rhs, op_tok);
		rhs = lhs;
	}

	assign(p, index, rhs);
	*out = rhs;
	out->var = 0;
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

static bool parse_expression(struct parser *p, struct value *out)
{
	return parse_assignment(p, out);
}

/* ---------------------------------------------------------------- */
/* Statements                                                       */
/* ---------------------------------------------------------------- */

static void parse_statement(struct parser *p);

static void emit_return(struct parser *p, struct value v, bool has_value)
{
	if (!p->ctrl) {
		/* Unreachable: an earlier return already ended the function. */
		if (has_value)
			discard(p, v);
		return;
	}

	ir_return(&p->ir, p->ctrl, has_value ? materialize(p, v) : IR_NONE);
	p->ctrl = IR_NONE;
}

static void parse_return_inner(struct parser *p)
{
	struct token kw = p->prev;
	struct value v;

	if (match(p, TOKEN_SEMICOLON)) {
		if (!p->returns_void) {
			error_at(p, kw, "non-void function should return a value.");
			return;
		}
		emit_return(p, imm_value(0), false);
		return;
	}

	if (!parse_expression(p, &v))
		return;
	if (!expect(p, TOKEN_SEMICOLON, "`;`")) {
		discard(p, v);
		return;
	}
	if (p->returns_void) {
		error_at(p, kw, "void function should not return a value.");
		discard(p, v);
		return;
	}
	emit_return(p, v, true);
}

static void parse_return(struct parser *p)
{
	parse_return_inner(p);
	/* Even a malformed return ends the reachable code, avoiding follow-up warnings. */
	p->ctrl = IR_NONE;
}

/* `int a = 1, b, c = a;` (the `int` is already consumed) */
static void parse_declaration(struct parser *p)
{
	do {
		if (!match_peek(p, TOKEN_IDENTIFIER)) {
			error(p, "expected variable name.");
			return;
		}
		struct token name = p->tok;
		advance(p);

		/*
		 * The scope of a variable starts at its declarator (C11 6.2.1p7),
		 * so in `int x = x + 1;` the initializer already sees the new,
		 * uninitialized x: declare first, then parse the initializer.
		 */
		if (!declare(p, name, imm_value(0), false)) {
			struct value v;
			if (match(p, TOKEN_EQ) && parse_assignment(p, &v))
				discard(p, v); /* still parse the initializer */
			continue;
		}
		u32 index = p->nvars - 1;

		if (match(p, TOKEN_EQ)) {
			struct value v;
			if (!parse_assignment(p, &v)) {
				p->vars[index].init = true; /* don't cascade into more warnings */
				return;
			}
			assign(p, index, v);
		}
	} while (match(p, TOKEN_COMMA));

	expect(p, TOKEN_SEMICOLON, "`;`");
}

/* `{ ... }`, the `{` already consumed. */
static void parse_block(struct parser *p)
{
	scope_push(p);
	while (!match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END)) {
		u32 before = p->tok.offset;
		parse_statement(p);
		if (p->tok.offset == before && !match_peek(p, TOKEN_RCURLY) && !match_peek(p, TOKEN_END))
			advance(p); /* guarantee progress after an error */
	}
	scope_pop(p);
	expect(p, TOKEN_RCURLY, "`}`");
}

static void parse_statement_inner(struct parser *p)
{
	struct value v;

	switch (p->tok.type) {
		case TOKEN_SEMICOLON:
			advance(p);
			return;
		case TOKEN_LCURLY:
			advance(p);
			parse_block(p);
			return;
		case TOKEN_RETURN:
			advance(p);
			parse_return(p);
			return;
		case TOKEN_INT:
			advance(p);
			parse_declaration(p);
			return;
		case TOKEN_IF:
		case TOKEN_WHILE:
		case TOKEN_DO:
		case TOKEN_FOR:
		case TOKEN_SWITCH:
		case TOKEN_GOTO:
		case TOKEN_BREAK:
		case TOKEN_CONTINUE:
			error_at(p, p->tok, "control flow statements are not supported yet.");
			advance(p);
			parser_sync(p);
			return;
		case TOKEN_CHAR:
		case TOKEN_SHORT:
		case TOKEN_LONG:
		case TOKEN_FLOAT:
		case TOKEN_DOUBLE:
		case TOKEN_UNSIGNED:
		case TOKEN_SIGNED:
		case TOKEN_BOOL:
		case TOKEN_VOID:
		case TOKEN_STRUCT:
		case TOKEN_UNION:
		case TOKEN_ENUM:
			error(p, "only `int` variables are supported yet.");
			return;
		default:
			if (!parse_expression(p, &v))
				return;
			expect(p, TOKEN_SEMICOLON, "`;`");
			discard(p, v);
			return;
	}
}

static void parse_statement(struct parser *p)
{
	if (!enter(p))
		return;
	parse_statement_inner(p);
	leave(p);
}

/* ---------------------------------------------------------------- */
/* Functions                                                        */
/* ---------------------------------------------------------------- */

static bool token_is(struct parser *p, struct token t, const char *word)
{
	usize n = strlen(word);
	return t.length == n && memcmp(p->lex.source + t.offset, word, n) == 0;
}

static void add_param(struct parser *p, struct token name)
{
	if (p->nparams == p->paramcap) {
		p->paramcap = p->paramcap ? p->paramcap * 2 : 8;
		p->params = xrealloc(p->params, p->paramcap * sizeof(*p->params));
	}
	p->params[p->nparams++] = name;
}

/* `(void)`, `()` or `(int a, int b, int)`; unnamed parameters have length 0. */
static bool parse_params(struct parser *p)
{
	p->nparams = 0;
	if (!expect(p, TOKEN_LPAREN, "`(`"))
		return false;
	if (match(p, TOKEN_RPAREN))
		return true;
	if (match_peek(p, TOKEN_VOID)) {
		advance(p);
		return expect(p, TOKEN_RPAREN, "`)`");
	}

	do {
		if (!match(p, TOKEN_INT)) {
			error(p, "only `int` parameters are supported yet.");
			return false;
		}
		struct token name = { .offset = p->tok.offset, .length = 0, .type = TOKEN_IDENTIFIER };
		if (match_peek(p, TOKEN_IDENTIFIER)) {
			name = p->tok;
			advance(p);
		}
		add_param(p, name);
	} while (match(p, TOKEN_COMMA));

	return expect(p, TOKEN_RPAREN, "`)`");
}

static void parse_function(struct parser *p)
{
	if (match(p, TOKEN_INT)) {
		p->returns_void = false;
	} else if (match(p, TOKEN_VOID)) {
		p->returns_void = true;
	} else {
		/* Report once, then skip to something that can start a definition. */
		error_at(p, p->tok, "expected function definition.");
		while (!match_peek(p, TOKEN_INT) && !match_peek(p, TOKEN_VOID) && !match_peek(p, TOKEN_END))
			advance(p);
		return;
	}

	if (!match_peek(p, TOKEN_IDENTIFIER)) {
		error(p, "expected function name.");
		return;
	}
	struct token name = p->tok;
	advance(p);

	if (!parse_params(p))
		return;
	if (match(p, TOKEN_SEMICOLON))
		return; /* prototype */
	if (!expect(p, TOKEN_LCURLY, "`{` or `;`"))
		return;

	u32 errors_before = p->errors;
	struct ir *ir = &p->ir;
	ir_reset(ir);
	ir_ref start = ir_start(ir);
	p->ctrl = start;

	scope_push(p);
	for (u32 i = 0; i < p->nparams; i++)
		if (p->params[i].length)
			declare(p, p->params[i], (struct value) { .node = ir_param(ir, start, i) }, true);

	parse_block(p);

	if (p->ctrl) {
		/* Control reaches the closing brace. */
		if (p->returns_void)
			emit_return(p, imm_value(0), false);
		else if (token_is(p, name, "main"))
			emit_return(p, imm_value(0), true); /* C99 5.1.2.2.3 */
		else
			warning(p, p->prev, "control reaches end of non-void function.");
	}
	scope_pop(p);

	if (p->errors == errors_before && p->errors == 0)
		p->emit(p->emit_ctx, ir, p->lex.source + name.offset, name.length);
}

bool parse_translation_unit(const char *source, u32 size, function_callback emit, void *ctx)
{
	struct parser p = { .emit = emit, .emit_ctx = ctx };

	lexer_init(&p.lex, source, size);
	symbols_init(&p.syms, source);
	ir_init(&p.ir);
	advance(&p);

	while (!match_peek(&p, TOKEN_END)) {
		u32 before = p.tok.offset;
		parse_function(&p);
		if (p.tok.offset == before && !match_peek(&p, TOKEN_END))
			advance(&p); /* guarantee progress after an error */
	}

	ir_free(&p.ir);
	symbols_free(&p.syms);
	free(p.vars);
	free(p.params);
	return p.errors == 0;
}
