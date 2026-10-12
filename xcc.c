#include <stdio.h>
#include <stdalign.h>

#include "utils.h"
#include "mem.h"
#include "lexer.h"

int main(void)
{
	FILE *fp = fopen("test.c", "r");
	fseek(fp, 0, SEEK_END);
	usize file_len = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	char source[file_len+1];
	fread(source, file_len, 1, fp);
	source[file_len] = '\0';
	fclose(fp);

	struct arena token_allocator = arena_init(sizeof(struct token) * 512, alignof(struct token));
	struct lexer *lex = lexer_init(source, file_len, &token_allocator);

	while (lex->tokens) {
		printf("%.*s\n", lex->tokens->lexeme.length, lex->tokens->lexeme.base);
		lex->tokens = lex->tokens->next;
	}

	return 0;
}
