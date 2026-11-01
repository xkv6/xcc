#ifndef LEXER_H
#define LEXER_H

#include "utils.h"
#include "mem.h"

struct source_pos {
	usize row;
	usize column;
};

enum token_type {
	TOKEN_ERROR,
	TOKEN_END,
	TOKEN_PLUS, // +
	TOKEN_PLUS_PLUS, // ++
	TOKEN_MINUS, // -
	TOKEN_MINUS_MINUS, // --
	TOKEN_SLASH, // /
	TOKEN_PERC, // %
	TOKEN_STAR, // *
	TOKEN_AND, // &
	TOKEN_HAT, // ^
	TOKEN_PIPE, // |
	TOKEN_ARROW, // ->
	TOKEN_LSHIFT, // <<
	TOKEN_RSHIFT, // >>
	TOKEN_DOUBLE_EQ, // ==
	TOKEN_EQ, // =
	TOKEN_LESS_THAN, // <
	TOKEN_GREATER_THAN, // >
	TOKEN_LESS_EQ, // <=
	TOKEN_GREATER_EQ, // >=
	TOKEN_NOT_EQ, // !=
	TOKEN_PLUS_EQ, // +=
	TOKEN_MINUS_EQ, // -=
	TOKEN_STAR_EQ, // *=
	TOKEN_SLASH_EQ, // /=
	TOKEN_AND_EQ, // &=
	TOKEN_HAT_EQ, // ^=
	TOKEN_PIPE_EQ, // |=
	TOKEN_PERC_EQ, // %=
	TOKEN_LSHIFT_EQ, // <<=
	TOKEN_RSHIFT_EQ, // >>=
	TOKEN_OR, // ||
	TOKEN_DOUBLE_AND, // &&
	TOKEN_COLON, // :
	TOKEN_QUESTION, // ?
	TOKEN_SEMICOLON, // ;
	TOKEN_DOT, // .
	TOKEN_TRIPLE_DOT, // ...
	TOKEN_BANG, // !
	TOKEN_COMMA, // ,
	TOKEN_LPAREN, // (
	TOKEN_RPAREN, // )
	TOKEN_LSQUARE, // [
	TOKEN_RSQUARE, // ]
	TOKEN_LCURLY, // {
	TOKEN_RCURLY, // }
	TOKEN_TRUE,
	TOKEN_FALSE,

	TOKEN_INT,
	TOKEN_LONG,
	TOKEN_SHORT,
	TOKEN_CHAR,
	TOKEN_FLOAT,
	TOKEN_DOUBLE,
	TOKEN_UNSIGNED,
	TOKEN_SIGNED,
	TOKEN_BOOL,

	TOKEN_INTEGER,
	TOKEN_REAL,
	TOKEN_IDENTIFIER,
	TOKEN_STRING,
	TOKEN_CHARACTER,
	TOKEN_GOTO,
	TOKEN_WHILE,
	TOKEN_DO,
	TOKEN_FOR,
	TOKEN_IF,
	TOKEN_ELSE,
	TOKEN_SWITCH,
	TOKEN_CASE,
	TOKEN_DEFAULT,
	TOKEN_CONTINUE,
	TOKEN_BREAK,
	TOKEN_RETURN,
	TOKEN_CONST,
	TOKEN_EXTERN,
	TOKEN_VOLATILE,
	TOKEN_STATIC,
	TOKEN_STRUCT,
	TOKEN_ENUM,
	TOKEN_UNION,
};

struct token {
	enum token_type type;
	struct source_pos position;
	struct string lexeme;
	struct token *next;
};


struct lexer {
	usize column, row, index, size;
	char *source;
	struct token *tokens;
	struct token *tail;
	struct arena *allocator;
};

struct lexer *lexer_init(char *source, usize size, struct arena *allocator);

#endif
