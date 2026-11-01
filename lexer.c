#include "lexer.h"
#include "mem.h"
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define TOTAL_KEYWORDS 52
#define MIN_WORD_LENGTH 2
#define MAX_WORD_LENGTH 14
#define MIN_HASH_VALUE 5
#define MAX_HASH_VALUE 75

enum token_type keywords_table[MAX_HASH_VALUE+1];

static unsigned int hash_keyword(register const char *str, register size_t len)
{
	static unsigned char asso_values[] = {
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76,  5, 76, 25,  0, 15,
		25, 10, 10, 30, 20, 55, 76,  0, 35, 20,
		30, 25, 76, 76, 30,  5,  0, 40, 45, 20,
		0, 15, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76, 76, 76, 76, 76,
		76, 76, 76, 76, 76, 76
	};
	return len + asso_values[(unsigned char)str[len - 1]] + asso_values[(unsigned char)str[0]];
}

const char *is_keyword(register const char *str, register usize len)
{
	static const char * wordlist[] = {
		"", "", "", "", "",
		"break",
		"", "", "", "",
		"short",
		"struct",
		"_BitInt",
		"_Complex",
		"true",
		"float",
		"typeof",
		"typedef",
		"_Alignas",
		"_Static_assert",
		"const",
		"sizeof",
		"",
		"_Alignof",
		"else",
		"false",
		"static",
		"_Atomic",
		"_Generic",
		"case",
		"_Imaginary",
		"switch",
		"default",
		"continue",
		"enum",
		"while",
		"signed",
		"alignas",
		"restrict",
		"bool",
		"",
		"double",
		"alignof",
		"for",
		"_Noreturn",
		"_Bool",
		"extern",
		"",
		"typeof_unqual",
		"char",
		"", "",
		"do",
		"_Thread_local",
		"auto",
		"", "", "",
		"int",
		"goto",
		"", "", "",
		"volatile",
		"", "",
		"return",
		"if",
		"register",
		"long",
		"",
		"inline",
		"",
		"unsigned",
		"void",
		"union"
	};

	if (len <= MAX_WORD_LENGTH && len >= MIN_WORD_LENGTH) {
		register unsigned int key = hash_keyword(str, len);

		if (key <= MAX_HASH_VALUE) {
			register const char *s = wordlist[key];

			if (*str == *s && !strncmp(str + 1, s + 1, len - 1) && s[len] == '\0')
				return s;
		}
	}

	return (const char *) 0;
}

static void add_token(struct lexer *l, enum token_type type, usize len)
{
	struct token *t = arena_alloc(l->allocator, sizeof(struct token));
	t->type = type;
	t->lexeme.length = len;
	t->lexeme.base = l->source + l->index;
	t->position.row = l->row;
	t->position.column = l->column;

	if (!l->tokens) {
		l->tokens = t;
		l->tail = t;
	} else {
		l->tail->next = t;
		l->tail = t;
	}
}

static void add_error(struct lexer *l, char *msg)
{
	struct token *t = arena_alloc(l->allocator, sizeof(struct token));
	t->type = TOKEN_ERROR;
	t->lexeme.length = strlen(msg);
	t->lexeme.base = msg;
	t->position.row = l->row;
	t->position.column = l->column;

	if (!l->tokens) {
		l->tokens = t;
		l->tail = t;
	} else {
		l->tail->next = t;
		l->tail = t;
	}
}

static void parse_number(struct lexer *l)
{
	char c = l->source[l->index];
	/* Is the number a float? */
	bool f = false;
	usize len = 0;

	while (isdigit(c)) {
		if (l->source[l->index+1] == '.' && isdigit(l->source[l->index+2])) {
			f = true;
			len += 3;
			l->index += 3;
		} else {
			len += 1;
			l->index += 1;
		}
		c = l->source[l->index];
	}
	l->index -= len;
	if (f) {
		add_token(l, TOKEN_REAL, len);
	} else {
		add_token(l, TOKEN_INTEGER, len);
	}
	l->index += len;
}

static void parse_identifier(struct lexer *l)
{
	char c = l->source[l->index];
	usize len = 0;

	while (isalnum(c) || c == '_') {
		len += 1;
		l->index += 1;
		c = l->source[l->index];
	}
	l->index -= len;
	if (is_keyword(l->source + l->index, len)) {
		add_token(l, keywords_table[hash_keyword(l->source + l->index, len)], len);
	} else {
		struct token *t = arena_alloc(l->allocator, sizeof(struct token));
		t->type = TOKEN_IDENTIFIER;
		t->lexeme.length = len;
		// TODO: this should be free'd somewhere!
		t->lexeme.base = malloc(len + 1);
		t->position.row = l->row;
		t->position.column = l->column;

		if (!l->tokens) {
			l->tokens = t;
			l->tail = t;
		} else {
			l->tail->next = t;
			l->tail = t;
		}

		for (usize i = 0; i < len; i++) {
			t->lexeme.base[i] = (l->source + l->index)[i];
		}
		t->lexeme.base[len] = '\0';
	}
	l->index += len;
}

static void parse_string(struct lexer *l)
{
	char c = l->source[l->index];
	usize len = 0;

	while (c != '"') {
		if (c == '\0' || c == '\n') {
			l->index -= len;
			add_error(l, "unclosed string literal.");
			l->index += len;
			return;
		}
		len += 1;
		l->index += 1;
		c = l->source[l->index];
	}
	l->index -= len;
	add_token(l, TOKEN_STRING, len);
	l->index += len + 1;
}

static bool parse_special(struct lexer *l)
{
	switch (l->source[l->index]) {
	case '+':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_PLUS_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '+') {
			add_token(l, TOKEN_PLUS_PLUS, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_PLUS, 1);
			l->index += 1;
		}
		return true;
	case '-':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_MINUS_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '-') {
			add_token(l, TOKEN_MINUS_MINUS, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '>') {
			add_token(l, TOKEN_ARROW, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_MINUS, 1);
			l->index += 1;
		}
		return true;
	case '/':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_SLASH_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_SLASH, 1);
			l->index += 1;
		}
		return true;
	case '*':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_STAR_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_STAR, 1);
			l->index += 1;
		}
		return true;
	case '%':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_PERC_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_PERC, 1);
			l->index += 1;
		}
		return true;
	case '&':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_AND_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '&') {
			add_token(l, TOKEN_DOUBLE_AND, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_AND, 1);
			l->index += 1;
		}
		return true;
	case '^':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_HAT_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_HAT, 1);
			l->index += 1;
		}
		return true;
	case '|':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_PIPE_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '|') {
			add_token(l, TOKEN_OR, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_PIPE, 1);
			l->index += 1;
		}
		return true;
	case '=':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_DOUBLE_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_EQ, 1);
			l->index += 1;
		}
		return true;
	case '>':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_GREATER_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '>') {
			if (l->source[l->index+2] == '=') {
				add_token(l, TOKEN_RSHIFT_EQ, 3);
				l->index += 3;
				return true;
			}
			add_token(l, TOKEN_RSHIFT, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_GREATER_THAN, 1);
			l->index += 1;
		}
		return true;
	case '<':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_LESS_EQ, 2);
			l->index += 2;
		} else if (l->source[l->index+1] == '<') {
			if (l->source[l->index+2] == '=') {
				add_token(l, TOKEN_LSHIFT_EQ, 3);
				l->index += 3;
				return true;
			}
			add_token(l, TOKEN_LSHIFT, 2);
			l->index += 2;
		} else {
			add_token(l, TOKEN_LESS_THAN, 1);
			l->index += 1;
		}
		return true;
	case '!':
		if (l->source[l->index+1] == '=') {
			add_token(l, TOKEN_NOT_EQ, 2);
			l->index += 2;
		}  else {
			add_token(l, TOKEN_BANG, 1);
			l->index += 1;
		}
		return true;
	case ':':
		add_token(l, TOKEN_COLON, 1);
		l->index += 1;
		return true;
	case ';':
		add_token(l, TOKEN_SEMICOLON, 1);
		l->index += 1;
		return true;
	case '.':
		if (l->source[l->index+1] == '.' && l->source[l->index+2] == '.') {
			add_token(l, TOKEN_TRIPLE_DOT, 3);
			l->index += 3;
		}  else {
			add_token(l, TOKEN_DOT, 1);
			l->index += 1;
		}
		return true;
	case ',':
		add_token(l, TOKEN_COMMA, 1);
		l->index += 1;
		return true;
	case '(':
		add_token(l, TOKEN_LPAREN, 1);
		l->index += 1;
		return true;
	case ')':
		add_token(l, TOKEN_RPAREN, 1);
		l->index += 1;
		return true;
	case '[':
		add_token(l, TOKEN_LSQUARE, 1);
		l->index += 1;
		return true;
	case ']':
		add_token(l, TOKEN_RSQUARE, 1);
		l->index += 1;
		return true;
	case '{':
		add_token(l, TOKEN_LCURLY, 1);
		l->index += 1;
		return true;
	case '}':
		add_token(l, TOKEN_RCURLY, 1);
		l->index += 1;
		return true;
	case '\'':
		if (l->source[l->index+1] == '\\') {
			if (l->source[l->index+3] != '\'') {
				add_error(l, "unclosed character literal.");
				l->index += 1;
				return true;
			}
			l->index += 1;
			add_token(l, TOKEN_CHARACTER, 2);
			l->index += 3;
			return true;
		} else {
			if (l->source[l->index+2] != '\'') {
				add_error(l, "unclosed character literal.");
				l->index += 1;
				return true;
			}
			l->index += 1;
			add_token(l, TOKEN_CHARACTER, 1);
			l->index += 2;
			return true;
		}
	default:
		return false;
	}
}

static void parse(struct lexer *l)
{
	char c;

	while (l->index <= l->size) {
		c = l->source[l->index];
		l->column += 1;

		if (c == '\n') {
			l->index += 1;
			l->row += 1;
			l->column = 0;
			continue;
		}

		usize head = l->index;

		if (c == '/' && l->source[l->index+1] == '/') {
			while (l->source[l->index] != '\n') {
				l->index += 1;
			}
			l->column += (l->index - head - 1);
		}

		if (isspace(c)) {
			l->index += 1;
			continue;
		}


		if (parse_special(l)) {
			l->column += (l->index - head - 1);
			continue;
		}

		if (isdigit(c)) {
			parse_number(l);
			l->column += (l->index - head - 1);
			continue;
		}

		if (isalpha(c)) {
			parse_identifier(l);
			l->column += (l->index - head - 1);
			continue;
		}

		if (c == '"') {
			l->index += 1;
			parse_string(l);
			l->column += (l->index - head - 1);
			continue;
		}

		l->index += 1;
	}
}

struct lexer *lexer_init(char *source, usize size, struct arena *allocator)
{
	struct lexer *lex = malloc(sizeof(struct lexer));
	lex->column = 1;
	lex->row = 1;
	lex->index = 0;
	lex->size = size;
	lex->tokens = 0;
	lex->tail = 0;
	lex->allocator = allocator;
	lex->source = source;

	keywords_table[hash_keyword("int", 3)] = TOKEN_INT;
	keywords_table[hash_keyword("long", 4)] = TOKEN_LONG;
	keywords_table[hash_keyword("short", 5)] = TOKEN_SHORT;
	keywords_table[hash_keyword("char", 4)] = TOKEN_CHAR;
	keywords_table[hash_keyword("float", 5)] = TOKEN_FLOAT;
	keywords_table[hash_keyword("double", 6)] = TOKEN_DOUBLE;
	keywords_table[hash_keyword("unsigned", 8)] = TOKEN_UNSIGNED;
	keywords_table[hash_keyword("signed", 6)] = TOKEN_SIGNED;
	keywords_table[hash_keyword("bool", 4)] = TOKEN_BOOL;
	keywords_table[hash_keyword("_Bool", 5)] = TOKEN_BOOL;
	keywords_table[hash_keyword("true", 4)] = TOKEN_TRUE;
	keywords_table[hash_keyword("false", 5)] = TOKEN_FALSE;
	keywords_table[hash_keyword("struct", 6)] = TOKEN_STRUCT;
	keywords_table[hash_keyword("enum", 4)] = TOKEN_ENUM;
	keywords_table[hash_keyword("union", 5)] = TOKEN_UNION;
	keywords_table[hash_keyword("while", 5)] = TOKEN_WHILE;
	keywords_table[hash_keyword("for", 3)] = TOKEN_FOR;
	keywords_table[hash_keyword("goto", 4)] = TOKEN_GOTO;
	keywords_table[hash_keyword("if", 2)] = TOKEN_IF;
	keywords_table[hash_keyword("else", 4)] = TOKEN_ELSE;
	keywords_table[hash_keyword("switch", 6)] = TOKEN_SWITCH;
	keywords_table[hash_keyword("break", 5)] = TOKEN_BREAK;
	keywords_table[hash_keyword("case", 4)] = TOKEN_CASE;
	keywords_table[hash_keyword("continue", 8)] = TOKEN_CONTINUE;
	keywords_table[hash_keyword("default", 7)] = TOKEN_DEFAULT;
	keywords_table[hash_keyword("do", 2)] = TOKEN_DO;
	keywords_table[hash_keyword("return", 6)] = TOKEN_RETURN;
	keywords_table[hash_keyword("const", 5)] = TOKEN_CONST;
	keywords_table[hash_keyword("extern", 6)] = TOKEN_EXTERN;
	keywords_table[hash_keyword("volatile", 8)] = TOKEN_VOLATILE;

	parse(lex);

	return lex;
}

