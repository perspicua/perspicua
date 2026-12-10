/*
 * reboot.h - Why the board last restarted, kept in RAM across a reset, and resets that say why.
 */

#ifndef PERSPICUA_CORE_REBOOT_H
#define PERSPICUA_CORE_REBOOT_H

// The page below the kernel's load address: the page allocator never hands it out, and it
// lies outside the image a reset reloads. docs/hardware.txt records whether the Pi's
// firmware leaves it alone.
#define REBOOT_RECORD_PHYS 0x7f000UL

enum reboot_reason {
    // No record: a power-on, or RAM that did not survive the reset.
    REBOOT_REASON_UNKNOWN,
    // Stored while a boot runs. Found by the next boot, it means this one never reached a
    // deliberate reset: the watchdog fired, or something outside the kernel reset the board.
    REBOOT_REASON_RUNNING,
    REBOOT_REASON_PANIC,
    REBOOT_REASON_REQUESTED,
};

// Reads and reports why the previous boot ended, then marks this boot as running. Once the
// linear map is up.
void reboot_record_init(void);

enum reboot_reason reboot_previous_reason(void);

// How many boots in a row the record has survived, this one included; 1 after a power-on.
unsigned int reboot_boot_count(void);

const char *reboot_reason_name(enum reboot_reason reason);

// Records reason for the next boot, then resets through the watchdog, or halts without one.
void reboot_with_reason(enum reboot_reason reason) __attribute__((noreturn));

#endif // PERSPICUA_CORE_REBOOT_H
