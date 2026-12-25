/*
 * test_tty.c - Console input control characters, RX ring overflow and an interrupted write.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "string.h"

#include "core/signals.h"
#include "core/tty.h"
#include "driver/fb.h"
#include "driver/fb_console.h"
#include "driver/uart.h"
#include "sched/process.h"

static volatile int writer_done;
static volatile int writer_ret;
static struct task *writer_task;
static char writer_buf[2 * TTY_TX_SIZE];

static void task_tty_writer(void)
{
    writer_task = sched_current_task();
    writer_ret = tty_write(&console_tty, writer_buf, sizeof(writer_buf));
    writer_done = 1;
}

static size_t rx_pending(void)
{
    unsigned long flags = spin_lock_irqsave(&console_tty.lock);
    size_t n = (console_tty.rx_head + TTY_RX_SIZE - console_tty.rx_tail) % TTY_RX_SIZE;
    spin_unlock_irqrestore(&console_tty.lock, flags);
    return n;
}

static void rx_discard(void)
{
    unsigned long flags = spin_lock_irqsave(&console_tty.lock);
    console_tty.rx_tail = console_tty.rx_head;
    spin_unlock_irqrestore(&console_tty.lock, flags);
}

// Empties the TX ring without sending it.
static void tx_discard(void)
{
    unsigned long flags = spin_lock_irqsave(&console_tty.lock);
    unsigned long uart_flags = spin_lock_irqsave(&uart_tx_lock);
    console_tty.tx_tail = console_tty.tx_head;
    spin_unlock_irqrestore(&uart_tx_lock, uart_flags);
    spin_unlock_irqrestore(&console_tty.lock, flags);
}

struct at {
    unsigned int x, y;
};

static struct at feed(const char *s, struct at from)
{
    fb_console_test_feed(s, &from.x, &from.y);
    return from;
}

static uint32_t set_foreground(uint32_t pgid)
{
    unsigned long flags = spin_lock_irqsave(&console_tty.lock);
    uint32_t old = console_tty.foreground_pgid;
    console_tty.foreground_pgid = pgid;
    spin_unlock_irqrestore(&console_tty.lock, flags);
    return old;
}

void test_tty_scheduler(void)
{
    TEST_SUITE_BEGIN("TTY");

    // a byte that finds the RX ring full is counted, not lost without a trace
    {
        rx_discard();
        unsigned long dropped = console_tty.rx_dropped;
        for (int i = 0; i < TTY_RX_SIZE + 9; i++) {
            tty_handle_rx(&console_tty, 'x');
        }
        TEST_ASSERT_EQ("rx: the ring keeps all but one slot", rx_pending(), TTY_RX_SIZE - 1);
        TEST_ASSERT_EQ("rx: each byte past it is counted", console_tty.rx_dropped - dropped, 10);
        rx_discard();
    }

    // ^C discards what was typed before it
    {
        uint32_t saved = set_foreground(0);
        tty_handle_rx(&console_tty, 'a');
        tty_handle_rx(&console_tty, 'b');
        tty_handle_rx(&console_tty, 3);
        set_foreground(saved);
        TEST_ASSERT_EQ("^C: typed-ahead input is discarded", rx_pending(), 0);
    }

    // ^\ sends SIGQUIT to the foreground group
    {
        int slot = process_test_claim_slot();
        TEST_ASSERT("^\\: test slot claimed", slot > 0);

        if (slot > 0) {
            struct process *p = process_find((uint32_t)slot);
            unsigned long flags = spin_lock_irqsave(&process_table_lock);
            p->pgid = (uint32_t)slot;
            spin_unlock_irqrestore(&process_table_lock, flags);

            uint32_t saved = set_foreground((uint32_t)slot);
            tty_handle_rx(&console_tty, 28);
            set_foreground(saved);

            TEST_ASSERT("^\\: the foreground group gets SIGQUIT",
                        (p->pending_signals & (1u << (SIGQUIT - 1))) != 0);
            TEST_ASSERT_EQ("^\\: is not itself input", rx_pending(), 0);

            process_test_release_slot((uint32_t)slot);
        }
    }

    // a writer waiting for ring space is let go by a signal and reports what it queued
    {
        memset(writer_buf, ' ', sizeof(writer_buf));
        writer_done = 0;
        writer_ret = 0;
        writer_task = NULL;

        tty_test_stall_tx(1);
        sched_create_task(task_tty_writer);
        WAIT_UNTIL(task_blocked(writer_task) && console_tty.tx_wq.head != NULL);
        TEST_ASSERT("write: the writer waits for ring space",
                    !writer_done && task_blocked(writer_task));

        test_sigusr1_interrupt(writer_task);
        WAIT_UNTIL(writer_done);
        test_sigusr1_clear();

        TEST_ASSERT("write: a signal ends the wait", writer_done);
        TEST_ASSERT_EQ("write: what was queued counts as written", writer_ret, TTY_TX_SIZE - 1);

        // Spaces, not sent: a writer the signal did not release refills the ring and is drained.
        tx_discard();
        tty_test_stall_tx(0);
        while (!writer_done) {
            tx_discard();
            wq_wake_all(&console_tty.tx_wq);
            sched_sleep_ms(5);
        }
        tx_discard();
    }

    // the framebuffer console reads a CSI sequence whole: parameters, private modes and all
    if (fb_info.width == 0) {
        TEST_SKIP("no framebuffer; console escape checks", 12);
    } else {
        struct at home = feed("\033[H", (struct at){40, 200});
        struct at one = feed("x", home);
        unsigned int w = one.x - home.x;
        unsigned int h = feed("\n", home).y - home.y;
        struct at mid = {3 * w, home.y + 4 * h};

        TEST_ASSERT("fb: a glyph and a newline step the cursor", w > 0 && h > 0);
        struct at r = feed("\033[0J\033[1K\033[2K", mid);
        TEST_ASSERT("fb: erases draw nothing", r.x == mid.x && r.y == mid.y);
        r = feed("\033[12;5H", mid);
        TEST_ASSERT("fb: CUP goes to row 12, column 5", r.x == 4 * w && r.y == home.y + 11 * h);
        r = feed("\033[2A\033[3C", mid);
        TEST_ASSERT("fb: up 2, right 3", r.x == 6 * w && r.y == home.y + 2 * h);
        r = feed("\033[9A\033[9D", mid);
        TEST_ASSERT("fb: moves stop at the edges", r.x == 0 && r.y == home.y);
        r = feed("\033[?25l\033[?7h\033[0;31;1m", mid);
        TEST_ASSERT("fb: modes and colours draw nothing", r.x == mid.x && r.y == mid.y);
        r = feed("\0337y", mid);
        TEST_ASSERT("fb: a two-byte escape is dropped, not drawn", r.x == mid.x + w);

        struct at last = feed("\033[999H", home);
        r = feed("abc\nde", last);
        TEST_ASSERT("fb: a newline on the last row scrolls",
                    r.x == 2 * w && r.y == last.y && fb_console_test_cell(w, last.y - h, 0) == 'b'
                        && fb_console_test_cell(w, last.y, 0) == 'e'
                        && fb_console_test_cell(2 * w, last.y, 0) == ' ');
        TEST_ASSERT("fb: and the screen shows it",
                    fb_console_test_cell(w, last.y - h, 1) == 'b'
                        && fb_console_test_cell(w, last.y, 1) == 'e'
                        && fb_console_test_cell(2 * w, last.y, 1) == ' ');
        r = feed("\xe9z", mid);
        TEST_ASSERT("fb: a byte with no glyph is a blank",
                    r.x == mid.x + 2 * w && fb_console_test_cell(mid.x, mid.y, 1) == ' '
                        && fb_console_test_cell(mid.x + w, mid.y, 1) == 'z');

        r = feed("\xe2\x82\xacz", mid);
        TEST_ASSERT("fb: a character of several bytes is one blank",
                    r.x == mid.x + 2 * w && fb_console_test_cell(mid.x, mid.y, 1) == ' '
                        && fb_console_test_cell(mid.x + w, mid.y, 1) == 'z');
        r = feed("\xe2\x94\x80\xe2\x94\x82\xe2\x94\x9c", mid);
        TEST_ASSERT("fb: lines are drawn as - | +",
                    r.x == mid.x + 3 * w && fb_console_test_cell(mid.x, mid.y, 1) == '-'
                        && fb_console_test_cell(mid.x + w, mid.y, 1) == '|'
                        && fb_console_test_cell(mid.x + 2 * w, mid.y, 1) == '+');
        feed("azz", mid);

        fb_console_hide(1);
        feed("hid", mid);
        TEST_ASSERT("fb: nothing is drawn while a program has the screen",
                    fb_console_test_cell(mid.x + w, mid.y, 1) == 'z');
        fb_console_hide(0);
        feed("", mid);
        TEST_ASSERT("fb: what was written meanwhile shows after it",
                    fb_console_test_cell(mid.x + w, mid.y, 1) == 'i');

        fb_console_hide(1);
        fb_console_panic_write("\033[HP", 4);
        TEST_ASSERT("fb: a panic takes the screen back",
                    fb_console_test_cell(home.x, home.y, 1) == 'P');
        fb_console_hide(0);
    }

    TEST_SUITE_END("TTY");
}
