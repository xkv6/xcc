#include <inttypes.h>
#include <stdio.h>
#include "parser.h"
#include "lexer.h"

struct parser {
	struct lexer lex;
	struct token tok;  /* current token, not yet consumed */
	struct token prev; /* last consumed token */
	struct ir *ir;
	ir_ref ctrl;       /* current control node */
	u32 errors;
	u32 depth;         /* expression nesting, bounded to protect the C stack */
};

#define MAX_NESTING 4096

static void report(struct parser *p, struct token at, const char *kind, const char *msg)
{
	struct source_pos pos = lexer_position(p->lex.source, at.offset);
	fprintf(stderr, "\x1b[1m%s\x1b[0m\x1b[1m:%" PRIu32 ":%" PRIu32 ":\x1b[0m %s\n",
		kind, pos.row, pos.column, msg);
}

/* Consume a token. Lexer errors are reported here and skipped. */
static void advance(struct parser *p)
{
	p->prev = p->tok;
	for (;;) {
		p->tok = lexer_next(&p->lex);
		if (p->tok.type != TOKEN_ERROR)
			break;
		report(p, p->tok, "\x1b[31merror", p->lex.error);
		p->errors += 1;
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
				return;
			default:
				advance(p);
		}
	}
}

/* Report an error at the current token and resynchronize. */
static void error(struct parser *p, const char *msg)
{
	report(p, p->tok, "\x1b[31merror", msg);
	p->errors += 1;
	parser_sync(p);
}

static void warning(struct parser *p, struct token at, const char *msg)
{
	report(p, at, "\x1b[35mwarning", msg);
}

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
 * An expression value: either an IR node, or (when `node` is
 * IR_NONE) the compile-time constant `imm`. Constants are only
 * turned into IR nodes when they meet a non-constant operand, so
 * constant subexpressions never touch the graph.
 */
struct value {
	ir_ref node;
	i64 imm;
};

static bool value_is_const(struct value v)
{
	return v.node == IR_NONE;
}

/* The IR node for `v`, creating a constant node if needed. */
static ir_ref materialize(struct parser *p, struct value v)
{
	return v.node ? v.node : ir_const(p->ir, v.imm);
}

/* Wrap a constructor result, turning an unused constant node back into an immediate. */
static struct value from_node(struct parser *p, ir_ref r)
{
	if (ir_is_const(p->ir, r) && ir_node(p->ir, r)->nout == 0) {
		i64 imm = ir_node(p->ir, r)->u.value;
		ir_kill_if_unused(p->ir, r);
		return (struct value) { IR_NONE, imm };
	}
	return (struct value) { r, 0 };
}

static bool parse_expression(struct parser *p, struct value *out);
static bool parse_unary_inner(struct parser *p, struct value *out);

static bool parse_unary(struct parser *p, struct value *out)
{
	if (p->depth >= MAX_NESTING) {
		error(p, "expression nested too deeply.");
		return false;
	}
	p->depth += 1;
	bool ok = parse_unary_inner(p, out);
	p->depth -= 1;
	return ok;
}

static bool parse_unary_inner(struct parser *p, struct value *out)
{
	struct token t = p->tok;
	struct value v;
	u64 n;

	switch (t.type) {
		case TOKEN_INTEGER:
			if (!parse_integer(p, t, &n))
				return false;
			advance(p);
			*out = (struct value) { IR_NONE, (i64)n };
			return true;
		case TOKEN_LPAREN:
			advance(p);
			if (!parse_expression(p, out))
				return false;
			if (!match(p, TOKEN_RPAREN)) {
				error(p, "expected `)`.");
				return false;
			}
			return true;
		case TOKEN_MINUS:
			advance(p);
			if (!parse_unary(p, &v))
				return false;
			if (value_is_const(v) && ir_fold(NODE_MINUS, v.imm, 0, &out->imm)) {
				out->node = IR_NONE;
				return true;
			}
			*out = from_node(p, ir_unary(p->ir, NODE_MINUS, materialize(p, v)));
			return true;
		default:
			error(p, "expected expression.");
			return false;
	}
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
	if (lhs->node)
		ir_keep(p->ir, lhs->node);
	bool ok = operand(p, &rhs);
	if (lhs->node)
		ir_unkeep(p->ir, lhs->node);
	if (!ok)
		return false;

	if (op == NODE_DIV && value_is_const(rhs) && rhs.imm == 0)
		warning(p, op_tok, "division by zero.");

	if (value_is_const(*lhs) && value_is_const(rhs) && ir_fold(op, lhs->imm, rhs.imm, &lhs->imm))
		return true;

	ir_ref a = materialize(p, *lhs);
	ir_ref b = materialize(p, rhs); /* ir_const() never deletes nodes */
	*lhs = from_node(p, ir_binary(p->ir, op, a, b));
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

static bool parse_expression(struct parser *p, struct value *out)
{
	return parse_addition(p, out);
}

static ir_ref parse_statement(struct parser *p)
{
	if (match(p, TOKEN_RETURN)) {
		struct value v;
		if (!parse_expression(p, &v))
			return IR_NONE;

		if (!match(p, TOKEN_SEMICOLON)) {
			error(p, "expected `;`.");
			return IR_NONE;
		}

		return ir_return(p->ir, p->ctrl, materialize(p, v));
	}

	error(p, "expected statement.");
	return IR_NONE;
}

bool ir_parse(struct ir *ir, const char *source, u32 size)
{
	struct parser p = { .ir = ir };

	lexer_init(&p.lex, source, size);
	advance(&p);

	p.ctrl = ir_start(ir);

	if (parse_statement(&p) && !match_peek(&p, TOKEN_END))
		error(&p, "expected end of input.");

	return p.errors == 0;
}
