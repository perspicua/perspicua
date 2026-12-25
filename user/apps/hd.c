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

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: hd <file>\n");
        return 1;
    }

    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "hd: cannot open %s\n", argv[1]);
        return 1;
    }

    unsigned char buf[16], prev[16];
    int n, have_prev = 0, squelched = 0;
    unsigned long offset = 0;

    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        // Only full lines collapse, so a partial last line always shows.
        if (n == 16 && have_prev && memcmp(buf, prev, 16) == 0) {
            if (!squelched) {
                printf("*\n");
                squelched = 1;
            }
            offset += (unsigned long)n;
            continue;
        }

        squelched = 0;
        print_line(offset, buf, n);
        memcpy(prev, buf, (size_t)n);
        have_prev = (n == 16);
        offset += (unsigned long)n;
    }

    if (n < 0) {
        fprintf(stderr, "hd: %s: %s\n", argv[1], strerror(errno));
        close(fd);
        return 1;
    }
    printf("%08lx\n", offset);
    close(fd);
    return 0;
}
