#ifndef OBJ_H
#define OBJ_H

#include "utils.h"

/*
 * A relocatable object file being built: sections of bytes, symbols and
 * relocations. Independent of the target (relocation types are the
 * target's numbers) and of the file format (elf.c writes ELF64).
 */

enum obj_section_kind {
	SEC_TEXT,
	SEC_DATA,
	SEC_RODATA,
	SEC_RELRO,     /* read-only after relocation (.data.rel.ro): constants holding addresses */
	SEC_BSS,
	SEC_TDATA,
	SEC_TBSS,
	SEC_COUNT,
	SEC_UNDEF = UINT16_MAX,
};

struct obj_reloc {
	u64 offset;
	u32 symbol;        /* obj symbol index */
	u32 type;          /* target relocation type */
	i64 addend;
	u32 owner;         /* a reference into a function's code (jump tables): that function's symbol + 1, else 0 */
};

enum { OBJ_WRITE = 1, OBJ_ALLOC = 2, OBJ_EXEC = 4, OBJ_TLS_FLAG = 0x400 };

struct obj_section {
	const char *name;
	u32 flags, symbol; /* section symbol plus one */
	bool nobits;
	u8 *data;          /* NULL for bss/tbss (only `size` counts) */
	u64 size, cap;
	u32 align;
	struct obj_reloc *relocs;
	u32 nrelocs, caprelocs;
};

enum { OBJ_LOCAL, OBJ_GLOBAL };
enum { OBJ_NOTYPE, OBJ_FUNC, OBJ_OBJECT, OBJ_TLS, OBJ_SECTION, OBJ_DEAD /* dropped: not written */ };

struct obj_symbol {
	const char *name;  /* owned (a copy) */
	u32 length;
	u16 section;        /* SEC_*, or SEC_UNDEF */
	u8 bind;
	u8 type;
	u64 value, size;
};

struct obj {
	u32 elf_flags;
	struct obj_section *sec;
	u32 nsec, capsec;
	struct obj_symbol *syms;
	u32 nsyms, capsyms;
	u32 *table;        /* by name: symbol index + 1 */
	u32 table_cap;
};

void obj_init(struct obj *o);
void obj_free(struct obj *o);
/* Returns SEC_UNDEF if a name is already in use with incompatible flags. */
u32 obj_named_section(struct obj *o, const char *name, u32 flags, bool nobits);

/* The symbol named `name` (created undefined on first use). */
u32 obj_symbol(struct obj *o, const char *name, u32 length);
/* A symbol for section `s` itself (relocations to unnamed data in it). */
u32 obj_section_symbol(struct obj *o, u32 s);
/* Define `sym` at the current end of section `s`. */
void obj_define(struct obj *o, u32 sym, u32 s, u64 value, u64 size, u8 bind, u8 type);

/* Append bytes (aligned first); returns their offset. `data` NULL: zeros (or nothing, in bss). */
u64 obj_append(struct obj *o, u32 s, const void *data, u64 size, u32 align);
void obj_reloc(struct obj *o, u32 s, u64 offset, u32 sym, u32 type, i64 addend);

/*
 * Drop the local functions nothing reaches (static and static inline
 * functions of headers that were never called): reachable from the
 * global functions and from the other sections' relocations, through
 * the functions' relocations. .text is compacted; relocations against
 * .text itself (jump tables) follow their targets or go with them.
 */
void obj_drop_unused_functions(struct obj *o);

/* Write an ELF64 little-endian relocatable file for machine `machine` (EM_*). False on I/O errors. */
bool elf_write(const struct obj *o, u16 machine, const char *arch, const char *path);

#endif
