/*
 * crash_test.h - Boot-time deliberate crash triggers for test verification.
 */

#ifndef PERSPICUA_DEBUG_CRASH_TEST_H
#define PERSPICUA_DEBUG_CRASH_TEST_H

// Before pmm_init: sets aside the memory a crash test needs to find again after a reset.
void crash_test_reserve_memory(void);

void crash_test_start(void);

#endif // PERSPICUA_DEBUG_CRASH_TEST_H
