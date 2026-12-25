/*
 * test_percpu.c - Per-CPU variables: separate copies, counting across cores, the lockdep check.
 */

#include "test.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/lock.h"
#include "core/lockdep.h"
#include "core/percpu.h"
#include "sched/sched.h"

#define PERCPU_WORKERS 4
#define PERCPU_ROUNDS  20000

static DEFINE_PER_CPU(int, percpu_test_slot);
static DEFINE_PER_CPU(unsigned long, percpu_test_count);
static int percpu_test_done;

// A plain read-modify-write, so a copy shared by two cores or a move in the middle loses counts.
static void percpu_worker(void)
{
    for (int i = 0; i < PERCPU_ROUNDS; i++) {
        unsigned long flags = irq_save();
        volatile unsigned long *count = &this_cpu(percpu_test_count);
        unsigned long v = *count;
        for (volatile int d = 0; d < 8; d++) {}
        *count = v + 1;
        irq_restore(flags);

        if (i % 2000 == 1999) {
            sched_sleep_ms(1);
        }
    }
    __atomic_fetch_add(&percpu_test_done, 1, __ATOMIC_SEQ_CST);
}

void test_percpu_scheduler(void)
{
    TEST_SUITE_BEGIN("Per-CPU");

    // every core has its own copy, on its own cache line, and this_cpu finds the caller's
    {
        int distinct = 1;
        int aligned = 1;
        unsigned long flags = irq_save();
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            per_cpu(percpu_test_slot, cpu) = 100 + cpu;
        }
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            distinct &= per_cpu(percpu_test_slot, cpu) == 100 + cpu;
            aligned &= (uintptr_t)&per_cpu(percpu_test_slot, cpu) % CPU_CACHE_LINE == 0;
        }
        int mine = this_cpu(percpu_test_slot);
        int cpu = cpu_id();
        irq_restore(flags);

        TEST_ASSERT("percpu: each core keeps its own value", distinct);
        TEST_ASSERT("percpu: each copy starts a cache line", aligned);
        TEST_ASSERT_EQ("percpu: this_cpu is the calling core's copy", mine, 100 + cpu);
    }

    // counts made without atomics or a lock add up across the cores
    {
        int created = 0;
        for (int i = 0; i < PERCPU_WORKERS; i++) {
            created += sched_create_task(percpu_worker) == 0;
        }
        for (int n = 0; n < 1000 && __atomic_load_n(&percpu_test_done, __ATOMIC_SEQ_CST) < created;
             n++) {
            sched_sleep_ms(10);
        }

        unsigned long total = 0;
        int cores = 0;
        unsigned long flags = irq_save();
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            unsigned long count = per_cpu(percpu_test_count, cpu);
            total += count;
            cores += count != 0;
        }
        irq_restore(flags);
        pr_info("test: per-CPU counters ran on %d cores\n", cores);

        TEST_ASSERT_EQ("percpu: every worker created", created, PERCPU_WORKERS);
        TEST_ASSERT_EQ("percpu: every worker finished", percpu_test_done, created);
        TEST_ASSERT_EQ("percpu: no count lost", total, (long)created * PERCPU_ROUNDS);
    }

#ifdef CONFIG_LOCKDEP
    // both accessors are refused with preemption on
    {
        lockdep_test_quiet(1);
        int v0 = lockdep_test_violations();
        (void)this_cpu(percpu_test_slot);
        int v1 = lockdep_test_violations();
        (void)per_cpu(percpu_test_slot, 0);
        int v2 = lockdep_test_violations();
        lockdep_test_quiet(0);

        TEST_ASSERT_EQ("percpu: this_cpu while preemptible gives 1 violation", v1 - v0, 1);
        TEST_ASSERT_EQ("percpu: per_cpu while preemptible gives 1 violation", v2 - v1, 1);
    }

    // a spinlock or masked IRQs is enough, and a preemptible irq_in_handler looks after itself
    {
        static spinlock_t lock = SPINLOCK_INIT;

        lockdep_test_quiet(1);
        int v0 = lockdep_test_violations();
        spin_lock(&lock);
        (void)this_cpu(percpu_test_slot);
        spin_unlock(&lock);
        int v1 = lockdep_test_violations();
        unsigned long flags = irq_save();
        (void)this_cpu(percpu_test_slot);
        irq_restore(flags);
        int v2 = lockdep_test_violations();
        int in_handler = irq_in_handler();
        int v3 = lockdep_test_violations();
        lockdep_test_quiet(0);

        TEST_ASSERT_EQ("percpu: no violation under a spinlock", v1 - v0, 0);
        TEST_ASSERT_EQ("percpu: no violation with IRQs masked", v2 - v1, 0);
        TEST_ASSERT_EQ("percpu: irq_in_handler is callable while preemptible", v3 - v2, 0);
        TEST_ASSERT_EQ("percpu: a task is not in a handler", in_handler, 0);
    }
#endif

    TEST_SUITE_END("Per-CPU");
}
