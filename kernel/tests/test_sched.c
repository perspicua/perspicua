/*
 * test_sched.c - Scheduler tests from task 0 on core 0; spawned tasks share state under test_lock.
 */

#include "test.h"

#include <stddef.h>

#include "string.h"

#include "arch/cpu.h"
#include "arch/exception.h"
#include "arch/irq.h"

#include "core/completion.h"
#include "core/lock.h"
#include "core/mutex.h"
#include "core/rwsem.h"
#include "core/timer.h"
#include "debug/backtrace.h"
#include "driver/gic.h"
#include "mm/heap.h"
#include "sched/sched.h"

static volatile int counter_a = 0;
static volatile int counter_b = 0;
static volatile int counter_c = 0;
static spinlock_t test_lock = SPINLOCK_INIT;

static void task_inc_a(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_a++;
    spin_unlock_irqrestore(&test_lock, flags);
}

static void task_inc_b(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_b++;
    spin_unlock_irqrestore(&test_lock, flags);
}

static void task_inc_c(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_c++;
    spin_unlock_irqrestore(&test_lock, flags);
}

// increment counter_a n times
static volatile int first_run_seen = 0;
static volatile int first_run_prev_pending = 0;

static void task_first_run(void)
{
    first_run_prev_pending = sched_test_prev_pending();
    __atomic_store_n(&first_run_seen, 1, __ATOMIC_RELEASE);
}

static void task_inc_a_10x(void)
{
    for (int i = 0; i < 10; i++) {
        unsigned long flags = spin_lock_irqsave(&test_lock);
        counter_a++;
        spin_unlock_irqrestore(&test_lock, flags);
    }
}

static void task_inc_a_with_delay(void)
{
    for (int i = 0; i < 5; i++) {
        unsigned long flags = spin_lock_irqsave(&test_lock);
        counter_a++;
        spin_unlock_irqrestore(&test_lock, flags);
        sched_sleep_ms(10);
    }
}

static void task_sleep_then_inc(void)
{
    sched_sleep_ms(20);
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_a++;
    spin_unlock_irqrestore(&test_lock, flags);
}

// Two blocks assert "not yet" partway through, so changing 600 means changing both their waits.
static void task_long_sleep_then_inc(void)
{
    sched_sleep_ms(600);
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_b++;
    spin_unlock_irqrestore(&test_lock, flags);
}

// Sleeps far longer than the suite runs, so only the test's early wake ends the sleep.
static volatile int early_wake_ran = 0;
static struct task *early_wake_task = NULL;

static void task_publish_then_long_sleep(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    early_wake_task = sched_current_task();
    spin_unlock_irqrestore(&test_lock, flags);

    // The interruptible sleep, as only that one ends on an early wake.
    sched_sleep_until_interruptible(sched_deadline(10000));

    flags = spin_lock_irqsave(&test_lock);
    early_wake_ran = 1;
    spin_unlock_irqrestore(&test_lock, flags);
}

static struct task *volatile early_sleeper;
static volatile unsigned long early_slept;

static void task_sleep_200_timed(void)
{
    unsigned long start = timer_get_system_time();
    early_sleeper = sched_current_task();
    sched_sleep_ms(200);
    early_slept = timer_get_system_time() - start;
}

static int early_sleeper_queued(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    struct task *sleeper = early_wake_task;
    spin_unlock_irqrestore(&test_lock, flags);
    return sleeper != NULL && sched_test_in_sleep_queue(sleeper);
}

// task that writes a sequence to record execution order
static volatile int order_log[16];
static volatile int order_idx = 0;

static void task_order_1(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    if (order_idx < 16) {
        order_log[order_idx++] = 1;
    }
    spin_unlock_irqrestore(&test_lock, flags);
}

static void task_order_2(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    if (order_idx < 16) {
        order_log[order_idx++] = 2;
    }
    spin_unlock_irqrestore(&test_lock, flags);
}

static void task_order_3(void)
{
    unsigned long flags = spin_lock_irqsave(&test_lock);
    if (order_idx < 16) {
        order_log[order_idx++] = 3;
    }
    spin_unlock_irqrestore(&test_lock, flags);
}

static void task_spawner(void)
{
    sched_create_task(task_inc_a);
    sched_create_task(task_inc_a);
}

// compute-bound task (no sleep/yield)
static volatile unsigned long compute_result = 0;

static void task_compute(void)
{
    unsigned long sum = 0;
    for (int i = 0; i < 10000; i++) {
        sum += (unsigned long)i;
    }
    compute_result = sum;
}

static volatile int stack_test_ok = 0;

static void task_stack_depth(void)
{
    volatile unsigned char buf[512];
    for (int i = 0; i < 512; i++) {
        buf[i] = (unsigned char)(i & 0xFF);
    }
    int ok = 1;
    for (int i = 0; i < 512; i++) {
        if (buf[i] != (unsigned char)(i & 0xFF)) {
            ok = 0;
        }
    }
    stack_test_ok = ok;
}

static void task_multi_sleep(void)
{
    sched_sleep_ms(10);
    unsigned long flags = spin_lock_irqsave(&test_lock);
    counter_a++;
    spin_unlock_irqrestore(&test_lock, flags);

    sched_sleep_ms(10);
    flags = spin_lock_irqsave(&test_lock);
    counter_a++;
    spin_unlock_irqrestore(&test_lock, flags);

    sched_sleep_ms(10);
    flags = spin_lock_irqsave(&test_lock);
    counter_a++;
    spin_unlock_irqrestore(&test_lock, flags);
}

// timestamp recording task
static volatile unsigned long ts_short_done = 0;
static volatile unsigned long ts_long_done = 0;

static void task_short_sleep_ts(void)
{
    sched_sleep_ms(20);
    ts_short_done = timer_get_system_time();
}

static void task_long_sleep_ts(void)
{
    sched_sleep_ms(200);
    ts_long_done = timer_get_system_time();
}

// task that yields repeatedly
static volatile int yield_count = 0;
static void task_yield_loop(void)
{
    for (int i = 0; i < 50; i++) {
        unsigned long flags = spin_lock_irqsave(&test_lock);
        yield_count++;
        spin_unlock_irqrestore(&test_lock, flags);
        sched_schedule(); // yield to other tasks
    }
}

// A waiter racing its waker: publishes BLOCKED, then calls into the scheduler.
static volatile int race_task_ran = 0;
static struct task *race_wait_queue = NULL;

static void task_race_waiter(void)
{
    struct task *self = sched_current_task();
    unsigned long flags = irq_save();

    sched_task_set_blocked(self);

    unsigned long lock_flags = spin_lock_irqsave(&test_lock);
    race_wait_queue = self;
    spin_unlock_irqrestore(&test_lock, lock_flags);

    // An unblock that lands first leaves the state READY here, and the wake must not be lost.
    sched_schedule();

    race_task_ran = 1;
    irq_restore(flags);
}

static void task_race_unblocker(void)
{
    while (1) {
        unsigned long flags = spin_lock_irqsave(&test_lock);
        struct task *t = race_wait_queue;
        spin_unlock_irqrestore(&test_lock, flags);
        if (t) {
            break;
        }
        sched_sleep_ms(1);
    }

    unsigned long flags = spin_lock_irqsave(&test_lock);
    struct task *t = race_wait_queue;
    race_wait_queue = NULL;
    spin_unlock_irqrestore(&test_lock, flags);

    sched_unblock(t);
}

#define TEST_SGI 8 // past the ones core/ipi.h names

static volatile int resched_sgi_hits = 0;
static volatile int competitor_done = 0;
static volatile irq_result_t sgi_result = IRQ_HANDLED_RESCHED;

static irq_result_t resched_sgi_handler(void *ctx)
{
    (void)ctx;
    resched_sgi_hits++;
    return sgi_result;
}

static void task_competitor(void)
{
    competitor_done = 1;
}

static volatile int spawn_preempt_initial = -1;
static volatile int spawn_preempt_locked = -1;
static volatile int spawn_preempt_active = -1;
static volatile int spawn_preempt_final = -1;
static volatile int spawn_preempt_done = 0;

static void task_spawn_preempt_check(void)
{
    struct task *self = sched_current_task();
    spawn_preempt_initial = self ? self->preempt_count : -2;

    spinlock_t lock = SPINLOCK_INIT;
    spin_lock(&lock);
    spawn_preempt_locked = self ? self->preempt_count : -2;
    spawn_preempt_active = preempt_active();
    spin_unlock(&lock);

    spawn_preempt_final = self ? self->preempt_count : -2;
    spawn_preempt_done = 1;
}

static volatile uint64_t acct_busy_ms = 0;
static volatile uint64_t acct_sleep_ms = 0;
static volatile int acct_done = 0;

// Spins for 50 ms, then sleeps for 50 ms, measuring its own CPU time across each.
static void task_cpu_accounting(void)
{
    struct task *self = sched_current_task();

    uint64_t t0 = sched_task_cpu_ticks(self);
    unsigned long until = timer_get_system_time() + 50;
    while ((long)(timer_get_system_time() - until) < 0) {
        asm volatile("" ::: "memory");
    }
    uint64_t t1 = sched_task_cpu_ticks(self);
    sched_sleep_ms(50);
    uint64_t t2 = sched_task_cpu_ticks(self);

    acct_busy_ms = timer_ticks_to_ms(t1 - t0);
    acct_sleep_ms = timer_ticks_to_ms(t2 - t1);
    acct_done = 1;
}

static uint64_t total_idle_ticks(int *cores)
{
    uint64_t total = 0;
    *cores = 0;
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        uint64_t busy, idle;
        if (sched_core_cpu_ticks(cpu, &busy, &idle) == 0) {
            total += idle;
            (*cores)++;
        }
    }
    return total;
}

// test suite

static volatile int ref_task_ran;

// Takes a mutex and a write lock on the way, and waits for arg if it is given one.
static void ref_task(void *arg)
{
    static struct kmutex mutex = KMUTEX_INIT;
    static struct rwsem sem = RWSEM_INIT;
    kmutex_lock(&mutex);
    kmutex_unlock(&mutex);
    rwsem_down_write(&sem);
    rwsem_up_write(&sem);
    if (arg) {
        completion_wait((struct completion *)arg);
    }
    ref_task_ran = 1;
}

static volatile int order_ran[4];
static int order_count;

struct order_arg {
    int id;
    struct completion *go; // waited for first, or NULL
};

static void order_task(void *p)
{
    struct order_arg *arg = p;
    if (arg->go) {
        completion_wait(arg->go);
    }
    order_ran[__atomic_fetch_add(&order_count, 1, __ATOMIC_ACQ_REL)] = arg->id;
}

static volatile int wake_fired;

static void wake_from_timer(void *go)
{
    complete(go);
    wake_fired = 1;
}

void test_scheduler(void)
{
    TEST_SUITE_BEGIN("Scheduler");

    // the count follows nesting, with preempt_active() checked at each step
    {
        struct task *self = sched_current_task();
        TEST_ASSERT_EQ("preempt nesting: initial count", self->preempt_count, 0);
        TEST_ASSERT("preempt nesting: initial inactive", !preempt_active());

        spinlock_t l1 = SPINLOCK_INIT;
        spinlock_t l2 = SPINLOCK_INIT;
        spinlock_t l3 = SPINLOCK_INIT;

        spin_lock(&l1);
        TEST_ASSERT_EQ("preempt nesting: depth 1", self->preempt_count, 1);
        TEST_ASSERT("preempt nesting: active at 1", preempt_active());

        spin_lock(&l2);
        TEST_ASSERT_EQ("preempt nesting: depth 2", self->preempt_count, 2);
        TEST_ASSERT("preempt nesting: active at 2", preempt_active());

        spin_lock(&l3);
        TEST_ASSERT_EQ("preempt nesting: depth 3", self->preempt_count, 3);
        TEST_ASSERT("preempt nesting: active at 3", preempt_active());

        spin_unlock(&l3);
        TEST_ASSERT_EQ("preempt nesting: unwind to 2", self->preempt_count, 2);
        TEST_ASSERT("preempt nesting: active at 2 after unwind", preempt_active());

        spin_unlock(&l2);
        TEST_ASSERT_EQ("preempt nesting: unwind to 1", self->preempt_count, 1);
        TEST_ASSERT("preempt nesting: active at 1 after unwind", preempt_active());

        spin_unlock(&l1);
        TEST_ASSERT_EQ("preempt nesting: unwind to 0", self->preempt_count, 0);
        TEST_ASSERT("preempt nesting: inactive at 0", !preempt_active());
    }

    // the same with irqsave
    {
        struct task *self = sched_current_task();
        TEST_ASSERT_EQ("preempt irqsave: initial count", self->preempt_count, 0);
        TEST_ASSERT("preempt irqsave: initial inactive", !preempt_active());

        spinlock_t l1 = SPINLOCK_INIT;
        spinlock_t l2 = SPINLOCK_INIT;
        spinlock_t l3 = SPINLOCK_INIT;

        unsigned long f1 = spin_lock_irqsave(&l1);
        TEST_ASSERT_EQ("preempt irqsave: depth 1", self->preempt_count, 1);
        TEST_ASSERT("preempt irqsave: active at 1", preempt_active());

        unsigned long f2 = spin_lock_irqsave(&l2);
        TEST_ASSERT_EQ("preempt irqsave: depth 2", self->preempt_count, 2);
        TEST_ASSERT("preempt irqsave: active at 2", preempt_active());

        unsigned long f3 = spin_lock_irqsave(&l3);
        TEST_ASSERT_EQ("preempt irqsave: depth 3", self->preempt_count, 3);
        TEST_ASSERT("preempt irqsave: active at 3", preempt_active());

        spin_unlock_irqrestore(&l3, f3);
        TEST_ASSERT_EQ("preempt irqsave: unwind to 2", self->preempt_count, 2);
        TEST_ASSERT("preempt irqsave: active at 2 after unwind", preempt_active());

        spin_unlock_irqrestore(&l2, f2);
        TEST_ASSERT_EQ("preempt irqsave: unwind to 1", self->preempt_count, 1);
        TEST_ASSERT("preempt irqsave: active at 1 after unwind", preempt_active());

        spin_unlock_irqrestore(&l1, f1);
        TEST_ASSERT_EQ("preempt irqsave: unwind to 0", self->preempt_count, 0);
        TEST_ASSERT("preempt irqsave: inactive at 0", !preempt_active());
    }

    // a newly spawned task starts at 0 and returns to 0 after a lock/unlock pair
    {
        spawn_preempt_initial = -1;
        spawn_preempt_locked = -1;
        spawn_preempt_active = -1;
        spawn_preempt_final = -1;
        spawn_preempt_done = 0;

        sched_create_task(task_spawn_preempt_check);
        WAIT_UNTIL(spawn_preempt_done);

        TEST_ASSERT_EQ("spawned task starts with preempt_count 0", spawn_preempt_initial, 0);
        TEST_ASSERT_EQ("spawned task preempt_count 1 while locked", spawn_preempt_locked, 1);
        TEST_ASSERT("spawned task preempt_active while locked", spawn_preempt_active != 0);
        TEST_ASSERT_EQ("spawned task returns to preempt_count 0", spawn_preempt_final, 0);
    }

    // preemption deferral and need_resched handling
    {
        TEST_ASSERT_EQ("resched sgi: handler registered",
                       request_irq(TEST_SGI, resched_sgi_handler, NULL, "test-resched"), 0);

        spinlock_t lock = SPINLOCK_INIT;
        struct task *t = sched_current_task();

        // 1. The unlock serves it immediately with IRQs on:
        {
            resched_sgi_hits = 0;
            sgi_result = IRQ_HANDLED_RESCHED;
            t->need_resched = 0;

            spin_lock(&lock);
            int cpu = cpu_id();
            uint64_t before = sched_core_stats(cpu).context_switches;
            gic_send_sgi_self(TEST_SGI);
            for (int i = 0; i < 10000000 && !resched_sgi_hits; i++) {
                asm volatile("" ::: "memory");
            }
            uint64_t after = sched_core_stats(cpu).context_switches;

            TEST_ASSERT_EQ("refused sgi: handler ran", resched_sgi_hits, 1);
            TEST_ASSERT_EQ("refused sgi: no context switch while locked", (long)(after - before),
                           0);
            TEST_ASSERT_EQ("refused sgi: need_resched is 1", t->need_resched, 1);

            spin_unlock(&lock);
            TEST_ASSERT_EQ("unlock serves resched: need_resched is 0 immediately", t->need_resched,
                           0);
        }

        // 2. The irqsave unlock serves it too:
        {
            resched_sgi_hits = 0;
            sgi_result = IRQ_HANDLED_RESCHED;
            t->need_resched = 0;

            spinlock_t outer = SPINLOCK_INIT;
            spinlock_t inner = SPINLOCK_INIT;

            unsigned long flags = spin_lock_irqsave(&outer);
            spin_lock(&inner);
            irq_restore(flags);

            gic_send_sgi_self(TEST_SGI);
            for (int i = 0; i < 10000000 && !resched_sgi_hits; i++) {
                asm volatile("" ::: "memory");
            }

            TEST_ASSERT_EQ("irqsave test: sgi hit", resched_sgi_hits, 1);
            TEST_ASSERT_EQ("irqsave test: need_resched is 1", t->need_resched, 1);

            unsigned long dummy = irq_save();
            (void)dummy;
            spin_unlock(&inner);
            TEST_ASSERT_EQ("irqsave test: inner unlock with IRQs masked keeps need_resched 1",
                           t->need_resched, 1);

            spin_unlock_irqrestore(&outer, flags);
            TEST_ASSERT_EQ("irqsave unlock: need_resched cleared immediately", t->need_resched, 0);
        }

        // 3. A masked unlock leaves it alone:
        {
            resched_sgi_hits = 0;
            sgi_result = IRQ_HANDLED_RESCHED;
            t->need_resched = 0;

            spin_lock(&lock);
            int cpu = cpu_id();
            uint64_t before = sched_core_stats(cpu).context_switches;
            gic_send_sgi_self(TEST_SGI);
            for (int i = 0; i < 10000000 && !resched_sgi_hits; i++) {
                asm volatile("" ::: "memory");
            }
            uint64_t after = sched_core_stats(cpu).context_switches;

            TEST_ASSERT_EQ("refused sgi: handler ran", resched_sgi_hits, 1);
            TEST_ASSERT_EQ("refused sgi: no context switch while locked", (long)(after - before),
                           0);
            TEST_ASSERT_EQ("refused sgi: need_resched is 1", t->need_resched, 1);

            unsigned long flags = irq_save();
            spin_unlock(&lock);
            TEST_ASSERT_EQ("refused sgi: need_resched still 1 after masked unlock", t->need_resched,
                           1);
            irq_restore(flags);

            // Served once IRQs come back on
            resched_sgi_hits = 0;
            sgi_result = IRQ_HANDLED;
            gic_send_sgi_self(TEST_SGI);
            for (int i = 0; i < 10000000 && !resched_sgi_hits; i++) {
                asm volatile("" ::: "memory");
            }

            TEST_ASSERT_EQ("next interrupt: handler ran", resched_sgi_hits, 1);
            TEST_ASSERT_EQ("next interrupt: need_resched cleared to 0", t->need_resched, 0);
        }

        // 4. The timer path:
        {
            t->need_resched = 0;
            spin_lock(&lock);
            int cpu = cpu_id();
            uint64_t before = sched_core_stats(cpu).context_switches;

            // Until a tick lands, not for a fixed span: under host load the span can end before it.
            unsigned long start_ms = timer_get_system_time();
            while (!__atomic_load_n(&t->need_resched, __ATOMIC_RELAXED)
                   && timer_get_system_time() - start_ms < 200) {
                asm volatile("" ::: "memory");
            }
            uint64_t after = sched_core_stats(cpu).context_switches;

            TEST_ASSERT_EQ("timer path: no context switch while locked", (long)(after - before), 0);
            TEST_ASSERT_EQ("timer path: need_resched set to 1", t->need_resched, 1);

            spin_unlock(&lock);
            TEST_ASSERT_EQ("timer path: need_resched dropped to 0 immediately", t->need_resched, 0);
        }

        // 5. A reschedule request never switches away from a spinlock holder:
        {
            resched_sgi_hits = 0;
            competitor_done = 0;
            sgi_result = IRQ_HANDLED_RESCHED;

            // Runnable on this core, so a wrongful reschedule has somewhere to switch to.
            sched_create_task(task_competitor);

            spin_lock(&lock);
            int cpu = cpu_id();
            uint64_t before = sched_core_stats(cpu).context_switches;
            gic_send_sgi_self(TEST_SGI);
            for (int i = 0; i < 10000000 && !resched_sgi_hits; i++) {
                asm volatile("" ::: "memory");
            }
            uint64_t after = sched_core_stats(cpu).context_switches;
            spin_unlock(&lock);

            TEST_ASSERT_EQ("resched sgi: handler ran on this core", resched_sgi_hits, 1);
            TEST_ASSERT_EQ("resched sgi: no switch while holding a spinlock",
                           (long)(after - before), 0);

            WAIT_UNTIL(competitor_done);
            TEST_ASSERT("resched sgi: competitor ran after the unlock", competitor_done);
        }

        free_irq(TEST_SGI);
    }

    // unblock-before-schedule race test
    {
        race_task_ran = 0;
        race_wait_queue = NULL;
        sched_create_task(task_race_waiter);
        sched_create_task(task_race_unblocker);
        WAIT_UNTIL(race_task_ran == 1);
        TEST_ASSERT("race task resumed correctly", race_task_ran == 1);
    }

    // single task creation & execution

    // task runs and completes
    {
        counter_a = 0;
        sched_create_task(task_inc_a);
        WAIT_UNTIL(counter_a == 1);
        TEST_ASSERT("single task ran", counter_a == 1);
    }

    // a task's first run hands back the one its core switched from, so any core may run that again
    {
        first_run_seen = 0;
        first_run_prev_pending = 0;
        for (int i = 0; i < 8; i++) {
            __atomic_store_n(&first_run_seen, 0, __ATOMIC_RELAXED);
            sched_create_task(task_first_run);
            WAIT_UNTIL(__atomic_load_n(&first_run_seen, __ATOMIC_ACQUIRE));
            if (first_run_prev_pending) {
                break;
            }
        }
        TEST_ASSERT("first run reached", first_run_seen);
        TEST_ASSERT("first run released its predecessor", !first_run_prev_pending);
    }

    // task with loop (10 increments)
    {
        counter_a = 0;
        sched_create_task(task_inc_a_10x);
        WAIT_UNTIL(counter_a == 10);
        TEST_ASSERT("loop task complete", counter_a == 10);
    }

    // multiple concurrent tasks

    // three distinct tasks
    {
        counter_a = 0;
        counter_b = 0;
        counter_c = 0;
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_b);
        sched_create_task(task_inc_c);
        WAIT_UNTIL(counter_a == 1 && counter_b == 1 && counter_c == 1);
        TEST_ASSERT("multi a ran", counter_a == 1);
        TEST_ASSERT("multi b ran", counter_b == 1);
        TEST_ASSERT("multi c ran", counter_c == 1);
    }

    // same function spawned multiple times
    {
        counter_a = 0;
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_a);
        WAIT_UNTIL(counter_a == 5);
        TEST_ASSERT("5x same fn", counter_a == 5);
    }

    // task execution order

    // each queued task runs exactly once; with several cores, creation order is not run order
    {
        order_idx = 0;
        for (int i = 0; i < 16; i++) {
            order_log[i] = 0;
        }
        sched_create_task(task_order_1);
        sched_create_task(task_order_2);
        sched_create_task(task_order_3);
        WAIT_UNTIL(order_idx == 3);
        TEST_ASSERT("order count", order_idx == 3);
        int seen[4] = {0, 0, 0, 0};
        for (int i = 0; i < 3; i++) {
            if (order_log[i] >= 1 && order_log[i] <= 3) {
                seen[order_log[i]]++;
            }
        }
        TEST_ASSERT("task 1 ran once", seen[1] == 1);
        TEST_ASSERT("task 2 ran once", seen[2] == 1);
        TEST_ASSERT("task 3 ran once", seen[3] == 1);
    }

    // sched_sleep_ms

    // basic sleep timing
    {
        unsigned long before = timer_get_system_time();
        sched_sleep_ms(50);
        unsigned long after = timer_get_system_time();
        unsigned long elapsed = after - before;
        // 10 ms ticks, and a loaded host stretches the upper bound
        TEST_ASSERT("sleep >= 30ms", elapsed >= 30);
        TEST_ASSERT("sleep < 300ms", elapsed < 300);
    }

    // short sleep
    {
        unsigned long before = timer_get_system_time();
        sched_sleep_ms(20);
        unsigned long after = timer_get_system_time();
        TEST_ASSERT("short sleep elapsed", (after - before) >= 10);
    }

    // multiple sequential sleeps
    {
        unsigned long before = timer_get_system_time();
        sched_sleep_ms(30);
        sched_sleep_ms(30);
        sched_sleep_ms(30);
        unsigned long after = timer_get_system_time();
        unsigned long elapsed = after - before;
        TEST_ASSERT("3x30ms >= 60", elapsed >= 60);
    }

    // a stray unblock, as a signal sends, does not cut a kernel sleep short
    {
        early_sleeper = NULL;
        early_slept = 0;
        sched_create_task(task_sleep_200_timed);
        WAIT_UNTIL(early_sleeper && task_blocked(early_sleeper));
        sched_sleep_ms(20);
        sched_unblock(early_sleeper);
        WAIT_UNTIL(early_slept != 0);
        TEST_ASSERT("an unblocked sleep still lasts its full time", early_slept >= 200);
    }

    // sleep ordering: short sleeper wakes before long sleeper
    {
        ts_short_done = 0;
        ts_long_done = 0;
        sched_create_task(task_long_sleep_ts);  // sleeps 200ms
        sched_create_task(task_short_sleep_ts); // sleeps 20ms
        WAIT_UNTIL(ts_short_done != 0 && ts_long_done != 0);
        TEST_ASSERT("short done", ts_short_done != 0);
        TEST_ASSERT("long done", ts_long_done != 0);
        TEST_ASSERT("short before long", ts_short_done < ts_long_done);
    }

    // a task woken early leaves the sleep queue, or cleanup_dead_task frees it under sleep_drain
    {
        early_wake_ran = 0;
        early_wake_task = NULL;
        sched_create_task(task_publish_then_long_sleep);
        WAIT_UNTIL(early_sleeper_queued());

        unsigned long flags = spin_lock_irqsave(&test_lock);
        struct task *sleeper = early_wake_task;
        spin_unlock_irqrestore(&test_lock, flags);

        TEST_ASSERT("sleeper published itself", sleeper != NULL);
        TEST_ASSERT("sleeper is queued while sleeping", sched_test_in_sleep_queue(sleeper));

        // keep the wake and the check on one side of any preemption
        flags = irq_save();
        sched_unblock(sleeper);
        int still_queued = sched_test_in_sleep_queue(sleeper);
        irq_restore(flags);

        TEST_ASSERT("early wake unlinks from the sleep queue", !still_queued);

        WAIT_UNTIL(early_wake_ran == 1);
        TEST_ASSERT("woken sleeper ran to completion", early_wake_ran == 1);
    }

    // task with sleep inside

    // task sleeps then increments
    {
        // A sleeper wakes on the first tick at or past its deadline: n + 10 ms, more under load.
        counter_a = 0;
        sched_create_task(task_sleep_then_inc);
        WAIT_UNTIL(counter_a == 1);
        TEST_ASSERT("sleep-then-inc", counter_a == 1);
    }

    // task with multiple sleeps
    {
        counter_a = 0;
        sched_create_task(task_multi_sleep);
        WAIT_UNTIL(counter_a == 3);
        TEST_ASSERT("multi-sleep task", counter_a == 3);
    }

    // task with interleaved work and sleep
    {
        counter_a = 0;
        sched_create_task(task_inc_a_with_delay);
        WAIT_UNTIL(counter_a == 5);
        TEST_ASSERT("work+sleep task", counter_a == 5);
    }

    // concurrent sleepers

    // two tasks sleeping different durations
    {
        counter_a = 0;
        counter_b = 0;
        sched_create_task(task_sleep_then_inc);      // sleeps 20ms, inc a
        sched_create_task(task_long_sleep_then_inc); // sleeps 600ms, inc b
        sched_sleep_ms(150);
        WAIT_UNTIL(counter_a == 1);
        TEST_ASSERT("short sleeper done", counter_a == 1);
        TEST_ASSERT("long sleeper not yet", counter_b == 0);
        WAIT_UNTIL(counter_b == 1);
        TEST_ASSERT("long sleeper done", counter_b == 1);
    }

    // task spawning tasks

    // parent task creates child tasks
    {
        counter_a = 0;
        sched_create_task(task_spawner); // creates 2 task_inc_a's
        WAIT_UNTIL(counter_a == 2);
        TEST_ASSERT("spawned children ran", counter_a == 2);
    }

    // compute-bound task

    // task with no sleep completes via preemption
    {
        compute_result = 0;
        sched_create_task(task_compute);
        WAIT_UNTIL(compute_result == 49995000UL);
        TEST_ASSERT("compute result", compute_result == 49995000UL);
    }

    // stack integrity

    // task using significant stack space
    {
        stack_test_ok = 0;
        sched_create_task(task_stack_depth);
        WAIT_UNTIL(stack_test_ok == 1);
        TEST_ASSERT("stack integrity", stack_test_ok == 1);
    }

    // rapid task creation

    // tasks created and finished in quick succession, which cleanup_dead_task must keep up with
    {
        counter_a = 0;
        for (int i = 0; i < 8; i++) {
            sched_create_task(task_inc_a);
        }
        WAIT_UNTIL(counter_a == 8);
        TEST_ASSERT("8 rapid tasks", counter_a == 8);
    }

    // batch-and-wait ×3 rounds
    {
        counter_a = 0;
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < 3; i++) {
                sched_create_task(task_inc_a);
            }
            WAIT_UNTIL(counter_a == (round + 1) * 3);
        }
        TEST_ASSERT("3 rounds of 3", counter_a == 9);
    }

    // shared data with mutual exclusion

    // two loop-tasks incrementing same counter
    {
        counter_a = 0;
        sched_create_task(task_inc_a_10x);
        sched_create_task(task_inc_a_10x);
        WAIT_UNTIL(counter_a == 20);
        TEST_ASSERT("2x10 = 20", counter_a == 20);
    }

    // mixed fast and slow tasks

    // fast instant task + slow sleeping task
    {
        counter_a = 0;
        counter_b = 0;
        sched_create_task(task_inc_a);               // instant
        sched_create_task(task_long_sleep_then_inc); // sleeps 600ms, inc b
        sched_sleep_ms(150);
        WAIT_UNTIL(counter_a == 1);
        TEST_ASSERT("fast done", counter_a == 1);
        TEST_ASSERT("slow not yet", counter_b == 0);
        WAIT_UNTIL(counter_b == 1);
        TEST_ASSERT("slow done", counter_b == 1);
    }

    // yield loop task
    {
        yield_count = 0;
        sched_create_task(task_yield_loop);
        sched_create_task(task_yield_loop);
        WAIT_UNTIL(yield_count == 100);
        TEST_ASSERT("2x50 yields completed", yield_count == 100);
    }

    // system time monotonicity under scheduling

    // time always moves forward across sleeps
    {
        unsigned long t0 = timer_get_system_time();
        sched_sleep_ms(20);
        unsigned long t1 = timer_get_system_time();
        sched_sleep_ms(20);
        unsigned long t2 = timer_get_system_time();
        sched_sleep_ms(20);
        unsigned long t3 = timer_get_system_time();
        TEST_ASSERT("time monotonic t1>t0", t1 > t0);
        TEST_ASSERT("time monotonic t2>t1", t2 > t1);
        TEST_ASSERT("time monotonic t3>t2", t3 > t2);
    }

    // lifecycle: complex sequence

    // tasks created while earlier ones have already finished
    {
        counter_a = 0;
        counter_b = 0;
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_b);
        WAIT_UNTIL(counter_a == 1 && counter_b == 1);
        TEST_ASSERT("phase1 a", counter_a == 1);
        TEST_ASSERT("phase1 b", counter_b == 1);

        sched_create_task(task_inc_a);
        sched_create_task(task_inc_a);
        sched_create_task(task_inc_b);
        WAIT_UNTIL(counter_a == 3 && counter_b == 2);
        TEST_ASSERT("phase2 a", counter_a == 3);
        TEST_ASSERT("phase2 b", counter_b == 2);
    }

    // a task's CPU time grows while it runs and holds still while it sleeps
    {
        acct_done = 0;
        sched_create_task(task_cpu_accounting);
        WAIT_UNTIL(acct_done);
        TEST_ASSERT("cpu time: task finished", acct_done);
        TEST_ASSERT("cpu time: 50 ms of spinning counts at least 30 ms", acct_busy_ms >= 30);
        TEST_ASSERT("cpu time: 50 ms of spinning counts at most 70 ms", acct_busy_ms <= 70);
        TEST_ASSERT("cpu time: 50 ms asleep counts under 15 ms", acct_sleep_ms < 15);
    }

    // with nothing to run, the cores spend a sleep in their idle tasks
    {
        int cores;
        uint64_t start = timer_ticks();
        uint64_t before = total_idle_ticks(&cores);
        sched_sleep_ms(100);
        uint64_t idle_ms = timer_ticks_to_ms(total_idle_ticks(&cores) - before);
        uint64_t passed_ms = timer_ticks_to_ms(timer_ticks() - start);
        TEST_ASSERT("cpu time: every online core reports", cores >= 1);
        TEST_ASSERT("cpu time: an idle 100 ms is mostly idle on every core",
                    idle_ms >= (uint64_t)cores * 50);
        TEST_ASSERT("cpu time: idle never exceeds the time that passed",
                    idle_ms <= (uint64_t)cores * (passed_ms + 1));
    }

    // kstack_guard_contains detects addresses in the unmapped guard page
    {
        void *stack = kstack_alloc();
        uintptr_t base = (uintptr_t)stack;

        TEST_ASSERT("kstack_guard_contains base returns 1",
                    kstack_guard_contains(stack, base) == 1);
        uintptr_t guard_end = base + SCHED_STACK_GUARD_PAGES * PAGE_SIZE;

        TEST_ASSERT("kstack_guard_contains guard_end-1 returns 1",
                    kstack_guard_contains(stack, guard_end - 1) == 1);
        TEST_ASSERT("kstack_guard_contains guard_end returns 0",
                    kstack_guard_contains(stack, guard_end) == 0);
        TEST_ASSERT("kstack_guard_contains base-1 returns 0",
                    kstack_guard_contains(stack, base - 1) == 0);
        TEST_ASSERT("kstack_guard_contains NULL base returns 0",
                    kstack_guard_contains(NULL, base) == 0);

        kstack_free(stack);
    }

    // backtrace_frame_ok validates frame addresses against known stacks
    {
        int cpu = cpu_id();
        uintptr_t exc_addr = (uintptr_t)&exception_stacks[cpu][128];
        uintptr_t exc_last8 = (uintptr_t)&exception_stacks[cpu][EXCEPTION_STACK_SIZE - 8];
        void *stack = kstack_alloc();
        uintptr_t guard_addr = (uintptr_t)stack;

        TEST_ASSERT("backtrace_frame_ok __builtin_frame_address(0) returns 1",
                    backtrace_frame_ok((unsigned long)__builtin_frame_address(0)) == 1);
        TEST_ASSERT("backtrace_frame_ok inside exception stack returns 1",
                    backtrace_frame_ok(exc_addr) == 1);
        TEST_ASSERT("backtrace_frame_ok guard page returns 0", backtrace_frame_ok(guard_addr) == 0);
        TEST_ASSERT("backtrace_frame_ok 0x1000 returns 0", backtrace_frame_ok(0x1000) == 0);
        TEST_ASSERT("backtrace_frame_ok exception stack last 8 bytes returns 0",
                    backtrace_frame_ok(exc_last8) == 0);
        TEST_ASSERT("backtrace_frame_ok unaligned value returns 0",
                    backtrace_frame_ok(exc_addr | 1UL) == 0);

        kstack_free(stack);
    }

    // a reference keeps a dead task, its stack included, until the last put
    {
        static struct completion go;
        completion_init(&go);
        ref_task_ran = 0;
        struct task *t = sched_create_kernel_task(ref_task, &go, SCHED_ANY_CPU);
        TEST_ASSERT("ref: task created", t != NULL);
        if (t) {
            sched_task_get(t);
            TEST_ASSERT("ref: a live task is on the scheduler's lists", sched_test_task_linked(t));
            sched_enqueue(t);
            WAIT_UNTIL(__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == SCHED_TASK_BLOCKED);
            TEST_ASSERT_EQ("ref: a wait queue holds its own", t->refs.counter, 3);
            complete(&go);
            WAIT_UNTIL(ref_task_ran && !sched_test_task_linked(t));
            TEST_ASSERT("ref: the task ran", ref_task_ran);
            TEST_ASSERT("ref: a dead task leaves every list", !sched_test_task_linked(t));
            TEST_ASSERT_EQ("ref: only ours is left", t->refs.counter, 1);
            TEST_ASSERT_EQ("ref: the task can still be read", t->state, SCHED_TASK_DEAD);
            unsigned long *canary =
                (unsigned long *)(t->stack + SCHED_STACK_GUARD_PAGES * PAGE_SIZE);
            TEST_ASSERT("ref: and so can its stack", *canary == SCHED_STACK_CANARY);

            void *stack = t->stack;
            TEST_ASSERT_EQ("ref: the stack is allocated", pmm_page_refcount(stack), 1);
            sched_task_put(t);
            TEST_ASSERT_EQ("ref: the last put frees the stack", pmm_page_refcount(stack), 0);
        }
    }

    // woken tasks run before new ones, each kind in its own order
    {
        static struct completion go[2];
        static struct order_arg args[4] = {{0, &go[0]}, {1, &go[1]}, {2, NULL}, {3, NULL}};
        struct task *t[4];
        order_count = 0;
        int made = 1;
        for (int i = 0; i < 4; i++) {
            t[i] = sched_task_get(sched_create_kernel_task(order_task, &args[i], SCHED_ANY_CPU));
            made &= t[i] != NULL;
        }
        TEST_ASSERT("order: tasks created", made);
        if (made) {
            for (int i = 0; i < 2; i++) {
                completion_init(&go[i]);
                sched_enqueue(t[i]);
                WAIT_UNTIL(task_blocked(t[i]) && t[i]->on_core == -1);
            }
            // No other core takes a kernel task, so the four wait here until IRQs are back on.
            unsigned long flags = irq_save();
            sched_enqueue(t[2]);
            sched_enqueue(t[3]);
            complete(&go[0]);
            complete(&go[1]);
            irq_restore(flags);
            WAIT_UNTIL(__atomic_load_n(&order_count, __ATOMIC_ACQUIRE) == 4);
            TEST_ASSERT_EQ("order: the first woken", order_ran[0], 0);
            TEST_ASSERT_EQ("order: then the second", order_ran[1], 1);
            TEST_ASSERT_EQ("order: then the first new one", order_ran[2], 2);
            TEST_ASSERT_EQ("order: then the last", order_ran[3], 3);
            for (int i = 0; i < 4; i++) {
                sched_task_put(t[i]);
            }
        }
    }

    // a task an interrupt wakes runs at once, not at the busy core's next tick
    {
        static struct completion go;
        static struct order_arg arg = {7, &go};
        static struct ktimer timer;
        completion_init(&go);
        ktimer_init(&timer, wake_from_timer, &go);
        order_count = 0;
        wake_fired = 0;
        struct task *t = sched_task_get(sched_create_kernel_task(order_task, &arg, SCHED_ANY_CPU));
        TEST_ASSERT("irq wake: task created", t != NULL);
        if (t) {
            sched_enqueue(t);
            WAIT_UNTIL(task_blocked(t) && t->on_core == -1);
            ktimer_arm(&timer, timer_ticks() + timer_ms_to_ticks(3));
            while (!wake_fired) {}
            int ran = __atomic_load_n(&order_count, __ATOMIC_ACQUIRE);
            TEST_ASSERT_EQ("irq wake: it ran before the interrupted task went on", ran, 1);
            WAIT_UNTIL(order_count);
            sched_task_put(t);
        }
    }

    // each kind of link the destructor refuses is seen on its own
    {
        static struct task fake;
        memset(&fake, 0, sizeof(fake));
        TEST_ASSERT("linked: a bare task is not", !sched_test_task_linked(&fake));

        ktimer_init(&fake.sleep_timer, NULL, NULL);
        ktimer_arm(&fake.sleep_timer, KTIMER_NEVER - 1);
        TEST_ASSERT("linked: an armed timer", sched_test_task_linked(&fake));
        ktimer_cancel(&fake.sleep_timer);
        TEST_ASSERT("linked: not once cancelled", !sched_test_task_linked(&fake));

        struct task *t = sched_create_kernel_task(ref_task, NULL, SCHED_ANY_CPU);
        TEST_ASSERT("linked: task created", t != NULL);
        if (t) {
            // As if core 0 had not let go of it yet, so no core takes it off the queue.
            t->on_core = 0;
            ref_task_ran = 0;
            unsigned long flags = irq_save();
            sched_enqueue(t);
            int queued = sched_test_in_run_queue(t);
            t->on_core = -1;
            irq_restore(flags);
            TEST_ASSERT("linked: a queued task", queued);
            WAIT_UNTIL(ref_task_ran);
            TEST_ASSERT("linked: it ran once released", ref_task_ran);
        }
    }

    TEST_SUITE_END("Scheduler");
}
