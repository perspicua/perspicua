/*
 * test_syscall.c - Syscall semantics, from file cursors and truncate to bad arguments.
 */

#include <stddef.h>
#include <stdint.h>

#include <stdio.h>
#include <syscall.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <stdlib.h>
#include <signal.h>
#include <wait.h>
#include "uapi/errno.h"
#include "uapi/syscalls.h"

#include "utest.h"

static void test_pread_pwrite(void)
{
    printf("[ TEST ] Running pread/pwrite cursor tests...\n");

    int fd = open("test_pw.txt", O_CREAT | O_RDWR);
    CHECK(fd >= 0);

    // 1. Write initial data. Cursor moves to 10.
    int res = write(fd, "0123456789", 10);
    CHECK(res == 10);

    // 2. pwrite at offset 2. This must NOT move the cursor from 10.
    res = pwrite(fd, "abcde", 5, 2);
    CHECK(res == 5);

    // 3. pwrite left the cursor at 10, so this write lands there.
    res = write(fd, "XYZ", 3);
    CHECK(res == 3);

    // 4. pread from offset 2 reads "abcde" and leaves the cursor at 13.
    char buf[16] = {0};
    res = pread(fd, buf, 5, 2);
    CHECK(res == 5);
    CHECK(strcmp(buf, "abcde") == 0);
    // pread must not have moved the cursor: it is still at 13 from step 3.
    CHECK(lseek(fd, 0, SEEK_CUR) == 13);

    // 5. The whole file: "01" + "abcde" + "789" + "XYZ".
    lseek(fd, 0, SEEK_SET);
    memset(buf, 0, sizeof(buf));
    res = read(fd, buf, 13);
    CHECK(res == 13);
    CHECK(strcmp(buf, "01abcde789XYZ") == 0);

    close(fd);
    unlink("test_pw.txt");
}

static int short_transfer(ssize_t n)
{
    return n > 0 && (size_t)n <= SYSCALL_MAX_RW_SIZE;
}

static void test_oversized_rw(void)
{
    printf("[ TEST ] Running oversized read/write tests...\n");

    size_t len = SYSCALL_MAX_RW_SIZE + 1024 * 1024;
    char *big = malloc(len);
    CHECK(big != NULL);
    if (!big) {
        return;
    }
    memset(big, 'x', len);

    int fd = open("test_big.bin", O_CREAT | O_RDWR);
    CHECK(fd >= 0);
    CHECK(short_transfer(write(fd, big, len)));
    CHECK(short_transfer(pwrite(fd, big, len, 0)));
    lseek(fd, 0, SEEK_SET);
    CHECK(short_transfer(read(fd, big, len)));
    CHECK(short_transfer(pread(fd, big, len, 0)));

    close(fd);
    unlink("test_big.bin");
    free(big);
}

static void test_getppid(void)
{
    printf("[ TEST ] Running getppid/fork tests...\n");

    int parent_pid = getpid();
    int child_pid = fork();

    if (child_pid == 0) {
        // We are in the child process
        int my_ppid = getppid();

        if (my_ppid != parent_pid) {
            printf("ERROR: getppid() returned %d, expected %d\n", my_ppid, parent_pid);
            _exit(1);
        }
        _exit(0);
    } else {
        // We are in the parent process
        CHECK(child_pid > 0);
        int status = -1;
        int res = waitpid(child_pid, &status, 0);
        CHECK(res == child_pid);
        CHECK(status == 0); // 0 means the child exited successfully
    }
}

// 2026-01-01 UTC: the wall clock starts at the build day, the monotonic one at boot.
#define WALL_2026 1767225600L

static void test_time_syscalls(void)
{
    printf("[ TEST ] Running gettimeofday & clock_gettime tests...\n");

    // 1. Invalid arguments
    errno = 0;
    CHECK(gettimeofday(NULL, NULL) < 0 && errno == EFAULT);
    CHECK(clock_gettime(9999, NULL) < 0);

    // 2. Valid gettimeofday
    struct timeval tv = {.tv_sec = -1, .tv_usec = -1};
    int res = gettimeofday(&tv, NULL);
    CHECK(res == 0);
    CHECK(tv.tv_sec > WALL_2026);
    CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000);

    // 3. Valid clock_gettime
    struct timespec ts = {.tv_sec = -1, .tv_nsec = -1};
    res = clock_gettime(CLOCK_MONOTONIC, &ts);
    CHECK(res == 0);
    CHECK(ts.tv_sec >= 0);
    CHECK(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000);

    struct timespec ts_real = {.tv_sec = -1, .tv_nsec = -1};
    res = clock_gettime(CLOCK_REALTIME, &ts_real);
    CHECK(res == 0);
    CHECK(ts_real.tv_sec > WALL_2026 && ts_real.tv_sec > ts.tv_sec);
    CHECK(ts_real.tv_nsec >= 0 && ts_real.tv_nsec < 1000000000);

    // 4. Time moves
    struct timeval tv2 = {.tv_sec = -1, .tv_usec = -1};
    struct timespec ts2 = {.tv_sec = -1, .tv_nsec = -1};
    struct timespec ts_real2 = {.tv_sec = -1, .tv_nsec = -1};
    usleep(20 * 1000);
    res = gettimeofday(&tv2, NULL);
    CHECK(res == 0
          && (long long)tv2.tv_sec * 1000000 + tv2.tv_usec
                 > (long long)tv.tv_sec * 1000000 + tv.tv_usec);
    res = clock_gettime(CLOCK_MONOTONIC, &ts2);
    CHECK(res == 0
          && (long long)ts2.tv_sec * 1000000000 + ts2.tv_nsec
                 > (long long)ts.tv_sec * 1000000000 + ts.tv_nsec);
    res = clock_gettime(CLOCK_REALTIME, &ts_real2);
    CHECK(res == 0
          && (long long)ts_real2.tv_sec * 1000000000 + ts_real2.tv_nsec
                 > (long long)ts_real.tv_sec * 1000000000 + ts_real.tv_nsec);
}

static long long monotonic_ns(void)
{
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void test_clock_resolution(void)
{
    printf("[ TEST ] Running clock resolution tests...\n");

    int backwards = 0, fine_ns = 0, fine_us = 0;
    long long last = 0;
    for (int i = 0; i < 100; i++) {
        long long now = monotonic_ns();
        backwards += now < last;
        fine_ns += now % 1000000 != 0;
        last = now;
        struct timeval tv = {0, 0};
        gettimeofday(&tv, NULL);
        fine_us += tv.tv_usec % 1000 != 0;
    }
    CHECK(backwards == 0);
    CHECK(fine_ns > 50);
    CHECK(fine_us > 50);
}

static void test_nanosleep(void)
{
    printf("[ TEST ] Running nanosleep tests...\n");

    // 1. Invalid inputs
    CHECK(nanosleep(NULL, NULL) < 0);

    struct timespec invalid_nsec = {0, 2000000000};
    CHECK(nanosleep(&invalid_nsec, NULL) < 0);

    struct timespec invalid_sec = {-1, 0};
    CHECK(nanosleep(&invalid_sec, NULL) < 0);

    // 2. Valid short sleep (50 ms)
    struct timespec t_before = {0, 0};
    struct timespec t_after = {0, 0};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t_before) == 0);

    struct timespec req = {0, 50000000}; // 50 ms
    CHECK(nanosleep(&req, NULL) == 0);

    CHECK(clock_gettime(CLOCK_MONOTONIC, &t_after) == 0);

    unsigned long delta_ms = (unsigned long)(t_after.tv_sec - t_before.tv_sec) * 1000
                             + (unsigned long)(t_after.tv_nsec - t_before.tv_nsec) / 1000000;
    CHECK(delta_ms >= 40);

    // 3. rem zeroed when non-NULL pre-filled with garbage
    struct timespec rem;
    rem.tv_sec = 1234;
    rem.tv_nsec = 5678;
    struct timespec req_short = {0, 10000000}; // 10 ms
    CHECK(nanosleep(&req_short, &rem) == 0);
    CHECK(rem.tv_sec == 0 && rem.tv_nsec == 0);

    // 4. Zero sleep returns immediately
    struct timespec req_zero = {0, 0};
    CHECK(nanosleep(&req_zero, NULL) == 0);

    // 5. The longest sleep accepted sleeps, rather than overflowing into one that is already over
    int pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        struct timespec longest = {(time_t)(0x7FFFFFFFFFFFFFFFLL / 1000), 999999999};
        nanosleep(&longest, NULL);
        _exit(0);
    }
    usleep(200 * 1000);
    int status = 0;
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGKILL);
    CHECK(waitpid(pid, &status, 0) == pid);
}

static void test_fstat(void)
{
    printf("[ TEST ] Running fstat tests...\n");

    struct stat st;
    memset(&st, 0, sizeof(st));

    // 1. Bad fd: unopened or negative
    CHECK(fstat(-1, &st) < 0);
    CHECK(fstat(999, &st) < 0);

    // 2. A regular file reports its size and mode
    const char *test_path = "test_fstat.txt";
    int fd = open(test_path, O_CREAT | O_RDWR);
    CHECK(fd >= 0);

    const char *data = "Hello, fstat!";
    size_t len = strlen(data);
    int res = write(fd, data, len);
    CHECK(res == (int)len);

    res = fstat(fd, &st);
    CHECK(res == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK(st.st_size == (uint64_t)len);

    // 3. stat and fstat agree on the same file
    struct stat sp;
    memset(&sp, 0, sizeof(sp));
    res = stat(test_path, &sp);
    CHECK(res == 0);
    CHECK(sp.st_size == st.st_size);
    CHECK(sp.st_mode == st.st_mode);

    // 4. A closed fd is rejected
    close(fd);
    memset(&st, 0, sizeof(st));
    CHECK(fstat(fd, &st) < 0);

    // Cleanup test file
    unlink(test_path);
}

static void test_truncate(void)
{
    printf("[ TEST ] Running truncate / ftruncate & O_TRUNC tests...\n");

    const char *test_path = "test_trunc.txt";
    int fd = open(test_path, O_CREAT | O_RDWR);
    CHECK(fd >= 0);

    // 1. Setup: write 100 bytes
    char buf100[100];
    memset(buf100, 'A', sizeof(buf100));
    int res = write(fd, buf100, sizeof(buf100));
    CHECK(res == 100);

    // 2. Shrink
    res = ftruncate(fd, 10);
    CHECK(res == 0);

    struct stat st;
    memset(&st, 0, sizeof(st));
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_size == 10);

    lseek(fd, 0, SEEK_SET);
    char rbuf[64] = {0};
    int rbytes = read(fd, rbuf, sizeof(rbuf));
    CHECK(rbytes == 10);

    // 3. Truncate to zero
    res = ftruncate(fd, 0);
    CHECK(res == 0);
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_size == 0);

    // 4. Path-based truncate
    lseek(fd, 0, SEEK_SET);
    CHECK(write(fd, "0123456789", 10) == 10);
    CHECK(truncate(test_path, 5) == 0);

    memset(&st, 0, sizeof(st));
    CHECK(stat(test_path, &st) == 0);
    CHECK(st.st_size == 5);

    // 5. O_TRUNC empties the file on open
    lseek(fd, 0, SEEK_SET);
    char buf50[50];
    memset(buf50, 'B', sizeof(buf50));
    CHECK(write(fd, buf50, sizeof(buf50)) == 50);
    close(fd);

    int trunc_fd = open(test_path, O_RDWR | O_TRUNC);
    CHECK(trunc_fd >= 0);
    memset(&st, 0, sizeof(st));
    CHECK(fstat(trunc_fd, &st) == 0);
    CHECK(st.st_size == 0);
    close(trunc_fd);

    // 6. Error handling
    CHECK(ftruncate(-1, 0) < 0);
    CHECK(truncate("/nonexistent_file_xyz", 0) < 0);

    int err_fd = open(test_path, O_RDWR);
    CHECK(err_fd >= 0);
    // Growing a file through ftruncate is refused.
    CHECK(ftruncate(err_fd, 999999) < 0);
    close(err_fd);
    unlink(test_path);

    // 7. Truncating b.txt to 0 leaves the empty a.txt alone, and b.txt reads back right.
    const char *path_a = "trun_a.txt";
    const char *path_b = "trun_b.txt";
    int fd_a = open(path_a, O_CREAT | O_RDWR);
    CHECK(fd_a >= 0);
    close(fd_a);

    int fd_b = open(path_b, O_CREAT | O_RDWR);
    CHECK(fd_b >= 0);
    CHECK(write(fd_b, "12345678901234567890", 20) == 20);

    CHECK(ftruncate(fd_b, 0) == 0);

    struct stat st_a, st_b;
    memset(&st_a, 0, sizeof(st_a));
    memset(&st_b, 0, sizeof(st_b));
    CHECK(stat(path_a, &st_a) == 0);
    CHECK(stat(path_b, &st_b) == 0);
    CHECK(st_a.st_size == 0);
    CHECK(st_b.st_size == 0);

    lseek(fd_b, 0, SEEK_SET);
    char buf_b[16] = {0};
    CHECK(read(fd_b, buf_b, sizeof(buf_b)) == 0);

    close(fd_b);
    unlink(path_a);
    unlink(path_b);
}

static void test_procfs(void)
{
    printf("[ TEST ] Running procfs completeness tests...\n");

    // 1. Read /proc/mounts
    int fd = open("/proc/mounts", O_RDONLY);
    CHECK(fd >= 0);
    char buf[512] = {0};
    int r = read(fd, buf, sizeof(buf) - 1);
    CHECK(r > 0);
    CHECK(strstr(buf, "procfs") != NULL);
    close(fd);

    // 2. Read /proc/cpuinfo
    fd = open("/proc/cpuinfo", O_RDONLY);
    CHECK(fd >= 0);
    memset(buf, 0, sizeof(buf));
    r = read(fd, buf, sizeof(buf) - 1);
    CHECK(r > 0);
    CHECK(strstr(buf, "ARM Cortex-A72") != NULL);
    close(fd);

    // 3. Read /proc/stat
    fd = open("/proc/stat", O_RDONLY);
    CHECK(fd >= 0);
    memset(buf, 0, sizeof(buf));
    r = read(fd, buf, sizeof(buf) - 1);
    CHECK(r > 0);
    CHECK(strstr(buf, "ctxt") != NULL);
    CHECK(strstr(buf, "processes") != NULL);
    close(fd);

    // 4. Read /proc/self/status
    fd = open("/proc/self/status", O_RDONLY);
    CHECK(fd >= 0);
    memset(buf, 0, sizeof(buf));
    r = read(fd, buf, sizeof(buf) - 1);
    CHECK(r > 0);
    CHECK(strstr(buf, "Pid:") != NULL);
    close(fd);

    // 5. /proc/self/maps has a line per region with the table full; a child fills its own.
    {
        int pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            static char listing[4096];
            int full = 0;
            for (int i = 0; i < 64 && !full; i++) {
                full = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS, -1, 0) == MAP_FAILED;
            }
            int lines = -1;
            int mfd = open("/proc/self/maps", O_RDONLY);
            if (mfd >= 0) {
                int total = 0;
                int n;
                while (total < (int)sizeof(listing) - 1
                       && (n = read(mfd, listing + total, sizeof(listing) - 1 - (size_t)total))
                              > 0) {
                    total += n;
                }
                lines = 0;
                for (int i = 0; i < total; i++) {
                    lines += listing[i] == '\n';
                }
            }
            // mmap is refused once the table holds 64 regions, whatever was there before.
            _exit(full && lines == 64 ? 0 : 1);
        }
        int st = 0;
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    // 6. StartTicks tells apart two processes that held the same pid one after the other
    {
        unsigned long start[2] = {0, 0};
        for (int k = 0; k < 2; k++) {
            int gate[2];
            CHECK(pipe(gate) == 0);
            int pid = fork();
            if (pid == 0) {
                char c;
                close(gate[1]);
                read(gate[0], &c, 1);
                _exit(0);
            }
            close(gate[0]);
            char path[48];
            snprintf(path, sizeof(path), "/proc/%d/status", pid);
            fd = open(path, O_RDONLY);
            memset(buf, 0, sizeof(buf));
            if (fd >= 0) {
                read(fd, buf, sizeof(buf) - 1);
                close(fd);
            }
            const char *p = strstr(buf, "StartTicks:");
            for (p = p ? p + 11 : ""; *p == ' '; p++) {}
            for (; *p >= '0' && *p <= '9'; p++) {
                start[k] = start[k] * 10 + (unsigned long)(*p - '0');
            }
            close(gate[1]);
            waitpid(pid, NULL, 0);
        }
        CHECK(start[0] != 0 && start[1] != 0);
        CHECK(start[0] != start[1]);
    }
}

// Issues a syscall directly so an unassigned number can be reached.
static long raw_syscall(long nr, long arg0)
{
    long res;
    asm volatile("mov x0, %1\n"
                 "mov x8, %2\n"
                 "svc #0\n"
                 "mov %0, x0"
                 : "=r"(res)
                 : "r"(arg0), "r"(nr)
                 : "x0", "x8", "memory");
    return res;
}

static void test_dispatch_and_reaping(void)
{
    printf("[ TEST ] Running dispatch, open and reaping checks...\n");

    // An unassigned number is ENOSYS, never whatever the caller left in x0.
    {
        long res = raw_syscall(999, 0x1234);
        CHECK(res != 0x1234);
        CHECK(res == -ENOSYS);
    }

    // The same regular file may be opened more than once at a time.
    {
        const char *path = "dupopen.txt";
        int a = open(path, O_RDWR | O_CREAT | O_TRUNC);
        CHECK(a >= 0);
        int b = open(path, O_RDONLY);
        CHECK(b >= 0);
        CHECK(a != b);
        close(a);
        close(b);
        unlink(path);
    }

    // printf must not stop at its internal buffer size.
    {
        static char big[1001];
        memset(big, 'x', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';

        const char *path = "ptrunc.txt";
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
        CHECK(fd >= 0);

        int saved = dup2(1, 9);
        CHECK(saved >= 0);
        CHECK(dup2(fd, 1) >= 0);
        printf("%s", big);
        CHECK(dup2(saved, 1) >= 0);
        close(saved);
        close(fd);

        int rfd = open(path, O_RDONLY);
        CHECK(rfd >= 0);
        int total = 0, n;
        char buf[256];
        while ((n = read(rfd, buf, sizeof(buf))) > 0) {
            total += n;
        }
        close(rfd);
        unlink(path);
        CHECK(total == (int)sizeof(big) - 1);
    }

    // A process killed by a bad sigreturn frame is still a zombie its parent reaps.
    {
        int pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            // sp_el0 == 0 makes the frame pointer fail validation outright.
            asm volatile("mov x9, #0\n"
                         "mov sp, x9\n"
                         "mov x8, %0\n"
                         "svc #0" ::"i"(SYS_SIGRETURN)
                         : "x8", "x9", "memory");
            _exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
    }
}

// Entries an exec vector may hold, the terminator not counted.
#define EXEC_LIMIT 127

// 0 when exec refuses with E2BIG, 98 for any other refusal, else the status of the sh that ran.
static int exec_sh_status(char *const argv[], char *const envp[])
{
    int pid = fork();
    if (pid == 0) {
        execve("/bin/sh.elf", argv, envp);
        _exit(errno == E2BIG ? 0 : 98);
    }
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) {
        return -1;
    }
    return WEXITSTATUS(st);
}

static char e2big_arg[1000];

// Regressions from the pre-merge audit.
static void test_exec_limits_and_fds(void)
{
    printf("[ TEST ] Running exec limit and descriptor checks...\n");

    // An argument vector too big for the new stack is refused while the caller can hear it.
    {
        static char *argv[101];
        memset(e2big_arg, 'x', sizeof(e2big_arg) - 1);
        for (int i = 0; i < 100; i++) {
            argv[i] = e2big_arg;
        }
        argv[100] = NULL;

        errno = 0;
        CHECK(execve("/bin/wc.elf", argv, NULL) < 0);
        CHECK(errno == E2BIG);
    }

    // Vectors past 127 entries, and entries past the per-entry limit, are refused, never cut short.
    {
        static char *vec[EXEC_LIMIT + 2];
        static char *quiet[] = {"sh", "-c", "exit 7", NULL};
        static char long_arg[1100];
        static char *one[] = {"sh", "-c", "exit 7", long_arg, NULL};

        vec[0] = "sh";
        vec[1] = "-c";
        vec[2] = "exit 7";
        for (int i = 3; i < EXEC_LIMIT + 1; i++) {
            vec[i] = "x";
        }
        vec[EXEC_LIMIT + 1] = NULL;
        memset(long_arg, 'x', sizeof(long_arg) - 1);

        CHECK(exec_sh_status(vec, NULL) == 0);
        CHECK(exec_sh_status(quiet, vec) == 0);
        CHECK(exec_sh_status(one, NULL) == 0);

        vec[EXEC_LIMIT] = NULL;
        CHECK(exec_sh_status(vec, NULL) == 7);
        CHECK(exec_sh_status(quiet, vec) == 7);
    }

    // Every image has to provide it, so the test makes its own regular file.
    const char *plain = "audit_plain.txt";
    int made = open(plain, O_CREAT | O_RDWR | O_TRUNC);
    CHECK(made >= 0);
    close(made);

    // opendir refuses what is not a directory.
    {
        errno = 0;
        CHECK(opendir(plain) == NULL);
        CHECK(errno == ENOTDIR);
    }

    // F_SETFD keeps only the flag it defines.
    {
        int fd = open(plain, O_RDONLY);
        CHECK(fd >= 0);
        CHECK(fcntl(fd, F_SETFD, 0xFF) == 0);
        CHECK(fcntl(fd, F_GETFD, 0) == FD_CLOEXEC);
        close(fd);
    }

    // A buffer too small for the cwd is ERANGE, which tells the caller to grow it.
    {
        char small[1];
        errno = 0;
        CHECK(getcwd(small, sizeof(small)) == NULL && errno == ERANGE);
    }

    // A pipe has no position: seeks and positioned I/O are ESPIPE, and fstat calls it a FIFO.
    {
        int pfd[2];
        CHECK(pipe(pfd) == 0);
        char c = 0;
        struct stat st;
        errno = 0;
        CHECK(lseek(pfd[0], 0, SEEK_CUR) < 0 && errno == ESPIPE);
        errno = 0;
        CHECK(pread(pfd[0], &c, 1, 0) < 0 && errno == ESPIPE);
        errno = 0;
        CHECK(pwrite(pfd[1], &c, 1, 0) < 0 && errno == ESPIPE);
        CHECK(fstat(pfd[1], &st) == 0 && S_ISFIFO(st.st_mode));
        close(pfd[0]);
        close(pfd[1]);
    }

    // An unknown whence is EINVAL.
    {
        int fd = open(plain, O_RDONLY);
        CHECK(fd >= 0);
        errno = 0;
        CHECK(lseek(fd, 0, 99) < 0);
        CHECK(errno == EINVAL);
        close(fd);
    }

    unlink(plain);
}

static int read_proc(const char *path, char *buf, int size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    int n = read(fd, buf, (size_t)(size - 1));
    close(fd);
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

// Reads a child's cwd and fd files until it is gone; exits 1 if one ever read as garbage.
static void hammer_proc(int pid)
{
    char cwd_path[32], fd_path[32], buf[64];
    snprintf(cwd_path, sizeof(cwd_path), "/proc/%d/cwd", pid);
    snprintf(fd_path, sizeof(fd_path), "/proc/%d/fd", pid);
    for (int i = 0; i < 200; i++) {
        int n = read_proc(cwd_path, buf, sizeof(buf));
        if (n < 0) {
            break;
        }
        if (n > 0 && strcmp(buf, "/\n") != 0 && strcmp(buf, "/bin\n") != 0) {
            _exit(1);
        }
        DIR *d = opendir(fd_path);
        if (d) {
            while (readdir(d)) {}
            closedir(d);
        }
    }
    _exit(0);
}

static void test_kmsg(void)
{
    printf("[ TEST ] Running kernel log tests...\n");

    int fd = open("/proc/kmsg", O_RDONLY);
    CHECK(fd >= 0);

    // The log starts at the kernel's first message, from before the console was up
    static char block[4096];
    int n = read(fd, block, sizeof(block) - 1);
    CHECK(n > 0);
    char *eol = strchr(block, '\n');
    char *first = strstr(block, "dtb: initializing");
    CHECK(block[0] == '[' && first != NULL && first < eol);

    // Read a byte at a time, the text is the same
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    int same = 1;
    for (int i = 0; i < 600 && i < n && same; i++) {
        char c;
        same = read(fd, &c, 1) == 1 && c == block[i];
    }
    CHECK(same);

    // Any offset is safe: a read from one that names no record starts at the next record's line
    char c = 0;
    CHECK(lseek(fd, 3L << 10, SEEK_SET) >= 0);
    CHECK(read(fd, &c, 1) == 1 && c == '[');
    CHECK(lseek(fd, 1L << 62, SEEK_SET) >= 0);
    CHECK(read(fd, &c, 1) == 0);

    // The whole log reads through to its end, and ends on a whole line
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    char last = 0;
    long total = 0;
    while ((n = read(fd, block, sizeof(block))) > 0) {
        last = block[n - 1];
        total += n;
    }
    CHECK(n == 0 && last == '\n' && total > 1000);
    close(fd);
}

static int write_word(const char *path, const char *word)
{
    int fd = open(path, O_WRONLY);
    int n = fd < 0 ? -1 : write(fd, word, strlen(word));
    if (fd >= 0) {
        close(fd);
    }
    return n == (int)strlen(word);
}

static int read_word(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY);
    int n = fd < 0 ? -1 : read(fd, buf, size - 1);
    if (fd >= 0) {
        close(fd);
    }
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

// The log position now, and the text logged from there on.
static int kmsg_mark(void)
{
    char c;
    int fd = open("/proc/kmsg", O_RDONLY);
    lseek(fd, 1L << 62, SEEK_SET);
    read(fd, &c, 1);
    return fd;
}

static const char *kmsg_since(int fd)
{
    static char text[16384];
    int len = 0, n;
    while ((n = read(fd, text + len, sizeof(text) - 1 - (size_t)len)) > 0) {
        len += n;
    }
    text[len] = '\0';
    close(fd);
    return text;
}

static void test_syscall_trace(void)
{
    printf("[ TEST ] Running syscall trace tests...\n");
    char buf[64], want[128];

    CHECK(read_word("/proc/self/trace", buf, sizeof(buf)) == 2 && strcmp(buf, "0\n") == 0);
    CHECK(!write_word("/proc/self/trace", "2"));
    CHECK(!write_word("/proc/self/trace", "11"));
    CHECK(!write_word("/proc/self/trace", "\n"));

    static char long_path[300];
    memset(long_path, 'p', sizeof(long_path) - 1);
    long_path[0] = '/';

    // A pid does not fit in an exit status.
    int back[2];
    CHECK(pipe(back) == 0);

    int log = kmsg_mark();
    int pid = fork();
    if (pid == 0) {
        getppid();
        int ok = write_word("/proc/self/trace", "1\n");
        open("/no/such/file", O_RDONLY);
        open(long_path, O_RDONLY);
        rename("/no/a", "/no/b");
        int child = fork();
        if (child == 0) {
            rmdir("/no/dir");
            _exit(0);
        }
        waitpid(child, NULL, 0);
        write_word("/proc/self/trace", "0\n");
        chdir("/no/untraced");
        write(back[1], &child, sizeof(child));
        _exit(ok ? 0 : 1);
    }
    int status = 0, grandchild = 0;
    waitpid(pid, &status, 0);
    CHECK(read(back[0], &grandchild, sizeof(grandchild)) == sizeof(grandchild));
    close(back[0]);
    close(back[1]);
    const char *text = kmsg_since(log);
    CHECK(status == 0 && grandchild > 0);

    snprintf(want, sizeof(want), "syscall: pid %d open(\"/no/such/file\", 0)\n", pid);
    CHECK(strstr(text, want) != NULL);
    snprintf(want, sizeof(want), "syscall: pid %d open = -2 (No such file or directory)\n", pid);
    CHECK(strstr(text, want) != NULL);
    snprintf(want, sizeof(want), "syscall: pid %d rename(\"/no/a\", \"/no/b\")\n", pid);
    CHECK(strstr(text, want) != NULL);
    CHECK(strstr(text, "ppp...\", 0)\n") != NULL);

    // A child inherits the setting, and a call that never returns has no result
    snprintf(want, sizeof(want), "syscall: pid %d rmdir(\"/no/dir\")\n", grandchild);
    CHECK(strstr(text, want) != NULL);
    snprintf(want, sizeof(want), "syscall: pid %d exit(0)\n", grandchild);
    CHECK(strstr(text, want) != NULL);
    snprintf(want, sizeof(want), "syscall: pid %d exit =", grandchild);
    CHECK(strstr(text, want) == NULL);

    // Nothing from before it was turned on, after it was turned off, or of this process
    CHECK(strstr(text, "getppid") == NULL && strstr(text, "/no/untraced") == NULL);
    snprintf(want, sizeof(want), "syscall: pid %d ", getpid());
    CHECK(strstr(text, want) == NULL);
}

// A reader the log has overtaken is told once, however small its reads, then reads on.
static void test_kmsg_gap(void)
{
    static const char notice[] = "(records lost: overwritten before they were read)\n[";

    int log = kmsg_mark();
    int pid = fork();
    if (pid == 0) {
        write_word("/proc/self/trace", "1");
        for (int i = 0; i < 2000; i++) {
            getppid();
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0);

    int same = 1;
    for (size_t i = 0; i < sizeof(notice) - 1 && same; i++) {
        char c;
        same = read(log, &c, 1) == 1 && c == notice[i];
    }
    CHECK(same);

    // The rest of the log follows with no second notice
    const char *text = kmsg_since(log);
    CHECK(strstr(text, "getppid") != NULL && strstr(text, "(records lost") == NULL);
}

static void test_loglevel(void)
{
    printf("[ TEST ] Running log level tests...\n");
    char buf[64], want[64];

    CHECK(read_word("/proc/loglevel", buf, sizeof(buf)) > 0 && strcmp(buf, "info\n") == 0);
    CHECK(!write_word("/proc/loglevel", "loud"));
    CHECK(!write_word("/proc/loglevel", "debugdebug"));
    CHECK(!write_word("/proc/version", "x"));

    int log = kmsg_mark();
    CHECK(write_word("/proc/loglevel", "debug\n"));
    CHECK(read_word("/proc/loglevel", buf, sizeof(buf)) > 0 && strcmp(buf, "debug\n") == 0);
    int pid = fork();
    if (pid == 0) {
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(write_word("/proc/loglevel", "info"));

    int quiet = fork();
    if (quiet == 0) {
        _exit(0);
    }
    waitpid(quiet, NULL, 0);

    const char *text = kmsg_since(log);
    snprintf(want, sizeof(want), "DEBUG: proc: PID %d forked -> PID %d\n", getpid(), pid);
    CHECK(strstr(text, want) != NULL);
    char *first = strstr(text, "forked");
    CHECK(first != NULL && strstr(first + 1, "forked") == NULL);
}

// The per-pid procfs files read a process's cwd and descriptors, even while it exits.
static void test_procfs_pid_files(void)
{
    printf("[ TEST ] Running /proc/<pid> cwd and fd tests...\n");

    CHECK(chdir("/") == 0);
    char buf[64];
    CHECK(read_proc("/proc/self/cwd", buf, sizeof(buf)) > 0 && strcmp(buf, "/\n") == 0);

    int fd = open("procfd.txt", O_CREAT | O_RDWR | O_TRUNC);
    CHECK(fd >= 0);
    char path[32];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    CHECK(read_proc(path, buf, sizeof(buf)) > 0 && strcmp(buf, "/procfd.txt\n") == 0);

    int listed = 0;
    DIR *d = opendir("/proc/self/fd");
    CHECK(d != NULL);
    struct dirent *ent;
    while (d && (ent = readdir(d)) != NULL) {
        listed |= atoi(ent->d_name) == fd;
    }
    if (d) {
        closedir(d);
    }
    CHECK(listed);
    close(fd);
    unlink("procfd.txt");

    int ends[2];
    CHECK(pipe(ends) == 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", ends[0]);
    CHECK(read_proc(path, buf, sizeof(buf)) > 0 && strcmp(buf, "pipe\n") == 0);
    close(ends[0]);
    close(ends[1]);

    int garbled = 0, unreaped = 0;
    for (int round = 0; round < 50; round++) {
        int child = fork();
        if (child == 0) {
            chdir("/bin");
            _exit(0);
        }
        int reader = fork();
        if (reader == 0) {
            hammer_proc(child);
        }
        int status = -1;
        unreaped += waitpid(child, &status, 0) != child;
        garbled += waitpid(reader, &status, 0) != reader || status != 0;
    }
    CHECK(unreaped == 0);
    CHECK(garbled == 0);
}

static int exit_status_of(int code)
{
    int pid = fork();
    if (pid == 0) {
        _exit(code);
    }
    int status = -1;
    waitpid(pid, &status, WUNTRACED);
    return status;
}

// Statuses are 8 bits; waitpid finds children by group; init and live groups are protected.
// Each level holds over 256 bytes of stack.
static int recurse(int levels)
{
    volatile char frame[256];
    frame[0] = (char)levels;
    return levels == 0 ? 0 : recurse(levels - 1) + frame[0];
}

static int kmsg_has(const char *text)
{
    static char log[4096 + 1];
    int fd = open("/proc/kmsg", O_RDONLY);
    int found = 0;
    size_t held = 0;
    int n;
    while ((n = read(fd, log + held, sizeof(log) - 1 - held)) > 0) {
        held += (size_t)n;
        log[held] = '\0';
        found |= strstr(log, text) != NULL;
        size_t keep = held < 64 ? held : 64;
        memmove(log, log + held - keep, keep);
        held = keep;
    }
    close(fd);
    return found;
}

static void test_stack_overflow_report(void)
{
    printf("[ TEST ] Running stack overflow report test...\n");

    int pid = fork();
    if (pid == 0) {
        _exit(recurse(4096));
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 128 + SIGSEGV);
    CHECK(kmsg_has("Likely stack overflow"));
}

static void test_wait_and_kill(void)
{
    printf("[ TEST ] Running exit status, waitpid group and kill tests...\n");

    int st = exit_status_of(-1);
    CHECK(!WIFSTOPPED(st) && WIFEXITED(st) && WEXITSTATUS(st) == 255);
    st = exit_status_of(256 + 3);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);

    int same = fork();
    if (same == 0) {
        _exit(4);
    }
    CHECK(waitpid(0, &st, 0) == same && WEXITSTATUS(st) == 4);

    // The child joins its group itself: it may exit before the parent's setpgid runs.
    int other = fork();
    if (other == 0) {
        setpgid(0, 0);
        _exit(5);
    }
    setpgid(other, other);
    CHECK(waitpid(-other, &st, 0) == other && WEXITSTATUS(st) == 5);
    errno = 0;
    CHECK(waitpid(-other, &st, 0) < 0 && errno == ECHILD);

    // A child of init may signal it, but only signals init handles get through.
    int fds[2];
    CHECK(pipe(fds) == 0);
    int middle = fork();
    if (middle == 0) {
        if (fork() == 0) {
            while (getppid() != 1) {
                usleep(1000);
            }
            int results[2] = {kill(1, SIGTERM), kill(1, SIGKILL)};
            write(fds[1], (const char *)results, sizeof(results));
            _exit(0);
        }
        _exit(0);
    }
    waitpid(middle, &st, 0);
    int results[2] = {-1, -1};
    CHECK(read(fds[0], (char *)results, sizeof(results)) == sizeof(results));
    CHECK(results[0] == 0 && results[1] == 0);
    // A dead init stays a zombie nobody reaps, so its status file outlives it.
    char init_status[256];
    CHECK(read_proc("/proc/1/status", init_status, sizeof(init_status)) > 0
          && strstr(init_status, "zombie") == NULL && strstr(init_status, "dead") == NULL);
    close(fds[0]);
    close(fds[1]);

    // The leader's pid stays taken while its group has members; it waits for the member to join.
    int go[2];
    CHECK(pipe(go) == 0);
    int leader = fork();
    if (leader == 0) {
        setpgid(0, 0);
        char c;
        read(go[0], &c, 1);
        _exit(0);
    }
    setpgid(leader, leader);
    int member = fork();
    if (member == 0) {
        for (;;) {
            usleep(50 * 1000);
        }
    }
    CHECK(setpgid(member, leader) == 0);
    write(go[1], "x", 1);
    close(go[0]);
    close(go[1]);
    waitpid(leader, &st, 0);
    int next = fork();
    if (next == 0) {
        _exit(0);
    }
    CHECK(next != leader);
    waitpid(next, &st, 0);
    kill(member, SIGKILL);
    waitpid(member, &st, 0);
}

// Forks a child that leads its own group and sleeps until killed.
static int sleeper_in_own_group(void)
{
    int pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        for (;;) {
            usleep(50 * 1000);
        }
    }
    setpgid(pid, pid);
    return pid;
}

// What kill(pid, sig) gives a sibling of pid in a group of its own; -errno when refused.
static int kill_from_sibling(int pid, int sig, int new_session)
{
    int sender = fork();
    if (sender == 0) {
        if (new_session) {
            setsid();
        } else {
            setpgid(0, 0);
        }
        _exit(kill(pid, sig) == 0 ? 0 : errno);
    }
    int st = -1;
    waitpid(sender, &st, 0);
    return -WEXITSTATUS(st);
}

// Whether a sibling may end job through target, its pid or its negated group; reaps it either way.
static int sibling_ends(int job, int target)
{
    int st = -1;
    int sent = kill_from_sibling(target, SIGTERM, 0) == 0;
    if (!sent) {
        kill(job, SIGKILL);
    }
    return waitpid(job, &st, 0) == job && sent && st == 128 + SIGTERM;
}

// The kill command and a background job are siblings in different groups of one session.
static void test_kill_across_groups(void)
{
    int st = -1;
    int job = sleeper_in_own_group();
    CHECK(kill_from_sibling(job, SIGKILL, 1) == -EPERM);
    CHECK(kill_from_sibling(-job, SIGKILL, 1) == -EPERM);
    CHECK(waitpid(job, &st, WNOHANG) == 0);
    CHECK(sibling_ends(job, job));

    job = sleeper_in_own_group();
    CHECK(sibling_ends(job, -job));
}

// A short sleep is rounded up to the clock's next millisecond once, not once per layer.
static void test_short_sleep(void)
{
    // The best of many: a busy host only ever makes a sleep longer.
    long best = 1000000000;
    for (int i = 0; i < 200; i++) {
        struct timespec from, to, ms = {0, 1000000};
        clock_gettime(CLOCK_MONOTONIC, &from);
        nanosleep(&ms, NULL);
        clock_gettime(CLOCK_MONOTONIC, &to);
        long took = (to.tv_sec - from.tv_sec) * 1000000000 + to.tv_nsec - from.tv_nsec;
        best = took < best ? took : best;
    }
    CHECK(best >= 1000000);
    CHECK(best <= 2500000);
}

static long ms_since(const struct timespec *from)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - from->tv_sec) * 1000 + (now.tv_nsec - from->tv_nsec) / 1000000;
}

static int fork_big_mmap(void)
{
    int pid = fork();
    if (pid == 0) {
        void *p =
            mmap(NULL, 256UL << 20, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        _exit(p == MAP_FAILED);
    }
    return pid;
}

// SIGKILL does not wait for a large mapping to be zeroed.
static void test_kill_during_mmap(void)
{
    struct timespec from;
    int status = -1;
    clock_gettime(CLOCK_MONOTONIC, &from);
    waitpid(fork_big_mmap(), &status, 0);
    long whole = ms_since(&from);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    int pid = fork_big_mmap();
    usleep(10 * 1000);
    clock_gettime(CLOCK_MONOTONIC, &from);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    long killed = ms_since(&from);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGKILL);
    printf("mmap of 256 MB: %ld ms, gone %ld ms after a kill\n", whole, killed);
    CHECK(killed < whole * 7 / 10);
}

// Leads a group that keeps forking children which outlive a missed signal, until killed.
static void fork_until_killed(void)
{
    setpgid(0, 0);
    for (;;) {
        int pid = fork();
        if (pid == 0) {
            usleep(400 * 1000);
            _exit(0);
        }
        usleep(1000);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
}

static volatile int alarms;

static void on_usr1(int sig)
{
    (void)sig;
    alarms++;
}

// A signal to a group reaches a child whose fork is under way, and interrupts no fork.
static void test_group_signal_during_fork(void)
{
    int survivors = 0;
    for (int round = 0; round < 12; round++) {
        int pid = fork();
        if (pid == 0) {
            fork_until_killed();
        }
        setpgid(pid, pid);
        usleep(10 * 1000 + round * 700);
        kill(-pid, round % 2 ? SIGKILL : SIGINT);
        waitpid(pid, NULL, 0);
        usleep(20 * 1000);
        survivors += kill(-pid, 0) == 0;
        kill(-pid, SIGKILL);
    }
    CHECK(survivors == 0);

    // No SA_RESTART: a fork the signal lands in must still not fail with EINTR.
    struct sigaction act = {0}, old;
    act.sa_handler = on_usr1;
    sigaction(SIGUSR1, &act, &old);
    int parent = getpid();
    int sender = fork();
    if (sender == 0) {
        for (int i = 0; i < 300; i++) {
            kill(parent, SIGUSR1);
            usleep(500);
        }
        _exit(0);
    }
    int failed = 0;
    for (int i = 0; i < 60; i++) {
        int pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        failed += pid < 0;
        while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    while (waitpid(sender, NULL, 0) < 0 && errno == EINTR) {}
    sigaction(SIGUSR1, &old, NULL);
    CHECK(failed == 0 && alarms > 0);
}

// A write that must first zero megabytes of gap dies when killed, not once the gap is filled.
static void test_kill_during_gap_write(void)
{
    const char *path = "/tgap.tmp";
    int pid = fork();
    if (pid == 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
        pwrite(fd, "x", 1, 16 * 1024 * 1024);
        _exit(0);
    }
    usleep(200 * 1000);
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    kill(pid, SIGKILL);
    int st = -1;
    CHECK(waitpid(pid, &st, 0) == pid && st == 128 + SIGKILL);
    clock_gettime(CLOCK_MONOTONIC, &to);
    CHECK((to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000 < 2000);
    unlink(path);
}

// Bad descriptors, pointers, pids and signals are refused rather than acted on.
static void test_bad_arguments(void)
{
    printf("[ TEST ] Running bad-argument checks...\n");

#define FAILS_WITH(call, err) ((errno = 0), (call) < 0 && errno == (err))

    char buf[16];
    CHECK(FAILS_WITH(read(-1, buf, sizeof(buf)), EBADF));
    CHECK(FAILS_WITH(read(9999, buf, sizeof(buf)), EBADF));
    CHECK(FAILS_WITH(write(-1, "test", 4), EBADF));
    CHECK(FAILS_WITH(write(9999, "test", 4), EBADF));
    CHECK(FAILS_WITH(pread(-1, buf, sizeof(buf), 0), EBADF));
    CHECK(FAILS_WITH(pwrite(9999, "test", 4, 0), EBADF));
    CHECK(FAILS_WITH(close(-1), EBADF));
    CHECK(FAILS_WITH(close(9999), EBADF));
    CHECK(FAILS_WITH(getdents(-1, buf, sizeof(buf)), EBADF));

    CHECK(FAILS_WITH(write(1, NULL, 10), EFAULT));
    CHECK(FAILS_WITH(write(1, (void *)0xdeadbeef, 10), EFAULT));
    CHECK(FAILS_WITH(pwrite(1, NULL, 10, 0), EFAULT));
    CHECK(FAILS_WITH(open(NULL, 0), EFAULT));
    CHECK(FAILS_WITH(open((void *)0xffffffffffffffff, 0), EFAULT));
    CHECK(FAILS_WITH(chdir(NULL), EFAULT));
    CHECK(FAILS_WITH(stat(NULL, NULL), EFAULT));
    CHECK(FAILS_WITH(read(0, (void *)0xdeadbeef, 10), EFAULT));
    CHECK(FAILS_WITH(getcwd(NULL, 16) == NULL ? -1 : 0, EFAULT));
    CHECK(FAILS_WITH(getdents(9999, buf, 0), EBADF));
    CHECK(FAILS_WITH(pread(0, buf, 10, -1), EINVAL));
    CHECK(FAILS_WITH(pwrite(1, "test", 4, -1), EINVAL));

    CHECK(execve(NULL, NULL, NULL) < 0);
    char *bad_argv[] = {(char *)0xdeadbeef, NULL};
    CHECK(FAILS_WITH(execve("/bin/ls.elf", bad_argv, NULL), EFAULT));

    int status;
    CHECK(FAILS_WITH(waitpid(-999, &status, 0), ECHILD));
    CHECK(FAILS_WITH(waitpid(999999, NULL, 0), ECHILD));

    errno = 0;
    CHECK(mmap(NULL, 0, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == MAP_FAILED
          && errno == EINVAL);
    errno = 0;
    CHECK(mmap(NULL, (size_t)1 << 40, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0)
              == MAP_FAILED
          && errno == EINVAL);

    CHECK(signal(-1, SIG_DFL) == SIG_ERR);
    CHECK(signal(999, SIG_DFL) == SIG_ERR);
    CHECK(kill(-1, 0) < 0);
    CHECK(kill(getpid(), -1) < 0);
    CHECK(kill(getpid(), 0) == 0);
    errno = 0;
    CHECK(kill(999999, 0) < 0 && errno == ESRCH);
    CHECK(kill(999999, SIGKILL) < 0);
    CHECK(sigaction(-1, NULL, NULL) < 0);

    // Seconds whose conversion to ms would overflow must be refused, not slept.
    struct timespec huge = {.tv_sec = (time_t)0x7FFFFFFFFFFFFFFFLL, .tv_nsec = 0};
    CHECK(nanosleep(&huge, NULL) < 0);
}

// The kernel's signal_frame: a trap frame, whose spsr_el1 is at byte 24, then the saved mask.
struct forged_frame {
    uint64_t sp_el0, pad, elr, spsr, x[30], x30, pad_end;
    uint32_t mask;
} __attribute__((aligned(16)));

#define SPSR_FLAGS 0xF0000000ULL

uint64_t forged_seen_spsr = ~0ULL;
static char forged_stack[8192] __attribute__((aligned(16)));

// Entered with sp at its signal frame; records the state the interrupted code ran in.
void forged_spsr_handler(int sig);
asm(".pushsection .text\n"
    ".balign 4\n"
    ".global forged_spsr_handler\n"
    ".type forged_spsr_handler, %function\n"
    "forged_spsr_handler:\n"
    "    ldr x1, [sp, #24]\n"
    "    adrp x2, forged_seen_spsr\n"
    "    str x1, [x2, :lo12:forged_seen_spsr]\n"
    "    ret\n"
    ".size forged_spsr_handler, . - forged_spsr_handler\n"
    ".popsection\n");

static void __attribute__((noreturn)) forged_resume(void)
{
    signal(SIGUSR1, forged_spsr_handler);
    kill(getpid(), SIGUSR1);
    _exit((forged_seen_spsr & ~SPSR_FLAGS) == 0 ? 42 : 1);
}

// A sigreturn frame asking for EL1h, masked IRQs, single-step or an illegal state gets plain EL0.
static void test_forged_sigreturn(void)
{
    printf("[ TEST ] Running forged sigreturn frame...\n");

    int pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        static struct forged_frame frame;
        frame.elr = (uintptr_t)forged_resume;
        frame.sp_el0 = (uintptr_t)(forged_stack + sizeof(forged_stack));
        frame.spsr = 0x203003C5ULL;
        asm volatile("mov sp, %0\n"
                     "mov x8, %1\n"
                     "svc #0" ::"r"(&frame),
                     "i"(SYS_SIGRETURN)
                     : "x8", "memory");
        _exit(2);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 42);
}

int main(void)
{
    printf("--- Starting Syscall Functional Tests ---\n");

    test_pread_pwrite();
    test_oversized_rw();
    test_getppid();
    test_time_syscalls();
    test_clock_resolution();
    test_nanosleep();
    test_fstat();
    test_truncate();
    test_procfs();
    test_kmsg();
    test_syscall_trace();
    test_kmsg_gap();
    test_loglevel();
    test_dispatch_and_reaping();
    test_exec_limits_and_fds();
    test_bad_arguments();
    test_procfs_pid_files();
    test_stack_overflow_report();
    test_wait_and_kill();
    test_kill_across_groups();
    test_short_sleep();
    test_group_signal_during_fork();
    test_kill_during_gap_write();
    test_kill_during_mmap();
    test_forged_sigreturn();

    return utest_summary("test_syscall");
}
