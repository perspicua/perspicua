/*
 * panic.c - Implementation of the kernel panic handler.
 *
 * Halts all CPU cores on an unrecoverable error and emits a diagnostic
 * report containing register state, task info, and stack backtrace.
 */

#include "panic.h"

#include <stdarg.h>
#include <stddef.h>

#include "stdio.h"

#include "arch/exception.h"

#include "arch/irq.h"
#include "core/ipi.h"
#include "core/reboot.h"
#include "core/timer.h"
#include "debug/backtrace.h"
#include "debug/kdb.h"
#include "driver/fb_console.h"
#include "driver/uart.h"
#include "driver/watchdog.h"
#include "sched/sched.h"

// Global state for core synchronization during panic.
volatile int kernel_panicked = 0;

#define PANIC_MAX_FRAMES 16

/*
 * panic_printf - Formatted output for the panic report.
 *
 * Not printf: that takes printf_lock, and a panic triggered while this core
 * already holds it (mid printk/printf elsewhere) would spin on a lock it
 * owns itself. vprintf does the formatting without touching it -- same
 * reasoning as kdb_printf, which this report hands off to once KDB starts.
 */
__attribute__((format(printf, 1, 2))) static void panic_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

// Decodes Exception Class (EC) for diagnostic output.
static void print_ec(unsigned int ec)
{
    switch (ec) {
        case 0x01:
            panic_printf("  [WFI/WFE]\n");
            break;
        case 0x15:
            panic_printf("  [SVC AArch64]\n");
            break;
        case 0x20:
            panic_printf("  [Inst Abort, lower EL]\n");
            break;
        case 0x21:
            panic_printf("  [Inst Abort, same EL]\n");
            break;
        case 0x24:
            panic_printf("  [Data Abort, lower EL]\n");
            break;
        case 0x25:
            panic_printf("  [Data Abort, same EL]\n");
            break;
        case 0x2C:
            panic_printf("  [SP Alignment Fault]\n");
            break;
        case 0x30:
            panic_printf("  [FP Exception]\n");
            break;
        case 0x3C:
            panic_printf("  [BRK instruction]\n");
            break;
        default:
            panic_printf("  [EC=0x%02x]\n", ec);
            break;
    }
}

static void panic_dump_tf_registers(struct exception_trap_frame *tf)
{
    panic_printf("\n--- Registers (from exception trap frame) ---\n");

    for (int i = 0; i < 30; i += 2) {
        panic_printf("  x%-2d: 0x%016lx   x%-2d: 0x%016lx\n", i, tf->x[i], i + 1, tf->x[i + 1]);
    }
    panic_printf("  x30: 0x%016lx\n", tf->x30);

    panic_printf("\n--- System Registers (from trap frame) ---\n");
    panic_printf("  ELR_EL1  : 0x%016lx  (faulting PC)", tf->elr_el1);
    unsigned long offset;
    const char *sym = panic_resolve_symbol(tf->elr_el1, &offset);
    if (sym) {
        panic_printf(" <%s+0x%lx>", sym, offset);
    }
    panic_printf("\n");
    if (tf->sp_el1) {
        panic_printf("  SP       : 0x%016lx\n", tf->sp_el1);
    }
    panic_printf("  SP_EL0   : 0x%016lx\n", tf->sp_el0);
    panic_printf("  SPSR_EL1 : 0x%016lx\n", tf->spsr_el1);

    unsigned long esr, far_reg;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, far_el1" : "=r"(far_reg));

    panic_printf("  ESR_EL1  : 0x%016lx", esr);
    print_ec((unsigned int)((esr >> 26) & 0x3F));
    panic_printf("  FAR_EL1  : 0x%016lx\n", far_reg);
}

// Captures and prints key AArch64 registers from EL1 context.
static void panic_dump_live_registers(void)
{
    unsigned long sp, lr, spsr, esr, far_reg;

    asm volatile("mov %0, sp" : "=r"(sp));
    asm volatile("mov %0, x30" : "=r"(lr));
    asm volatile("mrs %0, spsr_el1" : "=r"(spsr));
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, far_el1" : "=r"(far_reg));

    panic_printf("\n--- Registers (live EL1 snapshot) ---\n");
    panic_printf("  SP       : 0x%016lx\n", sp);
    panic_printf("  LR (x30) : 0x%016lx\n", lr);
    panic_printf("  SPSR_EL1 : 0x%016lx\n", spsr);
    panic_printf("  ESR_EL1  : 0x%016lx", esr);
    print_ec((unsigned int)((esr >> 26) & 0x3F));
    panic_printf("  FAR_EL1  : 0x%016lx\n", far_reg);
}

// Walks the AArch64 frame pointer chain.
static void panic_backtrace(unsigned long fp)
{
    panic_printf("\n--- Stack Trace ---\n");
    backtrace_print(fp, PANIC_MAX_FRAMES, panic_printf);
}

__attribute__((format(printf, 1, 2))) static void screen_printf(const char *fmt, ...)
{
    char text[160];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    if (n > 0) {
        fb_console_panic_write(text, (size_t)n < sizeof(text) ? (size_t)n : sizeof(text) - 1);
    }
}

// The short form, for a board with only a screen; the registers go to the serial port alone.
static void panic_show_on_screen(const char *msg, const char *file, int line, unsigned long fp)
{
    screen_printf("\n*** KERNEL PANIC ***\n\n");
    screen_printf("  Message  : %s\n", msg);
    screen_printf("  Location : %s:%d\n\n", file, line);
    backtrace_print(fp, PANIC_MAX_FRAMES, screen_printf);
}

// Prints the scheduler's view of the currently running task.
static void panic_dump_task(void)
{
    panic_printf("\n--- Current Task ---\n");

    struct task *t = sched_current_task();
    if (!t) {
        panic_printf("  (no current task)\n");
        return;
    }

    panic_printf("  Task ID  : %lu\n", t->id);
    panic_printf("  PID      : %u\n", t->pid);
    panic_printf("  State    : %d\n", (int)t->state);
    panic_printf("  Stack    : 0x%016lx\n", (unsigned long)t->stack);
    panic_printf("  TTBR0    : 0x%016lx\n", t->ttbr0);
}

#ifdef CONFIG_KDB_ON_PANIC
    #define PANIC_KDB_WAIT_S 10

// Whether someone at the console presses a key within PANIC_KDB_WAIT_S. The key is taken.
static int panic_key_pressed(void)
{
    while (uart_rx_ready()) {
        uart_getc();
    }
    uint64_t end = timer_ticks() + timer_ms_to_ticks(PANIC_KDB_WAIT_S * 1000);
    while (timer_ticks() < end) {
        if (uart_rx_ready()) {
            uart_getc();
            return 1;
        }
    }
    return 0;
}
#endif

void panic_full(const char *msg, const char *file, int line, unsigned long fp,
                struct exception_trap_frame *tf)
{
    disable_interrupts();

    // Re-entrant guard: spin if diagnostic helpers fault.
    if (__atomic_exchange_n(&kernel_panicked, 1, __ATOMIC_ACQ_REL)) {
        for (;;) {
            asm volatile("wfe");
        }
    }

    asm volatile("dsb ish" ::: "memory");

    ipi_send_others(IPI_PANIC);

    unsigned long uptime_ms = timer_get_system_time();

    panic_printf("\n           *** KERNEL PANIC ***           \n\n");
    panic_printf("  Message  : %s\n", msg);
    panic_printf("  Location : %s:%d\n", file, line);
    panic_printf("  Uptime   : %lu ms\n", uptime_ms);

    panic_dump_task();

    if (tf) {
        panic_dump_tf_registers(tf);
        panic_backtrace(tf->x[29]);
    } else {
        panic_dump_live_registers();
        panic_backtrace(fp);
    }

    // After the serial report, which must get out even if drawing faults.
    panic_show_on_screen(msg, file, line, tf ? tf->x[29] : fp);

#ifdef CONFIG_KDB_ON_PANIC
    // The watchdog must not cut a session short, but with nobody there the board resets itself.
    watchdog_stop();
    if (watchdog_enabled()) {
        panic_printf("\n--- Press a key for KDB; resetting in %d s ---\n", PANIC_KDB_WAIT_S);
        if (!panic_key_pressed()) {
            panic_printf("\n--- Resetting through the watchdog ---\n\n");
            reboot_with_reason(REBOOT_REASON_PANIC);
        }
    }
    panic_printf("\n--- Entering KDB (type 'continue' to halt) ---\n\n");

    if (tf) {
        kdb_enter_tf("kernel panic", tf);
    } else {
        kdb_enter("kernel panic");
    }
#else
    // Unattended: reboot, so the board comes back on its own and the next boot says why.
    // Only when asked for: a panic that recurs on every boot would otherwise reset forever.
    if (watchdog_enabled()) {
        panic_printf("\n--- Resetting through the watchdog ---\n\n");
        reboot_with_reason(REBOOT_REASON_PANIC);
    }
    panic_printf("\n--- CONFIG_KDB_ON_PANIC is off and watchdog=on is not set; halting ---\n\n");
#endif

    panic_printf("\n--- All CPU cores halted ---\n\n");

    for (;;) {
        asm volatile("wfe");
    }
}
