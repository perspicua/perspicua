/*
 * test_uaccess.c - A bad user pointer is an error return, never a kernel fault.
 */

#include "test.h"

#include <stddef.h>

#include "string.h"

#include "uapi/errno.h"

#include "arch/irq.h"
#include "arch/uaccess.h"

#include "core/lock.h"
#include "core/lockdep.h"
#include "mm/addr.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "sched/process.h"

// A canonical user-space address that is deliberately not mapped.
#define UNMAPPED_USER_VA 0x0000000040000000UL

// A separate VA for the page the string tests read from.
#define MAPPED_USER_VA 0x0000000050000000UL

// Installs pgd as the user address space. Interrupts stay off until leave_pgd: a tick would put the
// task's own back.
static unsigned long enter_pgd(unsigned long *pgd, unsigned long *saved_ttbr0)
{
    unsigned long irqf = irq_save();
    asm volatile("mrs %0, ttbr0_el1" : "=r"(*saved_ttbr0));
    mmu_switch_user(pgd, 0);
    return irqf;
}

static void leave_pgd(unsigned long irqf, unsigned long saved_ttbr0)
{
    asm volatile("msr ttbr0_el1, %0" ::"r"(saved_ttbr0) : "memory");
    asm volatile("dsb ish\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
    irq_restore(irqf);
}

#define COPY_AREA 192

// The copy itself, which has no stack frame of its own.
size_t uaccess_copy_from(void *dest, const void *src, size_t n);

static unsigned char pattern(size_t i)
{
    return (unsigned char)(i * 7 + 1);
}

// Whether dest holds n bytes of the pattern from src_off at dest_off, and 0xEE all around them.
static int copied_exactly(const unsigned char *dest, size_t dest_off, size_t src_off, size_t n)
{
    for (size_t i = 0; i < COPY_AREA; i++) {
        int inside = i >= dest_off && i < dest_off + n;
        if (dest[i] != (inside ? pattern(src_off + i - dest_off) : 0xEE)) {
            return 0;
        }
    }
    return 1;
}

// page is mapped at MAPPED_USER_VA, and nothing after it.
static void test_copy_shapes(unsigned long *pgd, unsigned char *page)
{
    static unsigned char kmem[COPY_AREA] __attribute__((aligned(16)));
    unsigned char *user = (unsigned char *)MAPPED_USER_VA;
    unsigned long ttbr0;
    int from_ok = 1, to_ok = 1, from_edge = 1, to_edge = 1;

    unsigned long irqf = enter_pgd(pgd, &ttbr0);
    for (size_t n = 0; n <= 150; n += n < 70 ? 1 : 5) {
        for (size_t off = 0; off < 16 * 16; off++) {
            size_t doff = off / 16, soff = off % 16;

            for (size_t i = 0; i < COPY_AREA; i++) {
                page[i] = pattern(i);
            }
            memset(kmem, 0xEE, COPY_AREA);
            from_ok &= copy_from_user(kmem + doff, user + soff, n) == 0
                       && copied_exactly(kmem, doff, soff, n);

            for (size_t i = 0; i < COPY_AREA; i++) {
                kmem[i] = pattern(i);
            }
            memset(page, 0xEE, COPY_AREA);
            to_ok &= copy_to_user(user + doff, kmem + soff, n) == 0
                     && copied_exactly(page, doff, soff, n);
        }
    }

    // n bytes, of which the last past are on the unmapped page
    unsigned char *edge = page + PAGE_SIZE - COPY_AREA;
    unsigned char *uedge = user + PAGE_SIZE - COPY_AREA;
    for (size_t reach = 0; reach <= 140; reach += reach < 70 ? 1 : 3) {
        for (size_t mix = 0; mix < 16 * 3; mix++) {
            size_t koff = mix % 16, past = 1 + mix / 16 * 20, start = COPY_AREA - reach;

            for (size_t i = 0; i < COPY_AREA; i++) {
                edge[i] = pattern(i);
            }
            memset(kmem, 0xEE, COPY_AREA);
            from_edge &= copy_from_user(kmem + koff, uedge + start, reach + past) == past
                         && copied_exactly(kmem, koff, start, reach);

            for (size_t i = 0; i < COPY_AREA; i++) {
                kmem[i] = pattern(i);
            }
            memset(edge, 0xEE, COPY_AREA);
            to_edge &= copy_to_user(uedge + start, kmem + koff, reach + past) == past
                       && copied_exactly(edge, start, koff, reach);
        }
    }
    leave_pgd(irqf, ttbr0);

    TEST_ASSERT("copy_from_user is exact at every size and alignment", from_ok);
    TEST_ASSERT("copy_to_user is exact at every size and alignment", to_ok);
    TEST_ASSERT("copy_from_user stops at the first unmapped byte", from_edge);
    TEST_ASSERT("copy_to_user stops at the first unmapped byte", to_edge);
}

static void test_range_checks(void)
{
    static char kbuf[64];
    const void *last = (const void *)(USER_VA_LIMIT - 8);

    TEST_ASSERT("the last bytes of user space are in range", access_ok(last, 8));
    TEST_ASSERT("one more is not", !access_ok(last, 9));
    TEST_ASSERT("nor is a length that wraps", !access_ok(last, (size_t)-1));
    TEST_ASSERT("nor a kernel address", !access_ok(kbuf, 1));

    memset(kbuf, 0xA5, sizeof(kbuf));
    TEST_ASSERT_EQ("copy_from_user refuses a kernel source", copy_from_user(kbuf, kbuf + 32, 16),
                   16);
    TEST_ASSERT_EQ("copy_to_user refuses a kernel target", copy_to_user(kbuf, kbuf + 32, 16), 16);
    TEST_ASSERT_EQ("strncpy_from_user refuses one too", strncpy_from_user(kbuf, kbuf + 32, 16),
                   -EFAULT);
    TEST_ASSERT_EQ("copying nothing is fine anywhere", copy_to_user(NULL, kbuf, 0), 0);

#ifdef CONFIG_LOCKDEP
    static spinlock_t lock = SPINLOCK_INIT;
    lockdep_test_quiet(1);
    int before = lockdep_test_violations();
    unsigned long flags = spin_lock_irqsave(&lock);
    copy_from_user(kbuf, (const void *)UNMAPPED_USER_VA, 1);
    copy_to_user((void *)UNMAPPED_USER_VA, kbuf, 1);
    strncpy_from_user(kbuf, (const char *)UNMAPPED_USER_VA, 1);
    spin_unlock_irqrestore(&lock, flags);
    int caught = lockdep_test_violations() - before;
    lockdep_test_quiet(0);
    TEST_ASSERT_EQ("each copy reports a held spinlock", caught, 3);
#endif
}

void test_uaccess(void)
{
    TEST_SUITE_BEGIN("User Access");

    static char kbuf[64];

    // degenerate arguments are rejected rather than dereferenced
    {
        TEST_ASSERT_EQ("NULL pointer rejected", syscall_validate_user_buffer(NULL, 8, 0), 0);
        TEST_ASSERT_EQ("zero length rejected",
                       syscall_validate_user_buffer((void *)UNMAPPED_USER_VA, 0, 0), 0);
    }

    // a kernel address must never pass as a user buffer
    {
        TEST_ASSERT_EQ("kernel address rejected",
                       syscall_validate_user_buffer(kbuf, sizeof(kbuf), 0), 0);
        TEST_ASSERT_EQ("kernel address rejected for write",
                       syscall_validate_user_buffer(kbuf, sizeof(kbuf), 1), 0);
        TEST_ASSERT_EQ("KERNEL_VMA boundary rejected",
                       syscall_validate_user_buffer((void *)KERNEL_VMA, 8, 0), 0);
    }

    // A length that wraps past the top of the address space is refused, not truncated.
    {
        TEST_ASSERT_EQ("wrap-around rejected",
                       syscall_validate_user_buffer((void *)0xFFFFFFFFFFFFFFF0UL, 64, 0), 0);
        TEST_ASSERT_EQ("range crossing into kernel rejected",
                       syscall_validate_user_buffer((void *)(KERNEL_VMA - 8), 64, 0), 0);
    }

    // an unmapped user address is well-formed but has no translation
    {
        TEST_ASSERT_EQ("unmapped user VA rejected",
                       syscall_validate_user_buffer((void *)UNMAPPED_USER_VA, 64, 0), 0);
    }

    // The copy helpers recover from a fault through the fixup table; reaching these proves it.
    {
        memset(kbuf, 0xA5, sizeof(kbuf));

        size_t res = copy_from_user(kbuf, (const void *)UNMAPPED_USER_VA, 32);
        TEST_ASSERT("copy_from_user on unmapped VA fails", res != 0);
        TEST_ASSERT("copy_from_user left destination untouched", (unsigned char)kbuf[0] == 0xA5);

        res = copy_to_user((void *)UNMAPPED_USER_VA, kbuf, 32);
        TEST_ASSERT("copy_to_user to unmapped VA fails", res != 0);
    }

    // strncpy_from_user must fail on a bad source without writing a string
    {
        memset(kbuf, 0xA5, sizeof(kbuf));
        long res = strncpy_from_user(kbuf, (const char *)UNMAPPED_USER_VA, sizeof(kbuf));
        TEST_ASSERT("strncpy_from_user on unmapped VA fails", res < 0);
        TEST_ASSERT("strncpy_from_user terminates on fault", kbuf[0] == '\0');
    }

    // strncpy_from_user always terminates what it returns, checked against a page EL0 can read.
    {
        unsigned long *pgd = mmu_create_user_pgd();
        void *page = pmm_alloc_page();
        TEST_ASSERT("scratch pgd and page allocated", pgd != NULL && page != NULL);

        mmu_user_map_page(pgd, MAPPED_USER_VA, V2P(page), MMU_PAGE_USER_DATA);
        strcpy((char *)page, "abcdefghij"); // 10 chars

        unsigned long saved_ttbr0;
        unsigned long irqf = enter_pgd(pgd, &saved_ttbr0);

        const char *usrc = (const char *)MAPPED_USER_VA;

        memset(kbuf, 0xA5, sizeof(kbuf));
        long res = strncpy_from_user(kbuf, usrc, sizeof(kbuf));
        TEST_ASSERT_EQ("full copy returns the length", res, 10);
        TEST_ASSERT("full copy is terminated", strcmp(kbuf, "abcdefghij") == 0);

        // exactly enough room for the string and its terminator
        memset(kbuf, 0xA5, sizeof(kbuf));
        res = strncpy_from_user(kbuf, usrc, 11);
        TEST_ASSERT_EQ("exact fit returns the length", res, 10);
        TEST_ASSERT("exact fit is terminated", strcmp(kbuf, "abcdefghij") == 0);

        // one byte short: must report truncation, never a bare prefix
        memset(kbuf, 0xA5, sizeof(kbuf));
        res = strncpy_from_user(kbuf, usrc, 10);
        TEST_ASSERT_EQ("truncation reported", res, -ENAMETOOLONG);
        TEST_ASSERT("truncated buffer is terminated", kbuf[9] == '\0');
        TEST_ASSERT("truncated buffer holds the prefix", strcmp(kbuf, "abcdefghi") == 0);

        // a single byte can only hold a terminator
        memset(kbuf, 0xA5, sizeof(kbuf));
        res = strncpy_from_user(kbuf, usrc, 1);
        TEST_ASSERT_EQ("count 1 reports truncation", res, -ENAMETOOLONG);
        TEST_ASSERT("count 1 still terminates", kbuf[0] == '\0');

        // an empty source fits in one byte
        ((char *)page)[0] = '\0';
        memset(kbuf, 0xA5, sizeof(kbuf));
        res = strncpy_from_user(kbuf, usrc, 1);
        TEST_ASSERT_EQ("empty string in one byte returns 0", res, 0);
        TEST_ASSERT("empty string is terminated", kbuf[0] == '\0');

        // zero and negative counts have nowhere to put a terminator
        TEST_ASSERT_EQ("count 0 rejected", strncpy_from_user(kbuf, usrc, 0), -ENAMETOOLONG);
        TEST_ASSERT_EQ("negative count rejected", strncpy_from_user(kbuf, usrc, -1), -ENAMETOOLONG);

        leave_pgd(irqf, saved_ttbr0);
        test_copy_shapes(pgd, page);

        // Frees the mapped page along with the tables.
        mmu_destroy_user_pgd(pgd);
    }

    test_range_checks();

    // an EL1 sync exception must not land its frame on the interrupted stack
    {
        static char test_buf[64];
        unsigned long sp;
        int paint_intact = 1;

        unsigned long flags = irq_save();
        asm volatile("mov %0, sp" : "=r"(sp));

        volatile unsigned char *paint = (volatile unsigned char *)(sp - 1024);
        for (int i = 0; i < 1024; i++) {
            paint[i] = 0x5A;
        }

        size_t res = uaccess_copy_from(test_buf, (const void *)UNMAPPED_USER_VA, 16);

        for (int i = 0; i < 1024; i++) {
            if (paint[i] != 0x5A) {
                paint_intact = 0;
                break;
            }
        }
        irq_restore(flags);

        TEST_ASSERT("uaccess fault left kernel stack paint intact", paint_intact);
        TEST_ASSERT_EQ("and nothing was copied", res, 16);
    }

    TEST_SUITE_END("User Access");
}
