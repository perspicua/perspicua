/*
 * percpu.h - Variables with one copy per core.
 *
 * A core index goes stale once the task can move, so both accessors assert, under lockdep, that
 * preemption is off: a spinlock is held or IRQs are masked. It must stay off while the result is
 * in use. That does not serialize against other cores, nor, with IRQs on, against a handler.
 */

#ifndef PERSPICUA_CORE_PERCPU_H
#define PERSPICUA_CORE_PERCPU_H

#include "arch/cpu.h"

#include "core/lockdep.h"

// Zeroed, with a cache line or more to each core. The prefix keeps bare indexing from compiling.
#define DEFINE_PER_CPU(type, name) \
    struct {                       \
        __typeof__(type) value;    \
    } __attribute__((aligned(CPU_CACHE_LINE))) percpu_##name[CPU_MAX_CORES]

// The given core's copy, as an lvalue.
#define per_cpu(name, cpu)                 \
    (*({                                   \
        lockdep_assert_preempt_off(#name); \
        &percpu_##name[(cpu)].value;       \
    }))

// The calling core's copy, as an lvalue.
#define this_cpu(name) per_cpu(name, cpu_id())

#endif // PERSPICUA_CORE_PERCPU_H
