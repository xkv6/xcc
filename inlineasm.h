#ifndef INLINEASM_H
#define INLINEASM_H

#include "cg.h"

struct mop cg_asm_constant(struct cg *g, ir_ref arg);
void cg_select_asm(struct cg *g, u32 block, const struct ir_asm *as,
		   const struct mop *inputs, const u32 *outputs, u32 selector);
void cg_emit_asm(struct cg *g, const struct minst *m);
void cg_free_asm(struct cg *g);

#endif
