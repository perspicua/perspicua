/*
 * sched.c - Preemptive, SMP-aware round-robin scheduler for AArch64.
 */

#include "sched/sched.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "arch/irq.h"

#include "core/ipi.h"
#include "core/ktimer.h"
#include "core/lock.h"
#include "core/lockdep.h"
#include "core/percpu.h"
#include "core/signals.h"
#include "core/timer.h"
#include "mm/addr.h"
#include "mm/asid.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "panic.h"
#include "sched/process.h"

_Static_assert(sizeof(struct cpu_context) == 104, "cpu_context size mismatch — update switch.S");

#define TASK_CANARY_PTR(t) ((unsigned long *)((t)->stack + SCHED_STACK_GUARD_PAGES * PAGE_SIZE))

_Static_assert((SCHED_STACK_PAGES & (SCHED_STACK_PAGES - 1)) == 0, "pmm hands out powers of two");

// Sentinels to detect BSS corruption.
static uint64_t s_canary_lo = 0xAAAAAAAAAAAAAAAAULL;
static struct task sched_boot_tasks[CPU_MAX_CORES];
static uint64_t s_canary_hi = 0xBBBBBBBBBBBBBBBBULL;

// A core's ready queue, which other cores steal from.
struct sched_rq {
    spinlock_t lock;
    struct task *head;
    struct task *tail;
};

static DEFINE_PER_CPU(struct sched_rq, sched_rq);
static DEFINE_PER_CPU(struct task *, sched_idle);
static DEFINE_PER_CPU(uint64_t, core_online_ticks);

// Every task, for whoever needs to see them all; tasks join on creation, leave on cleanup.
static struct task *sched_all_head;
static spinlock_t sched_all_lock = SPINLOCK_INIT;

// Per-core state tracking.
static DEFINE_PER_CPU(struct task *, sched_cleanup);
static DEFINE_PER_CPU(struct task *, sched_prev_task);
static DEFINE_PER_CPU(struct sched_stats, core_sched_stats);

// Set before a core looks for work that it may not find, and cleared by whoever sends it some. The
// run queue locks order the two: a waker the search missed finds the flag set.
static DEFINE_PER_CPU(int, sched_wants_work);

// A kick to repeat once this core lets go of the task it switched away from, as kick_code; or 0.
static DEFINE_PER_CPU(int, sched_kick_on_release);

static int kick_code(int queue_cpu, int stealable)
{
    return (queue_cpu << 1 | stealable) + 1;
}

// IRQs masked. Returns 1 if cpu was idle and will now look for work.
static int kick_if_idle(int cpu)
{
    int *wants_work = &per_cpu(sched_wants_work, cpu);
    if (!__atomic_load_n(wants_work, __ATOMIC_RELAXED)
        || !__atomic_exchange_n(wants_work, 0, __ATOMIC_RELAXED)) {
        return 0;
    }

    if (cpu == cpu_id() && irq_in_handler()) {
        sched_current_task()->need_resched = 1;
    } else {
        ipi_send(cpu, IPI_RESCHEDULE);
    }
    return 1;
}

// IRQs masked. The queue's own core is preferred: the others must steal, and only user tasks.
// Returns 1 if some core was idle.
static int kick_for(int queue_cpu, int stealable)
{
    if (kick_if_idle(queue_cpu)) {
        return 1;
    }
    for (int cpu = 0; stealable && cpu < CPU_MAX_CORES; cpu++) {
        if (cpu != queue_cpu && kick_if_idle(cpu)) {
            return 1;
        }
    }
    return 0;
}

// The task a core switched away from stays off every run queue until this runs; IRQs off.
static void release_prev_task(void)
{
    struct task **prev = &this_cpu(sched_prev_task);
    if (*prev) {
        (*prev)->on_core = -1;
        *prev = NULL;

        // Pairs with enqueue_and_kick: a core it kicked too early to take the task is kicked again.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        int *again = &this_cpu(sched_kick_on_release);
        int code = __atomic_load_n(again, __ATOMIC_RELAXED);
        if (code) {
            __atomic_store_n(again, 0, __ATOMIC_RELAXED);
            kick_for((code - 1) >> 1, (code - 1) & 1);
        }
    }
}

void sched_task_start(void)
{
    release_prev_task();
}

// Task ID allocation.
static unsigned long sched_next_id;
static spinlock_t sched_id_lock = SPINLOCK_INIT;

extern void task_wrapper_asm(void);

static void sched_check_bss_canaries(void)
{
    if (s_canary_lo != 0xAAAAAAAAAAAAAAAAULL || s_canary_hi != 0xBBBBBBBBBBBBBBBBULL) {
        pr_err("sched: BSS canary corruption!\n");
        PANIC("sched: memory corruption around boot task structs");
    }
}

static void task_check_stack_canary(const struct task *t)
{
    if (t->stack && *TASK_CANARY_PTR(t) != SCHED_STACK_CANARY) {
        pr_err("sched: stack overflow in task id=%lu pid=%u\n", t->id, (unsigned)t->pid);
        PANIC("sched: stack overflow detected via canary");
    }
}

static unsigned long alloc_task_id(void)
{
    unsigned long flags = spin_lock_irqsave(&sched_id_lock);
    unsigned long id = sched_next_id++;
    spin_unlock_irqrestore(&sched_id_lock, flags);
    return id;
}

void *kstack_alloc(void)
{
    unsigned char *base = (unsigned char *)pmm_alloc_pages_nozero(SCHED_STACK_PAGES);
    if (!base) {
        return NULL;
    }

    for (int i = 0; i < SCHED_STACK_GUARD_PAGES; i++) {
        if (mmu_unmap_page((unsigned long)base + i * PAGE_SIZE) != 0) {
            for (int j = 0; j < i; j++) {
                mmu_map_page((unsigned long)base + j * PAGE_SIZE, V2P(base + j * PAGE_SIZE),
                             MMU_FLAGS_KERNEL_RW);
            }
            pmm_free_pages(base);
            return NULL;
        }
    }
    *(unsigned long *)(base + SCHED_STACK_GUARD_PAGES * PAGE_SIZE) = SCHED_STACK_CANARY;
    return base;
}

void kstack_free(void *stack_base)
{
    if (!stack_base) {
        return;
    }

    if ((unsigned long)stack_base < KERNEL_VMA) {
        PANIC("sched: corrupted kernel stack base in kstack_free");
    }

    // The guard is mapped again for whoever gets the block next.
    for (int i = 0; i < SCHED_STACK_GUARD_PAGES; i++) {
        unsigned long va = (unsigned long)stack_base + i * PAGE_SIZE;
        if (mmu_map_page(va, V2P(va), MMU_FLAGS_KERNEL_RW) != 0) {
            pr_err("sched: guard page remap failed, leaking stack at %p\n", stack_base);
            return;
        }
    }
    pmm_free_pages(stack_base);
}

// task_wrapper_asm calls x19 with x20 as its argument.
static void init_task_stack_context(struct task *t, unsigned char *stack, unsigned long entry,
                                    void *arg)
{
    unsigned long sp = kstack_top(stack) & ~15UL;
    t->stack = stack;
    t->context.sp = sp;
    t->context.lr = (unsigned long)task_wrapper_asm;
    t->context.x19 = entry;
    t->context.x20 = (unsigned long)arg;
}

static void enqueue_and_kick(struct task *t, int woken);

// A BLOCKED task's deadline: the sleep or wait it is in ends, unless a wakeup got there first.
static void sleep_timer_fire(void *arg)
{
    struct task *t = (struct task *)arg;

    enum sched_task_state expected = SCHED_TASK_BLOCKED;
    if (__atomic_compare_exchange_n(&t->state, &expected, SCHED_TASK_READY, 0, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
        enqueue_and_kick(t, 1);
    }
}

// Every task, after it is zeroed.
static void task_init_common(struct task *t)
{
    atomic_set(&t->refs, 1);
    ktimer_init(&t->sleep_timer, sleep_timer_fire, t);
    t->pinned_cpu = SCHED_ANY_CPU;
}

// Once the task is fully set up: a walker may look at it from then on.
static void task_list_add(struct task *t)
{
    unsigned long flags = spin_lock_irqsave(&sched_all_lock);
    t->all_prev = NULL;
    t->all_next = sched_all_head;
    if (sched_all_head) {
        sched_all_head->all_prev = t;
    }
    sched_all_head = t;
    spin_unlock_irqrestore(&sched_all_lock, flags);
}

static void task_list_remove(struct task *t)
{
    unsigned long flags = spin_lock_irqsave(&sched_all_lock);
    if (t->all_prev) {
        t->all_prev->all_next = t->all_next;
    } else if (sched_all_head == t) {
        sched_all_head = t->all_next;
    }
    if (t->all_next) {
        t->all_next->all_prev = t->all_prev;
    }
    t->all_prev = NULL;
    t->all_next = NULL;
    spin_unlock_irqrestore(&sched_all_lock, flags);
}

// The caller has preemption off and must not hold the rq lock. A pinned task goes to its own core
// whatever cpu says. A woken one goes ahead of those that were preempted or are new, behind the
// ones woken before it; the tick sends whoever is running to the back, so none waits forever.
static void rq_enqueue(int cpu, struct task *t, int woken)
{
    if (t->pinned_cpu != SCHED_ANY_CPU) {
        cpu = t->pinned_cpu;
    }

    struct sched_rq *rq = &per_cpu(sched_rq, cpu);
    unsigned long flags = spin_lock_irqsave(&rq->lock);

    t->state = SCHED_TASK_READY;
    t->rq_woken = woken;

    struct task *before = rq->tail;
    if (woken) {
        before = NULL;
        for (struct task *q = rq->head; q && q->rq_woken; q = q->rq_next) {
            before = q;
        }
    }

    struct task **link = before ? &before->rq_next : &rq->head;
    t->rq_next = *link;
    *link = t;
    if (before == rq->tail) {
        rq->tail = t;
    }

    spin_unlock_irqrestore(&rq->lock, flags);
}

// For a task that just became runnable, woken or new. With every core busy, one woken by an
// interrupt preempts what that interrupted; otherwise the waker runs on.
static void enqueue_and_kick(struct task *t, int woken)
{
    unsigned long flags = irq_save();

    // Once queued, t may run elsewhere and be freed, so nothing reads it after that.
    int cpu = t->pinned_cpu != SCHED_ANY_CPU ? t->pinned_cpu : cpu_id();
    int stealable = t->pid != 0;
    int still_on = t->on_core;

    rq_enqueue(cpu, t, woken);

    // No core may take t until the one it is leaving has let go.
    if (still_on != -1) {
        __atomic_store_n(&per_cpu(sched_kick_on_release, still_on), kick_code(cpu, stealable),
                         __ATOMIC_SEQ_CST);
    }
    if (!kick_for(cpu, stealable) && woken && irq_in_handler() && cpu == cpu_id()) {
        sched_current_task()->need_resched = 1;
    }

    irq_restore(flags);
}

// The first task not still on another core, or NULL. The caller has preemption off.
static struct task *rq_dequeue(int cpu, int allow_pid0)
{
    struct sched_rq *rq = &per_cpu(sched_rq, cpu);
    unsigned long flags = spin_lock_irqsave(&rq->lock);
    struct task *prev = NULL;
    struct task *curr = rq->head;

    while (curr) {
        if ((allow_pid0 || curr->pid != 0) && curr->on_core == -1) {
            if (prev) {
                prev->rq_next = curr->rq_next;
            } else {
                rq->head = curr->rq_next;
            }

            if (curr == rq->tail) {
                rq->tail = prev;
            }

            if (!rq->head) {
                rq->tail = NULL;
            }

            curr->rq_next = NULL;
            spin_unlock_irqrestore(&rq->lock, flags);
            return curr;
        }
        prev = curr;
        curr = curr->rq_next;
    }

    spin_unlock_irqrestore(&rq->lock, flags);
    return NULL;
}

// Unarms a task's timed wakeup, if armed; on return its callback is not running.
static void sleep_dequeue(struct task *t)
{
    ktimer_cancel(&t->sleep_timer);
}

// Arms a task's timed wakeup for wake_time (ms); re-arming moves it.
static void sleep_enqueue(struct task *t, unsigned long wake_time)
{
    ktimer_arm(&t->sleep_timer, timer_ms_to_ticks(wake_time));
}

static void idle_entry(void)
{
    for (;;) {
        asm volatile("dsb sy\n wfi"); // work only ever arrives with an interrupt
    }
}

static struct task *create_idle_task(int core_id)
{
    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        PANIC("sched: OOM allocating idle task");
    }
    memset(t, 0, sizeof(*t));
    task_init_common(t);

    unsigned char *stack = kstack_alloc();
    if (!stack) {
        PANIC("sched: OOM allocating idle task stack");
    }

    init_task_stack_context(t, stack, (unsigned long)idle_entry, NULL);
    t->state = SCHED_TASK_READY;
    t->id = 900 + (unsigned long)core_id;
    t->pid = 0;
    t->ttbr0 = mmu_kernel_ttbr0();
    t->on_core = -1;

    task_list_add(t);
    return t;
}

#if defined(CONFIG_LOCKDEP) || defined(CONFIG_TESTS)
static int task_in_run_queue(const struct task *t)
{
    int found = 0;
    unsigned long flags = irq_save();
    for (int cpu = 0; cpu < CPU_MAX_CORES && !found; cpu++) {
        struct sched_rq *rq = &per_cpu(sched_rq, cpu);
        spin_lock(&rq->lock);
        for (struct task *scan = rq->head; scan && !found; scan = scan->rq_next) {
            found = scan == t;
        }
        spin_unlock(&rq->lock);
    }
    irq_restore(flags);
    return found;
}

// Every pointer the scheduler's own reference covers.
static int task_on_any_list(struct task *t)
{
    unsigned long flags = spin_lock_irqsave(&sched_all_lock);
    int linked = t->all_prev || t->all_next || sched_all_head == t;
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        linked |= __atomic_load_n(&per_cpu(sched_prev_task, cpu), __ATOMIC_RELAXED) == t
                  || __atomic_load_n(&per_cpu(sched_cleanup, cpu), __ATOMIC_RELAXED) == t;
    }
    spin_unlock_irqrestore(&sched_all_lock, flags);
    return linked || ktimer_pending(&t->sleep_timer) || task_in_run_queue(t);
}
#endif

struct task *sched_task_get(struct task *t)
{
    if (t) {
        atomic_inc(&t->refs);
    }
    return t;
}

void sched_task_put(struct task *t)
{
    if (!t || !atomic_dec_and_test(&t->refs)) {
        return;
    }

    if (t == sched_current_task()) {
        PANIC("sched: last reference to the running task dropped");
    }
#if defined(CONFIG_LOCKDEP) || defined(CONFIG_TESTS)
    if (task_on_any_list(t)) {
        PANIC("sched: last reference to a task still on a list dropped");
    }
#endif

    kstack_free(t->stack);
    t->stack = NULL;
    process_put(t->process);
    t->process = NULL;

    int is_boot = (t >= &sched_boot_tasks[0] && t < &sched_boot_tasks[CPU_MAX_CORES]);
    if (!is_boot) {
        heap_free(t);
    }
}

static void cleanup_dead_task(void)
{
    struct task *dead = this_cpu(sched_cleanup);
    if (!dead) {
        return;
    }

    if (dead == sched_current_task()) {
        PANIC("sched: attempt to free the active task");
    }

    this_cpu(sched_cleanup) = NULL;

    if ((unsigned long)dead < KERNEL_VMA) {
        PANIC("sched: invalid task pointer in cleanup_dead_task");
    }

    if (dead->stack && (unsigned long)dead->stack < KERNEL_VMA) {
        PANIC("sched: t->stack corrupted before cleanup_dead_task");
    }

    // Last line of defence: a timed wakeup must not outlive the task.
    sleep_dequeue(dead);
    task_list_remove(dead);
    sched_task_put(dead);
}

void sched_enqueue(struct task *t)
{
    if (t && t->stack && (unsigned long)t->stack < KERNEL_VMA) {
        PANIC("sched: corrupted t->stack at enqueue");
    }
    enqueue_and_kick(t, 0);
}

void sched_init(void)
{
    struct task *boot = &sched_boot_tasks[0];
    memset(boot, 0, sizeof(*boot));
    task_init_common(boot);

    boot->state = SCHED_TASK_RUNNING;
    boot->id = alloc_task_id();
    boot->pid = 0;
    boot->stack = NULL; // Uses boot stack
    boot->ttbr0 = mmu_kernel_ttbr0();
    boot->on_core = 0;
    boot->ran_since = timer_ticks();
    this_cpu(core_online_ticks) = boot->ran_since;
    task_list_add(boot);

    asm volatile("msr tpidr_el1, %0" ::"r"(boot));

    this_cpu(sched_idle) = create_idle_task(0);

    pr_info("sched: Initialized with %d cores\n", CPU_MAX_CORES);
}

void sched_secondary_init(void)
{
    int core_id = cpu_id();
    struct task *boot = &sched_boot_tasks[core_id];
    memset(boot, 0, sizeof(*boot));
    task_init_common(boot);

    boot->state = SCHED_TASK_DEAD;
    boot->id = 800 + (unsigned long)core_id;
    boot->pid = 0;
    boot->ttbr0 = mmu_kernel_ttbr0();
    boot->on_core = core_id;
    boot->ran_since = timer_ticks();
    this_cpu(core_online_ticks) = boot->ran_since;
    task_list_add(boot);

    asm volatile("msr tpidr_el1, %0" ::"r"(boot));

    this_cpu(sched_idle) = create_idle_task(core_id);

    enable_interrupts();
    sched_schedule();

    PANIC("sched_secondary_init: sched_schedule() returned unexpectedly");
}

int sched_core_online(int cpu)
{
    if (cpu < 0 || cpu >= CPU_MAX_CORES) {
        return 0;
    }

    unsigned long flags = irq_save();
    int online = per_cpu(sched_idle, cpu) != NULL;
    irq_restore(flags);
    return online;
}

static struct task *create_kernel_task(unsigned long entry, void *arg, int cpu)
{
    // A task pinned to a core that never runs would wait in its queue forever.
    if (cpu != SCHED_ANY_CPU && !sched_core_online(cpu)) {
        return NULL;
    }

    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        return NULL;
    }
    memset(t, 0, sizeof(*t));
    task_init_common(t);

    unsigned char *stack = kstack_alloc();
    if (!stack) {
        heap_free(t);
        return NULL;
    }

    init_task_stack_context(t, stack, entry, arg);
    t->state = SCHED_TASK_READY;
    t->ttbr0 = mmu_kernel_ttbr0();
    t->pid = 0;
    t->id = alloc_task_id();
    t->on_core = -1;
    t->pinned_cpu = cpu;

    task_list_add(t);
    return t;
}

int sched_create_task(void (*entry)(void))
{
    struct task *t = create_kernel_task((unsigned long)entry, NULL, SCHED_ANY_CPU);
    if (!t) {
        return -ENOMEM;
    }

    enqueue_and_kick(t, 0);
    return 0;
}

struct task *sched_create_kernel_task(void (*entry)(void *), void *arg, int cpu)
{
    return create_kernel_task((unsigned long)entry, arg, cpu);
}

struct task *sched_create_user_task(unsigned long forged_sp, unsigned long forged_lr,
                                    uintptr_t kstack_base, struct process *p)
{
    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        return NULL;
    }
    memset(t, 0, sizeof(*t));
    task_init_common(t);

    t->state = SCHED_TASK_READY;
    t->context.sp = forged_sp;
    t->context.lr = forged_lr;
    t->process = process_get(p);
    t->pid = p->pid;
    t->id = alloc_task_id();
    t->on_core = -1;
    t->stack = (unsigned char *)kstack_base;
    t->ttbr0 = p->ttbr0;
    task_list_add(t);

    return t;
}

int sched_task_set_blocked(struct task *t)
{
    if (!t) {
        return 0;
    }
    enum sched_task_state expected = SCHED_TASK_RUNNING;
    return __atomic_compare_exchange_n(&t->state, &expected, SCHED_TASK_BLOCKED, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

int sched_task_set_stopped(struct task *t)
{
    if (!t) {
        return 0;
    }
    enum sched_task_state expected = SCHED_TASK_RUNNING;
    return __atomic_compare_exchange_n(&t->state, &expected, SCHED_TASK_STOPPED, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

int sched_task_is_idle(const struct task *t)
{
    int idle = 0;
    unsigned long flags = irq_save();
    for (int cpu = 0; cpu < CPU_MAX_CORES && !idle; cpu++) {
        idle = t == per_cpu(sched_idle, cpu);
    }
    irq_restore(flags);
    return idle;
}

void sched_for_each_task(void (*fn)(struct task *t, void *arg), void *arg)
{
    unsigned long flags = spin_lock_irqsave(&sched_all_lock);
    for (struct task *t = sched_all_head; t; t = t->all_next) {
        fn(t, arg);
    }
    spin_unlock_irqrestore(&sched_all_lock, flags);
}

void sched_timeout_arm(struct task *t, unsigned long deadline)
{
    sleep_enqueue(t, deadline);
}

void sched_timeout_cancel(struct task *t)
{
    sleep_dequeue(t);
}

void sched_exit_current(void)
{
    lockdep_assert_no_sleep_locks("task exit");

    struct task *self = sched_current_task();
    if (!self) {
        for (;;) {
            sched_schedule();
        }
    }

    for (;;) {
        enum sched_task_state expected = SCHED_TASK_RUNNING;
        if (__atomic_compare_exchange_n(&self->state, &expected, SCHED_TASK_DEAD, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            break;
        }
        if (expected != SCHED_TASK_READY) {
            PANIC("sched_exit_current: illegal task state at exit");
        }
        sched_schedule();
    }

    for (;;) {
        sched_schedule();
    }
}

unsigned long sched_deadline(unsigned long ms)
{
    if (ms > SCHED_SLEEP_MAX_MS) {
        ms = SCHED_SLEEP_MAX_MS;
    }

    // The current millisecond has partly passed, so counting from it would end the wait early.
    unsigned long round_up = ms > 0 ? 1 : 0;

    return timer_get_system_time() + ms + round_up;
}

void sched_sleep_ms(unsigned long ms)
{
    unsigned long deadline = sched_deadline(ms);

    // Any unblock, a signal's included, wakes the task early: only the deadline ends the sleep.
    do {
        unsigned long flags = irq_save();
        struct task *curr = sched_current_task();

        if (!curr || curr == this_cpu(sched_idle)) {
            irq_restore(flags);
            return;
        }

        while (!sched_task_set_blocked(curr)) {
            sched_schedule();
        }
        sleep_enqueue(curr, deadline);

        sched_schedule();
        irq_restore(flags);

        // An unblock that lands before sleep_enqueue leaves the entry linked.
        sleep_dequeue(curr);
    } while ((long)(timer_get_system_time() - deadline) < 0);
}

void sched_sleep_until_interruptible(unsigned long deadline)
{
    unsigned long flags = irq_save();
    struct task *curr = sched_current_task();

    if (!curr || curr == this_cpu(sched_idle)) {
        irq_restore(flags);
        return;
    }

    // Published before the check, as in sigsuspend: a sender sets the pending bit, then reads it.
    sched_task_set_blocked(curr);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (signal_pending(process_current())) {
        enum sched_task_state expected = SCHED_TASK_BLOCKED;
        __atomic_compare_exchange_n(&curr->state, &expected, SCHED_TASK_RUNNING, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        irq_restore(flags);
        return;
    }

    sleep_enqueue(curr, deadline);
    sched_schedule();
    irq_restore(flags);

    // A wakeup before the deadline leaves the entry linked.
    sleep_dequeue(curr);
}

void sched_unblock(struct task *t)
{
    if (!t) {
        return;
    }

    if (__atomic_load_n(&t->state, __ATOMIC_SEQ_CST) == SCHED_TASK_READY) {
        return;
    }

    enum sched_task_state expected = SCHED_TASK_BLOCKED;
    if (__atomic_compare_exchange_n(&t->state, &expected, SCHED_TASK_READY, 0, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
        // Left armed, the deadline would ready the task again in some later, unrelated block.
        sleep_dequeue(t);
        enqueue_and_kick(t, 1);
    }
}

void sched_continue(struct task *t)
{
    if (!t) {
        return;
    }

    if (__atomic_load_n(&t->state, __ATOMIC_SEQ_CST) == SCHED_TASK_READY) {
        return;
    }

    enum sched_task_state expected = SCHED_TASK_STOPPED;
    if (__atomic_compare_exchange_n(&t->state, &expected, SCHED_TASK_READY, 0, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
        sleep_dequeue(t);
        enqueue_and_kick(t, 1);
    }
}

struct task *sched_current_task(void)
{
    struct task *t;
    asm volatile("mrs %0, tpidr_el1" : "=r"(t));
    return t;
}

#ifdef CONFIG_TESTS
int sched_test_in_sleep_queue(const struct task *t)
{
    return ktimer_pending(&t->sleep_timer);
}

int sched_test_in_run_queue(const struct task *t)
{
    return t && task_in_run_queue(t);
}

int sched_test_task_linked(struct task *t)
{
    return task_on_any_list(t);
}
#endif

// Under the table lock: exit clears user_pgd while the task runs; a dead process gets the kernel's.
static unsigned long task_ttbr0_for(struct process *p)
{
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    unsigned long ttbr0;

    if (p->state == PROCESS_STATE_RUNNING && p->user_pgd) {
        asid_get_active(&p->asid, &p->asid_generation);
        ttbr0 = V2P(p->user_pgd) | asid_ttbr_field(p->asid);
    } else {
        ttbr0 = mmu_kernel_ttbr0();
    }

    spin_unlock_irqrestore(&process_table_lock, flags);
    return ttbr0;
}

#ifdef CONFIG_TESTS
unsigned long sched_test_task_ttbr0_for(uint32_t pid)
{
    return task_ttbr0_for(process_find(pid));
}

int sched_test_prev_pending(void)
{
    unsigned long flags = irq_save();
    int pending = this_cpu(sched_prev_task) != NULL;
    irq_restore(flags);
    return pending;
}
#endif

// Banks prev's slice or starts next's; acct_seq is odd while the pair is inconsistent.
static void account_switch(struct task *t, uint64_t now, int starting)
{
    __atomic_store_n(&t->acct_seq, t->acct_seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    if (starting) {
        t->ran_since = now;
    } else {
        t->run_ticks += now - t->ran_since;
        t->ran_since = 0;
    }
    __atomic_store_n(&t->acct_seq, t->acct_seq + 1, __ATOMIC_RELEASE);
}

uint64_t sched_task_cpu_ticks(struct task *t)
{
    for (;;) {
        unsigned int seq = __atomic_load_n(&t->acct_seq, __ATOMIC_ACQUIRE);
        if (seq & 1) {
            continue;
        }
        uint64_t ticks = t->run_ticks;
        uint64_t since = t->ran_since;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&t->acct_seq, __ATOMIC_RELAXED) != seq) {
            continue;
        }
        uint64_t now = timer_ticks();
        return since && now > since ? ticks + (now - since) : ticks;
    }
}

int sched_core_cpu_ticks(int cpu, uint64_t *busy, uint64_t *idle)
{
    if (cpu < 0 || cpu >= CPU_MAX_CORES) {
        return -1;
    }

    unsigned long flags = irq_save();
    struct task *idle_task = per_cpu(sched_idle, cpu);
    uint64_t online = per_cpu(core_online_ticks, cpu);
    irq_restore(flags);
    if (!idle_task) {
        return -1;
    }

    uint64_t elapsed = timer_ticks() - online;
    *idle = sched_task_cpu_ticks(idle_task);
    *busy = elapsed > *idle ? elapsed - *idle : 0;
    return 0;
}

struct sched_stats sched_core_stats(int cpu)
{
    unsigned long flags = irq_save();
    struct sched_stats stats = per_cpu(core_sched_stats, cpu);
    irq_restore(flags);
    return stats;
}

void sched_schedule(void)
{
    lockdep_assert_preemptible("sched_schedule");

    unsigned long flags = irq_save();
    int cpu = cpu_id();

    release_prev_task();

    cleanup_dead_task();
    sched_check_bss_canaries();

    struct task *prev = sched_current_task();
    if (!prev) {
        irq_restore(flags);
        return;
    }

    task_check_stack_canary(prev);

    prev->need_resched = 0;

    struct task *idle = this_cpu(sched_idle);
    int still_runnable = 0;
    switch (prev->state) {
        case SCHED_TASK_RUNNING:
            still_runnable = prev != idle;
            break;
        case SCHED_TASK_BLOCKED:
        case SCHED_TASK_STOPPED:
        case SCHED_TASK_READY:
            break;
        case SCHED_TASK_DEAD:
            if (this_cpu(sched_cleanup)) {
                PANIC("sched: double-dead task on same core");
            }
            this_cpu(sched_cleanup) = prev;
            break;
    }

    if (!still_runnable) {
        __atomic_store_n(&this_cpu(sched_wants_work), 1, __ATOMIC_RELAXED);
    }

    struct task *next = rq_dequeue(cpu, 1);
    if (!next) {
        for (int i = 1; i < CPU_MAX_CORES; i++) {
            int victim = (cpu + i) % CPU_MAX_CORES;
            next = rq_dequeue(victim, 0);
            if (next) {
                break;
            }
        }
    }

    // Queued only once something else wins the core, or a lone task would idle out the tick.
    if (still_runnable) {
        if (next) {
            rq_enqueue(cpu, prev, 0);
        } else {
            next = prev;
        }
    }

    if (!next) {
        next = idle;
    } else {
        __atomic_store_n(&this_cpu(sched_wants_work), 0, __ATOMIC_RELAXED);
    }

    next->on_core = cpu;
    next->state = SCHED_TASK_RUNNING;

    asm volatile("msr tpidr_el1, %0" ::"r"(next));

    if (next->process) {
        next->ttbr0 = task_ttbr0_for(next->process);
    }

    asm volatile("msr ttbr0_el1, %0" ::"r"(next->ttbr0));
    asm volatile("dsb sy");
    asm volatile("isb");

    if (prev != next) {
        uint64_t now = timer_ticks();
        account_switch(prev, now, 0);
        account_switch(next, now, 1);

        struct sched_stats *stats = &this_cpu(core_sched_stats);
        stats->context_switches++;
        if (next == idle) {
            stats->idle_count++;
        }

        if (next->context.lr == 0 || next->context.sp == 0) {
            PANIC("sched: corrupt task context");
        }

        this_cpu(sched_prev_task) = prev;
        switch_context(&prev->context, &next->context);

        // Resumed, possibly on another core: cpu, idle and stats are stale.
        release_prev_task();
    }

    irq_restore(flags);
}

void sched_return_to_user(void)
{
    // A forked or exec'd task's first run comes here, not back through sched_schedule.
    release_prev_task();

    struct task *t = sched_current_task();

    if (!t) {
        return;
    }

    if (t->preempt_count != 0) {
        PANIC("sched: returning to user mode holding a spinlock");
    }

    while (t->need_resched) {
        sched_schedule();
    }
}
