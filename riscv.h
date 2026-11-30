#ifndef RISCV_H
#define RISCV_H

#include "utils.h"

enum { RV_M = 1, RV_ZBB = 2, RV_V = 4, RV_F = 8, RV_D = 16, RV_A = 32, RV_C = 64, RV_ZBA = 128, RV_ZBS = 256, RV_ZICSR = 512, RV_ZIFENCEI = 1024, RV_ZIHINTPAUSE = 2048 };
#define RV_DEFAULT RV_M

/* Extensions with instruction selection rules in the backend. */
bool riscv_isa(const char *name, u32 *features);
void riscv_arch_option(char *out, u32 features);
void riscv_elf_arch(char *out, u32 features);
#define RV_ARCH_BUFFER 256
struct ir;
const char *riscv_unsupported(const struct ir *ir, u32 features);

#endif
