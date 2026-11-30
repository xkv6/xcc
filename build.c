/* xcc built by itself: `xcc build` (xcc-out/bin/xcc), `xcc build test` (the IR unit tests). */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <xcc/build.h>

static const char *const sources[] = {
	"xcc.c", "mem.c", "lexer.c", "parser.c", "symbol.c", "types.c", "diag.c", "pp.c", "ir.c", "cg.c", "x86.c", "riscv.c", "inlineasm.c", "dwarf.c", "elf.c",
	"compile.c", "project.c",
};

void build(struct xcc_build *b)
{
	/* the compiler finds its headers and the build runtime here: this checkout */
	char cwd[4096], inc[4200], lib[4200];
	if (!getcwd(cwd, sizeof(cwd)))
		exit(1);
	snprintf(inc, sizeof(inc), "\"%s/include\"", cwd);
	snprintf(lib, sizeof(lib), "\"%s/lib\"", cwd);

	struct xcc_artifact *xcc = xcc_executable(b, "xcc");
	for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++)
		xcc_source(xcc, sources[i]);
	xcc_define(xcc, "XCC_INCLUDE_DIR", inc);
	xcc_define(xcc, "XCC_LIB_DIR", lib);
	const char *cpu = xcc_option(b, "cpu", "the processor to tune for (-march=)", NULL);
	if (cpu) {
		char flag[256];
		snprintf(flag, sizeof(flag), "-march=%s", cpu);
		xcc_flag(xcc, flag);
	}
	if (!xcc_option_bool(b, "whole-project", "inline across the source files", true))
		xcc_flag(xcc, "-fno-whole-project");
	xcc_install(xcc);

	struct xcc_artifact *ir_test = xcc_executable(b, "ir_test");
	xcc_source(ir_test, "tests/ir_test.c");
	xcc_source(ir_test, "ir.c");
	xcc_source(ir_test, "mem.c");
	struct xcc_step *test = xcc_step(b, "test", "run the IR unit tests");
	xcc_step_run(test, ir_test, NULL);
}
