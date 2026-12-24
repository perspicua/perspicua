/*
 * gic.h - Public API for the Generic Interrupt Controller (GICv2) driver.
 */

#ifndef PERSPICUA_DRIVER_GIC_H
#define PERSPICUA_DRIVER_GIC_H

#define GIC_TIMER_IRQ 30

// The exception path acknowledges and ends interrupts through these two.
extern volatile unsigned int *gic_c_iar;
extern volatile unsigned int *gic_c_eoir;

// Enables an SPI and routes it to CPU0; drivers call it from probe, after gic_probe().
// Whether the distributor is mapped; before that no line can be enabled or masked.
int gic_ready(void);

void gic_enable_irq(unsigned int irq);

// Masks an SPI at the distributor; called before free_irq(), so nothing fires at a cleared entry.
void gic_disable_irq(unsigned int irq);

void gic_secondary_init(void);

// Raise software-generated interrupt sgi on one core, every core but this one, or this one. Memory
// written before is visible to the handler. core/ipi.h names the numbers.
void gic_send_sgi(int cpu, unsigned int sgi);
void gic_send_sgi_others(unsigned int sgi);
void gic_send_sgi_self(unsigned int sgi);

#endif // PERSPICUA_DRIVER_GIC_H
