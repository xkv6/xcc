#include <stdlib.h>
#include <string.h>
#include "symbol.h"
#include "mem.h"

void symbols_init(struct symbols *s, const char *source)
{
	s->source = source;
	s->count = 0;
	s->cap = 64;
	s->syms = xmalloc(s->cap * sizeof(*s->syms));
	s->table_cap = 128;
	s->table_shift = 32 - 7;
	s->table = xcalloc(s->table_cap, sizeof(*s->table));
}

void symbols_free(struct symbols *s)
{
	free(s->syms);
	free(s->table);
	s->syms = NULL;
	s->table = NULL;
}

/* FNV-1a */
static u32 hash_name(const char *name, u32 length)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < length; i++) {
		h ^= (u8)name[i];
		h *= 16777619u;
	}
	return h;
}

/* Fibonacci hashing spreads the FNV hash over the table's top bits. */
static u32 slot_of(const struct symbols *s, u32 hash)
{
	return (hash * 2654435769u) >> s->table_shift;
}

static u32 add(struct symbols *s, u32 offset, u32 length, u32 hash, u32 module);

static void place(struct symbols *s, u32 id)
{
	u32 mask = s->table_cap - 1;
	u32 i = slot_of(s, s->syms[id].hash);
	while (s->table[i])
		i = (i + 1) & mask;
	s->table[i] = id + 1;
}

u32 symbols_intern(struct symbols *s, u32 offset, u32 length)
{
	const char *name = s->source + offset;
	u32 hash = hash_name(name, length);
	u32 mask = s->table_cap - 1;

	for (u32 i = slot_of(s, hash); s->table[i]; i = (i + 1) & mask) {
		const struct symbol *sym = &s->syms[s->table[i] - 1];
		if (sym->hash == hash && sym->length == length && sym->module == SYM_NONE
				&& memcmp(s->source + sym->offset, name, length) == 0)
			return s->table[i] - 1;
	}
	return add(s, offset, length, hash, SYM_NONE);
}

u32 symbols_qualify(struct symbols *s, u32 module, u32 name, bool create)
{
	u32 offset = s->syms[name].offset, length = s->syms[name].length;
	u32 hash = (s->syms[name].hash ^ (module * 2654435761u)) * 16777619u;
	u32 mask = s->table_cap - 1;
	for (u32 i = slot_of(s, hash); s->table[i]; i = (i + 1) & mask) {
		const struct symbol *sym = &s->syms[s->table[i] - 1];
		if (sym->hash == hash && sym->module == module && sym->length == length
				&& memcmp(s->source + sym->offset, s->source + offset, length) == 0)
			return s->table[i] - 1;
	}
	return create ? add(s, offset, length, hash, module) : SYM_NONE;
}

static u32 add(struct symbols *s, u32 offset, u32 length, u32 hash, u32 module)
{

	if (s->count == s->cap) {
		s->cap *= 2;
		s->syms = xrealloc(s->syms, s->cap * sizeof(*s->syms));
	}
	u32 id = s->count++;
	s->syms[id] = (struct symbol) { offset, length, hash, -1, -1, module };

	/* Keep the load factor under 1/2. */
	if (s->count * 2 > s->table_cap) {
		free(s->table);
		s->table_cap *= 2;
		s->table_shift -= 1;
		s->table = xcalloc(s->table_cap, sizeof(*s->table));
		for (u32 j = 0; j < s->count; j++)
			place(s, j);
	} else {
		place(s, id);
	}

	return id;
}
