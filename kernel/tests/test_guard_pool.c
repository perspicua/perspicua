/*
 * test_guard_pool.c - Sampled allocations: a stray access faults, and the report names who.
 */

#include "test.h"

#include <stdarg.h>
#include <stddef.h>

#include "string.h"

#include "mm/guard_pool.h"
#include "mm/heap.h"
#include "mm/slab.h"

static char report[4096];
static size_t report_len;

static void capture(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void capture(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(report + report_len, sizeof(report) - report_len, fmt, args);
    va_end(args);
    if (n > 0) {
        report_len += (size_t)n;
        if (report_len >= sizeof(report)) {
            report_len = sizeof(report) - 1;
        }
    }
}

static int reported(const char *text)
{
    return strstr(report, text) != NULL;
}

static void clear_report(void)
{
    report[0] = '\0';
    report_len = 0;
}

// Returns 1 if the access faulted.
__attribute__((noinline)) static int guard_probe_write(volatile unsigned char *p)
{
    int faulted = 0;
    asm volatile("1: strb wzr, [%1]\n"
                 "   b 3f\n"
                 "2: mov %w0, #1\n"
                 "3:\n"
                 ".pushsection __ex_table, \"a\"\n"
                 ".align 3\n"
                 ".quad 1b, 2b\n"
                 ".popsection\n"
                 : "+r"(faulted)
                 : "r"(p)
                 : "memory");
    return faulted;
}

__attribute__((noinline)) static int guard_probe_read(const volatile unsigned char *p)
{
    int faulted = 0;
    asm volatile("1: ldrb wzr, [%1]\n"
                 "   b 3f\n"
                 "2: mov %w0, #1\n"
                 "3:\n"
                 ".pushsection __ex_table, \"a\"\n"
                 ".align 3\n"
                 ".quad 1b, 2b\n"
                 ".popsection\n"
                 : "+r"(faulted)
                 : "r"(p)
                 : "memory");
    return faulted;
}

__attribute__((noipa)) static unsigned char *guard_test_allocates(unsigned long size)
{
    unsigned char *p = heap_malloc(size);
    asm volatile("" : : : "memory");
    return p;
}

__attribute__((noipa)) static void guard_test_frees(void *p)
{
    heap_free(p);
    asm volatile("" : : : "memory");
}

void test_guard_pool(void)
{
    TEST_SUITE_BEGIN("Guard Pool");

    unsigned long interval = guard_pool_test_set_interval(1);
    guard_pool_test_catch(capture);

    unsigned char *p = guard_test_allocates(64);
    TEST_ASSERT("setup: a sampled object", p && guard_pool_owns(p));
    TEST_ASSERT("sampled object is not a slab's", !slab_owns(p));
    TEST_ASSERT_EQ("sampled object ends its page", ((unsigned long)p + 64) % PAGE_SIZE, 0);

    // One byte past the end faults at the store, and the report says whose object it was.
    clear_report();
    TEST_ASSERT_EQ("last byte is writable", guard_probe_write(p + 63), 0);
    TEST_ASSERT_EQ("nothing reported yet", report_len, 0);
    TEST_ASSERT_EQ("one byte past the end faults", guard_probe_write(p + 64), 1);
    TEST_ASSERT("report: overflow", reported("overflow: write"));
    TEST_ASSERT("report: how far", reported("64 bytes, 1 bytes past its last"));
    TEST_ASSERT("report: the faulting function", reported("<guard_probe_write+"));
    TEST_ASSERT("report: who allocated", reported("<guard_test_allocates+"));
    TEST_ASSERT("report: a live object has no free", !reported("freed by"));

    // After the free, any access faults, and both ends of the object's life are named.
    guard_test_frees(p);
    clear_report();
    TEST_ASSERT_EQ("read after free faults", guard_probe_read(p + 8), 1);
    TEST_ASSERT("report: use after free", reported("use after free: read"));
    TEST_ASSERT("report: where in the object", reported("at offset 8"));
    TEST_ASSERT("report: who allocated it", reported("<guard_test_allocates+"));
    TEST_ASSERT("report: who freed it", reported("freed by") && reported("<guard_test_frees+"));

    clear_report();
    heap_free(p);
    TEST_ASSERT("double free reported", reported("double free"));

    // A freed page is held back while others serve.
    {
        int reused = 0;
        for (int i = 0; i < GUARD_POOL_SLOTS / 4; i++) {
            unsigned char *q = heap_malloc(64);
            reused |= q == p;
            heap_free(q);
        }
        TEST_ASSERT("freed page is held back", !reused);
    }

    // Slack before a 16-byte boundary cannot fault, so its damage is found at the free.
    {
        unsigned char *q = heap_malloc(24);
        clear_report();
        q[24] = 1;
        heap_free(q);
        TEST_ASSERT("damage inside the page found at free", reported("found when it was freed"));

        q = heap_malloc(24);
        clear_report();
        memset(q, 0, 24);
        heap_free(q);
        TEST_ASSERT_EQ("clean object frees quietly", report_len, 0);
    }

    // Above the slab classes, and filling its page, so the byte before it is a guard's.
    {
        unsigned char *q = heap_malloc(PAGE_SIZE);
        TEST_ASSERT("a page-sized object is sampled", q && guard_pool_owns(q));
        clear_report();
        TEST_ASSERT_EQ("one byte before faults", guard_probe_write(q - 1), 1);
        TEST_ASSERT("report: underflow", reported("underflow") && reported("1 bytes before it"));
        heap_free(q);

        q = heap_malloc(PAGE_SIZE + 1);
        TEST_ASSERT("a larger object is the heap's", q && !guard_pool_owns(q));
        heap_free(q);

        q = slab_alloc(32);
        TEST_ASSERT("a direct slab allocation is sampled", q && guard_pool_owns(q));
        slab_free(q);
    }

    // A pool with too few free pages hands the allocation back to the slab.
    {
        static unsigned char *held[GUARD_POOL_SLOTS + 4];
        int sampled = 0, failed = 0;
        for (int i = 0; i < GUARD_POOL_SLOTS + 4; i++) {
            held[i] = heap_malloc(128);
            failed += held[i] == NULL;
            sampled += guard_pool_owns(held[i]);
        }
        TEST_ASSERT_EQ("no allocation fails for a full pool", failed, 0);
        TEST_ASSERT("the pool keeps some pages back", sampled > 0 && sampled < GUARD_POOL_SLOTS);
        for (int i = 0; i < GUARD_POOL_SLOTS + 4; i++) {
            heap_free(held[i]);
        }
    }

    {
        guard_pool_test_set_interval(0);
        int sampled = 0;
        for (int i = 0; i < 100; i++) {
            void *q = heap_malloc(64);
            sampled += guard_pool_owns(q);
            heap_free(q);
        }
        TEST_ASSERT_EQ("interval 0 samples nothing", sampled, 0);

        guard_pool_test_set_interval(100);
        for (int i = 0; i < 2000; i++) {
            void *q = heap_malloc(64);
            sampled += guard_pool_owns(q);
            heap_free(q);
        }
        TEST_ASSERT("interval 100 samples about 1 in 100", sampled >= 10 && sampled <= 45);
    }

    guard_pool_test_catch(NULL);
    guard_pool_test_set_interval(interval);

    TEST_SUITE_END("Guard Pool");
}
