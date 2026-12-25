/*
 * touch.c - Creates each file that does not exist yet.
 */

#include "syscall.h"
#include "stdio.h"
#include "string.h"

int main(int argc, char **argv)
{
    int start = 1;
    if (argc > 1 && strcmp(argv[1], "--") == 0) {
        start++;
    } else if (argc > 1 && argv[1][0] == '-' && argv[1][1] != '\0') {
        fprintf(stderr, "touch: invalid option '%s'\nusage: touch FILE...\n", argv[1]);
        return 1;
    }
    if (start >= argc) {
        fprintf(stderr, "usage: touch FILE...\n");
        return 1;
    }

    int rc = 0;
    for (int i = start; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT);
        if (fd < 0) {
            fprintf(stderr, "touch: cannot create '%s'\n", argv[i]);
            rc = 1;
            continue;
        }
        close(fd);
    }
    return rc;
}
