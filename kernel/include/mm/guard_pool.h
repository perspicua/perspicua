/*
 * guard_pool.h - Sampled allocations placed against unmapped pages, so a stray access faults.
 *
 * The slab and the heap offer every allocation of up to a page; about one in GUARD_POOL_INTERVAL is
 * served from here. Freeing unmaps the object's page, and the page freed longest ago is reused
 * first.
 */

#ifndef PERSPICUA_MM_GUARD_POOL_H
#define PERSPICUA_MM_GUARD_POOL_H

#include "debug/backtrace.h"
#include "mm/pmm.h"

struct exception_trap_frame;

#define GUARD_POOL_INTERVAL 1024
#define GUARD_POOL_PAGES    64
// Every other page is an object's; the rest, both ends included, stay unmapped.
#define GUARD_POOL_SLOTS ((GUARD_POOL_PAGES - 1) / 2)

extern unsigned long guard_pool_base;

void guard_pool_init(void);

// NULL when this allocation is not sampled, or the pool cannot take it.
void *guard_pool_alloc(unsigned long size);

static inline int guard_pool_owns(const void *ptr)
{
    return guard_pool_base
           && (unsigned long)ptr - guard_pool_base < (unsigned long)GUARD_POOL_PAGES * PAGE_SIZE;
}

void guard_pool_free(void *ptr);

// Reports a kernel fault on a pool address, and panics.
void guard_pool_fault(struct exception_trap_frame *tf, unsigned long far, int is_write);

#ifdef CONFIG_TESTS
// Samples one allocation in n, or none for 0; returns the previous interval.
unsigned long guard_pool_test_set_interval(unsigned long n);

// While fn is set, a report goes to it and nothing panics: a fault takes its fixup, and a bad free
// is refused.
void guard_pool_test_catch(backtrace_printf_fn fn);
#endif

#endif // PERSPICUA_MM_GUARD_POOL_H
