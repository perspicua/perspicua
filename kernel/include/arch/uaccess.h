/*
 * uaccess.h - Fault-safe copies between kernel and user address spaces.
 */

#ifndef PERSPICUA_ARCH_UACCESS_H
#define PERSPICUA_ARCH_UACCESS_H

#include <stddef.h>

// Forward declaration for the exception_trap_frame struct
struct exception_trap_frame;

// Whether the range lies in user space. Says nothing about what is mapped there.
int access_ok(const void *ptr, size_t len);

// Whether the range is mapped for the access now. A hint for failing early: only the copy itself
// tells whether it works.
int syscall_validate_user_buffer(const void *ptr, size_t len, int writable);

/*
 * The copies check the range themselves and stop at the first byte that cannot be reached. No
 * spinlock may be held. Both return the bytes not copied; 0 on success.
 */
size_t copy_from_user(void *dest, const void *src, size_t n);
size_t copy_to_user(void *dest, const void *src, size_t n);

// At most count - 1 bytes, always terminated; the length, -ENAMETOOLONG, or -EFAULT.
long strncpy_from_user(char *dest, const char *src, long count);

/*
 * Checks if a fault occurred in a safe copy routine and applies fixups.
 * Returns 1 if a fixup was applied, 0 otherwise.
 */
int exception_fixup(struct exception_trap_frame *tf);

#endif // PERSPICUA_ARCH_UACCESS_H
