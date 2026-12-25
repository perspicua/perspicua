/*
 * syscall_trace.h - System calls as kernel log records, for processes that /proc/<pid>/trace names.
 */

#ifndef PERSPICUA_CORE_SYSCALL_TRACE_H
#define PERSPICUA_CORE_SYSCALL_TRACE_H

#include <stddef.h>
#include <stdint.h>

#include "core/klog.h"

#define SYSCALL_TRACE_PATHS 2

// A longer path keeps its start and ends in "...".
#define SYSCALL_TRACE_PATH_MAX 96

// path_len for a pointer that could not be read.
#define SYSCALL_TRACE_NO_PATH 0xFF

// KLOG_SYSCALL_ENTER's payload: this, nargs 64-bit register values, then the paths' bytes.
struct syscall_enter_record {
    uint64_t nr;
    uint32_t pid;
    uint8_t nargs;
    uint8_t npaths; // how many of the leading arguments are paths
    uint8_t path_len[SYSCALL_TRACE_PATHS];
};

// KLOG_SYSCALL_EXIT's payload. A call that does not return, such as exit, has none.
struct syscall_exit_record {
    uint64_t nr;
    int64_t ret;
    uint32_t pid;
    uint32_t reserved;
};

_Static_assert(sizeof(struct syscall_enter_record) == 16, "a stored format");
_Static_assert(sizeof(struct syscall_exit_record) == 24, "a stored format");
_Static_assert(sizeof(struct syscall_enter_record) + 6 * sizeof(uint64_t)
                       + SYSCALL_TRACE_PATHS * SYSCALL_TRACE_PATH_MAX
                   <= KLOG_PAYLOAD_MAX,
               "an enter record must fit the log's payload");

// args is x0-x5. Reads paths from user memory, so the caller holds no spinlock.
void syscall_trace_enter(uint32_t pid, uint64_t nr, const uint64_t *args);
void syscall_trace_exit(uint32_t pid, uint64_t nr, int64_t ret);

// Renders either record as one line into buf, cut at size, and returns the length written.
size_t syscall_trace_format(const struct klog_record *rec, const void *payload, char *buf,
                            size_t size);

#endif // PERSPICUA_CORE_SYSCALL_TRACE_H
