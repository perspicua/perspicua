/*
 * timer.h - Public API for system time.
 */

#ifndef PERSPICUA_CORE_TIMER_H
#define PERSPICUA_CORE_TIMER_H

#include <stdint.h>

#include "uapi/types.h"

unsigned long timer_get_system_time(void);

// The same clock in nanoseconds, as fine as the counter runs.
uint64_t timer_get_time_ns(void);

// The generic timer's free-running count, and a span of it in milliseconds.
uint64_t timer_ticks(void);
uint64_t timer_ticks_to_ms(uint64_t ticks);
uint64_t timer_ticks_to_us(uint64_t ticks);

// The count at which timer_get_system_time() reaches ms; KTIMER_NEVER where that overflows.
uint64_t timer_ms_to_ticks(uint64_t ms);

// No RTC: midnight UTC of the build day plus uptime. Good for file stamps, not real time.
time_t timer_get_wall_time(void);

// The wall time at which uptime was zero.
time_t timer_boot_epoch(void);

// Seconds since the Unix epoch for a local date and time, proleptic Gregorian.
time_t timer_civil_to_epoch(int year, int month, int day, int hour, int min, int sec);

void timer_sleep_ms(unsigned long ms);

void timer_interrupt_init(void);

// Ticks cpu has taken since its timer started: a core whose count stops is not taking interrupts.
uint64_t timer_core_ticks(int cpu);

// Sets this core's compare value to the earlier of its next tick and its first kernel timer.
// IRQs masked.
void timer_reprogram(void);

#endif // PERSPICUA_CORE_TIMER_H
