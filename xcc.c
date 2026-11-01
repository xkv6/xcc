#include <stdio.h>
#include <stdalign.h>

#include "utils.h"
#include "mem.h"
#include "lexer.h"
#include "parser.h"

void print_ir(struct ir_node *node)
{
	char op;
	switch (node->type) {
		case NODE_CONST_INT:
			printf("%lu [shape=rect style=rounded label=\"#%ld\"]\n", node->id, node->data.integer);
			break;
		case NODE_START:
			printf("%lu [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Start\"]\n", node->id);
			break;
		case NODE_RETURN:
			print_ir(node->inputs[0]);
			print_ir(node->inputs[1]);

			printf("%lu [shape=rect style=filled fillcolor=lemonchiffon1 label=\"Return\"]\n", node->id);

			printf("%lu -> %lu [color=red]\n", node->id, node->inputs[0]->id);
			printf("%lu -> %lu\n", node->id, node->inputs[1]->id);
			break;
		case NODE_ADD:
		case NODE_SUB:
		case NODE_MUL:
		case NODE_DIV:
			print_ir(node->inputs[0]);
			print_ir(node->inputs[1]);

			switch(node->type) {
				case NODE_ADD:
					op = '+';
					break;
				case NODE_SUB:
					op = '-';
					break;
				case NODE_MUL:
					op = '*';
					break;
				case NODE_DIV:
					op = '/';
					break;
			}

			printf("%lu [shape=rect style=rounded label=\"%c\"]\n", node->id, op);

			printf("%lu -> %lu\n", node->id, node->inputs[0]->id);
			printf("%lu -> %lu\n", node->id, node->inputs[1]->id);
			break;
	}
}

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

	struct arena ir_allocator = arena_init(sizeof(struct ir_node) * 512, alignof(struct ir_node));

	struct parser *p = ir_parse(lex->tokens, &ir_allocator);

	printf("digraph D {\nbgcolor=\"white\";\nsplines=polyline;\nrankdir=BT;\nordering=\"in\";\nconcentrate=\"true\";\n");
	print_ir(p->ir);
	printf("}\n");

	return 0;
}
