/*
 * syscall_trace.c - Records system calls in the kernel log, and renders the records as text.
 */

#include "core/syscall_trace.h"

#include <stdarg.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "arch/uaccess.h"

#include "core/signals.h"
#include "core/syscall.h"
#include "sched/process.h"

#define SYSCALL_MAX_ARGS 6

// Copies a path argument's bytes to dest, unterminated, and returns its path_len.
static uint8_t record_path(uint64_t arg, char *dest)
{
    char path[SYSCALL_TRACE_PATH_MAX + 1];
    if (arg == 0 || arg >= USER_VA_LIMIT) {
        return SYSCALL_TRACE_NO_PATH;
    }

    long len = strncpy_from_user(path, (const char *)arg, sizeof(path));
    if (len == -ENAMETOOLONG) {
        len = SYSCALL_TRACE_PATH_MAX;
        memcpy(path + len - 3, "...", 3);
    }
    if (len < 0) {
        return SYSCALL_TRACE_NO_PATH;
    }
    memcpy(dest, path, (size_t)len);
    return (uint8_t)len;
}

void syscall_trace_enter(uint32_t pid, uint64_t nr, const uint64_t *args)
{
    const struct syscall_desc *desc = syscall_lookup(nr);
    struct syscall_enter_record enter = {
        .nr = nr,
        .pid = pid,
        .nargs = desc ? desc->nargs : SYSCALL_MAX_ARGS,
        .npaths = desc ? desc->npaths : 0,
    };

    char payload[KLOG_PAYLOAD_MAX];
    size_t len = sizeof(enter);
    memcpy(payload + len, args, enter.nargs * sizeof(args[0]));
    len += enter.nargs * sizeof(args[0]);

    for (int i = 0; i < enter.npaths; i++) {
        enter.path_len[i] = record_path(args[i], payload + len);
        if (enter.path_len[i] != SYSCALL_TRACE_NO_PATH) {
            len += enter.path_len[i];
        }
    }

    memcpy(payload, &enter, sizeof(enter));
    klog_write(KLOG_SYSCALL_ENTER, payload, len);
}

void syscall_trace_exit(uint32_t pid, uint64_t nr, int64_t ret)
{
    struct syscall_exit_record exit = {.nr = nr, .ret = ret, .pid = pid};
    klog_write(KLOG_SYSCALL_EXIT, &exit, sizeof(exit));
}

struct line {
    char *buf;
    size_t size;
    size_t len;
};

__attribute__((format(printf, 2, 3))) static void put(struct line *l, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    size_t room = l->size - l->len;
    size_t n = (size_t)vsnprintf(l->buf + l->len, room, fmt, args);
    va_end(args);
    l->len += n < room ? n : room - 1;
}

static void put_name(struct line *l, uint32_t pid, uint64_t nr)
{
    const struct syscall_desc *desc = syscall_lookup(nr);
    put(l, "syscall: pid %u ", pid);
    if (desc) {
        put(l, "%s", desc->name);
    } else {
        put(l, "syscall_%lu", nr);
    }
}

// Small numbers, of either sign, read as decimal; addresses and flag words as hex.
static void put_arg(struct line *l, uint64_t arg)
{
    if ((int64_t)arg > -4096 && (int64_t)arg < 4096) {
        put(l, "%ld", (int64_t)arg);
    } else {
        put(l, "0x%lx", arg);
    }
}

// The bytes are a user program's, so none may break the line or reach the terminal as a control.
static void put_path(struct line *l, const char *path, size_t len)
{
    put(l, "\"");
    for (size_t i = 0; i < len; i++) {
        put(l, "%c", path[i] >= ' ' && path[i] <= '~' ? path[i] : '?');
    }
    put(l, "\"");
}

static void format_enter(struct line *l, const char *payload)
{
    struct syscall_enter_record enter;
    memcpy(&enter, payload, sizeof(enter));
    const char *paths = payload + sizeof(enter) + enter.nargs * sizeof(uint64_t);

    put_name(l, enter.pid, enter.nr);
    put(l, "(");
    for (int i = 0; i < enter.nargs; i++) {
        if (i > 0) {
            put(l, ", ");
        }
        if (i < enter.npaths && enter.path_len[i] != SYSCALL_TRACE_NO_PATH) {
            put_path(l, paths, enter.path_len[i]);
            paths += enter.path_len[i];
        } else {
            uint64_t arg;
            memcpy(&arg, payload + sizeof(enter) + (size_t)i * sizeof(arg), sizeof(arg));
            put_arg(l, arg);
        }
    }
    put(l, ")");
}

static void format_exit(struct line *l, const char *payload)
{
    struct syscall_exit_record exit;
    memcpy(&exit, payload, sizeof(exit));

    put_name(l, exit.pid, exit.nr);
    put(l, " = ");
    if (exit.ret == -ERESTARTSYS || exit.ret == -ERESTARTNOHAND) {
        put(l, "? (interrupted)");
    } else if (exit.ret < 0 && exit.ret > -ERESTARTSYS) {
        put(l, "%ld (%s)", exit.ret, strerror((int)-exit.ret));
    } else {
        put_arg(l, (uint64_t)exit.ret);
    }
}

size_t syscall_trace_format(const struct klog_record *rec, const void *payload, char *buf,
                            size_t size)
{
    // Room is kept for the newline however long the line runs.
    struct line l = {.buf = buf, .size = size - 1, .len = 0};
    if (rec->type == KLOG_SYSCALL_ENTER) {
        format_enter(&l, payload);
    } else {
        format_exit(&l, payload);
    }
    buf[l.len++] = '\n';
    return l.len;
}
