/*
 * xcc: the build API (C11). A project's build.c defines
 *
 *     void build(struct xcc_build *b);
 *
 * which describes what to build as a graph of steps; `xcc build [step...]`
 * compiles build.c, runs it, and executes the graph: the sources compile
 * in parallel, unchanged ones come from the project's cache (.xcc-cache/),
 * results go to xcc-out/ (bin/, lib/). Paths are relative to the
 * directory of build.c. Strings are copied: they need not outlive a call.
 *
 *     #include <xcc/build.h>
 *
 *     void build(struct xcc_build *b)
 *     {
 *         struct xcc_artifact *lib = xcc_static_library(b, "util");
 *         xcc_sources(lib, "src/util");
 *         struct xcc_artifact *exe = xcc_executable(b, "app");
 *         xcc_source(exe, "src/main.c");
 *         xcc_include_dir(exe, "src");
 *         xcc_link_artifact(exe, lib);
 *         xcc_install(exe);
 *         if (xcc_option_bool(b, "debug-checks", "extra assertions", false))
 *             xcc_define(exe, "DEBUG_CHECKS", "1");
 *         struct xcc_step *run = xcc_step(b, "run", "build and run the app");
 *         xcc_step_run(run, exe, (const char *[]){ "--hello", NULL });
 *     }
 *
 * Without step names, `xcc build` builds the installed artifacts (all of
 * them if none is installed).
 *
 * A kernel (no operating system under it):
 *
 *     struct xcc_artifact *k = xcc_kernel(b, "kernel");
 *     xcc_sources(k, "kernel");               (.c, and .S/.s for the entry code)
 *     xcc_linker_script(k, "kernel/link.ld");
 *     struct xcc_step *qemu = xcc_step(b, "qemu", "boot it");
 *     xcc_step_build(qemu, k);
 *     xcc_step_command(qemu, (const char *[]){ "qemu-system-x86_64", "-kernel", "xcc-out/bin/kernel", NULL });
 */
#ifndef XCC_BUILD_H
#define XCC_BUILD_H

#include <stdbool.h>
#include <stddef.h>

struct xcc_build;
struct xcc_artifact;
struct xcc_step;

/* Defined by the project's build.c. */
void build(struct xcc_build *b);

/* Artifacts: an executable (xcc-out/bin/name) or a static library (xcc-out/lib/libname.a). */
struct xcc_artifact *xcc_executable(struct xcc_build *b, const char *name);
struct xcc_artifact *xcc_static_library(struct xcc_build *b, const char *name);
/*
 * An executable for no operating system: target x86_64-elf (freestanding:
 * no C library, xcc's freestanding headers only, linked -nostdlib -static),
 * no red zone, no SSE register used (floating point is an error).
 */
struct xcc_artifact *xcc_kernel(struct xcc_build *b, const char *name);

/* Its target: "x86_64-linux" (the default) or "x86_64-elf" (no operating system: freestanding, -nostdlib). */
void xcc_target(struct xcc_artifact *a, const char *target);

/*
 * Its sources: one file, or every .c, .xc, .S and .s file of a directory
 * (not recursive). Assembly goes to the system's cc. Modules its files
 * import (found in the include directories) are compiled with it, as
 * library code: only what is used of them.
 */
void xcc_source(struct xcc_artifact *a, const char *path);
void xcc_sources(struct xcc_artifact *a, const char *dir);

/*
 * A library used as source code: `dir` is searched for imports and
 * includes (dir/geo/vec.xc is `import geo::vec;`), and every .c and .xc
 * file under it is compiled with the artifact, but only what the
 * artifact uses of it (functions, objects) is built. The artifact's own
 * sources are always built whole, and so is a static library that is
 * installed; one only linked by this build's programs is built as far
 * as they use it.
 */
void xcc_package(struct xcc_artifact *a, const char *dir);

/* Compilation: -I dir, -D name[=value] (value NULL: 1), any compiler option (-march=..., -mno-red-zone, -Wall...). */
void xcc_include_dir(struct xcc_artifact *a, const char *dir);
void xcc_define(struct xcc_artifact *a, const char *name, const char *value);
void xcc_flag(struct xcc_artifact *a, const char *flag);

/* Linking: a system library (-lname), a library of this build, any linker option (-static, -T script...). */
void xcc_link_library(struct xcc_artifact *a, const char *name);
void xcc_link_artifact(struct xcc_artifact *a, struct xcc_artifact *library);
void xcc_link_flag(struct xcc_artifact *a, const char *flag);
/* The linker script (-T; a change to it relinks). */
void xcc_linker_script(struct xcc_artifact *a, const char *path);

/* Built by default (by `xcc build` without a step). */
void xcc_install(struct xcc_artifact *a);

/* Named steps, run with `xcc build name`: they build artifacts, run executables, need other steps. */
struct xcc_step *xcc_step(struct xcc_build *b, const char *name, const char *description);
void xcc_step_build(struct xcc_step *s, struct xcc_artifact *a);
void xcc_step_run(struct xcc_step *s, struct xcc_artifact *executable, const char *const *args); /* NULL-terminated, or NULL */
void xcc_step_depend(struct xcc_step *s, struct xcc_step *other);
/* Run any program (argv NULL-terminated, argv[0] searched in PATH), in order with the step's runs. */
void xcc_step_command(struct xcc_step *s, const char *const *argv);

/* Options of the build, given as `xcc build -Dname=value`; listed by `xcc build --help`. */
const char *xcc_option(struct xcc_build *b, const char *name, const char *description, const char *fallback);
bool xcc_option_bool(struct xcc_build *b, const char *name, const char *description, bool fallback);

#endif
