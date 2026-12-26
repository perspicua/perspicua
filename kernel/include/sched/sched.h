/*
 * sched.h - Public API for the kernel task scheduler.
 */

#ifndef PERSPICUA_SCHED_SCHED_H
#define PERSPICUA_SCHED_SCHED_H

#include <stdint.h>

#include "arch/cpu.h"

#include "core/ktimer.h"
#include "core/lock.h"
#include "mm/pmm.h"

// Peak use measured ~11 KB, an IRQ inside a filesystem syscall; the total is a power of two.
#define SCHED_STACK_CANARY       0xDEADC0DEDEADC0DEULL
#define SCHED_STACK_GUARD_PAGES  1
#define SCHED_STACK_USABLE_PAGES 15
#define SCHED_STACK_PAGES        (SCHED_STACK_USABLE_PAGES + SCHED_STACK_GUARD_PAGES)
#define SCHED_TASK_STACK_SIZE    (SCHED_STACK_USABLE_PAGES * PAGE_SIZE)

// A stack base is what the allocator returned, guard page first; every holder stores that base.
void *kstack_alloc(void);
void kstack_free(void *stack_base);

// Highest address a task's kernel stack can grow to, given its base.
static inline uintptr_t kstack_top(const void *stack_base)
{
    return (uintptr_t)stack_base + SCHED_STACK_GUARD_PAGES * PAGE_SIZE + SCHED_TASK_STACK_SIZE;
}

// Whether addr falls inside the stack's unmapped guard page.
static inline int kstack_guard_contains(const void *stack_base, uintptr_t addr)
{
    if (!stack_base) {
        return 0;
    }
    uintptr_t base = (uintptr_t)stack_base;
    uintptr_t guard_end = base + (uintptr_t)(SCHED_STACK_GUARD_PAGES * PAGE_SIZE);
    return (addr >= base && addr < guard_end) ? 1 : 0;
}

enum sched_task_state {
    SCHED_TASK_RUNNING,
    SCHED_TASK_READY,
    SCHED_TASK_BLOCKED,
    SCHED_TASK_STOPPED,
    SCHED_TASK_DEAD
};

// Saved processor state for context switching (AArch64 callee-saved).
struct cpu_context {
    unsigned long x19;
    unsigned long x20;
    unsigned long x21;
    unsigned long x22;
    unsigned long x23;
    unsigned long x24;
    unsigned long x25;
    unsigned long x26;
    unsigned long x27;
    unsigned long x28;
    unsigned long fp;
    unsigned long lr;
    unsigned long sp;
};

#ifdef CONFIG_LOCKDEP
    #define LOCKDEP_TASK_HELD 8
#endif

#define SCHED_ANY_CPU (-1)

struct kthread;
struct process;

/*
 * The scheduler holds one reference from a task's creation until it has died and left its core.
 * That one covers every pointer the scheduler keeps itself: the run queues, the cores' current,
 * previous and dead tasks, the armed sleep_timer, and the list of all tasks. Whoever else stores a
 * pointer to a task takes its own, and the last put frees the stack and the task.
 */
struct task {
    atomic_t refs;
    struct cpu_context context;
    unsigned long ttbr0;
    enum sched_task_state state;
    unsigned long id;
    uint32_t pid;
    unsigned char *stack;
    struct task *rq_next;
    int rq_woken; // queued by a wakeup, not by its creation or a preemption
    // Readies a BLOCKED task at its sleep or wait deadline.
    struct ktimer sleep_timer;
    int skip_signals;
    volatile int on_core;
    // The only core whose run queue takes the task, or SCHED_ANY_CPU.
    int pinned_cpu;
    // The kernel-thread handle the task runs for, or NULL.
    struct kthread *kthread;
    // The process the task runs in, with a reference; NULL for a kernel task.
    struct process *process;
    // Links every task, from creation until cleanup frees it; see sched_for_each_task.
    struct task *all_prev;
    struct task *all_next;

    // When an uninterruptible wait with no timeout began (ms); 0 outside one. The hung-task
    // detector reads it, and sets hung_reported so a stuck task is reported once per wait.
    unsigned long uninterruptible_since;
    int hung_reported;

    int in_syscall;
    uint64_t syscall_arg0;

    // Deadline a rewound nanosleep resumes; 0 when there is none.
    unsigned long sleep_resume_at;

    // CPU time in ticks, banked at each switch-out; acct_seq is odd while a switch updates it.
    uint64_t run_ticks;
    uint64_t ran_since;
    unsigned int acct_seq;

    // Spinlocks held by this task; non-zero disables preemption.
    int preempt_count;
    int need_resched;

#ifdef CONFIG_LOCKDEP
    const void *lockdep_held[LOCKDEP_TASK_HELD];
    int lockdep_depth;
#endif
};

struct sched_stats {
    uint64_t context_switches;
    uint64_t idle_count;
};

// Puts t on the calling core's run queue, or on the one it is pinned to, and wakes an idle core
// that can run it. The caller may be preemptible.
void sched_enqueue(struct task *t);
void sched_init(void);
void sched_secondary_init(void);
int sched_create_task(void (*entry)(void));
// A kernel task that will run entry(arg), kept on cpu unless that is SCHED_ANY_CPU. Not yet
// queued, so the caller can finish setting it up before sched_enqueue; NULL if cpu is not an
// online core or memory is short.
struct task *sched_create_kernel_task(void (*entry)(void *), void *arg, int cpu);
struct task *sched_create_user_task(unsigned long forged_sp, unsigned long forged_lr,
                                    uintptr_t kstack_base, struct process *p);

// Both take NULL, which is what runs before the scheduler is up.
struct task *sched_task_get(struct task *t);
void sched_task_put(struct task *t);
// Longer sleeps are cut to this, so ms deadlines stay within their signed compares.
#define SCHED_SLEEP_MAX_MS (0x7FFFFFFFFFFFFFFFUL / 4)

// The system time (ms) by which at least ms will have passed, ms capped at SCHED_SLEEP_MAX_MS.
unsigned long sched_deadline(unsigned long ms);

void sched_sleep_ms(unsigned long ms);
// Until deadline, from sched_deadline, or an earlier signal or wakeup.
void sched_sleep_until_interruptible(unsigned long deadline);
void sched_schedule(void);
void sched_unblock(struct task *t);
void sched_continue(struct task *t);
int sched_task_set_blocked(struct task *t);
int sched_task_set_stopped(struct task *t);
int sched_task_is_idle(const struct task *t);

// Calls fn on every task, with the task list locked and IRQs masked: fn must not sleep, and
// must not create a task or take a scheduler lock.
void sched_for_each_task(void (*fn)(struct task *t, void *arg), void *arg);

// True once cpu has its idle task; false for a number no core has.
int sched_core_online(int cpu);

// Wakes a BLOCKED task at deadline (ms) unless something wakes it first. Armed on this core.
void sched_timeout_arm(struct task *t, unsigned long deadline);
void sched_timeout_cancel(struct task *t);
void sched_exit_current(void) __attribute__((noreturn));
struct task *sched_current_task(void);

// CPU time t has used, in timer ticks, including a slice it is running right now.
uint64_t sched_task_cpu_ticks(struct task *t);
// Busy and idle ticks of a core since it came online; -1 if it never did.
int sched_core_cpu_ticks(int cpu, uint64_t *busy, uint64_t *idle);
struct sched_stats sched_core_stats(int cpu);
void sched_return_to_user(void);
// task_wrapper_asm runs this first, as a task's first run never returns into sched_schedule.
void sched_task_start(void);

extern void switch_context(struct cpu_context *prev, struct cpu_context *next);

#ifdef CONFIG_TESTS
// True while a task's timed wakeup is armed.
int sched_test_in_sleep_queue(const struct task *t);

// True while a task is linked in any CPU run queue.
int sched_test_in_run_queue(const struct task *t);

// Whether any list or per-core pointer of the scheduler's still names a task.
int sched_test_task_linked(struct task *t);

// TTBR0 the scheduler would install for a process.
unsigned long sched_test_task_ttbr0_for(uint32_t pid);

// True while this core still holds the task it last switched away from off the run queues.
int sched_test_prev_pending(void);
#endif

#endif // PERSPICUA_SCHED_SCHED_H
