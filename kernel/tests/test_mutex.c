/*
 * test_mutex.c - kmutex uncontended and recursive; test_wait.c has the blocking path.
 */

#include "test.h"

#include <stddef.h>

#include "core/mutex.h"
#include "sched/kthread.h"
#include "sched/sched.h"

static struct kmutex contended;
static int turns;

static int take_a_turn(void *arg)
{
    (void)arg;
    kmutex_lock(&contended);
    turns++;
    kmutex_unlock(&contended);
    return 0;
}

// Waits up to a second for a task to queue on the contended mutex.
static int someone_waits(void)
{
    for (int i = 0; i < 1000 && !__atomic_load_n(&contended.wq.head, __ATOMIC_ACQUIRE); i++) {
        sched_sleep_ms(1);
    }
    return contended.wq.head != NULL;
}

void test_mutex(void)
{
    TEST_SUITE_BEGIN("Mutex");

    struct task *self = sched_current_task();

    // initialisation clears ownership
    {
        struct kmutex m;
        kmutex_init(&m);
        TEST_ASSERT("init leaves unowned", m.owner == NULL);
        TEST_ASSERT_EQ("init leaves depth 0", (long)m.depth, 0);
        TEST_ASSERT("init leaves empty wait queue", m.wq.head == NULL);
        TEST_ASSERT("init leaves null wait tail", m.wq.tail == NULL);
    }

    // the static initialiser must match kmutex_init
    {
        struct kmutex statically = KMUTEX_INIT;
        TEST_ASSERT("static init unowned", statically.owner == NULL);
        TEST_ASSERT_EQ("static init depth 0", (long)statically.depth, 0);
        TEST_ASSERT("static init empty queue", statically.wq.head == NULL);
        TEST_ASSERT("static init null wait tail", statically.wq.tail == NULL);
    }

    // uncontended lock takes ownership and unlock releases it
    {
        struct kmutex m;
        kmutex_init(&m);

        kmutex_lock(&m);
        TEST_ASSERT("lock records owner", m.owner == self);
        TEST_ASSERT_EQ("lock sets depth 1", (long)m.depth, 1);

        kmutex_unlock(&m);
        TEST_ASSERT("unlock clears owner", m.owner == NULL);
        TEST_ASSERT_EQ("unlock clears depth", (long)m.depth, 0);
    }

    // The owner re-enters without deadlock, and keeps ownership until the final unlock.
    {
        struct kmutex m;
        kmutex_init(&m);

        kmutex_lock(&m);
        kmutex_lock(&m);
        kmutex_lock(&m);
        TEST_ASSERT_EQ("three locks nest to depth 3", (long)m.depth, 3);
        TEST_ASSERT("owner unchanged while nested", m.owner == self);

        kmutex_unlock(&m);
        TEST_ASSERT_EQ("depth drops to 2", (long)m.depth, 2);
        TEST_ASSERT("still owned at depth 2", m.owner == self);

        kmutex_unlock(&m);
        TEST_ASSERT_EQ("depth drops to 1", (long)m.depth, 1);
        TEST_ASSERT("still owned at depth 1", m.owner == self);

        kmutex_unlock(&m);
        TEST_ASSERT_EQ("final unlock clears depth", (long)m.depth, 0);
        TEST_ASSERT("final unlock releases ownership", m.owner == NULL);
    }

    // relocking after a full release must start from a clean depth
    {
        struct kmutex m;
        kmutex_init(&m);

        kmutex_lock(&m);
        kmutex_unlock(&m);
        kmutex_lock(&m);
        TEST_ASSERT_EQ("relock starts at depth 1", (long)m.depth, 1);
        TEST_ASSERT("relock records owner", m.owner == self);
        kmutex_unlock(&m);
        TEST_ASSERT_EQ("relock released", (long)m.depth, 0);
    }

    // A task that unlocks and locks again at once goes behind one that was already waiting.
    {
        int served = 0;
        kmutex_init(&contended);
        kmutex_lock(&contended);
        for (int round = 0; round < 5; round++) {
            struct kthread *k = kthread_create(take_a_turn, NULL, KTHREAD_ANY_CPU);
            int waiting = k && someone_waits();
            int before = turns;
            kmutex_unlock(&contended);
            kmutex_lock(&contended);
            served += waiting && turns == before + 1;
            kmutex_unlock(&contended);
            if (k) {
                kthread_join(k);
            }
            kmutex_lock(&contended);
        }
        kmutex_unlock(&contended);
        TEST_ASSERT_EQ("a waiter gets the mutex before its last owner does again", served, 5);
        TEST_ASSERT("and it ends up free", contended.owner == NULL && contended.depth == 0);
    }

    // independent mutexes must not share state
    {
        struct kmutex a, b;
        kmutex_init(&a);
        kmutex_init(&b);

        kmutex_lock(&a);
        TEST_ASSERT("locking a leaves b free", b.owner == NULL);
        kmutex_lock(&b);
        TEST_ASSERT("both held independently", a.owner == self && b.owner == self);

        kmutex_unlock(&b);
        TEST_ASSERT("unlocking b leaves a held", a.owner == self);
        kmutex_unlock(&a);
        TEST_ASSERT("both released", a.owner == NULL && b.owner == NULL);
    }

    TEST_SUITE_END("Mutex");
}
