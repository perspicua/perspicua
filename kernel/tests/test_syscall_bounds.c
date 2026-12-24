/*
 * test_syscall_bounds.c - Every syscall driven with arguments no well-behaved caller sends.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "string.h"

#include "uapi/errno.h"
#include "uapi/fcntl.h"
#include "uapi/mman.h"
#include "uapi/signals.h"
#include "uapi/syscalls.h"
#include "uapi/time.h"
#include "uapi/wait.h"

#include "core/syscall.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "sched/process.h"
#include "sched/sched.h"

// Scratch user addresses, mapped into the borrowed pgd below.
#define USER_RW_VA 0x0000000050000000UL

// Unmapped by the tests themselves, in the middle of a call.
#define USER_LOST_VA 0x0000000058000000UL
#define USER_RO_VA   0x0000000050001000UL

#define USER_UNMAPPED_VA 0x0000000040000000UL

// A buffer as large as the read/write cap, mapped page by page for the bounce-buffer check.
#define USER_BIG_VA 0x0000000060000000UL

#define SCRATCH_PATH "/sbounds.tmp"

// A kernel address a syscall must never accept as a user buffer.
static char kernel_target[64];

static int racing_child;

static void child_exits_during_copy_out(void)
{
    struct process *child = process_find((uint32_t)racing_child);
    child->exit_status = 3;
    child->main_task = NULL;
    child->state = PROCESS_STATE_ZOMBIE;
}

struct ptr_probe {
    const char *name;
    uint64_t nr;
    int ptr_arg;
    int null_ok; // POSIX reads an absent pointer as "no result wanted"
    uint64_t args[6];
};

// Paths and out-parameters behind no fd lookup, so the pointer alone decides the result.
static const struct ptr_probe ptr_probes[] = {
    {"open", SYS_OPEN, 0, 0, {0, O_RDONLY, 0, 0, 0, 0}},
    {"chdir", SYS_CHDIR, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"mkdir", SYS_MKDIR, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"rmdir", SYS_RMDIR, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"unlink", SYS_UNLINK, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"truncate", SYS_TRUNCATE, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"stat path", SYS_STAT, 0, 0, {0, USER_RW_VA, 0, 0, 0, 0}},
    {"rename old", SYS_RENAME, 0, 0, {0, USER_RW_VA, 0, 0, 0, 0}},
    {"rename new", SYS_RENAME, 1, 0, {USER_RW_VA, 0, 0, 0, 0, 0}},
    {"getcwd", SYS_GETCWD, 0, 0, {0, 64, 0, 0, 0, 0}},
    {"gettimeofday", SYS_GETTIMEOFDAY, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"clock_gettime", SYS_CLOCK_GETTIME, 1, 0, {0, 0, 0, 0, 0, 0}},
    {"sigpending", SYS_SIGPENDING, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"sigaction", SYS_SIGACTION, 1, 1, {SIGUSR1, 0, 0, 0, 0, 0}},
    {"sigprocmask", SYS_SIGPROCMASK, 1, 1, {0, 0, 0, 0, 0, 0}},
    {"sigaltstack", SYS_SIGALTSTACK, 0, 1, {0, 0, 0, 0, 0, 0}},
};

// The subset above the kernel writes through, so a read-only mapping is refused as well.
static const struct ptr_probe write_probes[] = {
    {"getcwd", SYS_GETCWD, 0, 0, {0, 64, 0, 0, 0, 0}},
    {"gettimeofday", SYS_GETTIMEOFDAY, 0, 0, {0, 0, 0, 0, 0, 0}},
    {"clock_gettime", SYS_CLOCK_GETTIME, 1, 0, {0, 0, 0, 0, 0, 0}},
    {"sigpending", SYS_SIGPENDING, 0, 0, {0, 0, 0, 0, 0, 0}},
};

// The only syscalls excused from the sweep, each with its reason.
struct skipped_syscall {
    uint64_t nr;
    const char *reason;
};

// Numbers below SYS_MAX that name no syscall.
static const uint64_t unassigned[] = {5, 14, 17};

static const struct skipped_syscall skipped[] = {
    {SYS_EXIT, "terminates the caller"},
    {SYS_FORK, "would fork the boot task"},
    {SYS_EXEC, "would replace the running image"},
    {SYS_SIGRETURN, "pops a signal frame that was never pushed"},
    {SYS_SIGSUSPEND, "blocks until a signal arrives"},
    {SYS_NANOSLEEP, "sleeps for whatever the argument says"},
    {SYS_WAITPID, "blocks on a child the boot task does not have"},
    {SYS_YIELD, "schedules away mid-suite"},
    {SYS_KILL, "signals whatever process the argument names"},
    {SYS_PIPE, "leaks a pipe and two fds into the kernel slot"},
    {SYS_SYNC, "flushes the volume the rest of the suite runs on"},
    {SYS_FSYNC, "flushes the volume the rest of the suite runs on"},
    {SYS_SETSID, "takes no argument to fail on and would resession slot 0"},
    {SYS_SETPGID, "would move slot 0 into another process group"},
    {SYS_TCSETPGRP, "would hand the terminal to whatever group the argument names"},
};

// Output buffers, behind a valid fd or path so only the pointer can be refused.
struct out_probe {
    const char *name;
    uint64_t nr;
    int ptr_arg;
    int null_ok;
    int fd_arg;  // >= 0: this arg gets the scratch file's fd
    int dir_arg; // >= 0: this arg gets a directory fd
    uint64_t args[6];
};

static const struct out_probe out_probes[] = {
    {"read buf", SYS_READ, 1, 0, 0, -1, {0, 0, 16, 0, 0, 0}},
    {"pread buf", SYS_PREAD, 1, 0, 0, -1, {0, 0, 16, 0, 0, 0}},
    {"getdents buf", SYS_GETDENTS, 1, 0, -1, 0, {0, 0, sizeof(struct dirent), 0, 0, 0}},
    {"fstat buf", SYS_FSTAT, 1, 0, 0, -1, {0, 0, 0, 0, 0, 0}},
    {"stat buf", SYS_STAT, 1, 0, -1, -1, {USER_RW_VA, 0, 0, 0, 0, 0}},
    {"sigaction old", SYS_SIGACTION, 2, 1, -1, -1, {SIGUSR1, 0, 0, 0, 0, 0}},
    {"sigprocmask old", SYS_SIGPROCMASK, 2, 1, -1, -1, {0, 0, 0, 0, 0, 0}},
    {"sigaltstack old", SYS_SIGALTSTACK, 1, 1, -1, -1, {0, 0, 0, 0, 0, 0}},
};

struct fd_probe {
    const char *name;
    uint64_t nr;
    int fd_arg;
    int open_arg; // >= 0: fd_arg is a target, so may be an empty slot; this arg gets an open fd
    uint64_t args[6];
};

// Every unskipped syscall that takes an fd, with the bad fd in fd_arg.
static const struct fd_probe fd_probes[] = {
    {"read", SYS_READ, 0, -1, {0, USER_RW_VA, 16, 0, 0, 0}},
    {"write", SYS_WRITE, 0, -1, {0, USER_RW_VA, 16, 0, 0, 0}},
    {"close", SYS_CLOSE, 0, -1, {0, 0, 0, 0, 0, 0}},
    {"dup2 old", SYS_DUP2, 0, -1, {0, 3, 0, 0, 0, 0}},
    {"dup2 new", SYS_DUP2, 1, 0, {0, 0, 0, 0, 0, 0}},
    {"getdents", SYS_GETDENTS, 0, -1, {0, USER_RW_VA, sizeof(struct dirent), 0, 0, 0}},
    {"lseek", SYS_LSEEK, 0, -1, {0, 0, 0, 0, 0, 0}},
    {"fcntl", SYS_FCNTL, 0, -1, {0, F_GETFL, 0, 0, 0, 0}},
    {"pread", SYS_PREAD, 0, -1, {0, USER_RW_VA, 16, 0, 0, 0}},
    {"pwrite", SYS_PWRITE, 0, -1, {0, USER_RW_VA, 16, 0, 0, 0}},
    {"fstat", SYS_FSTAT, 0, -1, {0, USER_RW_VA, 0, 0, 0, 0}},
    {"ftruncate", SYS_FTRUNCATE, 0, -1, {0, 0, 0, 0, 0, 0}},
    {"tcgetpgrp", SYS_TCGETPGRP, 0, -1, {0, 0, 0, 0, 0, 0}},
    {"mmap", SYS_MMAP, 4, -1, {0, PAGE_SIZE, PROT_READ, MAP_PRIVATE, 0, 0}},
};

// Pointer values a syscall must refuse whatever else it is handed.
static const uint64_t bad_ptrs[] = {
    0,                     // NULL
    1,                     // too low to be a mapping
    KERNEL_VMA,            // the boundary itself
    KERNEL_VMA + 0x1000,   // inside the kernel map
    USER_VA_LIMIT - 8,     // straddles the top of the user range
    USER_UNMAPPED_VA,      // well formed, no translation
    0xFFFFFFFFFFFFFFF0ULL, // wraps once a length is added
};

struct len_probe {
    const char *name;
    uint64_t nr;
    int on_dir;
    uint64_t unit; // smallest non-zero length the call serves
};

static const struct len_probe len_probes[] = {
    {"read", SYS_READ, 0, 1},
    {"write", SYS_WRITE, 0, 1},
    {"getdents", SYS_GETDENTS, 1, sizeof(struct dirent)},
    {"pread", SYS_PREAD, 0, 1},
    {"pwrite", SYS_PWRITE, 0, 1},
};

// Past the cap the dispatcher enforces, or wrapped: these must be refused.
static const uint64_t illegal_lens[] = {
    SYSCALL_MAX_RW_SIZE + 1,
    (uint64_t)-1,
    0x8000000000000000ULL,
};

static int is_skipped(uint64_t nr)
{
    for (size_t i = 0; i < sizeof(skipped) / sizeof(skipped[0]); i++) {
        if (skipped[i].nr == nr) {
            return 1;
        }
    }
    return 0;
}

static int open_fds(void)
{
    struct process *kernel = process_table[0];
    int n = 0;
    unsigned long flags = spin_lock_irqsave(&kernel->fd_lock);
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        n += kernel->fd_table[i] != NULL;
    }
    spin_unlock_irqrestore(&kernel->fd_lock, flags);
    return n;
}

// Slot 0 starts with no cwd, and getcwd fails on that before its pointer.
static void drop_cwd(void)
{
    struct process *kernel = process_table[0];

    unsigned long flags = spin_lock_irqsave(&kernel->fd_lock);
    struct vfs_vnode *cwd = kernel->cwd;
    kernel->cwd = NULL;
    spin_unlock_irqrestore(&kernel->fd_lock, flags);

    if (cwd) {
        vfs_vnode_put(cwd);
    }
}

static unsigned long *lost_pgd;

static void unmap_during_copy_out(void)
{
    mmu_user_unmap_page(lost_pgd, USER_LOST_VA);
}

void test_syscall_bounds(void)
{
    TEST_SUITE_BEGIN("Syscall Bounds");

    // a number with no handler must be reported, never dispatched
    {
        uint64_t args[6] = {0};

        TEST_ASSERT_EQ("syscall 0 refused", test_syscall(0, args), -ENOSYS);
        TEST_ASSERT_EQ("gap in the table refused", test_syscall(5, args), -ENOSYS);
        TEST_ASSERT_EQ("one past the table refused", test_syscall(SYS_MAX + 1, args), -ENOSYS);
        TEST_ASSERT_EQ("far out of range refused", test_syscall(4096, args), -ENOSYS);
        TEST_ASSERT_EQ("a number that indexes nothing refused", test_syscall((uint64_t)-1, args),
                       -ENOSYS);
    }

    // a probe that drives an excluded syscall would defeat the skip list
    {
        int conflict = 0;

        for (size_t i = 0; i < sizeof(ptr_probes) / sizeof(ptr_probes[0]); i++) {
            if (is_skipped(ptr_probes[i].nr)) {
                pr_err("test: %s is both driven and skipped [FAILED]\n", ptr_probes[i].name);
                conflict = 1;
            }
        }
        for (size_t i = 0; i < sizeof(fd_probes) / sizeof(fd_probes[0]); i++) {
            if (is_skipped(fd_probes[i].nr)) {
                pr_err("test: %s is both driven and skipped [FAILED]\n", fd_probes[i].name);
                conflict = 1;
            }
        }

        TEST_ASSERT("no probe drives a syscall the skip list excludes", !conflict);
    }

    unsigned long *pgd = test_borrow_user_pgd();
    char *rw = pgd ? test_map_user_page(pgd, USER_RW_VA, MMU_PAGE_USER_DATA) : NULL;
    void *ro = rw ? test_map_user_page(pgd, USER_RO_VA, MMU_PAGE_USER_RODATA) : NULL;
    int scratch_fd = vfs_open(SCRATCH_PATH, O_RDWR | O_CREAT);
    int cwd_set = vfs_chdir("/") == 0;

    TEST_ASSERT("scratch address space borrowed", ro != NULL);
    TEST_ASSERT("scratch file created", scratch_fd >= 0);
    TEST_ASSERT("scratch cwd set", cwd_set);

    if (!ro || scratch_fd < 0 || !cwd_set) {
        drop_cwd();
        if (scratch_fd >= 0) {
            vfs_close(scratch_fd);
            vfs_unlink(SCRATCH_PATH);
        }
        if (pgd) {
            test_release_user_pgd(pgd);
        }
        TEST_SUITE_END("Syscall Bounds");
        return;
    }

    strcpy(rw, SCRATCH_PATH);

    // a bad pointer is refused whichever syscall is handed it
    {
        int ptr_ok = 1;

        for (size_t p = 0; p < sizeof(ptr_probes) / sizeof(ptr_probes[0]); p++) {
            const struct ptr_probe *probe = &ptr_probes[p];

            for (size_t b = 0; b < sizeof(bad_ptrs) / sizeof(bad_ptrs[0]); b++) {
                if (bad_ptrs[b] == 0 && probe->null_ok) {
                    continue;
                }

                uint64_t args[6];
                memcpy(args, probe->args, sizeof(args));
                args[probe->ptr_arg] = bad_ptrs[b];

                if (test_syscall(probe->nr, args) >= 0) {
                    pr_err("test: %s accepted pointer %lx [FAILED]\n", probe->name, bad_ptrs[b]);
                    ptr_ok = 0;
                }
            }
        }

        TEST_ASSERT("every bad pointer is refused", ptr_ok);
    }

    // a bad pointer in an output parameter is refused, with every other argument valid
    {
        int out_dir = vfs_open("/", O_RDONLY);
        int out_ok = 1;

        TEST_ASSERT("directory opened for output probes", out_dir >= 0);
        // At the end of a file a read copies nothing, whatever its buffer.
        TEST_ASSERT_EQ("setup: bytes to read", vfs_pwrite(scratch_fd, "0123456789abcdef", 16, 0),
                       16);

        for (size_t p = 0; out_dir >= 0 && p < sizeof(out_probes) / sizeof(out_probes[0]); p++) {
            const struct out_probe *probe = &out_probes[p];

            for (size_t b = 0; b < sizeof(bad_ptrs) / sizeof(bad_ptrs[0]); b++) {
                if (bad_ptrs[b] == 0 && probe->null_ok) {
                    continue;
                }

                uint64_t args[6];
                memcpy(args, probe->args, sizeof(args));
                if (probe->fd_arg >= 0) {
                    args[probe->fd_arg] = (uint64_t)scratch_fd;
                }
                if (probe->dir_arg >= 0) {
                    args[probe->dir_arg] = (uint64_t)out_dir;
                }
                args[probe->ptr_arg] = bad_ptrs[b];

                if (test_syscall(probe->nr, args) >= 0) {
                    pr_err("test: %s accepted pointer %lx [FAILED]\n", probe->name, bad_ptrs[b]);
                    out_ok = 0;
                }
            }
        }

        if (out_dir >= 0) {
            vfs_close(out_dir);
        }
        TEST_ASSERT("every bad output pointer is refused", out_ok);
    }

    // a read-only mapping is not somewhere the kernel may write a result
    {
        int rodata_ok = 1;

        for (size_t p = 0; p < sizeof(write_probes) / sizeof(write_probes[0]); p++) {
            const struct ptr_probe *probe = &write_probes[p];

            uint64_t args[6];
            memcpy(args, probe->args, sizeof(args));
            args[probe->ptr_arg] = USER_RO_VA;

            if (test_syscall(probe->nr, args) >= 0) {
                pr_err("test: %s wrote to a read-only mapping [FAILED]\n", probe->name);
                rodata_ok = 0;
            }
        }

        TEST_ASSERT("a read-only mapping is refused for output", rodata_ok);
    }

    // the same calls succeed with a writable pointer, so the pointer was what they refused
    {
        int rw_ok = 1;

        for (size_t p = 0; p < sizeof(write_probes) / sizeof(write_probes[0]); p++) {
            const struct ptr_probe *probe = &write_probes[p];

            uint64_t args[6];
            memcpy(args, probe->args, sizeof(args));
            args[probe->ptr_arg] = USER_RW_VA;

            if (test_syscall(probe->nr, args) < 0) {
                pr_err("test: %s refused a writable pointer [FAILED]\n", probe->name);
                rw_ok = 0;
            }
        }

        TEST_ASSERT("a writable mapping is accepted for output", rw_ok);

        uint64_t args[6] = {USER_RW_VA, 64, 0, 0, 0, 0};
        TEST_ASSERT("getcwd writes the cwd",
                    test_syscall(SYS_GETCWD, args) >= 0 && strcmp(rw, "/") == 0);
    }

    // a length past the cap is refused, and one inside the buffer is served
    {
        int dir_fd = vfs_open("/", O_RDONLY);
        int len_ok = 1;
        int legal_ok = 1;

        TEST_ASSERT("directory opened for getdents", dir_fd >= 0);

        for (size_t p = 0; dir_fd >= 0 && p < sizeof(len_probes) / sizeof(len_probes[0]); p++) {
            const struct len_probe *probe = &len_probes[p];
            uint64_t fd = (uint64_t)(probe->on_dir ? dir_fd : scratch_fd);

            for (size_t l = 0; l < sizeof(illegal_lens) / sizeof(illegal_lens[0]); l++) {
                uint64_t args[6] = {fd, USER_RW_VA, illegal_lens[l], 0, 0, 0};

                int64_t ret = test_syscall(probe->nr, args);
                if (ret >= 0) {
                    pr_err("test: %s accepted length %lu, returned %ld [FAILED]\n", probe->name,
                           illegal_lens[l], (long)ret);
                    len_ok = 0;
                }
            }

            // Each fits the one mapped page.
            const uint64_t legal_lens[] = {0, probe->unit, PAGE_SIZE};

            for (size_t l = 0; l < sizeof(legal_lens) / sizeof(legal_lens[0]); l++) {
                uint64_t args[6] = {fd, USER_RW_VA, legal_lens[l], 0, 0, 0};

                int64_t ret = test_syscall(probe->nr, args);
                if (ret < 0) {
                    pr_err("test: %s refused length %lu, returned %ld [FAILED]\n", probe->name,
                           legal_lens[l], (long)ret);
                    legal_ok = 0;
                }
            }
        }

        TEST_ASSERT("no length past the cap is accepted", len_ok);
        TEST_ASSERT("a length inside the buffer is served", legal_ok);

        if (dir_fd >= 0) {
            vfs_close(dir_fd);
        }
    }

    // The sweep below closes fd 0 and truncates whatever it names.
    vfs_close(scratch_fd);

    // an fd outside the table, or a slot in it with nothing open, is EBADF to every call
    {
        static const int64_t bad_fds[] = {-1,          -2147483648LL, VFS_MAX_FDS - 1,
                                          VFS_MAX_FDS, 65535,         0x7FFFFFFFFFFFFFFFLL};
        int open_fd = vfs_open("/", O_RDONLY);
        int fd_ok = 1;

        TEST_ASSERT("fd sweep has an open fd to pair with",
                    open_fd >= 0 && open_fd < VFS_MAX_FDS - 1);

        // fd_flags follows fd_table, so with a flag set a bound off by one reads a non-NULL file.
        struct process *kernel = process_table[0];
        unsigned long fdflags = spin_lock_irqsave(&kernel->fd_lock);
        int saved_flag = kernel->fd_flags[0];
        kernel->fd_flags[0] = FD_CLOEXEC;
        spin_unlock_irqrestore(&kernel->fd_lock, fdflags);

        for (size_t p = 0; open_fd >= 0 && p < sizeof(fd_probes) / sizeof(fd_probes[0]); p++) {
            const struct fd_probe *probe = &fd_probes[p];

            for (size_t f = 0; f < sizeof(bad_fds) / sizeof(bad_fds[0]); f++) {
                if (probe->open_arg >= 0 && bad_fds[f] >= 0 && bad_fds[f] < VFS_MAX_FDS) {
                    continue;
                }
                uint64_t args[6];
                memcpy(args, probe->args, sizeof(args));
                args[probe->fd_arg] = (uint64_t)bad_fds[f];
                if (probe->open_arg >= 0) {
                    args[probe->open_arg] = (uint64_t)open_fd;
                }

                int64_t ret = test_syscall(probe->nr, args);
                if (ret != -EBADF) {
                    pr_err("test: %s on fd %ld returned %ld, not -EBADF [FAILED]\n", probe->name,
                           (long)bad_fds[f], (long)ret);
                    fd_ok = 0;
                }
            }
        }

        TEST_ASSERT("every fd-taking call refuses a bad fd with EBADF", fd_ok);

        fdflags = spin_lock_irqsave(&kernel->fd_lock);
        kernel->fd_flags[0] = saved_flag;
        spin_unlock_irqrestore(&kernel->fd_lock, fdflags);

        if (open_fd >= 0) {
            vfs_close(open_fd);
        }
    }

    // a kernel address is never a user buffer, whichever argument carries it
    {
        uint64_t addr = (uint64_t)(uintptr_t)kernel_target;
        char seed[sizeof(kernel_target)];
        int kaddr_ok = 1;

        memset(kernel_target, 0, sizeof(kernel_target));
        strcpy(kernel_target, SCRATCH_PATH);
        memcpy(seed, kernel_target, sizeof(seed));
        strcpy(rw, SCRATCH_PATH);

        for (size_t p = 0; p < sizeof(ptr_probes) / sizeof(ptr_probes[0]); p++) {
            uint64_t args[6];
            memcpy(args, ptr_probes[p].args, sizeof(args));
            args[ptr_probes[p].ptr_arg] = addr;

            if (test_syscall(ptr_probes[p].nr, args) >= 0) {
                pr_err("test: %s accepted a kernel address [FAILED]\n", ptr_probes[p].name);
                kaddr_ok = 0;
            }
        }

        if (memcmp(kernel_target, seed, sizeof(seed)) != 0) {
            kaddr_ok = 0;
        }

        TEST_ASSERT("a kernel address is refused and left untouched", kaddr_ok);
    }

    // each number the table does not name, once with zeroed arguments: a fault never returns
    {
        int swept = 0;

        for (uint64_t nr = 1; nr <= SYS_MAX; nr++) {
            if (is_skipped(nr)) {
                continue;
            }

            uint64_t args[6] = {0};
            if (test_syscall(nr, args) != -ENOSYS) {
                swept++;
            }
        }

        int expected = SYS_MAX - (int)(sizeof(unassigned) / sizeof(unassigned[0]))
                       - (int)(sizeof(skipped) / sizeof(skipped[0]));
        TEST_ASSERT_EQ("every unskipped syscall survives zeroed arguments", swept, expected);
    }

    // a result that cannot be copied out is EFAULT, and pipe takes back the descriptors it made
    {
        int fds_before = open_fds();
        syscall_test_fail_copy_out = 1;
        uint64_t pargs[6] = {USER_RW_VA, 0, 0, 0, 0, 0};
        int64_t pipe_rc = test_syscall(SYS_PIPE, pargs);
        TEST_ASSERT_EQ("a pipe whose fds cannot be returned fails with EFAULT", pipe_rc, -EFAULT);
        TEST_ASSERT_EQ("and leaves no descriptor open", open_fds(), fds_before);

        strcpy(rw, SCRATCH_PATH);
        syscall_test_fail_copy_out = 1;
        uint64_t sargs[6] = {USER_RW_VA, USER_RW_VA + 256, 0, 0, 0, 0};
        TEST_ASSERT_EQ("a stat whose buffer cannot be filled fails with EFAULT",
                       test_syscall(SYS_STAT, sargs), -EFAULT);
        syscall_test_fail_copy_out = 0;

        // a waitpid whose status cannot be returned leaves the child to be waited for again
        int child = process_test_claim_slot();
        TEST_ASSERT("setup: a zombie child of slot 0", child > 0);
        if (child > 0) {
            process_find((uint32_t)child)->exit_status = 7 << 8;
            process_find((uint32_t)child)->state = PROCESS_STATE_ZOMBIE;
            uint64_t wargs[6] = {(uint64_t)child, USER_RW_VA + 512, 0, 0, 0, 0};

            syscall_test_fail_copy_out = 1;
            TEST_ASSERT_EQ("a waitpid whose status cannot be returned fails with EFAULT",
                           test_syscall(SYS_WAITPID, wargs), -EFAULT);
            syscall_test_fail_copy_out = 0;
            TEST_ASSERT("and the child is still there to wait for",
                        process_find((uint32_t)child) != NULL);
            TEST_ASSERT_EQ("the next waitpid reaps it", test_syscall(SYS_WAITPID, wargs), child);
            TEST_ASSERT_EQ("and returns its status", *(int *)(rw + 512), 7 << 8);
            if (process_find((uint32_t)child)) {
                process_test_release_slot((uint32_t)child);
            }
        }
    }

    // the same when the buffer is unmapped after the call has begun
    {
        int fds_before = open_fds();
        TEST_ASSERT("setup: a page to lose",
                    test_map_user_page(pgd, USER_LOST_VA, MMU_PAGE_USER_DATA) != NULL);
        lost_pgd = pgd;
        syscall_test_copy_out_hook = unmap_during_copy_out;
        uint64_t pargs[6] = {USER_LOST_VA, 0, 0, 0, 0, 0};
        TEST_ASSERT_EQ("pipe fails when its buffer goes", test_syscall(SYS_PIPE, pargs), -EFAULT);
        TEST_ASSERT_EQ("and leaves no descriptor open either", open_fds(), fds_before);

        TEST_ASSERT("setup: another",
                    test_map_user_page(pgd, USER_LOST_VA, MMU_PAGE_USER_DATA) != NULL);
        syscall_test_copy_out_hook = unmap_during_copy_out;
        uint64_t targs[6] = {CLOCK_MONOTONIC, USER_LOST_VA, 0, 0, 0, 0};
        TEST_ASSERT_EQ("so does clock_gettime", test_syscall(SYS_CLOCK_GETTIME, targs), -EFAULT);
        syscall_test_copy_out_hook = NULL;
    }

    // a file read goes from the page cache to the user's page with no buffer between
    {
        static char text[300];
        for (size_t i = 0; i < sizeof(text); i++) {
            text[i] = (char)('a' + i % 26);
        }
        int fd = vfs_open(SCRATCH_PATH, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT_EQ("setup: a file", vfs_write(fd, text, sizeof(text)), sizeof(text));
        vfs_lseek(fd, 0, SEEK_SET);

        uint64_t args[6] = {(uint64_t)fd, USER_RW_VA + 3, 200, 0, 0, 0};
        heap_test_fail_nth(1);
        pmm_test_fail_nth(1);
        int64_t r = test_syscall(SYS_READ, args);
        unsigned long pages_left = pmm_test_fail_nth(0);
        unsigned long heap_left = heap_test_fail_nth(0);
        TEST_ASSERT_EQ("a cached read", r, 200);
        TEST_ASSERT("allocates nothing", pages_left == 1 && heap_left == 1);
        TEST_ASSERT("and has the bytes", memcmp(rw + 3, text, 200) == 0);

        // 40 bytes of room before an unmapped page
        args[1] = USER_RW_VA + PAGE_SIZE - 40;
        args[2] = 100;
        TEST_ASSERT_EQ("a read stops at an unmapped page", test_syscall(SYS_READ, args), 40);
        TEST_ASSERT("with what came before it", memcmp(rw + PAGE_SIZE - 40, text + 200, 40) == 0);
        TEST_ASSERT_EQ("and the position there", vfs_lseek(fd, 0, SEEK_CUR), 240);
        args[1] = USER_RW_VA + PAGE_SIZE;
        TEST_ASSERT_EQ("one with no room at all fails", test_syscall(SYS_READ, args), -EFAULT);
        TEST_ASSERT_EQ("and moves nothing", vfs_lseek(fd, 0, SEEK_CUR), 240);

        uint64_t at[6] = {(uint64_t)fd, USER_RW_VA, 64, 100, 0, 0};
        TEST_ASSERT_EQ("pread reads the same way", test_syscall(SYS_PREAD, at), 64);
        TEST_ASSERT("from its own offset", memcmp(rw, text + 100, 64) == 0);
        TEST_ASSERT_EQ("without the position", vfs_lseek(fd, 0, SEEK_CUR), 240);
        vfs_close(fd);
    }

    // a pipe gives up nothing to a buffer that is known to be bad
    {
        int p[2];
        TEST_ASSERT_EQ("setup: a pipe", pipe_create(p), 0);
        vfs_write(p[1], "keep", 4);
        uint64_t args[6] = {(uint64_t)p[0], USER_RW_VA + PAGE_SIZE, 4, 0, 0, 0};
        TEST_ASSERT_EQ("a pipe read to nowhere fails", test_syscall(SYS_READ, args), -EFAULT);
        args[1] = USER_RW_VA;
        TEST_ASSERT_EQ("and the bytes are still there", test_syscall(SYS_READ, args), 4);
        TEST_ASSERT("unchanged", memcmp(rw, "keep", 4) == 0);
        vfs_close(p[0]);
        vfs_close(p[1]);
    }

    // a child that exits while its stop is being copied out still reports the exit
    {
        static struct task stopped_task;
        int child = process_test_claim_slot();
        TEST_ASSERT("setup: a stopped child of slot 0", child > 0);
        if (child > 0) {
            stopped_task.state = SCHED_TASK_STOPPED;
            process_find((uint32_t)child)->main_task = &stopped_task;
            process_find((uint32_t)child)->stop_sig = SIGTSTP;
            racing_child = child;
            uint64_t wargs[6] = {(uint64_t)child, USER_RW_VA + 512, WUNTRACED, 0, 0, 0};

            syscall_test_copy_out_hook = child_exits_during_copy_out;
            TEST_ASSERT_EQ("waitpid reports the stop", test_syscall(SYS_WAITPID, wargs), child);
            syscall_test_copy_out_hook = NULL;
            TEST_ASSERT("as a stop", WIFSTOPPED(*(int *)(rw + 512)));
            TEST_ASSERT("and leaves the exited child to be waited for",
                        process_find((uint32_t)child) != NULL);
            TEST_ASSERT_EQ("the next waitpid reaps it", test_syscall(SYS_WAITPID, wargs), child);
            TEST_ASSERT_EQ("and returns its exit status", *(int *)(rw + 512), 3);
            if (process_find((uint32_t)child)) {
                process_find((uint32_t)child)->main_task = NULL;
                process_test_release_slot((uint32_t)child);
            }
        }
    }

    // a transfer as large as the cap bounces through the page allocator and leaves the heap alone
    {
        int mapped = 1;
        for (size_t i = 0; mapped && i < SYSCALL_MAX_RW_SIZE / PAGE_SIZE; i++) {
            mapped =
                test_map_user_page(pgd, USER_BIG_VA + i * PAGE_SIZE, MMU_PAGE_USER_DATA) != NULL;
        }
        TEST_ASSERT("setup: a user buffer as large as the cap", mapped);

        int big_fd = vfs_open(SCRATCH_PATH, O_RDONLY);
        uint64_t args[6] = {(uint64_t)big_fd, USER_BIG_VA, SYSCALL_MAX_RW_SIZE, 0, 0, 0};
        heap_test_fail_nth(1);
        int64_t r = mapped && big_fd >= 0 ? test_syscall(SYS_READ, args) : -1;
        unsigned long left = heap_test_fail_nth(0);
        if (big_fd >= 0) {
            vfs_close(big_fd);
        }
        TEST_ASSERT_EQ("a read as large as the cap succeeds", r < 0 ? r : 0, 0);
        TEST_ASSERT("and takes nothing from the heap", left == 1);
    }

    drop_cwd();
    vfs_unlink(SCRATCH_PATH);
    test_release_user_pgd(pgd);

    TEST_SUITE_END("Syscall Bounds");
}
