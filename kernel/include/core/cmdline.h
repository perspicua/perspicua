/*
 * cmdline.h - The boot command line: cmdline.txt on the Pi, -append in QEMU.
 */

#ifndef PERSPICUA_CORE_CMDLINE_H
#define PERSPICUA_CORE_CMDLINE_H

// True if option, such as "watchdog=on", is one of the command line's space-separated words.
int cmdline_has(const char *option);

#ifdef CONFIG_TESTS
// cmdline_has's matching, run on line instead of the devicetree's command line.
int cmdline_test_line_has(const char *line, const char *option);
#endif

#endif // PERSPICUA_CORE_CMDLINE_H
