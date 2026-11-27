#ifndef SYMBOL_H
#define SYMBOL_H

#include "utils.h"

/*
 * Identifier interning: every distinct identifier spelling gets a
 * dense u32 id, so later lookups (scopes, and eventually globals and
 * types) are array indexing instead of string comparison. Names are
 * not copied: a symbol refers to its first occurrence in the source.
 */
struct symbol {
	u32 offset;
	u32 length;
	u32 hash;
	/* Owned by the parser: innermost ordinary-identifier binding, or -1. */
	i32 binding;
	/* Owned by the parser: innermost struct/union/enum tag binding, or -1. */
	i32 tag;
};

struct symbols {
	const char *source;
	struct symbol *syms;
	u32 count, cap;
	u32 *table; /* open addressing: symbol id + 1, 0 = empty */
	u32 table_cap, table_shift;
};

void symbols_init(struct symbols *s, const char *source);
void symbols_free(struct symbols *s);
u32 symbols_intern(struct symbols *s, u32 offset, u32 length);

#endif
