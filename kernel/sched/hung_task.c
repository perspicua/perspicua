/*
 * hung_task.c - The hung-task and stalled-core detector.
 *
 * A task is stuck once it has spent the threshold in an uninterruptible wait with no
 * timeout (see wq_uninterruptible_begin); a core is stalled once its tick count has not
 * moved for as long. The hardware watchdog is petted only while no core is stalled, and so
 * also covers a stall of the detector's own core.
 */

#include "sched/hung_task.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "core/lock.h"
#include "core/timer.h"
#include "debug/backtrace.h"
#include "driver/watchdog.h"
#include "sched/kthread.h"
#include "sched/process.h"
#include "sched/sched.h"

#define HUNG_TASK_BACKTRACE_FRAMES 12

// Reports print with IRQs masked and the task list locked, so a pile-up of stuck tasks gets
// a line each but only the first few backtraces.
#define HUNG_TASK_BACKTRACES_PER_CHECK 2

// How long the watchdog goes without a pet, which every pass gives it, before it resets the board.
#define HUNG_TASK_WATCHDOG_TIMEOUT_S 10

static unsigned long hung_threshold_ms = HUNG_TASK_THRESHOLD_MS;
static unsigned long hung_report_count;

// One check runs at a time: the thread's and a test's would otherwise share the core state.
static spinlock_t hung_check_lock = SPINLOCK_INIT;

// Per core: the tick count last seen, when it last moved (ms), and whether the current
// silence has been reported.
static uint64_t core_last_ticks[CPU_MAX_CORES];
static unsigned long core_last_moved[CPU_MAX_CORES];
static int core_stall_reported[CPU_MAX_CORES];

// backtrace_print wants a void printf; printk returns a count.
static void hung_print(const char *fmt, ...)
{
    char line[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    printk("%s", line);
}

// Time from mark to now. A mark set after now was sampled, by a check that waited for the
// lock, counts as no time rather than wrapping to a huge one.
static unsigned long ms_since(unsigned long mark, unsigned long now)
{
    return now > mark ? now - mark : 0;
}

struct check_state {
    unsigned long now;
    int reported;
    int backtraces_left;
    int backtraces_skipped;
};

// Copied under the table lock, since the task may wake, exit and be reaped once checked.
static int task_process_name(const struct task *t, char *out, size_t len)
{
    int found = 0;
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = t->pid ? process_find(t->pid) : NULL;
    if (p && p->main_task == t) {
        strncpy(out, p->name, len - 1);
        out[len - 1] = '\0';
        found = 1;
    }
    spin_unlock_irqrestore(&process_table_lock, flags);
    return found;
}

#ifdef CONFIG_TESTS
int hung_task_test_process_name(const struct task *t, char *out, size_t len)
{
    return task_process_name(t, out, len);
}
#endif

// The task was BLOCKED when checked, but may wake while its stack is walked: the walk stays
// inside that stack, so the worst case is a garbled backtrace.
static void report_stuck_task(struct task *t, unsigned long stuck_ms, struct check_state *state)
{
    char name[sizeof(((struct process *)0)->name)];
    if (task_process_name(t, name, sizeof(name))) {
        pr_warn("hung_task: pid %u (%s) stuck for %lu ms in an uninterruptible wait\n",
                (unsigned)t->pid, name, stuck_ms);
    } else {
        pr_warn("hung_task: kernel task %lu stuck for %lu ms in an uninterruptible wait\n", t->id,
                stuck_ms);
    }
    if (state->backtraces_left > 0) {
        state->backtraces_left--;
        backtrace_print_task(t, HUNG_TASK_BACKTRACE_FRAMES, hung_print);
    } else {
        state->backtraces_skipped++;
    }
}

static void check_task(struct task *t, void *arg)
{
    struct check_state *state = (struct check_state *)arg;

    unsigned long since = __atomic_load_n(&t->uninterruptible_since, __ATOMIC_ACQUIRE);
    if (since == 0 || t->hung_reported) {
        return;
    }
    // Woken but not yet back from the wait: it is about to clear the mark.
    if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != SCHED_TASK_BLOCKED) {
        return;
    }
    unsigned long stuck_ms = ms_since(since, state->now);
    if (stuck_ms < hung_threshold_ms) {
        return;
    }

    t->hung_reported = 1;
    report_stuck_task(t, stuck_ms, state);
    state->reported++;
}

static void check_core(int cpu, struct check_state *state)
{
    uint64_t ticks = timer_core_ticks(cpu);

    if (ticks != core_last_ticks[cpu] || core_last_moved[cpu] == 0) {
        core_last_ticks[cpu] = ticks;
        core_last_moved[cpu] = state->now;
        core_stall_reported[cpu] = 0;
        return;
    }

    unsigned long silent_ms = ms_since(core_last_moved[cpu], state->now);
    if (core_stall_reported[cpu] || silent_ms < hung_threshold_ms) {
        return;
    }

    core_stall_reported[cpu] = 1;
    pr_warn("hung_task: cpu%d has taken no timer tick for %lu ms\n", cpu, silent_ms);
    state->reported++;
}

int hung_task_check(unsigned long now)
{
    struct check_state state = {
        .now = now,
        .reported = 0,
        .backtraces_left = HUNG_TASK_BACKTRACES_PER_CHECK,
        .backtraces_skipped = 0,
    };

    unsigned long flags = spin_lock_irqsave(&hung_check_lock);

    sched_for_each_task(check_task, &state);
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        if (sched_core_online(cpu)) {
            check_core(cpu, &state);
        }
    }
    hung_report_count += (unsigned long)state.reported;
    if (state.backtraces_skipped > 0) {
        pr_warn("hung_task: %d of those stuck tasks shown without a backtrace\n",
                state.backtraces_skipped);
    }

    spin_unlock_irqrestore(&hung_check_lock, flags);
    return state.reported;
}

unsigned long hung_task_set_threshold_ms(unsigned long ms)
{
    return __atomic_exchange_n(&hung_threshold_ms, ms, __ATOMIC_SEQ_CST);
}

unsigned long hung_task_reports(void)
{
    unsigned long flags = spin_lock_irqsave(&hung_check_lock);
    unsigned long count = hung_report_count;
    spin_unlock_irqrestore(&hung_check_lock, flags);
    return count;
}

static int any_core_stalled(void)
{
    int stalled = 0;
    unsigned long flags = spin_lock_irqsave(&hung_check_lock);
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        stalled |= sched_core_online(cpu) && core_stall_reported[cpu];
    }
    spin_unlock_irqrestore(&hung_check_lock, flags);
    return stalled;
}

void hung_task_pass(void)
{
    hung_task_check(timer_get_system_time());
    if (!any_core_stalled()) {
        watchdog_pet();
    }
}

static int hung_task_thread(void *arg)
{
    (void)arg;
    while (!kthread_should_stop()) {
        hung_task_pass();
        kthread_sleep_ms(HUNG_TASK_CHECK_MS);
    }
    return 0;
}

void hung_task_init(void)
{
    if (!kthread_create(hung_task_thread, NULL, KTHREAD_ANY_CPU)) {
        pr_err("hung_task: cannot start the detector\n");
        return;
    }
    pr_info("hung_task: reporting waits and tick silences over %lu ms\n", hung_threshold_ms);

    if (watchdog_enabled()) {
        watchdog_start(HUNG_TASK_WATCHDOG_TIMEOUT_S);
        pr_info("hung_task: watchdog armed, %d s without a check resets the board\n",
                HUNG_TASK_WATCHDOG_TIMEOUT_S);
    }
}
