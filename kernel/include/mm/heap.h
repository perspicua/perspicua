/*
 * heap.h - Public API for the kernel heap allocator.
 */

#ifndef PERSPICUA_MM_HEAP_H
#define PERSPICUA_MM_HEAP_H

#include "mm/pmm.h"

// The largest request one buddy block holds alongside its 48 bytes of header and footer.
#define HEAP_MAX_ALLOC ((unsigned long)PAGE_SIZE * (1UL << PMM_MAX_ORDER) - 48)

void heap_init(void);

void *heap_malloc(unsigned long size);

void heap_free(void *ptr);

unsigned long heap_get_total(void);

#ifdef CONFIG_TESTS
// Bytes the caller may write to an allocation; never less than the size requested.
unsigned long heap_test_usable_size(const void *ptr);

// True while a first-fit block is tagged as handed out.
int heap_test_is_tagged_allocated(const void *ptr);

// Whether the redzone behind an allocation is intact, without heap_free's panic.
int heap_test_redzone_ok(const void *ptr);

// Size of the largest free first-fit block, so a test can tell whether a request needs the heap to
// grow.
unsigned long heap_test_largest_free(void);

// Fails the caller's nth allocation from now (0 disarms); returns what was left, 0 if it fired.
unsigned long heap_test_fail_nth(unsigned long n);
#endif

#endif // PERSPICUA_MM_HEAP_H
