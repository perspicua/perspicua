/*
 * test_ipi.c - Pings, calls between cores, and how soon an idle core runs a task woken elsewhere.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "uapi/errno.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/completion.h"
#include "core/ipi.h"
#include "core/lock.h"
#include "core/timer.h"
#include "sched/kthread.h"
#include "sched/process.h"
#include "sched/sched.h"

static int this_core(void)
{
    unsigned long flags = irq_save();
    int cpu = cpu_id();
    irq_restore(flags);
    return cpu;
}

static int other_core(int self)
{
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        if (cpu != self && sched_core_online(cpu)) {
            return cpu;
        }
    }
    return -1;
}

struct call_seen {
    int cpu;
    int in_handler;
    int irqs_on;
    int calls;
};

static void record_call(void *arg)
{
    struct call_seen *seen = (struct call_seen *)arg;
    seen->cpu = cpu_id();
    seen->in_handler = irq_in_handler();
    seen->irqs_on = irqs_enabled();
    // Late, so that a caller which did not wait would read 0.
    uint64_t end = timer_ticks() + timer_ms_to_ticks(1);
    while (timer_ticks() < end) {}
    seen->calls++;
}

static int call_order[3];
static int call_order_len;

static void append_call(void *arg)
{
    call_order[call_order_len++] = (int)(uintptr_t)arg;
}

static int core_masked;
static int core_unmask;

// Keeps its core deaf to IPIs until told to stop.
static int mask_core(void *arg)
{
    (void)arg;
    unsigned long flags = irq_save();
    __atomic_store_n(&core_masked, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&core_unmask, __ATOMIC_ACQUIRE)) {}
    irq_restore(flags);
    return 0;
}

#define CROSS_CALLS 300

static int cross_count;
static int cross_errors;

static void count_call(void *arg)
{
    (void)arg;
    __atomic_fetch_add(&cross_count, 1, __ATOMIC_RELAXED);
}

// Every core calls every other at once, so each is a caller and a target the whole time.
static int cross_caller(void *arg)
{
    int self = (int)(uintptr_t)arg;
    int made = 0;
    for (int i = 0; i < CROSS_CALLS; i++) {
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (cpu != self && sched_core_online(cpu)) {
                made++;
                if (smp_call(cpu, count_call, NULL) != 0) {
                    __atomic_fetch_add(&cross_errors, 1, __ATOMIC_RELAXED);
                }
            }
        }
    }
    return made;
}

// Without a kick, a task woken for an idle core runs within 1 ms in a tenth of the tries, by
// chance, or in under a third where the first of three cores to tick takes it. Asking for most of
// them leaves room for a host that holds a core up.
#define WAKE_TRIES 20
#define WAKE_NEED  12

static struct completion wake_go;
static struct completion wake_ready;
static uint64_t wake_ran_at;
static int wake_ran_on;

static void wakee_loop(void)
{
    for (int i = 0; i < WAKE_TRIES; i++) {
        complete(&wake_ready);
        completion_wait(&wake_go);
        wake_ran_on = this_core();
        __atomic_store_n(&wake_ran_at, timer_ticks(), __ATOMIC_RELEASE);
    }
}

static int pinned_wakee(void *arg)
{
    (void)arg;
    wakee_loop();
    return 0;
}

static int user_wakee_done;

// A kernel function under a process's pid, as only tasks with one may be taken by another core.
static void user_wakee(void *arg)
{
    (void)arg;
    wakee_loop();
    sched_current_task()->pid = 0;
    __atomic_store_n(&user_wakee_done, 1, __ATOMIC_RELEASE);
}

// Wakes the task WAKE_TRIES times, long after its core went idle, and keeps this core busy until it
// has run. Returns how often another core ran it within 1 ms.
static int count_prompt_wakes(void *arg)
{
    const char *what = (const char *)arg;
    uint64_t worst = 0;
    uint64_t total = 0;
    int prompt = 0;
    for (int i = 0; i < WAKE_TRIES; i++) {
        completion_wait(&wake_ready);
        sched_sleep_ms(2);
        __atomic_store_n(&wake_ran_at, 0, __ATOMIC_RELEASE);
        int self = this_core();
        uint64_t start = timer_ticks();
        complete(&wake_go);
        while (!__atomic_load_n(&wake_ran_at, __ATOMIC_ACQUIRE)
               && timer_ticks() - start < timer_ms_to_ticks(500)) {
            asm volatile("yield");
        }
        uint64_t took = wake_ran_at ? wake_ran_at - start : timer_ms_to_ticks(500);
        prompt += took < timer_ms_to_ticks(1) && wake_ran_on != self;
        worst = took > worst ? took : worst;
        total += took;
    }
    uint64_t per_us = timer_ms_to_ticks(1000) / 1000000;
    pr_info("test: %s wake to run: mean %lu us, worst %lu us, %d of %d within 1 ms\n", what,
            total / WAKE_TRIES / per_us, worst / per_us, prompt, WAKE_TRIES);
    return prompt;
}

// On a thread kept to waker_cpu: the wakee's own wakeups would draw an unpinned waker to its core.
static int prompt_wakes_from(int waker_cpu, const char *what)
{
    struct kthread *k = kthread_create(count_prompt_wakes, (void *)what, waker_cpu);
    return k ? kthread_join(k) : 0;
}

static struct task *leaving_task;

// Wakes each task that says it is about to leave its core, before it has.
static int wake_leaving(void *arg)
{
    (void)arg;
    while (!kthread_should_stop()) {
        struct task *t = __atomic_load_n(&leaving_task, __ATOMIC_ACQUIRE);
        if (t) {
            sched_unblock(t);
            __atomic_store_n(&leaving_task, NULL, __ATOMIC_RELEASE);
        }
        asm volatile("yield");
    }
    return 0;
}

// Blocks, and switches away only once it has been woken: its core cannot take it back yet, so the
// wakeup's own kick comes too early. Returns how often it was running again within 1 ms.
static int leave_once_woken(void *arg)
{
    (void)arg;
    struct task *self = sched_current_task();
    int prompt = 0;
    for (int i = 0; i < WAKE_TRIES; i++) {
        unsigned long flags = irq_save();
        while (!sched_task_set_blocked(self)) {
            sched_schedule();
        }
        __atomic_store_n(&leaving_task, self, __ATOMIC_RELEASE);
        while (__atomic_load_n(&leaving_task, __ATOMIC_ACQUIRE)) {}

        uint64_t start = timer_ticks();
        sched_schedule();
        prompt += timer_ticks() - start < timer_ms_to_ticks(1);
        irq_restore(flags);
    }
    return prompt;
}

void test_ipi(void)
{
    TEST_SUITE_BEGIN("IPI");

    // every online core answers a ping, and a number no core has is refused
    {
        int silent = 0;
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            silent += sched_core_online(cpu) && ipi_ping(cpu, 500) != 0;
        }
        TEST_ASSERT_EQ("ipi: every online core answers a ping", silent, 0);
        TEST_ASSERT("ipi: no such core to ping",
                    ipi_ping(-1, 1) == -EINVAL && ipi_ping(CPU_MAX_CORES, 1) == -EINVAL);
    }

    // a call runs once on the core it names, with IRQs masked, and is over when smp_call returns
    {
        int wrong = 0;
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (!sched_core_online(cpu)) {
                continue;
            }
            struct call_seen seen = {.cpu = -1};
            int err = smp_call(cpu, record_call, &seen);
            wrong += err != 0 || seen.calls != 1 || seen.cpu != cpu || seen.irqs_on;
        }
        TEST_ASSERT_EQ("smp_call: runs once, on its core, before it returns", wrong, 0);
    }

    // what would deadlock or go nowhere is refused, and the function is not run
    {
        struct call_seen seen = {0};
        static spinlock_t lock = SPINLOCK_INIT;
        int self = this_core();

        unsigned long flags = irq_save();
        int masked = smp_call(self, record_call, &seen);
        irq_restore(flags);
        spin_lock(&lock);
        int locked = smp_call(self, record_call, &seen);
        spin_unlock(&lock);

        TEST_ASSERT_EQ("smp_call: refused with IRQs masked", masked, -EDEADLK);
        TEST_ASSERT_EQ("smp_call: refused under a spinlock", locked, -EDEADLK);
        TEST_ASSERT("smp_call: no such core",
                    smp_call(-1, record_call, &seen) == -EINVAL
                        && smp_call(CPU_MAX_CORES, record_call, &seen) == -EINVAL);
        TEST_ASSERT_EQ("smp_call: no function", smp_call(self, NULL, NULL), -EINVAL);
        TEST_ASSERT_EQ("smp_call: a refused call does not run", seen.calls, 0);
    }

    int self = this_core();
    int other = other_core(self);
    if (other < 0) {
        TEST_SKIP("ipi: no second core", 14);
        TEST_SUITE_END("IPI");
        return;
    }

    // a core with IRQs masked answers nothing until it unmasks them; calls wait there in order
    {
        static struct smp_call calls[3];
        core_masked = 0;
        core_unmask = 0;
        call_order_len = 0;
        struct kthread *k = kthread_create(mask_core, NULL, other);
        WAIT_UNTIL(!k || __atomic_load_n(&core_masked, __ATOMIC_ACQUIRE));

        TEST_ASSERT_EQ("ipi: a core with IRQs masked is silent", ipi_ping(other, 5), -ETIMEDOUT);
        int started = 0;
        for (int i = 0; i < 3; i++) {
            started +=
                smp_call_start(other, &calls[i], append_call, (void *)(uintptr_t)(i + 1)) == 0;
        }
        TEST_ASSERT_EQ("smp_call_start: returns at once", started, 3);
        TEST_ASSERT_EQ("smp_call_start: not twice while in flight",
                       smp_call_start(other, &calls[0], append_call, NULL), -EBUSY);
        TEST_ASSERT_EQ("smp_call_start: nothing has run yet", call_order_len, 0);

        __atomic_store_n(&core_unmask, 1, __ATOMIC_RELEASE);
        int waited = 0;
        for (int i = 0; i < 3; i++) {
            waited += smp_call_wait(&calls[i]) == 0;
        }
        TEST_ASSERT("smp_call_wait: the calls ran in order",
                    waited == 3 && call_order_len == 3 && call_order[0] == 1 && call_order[1] == 2
                        && call_order[2] == 3);
        TEST_ASSERT_EQ("ipi: the core answers again", ipi_ping(other, 500), 0);
        if (k) {
            kthread_join(k);
        }
    }

    // cores calling each other at once neither deadlock nor lose a call
    {
        struct kthread *callers[CPU_MAX_CORES] = {NULL};
        cross_count = 0;
        cross_errors = 0;
        int made = 0;
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (sched_core_online(cpu)) {
                callers[cpu] = kthread_create(cross_caller, (void *)(uintptr_t)cpu, cpu);
            }
        }
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (callers[cpu]) {
                made += kthread_join(callers[cpu]);
            }
        }
        TEST_ASSERT("smp_call: crossing calls all made", made > 0 && cross_errors == 0);
        TEST_ASSERT_EQ("smp_call: crossing calls all ran", cross_count, made);
    }

    // a task pinned to an idle core runs there without waiting for that core's tick
    {
        completion_init(&wake_go);
        completion_init(&wake_ready);
        struct kthread *k = kthread_create(pinned_wakee, NULL, other);
        TEST_ASSERT("wake: pinned thread created", k != NULL);
        int prompt = k ? prompt_wakes_from(self, "pinned") : 0;
        TEST_ASSERT("wake: an idle core runs its own task at once", prompt >= WAKE_NEED);
        if (k) {
            kthread_join(k);
        }
    }

    // a task woken while it is still leaving its core is not forgotten until the tick
    {
        leaving_task = NULL;
        struct kthread *waker = kthread_create(wake_leaving, NULL, self);
        struct kthread *k = waker ? kthread_create(leave_once_woken, NULL, other) : NULL;
        int prompt = k ? kthread_join(k) : 0;
        TEST_ASSERT("wake: one that lands mid-switch runs at once", prompt >= WAKE_NEED);
        if (waker) {
            kthread_stop(waker);
            kthread_join(waker);
        }
    }

    // a user task woken on a busy core is taken at once by an idle one
    {
        completion_init(&wake_go);
        completion_init(&wake_ready);
        user_wakee_done = 0;
        int pid = process_test_claim_slot();
        struct task *t = pid > 0 ? sched_create_kernel_task(user_wakee, NULL, SCHED_ANY_CPU) : NULL;
        TEST_ASSERT("wake: user task created", t != NULL);
        int prompt = 0;
        if (t) {
            t->pid = (uint32_t)pid;
            sched_enqueue(t);
            prompt = prompt_wakes_from(self, "user task");
            WAIT_UNTIL(__atomic_load_n(&user_wakee_done, __ATOMIC_ACQUIRE));
        }
        TEST_ASSERT("wake: an idle core takes a user task at once", prompt >= WAKE_NEED);
        TEST_ASSERT("wake: user task finished", user_wakee_done);
        if (pid > 0 && (!t || user_wakee_done)) {
            process_test_release_slot((uint32_t)pid);
        }
    }

    TEST_SUITE_END("IPI");
}
