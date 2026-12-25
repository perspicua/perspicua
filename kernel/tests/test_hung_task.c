/*
 * test_hung_task.c - The hung-task detector: what it reports, what it leaves alone, stalled cores.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/klog.h"
#include "core/mutex.h"
#include "core/timer.h"
#include "driver/watchdog.h"
#include "sched/hung_task.h"
#include "sched/kthread.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "sched/wait.h"

// Low enough that the suite stays quick, high enough that a busy QEMU host does not trip it.
#define TEST_THRESHOLD_MS 200

// Runs checks for up to limit_ms, so the result does not depend on the detector thread's
// timing; returns once the report count has grown past before.
static void check_until_reported(unsigned long before, unsigned long limit_ms)
{
    for (unsigned long waited = 0; waited < limit_ms; waited += 50) {
        hung_task_check(timer_get_system_time());
        if (hung_task_reports() > before) {
            return;
        }
        sched_sleep_ms(50);
    }
}

// How many log lines written since pos contain both texts.
static int logged(uint64_t pos, const char *a, const char *b)
{
    static char line[KLOG_LINE_MAX + 1];
    static char payload[KLOG_PAYLOAD_MAX];
    struct klog_record rec;
    uint64_t next;
    int found = 0;
    for (; klog_read(&pos, &next, &rec, payload, sizeof(payload)); pos = next) {
        line[klog_format(&rec, payload, line)] = '\0';
        found += strstr(line, a) && strstr(line, b);
    }
    return found;
}

static struct kmutex held_mutex = KMUTEX_INIT;
static struct task *volatile waiter_task;
static volatile int waiter_done;

static int wait_on_mutex(void *arg)
{
    (void)arg;
    waiter_task = sched_current_task();
    kmutex_lock(&held_mutex);
    kmutex_unlock(&held_mutex);
    waiter_done = 1;
    return 0;
}

static struct wait_queue quiet_wq = WAIT_QUEUE_INIT;
static volatile int quiet_release;

static int wait_interruptibly(void *arg)
{
    (void)arg;
    waiter_task = sched_current_task();
    wq_wait_event_interruptible(&quiet_wq, quiet_release);
    waiter_done = 1;
    return 0;
}

static int wait_with_timeout(void *arg)
{
    (void)arg;
    waiter_task = sched_current_task();
    wq_wait_event_timeout(&quiet_wq, quiet_release, 5000);
    waiter_done = 1;
    return 0;
}

// Runs fn as a waiter, lets it sit blocked past the threshold while checks run, and returns
// whether the detector left it alone. The waiter is released and joined before returning.
static int quiet_wait_left_alone(int (*fn)(void *))
{
    waiter_task = NULL;
    waiter_done = 0;
    quiet_release = 0;

    struct kthread *k = kthread_create(fn, NULL, KTHREAD_ANY_CPU);
    if (!k) {
        return 0;
    }
    WAIT_UNTIL(task_blocked(waiter_task));

    for (int i = 0; i < 6; i++) {
        sched_sleep_ms(TEST_THRESHOLD_MS / 2);
        hung_task_check(timer_get_system_time());
    }
    int left_alone = task_blocked(waiter_task) && !waiter_task->hung_reported
                     && waiter_task->uninterruptible_since == 0;

    quiet_release = 1;
    wq_wake_all(&quiet_wq);
    kthread_join(k);
    return left_alone && waiter_done;
}

static volatile int stall_started;

// Takes no interrupt, and so no tick, for three thresholds.
static int stall_this_core(void *arg)
{
    (void)arg;
    unsigned long flags = irq_save();
    stall_started = 1;
    uint64_t end = timer_ticks() + timer_ms_to_ticks(3 * TEST_THRESHOLD_MS);
    while (timer_ticks() < end) {}
    irq_restore(flags);
    return 0;
}

static int core_other_than_mine(void)
{
    unsigned long flags = irq_save();
    int mine = cpu_id();
    irq_restore(flags);

    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        if (cpu != mine && sched_core_online(cpu)) {
            return cpu;
        }
    }
    return -1;
}

void test_hung_task(void)
{
    TEST_SUITE_BEGIN("Hung Task");
    unsigned long saved_threshold = hung_task_set_threshold_ms(TEST_THRESHOLD_MS);

    // A task stuck on a mutex past the threshold is reported, once.
    {
        waiter_task = NULL;
        waiter_done = 0;
        kmutex_lock(&held_mutex);
        struct kthread *k = kthread_create(wait_on_mutex, NULL, KTHREAD_ANY_CPU);
        WAIT_UNTIL(task_blocked(waiter_task));
        TEST_ASSERT("hung: a mutex wait is marked uninterruptible",
                    waiter_task && waiter_task->uninterruptible_since != 0);

        uint64_t mark = klog_seek(~0UL);
        unsigned long before = hung_task_reports();
        check_until_reported(before, 10 * TEST_THRESHOLD_MS);
        char who[32];
        snprintf(who, sizeof(who), "kernel task %lu ", waiter_task ? waiter_task->id : 0);
        TEST_ASSERT_EQ("hung: the log names it once", logged(mark, who, "uninterruptible wait"), 1);
        TEST_ASSERT("hung: with a backtrace", logged(mark, "wait_on_mutex", "+0x") > 0);
        TEST_ASSERT("hung: a task stuck on a mutex is reported", hung_task_reports() > before);
        TEST_ASSERT("hung: the stuck task is the one marked reported",
                    waiter_task && waiter_task->hung_reported);

        // Still the same wait, and still marked, so no later check reports it again. Looks at
        // the waiter only: the report count also counts any other task that blocks meanwhile.
        unsigned long since = waiter_task ? waiter_task->uninterruptible_since : 0;
        sched_sleep_ms(2 * TEST_THRESHOLD_MS);
        hung_task_check(timer_get_system_time());
        TEST_ASSERT("hung: a stuck task is reported once per wait",
                    waiter_task && waiter_task->hung_reported
                        && waiter_task->uninterruptible_since == since);

        kmutex_unlock(&held_mutex);
        if (k) {
            kthread_join(k);
        }
        TEST_ASSERT("hung: the waiter finished once the mutex was free", waiter_done);
    }

    TEST_ASSERT("hung: an interruptible wait is never reported",
                quiet_wait_left_alone(wait_interruptibly));
    TEST_ASSERT("hung: a timed wait is never reported", quiet_wait_left_alone(wait_with_timeout));

    // A core that takes no tick past the threshold is reported.
    {
        int other = core_other_than_mine();
        struct kthread *k = NULL;
        if (other >= 0) {
            stall_started = 0;
            k = kthread_create(stall_this_core, NULL, other);
        }
        if (!k) {
            TEST_SKIP("hung: no second core to stall", 1);
        } else {
            WAIT_UNTIL(stall_started);
            uint64_t mark = klog_seek(~0UL);
            unsigned long before = hung_task_reports();
            check_until_reported(before, 3 * TEST_THRESHOLD_MS);
            char who[32];
            snprintf(who, sizeof(who), "cpu%d ", other);
            TEST_ASSERT_EQ("hung: the log names the core", logged(mark, who, "no timer tick"), 1);
            TEST_ASSERT("hung: a core without ticks is reported", hung_task_reports() > before);
            unsigned long pets = watchdog_test_pets();
            hung_task_pass();
            TEST_ASSERT_EQ("hung: a stalled core keeps the watchdog from being petted",
                           watchdog_test_pets(), pets);
        }
        // Restored before the join and before the suite ends: the detector thread starts
        // after the boot-time suites and must not inherit the lowered threshold.
        hung_task_set_threshold_ms(saved_threshold);
        if (k) {
            kthread_join(k);
        }

        // One pass may still see the old silence, before the core's next tick.
        unsigned long pets = watchdog_test_pets();
        for (int i = 0; i < 20 && watchdog_test_pets() == pets; i++) {
            sched_sleep_ms(50);
            hung_task_pass();
        }
        TEST_ASSERT("hung: with every core ticking it is petted", watchdog_test_pets() > pets);
    }

    // A report names a process only through its own task, not a pid slot reused since.
    {
        static struct task fake;
        char name[64];
        int pid = process_test_claim_slot();
        TEST_ASSERT("setup: a process slot", pid > 0);
        if (pid > 0) {
            fake.pid = (uint32_t)pid;
            strcpy(process_find((uint32_t)pid)->name, "probe");
            TEST_ASSERT("hung: a pid whose process has another task is not named",
                        !hung_task_test_process_name(&fake, name, sizeof(name)));
            process_find((uint32_t)pid)->main_task = &fake;
            TEST_ASSERT("hung: the process's own task is named after it",
                        hung_task_test_process_name(&fake, name, sizeof(name))
                            && strcmp(name, "probe") == 0);
            process_find((uint32_t)pid)->main_task = NULL;
            process_test_release_slot((uint32_t)pid);
        }
    }

    TEST_SUITE_END("Hung Task");
}
