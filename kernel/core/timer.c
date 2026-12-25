/*
 * timer.c - Driver for the ARM Generic Timer: the system tick and the kernel-timer deadline.
 */

#include "core/timer.h"

#include <stddef.h>
#include <stdint.h>

#include "io.h"
#include "stdio.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "build_info.h"
#include "core/ktimer.h"
#include "core/lock.h"
#include "core/percpu.h"
#include "devicetree/fdt.h"
#include "driver/device.h"
#include "driver/gic.h"
#include "panic.h"

static inline unsigned int read_cntfrq(void)
{
    unsigned int val;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
    return val;
}

static inline unsigned long read_cntpct(void)
{
    unsigned long val;
    asm volatile("mrs %0, cntpct_el0" : "=r"(val));
    return val;
}

uint64_t timer_ticks(void)
{
    return read_cntpct();
}

uint64_t timer_ms_to_ticks(uint64_t ms)
{
    uint64_t per_ms = read_cntfrq() / 1000;
    if (per_ms != 0 && ms > KTIMER_NEVER / per_ms) {
        return KTIMER_NEVER;
    }
    return ms * per_ms;
}

uint64_t timer_ticks_to_ms(uint64_t ticks)
{
    uint64_t freq = read_cntfrq();
    if (freq == 0) {
        return 0;
    }
    // Split so the multiply cannot overflow for any uptime.
    return ticks / freq * 1000 + ticks % freq * 1000 / freq;
}

uint64_t timer_ticks_to_us(uint64_t ticks)
{
    uint64_t freq = read_cntfrq();
    return freq == 0 ? 0 : ticks / freq * 1000000 + ticks % freq * 1000000 / freq;
}

uint64_t timer_get_time_ns(void)
{
    uint64_t freq = read_cntfrq();
    uint64_t ticks = read_cntpct();
    return freq == 0 ? 0 : ticks / freq * 1000000000 + ticks % freq * 1000000000 / freq;
}

unsigned long timer_get_system_time(void)
{
    unsigned long freq = read_cntfrq();
    unsigned long count = read_cntpct();

    if (freq < 1000) {
        return 0;
    }

    return count / (freq / 1000);
}

void timer_sleep_ms(unsigned long ms)
{
    unsigned long freq = read_cntfrq();
    if (freq == 0) {
        return;
    }

    unsigned long ticks_per_ms = freq / 1000;
    unsigned long current_count = read_cntpct();
    unsigned long target_count = current_count + (ms * ticks_per_ms);

    while (read_cntpct() < target_count) {
        asm volatile("yield");
    }
}

// The QA7 block's per-core timer interrupt control registers, 32 bits each.
#define QA7_CORE_TIMER_IRQCNTL 0x40

// Resolved once by the boot core; the secondaries only index into it.
static volatile unsigned int *qa7_timer_irq_ctrl = NULL;

static void qa7_timer_routing_init(void)
{
    const uint32_t *node = fdt_find_node_by_compatible("brcm,bcm2836-l1-intc");
    if (!node) {
        PANIC("timer: no ARM-local interrupt controller in the devicetree");
    }

    uintptr_t vbase = device_reg_base(node, 0, NULL);
    if (!vbase) {
        PANIC("timer: ARM-local interrupt controller has no usable 'reg'");
    }

    qa7_timer_irq_ctrl = (volatile unsigned int *)(vbase + QA7_CORE_TIMER_IRQCNTL);
}

#define TIMER_TICK_HZ 100

static uint64_t timer_tick_period;

// Absolute counter value of each core's next tick; 0 until that core's timer is running.
static DEFINE_PER_CPU(uint64_t, timer_next_tick);

static DEFINE_PER_CPU(uint64_t, timer_tick_count);

uint64_t timer_core_ticks(int cpu)
{
    return __atomic_load_n(&per_cpu(timer_tick_count, cpu), __ATOMIC_RELAXED);
}

void timer_reprogram(void)
{
    uint64_t next = this_cpu(timer_next_tick);
    if (next == 0) {
        return;
    }

    uint64_t first_timer = ktimer_next_deadline();
    if (first_timer < next) {
        next = first_timer;
    }

    asm volatile("msr cntp_cval_el0, %0" : : "r"(next));
    asm volatile("isb");
}

static irq_result_t timer_irq_handler(void *ctx)
{
    (void)ctx;
    uint64_t *next_tick = &this_cpu(timer_next_tick);
    uint64_t now = read_cntpct();
    irq_result_t res = IRQ_HANDLED;

    if (now >= *next_tick) {
        // Stepped from the last tick, not from now, so a late handler does not delay every tick
        // after it; ticks missed altogether are skipped rather than replayed.
        do {
            *next_tick += timer_tick_period;
        } while (*next_tick <= now);
        uint64_t *ticks = &this_cpu(timer_tick_count);
        __atomic_store_n(ticks, *ticks + 1, __ATOMIC_RELAXED);
        res = IRQ_HANDLED_RESCHED;
    }

    ktimer_run_expired(now);

    // Before the EOI: the line stays asserted until the compare value is in the future.
    timer_reprogram();
    return res;
}

void timer_interrupt_init(void)
{
    int core = cpu_id();
    unsigned int freq = read_cntfrq();

    if (core == 0) {
        qa7_timer_routing_init();
        timer_tick_period = freq / TIMER_TICK_HZ;
    }

    mmio_write(&qa7_timer_irq_ctrl[core], 1 << 1);

    unsigned long flags = irq_save();
    this_cpu(timer_next_tick) = read_cntpct() + timer_tick_period;
    timer_reprogram();
    irq_restore(flags);

    asm volatile("msr cntp_ctl_el0, %0" : : "r"(1));

    if (core == 0) {
        if (request_irq(GIC_TIMER_IRQ, timer_irq_handler, NULL, "timer") != 0) {
            PANIC("timer: the timer interrupt line is already claimed");
        }
        pr_info("timer: generic timer: %u Hz, tick = %d Hz\n", freq, TIMER_TICK_HZ);
    }
}

// Days from 1970-01-01 to the first of the given month, proleptic Gregorian.
static int64_t days_from_civil(int year, int month, int day)
{
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t yoe = year - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

time_t timer_civil_to_epoch(int year, int month, int day, int hour, int min, int sec)
{
    return (time_t)(days_from_civil(year, month, day) * 86400 + hour * 3600 + min * 60 + sec);
}

time_t timer_boot_epoch(void)
{
    return (time_t)PERSPICUA_BUILD_EPOCH;
}

time_t timer_get_wall_time(void)
{
    return timer_boot_epoch() + (time_t)(timer_get_system_time() / 1000);
}
