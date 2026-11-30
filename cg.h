#ifndef CG_H
#define CG_H

#include "utils.h"
#include "ir.h"
#include "obj.h"
#include "mem.h"

/*
 * Code generation: from a function's Sea of Nodes graph to machine code
 * in an object file.
 *
 *   1. cfg:      basic blocks from the control nodes, dominators, loops
 *   2. schedule: every value placed in a block (global code motion, Click
 *                1995) and ordered within it
 *   3. isel:     (target) machine instructions on virtual registers, in
 *                SSA form, with the calling convention made explicit
 *   4. regalloc: SSA-based: spill until the pressure fits the registers,
 *                then assign registers walking the dominator tree, then
 *                leave SSA (Phis become parallel moves on the edges)
 *   5. emit:     (target) frame, prologue/epilogue, machine code,
 *                relocations
 *
 * Steps 1, 2 and 4 are target-independent; a target (`struct target`)
 * describes its registers and implements 3 and 5.
 */

/* ---------------------------------------------------------------- */
/* Machine IR                                                       */
/* ---------------------------------------------------------------- */

/* Registers: 1..63 are physical (the target's numbering), VREG0.. virtual. */
#define VREG0 64u
enum { RC_INT, RC_FLOAT, RC_COUNT };

enum {
	MO_NONE,
	MO_REG,    /* reg */
	MO_IMM,    /* imm */
	MO_MEM,    /* [reg + index * scale + imm], or [rip + sym + imm] (sym != 0), or a frame slot (slot != 0) */
	MO_ADDR,   /* the address a MO_MEM operand would access (for moves: lea) */
	MO_SYM,    /* a symbol + imm (direct call target) */
	MO_BLOCK,  /* a machine block (branch target): imm */
};

enum {
	OF_DEF = 1,   /* written */
	OF_USE = 2,   /* read (both: read then written in place, see MF_TIED) */
	OF_EARLY = 4, /* a def written before all uses are read: must not share their register */
	OF_GOT = 8,   /* MEM with sym: through the GOT entry of sym */
	OF_TLS = 16,  /* MEM with sym: the TLS offset (GOT entry) of sym */
	/* set by the register allocator */
	OF_KILL = 32, /* last use of `reg` (REG, or MEM/ADDR base) */
	OF_DEAD = 64, /* a def never used */
	OF_KILLX = 128, /* last use of the MEM/ADDR index */
};

struct mop {
	u8 kind;
	u8 flags;
	u8 size;      /* bytes accessed (REG: register width used; MEM: memory width) */
	u8 scale;
	u32 reg;      /* REG; MEM base (0: none) */
	u32 index;    /* MEM index (0: none) */
	u32 sym;      /* MEM/SYM: obj symbol + 1 */
	u32 slot;     /* MEM: frame slot + 1 */
	i64 imm;
};

/* Opcodes below MOP_TARGET are generic; the target's follow. */
enum {
	MOP_PHI,      /* o[0] = dst; o[1 + i] = value from predecessor i */
	MOP_COPY,     /* o[0] = o[1] (registers, memory, constants, addresses) */
	MOP_PCOPY,    /* parallel copy: o[2i] = o[2i + 1] for all i at once */
	MOP_ASM,       /* inline assembler operands, then assembly descriptor */
	MOP_TARGET,
};

enum {
	MF_TIED = 1,     /* two-address: o[0] (def) must be o[1]'s register */
	MF_COMMUTATIVE = 4, /* the tied register input and the other input can trade places */
	MF_BRANCH = 2,   /* ends the block (jumps, returns) */
};

struct minst {
	u16 op;
	u8 flags;
	u8 cc;           /* condition (target's numbering) */
	u16 nops;
	u16 loc;          /* source IR node, only with -g */
	u64 clobbers;    /* physical registers destroyed */
	struct mop *o;
};

struct mblock {
	struct minst *insts;
	u32 ninsts, capinsts;
	u32 *preds, npreds;    /* preds[i]: where Phi input i comes from */
	u32 *succs, nsuccs, capsuccs; /* (jump tables: more than two) */
	u32 idom;
	u32 loop_depth;
	u32 order;             /* in the layout (and dominance-compatible) order */
	bool has_call;         /* a call in it */
	bool loop_calls;       /* in a loop with a call */
	ir_ref head;           /* the IR node starting it (IR_NONE: added by code generation) */
	u64 *live_in, *live_out;
	u64 offset;            /* emission: where it starts in .text */
};

/* A virtual register. */
struct vreg {
	u8 cls;
	u8 size;
	bool spilled;
	bool no_spill;         /* a spill temporary */
	u64 allowed;           /* registers it may get (one: a fixed register) */
	u64 forbidden;         /* registers it must not get (clobbered or fixed while it is live) */
	u32 hint;              /* preferred register (or 0) */
	u32 affinity;          /* a virtual register whose register it would rather share (copies, Phis), or 0 */
	u32 preg;              /* the assigned register */
	u32 slot;              /* spilled: frame slot + 1 */
	float cost;            /* spill cost (uses weighted by loop depth) */
};

/* A stack object of the function (IR slots, spill slots, ABI areas). */
struct fslot {
	u32 size, align;
	i32 offset;            /* from the frame base, once laid out */
};

/* ---------------------------------------------------------------- */
/* Targets                                                          */
/* ---------------------------------------------------------------- */

struct cg;

struct target {
	const char *name;
	u16 elf_machine;
	u32 abs64_reloc;              /* relocation type of an absolute 64-bit address in data */
	u32 nregs;
	const char *const *reg_names;
	u64 allocatable[RC_COUNT];
	u64 caller_saved;             /* destroyed by calls */
	/* The scheduled function into machine IR (g->blocks are made; virtual registers). */
	void (*isel)(struct cg *g);
	/* Optional machine simplifications on physical registers before block layout. */
	void (*postalloc)(struct cg *g);
	/* After register allocation: frame layout and code (into g->obj's text). */
	void (*emit)(struct cg *g, u32 sym);
	/* A move between locations of class `cls` (registers, frame slots, constants, addresses). */
	void (*move)(struct cg *g, struct minst *out, struct mop dst, struct mop src, u8 cls);
	/* Exchange two registers of class `cls`. */
	void (*swap)(struct cg *g, struct minst *out, u32 a, u32 b, u8 cls);
	/* Append an unconditional jump from block `from` to `to`. */
	void (*jump)(struct cg *g, u32 from, u32 to);
	/* Can instruction m (one definition, no register inputs) be repeated anywhere instead of spilling its value? */
	bool (*rematerializable)(struct cg *g, const struct minst *m);
	/* -march=/-mtune=: set g's tuning for processor `cpu` ("native": this machine); false if unknown. */
	bool (*tune)(struct cg *g, const char *cpu);
	/* The opcode's name (for --mir dumps). */
	const char *(*op_name)(u16 op);
};

extern const struct target target_x86_64, target_riscv64;

/* ---------------------------------------------------------------- */
/* State                                                            */
/* ---------------------------------------------------------------- */

struct diag;
struct asm_fragment;

struct cg_debug_row { u64 pc; u32 offset; };
enum cfi_rule { CFI_CFA, CFI_SAVE, CFI_RESTORE, CFI_REMEMBER, CFI_RESUME };
struct cg_cfi_row { u64 pc; i32 offset; u8 rule, reg; };

struct cg {
	struct cg_debug_row *debug_rows;
	u32 ndebug_rows, capdebug_rows;
	struct cg_cfi_row *cfi_rows;
	u32 ncfi_rows, capcfi_rows;
	u16 loc;
	struct diag *diag;
	struct asm_fragment *asm_cache;
	u32 asm_site, function_symbol;
	u64 asm_clobbers;
	bool asm_no_red_zone, failed;
	const struct target *t;
	struct obj *obj;
	struct arena arena;            /* per function */
	const struct ir *ir;
	bool dump;                     /* print the machine code (--mir) */
	bool no_red_zone;              /* -mno-red-zone: nothing below the stack pointer (kernels) */
	bool general_regs_only;        /* -mgeneral-regs-only: no SSE register touched (variadic prologues) */
	bool frame_pointer;            /* -fno-omit-frame-pointer: always a frame pointer */
	/* tuning for a processor model (-march=/-mtune=; the target sets it): */
	bool branch_align;             /* keep branches in loops within 32-byte blocks (Intel's JCC erratum) */
	bool arch;                     /* the processor is -march (instructions it has may be used), not only -mtune */
	u32 riscv_features;
	bool popcnt;                   /* the popcnt instruction may be used */
	u64 allocatable[RC_COUNT];     /* this function's (the target may add a register it doesn't need, e.g. rbp) */
	u32 text;                      /* current function section */
	u32 rodata_sym;                /* the .rodata section symbol (constants), + 1 */

	/* blocks */
	struct mblock *blocks;
	u32 nblocks, capblocks;
	u32 *block_of;                 /* per IR node: its block (UINT32_MAX: none) */
	ir_ref **sched;                /* per block: its IR nodes in order */
	u32 *nsched;

	/* virtual registers */
	struct vreg *vregs;            /* index: reg - VREG0 */
	u32 nvregs, capvregs;

	/* frame */
	struct fslot *slots;
	u32 nslots, capslots;
	u32 *ir_slot;                  /* IR slot index -> frame slot + 1 */
	u64 used_callee_saved;
	bool has_alloca;
	u32 outgoing;                  /* bytes of stack arguments of the calls (at the bottom of the frame) */

	/* per IR node: its virtual register (0: none yet), and whether a value is needed */
	u32 *vreg_of;
	u8 *value_use;
	void *target_state;

	u32 *order, norder;            /* the blocks in layout order (emission), jump-only blocks threaded away */
	u64 *live_buf;                 /* liveness sets of all blocks (reused) */
	usize live_cap;

	/* --stats: totals over the functions compiled */
	struct {
		u64 functions, insts, moves, spill_stores, reloads, rounds;
	} stats;
};

/* Run the whole pipeline for one function (its symbol: an obj symbol index). */
void cg_function(struct cg *g, const struct ir *ir, u32 sym);
void cg_init(struct cg *g, const struct target *t, struct obj *obj);
void cg_free(struct cg *g);
void cg_debug_pc(struct cg *g, u64 pc, u16 loc);
void cg_cfi(struct cg *g, u64 pc, enum cfi_rule rule, u8 reg, i32 offset);

/* Helpers for targets. */
u32 cg_vreg(struct cg *g, u8 cls, u8 size);
struct vreg *cg_v(struct cg *g, u32 reg);
u32 cg_slot(struct cg *g, u32 size, u32 align);
u32 cg_block(struct cg *g);
void cg_edge(struct cg *g, u32 from, u32 to);
struct minst *cg_emit(struct cg *g, u32 block, u16 op, u16 nops);
struct minst *cg_insert(struct cg *g, u32 block, u32 at, u16 op, u16 nops);
/* A constant in .rodata (deduplicated): returns its offset. */
u64 cg_rodata(struct cg *g, const void *data, u32 size, u32 align);

static inline struct mop mreg(u32 r, u8 size, u8 flags)
{
	return (struct mop) { .kind = MO_REG, .reg = r, .size = size, .flags = flags };
}

static inline struct mop mimm(i64 v, u8 size)
{
	return (struct mop) { .kind = MO_IMM, .imm = v, .size = size };
}

#endif
