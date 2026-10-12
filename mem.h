#ifndef MEM_H
#define MEM_H

#include "utils.h"

struct arena_chunk {
	struct arena_chunk *next;
	usize capacity;
	usize position;
	void *memory;
};

struct arena {
	struct arena_chunk *first;
	struct arena_chunk *current;
	usize chunk_size;
	usize alignment;
};

struct arena arena_init(usize size, usize alignment);
void *arena_alloc(struct arena *a, usize size);
void arena_deinit(struct arena a);
usize arena_snapshot(struct arena *a);

#endif
