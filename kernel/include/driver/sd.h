/*
 * sd.h - Public API for the SD card driver.
 */

#ifndef PERSPICUA_DRIVER_SD_H
#define PERSPICUA_DRIVER_SD_H

unsigned int sd_get_irq(void);

/*
 * sd_handle_irq - Services an SDHCI interrupt.
 *
 * Reads and clears the hardware interrupt register, updates the pending-bits
 * word, and unblocks any task waiting for those bits.
 * Returns 1 if a blocked task was woken (caller should call sched_schedule()), 0 otherwise.
 */
int sd_handle_irq(void);

#ifdef CONFIG_TESTS
// Makes the next transfers report a bus error, whatever they moved.
void sd_test_fail_next(int transfers);
#endif

#endif // PERSPICUA_DRIVER_SD_H
