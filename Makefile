include config.mk

SRC:=xcc.c\
     mem.c\
     lexer.c\
     parser.c\
     symbol.c\
     types.c\
     diag.c\
     pp.c\
     ir.c\
     cg.c\
     x86.c\
     elf.c

OBJ:=$(SRC:.c=.o)
DEP:=$(SRC:.c=.d) tests/ir_test.d

all: xcc

xcc: $(OBJ)
	$(CC) $(LDFLAGS) $(OBJ) -o $@ $(LIBS)

# -MMD -MP: track header dependencies so editing a .h rebuilds its users.
%.o: %.c
	$(CC) $(CFLAGS) $(XCC_DEFS) -MMD -MP -c $< -o $@

# xcc's own headers (stddef.h, stdarg.h, ...), found before the system's.
xcc.o: XCC_DEFS = -DXCC_INCLUDE_DIR='"$(CURDIR)/include"'

.PHONY: all graph clean check fuzz
# Differential fuzzing against the system C compiler (needs python3).
FUZZ_N:=500
fuzz: xcc
	./tests/fuzz.py $(FUZZ_N)
	./tests/fuzz.py --native $(FUZZ_N)
	./tests/abi.py

check: xcc tests/ir_test
	./tests/ir_test
	./tests/run.sh

tests/ir_test: tests/ir_test.o ir.o mem.o
	$(CC) $(LDFLAGS) tests/ir_test.o ir.o mem.o -o $@ $(LIBS)

graph: xcc
	./xcc --dot test.c | dot -Tpdf -o test.pdf && zathura test.pdf

clean:
	@rm -fv $(OBJ) $(DEP) xcc tests/ir_test tests/ir_test.o

-include $(DEP)
