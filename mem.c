#include <stdio.h>
#include <stdlib.h>
#include "mem.h"

static void out_of_memory(void)
{
	fputs("xcc: out of memory\n", stderr);
	exit(1);
}

void *xmalloc(usize size)
{
	void *p = malloc(size);
	if (!p && size)
		out_of_memory();
	return p;
}

void *xrealloc(void *ptr, usize size)
{
	void *p = realloc(ptr, size);
	if (!p && size)
		out_of_memory();
	return p;
}

void *xcalloc(usize count, usize size)
{
	void *p = calloc(count, size);
	if (!p && count && size)
		out_of_memory();
	return p;
}

struct arena arena_init(usize chunk_size)
{
	return (struct arena) {
		.first = NULL,
		.current = NULL,
		.chunk_size = chunk_size,
	};
}

/* Try to carve `size` bytes aligned to `alignment` (a power of two) out of `c`. */
static void *chunk_alloc(struct arena_chunk *c, usize size, usize alignment)
{
	uintptr_t base = (uintptr_t)c->data;
	uintptr_t addr = (base + c->position + (alignment - 1)) & ~(uintptr_t)(alignment - 1);
	usize offset = addr - base;

	if (offset > c->capacity || size > c->capacity - offset)
		return NULL;

	c->position = offset + size;
	return c->data + offset;
}

void *arena_alloc(struct arena *a, usize size, usize alignment)
{
	struct arena_chunk *c = a->current;
	void *p;

	/* Try the current chunk, then any chunks kept by arena_restore(). */
	while (c) {
		if ((p = chunk_alloc(c, size, alignment)))
			return p;
		if (!c->next)
			break;
		c = c->next;
		c->position = 0;
		a->current = c;
	}

	usize capacity = a->chunk_size;
	if (size + alignment > capacity)
		capacity = size + alignment;

	struct arena_chunk *chunk = xmalloc(sizeof(*chunk) + capacity);
	chunk->capacity = capacity;
	chunk->position = 0;

	if (a->current) {
		chunk->next = a->current->next;
		a->current->next = chunk;
	} else {
		chunk->next = NULL;
		a->first = chunk;
	}
	a->current = chunk;

	return chunk_alloc(chunk, size, alignment);
}

struct arena_mark arena_snapshot(const struct arena *a)
{
	return (struct arena_mark) {
		.chunk = a->current,
		.position = a->current ? a->current->position : 0,
	};
}

void arena_restore(struct arena *a, struct arena_mark mark)
{
	if (mark.chunk) {
		a->current = mark.chunk;
		mark.chunk->position = mark.position;
	} else {
		a->current = a->first;
		if (a->first)
			a->first->position = 0;
	}
}

void arena_deinit(struct arena *a)
{
	struct arena_chunk *c = a->first;
	while (c) {
		struct arena_chunk *next = c->next;
		free(c);
		c = next;
	}
	a->first = NULL;
	a->current = NULL;
}
