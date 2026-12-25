/*
 * watchdog.c - The BCM2711 power-management watchdog.
 *
 * The register sequence follows Linux's bcm2835_wdt driver. Every write carries the PM
 * password or the block ignores it. The firmware reads part of PM_RSTS as a boot-partition
 * number, so this driver never writes that register.
 */

#include "driver/watchdog.h"

#include <stddef.h>
#include <stdint.h>

#include "io.h"
#include "stdio.h"

#include "arch/irq.h"

#include "core/cmdline.h"
#include "driver/device.h"

#define PM_RSTC 0x1c
#define PM_RSTS 0x20
#define PM_WDOG 0x24

#define PM_PASSWORD              0x5a000000
#define PM_WDOG_TIME_MASK        0x000fffff
#define PM_RSTC_WRCFG_CLEAR      0xffffffcf
#define PM_RSTC_WRCFG_FULL_RESET 0x00000020
#define PM_RSTC_RESET            0x00000102

// The countdown is in 1/65536 s.
#define WATCHDOG_TICKS_PER_S 65536

// The shortest countdown Linux uses to reset at once.
#define WATCHDOG_RESET_NOW_TICKS 10

static uintptr_t pm_base;
static uint32_t armed_ticks;
static uint32_t boot_reset_status;
static int opted_in;

static volatile uint32_t *pm_reg(uint32_t offset)
{
    return (volatile uint32_t *)(pm_base + offset);
}

// Starts a countdown of ticks, after which the hardware performs a full reset.
static void arm_countdown(uint32_t ticks)
{
    mmio_write(pm_reg(PM_WDOG), PM_PASSWORD | (ticks & PM_WDOG_TIME_MASK));
    uint32_t rstc = mmio_read(pm_reg(PM_RSTC));
    mmio_write(pm_reg(PM_RSTC),
               PM_PASSWORD | (rstc & PM_RSTC_WRCFG_CLEAR) | PM_RSTC_WRCFG_FULL_RESET);
}

int watchdog_available(void)
{
    return pm_base != 0;
}

int watchdog_enabled(void)
{
    return watchdog_available() && opted_in;
}

void watchdog_start(unsigned int timeout_s)
{
    if (!watchdog_available()) {
        return;
    }
    if (timeout_s > WATCHDOG_MAX_TIMEOUT_S) {
        timeout_s = WATCHDOG_MAX_TIMEOUT_S;
    }
    armed_ticks = timeout_s * WATCHDOG_TICKS_PER_S;
    arm_countdown(armed_ticks);
}

#ifdef CONFIG_TESTS
static unsigned long pets;

unsigned long watchdog_test_pets(void)
{
    return __atomic_load_n(&pets, __ATOMIC_RELAXED);
}
#endif

void watchdog_pet(void)
{
#ifdef CONFIG_TESTS
    __atomic_fetch_add(&pets, 1, __ATOMIC_RELAXED);
#endif
    if (watchdog_available() && armed_ticks != 0) {
        arm_countdown(armed_ticks);
    }
}

void watchdog_stop(void)
{
    if (!watchdog_available()) {
        return;
    }
    armed_ticks = 0;
    mmio_write(pm_reg(PM_RSTC), PM_PASSWORD | PM_RSTC_RESET);
}

void watchdog_reset_now(void)
{
    disable_interrupts();
    if (watchdog_available()) {
        arm_countdown(WATCHDOG_RESET_NOW_TICKS);
    }
    for (;;) {
        asm volatile("wfe");
    }
}

void watchdog_hang(unsigned int timeout_s)
{
    disable_interrupts();
    if (watchdog_available()) {
        armed_ticks = 0;
        if (timeout_s > WATCHDOG_MAX_TIMEOUT_S) {
            timeout_s = WATCHDOG_MAX_TIMEOUT_S;
        }
        arm_countdown(timeout_s * WATCHDOG_TICKS_PER_S);
    }
    for (;;) {
        asm volatile("wfe");
    }
}

uint32_t watchdog_boot_reset_status(void)
{
    return boot_reset_status;
}

static int bcm2711_watchdog_probe(struct device *dev)
{
    uintptr_t base = devm_get_io_base(dev, 0);
    if (!base) {
        return -1;
    }
    pm_base = base;
    boot_reset_status = mmio_read(pm_reg(PM_RSTS));
    opted_in = cmdline_has("watchdog=on");
    pr_info("watchdog: PM block found, reset status 0x%08x, %s\n", boot_reset_status,
            opted_in ? "enabled" : "off without watchdog=on");
    return 0;
}

static void bcm2711_watchdog_remove(struct device *dev)
{
    (void)dev;
    watchdog_stop();
    pm_base = 0;
}

CORE_DRIVER(bcm2711_watchdog) = {
    .name = "bcm2711-watchdog",
    .compatible = "brcm,bcm2711-pm",
    .probe = bcm2711_watchdog_probe,
    .remove = bcm2711_watchdog_remove,
};
