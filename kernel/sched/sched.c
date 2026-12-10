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

// Global sleep queue (ordered by wake_time).
static struct task *sched_sleep_head;
static spinlock_t sched_sleep_lock = SPINLOCK_INIT;

// Per-core state tracking.
static DEFINE_PER_CPU(struct task *, sched_cleanup);
static DEFINE_PER_CPU(struct task *, sched_prev_task);
static DEFINE_PER_CPU(struct sched_stats, core_sched_stats);

// The task a core switched away from stays off every run queue until this runs; IRQs off.
static void release_prev_task(void)
{
    struct task **prev = &this_cpu(sched_prev_task);
    if (*prev) {
        (*prev)->on_core = -1;
        *prev = NULL;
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
    unsigned char *base = (unsigned char *)pmm_alloc_pages(SCHED_STACK_PAGES);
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

    // The guard is mapped again so the PMM can zero the whole block.
    for (int i = 0; i < SCHED_STACK_GUARD_PAGES; i++) {
        unsigned long va = (unsigned long)stack_base + i * PAGE_SIZE;
        if (mmu_map_page(va, V2P(va), MMU_FLAGS_KERNEL_RW) != 0) {
            pr_err("sched: guard page remap failed, leaking stack at %p\n", stack_base);
            return;
        }
    }
    pmm_free_pages(stack_base);
}

static void init_task_stack_context(struct task *t, unsigned char *stack, void (*entry)(void))
{
    unsigned long sp = kstack_top(stack) & ~15UL;
    t->stack = stack;
    t->context.sp = sp;
    t->context.lr = (unsigned long)task_wrapper_asm;
    t->context.x19 = (unsigned long)entry;
}

// The caller has preemption off and must not hold the rq lock.
static void rq_enqueue(int cpu, struct task *t)
{
    struct sched_rq *rq = &per_cpu(sched_rq, cpu);
    unsigned long flags = spin_lock_irqsave(&rq->lock);

    t->state = SCHED_TASK_READY;
    t->rq_next = NULL;

    if (!rq->head) {
        rq->head = t;
        rq->tail = t;
    } else {
        rq->tail->rq_next = t;
        rq->tail = t;
    }

    spin_unlock_irqrestore(&rq->lock, flags);
}

static void rq_enqueue_this_cpu(struct task *t)
{
    unsigned long flags = irq_save();
    rq_enqueue(cpu_id(), t);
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

// Removes a task from the sleep queue if present. Caller holds sched_sleep_lock.
static void sleep_unlink_locked(struct task *t)
{
    if (sched_sleep_head == t) {
        sched_sleep_head = t->sleep_next;
        t->sleep_next = NULL;
        return;
    }

    struct task *scan = sched_sleep_head;
    while (scan && scan->sleep_next != t) {
        scan = scan->sleep_next;
    }
    if (scan) {
        scan->sleep_next = t->sleep_next;
        t->sleep_next = NULL;
    }
}

// Removes a task from the sleep queue, taking the lock itself.
static void sleep_dequeue(struct task *t)
{
    unsigned long flags = spin_lock_irqsave(&sched_sleep_lock);
    sleep_unlink_locked(t);
    spin_unlock_irqrestore(&sched_sleep_lock, flags);
}

static void sleep_enqueue(struct task *t, unsigned long wake_time)
{
    unsigned long flags = spin_lock_irqsave(&sched_sleep_lock);

    // A task woken early stays queued until its wake_time: a second insert would loop the list.
    sleep_unlink_locked(t);

    // Written under the lock, after the unlink, so a linked entry's key never changes.
    t->wake_time = wake_time;

    if (!sched_sleep_head || (long)(t->wake_time - sched_sleep_head->wake_time) < 0) {
        t->sleep_next = sched_sleep_head;
        sched_sleep_head = t;
        spin_unlock_irqrestore(&sched_sleep_lock, flags);
        return;
    }

    struct task *curr = sched_sleep_head;
    while (curr->sleep_next && (long)(t->wake_time - curr->sleep_next->wake_time) >= 0) {
        curr = curr->sleep_next;
    }

    t->sleep_next = curr->sleep_next;
    curr->sleep_next = t;

    spin_unlock_irqrestore(&sched_sleep_lock, flags);
}

// Returns expired tasks to ready queues.
static void sleep_drain(int cpu)
{
    unsigned long now = timer_get_system_time();
    unsigned long flags = spin_lock_irqsave(&sched_sleep_lock);

    while (sched_sleep_head && (long)(now - sched_sleep_head->wake_time) >= 0) {
        struct task *w = sched_sleep_head;
        sched_sleep_head = w->sleep_next;
        w->sleep_next = NULL;

        // Under the lock, which cleanup_dead_task takes before freeing w.
        enum sched_task_state expected = SCHED_TASK_BLOCKED;
        int won = __atomic_compare_exchange_n(&w->state, &expected, SCHED_TASK_READY, 0,
                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        spin_unlock_irqrestore(&sched_sleep_lock, flags);

        if (won) {
            rq_enqueue(cpu, w);
        }

        flags = spin_lock_irqsave(&sched_sleep_lock);
    }

    spin_unlock_irqrestore(&sched_sleep_lock, flags);
}

static void idle_entry(void)
{
    for (;;) {
        asm volatile("wfe");
    }
}

static struct task *create_idle_task(int core_id)
{
    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        PANIC("sched: OOM allocating idle task");
    }
    memset(t, 0, sizeof(*t));

    unsigned char *stack = kstack_alloc();
    if (!stack) {
        PANIC("sched: OOM allocating idle task stack");
    }

    init_task_stack_context(t, stack, idle_entry);
    t->state = SCHED_TASK_READY;
    t->id = 900 + (unsigned long)core_id;
    t->pid = 0;
    t->ttbr0 = mmu_kernel_ttbr0();
    t->on_core = -1;

    return t;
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

    // Last line of defence: the sleep queue must not outlive the task.
    sleep_dequeue(dead);

#ifdef CONFIG_TESTS
    if (sched_test_in_run_queue(dead)) {
        PANIC("sched: dead task still linked in run queue");
    }
#endif

    kstack_free(dead->stack);
    dead->stack = NULL;

    int is_boot = (dead >= &sched_boot_tasks[0] && dead < &sched_boot_tasks[CPU_MAX_CORES]);
    if (!is_boot) {
        heap_free(dead);
    }
}

void sched_enqueue(struct task *t)
{
    if (t && t->stack && (unsigned long)t->stack < KERNEL_VMA) {
        PANIC("sched: corrupted t->stack at enqueue");
    }
    rq_enqueue_this_cpu(t);
}

void sched_init(void)
{
    struct task *boot = &sched_boot_tasks[0];
    memset(boot, 0, sizeof(*boot));

    boot->state = SCHED_TASK_RUNNING;
    boot->id = alloc_task_id();
    boot->pid = 0;
    boot->stack = NULL; // Uses boot stack
    boot->ttbr0 = mmu_kernel_ttbr0();
    boot->on_core = 0;
    boot->ran_since = timer_ticks();
    this_cpu(core_online_ticks) = boot->ran_since;

    asm volatile("msr tpidr_el1, %0" ::"r"(boot));

    this_cpu(sched_idle) = create_idle_task(0);

    pr_info("sched: Initialized with %d cores\n", CPU_MAX_CORES);
}

void sched_secondary_init(void)
{
    int core_id = cpu_id();
    struct task *boot = &sched_boot_tasks[core_id];
    memset(boot, 0, sizeof(*boot));

    boot->state = SCHED_TASK_DEAD;
    boot->id = 800 + (unsigned long)core_id;
    boot->pid = 0;
    boot->ttbr0 = mmu_kernel_ttbr0();
    boot->on_core = core_id;
    boot->ran_since = timer_ticks();
    this_cpu(core_online_ticks) = boot->ran_since;

    asm volatile("msr tpidr_el1, %0" ::"r"(boot));

    this_cpu(sched_idle) = create_idle_task(core_id);

    enable_interrupts();
    sched_schedule();

    PANIC("sched_secondary_init: sched_schedule() returned unexpectedly");
}

int sched_create_task(void (*entry)(void))
{
    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        return -ENOMEM;
    }
    memset(t, 0, sizeof(*t));

    unsigned char *stack = kstack_alloc();
    if (!stack) {
        heap_free(t);
        return -ENOMEM;
    }

    init_task_stack_context(t, stack, entry);
    t->state = SCHED_TASK_READY;
    t->ttbr0 = mmu_kernel_ttbr0();
    t->pid = 0;
    t->id = alloc_task_id();
    t->on_core = -1;

    rq_enqueue_this_cpu(t);
    return 0;
}

struct task *sched_create_user_task(unsigned long forged_sp, unsigned long forged_lr,
                                    uintptr_t kstack_base, uint32_t pid)
{
    struct task *t = (struct task *)heap_malloc(sizeof(struct task));
    if (!t) {
        return NULL;
    }
    memset(t, 0, sizeof(*t));

    t->state = SCHED_TASK_READY;
    t->context.sp = forged_sp;
    t->context.lr = forged_lr;
    t->pid = pid;
    t->id = alloc_task_id();
    t->on_core = -1;
    t->stack = (unsigned char *)kstack_base;
    t->ttbr0 = process_get_ttbr0(pid);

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
    return timer_get_system_time() + (ms < SCHED_SLEEP_MAX_MS ? ms : SCHED_SLEEP_MAX_MS);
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

// Returns the milliseconds still owed; 0 if the full time elapsed.
unsigned long sched_sleep_ms_interruptible(unsigned long ms)
{
    unsigned long flags = irq_save();
    struct task *curr = sched_current_task();

    if (!curr || curr == this_cpu(sched_idle)) {
        irq_restore(flags);
        return 0;
    }

    unsigned long deadline = sched_deadline(ms);

    // Published before the check, as in sigsuspend: a sender sets the pending bit, then reads it.
    sched_task_set_blocked(curr);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (signal_pending(process_current())) {
        enum sched_task_state expected = SCHED_TASK_BLOCKED;
        __atomic_compare_exchange_n(&curr->state, &expected, SCHED_TASK_RUNNING, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        irq_restore(flags);
        return ms;
    }

    sleep_enqueue(curr, deadline);
    sched_schedule();
    irq_restore(flags);

    // A wakeup before the deadline leaves the entry linked.
    sleep_dequeue(curr);

    // Signed, so a wrap reads as "deadline passed".
    long left = (long)(deadline - timer_get_system_time());
    return left > 0 ? (unsigned long)left : 0;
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
        // A timed sleep leaves the task queued, where sleep_drain could re-ready or walk it later.
        sleep_dequeue(t);
        rq_enqueue_this_cpu(t);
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
        rq_enqueue_this_cpu(t);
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
    unsigned long flags = spin_lock_irqsave(&sched_sleep_lock);
    int found = 0;

    for (struct task *scan = sched_sleep_head; scan; scan = scan->sleep_next) {
        if (scan == t) {
            found = 1;
            break;
        }
    }

    spin_unlock_irqrestore(&sched_sleep_lock, flags);
    return found;
}

int sched_test_in_run_queue(const struct task *t)
{
    if (!t) {
        return 0;
    }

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
#endif

// Under the table lock: exit clears user_pgd while the task runs; a dead process gets the kernel's.
static unsigned long task_ttbr0_for(uint32_t pid)
{
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_slot(pid);
    unsigned long ttbr0;

    if (p && p->state == PROCESS_STATE_RUNNING && p->user_pgd) {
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
    return task_ttbr0_for(pid);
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
    lockdep_assert_preemptible();

    unsigned long flags = irq_save();
    int cpu = cpu_id();

    release_prev_task();

    cleanup_dead_task();
    sleep_drain(cpu);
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
            rq_enqueue(cpu, prev);
        } else {
            next = prev;
        }
    }

    if (!next) {
        next = idle;
    }

    next->on_core = cpu;
    next->state = SCHED_TASK_RUNNING;

    asm volatile("msr tpidr_el1, %0" ::"r"(next));

    if (next->pid > 0) {
        next->ttbr0 = task_ttbr0_for(next->pid);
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
