/*
 * test_reboot.c - The boot command line's word matching, and the reboot record of this boot.
 */

#include "test.h"

#include <stdint.h>

#include "string.h"

#include "core/cmdline.h"
#include "core/reboot.h"
#include "mm/addr.h"

void test_reboot(void)
{
    TEST_SUITE_BEGIN("Reboot");

    // Whole words only, anywhere on the line, whatever the spacing.
    TEST_ASSERT("cmdline: the only word", cmdline_test_line_has("watchdog=on", "watchdog=on"));
    TEST_ASSERT("cmdline: a later word",
                cmdline_test_line_has("console=ttyS0  watchdog=on", "watchdog=on"));
    TEST_ASSERT("cmdline: a prefix is not the word",
                !cmdline_test_line_has("watchdog=onward", "watchdog=on"));
    TEST_ASSERT("cmdline: part of a word is not the word",
                !cmdline_test_line_has("xwatchdog=on", "watchdog=on"));
    TEST_ASSERT("cmdline: an empty line has nothing", !cmdline_test_line_has("", "watchdog=on"));

    // This boot marks itself as running, so a reset it does not choose is told apart.
    {
        const volatile uint32_t *words = (const volatile uint32_t *)P2V(REBOOT_RECORD_PHYS);
        TEST_ASSERT_EQ("reboot: this boot is recorded as running", words[1], REBOOT_REASON_RUNNING);
        TEST_ASSERT("reboot: the boot count starts at 1", reboot_boot_count() >= 1);
    }

    // Every reason has its own description.
    {
        const char *running = reboot_reason_name(REBOOT_REASON_RUNNING);
        const char *panic = reboot_reason_name(REBOOT_REASON_PANIC);
        const char *requested = reboot_reason_name(REBOOT_REASON_REQUESTED);
        const char *unknown = reboot_reason_name(REBOOT_REASON_UNKNOWN);
        TEST_ASSERT("reboot: reasons are told apart",
                    strcmp(running, panic) != 0 && strcmp(panic, requested) != 0
                        && strcmp(requested, unknown) != 0 && strcmp(unknown, running) != 0);
    }

    TEST_SUITE_END("Reboot");
}
