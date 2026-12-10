/*
 * reset_probe.h - Measures what survives a watchdog reset: RAM pages and the PM reset status.
 */

#ifndef PERSPICUA_DEBUG_RESET_PROBE_H
#define PERSPICUA_DEBUG_RESET_PROBE_H

// Before pmm_init: reserves the candidate pages that nothing else holds.
void reset_probe_reserve(void);

// Reports which pages kept the previous boot's patterns, writes fresh ones, then hangs with
// the watchdog armed. Every boot does the same, so whichever boot follows a reset reports it.
void reset_probe_run(void) __attribute__((noreturn));

#endif // PERSPICUA_DEBUG_RESET_PROBE_H
