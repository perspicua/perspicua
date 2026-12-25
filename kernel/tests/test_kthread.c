/*
 * test_kthread.c - Kernel timers (deadline accuracy, order, cancel, re-arm) and kernel threads.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "uapi/errno.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/ktimer.h"
#include "core/timer.h"
#include "sched/kthread.h"
#include "sched/sched.h"
#include "sched/wait.h"

// Spins, interrupts on, until cond holds or about limit_ms has passed.
#define SPIN_UNTIL(cond, limit_ms)                                   \
    do {                                                             \
        uint64_t _end = timer_ticks() + timer_ms_to_ticks(limit_ms); \
        while (!(cond) && timer_ticks() < _end) {                    \
            asm volatile("yield");                                   \
        }                                                            \
    } while (0)

static int core_online(int cpu)
{
    uint64_t busy;
    uint64_t idle;
    return sched_core_cpu_ticks(cpu, &busy, &idle) == 0;
}

static int other_online_core(void)
{
    unsigned long flags = irq_save();
    int self = cpu_id();
    irq_restore(flags);

    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        if (cpu != self && core_online(cpu)) {
            return cpu;
        }
    }
    return -1;
}

static volatile uint64_t fired_at;
static int fired_count;

static void record_fire(void *arg)
{
    (void)arg;
    fired_at = timer_ticks();
    __atomic_fetch_add(&fired_count, 1, __ATOMIC_SEQ_CST);
}

static int fire_log[8];
static int fire_log_len;

static void log_fire(void *arg)
{
    int i = __atomic_fetch_add(&fire_log_len, 1, __ATOMIC_SEQ_CST);
    if (i < 8) {
        fire_log[i] = (int)(uintptr_t)arg;
    }
}

static struct ktimer periodic_timer;
static int periodic_runs;

static void periodic_fire(void *arg)
{
    (void)arg;
    if (__atomic_add_fetch(&periodic_runs, 1, __ATOMIC_SEQ_CST) < 5) {
        ktimer_arm(&periodic_timer, timer_ticks() + timer_ms_to_ticks(1));
    }
}

static struct ktimer slow_timer;
static int slow_started;
static int slow_finished;

static void slow_fire(void *arg)
{
    (void)arg;
    __atomic_store_n(&slow_started, 1, __ATOMIC_SEQ_CST);
    uint64_t end = timer_ticks() + timer_ms_to_ticks(5);
    while (timer_ticks() < end) {}
    __atomic_store_n(&slow_finished, 1, __ATOMIC_SEQ_CST);
}

// Arms the slow timer on this thread's core, then stays out of the way until stopped.
static int arm_slow_timer(void *arg)
{
    (void)arg;
    ktimer_arm(&slow_timer, timer_ticks() + timer_ms_to_ticks(1));
    kthread_sleep_ms(10000);
    return 0;
}

/*
 * An emulator's host can hold a core up for milliseconds, so one late wakeup proves nothing, while
 * an early one is always a bug. A timer that fired only at the 10 ms tick would still be found: each
 * try starts as the last one ends, just after a tick, so it could be prompt in the first at most.
 */
#define PROMPT_TRIES 100
#define PROMPT_NEED  5

struct promptness {
    int tries;
    int prompt;
    int early;
};

static int promptness_wants_more(const struct promptness *p)
{
    return p->tries < PROMPT_TRIES && p->prompt < PROMPT_NEED;
}

// A wait that should take at least least ticks, and fewer than limit when nothing holds it up.
static void promptness_add(struct promptness *p, uint64_t took, uint64_t least, uint64_t limit)
{
    p->tries++;
    p->early += took < least;
    p->prompt += took >= least && took < limit;
}

void test_ktimer(void)
{
    TEST_SUITE_BEGIN("Kernel Timers");
    const uint64_t one_ms = timer_ms_to_ticks(1);

    // A callback armed for 1 ms runs within a millisecond of its deadline, not at the next tick.
    {
        int missed = 0;
        struct promptness p = {0};
        while (!missed && promptness_wants_more(&p)) {
            struct ktimer t;
            ktimer_init(&t, record_fire, NULL);
            __atomic_store_n(&fired_count, 0, __ATOMIC_SEQ_CST);
            uint64_t start = timer_ticks();
            ktimer_arm(&t, start + one_ms);
            SPIN_UNTIL(__atomic_load_n(&fired_count, __ATOMIC_SEQ_CST), 500);
            ktimer_cancel(&t);
            missed = !__atomic_load_n(&fired_count, __ATOMIC_SEQ_CST);
            if (!missed) {
                promptness_add(&p, fired_at - start, one_ms, 2 * one_ms);
            }
        }
        TEST_ASSERT("ktimer: 1 ms timer fires", !missed);
        TEST_ASSERT_EQ("ktimer: never before its deadline", p.early, 0);
        TEST_ASSERT("ktimer: within 1 ms of its deadline", p.prompt >= PROMPT_NEED);
    }

    // Timers fire in deadline order, whatever order they were armed in.
    {
        struct ktimer a;
        struct ktimer b;
        struct ktimer c;
        ktimer_init(&a, log_fire, (void *)3);
        ktimer_init(&b, log_fire, (void *)1);
        ktimer_init(&c, log_fire, (void *)2);
        __atomic_store_n(&fire_log_len, 0, __ATOMIC_SEQ_CST);
        uint64_t now = timer_ticks();
        ktimer_arm(&a, now + 3 * one_ms);
        ktimer_arm(&b, now + 1 * one_ms);
        ktimer_arm(&c, now + 2 * one_ms);
        SPIN_UNTIL(__atomic_load_n(&fire_log_len, __ATOMIC_SEQ_CST) >= 3, 50);
        TEST_ASSERT_EQ("ktimer: earliest deadline first", fire_log[0], 1);
        TEST_ASSERT_EQ("ktimer: middle deadline second", fire_log[1], 2);
        TEST_ASSERT_EQ("ktimer: latest deadline last", fire_log[2], 3);
        ktimer_cancel(&a);
        ktimer_cancel(&b);
        ktimer_cancel(&c);
    }

    // Equal deadlines fire in the order they were armed.
    {
        struct ktimer a;
        struct ktimer b;
        ktimer_init(&a, log_fire, (void *)1);
        ktimer_init(&b, log_fire, (void *)2);
        __atomic_store_n(&fire_log_len, 0, __ATOMIC_SEQ_CST);
        uint64_t deadline = timer_ticks() + one_ms;
        ktimer_arm(&a, deadline);
        ktimer_arm(&b, deadline);
        SPIN_UNTIL(__atomic_load_n(&fire_log_len, __ATOMIC_SEQ_CST) >= 2, 50);
        TEST_ASSERT("ktimer: equal deadlines fire in arming order",
                    fire_log_len == 2 && fire_log[0] == 1 && fire_log[1] == 2);
        ktimer_cancel(&a);
        ktimer_cancel(&b);
    }

    // A cancelled timer never fires; cancelling an idle timer reports it was not queued.
    {
        struct ktimer t;
        ktimer_init(&t, record_fire, NULL);
        __atomic_store_n(&fired_count, 0, __ATOMIC_SEQ_CST);
        ktimer_arm(&t, timer_ticks() + 5 * one_ms);
        TEST_ASSERT_EQ("ktimer: cancel reports a queued timer", ktimer_cancel(&t), 1);
        TEST_ASSERT("ktimer: not pending after cancel", !ktimer_pending(&t));
        sched_sleep_ms(15);
        TEST_ASSERT_EQ("ktimer: cancelled timer did not fire", fired_count, 0);
        TEST_ASSERT_EQ("ktimer: second cancel finds nothing", ktimer_cancel(&t), 0);
    }

    // Re-arming moves the deadline instead of queueing the timer twice.
    {
        struct ktimer t;
        ktimer_init(&t, record_fire, NULL);
        __atomic_store_n(&fired_count, 0, __ATOMIC_SEQ_CST);
        uint64_t start = timer_ticks();
        ktimer_arm(&t, start + 100 * one_ms);
        ktimer_arm(&t, start + one_ms);
        SPIN_UNTIL(__atomic_load_n(&fired_count, __ATOMIC_SEQ_CST), 50);
        TEST_ASSERT("ktimer: re-armed timer fires at the new deadline",
                    fired_count == 1 && fired_at - start < 50 * one_ms);
        sched_sleep_ms(120);
        TEST_ASSERT_EQ("ktimer: re-armed timer fires once", fired_count, 1);
        TEST_ASSERT("ktimer: not pending once fired", !ktimer_pending(&t));
        ktimer_cancel(&t);
    }

    // A callback can re-arm its own timer.
    {
        ktimer_init(&periodic_timer, periodic_fire, NULL);
        __atomic_store_n(&periodic_runs, 0, __ATOMIC_SEQ_CST);
        ktimer_arm(&periodic_timer, timer_ticks() + one_ms);
        SPIN_UNTIL(__atomic_load_n(&periodic_runs, __ATOMIC_SEQ_CST) >= 5, 200);
        TEST_ASSERT_EQ("ktimer: self re-arming callback ran 5 times", periodic_runs, 5);
        TEST_ASSERT("ktimer: self re-arming timer stopped", !ktimer_pending(&periodic_timer));
        ktimer_cancel(&periodic_timer);
    }

    // A deadline already past fires at once.
    {
        int once = 1;
        struct promptness p = {0};
        while (once && promptness_wants_more(&p)) {
            struct ktimer t;
            ktimer_init(&t, record_fire, NULL);
            __atomic_store_n(&fired_count, 0, __ATOMIC_SEQ_CST);
            uint64_t start = timer_ticks();
            ktimer_arm(&t, start - 1);
            SPIN_UNTIL(__atomic_load_n(&fired_count, __ATOMIC_SEQ_CST), 500);
            ktimer_cancel(&t);
            once = fired_count == 1;
            promptness_add(&p, fired_at - start, 0, one_ms);
        }
        TEST_ASSERT("ktimer: past deadline fires at once", once && p.prompt >= PROMPT_NEED);
    }

    // Cancel waits out a callback that is running on another core. This task spins rather than
    // blocks, so it stays on its own core while the 5 ms callback runs on the other one.
    {
        int other = other_online_core();
        struct kthread *k = NULL;
        if (other >= 0) {
            ktimer_init(&slow_timer, slow_fire, NULL);
            __atomic_store_n(&slow_started, 0, __ATOMIC_SEQ_CST);
            __atomic_store_n(&slow_finished, 0, __ATOMIC_SEQ_CST);
            k = kthread_create(arm_slow_timer, NULL, other);
        }
        if (!k) {
            TEST_SKIP("ktimer: no second core to run a callback on", 2);
        } else {
            SPIN_UNTIL(__atomic_load_n(&slow_started, __ATOMIC_SEQ_CST), 200);
            TEST_ASSERT("ktimer: callback started on the other core", slow_started);
            ktimer_cancel(&slow_timer);
            TEST_ASSERT("ktimer: cancel returned after the callback finished",
                        __atomic_load_n(&slow_finished, __ATOMIC_SEQ_CST));
            kthread_stop(k);
            kthread_join(k);
        }
    }

    // Task sleeps and wait-queue timeouts ride the timers: never shorter than asked, and over
    // within about a millisecond of it rather than at the next tick.
    {
        struct promptness sleep = {0};
        while (promptness_wants_more(&sleep)) {
            uint64_t start = timer_ticks();
            sched_sleep_ms(1);
            promptness_add(&sleep, timer_ticks() - start, one_ms, 3 * one_ms);
        }
        TEST_ASSERT_EQ("ktimer: a 1 ms task sleep is never shorter", sleep.early, 0);
        TEST_ASSERT("ktimer: a 1 ms task sleep ends within 3 ms", sleep.prompt >= PROMPT_NEED);

        struct wait_queue wq = WAIT_QUEUE_INIT;
        int timed_out = 1;
        struct promptness wait = {0};
        while (timed_out && promptness_wants_more(&wait)) {
            uint64_t start = timer_ticks();
            timed_out = wq_wait_event_timeout(&wq, 0, 2) == -ETIMEDOUT;
            promptness_add(&wait, timer_ticks() - start, 2 * one_ms, 4 * one_ms);
        }
        TEST_ASSERT("ktimer: a 2 ms wait times out, and never sooner",
                    timed_out && wait.early == 0);
        TEST_ASSERT("ktimer: a 2 ms wait timeout ends within 4 ms", wait.prompt >= PROMPT_NEED);
    }

    TEST_SUITE_END("Kernel Timers");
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

    // One pinned thread per online core, all at once: each runs only on its core, even when
    // woken from another one. An offline core is refused.
    {
        struct kthread *pinned[CPU_MAX_CORES] = {NULL};
        int online = 0;
        int created = 0;
        int offline = -1;
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (!core_online(cpu)) {
                offline = cpu;
                continue;
            }
            online++;
            pinned[cpu] = kthread_create(pinned_worker, (void *)(uintptr_t)cpu, cpu);
            created += pinned[cpu] != NULL;
        }

        sched_sleep_ms(30);

        int strays = 0;
        for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
            if (pinned[cpu]) {
                kthread_stop(pinned[cpu]);
                strays += kthread_join(pinned[cpu]);
            }
        }
        TEST_ASSERT_EQ("kthread: a pinned thread started on every online core", created, online);
        TEST_ASSERT_EQ("kthread: pinned threads never left their core", strays, 0);

        if (offline < 0) {
            TEST_SKIP("kthread: every core is online", 1);
        } else {
            TEST_ASSERT("kthread: offline core refused",
                        kthread_create(double_arg, NULL, offline) == NULL);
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

    // A stop is seen however early it lands: before the thread first runs, or while it sleeps.
    {
        struct kthread *k = kthread_create(stop_aware, NULL, KTHREAD_ANY_CPU);
        if (k) {
            kthread_stop(k);
        }
        TEST_ASSERT_EQ("kthread: an early stop is seen", k ? kthread_join(k) : -1, 7);
    }

    TEST_SUITE_END("Kernel Threads");
}
