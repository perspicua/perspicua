/*
 * irq.c - Interrupt masking and the IRQ handler table.
 */

#include "arch/irq.h"

#include <stddef.h>

#include "uapi/errno.h"

#include "core/percpu.h"

static struct irq_desc irq_table[IRQ_MAX];

// Per core, so the hottest path in the kernel needs no atomic.
static DEFINE_PER_CPU(uint64_t[IRQ_MAX], irq_counts);

// One more than the line each core is handling, 0 for none, which free_irq waits on.
static DEFINE_PER_CPU(unsigned int, irq_running);

void enable_interrupts(void)
{
    asm volatile("msr daifclr, #2");
}

void disable_interrupts(void)
{
    asm volatile("msr daifset, #2");
}

unsigned long irq_save(void)
{
    unsigned long flags;
    asm volatile("mrs %0, daif" : "=r"(flags));
    asm volatile("msr daifset, #2");
    return flags;
}

void irq_restore(unsigned long flags)
{
    asm volatile("msr daif, %0" : : "r"(flags));
}

int request_irq(unsigned int irq, irq_handler_t handler, void *ctx, const char *name)
{
    if (irq >= IRQ_MAX || handler == NULL) {
        return -EINVAL;
    }
    if (irq_table[irq].handler != NULL) {
        return -EEXIST;
    }

    irq_table[irq].ctx = ctx;
    irq_table[irq].name = name;
    __atomic_store_n(&irq_table[irq].handler, handler, __ATOMIC_RELEASE);
    return 0;
}

static int irq_runs_on(unsigned int irq, int cpu)
{
    unsigned long flags = irq_save();
    unsigned int running = __atomic_load_n(&per_cpu(irq_running, cpu), __ATOMIC_SEQ_CST);
    irq_restore(flags);
    return running == irq + 1;
}

int free_irq(unsigned int irq)
{
    if (irq >= IRQ_MAX) {
        return -EINVAL;
    }
    if (irq_table[irq].handler == NULL) {
        return -ENOENT;
    }

    __atomic_store_n(&irq_table[irq].handler, NULL, __ATOMIC_SEQ_CST);
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        while (irq_runs_on(irq, cpu)) {
            asm volatile("yield");
        }
    }
    return 0;
}

irq_result_t irq_dispatch(unsigned int irq)
{
    if (irq >= IRQ_MAX) {
        return IRQ_HANDLED;
    }

    // Marked before the handler is read, so free_irq either is seen here or sees the mark.
    __atomic_store_n(&this_cpu(irq_running), irq + 1, __ATOMIC_SEQ_CST);
    irq_handler_t handler = __atomic_load_n(&irq_table[irq].handler, __ATOMIC_SEQ_CST);
    irq_result_t res = IRQ_HANDLED;
    if (handler) {
        this_cpu(irq_counts)[irq]++;
        res = handler(irq_table[irq].ctx);
    }
    __atomic_store_n(&this_cpu(irq_running), 0, __ATOMIC_RELEASE);
    return res;
}

const struct irq_desc *irq_get_desc(unsigned int irq)
{
    if (irq >= IRQ_MAX) {
        return NULL;
    }
    return &irq_table[irq];
}

uint64_t irq_get_count(unsigned int irq, int cpu)
{
    if (irq >= IRQ_MAX) {
        return 0;
    }

    unsigned long flags = irq_save();
    uint64_t count = per_cpu(irq_counts, cpu)[irq];
    irq_restore(flags);
    return count;
}
