#include <stdlib.h>
#include "mem.h"

struct arena arena_init(usize size, usize alignment)
{
	struct arena_chunk *chunk = malloc(sizeof(struct arena_chunk));
	chunk->next = NULL;
	chunk->capacity = size;
	chunk->position = 0;
	chunk->memory = aligned_alloc(alignment, size);

	return (struct arena) {
		.first = chunk,
		.current = chunk,
		.chunk_size = size,
		.alignment = alignment
	};
}

void *arena_alloc(struct arena *a, usize size)
{
	if (a->current->position + size >= a->current->capacity) {
		struct arena_chunk *chunk = malloc(sizeof(struct arena_chunk));
		chunk->next = NULL;
		chunk->capacity = a->chunk_size;
		chunk->position = 0;
		chunk->memory = aligned_alloc(a->alignment, a->chunk_size);
		a->current->next = chunk;
		a->current = chunk;
	}

	uintptr_t current_addr = (uintptr_t)a->current->memory + a->current->position;
	a->current->position += size;

	return (void *) current_addr;
}

void arena_deinit(struct arena a)
{
	while (a.first) {
		free(a.first->memory);
		a.current = a.first;
		a.first = a.first->next;
		free(a.current);
	}
	a.first = NULL;
	a.current = NULL;
}
