/*
 * fb_console.c - Terminal console implementation over the framebuffer.
 */

#include "driver/fb_console.h"

#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "core/lock.h"
#include "driver/fb.h"
#include "driver/graphics.h"

#define CONSOLE_Y_OFFSET 20
#define CHAR_WIDTH       8
#define CHAR_HEIGHT      12

// What the screen may be at most; fb.c asks for 1024x768, which is 128 by 62.
#define MAX_COLS 256
#define MAX_ROWS 128

static unsigned int cols, rows;
static unsigned int cursor_col, cursor_row;

// The text, and what the screen shows of it. The screen is slow memory, so it is never read, and
// only cells that differ are drawn, once a write is done.
static char cells[MAX_ROWS][MAX_COLS];
static char shown[MAX_ROWS][MAX_COLS];
static uint8_t row_dirty[MAX_ROWS];

// Never taken from IRQ context, so drawing leaves IRQs on.
static spinlock_t fb_console_lock = SPINLOCK_INIT;
static int console_hidden;
static int screen_lost; // a program drew over the text

// The size of one fb_console_write under the lock.
#define WRITE_CHUNK 1024

static void clear_cells(unsigned int row, unsigned int from, unsigned int to)
{
    if (from < to) {
        memset(&cells[row][from], ' ', to - from);
        row_dirty[row] = 1;
    }
}

static void clear_rows(unsigned int from, unsigned int to)
{
    for (unsigned int row = from; row < to; row++) {
        clear_cells(row, 0, cols);
    }
}

static void next_line(void)
{
    cursor_col = 0;
    if (cursor_row + 1 < rows) {
        cursor_row++;
        return;
    }
    memmove(cells[0], cells[1], (rows - 1) * sizeof(cells[0]));
    memset(row_dirty, 1, rows);
    clear_cells(rows - 1, 0, cols);
}

static void draw_changes(void)
{
    if (console_hidden) {
        return;
    }
    if (screen_lost) {
        graphics_clear(0x00000000);
        memset(shown, ' ', sizeof(shown));
        memset(row_dirty, 1, rows);
        screen_lost = 0;
    }
    for (unsigned int row = 0; row < rows; row++) {
        if (!row_dirty[row]) {
            continue;
        }
        row_dirty[row] = 0;
        for (unsigned int col = 0; col < cols; col++) {
            char c = cells[row][col];
            if (c != shown[row][col]) {
                graphics_draw_char(col * CHAR_WIDTH, CONSOLE_Y_OFFSET + row * CHAR_HEIGHT, c,
                                   0xFFFFFFFF, 0x00000000);
                shown[row][col] = c;
            }
        }
    }
}

#define CSI_PARAMS    4
#define CSI_PARAM_MAX 9999

static int ansi_state; // 0 text, 1 after ESC, 2 inside a CSI sequence
static int csi_private;
static int csi_count;
static unsigned int csi_params[CSI_PARAMS];

static unsigned int at_most(unsigned int v, unsigned int max)
{
    return v < max ? v : max;
}

// Acts on a whole CSI sequence by its final byte; ones with nothing to draw only end.
static void csi_dispatch(char final)
{
    unsigned int mode = csi_params[0];
    unsigned int n = mode ? mode : 1;

    if (csi_private) {
        return;
    }
    switch (final) {
        case 'A':
            cursor_row -= at_most(n, cursor_row);
            break;
        case 'B':
            cursor_row = at_most(cursor_row + n, rows - 1);
            break;
        case 'C':
            cursor_col = at_most(cursor_col + n, cols - 1);
            break;
        case 'D':
            cursor_col -= at_most(n, cursor_col);
            break;
        case 'H':
        case 'f':
            cursor_row = at_most(csi_params[0] ? csi_params[0] - 1 : 0, rows - 1);
            cursor_col = at_most(csi_count >= 1 && csi_params[1] ? csi_params[1] - 1 : 0, cols - 1);
            break;
        case 'J':
            if (mode == 0) {
                clear_cells(cursor_row, cursor_col, cols);
                clear_rows(cursor_row + 1, rows);
            } else if (mode == 1) {
                clear_rows(0, cursor_row);
                clear_cells(cursor_row, 0, cursor_col + 1);
            } else {
                clear_rows(0, rows);
            }
            break;
        case 'K':
            clear_cells(cursor_row, mode == 0 ? cursor_col : 0, mode == 1 ? cursor_col + 1 : cols);
            break;
    }
}

// The character being received: its code so far, and the bytes still to come.
static uint32_t utf8_code;
static int utf8_left;

static void put_cell(char c)
{
    cells[cursor_row][cursor_col] = c;
    row_dirty[cursor_row] = 1;
    if (++cursor_col == cols) {
        next_line();
    }
}

// The font is ASCII only: lines and arrows get a lookalike, everything else a blank.
static char glyph_for(uint32_t code)
{
    switch (code) {
        case 0x00B7:
            return '.';
        case 0x2190:
            return '<';
        case 0x2191:
            return '^';
        case 0x2192:
            return '>';
        case 0x2193:
            return 'v';
        case 0x2500:
        case 0x2501:
        case 0x2550:
            return '-';
        case 0x2502:
        case 0x2503:
        case 0x2551:
            return '|';
        default:
            return code > 0x2500 && code < 0x2580 ? '+' : ' ';
    }
}

static void put_char(char c)
{
    if (utf8_left > 0 && (c & 0xC0) != 0x80) {
        utf8_left = 0;
        put_cell(' ');
    }
    if (ansi_state == 0) {
        if (c == '\033') {
            ansi_state = 1;
        } else if (c == '\n') {
            next_line();
        } else if (c == '\r') {
            cursor_col = 0;
        } else if (c == '\b' || c == 127) {
            if (cursor_col > 0) {
                cursor_col--;
                clear_cells(cursor_row, cursor_col, cursor_col + 1);
            }
        } else if ((unsigned char)c < 0x80) {
            put_cell(c);
        } else if ((unsigned char)c >= 0xC0) {
            utf8_left = (unsigned char)c >= 0xF0 ? 3 : (unsigned char)c >= 0xE0 ? 2 : 1;
            utf8_code = (unsigned char)c & (0x3FU >> utf8_left);
        } else if (utf8_left > 0) {
            utf8_code = utf8_code << 6 | ((unsigned char)c & 0x3FU);
            if (--utf8_left == 0) {
                put_cell(glyph_for(utf8_code));
            }
        }
    } else if (ansi_state == 1) {
        // Anything but CSI is a two-byte escape such as ESC 7, with nothing to draw.
        ansi_state = c == '[' ? 2 : 0;
        csi_private = 0;
        csi_count = 0;
        memset(csi_params, 0, sizeof(csi_params));
    } else if (c >= '0' && c <= '9') {
        if (csi_count < CSI_PARAMS) {
            unsigned int v = csi_params[csi_count] * 10 + (unsigned int)(c - '0');
            csi_params[csi_count] = v < CSI_PARAM_MAX ? v : CSI_PARAM_MAX;
        }
    } else if (c == ';' || c == ':') {
        csi_count++;
    } else if (c >= 0x3c && c <= 0x3f) {
        csi_private = 1;
    } else if (c >= 0x40 && c <= 0x7e) {
        csi_dispatch(c);
        ansi_state = 0;
    } else if (c < 0x20 || c > 0x2f) {
        // A control byte cuts the sequence off; intermediates (0x20-0x2f) are skipped.
        ansi_state = 0;
    }
}

static void write_locked(const char *buf, size_t n)
{
    if (cols == 0 || rows == 0) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        put_char(buf[i]);
    }
    draw_changes();
}

void fb_console_init(void)
{
    spin_lock(&fb_console_lock);
    cols = at_most(fb_info.width / CHAR_WIDTH, MAX_COLS);
    rows = fb_info.height > CONSOLE_Y_OFFSET
               ? at_most((fb_info.height - CONSOLE_Y_OFFSET) / CHAR_HEIGHT, MAX_ROWS)
               : 0;
    cursor_col = 0;
    cursor_row = 0;
    memset(cells, ' ', sizeof(cells));
    memset(shown, ' ', sizeof(shown));
    graphics_clear(0x00000000);
    spin_unlock(&fb_console_lock);

    pr_info("fb: console initialized\n");
}

void fb_console_write(const char *buf, size_t n)
{
    // In pieces, so a long write does not hold the lock from end to end.
    while (n > 0) {
        size_t take = n < WRITE_CHUNK ? n : WRITE_CHUNK;
        spin_lock(&fb_console_lock);
        write_locked(buf, take);
        spin_unlock(&fb_console_lock);
        buf += take;
        n -= take;
    }
}

void fb_console_panic_write(const char *buf, size_t n)
{
    screen_lost |= console_hidden;
    console_hidden = 0;
    ansi_state = 0;
    utf8_left = 0;
    write_locked(buf, n);
}

#ifdef CONFIG_TESTS
void fb_console_test_feed(const char *s, unsigned int *x, unsigned int *y)
{
    spin_lock(&fb_console_lock);
    unsigned int saved_col = cursor_col, saved_row = cursor_row;
    ansi_state = 0;
    cursor_col = *x / CHAR_WIDTH;
    cursor_row = (*y - CONSOLE_Y_OFFSET) / CHAR_HEIGHT;
    write_locked(s, strlen(s));
    *x = cursor_col * CHAR_WIDTH;
    *y = CONSOLE_Y_OFFSET + cursor_row * CHAR_HEIGHT;
    cursor_col = saved_col;
    cursor_row = saved_row;
    ansi_state = 0;
    spin_unlock(&fb_console_lock);
}

char fb_console_test_cell(unsigned int x, unsigned int y, int on_screen)
{
    unsigned int row = (y - CONSOLE_Y_OFFSET) / CHAR_HEIGHT, col = x / CHAR_WIDTH;
    return on_screen ? shown[row][col] : cells[row][col];
}
#endif

void fb_console_hide(int hidden)
{
    spin_lock(&fb_console_lock);
    // Drawn again by the next write: this runs with IRQs off.
    screen_lost |= console_hidden && !hidden;
    console_hidden = hidden;
    spin_unlock(&fb_console_lock);
}
