/*
 * ktimer.c - Per-core queues of kernel timers, sorted by deadline, run from the timer interrupt.
 *
 * Lock order: a queue's lock is innermost. It is never held across a callback, so a callback
 * may arm, cancel, wake tasks and take any spinlock that its canceller does not hold.
 */

#include "core/ktimer.h"

#include <stddef.h>

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/lock.h"
#include "core/percpu.h"
#include "core/timer.h"

struct ktimer_queue {
    spinlock_t lock;
    struct ktimer *head;
    // The timer whose callback this core is running, so a cancel can wait it out.
    struct ktimer *running;
};

static DEFINE_PER_CPU(struct ktimer_queue, ktimer_queues);

// Caller holds q->lock and t is on q.
static void queue_unlink_locked(struct ktimer_queue *q, struct ktimer *t)
{
    struct ktimer **link = &q->head;
    while (*link && *link != t) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = t->next;
    }
    t->next = NULL;
    __atomic_store_n(&t->queued_on, 0, __ATOMIC_RELEASE);
}

// Behind every timer with the same deadline, so equal deadlines fire in arming order.
static void queue_insert_locked(struct ktimer_queue *q, struct ktimer *t, int cpu)
{
    struct ktimer **link = &q->head;
    while (*link && (*link)->deadline <= t->deadline) {
        link = &(*link)->next;
    }
    t->next = *link;
    *link = t;
    __atomic_store_n(&t->queued_on, cpu + 1, __ATOMIC_RELEASE);
}

void ktimer_init(struct ktimer *t, ktimer_fn_t fn, void *arg)
{
    t->deadline = 0;
    t->fn = fn;
    t->arg = arg;
    t->next = NULL;
    t->queued_on = 0;
}

int ktimer_pending(const struct ktimer *t)
{
    return __atomic_load_n(&t->queued_on, __ATOMIC_ACQUIRE) != 0;
}

// Unqueues t if it is queued; returns 1 if it was.
static int unlink_any(struct ktimer *t)
{
    // The timer can move between queues while no lock is held, so the owner is read again.
    for (;;) {
        int owner = __atomic_load_n(&t->queued_on, __ATOMIC_ACQUIRE);
        if (owner == 0) {
            return 0;
        }
        unsigned long flags = irq_save();
        struct ktimer_queue *q = &per_cpu(ktimer_queues, owner - 1);
        spin_lock(&q->lock);
        int found = t->queued_on == owner;
        if (found) {
            queue_unlink_locked(q, t);
        }
        spin_unlock_irqrestore(&q->lock, flags);
        if (found) {
            return 1;
        }
    }
}

static int running_elsewhere(const struct ktimer *t)
{
    // A callback on this core cannot be mid-run unless it is our caller: it runs with IRQs masked.
    unsigned long flags = irq_save();
    int self = cpu_id();
    int running = 0;
    for (int cpu = 0; cpu < CPU_MAX_CORES && !running; cpu++) {
        running = cpu != self
                  && __atomic_load_n(&per_cpu(ktimer_queues, cpu).running, __ATOMIC_ACQUIRE) == t;
    }
    irq_restore(flags);
    return running;
}

// Returns once no other core is running t's callback.
static void wait_for_callback(const struct ktimer *t)
{
    while (running_elsewhere(t)) {
        asm volatile("yield");
    }
}

int ktimer_cancel(struct ktimer *t)
{
    int was_queued = 0;

    // A callback that re-arms its own timer can queue it again while we wait for it.
    do {
        was_queued |= unlink_any(t);
        wait_for_callback(t);
    } while (ktimer_pending(t));

    return was_queued;
}

void ktimer_arm(struct ktimer *t, uint64_t deadline)
{
    unsigned long flags = irq_save();

    ktimer_cancel(t);

    struct ktimer_queue *q = &this_cpu(ktimer_queues);

    spin_lock(&q->lock);
    t->deadline = deadline;
    queue_insert_locked(q, t, cpu_id());
    int now_first = q->head == t;
    spin_unlock(&q->lock);

    if (now_first) {
        timer_reprogram();
    }

    irq_restore(flags);
}

int ktimer_run_expired(uint64_t now)
{
    struct ktimer_queue *q = &this_cpu(ktimer_queues);
    int ran = 0;

    spin_lock(&q->lock);
    while (q->head && q->head->deadline <= now) {
        struct ktimer *t = q->head;
        // Marked running before it is unlinked: a cancel that sees it unqueued must see this too.
        __atomic_store_n(&q->running, t, __ATOMIC_RELEASE);
        queue_unlink_locked(q, t);
        spin_unlock(&q->lock);

        // t may be re-armed, or freed once running is cleared: nothing reads it after this.
        t->fn(t->arg);

        spin_lock(&q->lock);
        __atomic_store_n(&q->running, NULL, __ATOMIC_RELEASE);
        ran++;
    }
    spin_unlock(&q->lock);

    return ran;
}

uint64_t ktimer_next_deadline(void)
{
    struct ktimer_queue *q = &this_cpu(ktimer_queues);

    spin_lock(&q->lock);
    uint64_t next = q->head ? q->head->deadline : KTIMER_NEVER;
    spin_unlock(&q->lock);

    return next;
}
