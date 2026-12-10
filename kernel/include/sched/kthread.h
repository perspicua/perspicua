/*
 * kthread.h - Long-lived kernel threads: started with an argument, asked to stop, and joined.
 */

#ifndef PERSPICUA_SCHED_KTHREAD_H
#define PERSPICUA_SCHED_KTHREAD_H

#include "sched/sched.h"

#define KTHREAD_ANY_CPU SCHED_ANY_CPU

struct kthread;

// Runs fn(arg) on a new kernel thread, kept on cpu unless that is KTHREAD_ANY_CPU. The handle
// belongs to the caller until kthread_join; NULL if cpu is not an online core or memory is
// short.
struct kthread *kthread_create(int (*fn)(void *arg), void *arg, int cpu);

// Asks k to stop: kthread_should_stop turns true in it and its kthread_sleep_ms returns.
// A thread blocked anywhere else notices only when that wait ends.
void kthread_stop(struct kthread *k);

// Waits for k's fn to return, frees the handle and returns what fn did. Once per handle,
// never from k itself.
int kthread_join(struct kthread *k);

// True in a kernel thread that has been asked to stop; false in any other task.
int kthread_should_stop(void);

// Sleeps ms, cut short if this kernel thread is asked to stop. Returns 1 if it was.
int kthread_sleep_ms(unsigned long ms);

#endif // PERSPICUA_SCHED_KTHREAD_H
