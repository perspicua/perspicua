/*
 * watchdog.h - The BCM2711 power-management watchdog: resets the board unless it is petted.
 */

#ifndef PERSPICUA_DRIVER_WATCHDOG_H
#define PERSPICUA_DRIVER_WATCHDOG_H

#include <stdint.h>

// The hardware counts in 1/65536 s in a 20-bit field, so it cannot wait longer than this.
#define WATCHDOG_MAX_TIMEOUT_S 15

// False until the driver has probed; every call below is then a no-op.
int watchdog_available(void);

// Whether the kernel may use the watchdog on its own: to back up the hung-task detector, and
// to reset after a panic. Needs watchdog=on on the boot command line, because QEMU resets the
// moment the watchdog is armed instead of counting down.
int watchdog_enabled(void);

// Arms the watchdog: the board resets unless it is petted within timeout_s.
void watchdog_start(unsigned int timeout_s);

// Restarts the countdown armed by watchdog_start.
void watchdog_pet(void);

#ifdef CONFIG_TESTS
// How often watchdog_pet was called, armed or not.
unsigned long watchdog_test_pets(void);
#endif

void watchdog_stop(void);

// Resets the board at once. Halts instead when there is no watchdog to reset through.
void watchdog_reset_now(void) __attribute__((noreturn));

// Arms the watchdog and hangs this core, ignoring every pet, as a wedged kernel would: the
// board resets after timeout_s without the kernel recording why. For tests.
void watchdog_hang(unsigned int timeout_s) __attribute__((noreturn));

// The reset status register as this boot found it, before anything wrote to it.
uint32_t watchdog_boot_reset_status(void);

#endif // PERSPICUA_DRIVER_WATCHDOG_H
