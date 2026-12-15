/*
 * reset_probe.c - Measures what survives a watchdog reset, for docs/hardware.txt.
 *
 * Each candidate page gets a pattern that names its own address, so a page the firmware
 * moved or zeroed cannot pass for one that survived. PM_RSTS is only read: the firmware
 * takes part of it as a boot-partition number, and a wrong one can stop the board booting.
 */

#include "debug/reset_probe.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"

#include "core/reboot.h"
#include "driver/watchdog.h"
#include "mm/addr.h"
#include "mm/pmm.h"

#define PROBE_WORDS        64
#define PROBE_SEED         0x5eed5eed00000000ULL
#define PROBE_CACHE_LINE   64
#define PROBE_HANG_SECONDS 1

struct probe_page {
    unsigned long phys;
    const char *where;
    // Why the page is left alone, or NULL when the probe uses it.
    const char *skipped;
};

static struct probe_page probe_pages[] = {
    {REBOOT_RECORD_PHYS + PAGE_SIZE / 2, "the reboot record page, below the kernel", NULL},
    {0x00040000UL, "low memory, between the firmware stub and the kernel", NULL},
    {0x10000000UL, "RAM at 256 MB", NULL},
    {0x30000000UL, "RAM at 768 MB", NULL},
};

#define PROBE_PAGE_COUNT ((int)(sizeof(probe_pages) / sizeof(probe_pages[0])))

static uint64_t expected_word(unsigned long phys, int i)
{
    return PROBE_SEED ^ ((uint64_t)phys << 16) ^ ((uint64_t)i * 0x9e3779b97f4a7c15ULL);
}

static volatile uint64_t *page_words(const struct probe_page *page)
{
    return (volatile uint64_t *)P2V(page->phys);
}

void reset_probe_reserve(void)
{
    for (int i = 0; i < PROBE_PAGE_COUNT; i++) {
        struct probe_page *page = &probe_pages[i];
        if (pmm_range_is_reserved(page->phys, PROBE_WORDS * sizeof(uint64_t))) {
            page->skipped = "in use at boot";
            continue;
        }
        pmm_reserve_range(page->phys & ~(PAGE_SIZE - 1), PAGE_SIZE, "reset-probe");
    }
}

// Only known once pmm_init has read the devicetree, so checked after reserving.
static int page_in_ram(const struct probe_page *page)
{
    const struct pmm_range *ram;
    int count = pmm_get_ram_ranges(&ram);
    for (int i = 0; i < count; i++) {
        if (page->phys >= ram[i].start && page->phys + PAGE_SIZE <= ram[i].end) {
            return 1;
        }
    }
    return 0;
}

static void report_page(const struct probe_page *page)
{
    if (page->skipped) {
        printk("reset-probe: 0x%08lx %s: skipped, %s\n", page->phys, page->where, page->skipped);
        return;
    }

    volatile uint64_t *words = page_words(page);
    int kept = 0;
    for (int i = 0; i < PROBE_WORDS; i++) {
        kept += words[i] == expected_word(page->phys, i);
    }

    const char *verdict = "partly kept";
    if (kept == PROBE_WORDS) {
        verdict = "kept";
    } else if (kept == 0) {
        verdict = "lost";
    }
    printk("reset-probe: 0x%08lx %s: %s (%d of %d words)\n", page->phys, page->where, verdict, kept,
           PROBE_WORDS);
}

// Written through the cache, so each line is pushed to RAM: a reset drops dirty lines.
static void write_pattern(const struct probe_page *page)
{
    volatile uint64_t *words = page_words(page);
    for (int i = 0; i < PROBE_WORDS; i++) {
        words[i] = expected_word(page->phys, i);
    }
    for (unsigned long off = 0; off < PROBE_WORDS * sizeof(uint64_t); off += PROBE_CACHE_LINE) {
        asm volatile("dc civac, %0" : : "r"((uintptr_t)words + off) : "memory");
    }
    asm volatile("dsb sy" ::: "memory");
}

void reset_probe_run(void)
{
    unsigned int boot = reboot_boot_count();

    for (int i = 0; i < PROBE_PAGE_COUNT; i++) {
        if (!probe_pages[i].skipped && !page_in_ram(&probe_pages[i])) {
            probe_pages[i].skipped = "not RAM on this board";
        }
    }

    printk("reset-probe: report from boot %u, after: %s\n", boot,
           reboot_reason_name(reboot_previous_reason()));
    printk("reset-probe: PM_RSTS at this boot: 0x%08x\n", watchdog_boot_reset_status());
    for (int i = 0; i < PROBE_PAGE_COUNT; i++) {
        report_page(&probe_pages[i]);
    }
    printk("reset-probe: end of report from boot %u\n", boot);

    for (int i = 0; i < PROBE_PAGE_COUNT; i++) {
        if (!probe_pages[i].skipped) {
            write_pattern(&probe_pages[i]);
        }
    }
    if (watchdog_available()) {
        printk("reset-probe: patterns written; hanging until the watchdog resets the board\n");
    } else {
        printk("reset-probe: patterns written, but there is no watchdog to reset the board\n");
    }
    watchdog_hang(PROBE_HANG_SECONDS);
}
