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
     riscv.c\
     inlineasm.c\
     dwarf.c\
     elf.c\
     compile.c\
     project.c

OBJ:=$(SRC:.c=.o)
DEP:=$(SRC:.c=.d) tests/ir_test.d

all: xcc

xcc: $(OBJ)
	$(CC) $(LDFLAGS) $(OBJ) -o $@ $(LIBS)

# -MMD -MP: track header dependencies so editing a .h rebuilds its users.
%.o: %.c
	$(CC) $(CFLAGS) $(XCC_DEFS) -MMD -MP -c $< -o $@

# xcc's own headers (stddef.h, stdarg.h, xcc/build.h...), found before the system's;
# lib/: what build.c runners are linked with.
compile.o project.o: XCC_DEFS = -DXCC_INCLUDE_DIR='"$(CURDIR)/include"' -DXCC_LIB_DIR='"$(CURDIR)/lib"'

.PHONY: all graph clean check check-riscv check-riscv-system check-toolchain fuzz
# Differential fuzzing against the system C compiler (needs python3).
FUZZ_N:=500
fuzz: xcc
	./tests/fuzz.py $(FUZZ_N)
	./tests/fuzz.py --native $(FUZZ_N)
	./tests/abi.py

check: xcc tests/ir_test
	./tests/ir_test
	./tests/run.sh
	./tests/build.sh
	sh tests/kernel/run.sh

check-riscv: xcc
	sh tests/riscv/run.sh

check-riscv-system: xcc
	sh tests/riscv/run_kernel.sh

check-toolchain: xcc
	sh tests/toolchain/run.sh

tests/ir_test: tests/ir_test.o ir.o mem.o
	$(CC) $(LDFLAGS) tests/ir_test.o ir.o mem.o -o $@ $(LIBS)

graph: xcc
	./xcc --dot test.c | dot -Tpdf -o test.pdf && zathura test.pdf

clean:
	@rm -fv $(OBJ) $(DEP) xcc tests/ir_test tests/ir_test.o

-include $(DEP)
