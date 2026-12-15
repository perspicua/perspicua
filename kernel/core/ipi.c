/*
 * ipi.c - The inter-processor interrupts: their handlers, and cross-core calls and pings.
 */

#include "core/ipi.h"

#include <stddef.h>
#include <stdint.h>

#include "uapi/errno.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/lock.h"
#include "core/percpu.h"
#include "core/timer.h"
#include "driver/gic.h"
#include "panic.h"
#include "sched/sched.h"

struct call_queue {
    spinlock_t lock;
    struct smp_call *head;
    struct smp_call *tail;
};

static DEFINE_PER_CPU(struct call_queue, call_queues);
static DEFINE_PER_CPU(uint64_t, ping_replies);

__attribute__((noreturn)) static irq_result_t panic_handler(void *ctx)
{
    (void)ctx;
    disable_interrupts();
    for (;;) {
        asm volatile("wfe");
    }
}

// A core that found work since it was kicked keeps running it.
static irq_result_t reschedule_handler(void *ctx)
{
    (void)ctx;
    return sched_task_is_idle(sched_current_task()) ? IRQ_HANDLED_RESCHED : IRQ_HANDLED;
}

static irq_result_t call_handler(void *ctx)
{
    (void)ctx;
    struct call_queue *q = &this_cpu(call_queues);

    spin_lock(&q->lock);
    struct smp_call *call = q->head;
    q->head = NULL;
    q->tail = NULL;
    spin_unlock(&q->lock);

    while (call) {
        struct smp_call *next = call->next;
        call->fn(call->arg);
        // The caller may free the call from here on.
        __atomic_store_n(&call->pending, 0, __ATOMIC_RELEASE);
        call = next;
    }
    return IRQ_HANDLED;
}

static irq_result_t ping_handler(void *ctx)
{
    (void)ctx;
    __atomic_fetch_add(&this_cpu(ping_replies), 1, __ATOMIC_RELEASE);
    return IRQ_HANDLED;
}

static const struct {
    const char *name;
    irq_handler_t handler;
} ipi_table[IPI_COUNT] = {
    [IPI_PANIC] = {"panic", panic_handler},
    [IPI_RESCHEDULE] = {"resched", reschedule_handler},
    [IPI_CALL] = {"call", call_handler},
    [IPI_PING] = {"ping", ping_handler},
};

void ipi_init(void)
{
    for (unsigned int ipi = 0; ipi < IPI_COUNT; ipi++) {
        if (request_irq(ipi, ipi_table[ipi].handler, NULL, ipi_table[ipi].name) != 0) {
            PANIC("ipi: an SGI is already claimed");
        }
    }
}

void ipi_send(int cpu, enum ipi ipi)
{
    gic_send_sgi(cpu, ipi);
}

void ipi_send_others(enum ipi ipi)
{
    gic_send_sgi_others(ipi);
}

static uint64_t ping_count(int cpu)
{
    unsigned long flags = irq_save();
    uint64_t count = __atomic_load_n(&per_cpu(ping_replies, cpu), __ATOMIC_ACQUIRE);
    irq_restore(flags);
    return count;
}

int ipi_ping(int cpu, unsigned long timeout_ms)
{
    if (!sched_core_online(cpu)) {
        return -EINVAL;
    }

    uint64_t before = ping_count(cpu);
    uint64_t start = timer_ticks();
    ipi_send(cpu, IPI_PING);
    while (ping_count(cpu) == before) {
        if (timer_ticks() - start > timer_ms_to_ticks(timeout_ms)) {
            return -ETIMEDOUT;
        }
        asm volatile("yield");
    }
    return 0;
}

int smp_call_start(int cpu, struct smp_call *call, smp_call_fn_t fn, void *arg)
{
    if (!fn || !sched_core_online(cpu)) {
        return -EINVAL;
    }
    if (__atomic_exchange_n(&call->pending, 1, __ATOMIC_ACQUIRE)) {
        return -EBUSY;
    }

    call->fn = fn;
    call->arg = arg;
    call->next = NULL;

    unsigned long flags = irq_save();
    struct call_queue *q = &per_cpu(call_queues, cpu);
    spin_lock(&q->lock);
    if (q->tail) {
        q->tail->next = call;
    } else {
        q->head = call;
    }
    q->tail = call;
    spin_unlock(&q->lock);

    ipi_send(cpu, IPI_CALL);
    irq_restore(flags);
    return 0;
}

static int may_wait(void)
{
    return irqs_enabled() && !preempt_active();
}

int smp_call_wait(struct smp_call *call)
{
    if (!may_wait()) {
        return -EDEADLK;
    }
    while (__atomic_load_n(&call->pending, __ATOMIC_ACQUIRE)) {
        asm volatile("yield");
    }
    return 0;
}

int smp_call(int cpu, smp_call_fn_t fn, void *arg)
{
    if (!may_wait()) {
        return -EDEADLK;
    }

    // Masked first, or the caller could move off cpu between the check and the call.
    unsigned long flags = irq_save();
    if (fn && cpu == cpu_id()) {
        fn(arg);
        irq_restore(flags);
        return 0;
    }
    irq_restore(flags);

    struct smp_call call = {0};
    int err = smp_call_start(cpu, &call, fn, arg);
    return err ? err : smp_call_wait(&call);
}
