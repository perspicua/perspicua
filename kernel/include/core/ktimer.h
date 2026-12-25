/*
 * ktimer.h - Per-core kernel timers: a callback run when the generic timer reaches a deadline.
 *
 * A timer is queued on the core that arms it and fires in that core's timer interrupt, with
 * IRQs masked: a callback must not sleep or take a sleeping lock. A zeroed struct ktimer is
 * a valid, unarmed timer.
 */

#ifndef PERSPICUA_CORE_KTIMER_H
#define PERSPICUA_CORE_KTIMER_H

#include <stdint.h>

typedef void (*ktimer_fn_t)(void *arg);

struct ktimer {
    // Absolute timer_ticks() value.
    uint64_t deadline;
    ktimer_fn_t fn;
    void *arg;
    struct ktimer *next;
    // One more than the core whose queue holds the timer; 0 while it is not queued.
    int queued_on;
};

// Deadline that never comes, for "no timer" in comparisons.
#define KTIMER_NEVER UINT64_MAX

// Never on a timer that is queued.
void ktimer_init(struct ktimer *t, ktimer_fn_t fn, void *arg);

// Queues t on this core for deadline, moving it if it was queued already. A deadline that
// has passed fires at once. One armer at a time: two cores arming t together can queue it
// twice. A callback that re-arms its own timer must pick a deadline in the future, or it
// runs again in the same interrupt, forever.
void ktimer_arm(struct ktimer *t, uint64_t deadline);

// Unqueues t. On return its callback is not running on another core, so t may be freed;
// a callback may cancel its own timer. Never call it holding a lock the callback takes: it
// would wait on the callback forever. Returns 1 if t was queued.
int ktimer_cancel(struct ktimer *t);

int ktimer_pending(const struct ktimer *t);

// For the timer interrupt, with IRQs masked: runs this core's expired timers and returns
// how many ran.
int ktimer_run_expired(uint64_t now);

// This core's earliest deadline, or KTIMER_NEVER. IRQs masked.
uint64_t ktimer_next_deadline(void);

#endif // PERSPICUA_CORE_KTIMER_H
