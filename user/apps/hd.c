/*
 * hd.c - Hex dump in the hexdump -C layout, repeated lines collapsed to a *.
 */

#include <stddef.h>

#include "errno.h"
#include "syscall.h"
#include "string.h"
#include "stdio.h"

// Offset, 16 bytes in two groups of eight, then the printable ones between | bars.
static void print_line(unsigned long offset, const unsigned char *buf, int n)
{
    printf("%08lx  ", offset);
    for (int i = 0; i < 16; i++) {
        if (i < n) {
            printf("%02x ", buf[i]);
        } else {
            printf("   ");
        }
        if (i == 7) {
            printf(" "); // gap between the two 8-byte halves
        }
    }
    printf(" |");
    for (int i = 0; i < n; i++) {
        printf("%c", (buf[i] >= 32 && buf[i] <= 126) ? buf[i] : '.');
    }
    printf("|\n");
}

// Prints the n bytes at offset, or a * for the first of the full lines that repeat the last one.
static void dump_line(unsigned long offset, const unsigned char *line, int n)
{
    static unsigned char prev[16];
    static int have_prev, squelched;

    // Only full lines collapse, so a partial last line always shows.
    if (n == 16 && have_prev && memcmp(line, prev, 16) == 0) {
        if (!squelched) {
            printf("*\n");
            squelched = 1;
        }
        return;
    }
    squelched = 0;
    print_line(offset, line, n);
    memcpy(prev, line, (size_t)n);
    have_prev = n == 16;
}

int main(int argc, char **argv)
{
    const char *name = argc > 1 ? argv[1] : "stdin";
    int fd = argc > 1 ? open(argv[1], O_RDONLY) : 0;
    if (fd < 0) {
        fprintf(stderr, "hd: cannot open %s\n", name);
        return 1;
    }

    static unsigned char buf[4096];
    unsigned long offset = 0;
    int held = 0; // read, but short of a full line
    int n;
    while ((n = read(fd, buf + held, sizeof(buf) - (size_t)held)) > 0) {
        held += n;
        int at = 0;
        for (; held - at >= 16; at += 16) {
            dump_line(offset, buf + at, 16);
            offset += 16;
        }
        held -= at;
        memmove(buf, buf + at, (size_t)held);
    }

    if (n < 0) {
        fprintf(stderr, "hd: %s: %s\n", name, strerror(errno));
        return 1;
    }
    if (held > 0) {
        dump_line(offset, buf, held);
        offset += (unsigned long)held;
    }
    printf("%08lx\n", offset);
    return 0;
}
