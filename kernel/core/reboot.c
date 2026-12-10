/*
 * reboot.c - The reboot record: one small struct in RAM that a warm reset leaves in place.
 */

#include "core/reboot.h"

#include <stdint.h>

#include "stdio.h"

#include "driver/watchdog.h"
#include "mm/addr.h"

#define REBOOT_RECORD_MAGIC 0x52425452u // "RBTR"

struct reboot_record {
    uint32_t magic;
    uint32_t reason;
    // ~reason: random RAM almost never passes both this and the magic.
    uint32_t reason_check;
    uint32_t boot_count;
};

static enum reboot_reason previous_reason = REBOOT_REASON_UNKNOWN;
static unsigned int boot_count = 1;

static volatile struct reboot_record *record(void)
{
    return (volatile struct reboot_record *)P2V(REBOOT_RECORD_PHYS);
}

static int record_valid(const volatile struct reboot_record *r)
{
    return r->magic == REBOOT_RECORD_MAGIC && r->reason_check == ~r->reason
           && r->reason <= REBOOT_REASON_REQUESTED;
}

// A reset drops whatever is still in the data cache, so the record is pushed out to RAM.
static void store_reason(enum reboot_reason reason)
{
    volatile struct reboot_record *r = record();
    r->magic = REBOOT_RECORD_MAGIC;
    r->reason = (uint32_t)reason;
    r->reason_check = ~(uint32_t)reason;
    r->boot_count = boot_count;
    asm volatile("dc civac, %0" : : "r"(r) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

const char *reboot_reason_name(enum reboot_reason reason)
{
    switch (reason) {
        case REBOOT_REASON_RUNNING:
            return "the watchdog fired, or the board was reset from outside";
        case REBOOT_REASON_PANIC:
            return "kernel panic";
        case REBOOT_REASON_REQUESTED:
            return "requested reset";
        case REBOOT_REASON_UNKNOWN:
        default:
            return "power-on, or no record survived";
    }
}

void reboot_record_init(void)
{
    volatile struct reboot_record *r = record();
    if (record_valid(r)) {
        previous_reason = (enum reboot_reason)r->reason;
        boot_count = r->boot_count + 1;
    }

    pr_info("reboot: boot %u; the last one ended in: %s\n", boot_count,
            reboot_reason_name(previous_reason));
    store_reason(REBOOT_REASON_RUNNING);
}

enum reboot_reason reboot_previous_reason(void)
{
    return previous_reason;
}

unsigned int reboot_boot_count(void)
{
    return boot_count;
}

void reboot_with_reason(enum reboot_reason reason)
{
    store_reason(reason);
    watchdog_reset_now();
}
