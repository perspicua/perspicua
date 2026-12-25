/*
 * test_fcntl.c - fcntl descriptor and status flags.
 */

#include <stdio.h>
#include <syscall.h>
#include <string.h>
#include <errno.h>

#include "utest.h"

#define APPENDERS   4
#define APPENDS     100
#define RECORD_SIZE 16

// Counts the whole records each child appended through its own open; returns how many were torn.
static int appended_records(int counts[APPENDERS])
{
    const char *path = "test_append.tmp";
    unlink(path);
    int made = open(path, O_CREAT | O_WRONLY | O_TRUNC);
    close(made);

    for (int k = 0; k < APPENDERS; k++) {
        if (fork() == 0) {
            char record[RECORD_SIZE];
            memset(record, 'a' + k, sizeof(record));
            int fd = open(path, O_WRONLY | O_APPEND);
            for (int i = 0; i < APPENDS; i++) {
                write(fd, record, sizeof(record));
            }
            _exit(0);
        }
    }
    while (waitpid(-1, NULL, 0) > 0) {}

    char record[RECORD_SIZE];
    int torn = 0;
    int fd = open(path, O_RDONLY);
    while (read(fd, record, sizeof(record)) == sizeof(record)) {
        int k = record[0] - 'a';
        int whole = k >= 0 && k < APPENDERS;
        for (int i = 1; whole && i < RECORD_SIZE; i++) {
            whole = record[i] == record[0];
        }
        if (whole) {
            counts[k]++;
        } else {
            torn++;
        }
    }
    close(fd);
    unlink(path);
    return torn;
}

int main(void)
{
    // Test 1: FD_CLOEXEC flag getting and setting
    int pipefd[2];
    int res = pipe(pipefd);
    CHECK(res == 0);

    int flags = fcntl(pipefd[0], F_GETFD, 0);
    CHECK(flags == 0);

    res = fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    CHECK(res == 0);
    flags = fcntl(pipefd[0], F_GETFD, 0);
    CHECK(flags == FD_CLOEXEC);

    // Test 2: O_NONBLOCK flag getting and setting
    flags = fcntl(pipefd[0], F_GETFL, 0);
    CHECK((flags & O_NONBLOCK) == 0); // Should not have nonblock by default

    res = fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    CHECK(res == 0);
    flags = fcntl(pipefd[0], F_GETFL, 0);
    CHECK((flags & O_NONBLOCK) != 0);

    // An empty non-blocking pipe reports EAGAIN instead of blocking.
    char buf[10];
    errno = 0;
    res = read(pipefd[0], buf, sizeof(buf));
    CHECK(res == -1 && errno == EAGAIN);

    close(pipefd[0]);
    close(pipefd[1]);

    // Test 3: O_APPEND from several processes at once loses and tears nothing
    int counts[APPENDERS] = {0};
    CHECK(appended_records(counts) == 0);
    for (int k = 0; k < APPENDERS; k++) {
        CHECK(counts[k] == APPENDS);
    }
    return utest_summary("test_fcntl");
}
