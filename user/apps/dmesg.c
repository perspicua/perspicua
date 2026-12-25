/*
 * dmesg.c - Prints the kernel log, or sets which messages also reach the console.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int usage(void)
{
    fprintf(stderr, "usage: dmesg [-n err|warn|info|debug]\n");
    return 1;
}

static int set_level(const char *level)
{
    int fd = open("/proc/loglevel", O_WRONLY);
    ssize_t n = fd < 0 ? -1 : write(fd, level, strlen(level));
    if (n < 0 && errno == EINVAL) {
        return usage();
    }
    if (n < 0) {
        fprintf(stderr, "dmesg: /proc/loglevel: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc == 3 && strcmp(argv[1], "-n") == 0) {
        return set_level(argv[2]);
    }
    if (argc != 1) {
        return usage();
    }

    static char buf[4096];
    int fd = open("/proc/kmsg", O_RDONLY);
    ssize_t n = -1;
    while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) {
        if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
            return 1;
        }
    }
    if (n < 0) {
        fprintf(stderr, "dmesg: /proc/kmsg: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}
