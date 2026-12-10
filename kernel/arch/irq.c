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

    irq_table[irq].handler = handler;
    irq_table[irq].ctx = ctx;
    irq_table[irq].name = name;
    return 0;
}

int free_irq(unsigned int irq)
{
    if (irq >= IRQ_MAX) {
        return -EINVAL;
    }
    if (irq_table[irq].handler == NULL) {
        return -ENOENT;
    }

    irq_table[irq].handler = NULL;
    irq_table[irq].ctx = NULL;
    irq_table[irq].name = NULL;
    return 0;
}

irq_result_t irq_dispatch(unsigned int irq)
{
    if (irq >= IRQ_MAX || irq_table[irq].handler == NULL) {
        return IRQ_HANDLED;
    }

    this_cpu(irq_counts)[irq]++;
    return irq_table[irq].handler(irq_table[irq].ctx);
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
