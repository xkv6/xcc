#define STB_DS_IMPLEMENTATION
#include "stb_ds.h"
#include "parser.h"
#include <stdbool.h>
#include <stdio.h>

static usize last_id = 1;

static struct { char *key; struct ctype *value; } *type_table = NULL;

static bool has_errors = false;
static struct ir_node *current_ctrl = NULL;
static struct ir_node *scope_stack = NULL;

/* Consume a token in the list. */
static void advance(struct parser *p)
{
	p->previous = p->tokens;
	if (p->tokens)
		p->tokens = p->tokens->next;
}

/* Get the current token in the list, without consuming */
static struct token *peek(struct parser *p)
{
	return p->tokens;
}

/*
 * Check if the current token type is the same as `type`,
 * without consuming it.
 */
static bool match_peek(struct parser *p, enum token_type type)
{
	if (p->tokens) {
		return p->tokens->type == type;
	} else {
		return false;
	}
}

/* Same as `match_peek()` but it consumes the token. */
static bool match(struct parser *p, enum token_type type)
{
	if (p->tokens) {
		if (p->tokens->type == type) {
			advance(p);
			return true;
		}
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
	advance(p);

	while (p->tokens) {
		if (p->previous->type == TOKEN_SEMICOLON || p->previous->type == TOKEN_RCURLY)
			return;

		switch (p->tokens->type) {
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

static void error(struct parser *p, char *msg)
{
	printf("\x1b[31m\x1b[1merror\x1b[0m\x1b[1m:%ld:%ld:\x1b[0m %s\n", p->previous->position.row, p->previous->position.column, msg);
	has_errors = true;
	parser_sync(p);
}

static bool type_match(struct ir_node *n1, struct ir_node *n2)
{
	switch (n1->expr_type.kind) {
		case TYPE_INT:
			return n2->expr_type.kind == TYPE_INT && n1->expr_type.data.integer == n2->expr_type.data.integer;
		case TYPE_CONST_INT:
			return n2->expr_type.kind == TYPE_CONST_INT;
		case TYPE_VOID:
			return n2->expr_type.kind == TYPE_VOID;

	}

	return false;
}

static void type_add(char *name, struct ctype *type)
{
	shput(type_table, name, type);
}

static struct ctype *type_get(char *name)
{
	return shget(type_table, name);
}

static void scope_push(void)
{
	symbol_table new_scope = NULL;
	arrput(scope_stack->data.scope, new_scope);
}

static void scope_pop(void)
{
	symbol_table scope = arrpop(scope_stack->data.scope);
	shfree(scope);
}

static void scope_define(char *symbol, struct ir_node *value)
{
	symbol_table scope = scope_stack->data.scope[arrlenu(scope_stack->data.scope)-1];
	shput(scope, symbol, value);
}

static struct ir_node *scope_get(char *symbol)
{
	for (usize i=arrlenu(scope_stack->data.scope); i > 0; i--) {
		symbol_table scope = scope_stack->data.scope[i - 1];
		struct ir_node *value = shget(scope, symbol);
		if (value) return value;
	}

	return NULL;
}

static void type_copy(struct ir_node *src, struct ir_node *dest)
{
	dest = memcpy(&(dest->expr_type), &(src->expr_type), sizeof(struct ctype));
}

static void peephole(struct ir_node *node)
{
	if (node->expr_type.kind == TYPE_CONST_INT) {
		switch (node->type) {
			case NODE_ADD:
				node->type = NODE_CONST_INT;
				node->data.integer = node->inputs[0]->data.integer + node->inputs[1]->data.integer;
				arrfree(node->inputs);
				node->inputs = NULL;
				break;
			case NODE_SUB:
				node->type = NODE_CONST_INT;
				node->data.integer = node->inputs[0]->data.integer - node->inputs[1]->data.integer;
				arrfree(node->inputs);
				node->inputs = NULL;
				break;
			case NODE_MUL:
				node->type = NODE_CONST_INT;
				node->data.integer = node->inputs[0]->data.integer * node->inputs[1]->data.integer;
				arrfree(node->inputs);
				node->inputs = NULL;
				break;
			case NODE_DIV:
				node->type = NODE_CONST_INT;
				node->data.integer = node->inputs[0]->data.integer / node->inputs[1]->data.integer;
				arrfree(node->inputs);
				node->inputs = NULL;
				break;
			case NODE_MINUS:
				node->type = NODE_CONST_INT;
				node->data.integer = -node->inputs[0]->data.integer;
				arrfree(node->inputs);
				node->inputs = NULL;
				break;
			default:
				break;
		}

		return;
	}
}

static u64 parse_integer(struct token *t)
{
	u64 n = 0;
	u64 fact = 1;
	for (usize i=0; i < t->lexeme.length; i++) {
		char c = t->lexeme.base[i];
		n += (c - '0') * fact;
		fact *= 10;
	}

	return n;
}

struct ir_node *ir_parse_expression(struct parser *p);

struct ir_node *ir_parse_atom(struct parser *p)
{
	struct token *current = peek(p);
	struct ir_node *node = NULL;
	struct ir_node *expr = NULL;

	switch (current->type) {
		case TOKEN_INTEGER:
			node = arena_alloc(p->allocator, sizeof(struct ir_node));
			node->type = NODE_CONST_INT;
			node->data.integer = parse_integer(current);
			node->inputs = NULL;
			node->outputs = NULL;
			node->id = last_id++;
			node->expr_type.kind = TYPE_CONST_INT;
			advance(p);
			break;
		case TOKEN_MINUS:
			advance(p);
			expr = ir_parse_expression(p);
			if (!expr) {
				error(p, "expected expression.");
				return NULL;
			}
			node = arena_alloc(p->allocator, sizeof(struct ir_node));
			node->type = NODE_MINUS;
			node->inputs = NULL;
			node->outputs = NULL;
			node->id = last_id++;

			arrput(node->inputs, expr);
			arrput(expr->outputs, node);

			node->expr_type.kind = expr->expr_type.kind;

			peephole(node);
			break;
		default:
			break;
	}

	return node;
}

struct ir_node *ir_parse_term(struct parser *p)
{
	struct ir_node *lhs = ir_parse_atom(p);

	while (match_peek(p, TOKEN_STAR) || match_peek(p, TOKEN_SLASH)) {
		enum ir_node_type node_type;
		if (match(p, TOKEN_STAR)) {
			node_type = NODE_MUL;
		} else {
			advance(p);
			node_type = NODE_DIV;
		}

		struct ir_node *rhs = ir_parse_atom(p);
		struct ir_node *expr = arena_alloc(p->allocator, sizeof(struct ir_node));
		expr->type = node_type;
		expr->inputs = NULL;
		expr->outputs = NULL;
		expr->id = last_id++;
		expr->data.integer = 0;

		if (type_match(lhs, rhs)) {
			type_copy(lhs, expr);
		}

		arrput(expr->inputs, lhs);
		arrput(expr->inputs, rhs);

		arrput(lhs->outputs, expr);
		arrput(rhs->outputs, expr);

		peephole(expr);

		lhs = expr;
	}

	return lhs;
}

struct ir_node *ir_parse_addition(struct parser *p)
{
	struct ir_node *lhs = ir_parse_term(p);

	while (match_peek(p, TOKEN_PLUS) || match_peek(p, TOKEN_MINUS)) {
		enum ir_node_type node_type;
		if (match(p, TOKEN_PLUS)) {
			node_type = NODE_ADD;
		} else {
			advance(p);
			node_type = NODE_SUB;
		}

		struct ir_node *rhs = ir_parse_term(p);
		struct ir_node *expr = arena_alloc(p->allocator, sizeof(struct ir_node));
		expr->type = node_type;
		expr->inputs = NULL;
		expr->outputs = NULL;
		expr->id = last_id++;
		expr->data.integer = 0;

		if (type_match(lhs, rhs)) {
			type_copy(lhs, expr);
		}

		arrput(expr->inputs, lhs);
		arrput(expr->inputs, rhs);

		arrput(lhs->outputs, expr);
		arrput(rhs->outputs, expr);

		peephole(expr);

		lhs = expr;
	}

	return lhs;
}

struct ir_node *ir_parse_expression(struct parser *p)
{
	return ir_parse_addition(p);
}

struct ir_node *ir_parse_statement(struct parser *p)
{
	if (match_peek(p, TOKEN_IDENTIFIER)) {
		/* This should be a variable declaration */
		if (p->tokens->next->type == TOKEN_IDENTIFIER) {
		}
	} else if (match(p, TOKEN_RETURN)) {
		struct ir_node *expr = ir_parse_expression(p);
		if (!expr) {
			error(p, "expected expression after `return`");
			return NULL;
		}

		if (!match(p, TOKEN_SEMICOLON)) {
			error(p, "expected `;`");
			return NULL;
		}

		struct ir_node *node = arena_alloc(p->allocator, sizeof(struct ir_node));
		node->type = NODE_RETURN;
		node->data.integer = 0;
		node->inputs = NULL;
		node->outputs = NULL;
		arrput(node->inputs, current_ctrl);
		arrput(node->inputs, expr);
		arrput(expr->outputs, node);
		arrput(current_ctrl->outputs, node);
		node->id = last_id++;

		return node;
	}

	return NULL;
}

struct parser *ir_parse(struct token *tokens, struct arena *allocator)
{
	struct parser *p = malloc(sizeof(struct parser));

	p->tokens = tokens;
	p->previous = NULL;
	p->ir = arena_alloc(allocator, sizeof(struct ir_node));
	p->ir->type = NODE_START;
	p->ir->data.integer = 0;
	p->ir->inputs = NULL;
	p->ir->outputs = NULL;
	p->ir->id = last_id++;

	current_ctrl = p->ir;

	p->allocator = allocator;

	scope_stack = arena_alloc(allocator, sizeof(struct ir_node));
	scope_stack->id = last_id++;
	scope_stack->type = NODE_SCOPE;
	scope_stack->expr_type.kind = TYPE_VOID;
	scope_stack->inputs = NULL;
	scope_stack->outputs = NULL;

	p->ir = ir_parse_statement(p);

	return p;
}
