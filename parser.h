#ifndef PARSER_H
#define PARSER_H

#include "utils.h"
#include "lexer.h"

struct ir_node;

typedef struct { char *key; struct ir_node *value; } *symbol_table;

enum type_kind {
	TYPE_INT,
	TYPE_CONST_INT,
	TYPE_VOID
};

struct ctype {
	enum type_kind kind;
	union {
		/* Size of the integer in bits */
		u8 integer;
	} data;
};

enum ir_node_type {
	NODE_START,
	NODE_RETURN,
	NODE_CONST_INT,
	NODE_ADD,
	NODE_SUB,
	NODE_MUL,
	NODE_DIV,
	NODE_MINUS,
	NODE_SCOPE
};

struct ir_node {
	/* These are both stb_ds dynamic arrays */
	struct ir_node **inputs;
	struct ir_node **outputs;
	u64 id;
	enum ir_node_type type;
	union {
		i64 integer;
		symbol_table *scope;
	} data;

	struct ctype expr_type;
};

struct parser {
	struct token *tokens;
	struct token *previous;
	struct ir_node *ir;
	struct arena *allocator;
};

struct parser *ir_parse(struct token *tokens, struct arena *allocator);

#endif
