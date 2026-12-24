/*
 * crash_test.c - Boot-time deliberate crash triggers for test verification.
 */

#include "debug/crash_test.h"

#include "stdio.h"
#include "string.h"

#include "debug/reset_probe.h"
#include "mm/heap.h"
#include "sched/sched.h"

static volatile int crash_test_limit = 1000000;
static volatile int crash_test_shift = 32;

__attribute__((noinline)) static void recurse_stack(int depth)
{
    volatile char buf[256];
    buf[0] = (char)depth;
    if (depth >= crash_test_limit) {
        return;
    }
    recurse_stack(depth + 1);
    buf[255] = buf[0];
}

static void crash_test_stack_task(void)
{
    recurse_stack(1);
}

static void crash_test_ubsan_task(void)
{
    crash_test_shift = 1 << crash_test_shift;
}

static void crash_test_heap_task(void)
{
    // Harmless until the freed object is a sampled one.
    for (;;) {
        volatile char *p = heap_malloc(64);
        heap_free((void *)p);
        if (p) {
            (void)p[0];
        }
    }
}

static int crash_test_is(const char *kind)
{
    return strcmp(CONFIG_CRASH_TEST, kind) == 0;
}

void crash_test_reserve_memory(void)
{
    if (crash_test_is("watchdog")) {
        reset_probe_reserve();
    }
}

void crash_test_start(void)
{
    if (CONFIG_CRASH_TEST[0] == '\0') {
        return;
    }

    if (crash_test_is("stack")) {
        printk("crash-test: starting 'stack'\n");
        if (sched_create_task(crash_test_stack_task) != 0) {
            printk("crash-test: cannot start 'stack'\n");
        }
    } else if (crash_test_is("ubsan")) {
        printk("crash-test: starting 'ubsan'\n");
        if (sched_create_task(crash_test_ubsan_task) != 0) {
            printk("crash-test: cannot start 'ubsan'\n");
        }
    } else if (crash_test_is("heap")) {
        printk("crash-test: starting 'heap'\n");
        if (sched_create_task(crash_test_heap_task) != 0) {
            printk("crash-test: cannot start 'heap'\n");
        }
    } else if (crash_test_is("watchdog")) {
        printk("crash-test: starting 'watchdog'\n");
        reset_probe_run();
    }
}
