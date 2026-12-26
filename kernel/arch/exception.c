/*
 * exception.c - AArch64 exception and interrupt handlers.
 */

#include "arch/exception.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "io.h"
#include "panic.h"
#include "uapi/errno.h"

#include "arch/uaccess.h"

#include "arch/irq.h"
#include "core/lock.h"
#include "core/lockdep.h"
#include "core/percpu.h"
#include "core/timer.h"
#include "core/signals.h"
#include "core/syscall.h"
#include "mm/guard_pool.h"
#include "mm/mmu.h"
#include "mm/addr.h"
#include "sched/sched.h"
#include "sched/process.h"
#include "driver/gic.h"

uint8_t exception_stacks[CPU_MAX_CORES][EXCEPTION_STACK_SIZE] __attribute__((aligned(16)));

extern unsigned long __ex_table_start[];
extern unsigned long __ex_table_end[];

// Exception Class values (EC field of ESR_EL1, bits [31:26])
#define EC_SVC              0x15
#define EC_INST_ABORT_LOWER 0x20
#define EC_INST_ABORT_SAME  0x21
#define EC_DATA_ABORT_LOWER 0x24
#define EC_DATA_ABORT_SAME  0x25

// Fault Status Code masks (IFSC/DFSC, bits [5:0] of ESR_EL1)
#define FSC_MASK           0x3F
#define FSC_TRANSLATION_L0 0x04
#define FSC_TRANSLATION_L3 0x07
#define FSC_PERMISSION_L1  0x0D
#define FSC_PERMISSION_L3  0x0F
#define FSC_EXT_ABORT      0x10
#define FSC_EXT_ABORT_WALK 0x14
#define FSC_ALIGNMENT      0x21

// How far below its stack a program's bad access still counts as running off the end of it.
#define USER_STACK_OVERFLOW_SPAN 0x10000UL

/*
 * exception_fixup - Attempts to recover from a kernel-space fault using the
 * exception table.
 *
 * Returns 1 if a fixup was found and applied, 0 otherwise.
 */
int exception_fixup(struct exception_trap_frame *tf)
{
    unsigned long *p;
    for (p = __ex_table_start; p < __ex_table_end; p += 2) {
        if (tf->elr_el1 == p[0]) {
            tf->elr_el1 = p[1];
            return 1;
        }
    }
    return 0;
}

static const char *fsc_to_string(uint32_t fsc)
{
    switch (fsc) {
        case 0x00:
            return "Address size fault, level 0";
        case 0x01:
            return "Address size fault, level 1";
        case 0x02:
            return "Address size fault, level 2";
        case 0x03:
            return "Address size fault, level 3";
        case 0x04:
            return "Translation fault, level 0";
        case 0x05:
            return "Translation fault, level 1";
        case 0x06:
            return "Translation fault, level 2";
        case 0x07:
            return "Translation fault, level 3";
        case 0x09:
            return "Access flag fault, level 1";
        case 0x0A:
            return "Access flag fault, level 2";
        case 0x0B:
            return "Access flag fault, level 3";
        case 0x0D:
            return "Permission fault, level 1";
        case 0x0E:
            return "Permission fault, level 2";
        case 0x0F:
            return "Permission fault, level 3";
        case 0x10:
            return "Synchronous external abort, not on walk";
        case 0x14:
            return "Synchronous external abort, on walk";
        case 0x21:
            return "Alignment fault";
        default:
            return "Unknown fault";
    }
}

/*
 * handle_abort - Handles instruction and data abort exceptions.
 *
 * Dispatches user-space aborts to process termination and kernel aborts
 * to the panic system. Includes CoW handling for permission faults.
 */
static void handle_abort(struct exception_trap_frame *tf, uint32_t ec, uintptr_t esr,
                         unsigned long far)
{
    uint32_t fsc = esr & FSC_MASK;
    int is_write =
        (ec == EC_DATA_ABORT_LOWER || ec == EC_DATA_ABORT_SAME) ? (int)((esr >> 6) & 1) : 0;
    int is_user_fault = (ec == EC_INST_ABORT_LOWER || ec == EC_DATA_ABORT_LOWER);
    int is_inst = (ec == EC_INST_ABORT_LOWER || ec == EC_INST_ABORT_SAME);

    /* Attempt Copy-on-Write for user permission faults before failing.
     * We also check if it's a kernel access to user memory (far < KERNEL_VMA).
     */
    if (is_write && (fsc >= FSC_PERMISSION_L1 && fsc <= FSC_PERMISSION_L3) && (far < KERNEL_VMA)) {
        struct process *p = process_current();
        if (p && p->user_pgd) {
            int cow_ret = mmu_handle_cow(p->user_pgd, far);
            if (cow_ret == 0) {
                return;
            }
            int pid = process_current_pid();
            if (cow_ret == -ENOMEM && pid > 0) {
                printk("\n[OOM] Out of memory for a copy-on-write page in PID %d (%s)\n", pid,
                       p->name);
                printk("  FAR_EL1  : 0x%016lx\n", far);
                printk("  ELR_EL1  : 0x%016lx  (faulting PC)\n", tf->elr_el1);
                printk("  Action   : SIGKILL to PID %d\n", pid);
                signal_raise_fault(SIGKILL);
                // A kernel access still unwinds through its fixup; the kill lands on return to EL0.
                if (is_user_fault) {
                    return;
                }
            }
        }
    }

    // Before the fixup, which would turn an overflowed copy into a plain -EFAULT.
    if (!is_user_fault && guard_pool_owns((void *)far)) {
        guard_pool_fault(tf, far, is_write);
    }

    if (exception_fixup(tf)) {
        return;
    }

    if (is_user_fault) {
        int pid = process_current_pid();
        if (pid < 0) {
            pr_err("[FAULT] user abort with no owning process — halting\n");
            while (1) {
                asm volatile("wfe");
            }
        }

        int sig = (fsc == FSC_ALIGNMENT || fsc == FSC_EXT_ABORT || fsc == FSC_EXT_ABORT_WALK)
                      ? SIGBUS
                      : SIGSEGV;

        /* A process that handles the fault gets no console output; the report
         * is for one that is about to die of it. */
        if (signal_raise_fault(sig)) {
            uintptr_t stack = process_current()->vaddr_user_stack;
            printk("\n[FAULT] %s abort in user process (PID %d)\n",
                   is_inst ? "Instruction" : "Data", pid);
            if (far < 0x1000) {
                printk("  Type     : Likely NULL pointer dereference (FAR < 4K)\n");
            } else if (far < stack && stack - far <= USER_STACK_OVERFLOW_SPAN) {
                printk("  Type     : Likely stack overflow (the stack is %d KB)\n",
                       (int)(PROCESS_USER_STACK_PAGES * PAGE_SIZE / 1024));
            }
            printk("  FAR_EL1  : 0x%016lx\n", far);
            printk("  ELR_EL1  : 0x%016lx  (faulting PC)\n", tf->elr_el1);
            printk("  ESR_EL1  : 0x%016lx\n", (unsigned long)esr);
            printk("  FSC      : %s\n", fsc_to_string(fsc));
            printk("  Access   : %s\n", is_inst ? "execute" : (is_write ? "write" : "read"));
            printk("  Action   : %s to PID %d\n", sig == SIGBUS ? "SIGBUS" : "SIGSEGV", pid);
        }
    } else {
        struct task *t = sched_current_task();
        if (t && kstack_guard_contains(t->stack, far)) {
            uintptr_t stack_base = (uintptr_t)t->stack + SCHED_STACK_GUARD_PAGES * PAGE_SIZE;
            uintptr_t stack_top = kstack_top(t->stack);
            pr_err("[KERNEL FAULT] Kernel stack overflow in task id=%lu pid=%u: SP=0x%016lx, stack "
                   "0x%016lx-0x%016lx\n",
                   t->id, t->pid, tf->sp_el1, stack_base, stack_top);
            PANIC_TF("Kernel stack overflow", tf);
        }

        if (far < 0x1000) {
            pr_err("[KERNEL FAULT] NULL pointer dereference (FAR=0x%016lx)\n", far);
        } else {
            pr_err("[KERNEL FAULT] %s at FAR=0x%016lx, FSC=%s\n",
                   is_inst ? "Instruction abort" : (is_write ? "Write fault" : "Read fault"), far,
                   fsc_to_string(fsc));
        }
        PANIC_TF("Unrecoverable kernel memory abort", tf);
    }
}

/*
 * exception_unhandled_vector - Fallback for exception vectors with no handler.
 *
 * Triggered for FIQs, SError, or EL2 vectors taken at EL1.
 */
void exception_unhandled_vector(void)
{
    unsigned long esr, elr, far;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, elr_el1" : "=r"(elr));
    asm volatile("mrs %0, far_el1" : "=r"(far));

    printk("\n[UNHANDLED VECTOR]\n");
    printk("  ESR_EL1  : 0x%016lx\n", esr);
    printk("  ELR_EL1  : 0x%016lx\n", elr);
    printk("  FAR_EL1  : 0x%016lx\n", far);

    PANIC("Unhandled exception vector");
}

static DEFINE_PER_CPU(int, irq_depth);

int irq_in_handler(void)
{
    // Masked, or a task moved between the two reads would see another core's depth.
    unsigned long flags = irq_save();
    int depth = this_cpu(irq_depth);
    irq_restore(flags);
    return depth != 0;
}

/*
 * exception_irq_handler - Top-level IRQ dispatcher.
 *
 * Owns the GIC acknowledge/end-of-interrupt pair; everything else, IPIs
 * included, is a handler claimed through request_irq. A handler returning
 * IRQ_HANDLED_RESCHED is rescheduled here, after the line is closed, because
 * sched_schedule() does not return.
 */
void exception_irq_handler(void)
{
    // Check for panic state before reading IAR to avoid locking up during shutdown
    if (kernel_panicked) {
        disable_interrupts();
        for (;;) {
            asm volatile("wfe");
        }
    }

    unsigned int iar = mmio_read(gic_c_iar);
    unsigned int irq_id = iar & 0x3FF;

    // Spurious interrupt — EOIR write is forbidden
    if (irq_id >= 1020) {
        return;
    }

    this_cpu(irq_depth)++;
    irq_result_t res = irq_dispatch(irq_id);
    this_cpu(irq_depth)--;

    mmio_write(gic_c_eoir, iar);

    struct task *t = sched_current_task();

    if (t == NULL) {
        return;
    }

    // The reschedule waits while the interrupted task holds a spinlock.
    if (res == IRQ_HANDLED_RESCHED || t->need_resched) {
        if (preempt_active()) {
            t->need_resched = 1;
            return;
        }

        sched_schedule();
    }
}

/*
 * exception_sync_handler - Top-level synchronous exception dispatcher.
 *
 * Routes SVC calls to the syscall handler and aborts to the memory fault handler.
 */
void exception_sync_handler(struct exception_trap_frame *tf)
{
    uintptr_t esr;
    unsigned long far;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, far_el1" : "=r"(far));

    /*
     * Syndrome captured, so this core can take exceptions again. ESR_EL1 and
     * FAR_EL1 are not banked: unmasking before reading them lets a preempting
     * task's own abort overwrite both, and this handler then resolves the fault
     * for someone else's address -- leaving the real faulting page unresolved.
     *
     * Exceptions from EL1 stay masked: a kernel fault can be taken inside a
     * critical section, where preemption would not be safe.
     */
    if ((tf->spsr_el1 & 0xF) == 0) {
        asm volatile("msr daifclr, #2" : : : "memory");
    }

    uint32_t ec = (uint32_t)((esr >> 26) & 0x3F);

    switch (ec) {
        case EC_SVC:
            syscall_handle(tf);
            break;

        case EC_INST_ABORT_LOWER:
        case EC_INST_ABORT_SAME:
        case EC_DATA_ABORT_LOWER:
        case EC_DATA_ABORT_SAME:
            handle_abort(tf, ec, esr, far);
            break;

        default: {
            /* From EL0 this is a bad instruction, not a kernel bug: panicking
             * would let any user program halt the machine. */
            if ((tf->spsr_el1 & 0xF) == 0) {
                if (signal_raise_fault(SIGILL)) {
                    printk("\n[FAULT] illegal instruction in PID %d (EC 0x%02x, ELR 0x%016lx)\n",
                           process_current_pid(), (unsigned int)ec, tf->elr_el1);
                }
                break;
            }

            pr_err("\n[KERNEL FAULT] Unhandled synchronous exception\n");
            printk("  EC       : 0x%02x\n", (unsigned int)ec);
            printk("  ESR_EL1  : 0x%016lx\n", (unsigned long)esr);
            printk("  FAR_EL1  : 0x%016lx\n", far);
            printk("  ELR_EL1  : 0x%016lx\n", tf->elr_el1);

            PANIC_TF("Unhandled exception class", tf);
        }
    }

    if ((tf->spsr_el1 & 0xF) == 0) {
        lockdep_assert_no_sleep_locks("return to user");
    }
}
