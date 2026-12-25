/*
 * strace.c - Runs a command with its system calls traced, printing them from the kernel log.
 *
 * The trace follows the command's children. Calls of any other process being traced show up too.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TRACE_MARK "] syscall: pid "
#define LOST_MARK  "(records lost"

// Lines on their way to stderr, which is unbuffered: one write each would be slow.
static char out[8192];
static size_t out_len;

static void flush_lines(void)
{
    fwrite(out, 1, out_len, stderr);
    out_len = 0;
}

// Prints the traced calls logged since the last time, keeping a line's start until its end arrives.
static void print_new_calls(int log)
{
    static char line[512];
    static size_t len;
    char buf[4096];
    int n;
    while ((n = read(log, buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            if (len < sizeof(line) - 1) {
                line[len++] = buf[i];
            }
            if (buf[i] == '\n') {
                line[len] = '\0';
                if (strstr(line, TRACE_MARK) || strncmp(line, LOST_MARK, strlen(LOST_MARK)) == 0) {
                    if (out_len + len > sizeof(out)) {
                        flush_lines();
                    }
                    memcpy(out + out_len, line, len);
                    out_len += len;
                }
                len = 0;
            }
        }
    }
    flush_lines();
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: strace command [args...]\n");
        return 2;
    }

    int log = open("/proc/kmsg", O_RDONLY | O_CLOEXEC);
    if (log < 0) {
        fprintf(stderr, "strace: /proc/kmsg: %s\n", strerror(errno));
        return 1;
    }
    // A read past the end of the log finds nothing and leaves the position at the end.
    char c;
    lseek(log, 1L << 62, SEEK_SET);
    read(log, &c, 1);

    int pid = fork();
    if (pid < 0) {
        fprintf(stderr, "strace: fork: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        int trace = open("/proc/self/trace", O_WRONLY | O_CLOEXEC);
        if (trace < 0 || write(trace, "1", 1) != 1) {
            fprintf(stderr, "strace: /proc/self/trace: %s\n", strerror(errno));
            _exit(1);
        }
        execvp(argv[1], argv + 1);
        fprintf(stderr, "strace: %s: %s\n", argv[1], strerror(errno));
        _exit(127);
    }

    // Ctrl-C ends the command, and strace stays to print how it went.
    signal(SIGINT, SIG_IGN);

    // Read while the command runs, or a long one would overwrite its own start.
    int status = 0;
    int done;
    do {
        done = waitpid(pid, &status, WNOHANG) != 0;
        print_new_calls(log);
        if (!done) {
            struct timespec pause = {.tv_nsec = 10 * 1000 * 1000};
            nanosleep(&pause, NULL);
        }
    } while (!done);

    return WEXITSTATUS(status);
}
