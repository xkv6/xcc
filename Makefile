include config.mk

SRC:=xcc.c\
     mem.c\
     lexer.c\
     parser.c\
     ir.c

OBJ:=$(SRC:.c=.o)
DEP:=$(SRC:.c=.d)

all: xcc

xcc: $(OBJ)
	$(CC) $(LDFLAGS) $(OBJ) -o $@ $(LIBS)

# -MMD -MP: track header dependencies so editing a .h rebuilds its users.
%.o: %.c
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

.PHONY: all graph clean
graph: xcc
	./xcc | dot -Tpdf -o test.pdf && zathura test.pdf

clean:
	@rm -fv $(OBJ) $(DEP) xcc

-include $(DEP)
