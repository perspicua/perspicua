/*
 * uaccess.c - The checks around every user-memory copy; the copies themselves are in uaccess.S.
 */

#include "arch/uaccess.h"

#include <stddef.h>
#include <stdint.h>

#include "uapi/errno.h"

#include "core/lockdep.h"
#include "sched/process.h"

size_t uaccess_copy_from(void *dest, const void *src, size_t n);
size_t uaccess_copy_to(void *dest, const void *src, size_t n);
long uaccess_strncpy_from(char *dest, const char *src, long count);

_Static_assert((USER_VA_LIMIT & (USER_VA_LIMIT - 1)) == 0, "the mask needs a power of two");

// Changes nothing in a pointer access_ok passed; keeps a mispredicted copy off kernel memory.
static uintptr_t masked(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    asm volatile("" : "+r"(addr));
    return addr & (USER_VA_LIMIT - 1);
}

int access_ok(const void *ptr, size_t len)
{
    uintptr_t addr = (uintptr_t)ptr;
    return addr < USER_VA_LIMIT && len <= USER_VA_LIMIT - addr;
}

size_t copy_from_user(void *dest, const void *src, size_t n)
{
    lockdep_assert_preemptible("copy_from_user");
    if (n == 0 || !access_ok(src, n)) {
        return n;
    }
    return uaccess_copy_from(dest, (const void *)masked(src), n);
}

size_t copy_to_user(void *dest, const void *src, size_t n)
{
    lockdep_assert_preemptible("copy_to_user");
    if (n == 0 || !access_ok(dest, n)) {
        return n;
    }
    return uaccess_copy_to((void *)masked(dest), src, n);
}

long strncpy_from_user(char *dest, const char *src, long count)
{
    lockdep_assert_preemptible("strncpy_from_user");
    if (count < 1) {
        return -ENAMETOOLONG;
    }
    if (!access_ok(src, 1)) {
        dest[0] = '\0';
        return -EFAULT;
    }

    long room = (long)(USER_VA_LIMIT - (uintptr_t)src);
    long len = uaccess_strncpy_from(dest, (const char *)masked(src), count < room ? count : room);
    if (len == -ENAMETOOLONG && room < count) {
        dest[0] = '\0';
        return -EFAULT;
    }
    return len;
}
