#ifndef MEM_H
#define MEM_H

#include "utils.h"

/* malloc/realloc/calloc that abort with a message on failure. */
void *xmalloc(usize size);
void *xrealloc(void *ptr, usize size);
void *xcalloc(usize count, usize size);

/*
 * Chunked bump allocator. Chunks are a single allocation each
 * (header + data). Memory is not zeroed. Requests larger than
 * the chunk size get a dedicated chunk.
 */
struct arena_chunk {
	struct arena_chunk *next;
	usize capacity;
	usize position;
	unsigned char data[];
};

struct arena {
	struct arena_chunk *first;
	struct arena_chunk *current;
	usize chunk_size;
};

/* A saved allocation position; see arena_snapshot()/arena_restore(). */
struct arena_mark {
	struct arena_chunk *chunk;
	usize position;
};

struct arena arena_init(usize chunk_size);
void *arena_alloc(struct arena *a, usize size, usize alignment);
void arena_deinit(struct arena *a);

/*
 * Free everything allocated after the snapshot was taken. The
 * chunks are kept and reused by later allocations.
 */
struct arena_mark arena_snapshot(const struct arena *a);
void arena_restore(struct arena *a, struct arena_mark mark);

#endif
