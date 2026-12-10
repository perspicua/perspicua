/*
 * hung_task.h - Reports tasks stuck in an uninterruptible wait, and cores that stopped ticking.
 */

#ifndef PERSPICUA_SCHED_HUNG_TASK_H
#define PERSPICUA_SCHED_HUNG_TASK_H

#define HUNG_TASK_THRESHOLD_MS 10000
#define HUNG_TASK_CHECK_MS     1000

// Starts the detector thread, which checks every HUNG_TASK_CHECK_MS. After SMP bring-up, so
// every core's ticks are watched.
void hung_task_init(void);

// Runs one check at now (system time, ms). Each stuck task is reported once per wait, and
// each silent core once per silence; returns how many this check reported.
int hung_task_check(unsigned long now);

// How long a task waits, or a core goes without a tick, before it is reported. Returns the
// previous value; tests lower it.
unsigned long hung_task_set_threshold_ms(unsigned long ms);

// Reports made since boot, by the thread and by direct checks alike.
unsigned long hung_task_reports(void);

#endif // PERSPICUA_SCHED_HUNG_TASK_H
