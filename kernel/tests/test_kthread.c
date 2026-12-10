/*
 * test_kthread.c - Kernel threads: argument, result, stop, join and pinning.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/timer.h"
#include "sched/kthread.h"
#include "sched/sched.h"

static int core_online(int cpu)
{
    uint64_t busy;
    uint64_t idle;
    return sched_core_cpu_ticks(cpu, &busy, &idle) == 0;
}

static int seen_arg_value;
static void *seen_arg_ptr;

static int double_arg(void *arg)
{
    seen_arg_ptr = arg;
    seen_arg_value = *(int *)arg;
    return seen_arg_value * 2;
}

static int sleeper_started;
static int sleeper_stop_at_start = -1;

static int sleep_until_stopped(void *arg)
{
    (void)arg;
    sleeper_stop_at_start = kthread_should_stop();
    __atomic_store_n(&sleeper_started, 1, __ATOMIC_SEQ_CST);
    return kthread_sleep_ms(10000) ? 42 : -1;
}

// Counts the times the thread found itself off its core, across sleeps and a cross-core wake.
static int pinned_worker(void *arg)
{
    int want = (int)(uintptr_t)arg;
    int strays = 0;
    for (int i = 0; i < 10; i++) {
        unsigned long flags = irq_save();
        strays += cpu_id() != want;
        irq_restore(flags);
        sched_sleep_ms(1);
    }
    kthread_sleep_ms(10000);
    unsigned long flags = irq_save();
    strays += cpu_id() != want;
    irq_restore(flags);
    return strays;
}

static int index_plus_one(void *arg)
{
    kthread_sleep_ms(5);
    return (int)(uintptr_t)arg + 1;
}

static int early_finisher_done;

static int finish_early(void *arg)
{
    (void)arg;
    __atomic_store_n(&early_finisher_done, 1, __ATOMIC_SEQ_CST);
    return 99;
}

static int stop_aware(void *arg)
{
    (void)arg;
    if (kthread_should_stop()) {
        return 7;
    }
    return kthread_sleep_ms(10000) ? 7 : -1;
}

void test_kthread(void)
{
    TEST_SUITE_BEGIN("Kernel Threads");

    // The thread runs fn with its argument, and join hands back fn's result.
    {
        int value = 21;
        struct kthread *k = kthread_create(double_arg, &value, KTHREAD_ANY_CPU);
        TEST_ASSERT("kthread: create", k != NULL);
        int ret = k ? kthread_join(k) : -1;
        TEST_ASSERT_EQ("kthread: join returns fn's result", ret, 42);
        TEST_ASSERT("kthread: fn got the argument", seen_arg_ptr == &value);
    }

    TEST_ASSERT("kthread: should_stop is false outside a kernel thread", !kthread_should_stop());

    // Stop wakes a thread out of kthread_sleep_ms, and join waits for it to return.
    {
        __atomic_store_n(&sleeper_started, 0, __ATOMIC_SEQ_CST);
        struct kthread *k = kthread_create(sleep_until_stopped, NULL, KTHREAD_ANY_CPU);
        TEST_ASSERT("kthread: create sleeper", k != NULL);
        if (k) {
            WAIT_UNTIL(__atomic_load_n(&sleeper_started, __ATOMIC_SEQ_CST));
            sched_sleep_ms(20);
            unsigned long start = timer_get_system_time();
            kthread_stop(k);
            int ret = kthread_join(k);
            unsigned long took = timer_get_system_time() - start;
            TEST_ASSERT_EQ("kthread: stopped sleeper returns", ret, 42);
            TEST_ASSERT("kthread: stop ends the sleep early", took < 500);
            TEST_ASSERT_EQ("kthread: should_stop false before stop", sleeper_stop_at_start, 0);
        } else {
            TEST_SKIP("kthread: no sleeper", 3);
        }
    }

    // A pinned thread runs only on its core, even when woken from another one.
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        if (!core_online(cpu)) {
            TEST_SKIP("kthread: core offline", 2);
            continue;
        }
        struct kthread *k = kthread_create(pinned_worker, (void *)(uintptr_t)cpu, cpu);
        TEST_ASSERT("kthread: create pinned", k != NULL);
        if (k) {
            sched_sleep_ms(30);
            kthread_stop(k);
            TEST_ASSERT_EQ("kthread: pinned thread never left its core", kthread_join(k), 0);
        } else {
            TEST_SKIP("kthread: no pinned thread", 1);
        }
    }

    TEST_ASSERT("kthread: negative cpu refused", kthread_create(double_arg, NULL, -2) == NULL);
    TEST_ASSERT("kthread: cpu past the last core refused",
                kthread_create(double_arg, NULL, CPU_MAX_CORES) == NULL);

    // Several threads at once, each joined for its own result.
    {
        struct kthread *ks[8];
        int created = 0;
        for (int i = 0; i < 8; i++) {
            ks[i] = kthread_create(index_plus_one, (void *)(uintptr_t)i, KTHREAD_ANY_CPU);
            created += ks[i] != NULL;
        }
        int sum = 0;
        for (int i = 0; i < 8; i++) {
            if (ks[i]) {
                sum += kthread_join(ks[i]);
            }
        }
        TEST_ASSERT_EQ("kthread: eight threads created", created, 8);
        TEST_ASSERT_EQ("kthread: eight results joined", sum, 36);
    }

    // Join after the thread has exited and its task has been freed.
    {
        __atomic_store_n(&early_finisher_done, 0, __ATOMIC_SEQ_CST);
        struct kthread *k = kthread_create(finish_early, NULL, KTHREAD_ANY_CPU);
        WAIT_UNTIL(__atomic_load_n(&early_finisher_done, __ATOMIC_SEQ_CST));
        sched_sleep_ms(20);
        TEST_ASSERT_EQ("kthread: join after exit", k ? kthread_join(k) : -1, 99);
    }

    // A stop that lands before the thread first runs is still seen.
    {
        struct kthread *k = kthread_create(stop_aware, NULL, KTHREAD_ANY_CPU);
        if (k) {
            kthread_stop(k);
        }
        TEST_ASSERT_EQ("kthread: stop before first run", k ? kthread_join(k) : -1, 7);
    }

    TEST_SUITE_END("Kernel Threads");
}
