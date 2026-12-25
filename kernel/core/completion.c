/*
 * completion.c - Implementations of completion functions
 */

#include "core/completion.h"

#include "core/lockdep.h"
#include "panic.h"
#include "sched/wait.h"

// Never use on a completion that has waiters.
void completion_init(struct completion *c)
{
    c->done = 0;
    wq_init(&c->wq);
}

void completion_reinit(struct completion *c)
{
    unsigned long flags = spin_lock_irqsave(&c->wq.lock);
    if (c->wq.head != NULL) {
        PANIC("completion_reinit: waiters still queued");
    }

    c->done = 0;
    spin_unlock_irqrestore(&c->wq.lock, flags);
}

// done is read and changed under wq.lock only: a waiter that sees it raised may free the
// completion at once, and must not while the completer is still in it.
int completion_done(struct completion *c)
{
    unsigned long flags = spin_lock_irqsave(&c->wq.lock);
    int done = c->done != 0;
    spin_unlock_irqrestore(&c->wq.lock, flags);
    return done;
}

int completion_try_wait(struct completion *c)
{
    unsigned long flags = spin_lock_irqsave(&c->wq.lock);
    int done = c->done != 0;
    if (done && c->done != COMPLETION_ALL) {
        c->done--;
    }
    spin_unlock_irqrestore(&c->wq.lock, flags);
    return done;
}

void completion_wait(struct completion *c)
{
    lockdep_might_sleep();
    if (completion_try_wait(c)) {
        return;
    }

    wq_wait_event(&c->wq, completion_try_wait(c));
}

int completion_wait_interruptible(struct completion *c)
{
    lockdep_might_sleep();
    if (completion_try_wait(c)) {
        return 0;
    }

    return wq_wait_event_interruptible(&c->wq, completion_try_wait(c));
}

int completion_wait_timeout(struct completion *c, unsigned long timeout_ms)
{
    lockdep_might_sleep();
    if (completion_try_wait(c)) {
        return 0;
    }

    if (timeout_ms == 0) {
        return -ETIMEDOUT;
    }

    return wq_wait_event_timeout(&c->wq, completion_try_wait(c), timeout_ms);
}

void complete(struct completion *c)
{
    unsigned long flags = spin_lock_irqsave(&c->wq.lock);
    if (c->done == COMPLETION_ALL - 1) {
        PANIC("completion: done would overflow");
    }
    if (c->done != COMPLETION_ALL) {
        c->done++;
    }
    wq_wake_one_locked(&c->wq);
    spin_unlock_irqrestore(&c->wq.lock, flags);
}

void complete_all(struct completion *c)
{
    unsigned long flags = spin_lock_irqsave(&c->wq.lock);
    c->done = COMPLETION_ALL;
    wq_wake_all_locked(&c->wq);
    spin_unlock_irqrestore(&c->wq.lock, flags);
}
