/*
 * fb_console.h - Public API for the framebuffer-based console driver.
 */

#ifndef PERSPICUA_DRIVER_FB_CONSOLE_H
#define PERSPICUA_DRIVER_FB_CONSOLE_H

#include <stddef.h>

void fb_console_init(void);

void fb_console_write(const char *buf, size_t n);

// For the panic report, once the other cores are told to halt: takes no lock, since a halted core
// may hold it, and shows the text even where a program was drawing.
void fb_console_panic_write(const char *buf, size_t n);

// Keeps console text off the screen while a program draws there. What was written meanwhile shows
// with the first write after; the serial side is unaffected.
void fb_console_hide(int hidden);

#ifdef CONFIG_TESTS
// Feeds s to the console with the cursor at (*x, *y), and leaves where it ended there.
void fb_console_test_feed(const char *s, unsigned int *x, unsigned int *y);

// The character at pixel (x, y): what the console holds there, or what it last drew.
char fb_console_test_cell(unsigned int x, unsigned int y, int on_screen);
#endif

#endif // PERSPICUA_DRIVER_FB_CONSOLE_H
