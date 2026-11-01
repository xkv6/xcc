include config.mk

SRC:=xcc.c\
     mem.c\
     lexer.c\
     parser.c

OBJ:=$(SRC:.c=.o)

all: $(OBJ)
	$(CC) $(LIBS) $(OBJ) -o xcc

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

.PHONY: graph
graph: all
	$(shell ./xcc | dot -Tpdf -o test.pdf && zathura test.pdf)

.PHONY: clean
clean:
	@rm -rfv $(OBJ) xcc
