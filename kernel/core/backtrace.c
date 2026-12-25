/*
 * backtrace.c - Bounded stack backtrace walker for panic and kdb.
 */

#include "debug/backtrace.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/exception.h"
#include "panic.h"
#include "sched/sched.h"

extern char _stack_bottom[];
extern char _stack_top[];

// Whether fp lies in owner's usable kernel stack, a boot stack or an exception stack.
static int frame_in_known_stack(unsigned long fp, const struct task *owner)
{
    if ((fp & 0x7UL) != 0) {
        return 0;
    }

    // Usable kernel stack of the owner: [base + guard, top)
    const struct task *t = owner;
    if (t && t->stack) {
        uintptr_t task_base = (uintptr_t)t->stack + SCHED_STACK_GUARD_PAGES * PAGE_SIZE;
        uintptr_t task_top = kstack_top(t->stack);
        if (fp >= task_base && fp + 16 <= task_top) {
            return 1;
        }
    }

    // Boot stacks from linker script: [_stack_bottom, _stack_top)
    uintptr_t boot_base = (uintptr_t)_stack_bottom;
    uintptr_t boot_top = (uintptr_t)_stack_top;
    if (fp >= boot_base && fp + 16 <= boot_top) {
        return 1;
    }

    // Per-core dedicated exception stacks
    for (int c = 0; c < CPU_MAX_CORES; c++) {
        uintptr_t exc_base = (uintptr_t)exception_stacks[c];
        uintptr_t exc_top = exc_base + EXCEPTION_STACK_SIZE;
        if (fp >= exc_base && fp + 16 <= exc_top) {
            return 1;
        }
    }

    return 0;
}

int backtrace_frame_ok(unsigned long fp)
{
    return frame_in_known_stack(fp, sched_current_task());
}

static void emit_frame_line(backtrace_printf_fn print_fn, int line_idx, unsigned long ret_addr,
                            int run_count)
{
    unsigned long offset = 0;
    const char *sym = panic_resolve_symbol(ret_addr, &offset);

    if (sym) {
        if (run_count > 1) {
            print_fn("  #%-2d  0x%016lx <%s+0x%lx>  x%d\n", line_idx, ret_addr, sym, offset,
                     run_count);
        } else {
            print_fn("  #%-2d  0x%016lx <%s+0x%lx>\n", line_idx, ret_addr, sym, offset);
        }
    } else {
        if (run_count > 1) {
            print_fn("  #%-2d  0x%016lx  x%d\n", line_idx, ret_addr, run_count);
        } else {
            print_fn("  #%-2d  0x%016lx\n", line_idx, ret_addr);
        }
    }
}

// Walks the frame chain from fp, trusting only frames on owner's stack or the shared ones.
static void walk_frames(unsigned long fp, const struct task *owner, int max_lines,
                        backtrace_printf_fn print_fn)
{
    if (!fp) {
        print_fn("  (frame pointer is NULL)\n");
        return;
    }

    if (!frame_in_known_stack(fp, owner)) {
        print_fn("  [frame pointer 0x%016lx outside known stack]\n", fp);
        return;
    }

    unsigned long cur_ret = 0;
    int run_count = 0;
    int line_idx = 0;

    while (frame_in_known_stack(fp, owner)) {
        unsigned long *frame = (unsigned long *)fp;
        unsigned long next_fp = frame[0];
        unsigned long ret_addr = frame[1];

        if (run_count == 0) {
            cur_ret = ret_addr;
            run_count = 1;
        } else if (ret_addr == cur_ret) {
            run_count++;
        } else {
            if (line_idx < max_lines) {
                emit_frame_line(print_fn, line_idx, cur_ret, run_count);
            }
            line_idx++;
            cur_ret = ret_addr;
            run_count = 1;
        }

        if (next_fp <= fp) {
            fp = next_fp;
            break;
        }
        fp = next_fp;
    }

    if (run_count > 0) {
        if (line_idx < max_lines) {
            emit_frame_line(print_fn, line_idx, cur_ret, run_count);
        }
        line_idx++;
    }

    if (fp != 0 && !frame_in_known_stack(fp, owner)) {
        print_fn("  [frame pointer 0x%016lx outside known stack]\n", fp);
    }
}

void backtrace_print(unsigned long fp, int max_lines, backtrace_printf_fn print_fn)
{
    walk_frames(fp, sched_current_task(), max_lines, print_fn);
}

void backtrace_print_task(const struct task *t, int max_lines, backtrace_printf_fn print_fn)
{
    walk_frames(t->context.fp, t, max_lines, print_fn);
}

__attribute__((noinline)) void backtrace_save(unsigned long *pcs, int max)
{
    const struct task *t = sched_current_task();
    unsigned long fp = (unsigned long)__builtin_frame_address(0);
    int n = 0;

    while (n < max && frame_in_known_stack(fp, t)) {
        const unsigned long *frame = (const unsigned long *)fp;
        pcs[n++] = frame[1];
        if (frame[0] <= fp) {
            break;
        }
        fp = frame[0];
    }
    while (n < max) {
        pcs[n++] = 0;
    }
}

void backtrace_print_saved(const unsigned long *pcs, int max, backtrace_printf_fn print_fn)
{
    for (int i = 0; i < max && pcs[i]; i++) {
        emit_frame_line(print_fn, i, pcs[i], 1);
    }
}
