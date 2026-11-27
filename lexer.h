#ifndef LEXER_H
#define LEXER_H

#include "utils.h"

struct source_pos {
	u32 row;
	u32 column;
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
	TOKEN_TILDE, // ~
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
	TOKEN_VOID,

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

	TOKEN_AUTO,
	TOKEN_REGISTER,
	TOKEN_RESTRICT,
	TOKEN_INLINE,
	TOKEN_TYPEDEF,
	TOKEN_SIZEOF,
	TOKEN_TYPEOF,
	TOKEN_TYPEOF_UNQUAL,
	TOKEN_ALIGNAS,
	TOKEN_ALIGNOF,
	TOKEN_ATOMIC,
	TOKEN_BITINT,
	TOKEN_COMPLEX,
	TOKEN_IMAGINARY,
	TOKEN_GENERIC,
	TOKEN_NORETURN,
	TOKEN_STATIC_ASSERT,
	TOKEN_THREAD_LOCAL,
};

/*
 * Tokens are 12 bytes and are produced on demand, so the
 * compiler never holds a token list in memory. The lexeme
 * is `source[offset .. offset + length)`; for string and
 * character literals it excludes the quotes. Row and
 * column are only computed when needed (diagnostics), via
 * `lexer_position()`.
 */
struct token {
	u32 offset;
	u32 length;
	u8 type; /* enum token_type */
};

struct lexer {
	/* Must be NUL-terminated: `source[size] == '\0'`. */
	const char *source;
	u32 pos;
	u32 size;
	/* Message for the last TOKEN_ERROR returned. */
	const char *error;
};

void lexer_init(struct lexer *l, const char *source, u32 size);
struct token lexer_next(struct lexer *l);
struct source_pos lexer_position(const char *source, u32 offset);

#endif
