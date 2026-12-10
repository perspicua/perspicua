/*
 * kthread.c - Kernel threads on top of the scheduler's kernel tasks.
 *
 * The handle outlives the task: the thread and the handle's owner each hold a reference, so
 * whichever of the exiting thread and kthread_join lets go last frees it.
 */

#include "sched/kthread.h"

#include <stddef.h>

#include "string.h"

#include "arch/cpu.h"

#include "core/completion.h"
#include "mm/heap.h"
#include "panic.h"
#include "sched/sched.h"
#include "sched/wait.h"

struct kthread {
    int (*fn)(void *arg);
    void *arg;
    int result;
    int stop;
    int refs;
    struct completion done;
    // kthread_sleep_ms waits here, so a stop request can end the sleep.
    struct wait_queue stop_wq;
};

static void kthread_put(struct kthread *k)
{
    if (__atomic_sub_fetch(&k->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        heap_free(k);
    }
}

static struct kthread *current_kthread(void)
{
    struct task *t = sched_current_task();
    return t ? t->kthread : NULL;
}

static void kthread_entry(void *arg)
{
    struct kthread *k = (struct kthread *)arg;

    k->result = k->fn(k->arg);

    sched_current_task()->kthread = NULL;
    complete(&k->done);
    kthread_put(k);
}

struct kthread *kthread_create(int (*fn)(void *arg), void *arg, int cpu)
{
    if (!fn) {
        return NULL;
    }

    struct kthread *k = (struct kthread *)heap_malloc(sizeof(struct kthread));
    if (!k) {
        return NULL;
    }
    memset(k, 0, sizeof(*k));
    k->fn = fn;
    k->arg = arg;
    k->refs = 2;
    completion_init(&k->done);
    wq_init(&k->stop_wq);

    struct task *t = sched_create_kernel_task(kthread_entry, k, cpu);
    if (!t) {
        heap_free(k);
        return NULL;
    }
    t->kthread = k;

    sched_enqueue(cpu_id(), t);
    return k;
}

void kthread_stop(struct kthread *k)
{
    __atomic_store_n(&k->stop, 1, __ATOMIC_SEQ_CST);
    wq_wake_all(&k->stop_wq);
}

int kthread_join(struct kthread *k)
{
    if (current_kthread() == k) {
        PANIC("kthread_join: a kernel thread cannot join itself");
    }

    completion_wait(&k->done);
    int result = k->result;
    kthread_put(k);
    return result;
}

int kthread_should_stop(void)
{
    struct kthread *k = current_kthread();
    return k && __atomic_load_n(&k->stop, __ATOMIC_SEQ_CST);
}

int kthread_sleep_ms(unsigned long ms)
{
    struct kthread *k = current_kthread();
    if (!k) {
        sched_sleep_ms(ms);
        return 0;
    }

    // A zero timeout means "no timeout" to the wait queue, so a zero sleep only checks.
    if (ms > 0) {
        wq_wait_event_timeout(&k->stop_wq, __atomic_load_n(&k->stop, __ATOMIC_SEQ_CST), ms);
    }
    return kthread_should_stop();
}
