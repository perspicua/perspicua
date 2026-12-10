/*
 * syscall.h - Public API for the system call dispatcher.
 */

#ifndef PERSPICUA_CORE_SYSCALL_H
#define PERSPICUA_CORE_SYSCALL_H

#include <stddef.h>
#include <stdint.h>

#include "arch/exception.h"
#include "uapi/syscalls.h"

#define SYSCALL_MAX_MMAP_SIZE (256UL * 1024 * 1024)

int syscall_validate_user_buffer(const void *ptr, size_t len, int writable);

struct syscall_desc {
    int64_t (*handler)(struct exception_trap_frame *tf);
    const char *name;
    uint8_t nargs;
    uint8_t npaths; // how many of the leading arguments are paths, for the trace
};

// NULL for a number no call has.
const struct syscall_desc *syscall_lookup(uint64_t nr);

void syscall_handle(struct exception_trap_frame *tf);

#ifdef CONFIG_TESTS
// Set to make the next result copied out to user memory fail, as a mapping changed under it would.
extern volatile int syscall_test_fail_copy_out;

// Run once inside the next result copy-out, so a test can change state in that window.
extern void (*volatile syscall_test_copy_out_hook)(void);
#endif

#endif // PERSPICUA_CORE_SYSCALL_H
