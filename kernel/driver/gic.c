/*
 * gic.c - Generic Interrupt Controller (ARM GICv2 / GIC-400) driver.
 */

#include "driver/gic.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"

#include "arch/irq.h"

#include "devicetree/fdt.h"
#include "driver/device.h"
#include "io.h"
#include "mm/addr.h"
#include "panic.h"

static volatile unsigned int *gic_d_ctlr = NULL;
static volatile unsigned int *gic_d_isenablern = NULL;
static volatile unsigned int *gic_d_icenablern = NULL;
static volatile unsigned char *gic_d_ipriorityr = NULL;
static volatile unsigned char *gic_d_itargetsr = NULL;
static volatile unsigned int *gic_d_sgir = NULL;

static volatile unsigned int *gic_c_ctlr = NULL;
static volatile unsigned int *gic_c_pmr = NULL;
volatile unsigned int *gic_c_iar = NULL;
volatile unsigned int *gic_c_eoir = NULL;

// GICD_SGIR's target filter: the listed cores, every core but the sender, or the sender alone.
#define SGIR_LISTED (0b00 << 24)
#define SGIR_OTHERS (0b01 << 24)
#define SGIR_SELF   (0b10 << 24)

// SGIs are banked per core, and whether they come up enabled is the implementation's choice.
#define GIC_SGI_MASK 0xFFFF

static void send_sgi(unsigned int target, unsigned int sgi)
{
    // A panic can come before the distributor is mapped.
    if (gic_d_sgir) {
        mmio_write(gic_d_sgir, target | (sgi & 0xF));
    }
}

void gic_send_sgi(int cpu, unsigned int sgi)
{
    send_sgi(SGIR_LISTED | (1u << (16 + cpu)), sgi);
}

void gic_send_sgi_others(unsigned int sgi)
{
    send_sgi(SGIR_OTHERS, sgi);
}

void gic_send_sgi_self(unsigned int sgi)
{
    send_sgi(SGIR_SELF, sgi);
}

static int gic_probe(struct device *dev)
{
    uintptr_t gicd_vbase = devm_get_io_base(dev, 0);
    uintptr_t gicc_vbase = devm_get_io_base(dev, 1);

    if (!gicd_vbase || !gicc_vbase) {
        PANIC("GIC: missing or invalid 'reg' property");
    }

    gic_d_ctlr = (volatile unsigned int *)(gicd_vbase + 0x000);
    gic_d_isenablern = (volatile unsigned int *)(gicd_vbase + 0x100);
    gic_d_icenablern = (volatile unsigned int *)(gicd_vbase + 0x180);
    gic_d_ipriorityr = (volatile unsigned char *)(gicd_vbase + 0x400);
    gic_d_itargetsr = (volatile unsigned char *)(gicd_vbase + 0x800);
    gic_d_sgir = (volatile unsigned int *)(gicd_vbase + 0xF00);

    gic_c_ctlr = (volatile unsigned int *)(gicc_vbase + 0x000);
    gic_c_pmr = (volatile unsigned int *)(gicc_vbase + 0x004);
    gic_c_iar = (volatile unsigned int *)(gicc_vbase + 0x00C);
    gic_c_eoir = (volatile unsigned int *)(gicc_vbase + 0x010);

    mmio_write(gic_d_ctlr, 1);

    // This core's SGIs and the physical timer's PPI, the timer at top priority.
    mmio_write(&gic_d_isenablern[0], GIC_SGI_MASK | (1 << GIC_TIMER_IRQ));
    mmio_write8(&gic_d_ipriorityr[GIC_TIMER_IRQ], 0);

    // The CPU interface forwards every priority level.
    mmio_write(gic_c_ctlr, 1);
    mmio_write(gic_c_pmr, 0xFF);

    for (unsigned int irq = 0; irq < IRQ_MAX; irq++) {
        const struct irq_desc *desc = irq_get_desc(irq);
        if (desc && desc->handler) {
            gic_enable_irq(irq);
        }
    }

    return 0;
}

int gic_ready(void)
{
    return gic_d_isenablern != NULL;
}

void gic_enable_irq(unsigned int irq)
{
    if (!gic_d_isenablern) {
        pr_warn("gic: IRQ %u requested before the distributor was mapped\n", irq);
        return;
    }
    mmio_write(&gic_d_isenablern[irq / 32], (1u << (irq % 32)));
    mmio_write8(&gic_d_ipriorityr[irq], 0);
    mmio_write8(&gic_d_itargetsr[irq], 0x01);
}

void gic_disable_irq(unsigned int irq)
{
    if (!gic_d_icenablern) {
        pr_warn("gic: IRQ %u disable requested before the distributor was mapped\n", irq);
        return;
    }
    /* Writing a 1 to ICENABLER clears the enable bit (write-1-to-clear). */
    mmio_write(&gic_d_icenablern[irq / 32], (1u << (irq % 32)));
}

IRQ_DRIVER(gic_400) = {
    .name = "gic-400",
    .compatible = "arm,gic-400",
    .probe = gic_probe,
};

IRQ_DRIVER(gic_a15) = {
    .name = "cortex-a15-gic",
    .compatible = "arm,cortex-a15-gic",
    .probe = gic_probe,
};

void gic_secondary_init(void)
{
    mmio_write(gic_c_ctlr, 1);
    mmio_write(gic_c_pmr, 0xFF);
    mmio_write(&gic_d_isenablern[0], GIC_SGI_MASK | (1 << GIC_TIMER_IRQ));
}
