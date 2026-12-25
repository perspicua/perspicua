/*
 * backtrace.h - Bounded stack backtrace walker for panic and kdb.
 */

#ifndef PERSPICUA_DEBUG_BACKTRACE_H
#define PERSPICUA_DEBUG_BACKTRACE_H

typedef void (*backtrace_printf_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

int backtrace_frame_ok(unsigned long fp);

void backtrace_print(unsigned long fp, int max_lines, backtrace_printf_fn print_fn);

// Fills pcs with the return addresses of the caller's frames, innermost first; the unused tail is 0.
void backtrace_save(unsigned long *pcs, int max);

// Prints what backtrace_save stored.
void backtrace_print_saved(const unsigned long *pcs, int max, backtrace_printf_fn print_fn);

struct task;

// Where a task that is not running was switched out: only valid while it cannot run.
void backtrace_print_task(const struct task *t, int max_lines, backtrace_printf_fn print_fn);

#endif // PERSPICUA_DEBUG_BACKTRACE_H
