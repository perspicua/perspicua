/*
 * malloc.c - Userspace heap allocator using mmap.
 */

#include <stddef.h>

#include "errno.h"
#include "stdlib.h"
#include "string.h"
#include "sys/mman.h"

#define HEAP_ALIGN(x) (((x) + 15) & ~15UL)
// Each request for memory is twice the last: a small program zeroes little, and a large heap
// still fits in the few regions a process may map.
#define CHUNK_MIN (64UL * 1024)
#define CHUNK_MAX (8UL * 1024 * 1024)

struct block_header {
    size_t size;
    struct block_header *next;
    struct block_header *prev;
    int is_free;
} __attribute__((aligned(16)));

#define HEADER_SIZE sizeof(struct block_header)

static struct block_header *block_list = NULL;

// No free block comes before it, so a search starts here.
static struct block_header *first_free = NULL;

// Links b in after prev, or first in the list if that is NULL.
static void link_after(struct block_header *prev, struct block_header *b)
{
    b->prev = prev;
    b->next = prev ? prev->next : block_list;
    if (b->next) {
        b->next->prev = b;
    }
    if (prev) {
        prev->next = b;
    } else {
        block_list = b;
    }
}

// Joins b with the block after it if both are free and touch.
static void merge_next(struct block_header *b)
{
    struct block_header *n = b->next;
    if (!n || !b->is_free || !n->is_free || (char *)b + HEADER_SIZE + b->size != (char *)n) {
        return;
    }
    b->size += HEADER_SIZE + n->size;
    b->next = n->next;
    if (b->next) {
        b->next->prev = b;
    }
}

static struct block_header *request_space(size_t size)
{
    static size_t next_chunk = CHUNK_MIN;

    size_t needed = (size + HEADER_SIZE + CHUNK_MIN - 1) & ~(CHUNK_MIN - 1);
    size_t mapped = needed > next_chunk ? needed : next_chunk;
    void *ptr = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED && mapped > needed) {
        mapped = needed;
        ptr = mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (ptr == MAP_FAILED) {
        return NULL;
    }
    if (next_chunk < CHUNK_MAX) {
        next_chunk *= 2;
    }

    struct block_header *chunk = (struct block_header *)ptr;
    chunk->size = mapped - HEADER_SIZE;
    chunk->is_free = 1;

    // In address order.
    struct block_header *prev = NULL;
    for (struct block_header *b = block_list; b && b < chunk; b = b->next) {
        prev = b;
    }
    link_after(prev, chunk);
    if (!first_free || chunk < first_free) {
        first_free = chunk;
    }
    return chunk;
}

// Hands out the first free block that fits, split to size; NULL if none does.
static void *take_free(size_t size)
{
    struct block_header *skipped = NULL; // the first free block that was too small
    for (struct block_header *curr = first_free; curr; curr = curr->next) {
        if (!curr->is_free) {
            continue;
        }
        if (curr->size >= size) {
            if (curr->size >= size + HEADER_SIZE + 16) {
                struct block_header *split =
                    (struct block_header *)((char *)curr + HEADER_SIZE + size);
                split->size = curr->size - size - HEADER_SIZE;
                split->is_free = 1;
                link_after(curr, split);
                curr->size = size;
            }
            curr->is_free = 0;
            first_free = skipped ? skipped : curr->next;
            return (void *)((char *)curr + HEADER_SIZE);
        }
        if (!skipped) {
            skipped = curr;
        }
    }
    return NULL;
}

void *malloc(size_t size)
{
    if (size == 0) {
        return NULL;
    }
    // Past this, request_space's header and chunk rounding would wrap to a chunk too small.
    if (size > SIZE_MAX - HEADER_SIZE - CHUNK_MIN) {
        errno = ENOMEM;
        return NULL;
    }
    size = HEAP_ALIGN(size);

    void *p = take_free(size);
    if (!p && request_space(size)) {
        p = take_free(size);
    }
    return p;
}

void free(void *ptr)
{
    if (!ptr) {
        return;
    }

    struct block_header *block = (struct block_header *)((char *)ptr - HEADER_SIZE);
    block->is_free = 1;
    if (!first_free || block < first_free) {
        first_free = block;
    }
    merge_next(block);
    if (block->prev && block->prev->is_free) {
        merge_next(block->prev);
    }
}

void *calloc(size_t nmemb, size_t size)
{
    // Reject nmemb * size overflow before it produces an undersized buffer.
    if (size != 0 && nmemb > (size_t)-1 / size) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }

    struct block_header *block = (struct block_header *)((char *)ptr - HEADER_SIZE);
    if (block->size >= size) {
        return ptr;
    }

    void *new_ptr = malloc(size);
    if (new_ptr) {
        memcpy(new_ptr, ptr, block->size);
        free(ptr);
    }
    return new_ptr;
}
