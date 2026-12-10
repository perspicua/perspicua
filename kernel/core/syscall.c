/*
 * syscall.c - System call dispatcher and userspace interface.
 */

#include "core/syscall.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"
#include "uapi/mman.h"
#include "uapi/syscalls.h"
#include "uapi/time.h"
#include "uapi/types.h"

#include "arch/irq.h"
#include "arch/uaccess.h"

#include "core/signals.h"
#include "core/syscall_trace.h"
#include "core/timer.h"
#include "core/tty.h"
#include "driver/block.h"
#include "driver/uart.h"
#include "fs/devfs.h"
#include "fs/pagecache.h"
#include "fs/pipe.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "panic.h"
#include "sched/process.h"
#include "sched/sched.h"

#ifdef CONFIG_TESTS
volatile int syscall_test_fail_copy_out;
void (*volatile syscall_test_copy_out_hook)(void);
#endif

// Copies a result out once its side effects are done; a failure is EFAULT.
static int copy_result_out(void *udest, const void *ksrc, size_t n)
{
#ifdef CONFIG_TESTS
    if (syscall_test_fail_copy_out) {
        syscall_test_fail_copy_out = 0;
        return -EFAULT;
    }
    void (*hook)(void) = syscall_test_copy_out_hook;
    if (hook) {
        syscall_test_copy_out_hook = NULL;
        hook();
    }
#endif
    return copy_to_user(udest, ksrc, n) != 0 ? -EFAULT : 0;
}

int syscall_validate_user_buffer(const void *ptr, size_t len, int writable)
{
    if (!ptr || len == 0) {
        return 0;
    }

    uintptr_t start = (uintptr_t)ptr;
    uintptr_t end = start + len;

    // Past USER_VA_LIMIT, L1_IDX wraps onto another entry of the same pgd.
    if (end < start || end > KERNEL_VMA || end > USER_VA_LIMIT) {
        return 0;
    }

    // The caller's own tables, which cannot go while it is here: the lock covers the pointer read.
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_current();
    unsigned long *pgd = p ? p->user_pgd : NULL;
    spin_unlock_irqrestore(&process_table_lock, flags);

    if (!pgd) {
        return 0;
    }

    return mmu_user_range_ok(pgd, start, end, writable);
}

// The session of a group, or 0 if it has no members. Caller holds process_table_lock.
static uint32_t pgid_session_locked(uint32_t pgid)
{
    if (pgid == 0) {
        return 0;
    }

    for (uint32_t i = 1; i < PROCESS_TABLE_SIZE; i++) {
        struct process *p = process_table[i];
        if (p && p->state == PROCESS_STATE_RUNNING && p->pgid == pgid) {
            return p->sid;
        }
    }
    return 0;
}

// The caller owns *out on success; every path-taking syscall copies through here.
static int copy_path_from_user(const char *upath, char **out)
{
    *out = NULL;

    if (!upath || (uintptr_t)upath >= USER_VA_LIMIT) {
        return -EFAULT;
    }

    char *kpath = heap_malloc(VFS_MAX_PATH_LEN);
    if (!kpath) {
        return -ENOMEM;
    }

    long copied = strncpy_from_user(kpath, upath, VFS_MAX_PATH_LEN);
    if (copied < 0) {
        heap_free(kpath);
        return (int)copied;
    }

    *out = kpath;
    return 0;
}

// Checks the range is readable and in bounds; the caller owns *out on success.
// A page or more comes from the page allocator and goes straight back: the heap never shrinks.
static void *bounce_alloc(size_t len)
{
    return len >= PAGE_SIZE ? pmm_alloc_pages_nozero((len + PAGE_SIZE - 1) / PAGE_SIZE)
                            : heap_malloc(len);
}

static void bounce_free(void *buf, size_t len)
{
    if (len >= PAGE_SIZE) {
        pmm_free_pages(buf);
    } else {
        heap_free(buf);
    }
}

static int copy_buf_from_user(const void *ubuf, size_t len, void **out)
{
    *out = NULL;

    if (len == 0 || len > SYSCALL_MAX_RW_SIZE) {
        return -EINVAL;
    }

    if (!syscall_validate_user_buffer(ubuf, len, 0)) {
        return -EFAULT;
    }

    void *kbuf = bounce_alloc(len);
    if (!kbuf) {
        return -ENOMEM;
    }

    if (copy_from_user(kbuf, ubuf, len) != 0) {
        bounce_free(kbuf, len);
        return -EFAULT;
    }

    *out = kbuf;
    return 0;
}

// Checks the range is writable and in bounds; the caller owns *out on success.
static int alloc_user_out_buf(const void *ubuf, size_t len, void **out)
{
    *out = NULL;

    if (len == 0 || len > SYSCALL_MAX_RW_SIZE) {
        return -EINVAL;
    }

    if (!syscall_validate_user_buffer(ubuf, len, 1)) {
        return -EFAULT;
    }

    void *kbuf = bounce_alloc(len);
    if (!kbuf) {
        return -ENOMEM;
    }

    *out = kbuf;
    return 0;
}

// For output whose length is known only once the operation finishes.
static int copy_buf_to_user(void *ubuf, const void *kbuf, size_t len)
{
    if (len == 0) {
        return 0;
    }

    if (!syscall_validate_user_buffer(ubuf, len, 1)) {
        return -EFAULT;
    }

    if (copy_to_user(ubuf, kbuf, len) != 0) {
        return -EFAULT;
    }

    return 0;
}

// From a handler that built tf itself (exec, sigreturn); no syscall can return INT64_MAX.
#define SYSCALL_RETAIN_FRAME ((int64_t)0x7FFFFFFFFFFFFFFFLL)

static int64_t getpid_handler(struct exception_trap_frame *tf)
{
    (void)tf;
    return (int64_t)sched_current_task()->pid;
}

static int64_t yield_handler(struct exception_trap_frame *tf)
{
    (void)tf;
    sched_schedule();
    return 0;
}

static int64_t getppid_handler(struct exception_trap_frame *tf)
{
    (void)tf;
    struct process *proc = process_current();
    if (!proc) {
        return -ESRCH;
    }
    return (int64_t)proc->parent_pid;
}

static int64_t setpgid_handler(struct exception_trap_frame *tf)
{
    int target_pid = (int)tf->x[0];
    int new_pgid = (int)tf->x[1];

    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }

    if (target_pid == 0) {
        target_pid = curr_pid;
    }
    if (new_pgid == 0) {
        new_pgid = target_pid;
    }

    // A pgid is always some process's pid, so it carries the same bound.
    if (target_pid < 1 || target_pid >= PROCESS_TABLE_SIZE || new_pgid < 1
        || new_pgid >= PROCESS_TABLE_SIZE) {
        return -EINVAL;
    }

    unsigned long irqf = spin_lock_irqsave(&process_table_lock);
    struct process *target_proc = process_table[target_pid];
    if (!target_proc || target_proc->state != PROCESS_STATE_RUNNING) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -ESRCH;
    }

    // Only the caller itself or a direct child.
    if (target_pid != curr_pid && (int)target_proc->parent_pid != curr_pid) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -ESRCH;
    }

    // Only before the child execs; moving yourself stays legal.
    if (target_pid != curr_pid && target_proc->has_execed) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -EACCES;
    }

    // A session leader's pid names its session, so it cannot name a group elsewhere.
    if (target_proc->sid == target_proc->pid) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -EPERM;
    }

    // Groups never span sessions; an empty one is legal only for a target creating its own.
    uint32_t group_sid = pgid_session_locked((uint32_t)new_pgid);
    if (group_sid == 0) {
        if (new_pgid != target_pid) {
            spin_unlock_irqrestore(&process_table_lock, irqf);
            return -EPERM;
        }
    } else if (group_sid != target_proc->sid) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -EPERM;
    }

    target_proc->pgid = (uint32_t)new_pgid;
    spin_unlock_irqrestore(&process_table_lock, irqf);
    return 0;
}

static int64_t getpgid_handler(struct exception_trap_frame *tf)
{
    int target_pid = (int)tf->x[0];
    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }
    if (target_pid == 0) {
        target_pid = curr_pid;
    }
    if (target_pid < 0 || target_pid >= PROCESS_TABLE_SIZE) {
        return -EINVAL;
    }

    unsigned long irqf = spin_lock_irqsave(&process_table_lock);
    struct process *target_proc = process_table[target_pid];
    if (!target_proc || target_proc->state != PROCESS_STATE_RUNNING) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -ESRCH;
    }
    uint32_t res_pgid = target_proc->pgid;
    spin_unlock_irqrestore(&process_table_lock, irqf);
    return (int64_t)res_pgid;
}

// The tty open on fd, or NULL with *err set: EBADF when nothing is open there, ENOTTY otherwise.
static struct tty *fd_tty(struct process *p, int fd, int *err)
{
    if (fd < 0 || fd >= VFS_MAX_FDS) {
        *err = -EBADF;
        return NULL;
    }

    unsigned long flags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *file = p->fd_table[fd];
    struct tty *tty = NULL;
    if (!file) {
        *err = -EBADF;
    } else if (file->node && file->node->ops == &devfs_tty_ops && file->node->internal_info) {
        tty = (struct tty *)file->node->internal_info;
    } else {
        *err = -ENOTTY;
    }
    spin_unlock_irqrestore(&p->fd_lock, flags);
    return tty;
}

static int64_t tcsetpgrp_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    int new_pgid = (int)tf->x[1];

    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }
    if (new_pgid < 1 || new_pgid >= PROCESS_TABLE_SIZE) {
        return -EINVAL;
    }

    struct process *curr_proc = process_slot((uint32_t)curr_pid);
    if (!curr_proc) {
        return -ESRCH;
    }

    int err = 0;
    struct tty *tty = fd_tty(curr_proc, fd, &err);
    if (!tty) {
        return err;
    }

    unsigned long irqf = spin_lock_irqsave(&process_table_lock);
    uint32_t caller_sid = curr_proc->sid;
    int caller_is_leader = curr_proc->sid == curr_proc->pid;
    uint32_t group_sid = pgid_session_locked((uint32_t)new_pgid);
    spin_unlock_irqrestore(&process_table_lock, irqf);

    if (group_sid == 0 || group_sid != caller_sid) {
        return -EPERM;
    }

    if (tty_access_check(tty, SIGTTOU) == TTY_ACCESS_STOPPED) {
        return -EINTR;
    }

    unsigned long ttyflags = spin_lock_irqsave(&tty->lock);
    if (tty->session_id == 0 && caller_is_leader) {
        tty->session_id = caller_sid;
    }
    if (tty->session_id != caller_sid) {
        spin_unlock_irqrestore(&tty->lock, ttyflags);
        return -ENOTTY;
    }
    tty->foreground_pgid = (uint32_t)new_pgid;
    spin_unlock_irqrestore(&tty->lock, ttyflags);

    return 0;
}

static int64_t tcgetpgrp_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }

    struct process *curr_proc = process_slot((uint32_t)curr_pid);
    if (!curr_proc) {
        return -ESRCH;
    }

    int err = 0;
    struct tty *tty = fd_tty(curr_proc, fd, &err);
    if (!tty) {
        return err;
    }

    unsigned long ttyflags = spin_lock_irqsave(&tty->lock);
    uint32_t fg_pgid = tty->foreground_pgid;
    spin_unlock_irqrestore(&tty->lock, ttyflags);

    return (int64_t)fg_pgid;
}

static int64_t setsid_handler(struct exception_trap_frame *tf)
{
    (void)tf;
    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }

    unsigned long irqf = spin_lock_irqsave(&process_table_lock);
    struct process *curr_p = process_table[curr_pid];
    if (!curr_p || curr_p->state != PROCESS_STATE_RUNNING) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -ESRCH;
    }

    if (curr_p->pgid == curr_p->pid) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -EPERM;
    }

    curr_p->sid = curr_p->pid;
    curr_p->pgid = curr_p->pid;
    uint32_t new_sid = curr_p->sid;
    spin_unlock_irqrestore(&process_table_lock, irqf);

    return (int64_t)new_sid;
}

static int64_t getsid_handler(struct exception_trap_frame *tf)
{
    int target_pid = (int)tf->x[0];
    int curr_pid = process_current_pid();
    if (curr_pid < 0) {
        return -ESRCH;
    }
    if (target_pid == 0) {
        target_pid = curr_pid;
    }
    if (target_pid < 0 || target_pid >= PROCESS_TABLE_SIZE) {
        return -EINVAL;
    }

    unsigned long irqf = spin_lock_irqsave(&process_table_lock);
    struct process *target_proc = process_table[target_pid];
    if (!target_proc || target_proc->state != PROCESS_STATE_RUNNING) {
        spin_unlock_irqrestore(&process_table_lock, irqf);
        return -ESRCH;
    }
    uint32_t res_sid = target_proc->sid;
    spin_unlock_irqrestore(&process_table_lock, irqf);
    return (int64_t)res_sid;
}

static int64_t gettimeofday_handler(struct exception_trap_frame *tf)
{
    struct timeval *tv = (struct timeval *)tf->x[0];

    if (!tv || !syscall_validate_user_buffer(tv, sizeof(struct timeval), 1)) {
        return -EFAULT;
    }

    unsigned long ms = timer_get_system_time();
    struct timeval ktv;
    ktv.tv_sec = timer_boot_epoch() + (time_t)(ms / 1000);
    ktv.tv_usec = (long)((ms % 1000) * 1000);

    if (copy_to_user(tv, &ktv, sizeof(struct timeval)) != 0) {
        return -EFAULT;
    }

    return 0;
}

static int64_t clock_gettime_handler(struct exception_trap_frame *tf)
{
    clockid_t clk_id = (clockid_t)tf->x[0];
    struct timespec *tp = (struct timespec *)tf->x[1];

    if (clk_id != CLOCK_REALTIME && clk_id != CLOCK_MONOTONIC) {
        return -EINVAL;
    }

    if (!tp || !syscall_validate_user_buffer(tp, sizeof(struct timespec), 1)) {
        return -EFAULT;
    }

    unsigned long ms = timer_get_system_time();
    struct timespec ktp;
    ktp.tv_sec = (time_t)(ms / 1000) + (clk_id == CLOCK_REALTIME ? timer_boot_epoch() : 0);
    ktp.tv_nsec = (long)((ms % 1000) * 1000000);

    if (copy_to_user(tp, &ktp, sizeof(struct timespec)) != 0) {
        return -EFAULT;
    }

    return 0;
}

static unsigned long ms_until(unsigned long deadline)
{
    // Signed, so a wrap reads as "deadline passed".
    long left = (long)(deadline - timer_get_system_time());
    return left > 0 ? (unsigned long)left : 0;
}

static int64_t nanosleep_handler(struct exception_trap_frame *tf)
{
    const struct timespec *req = (const struct timespec *)tf->x[0];
    struct timespec *rem = (struct timespec *)tf->x[1];
    struct task *curr = sched_current_task();

    unsigned long resume_at = curr->sleep_resume_at;
    curr->sleep_resume_at = 0;

    if (!req || !syscall_validate_user_buffer(req, sizeof(struct timespec), 0)) {
        return -EFAULT;
    }

    if (rem && !syscall_validate_user_buffer(rem, sizeof(struct timespec), 1)) {
        return -EFAULT;
    }

    struct timespec kreq;
    if (copy_from_user(&kreq, req, sizeof(struct timespec)) != 0) {
        return -EFAULT;
    }

    if (kreq.tv_sec < 0 || kreq.tv_nsec < 0 || kreq.tv_nsec > 999999999) {
        return -EINVAL;
    }

    // Caps tv_sec so tv_sec * 1000 cannot overflow.
    if (kreq.tv_sec > (time_t)(0x7FFFFFFFFFFFFFFFLL / 1000)) {
        return -EINVAL;
    }

    unsigned long ms =
        (unsigned long)kreq.tv_sec * 1000 + ((unsigned long)kreq.tv_nsec + 999999) / 1000000;

    unsigned long deadline = resume_at ? resume_at : sched_deadline(ms);

    // Only a signal ends the sleep early; anything else re-sleeps the rest.
    unsigned long left;
    while ((left = ms_until(deadline)) > 0 && !signal_pending(process_current())) {
        sched_sleep_ms_interruptible(left);
    }

    if (rem) {
        struct timespec krem = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
        if (copy_to_user(rem, &krem, sizeof(struct timespec)) != 0) {
            return -EFAULT;
        }
    }

    if (left == 0) {
        return 0;
    }

    // A stop or a handlerless signal re-issues the call, which resumes this deadline.
    curr->sleep_resume_at = deadline;
    return -ERESTARTNOHAND;
}

static int64_t exit_handler(struct exception_trap_frame *tf)
{
    int status = (int)tf->x[0];
    struct task *curr = sched_current_task();
    process_exit(curr->pid, status);
}

static int64_t fork_handler(struct exception_trap_frame *tf)
{
    return process_fork(tf);
}

static int64_t waitpid_handler(struct exception_trap_frame *tf)
{
    int wait_pid = (int)tf->x[0];
    int *ustatus = (int *)tf->x[1];
    int options = (int)tf->x[2];
    int kstatus = 0;

    if (ustatus != NULL && !syscall_validate_user_buffer(ustatus, sizeof(int), 1)) {
        return -EFAULT;
    }

    // Reported first and reaped only once the status is out, so a failed copy loses nothing.
    int peek = ustatus != NULL ? PROCESS_WAIT_PEEK : 0;
    int res = process_waitpid(wait_pid, &kstatus, (options & ~PROCESS_WAIT_PEEK) | peek);
    if (res > 0 && peek) {
        if (copy_result_out(ustatus, &kstatus, sizeof(int)) != 0) {
            return -EFAULT;
        }
        if (!WIFSTOPPED(kstatus)) {
            process_wait_commit(res);
        }
    }
    return res;
}

static int64_t exec_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)(tf->x[0]);
    char *const *argv = (char *const *)(tf->x[1]);
    char *const *envp = (char *const *)(tf->x[2]);

    if (!syscall_validate_user_buffer(path, 1, 0)) {
        return -EFAULT;
    }

    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }

    int res = process_exec(kpath, argv, envp);
    heap_free(kpath);

    if (res < 0) {
        return res;
    }

    return SYSCALL_RETAIN_FRAME;
}

static int64_t kill_handler(struct exception_trap_frame *tf)
{
    int target_pid = (int)tf->x[0];
    int sig = (int)tf->x[1];

    // Signal 0 runs every check and sends nothing: it asks whether the target is there.
    if (sig < 0 || sig >= NSIG) {
        return -EINVAL;
    }

    struct task *curr = sched_current_task();
    uint32_t pid = curr->pid;
    struct process *proc = process_slot(pid);
    if (!proc) {
        return -ESRCH;
    }

    // pid > 0 one process, 0 the caller's group, -1 broadcast (unsupported), < -1 group -pid.
    if (target_pid == -1) {
        return -ESRCH;
    }

    if (target_pid > 0) {
        return signal_kill(pid, (uint32_t)target_pid, sig);
    } else if (target_pid == 0) {
        if (proc->pgid == 0) {
            return -EPERM;
        }
        if (sig == 0) {
            return 0;
        }
        return signal_send_group(proc->pgid, sig);
    } else { // target_pid < -1
        int64_t raw_pid = target_pid;
        uint64_t abs_pgid = (uint64_t)(-raw_pid);
        if (abs_pgid == 0 || abs_pgid >= PROCESS_TABLE_SIZE) {
            return -ESRCH;
        }

        uint32_t target_pgid = (uint32_t)abs_pgid;

        // Allowed for a member, a group the caller's pid names, or a member's parent.
        int allowed = 0;
        if (proc->pgid == target_pgid || proc->pid == target_pgid) {
            allowed = 1;
        } else {
            unsigned long irqf = spin_lock_irqsave(&process_table_lock);
            for (uint32_t i = 1; i < PROCESS_TABLE_SIZE; i++) {
                struct process *p = process_table[i];
                if (p && p->state == PROCESS_STATE_RUNNING && p->pgid == target_pgid) {
                    if (p->parent_pid == proc->pid || (int)proc->parent_pid == (int)p->pid) {
                        allowed = 1;
                        break;
                    }
                }
            }
            spin_unlock_irqrestore(&process_table_lock, irqf);
        }

        if (!allowed) {
            return -EPERM;
        }

        if (sig == 0) {
            unsigned long irqf = spin_lock_irqsave(&process_table_lock);
            int exists = pgid_session_locked(target_pgid) != 0;
            spin_unlock_irqrestore(&process_table_lock, irqf);
            return exists ? 0 : -ESRCH;
        }

        return signal_send_group(target_pgid, sig);
    }
}

static int64_t sigaction_handler(struct exception_trap_frame *tf)
{
    int sig = (int)tf->x[0];
    const struct sigaction *uact = (const struct sigaction *)tf->x[1];
    struct sigaction *uoact = (struct sigaction *)tf->x[2];

    if (sig >= NSIG || sig < 1 || sig == SIGKILL || sig == SIGSTOP) {
        return -EINVAL;
    }

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    if (uoact) {
        if (!syscall_validate_user_buffer(uoact, sizeof(struct sigaction), 1)) {
            return -EFAULT;
        }
        if (copy_to_user(uoact, &proc->signal_handlers[sig - 1], sizeof(struct sigaction)) != 0) {
            return -ENOMEM;
        }
    }

    if (uact) {
        if (!syscall_validate_user_buffer(uact, sizeof(struct sigaction), 0)) {
            return -EFAULT;
        }
        struct sigaction kact;
        if (copy_from_user(&kact, uact, sizeof(struct sigaction)) != 0) {
            return -ENOMEM;
        }
        kact.sa_mask &= ~((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)));

        // Under signal_send's lock; ignoring a signal also discards a pending instance.
        unsigned long flags = spin_lock_irqsave(&process_table_lock);
        proc->signal_handlers[sig - 1] = kact;
        if (kact.sa_handler == SIG_IGN) {
            __atomic_fetch_and(&proc->pending_signals, ~(1u << (sig - 1)), __ATOMIC_SEQ_CST);
        }
        spin_unlock_irqrestore(&process_table_lock, flags);
    }

    return 0;
}

static int64_t sigaltstack_handler(struct exception_trap_frame *tf)
{
    const stack_t *uss = (const stack_t *)tf->x[0];
    stack_t *uoss = (stack_t *)tf->x[1];

    struct process *proc = process_current();
    if (!proc) {
        return -ESRCH;
    }

    int on_stack = signal_on_altstack(proc, tf->sp_el0);

    if (uoss) {
        if (!syscall_validate_user_buffer(uoss, sizeof(stack_t), 1)) {
            return -EFAULT;
        }
        stack_t old = proc->sigaltstack;
        old.ss_flags = on_stack ? SS_ONSTACK : (old.ss_sp ? 0 : SS_DISABLE);
        if (copy_to_user(uoss, &old, sizeof(stack_t)) != 0) {
            return -EFAULT;
        }
    }

    if (!uss) {
        return 0;
    }

    // Swapping it out underfoot would move the stack a handler is running on.
    if (on_stack) {
        return -EPERM;
    }

    if (!syscall_validate_user_buffer(uss, sizeof(stack_t), 0)) {
        return -EFAULT;
    }
    stack_t kss;
    if (copy_from_user(&kss, uss, sizeof(stack_t)) != 0) {
        return -EFAULT;
    }

    if (kss.ss_flags & ~SS_DISABLE) {
        return -EINVAL;
    }

    if (kss.ss_flags & SS_DISABLE) {
        memset(&proc->sigaltstack, 0, sizeof(proc->sigaltstack));
        return 0;
    }

    if (kss.ss_size < MINSIGSTKSZ) {
        return -ENOMEM;
    }

    uintptr_t base = (uintptr_t)kss.ss_sp;
    if (base == 0 || base + kss.ss_size < base || base + kss.ss_size > KERNEL_VMA) {
        return -EINVAL;
    }
    if (!syscall_validate_user_buffer(kss.ss_sp, kss.ss_size, 1)) {
        return -EFAULT;
    }

    kss.ss_flags = 0;
    proc->sigaltstack = kss;
    return 0;
}

static int64_t sigprocmask_handler(struct exception_trap_frame *tf)
{
    int how = (int)tf->x[0];
    const sigset_t *uset = (const sigset_t *)tf->x[1];
    sigset_t *uoset = (sigset_t *)tf->x[2];

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    if (uoset) {
        if (!syscall_validate_user_buffer(uoset, sizeof(sigset_t), 1)) {
            return -EFAULT;
        }
        if (copy_to_user(uoset, &proc->blocked_signals, sizeof(sigset_t)) != 0) {
            return -ENOMEM;
        }
    }

    if (uset) {
        if (!syscall_validate_user_buffer(uset, sizeof(sigset_t), 0)) {
            return -EFAULT;
        }
        sigset_t kset;
        if (copy_from_user(&kset, uset, sizeof(sigset_t)) != 0) {
            return -ENOMEM;
        }

        if (how == SIG_BLOCK) {
            proc->blocked_signals |= kset;
        } else if (how == SIG_UNBLOCK) {
            proc->blocked_signals &= ~kset;
        } else if (how == SIG_SETMASK) {
            proc->blocked_signals = kset;
        } else {
            return -EINVAL;
        }

        proc->blocked_signals &= ~((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)));
    }

    return 0;
}

static int64_t sigpending_handler(struct exception_trap_frame *tf)
{
    sigset_t *uset = (sigset_t *)tf->x[0];
    if (!syscall_validate_user_buffer(uset, sizeof(sigset_t), 1)) {
        return -EFAULT;
    }

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    // Pending means held back: an unblocked signal is on its way in, not waiting.
    sigset_t held = proc->pending_signals & proc->blocked_signals;
    if (copy_to_user(uset, &held, sizeof(sigset_t)) != 0) {
        return -ENOMEM;
    }
    return 0;
}

static int64_t sigsuspend_handler(struct exception_trap_frame *tf)
{
    const sigset_t *umask = (const sigset_t *)tf->x[0];
    if (!syscall_validate_user_buffer(umask, sizeof(sigset_t), 0)) {
        return -EFAULT;
    }
    sigset_t kmask;
    if (copy_from_user(&kmask, umask, sizeof(sigset_t)) != 0) {
        return -ENOMEM;
    }

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    sigset_t saved_mask = proc->blocked_signals;
    proc->blocked_signals = kmask;
    proc->blocked_signals &= ~((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)));

    // BLOCKED is published and fenced before the check, so a sender on any core sees it or is seen.
    for (;;) {
        unsigned long irqf = irq_save();
        sched_task_set_blocked(curr);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);

        if (signal_pending(proc)) {
            // A CAS: losing it means a waker already made us READY, which must stand.
            enum sched_task_state expected = SCHED_TASK_BLOCKED;
            __atomic_compare_exchange_n(&curr->state, &expected, SCHED_TASK_RUNNING, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            irq_restore(irqf);
            break;
        }

        sched_schedule();
        irq_restore(irqf);
    }

    // The handler runs after this returns; restoring the mask now would re-block the waking signal.
    proc->saved_sigmask = saved_mask;
    proc->has_saved_sigmask = 1;

    // A stop, or a signal with no handler, suspends again.
    return -ERESTARTNOHAND;
}

static int64_t sigreturn_handler(struct exception_trap_frame *tf)
{
    uintptr_t user_frame_ptr = tf->sp_el0;
    struct task *curr = sched_current_task();
    uint32_t pid = curr->pid;
    struct process *proc = process_slot(pid);

    if (user_frame_ptr == 0 || user_frame_ptr >= KERNEL_VMA
        || user_frame_ptr + sizeof(struct signal_frame) < user_frame_ptr) {
        process_exit(pid, PROCESS_KILLED_BY(SIGSEGV));
    }

    if (!syscall_validate_user_buffer((void *)user_frame_ptr, sizeof(struct signal_frame), 0)) {
        process_exit(pid, PROCESS_KILLED_BY(SIGSEGV));
    }

    struct signal_frame frame;
    if (copy_from_user(&frame, (void *)user_frame_ptr, sizeof(struct signal_frame)) != 0) {
        process_exit(pid, PROCESS_KILLED_BY(SIGSEGV));
    }

    if (frame.saved_tf.elr_el1 >= KERNEL_VMA || frame.saved_tf.sp_el0 >= KERNEL_VMA) {
        process_exit(pid, PROCESS_KILLED_BY(SIGSEGV));
    }

    memcpy(tf, &frame.saved_tf, sizeof(struct exception_trap_frame));

    if (proc) {
        // From the user stack, so scrubbed as sigprocmask's argument is.
        proc->blocked_signals = frame.saved_mask & ~((1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1)));
    }
    tf->spsr_el1 &= 0xF0000000ULL;
    tf->sp_el1 = 0;

    return SYSCALL_RETAIN_FRAME;
}

static int64_t open_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)(tf->x[0]);
    int flags = (int)(tf->x[1]);

    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }

    int fd = vfs_open(kpath, flags);
    heap_free(kpath);
    return fd;
}

static int64_t close_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    return vfs_close(fd);
}

static int64_t dup2_handler(struct exception_trap_frame *tf)
{
    int oldfd = (int)tf->x[0];
    int newfd = (int)tf->x[1];
    return vfs_dup2(oldfd, newfd);
}

static int64_t pipe_handler(struct exception_trap_frame *tf)
{
    int *upipefd = (int *)tf->x[0];
    int kpipefd[2];

    if (!syscall_validate_user_buffer(upipefd, sizeof(int) * 2, 1)) {
        return -EFAULT;
    }

    int res = pipe_create(kpipefd);
    if (res == 0) {
        if (copy_result_out(upipefd, kpipefd, sizeof(int) * 2) != 0) {
            // The caller never learns the numbers, so they would stay open for good.
            vfs_close(kpipefd[0]);
            vfs_close(kpipefd[1]);
            return -EFAULT;
        }
    }
    return res;
}

// A pipe has no position, so seeking one or positioned I/O on one is ESPIPE.
static int fd_is_pipe(int fd)
{
    struct process *p = process_current();
    if (!p || fd < 0 || fd >= VFS_MAX_FDS) {
        return 0;
    }

    unsigned long flags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *file = p->fd_table[fd];
    int pipe = file && pipe_is_pipe(file->node);
    spin_unlock_irqrestore(&p->fd_lock, flags);
    return pipe;
}

static int fd_is_open(int fd)
{
    struct process *p = process_current();
    if (!p || fd < 0 || fd >= VFS_MAX_FDS) {
        return 0;
    }

    unsigned long flags = spin_lock_irqsave(&p->fd_lock);
    int open = p->fd_table[fd] != NULL;
    spin_unlock_irqrestore(&p->fd_lock, flags);
    return open;
}

static int64_t lseek_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    off_t offset = (off_t)tf->x[1];
    int whence = (int)tf->x[2];
    if (fd_is_pipe(fd)) {
        return -ESPIPE;
    }
    return vfs_lseek(fd, offset, whence);
}

static int64_t fcntl_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    int cmd = (int)tf->x[1];
    int arg = (int)tf->x[2];

    if (fd < 0 || fd >= VFS_MAX_FDS) {
        return -EBADF;
    }

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    unsigned long fdflags = spin_lock_irqsave(&proc->fd_lock);
    struct vfs_file *f = proc->fd_table[fd];
    if (!f) {
        spin_unlock_irqrestore(&proc->fd_lock, fdflags);
        return -EBADF;
    }

    int ret = 0;
    switch (cmd) {
        case F_GETFD:
            ret = proc->fd_flags[fd];
            break;
        case F_SETFD:
            proc->fd_flags[fd] = arg & FD_CLOEXEC;
            break;
        case F_GETFL:
            ret = f->flags;
            break;
        case F_SETFL:
            f->flags = (f->flags & O_ACCMODE) | (arg & ~O_ACCMODE);
            break;
        default:
            ret = -EINVAL;
            break;
    }
    spin_unlock_irqrestore(&proc->fd_lock, fdflags);

    return ret;
}

static int64_t chdir_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)(tf->x[0]);
    if (!syscall_validate_user_buffer(path, 1, 0)) {
        return -EFAULT;
    }

    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }

    int res = vfs_chdir(kpath);
    heap_free(kpath);
    return res;
}

static int64_t stat_handler(struct exception_trap_frame *tf)
{
    const char *upath = (const char *)tf->x[0];
    struct stat *ubuf = (struct stat *)tf->x[1];

    if (!syscall_validate_user_buffer(upath, 1, 0)
        || !syscall_validate_user_buffer(ubuf, sizeof(struct stat), 1)) {
        return -EFAULT;
    }

    char *kpath;
    int err = copy_path_from_user(upath, &kpath);
    if (err != 0) {
        return err;
    }

    struct stat kbuf;
    int res = vfs_stat(kpath, &kbuf);
    heap_free(kpath);

    if (res == 0) {
        if (copy_result_out(ubuf, &kbuf, sizeof(struct stat)) != 0) {
            return -EFAULT;
        }
    }
    return res;
}

static int64_t sync_handler(struct exception_trap_frame *tf)
{
    (void)tf;
    pagecache_sync();
    block_cache_sync();
    return 0;
}

static int64_t mkdir_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)tf->x[0];
    if (!syscall_validate_user_buffer(path, 1, 0)) {
        return -EFAULT;
    }
    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }
    int res = vfs_mkdir(kpath);
    heap_free(kpath);
    return res;
}

static int64_t rmdir_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)tf->x[0];
    if (!syscall_validate_user_buffer(path, 1, 0)) {
        return -EFAULT;
    }
    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }
    int res = vfs_rmdir(kpath);
    heap_free(kpath);
    return res;
}

static int64_t unlink_handler(struct exception_trap_frame *tf)
{
    const char *path = (const char *)tf->x[0];
    if (!syscall_validate_user_buffer(path, 1, 0)) {
        return -EFAULT;
    }
    char *kpath;
    int err = copy_path_from_user(path, &kpath);
    if (err != 0) {
        return err;
    }
    int res = vfs_unlink(kpath);
    heap_free(kpath);
    return res;
}

static int64_t rename_handler(struct exception_trap_frame *tf)
{
    const char *oldpath = (const char *)tf->x[0];
    const char *newpath = (const char *)tf->x[1];
    if (!syscall_validate_user_buffer(oldpath, 1, 0)
        || !syscall_validate_user_buffer(newpath, 1, 0)) {
        return -EFAULT;
    }
    char *koldpath;
    int err = copy_path_from_user(oldpath, &koldpath);
    if (err != 0) {
        return err;
    }

    char *knewpath;
    err = copy_path_from_user(newpath, &knewpath);
    if (err != 0) {
        heap_free(koldpath);
        return err;
    }
    int res = vfs_rename(koldpath, knewpath);
    heap_free(koldpath);
    heap_free(knewpath);
    return res;
}

static int64_t fsync_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    return vfs_fsync(fd);
}

static int64_t fstat_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    struct stat *ubuf = (struct stat *)tf->x[1];

    if (!syscall_validate_user_buffer(ubuf, sizeof(struct stat), 1)) { // writable
        return -EFAULT;
    }

    struct stat kbuf;
    int res = vfs_fstat(fd, &kbuf);
    if (res == 0) {
        if (copy_to_user(ubuf, &kbuf, sizeof(struct stat)) != 0) {
            return -ENOMEM;
        }
    }
    return res;
}

static int64_t truncate_handler(struct exception_trap_frame *tf)
{
    const char *upath = (const char *)tf->x[0];
    vfs_off_t length = (vfs_off_t)tf->x[1];

    char *kpath = NULL;
    int err = copy_path_from_user(upath, &kpath);
    if (err != 0) {
        return err;
    }

    int res = vfs_truncate(kpath, length);
    heap_free(kpath);
    return res;
}

static int64_t ftruncate_handler(struct exception_trap_frame *tf)
{
    int fd = (int)tf->x[0];
    vfs_off_t length = (vfs_off_t)tf->x[1];
    return vfs_ftruncate(fd, length);
}

static int64_t write_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    const char *buf = (const char *)(tf->x[1]);
    size_t len = (size_t)(tf->x[2]);

    // Through the VFS, not short-circuited: the fd still has to be checked.
    if (len == 0) {
        return vfs_write(fd, "", 0);
    }

    void *kbuf;
    int err = copy_buf_from_user(buf, len, &kbuf);
    if (err != 0) {
        return err;
    }

    int bytes = vfs_write(fd, kbuf, len);
    bounce_free(kbuf, len);
    return bytes;
}

static int64_t pwrite_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    const char *buf = (const char *)(tf->x[1]);
    size_t len = (size_t)(tf->x[2]);
    vfs_off_t offset = (vfs_off_t)(tf->x[3]);

    if (fd_is_pipe(fd)) {
        return -ESPIPE;
    }
    if (len == 0) {
        return vfs_pwrite(fd, "", 0, offset);
    }

    void *kbuf;
    int err = copy_buf_from_user(buf, len, &kbuf);
    if (err != 0) {
        return err;
    }

    int bytes = vfs_pwrite(fd, kbuf, len, offset);
    bounce_free(kbuf, len);
    return bytes;
}

static int64_t read_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    void *buf = (void *)(tf->x[1]);
    size_t len = (size_t)(tf->x[2]);

    if (len == 0) {
        char none;
        return vfs_read(fd, &none, 0);
    }

    void *kbuf;
    int err = alloc_user_out_buf(buf, len, &kbuf);
    if (err != 0) {
        return err;
    }

    int bytes = vfs_read(fd, kbuf, len);
    if (bytes > 0) {
        if (copy_to_user(buf, kbuf, (size_t)bytes) != 0) {
            bytes = -EFAULT;
        }
    }
    bounce_free(kbuf, len);
    return bytes;
}

static int64_t pread_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    void *buf = (void *)(tf->x[1]);
    size_t len = (size_t)(tf->x[2]);
    vfs_off_t offset = (vfs_off_t)(tf->x[3]);

    if (fd_is_pipe(fd)) {
        return -ESPIPE;
    }
    if (len == 0) {
        char none;
        return vfs_pread(fd, &none, 0, offset);
    }

    void *kbuf;
    int err = alloc_user_out_buf(buf, len, &kbuf);
    if (err != 0) {
        return err;
    }

    int bytes = vfs_pread(fd, kbuf, len, offset);
    if (bytes > 0) {
        if (copy_to_user(buf, kbuf, (size_t)bytes) != 0) {
            bytes = -EFAULT;
        }
    }
    bounce_free(kbuf, len);
    return bytes;
}

static int64_t getdents_handler(struct exception_trap_frame *tf)
{
    int fd = (int)(tf->x[0]);
    void *buf = (void *)(tf->x[1]);
    size_t count = (size_t)(tf->x[2]);

    if (count == 0) {
        return fd_is_open(fd) ? 0 : -EBADF;
    }

    void *kbuf;
    int err = alloc_user_out_buf(buf, count, &kbuf);
    if (err != 0) {
        return err;
    }

    // Filesystems write d_name only to its NUL; the rest of each dirent would be recycled heap.
    memset(kbuf, 0, count);

    int res = vfs_readdir(fd, kbuf, count);
    if (res > 0) {
        size_t copy_size = (size_t)res * sizeof(struct dirent);
        if (copy_to_user(buf, kbuf, copy_size) != 0) {
            res = -EFAULT;
        }
    }
    bounce_free(kbuf, count);
    return res;
}

static int64_t getcwd_handler(struct exception_trap_frame *tf)
{
    char *buf = (char *)tf->x[0];
    size_t size = (size_t)tf->x[1];

    if (!buf) {
        return -EFAULT;
    }
    if (size == 0) {
        return -EINVAL;
    }

    char *kbuf = heap_malloc(VFS_MAX_PATH_LEN);
    if (!kbuf) {
        return -ENOMEM;
    }

    int res = vfs_getcwd(kbuf, VFS_MAX_PATH_LEN);
    if (res == 0) {
        size_t len = strlen(kbuf) + 1;
        if (len > size) {
            res = -ERANGE;
        } else {
            int err = copy_buf_to_user(buf, kbuf, len);
            if (err != 0) {
                res = err;
            }
        }
    }

    heap_free(kbuf);
    return res;
}

static int64_t mmap_handler(struct exception_trap_frame *tf)
{
    size_t length = (size_t)tf->x[1];
    int prot = (int)tf->x[2];
    int flags = (int)tf->x[3];
    int fd = (int)tf->x[4];

    if (length == 0 || length > SYSCALL_MAX_MMAP_SIZE) {
        return -EINVAL;
    }

    struct task *curr = sched_current_task();
    struct process *proc = process_slot(curr->pid);
    if (!proc) {
        return -ESRCH;
    }

    // Every mapping has something behind it: anonymous, or a vnode that can supply pages.
    int anonymous = (flags & MAP_ANONYMOUS) != 0;
    if (anonymous ? (fd != -1) : (fd < 0 || fd >= VFS_MAX_FDS)) {
        return -EBADF;
    }

    // A reference, so a concurrent close cannot free the file during its own mmap.
    struct vfs_file *file = NULL;
    if (!anonymous) {
        unsigned long fdflags = spin_lock_irqsave(&proc->fd_lock);
        file = proc->fd_table[fd];
        if (file) {
            atomic_inc(&file->refcount);
        }
        spin_unlock_irqrestore(&proc->fd_lock, fdflags);

        if (!file) {
            return -EBADF;
        }
        if (!file->node || !file->node->ops || !file->node->ops->mmap) {
            vfs_file_put(file);
            return -ENODEV;
        }
    }

    size_t pages_needed = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    uintptr_t new_region = process_va_alloc(&proc->va, pages_needed);
    if (new_region == 0) {
        vfs_file_put(file);
        return -ENOMEM;
    }

    int fail_err = -ENOMEM;

    if (!anonymous) {
        int mres = file->node->ops->mmap(file, new_region, length, prot, flags);
        vfs_file_put(file);
        if (mres < 0) {
            fail_err = mres;
            goto mmap_fail;
        }
    }

    if (anonymous) {
        unsigned long mmu_flags = MMU_PTE_VALID | MMU_PTE_PAGE | MMU_PTE_AF | MMU_PTE_SH_INNER
                                  | MMU_ATTR_NORMAL | MMU_AP_USER | MMU_PXN | MMU_UXN | MMU_PTE_NG;
        if (!(prot & PROT_WRITE)) {
            mmu_flags |= MMU_AP_RO;
        }

        for (size_t i = 0; i < pages_needed; i++) {
            void *kaddr = pmm_alloc_page();
            if (!kaddr) {
                goto mmap_fail;
            }
            if (mmu_user_map_page(proc->user_pgd, new_region + i * PAGE_SIZE, V2P((uintptr_t)kaddr),
                                  mmu_flags)
                != 0) {
                pmm_free_page(kaddr);
                goto mmap_fail;
            }
        }
    }
    return (int64_t)new_region;

mmap_fail:
    // Unmapped and the region released, so a failed mmap leaks neither pages nor address space.
    for (size_t j = 0; j < pages_needed; j++) {
        (void)mmu_user_unmap_page(proc->user_pgd, new_region + j * PAGE_SIZE);
    }
    process_va_free(&proc->va, new_region);
    return fail_err;
}

static const struct syscall_desc syscall_table[SYS_MAX + 1] = {
    [SYS_OPEN] = {open_handler, "open", 2, 1},
    [SYS_WRITE] = {write_handler, "write", 3, 0},
    [SYS_EXIT] = {exit_handler, "exit", 1, 0},
    [SYS_GETPID] = {getpid_handler, "getpid", 0, 0},
    [SYS_YIELD] = {yield_handler, "yield", 0, 0},
    [SYS_READ] = {read_handler, "read", 3, 0},
    [SYS_CLOSE] = {close_handler, "close", 1, 0},
    [SYS_EXEC] = {exec_handler, "exec", 3, 1},
    [SYS_FORK] = {fork_handler, "fork", 0, 0},
    [SYS_WAITPID] = {waitpid_handler, "waitpid", 3, 0},
    [SYS_PIPE] = {pipe_handler, "pipe", 1, 0},
    [SYS_DUP2] = {dup2_handler, "dup2", 2, 0},
    [SYS_SIGRETURN] = {sigreturn_handler, "sigreturn", 0, 0},
    [SYS_KILL] = {kill_handler, "kill", 2, 0},
    [SYS_GETDENTS] = {getdents_handler, "getdents", 3, 0},
    [SYS_CHDIR] = {chdir_handler, "chdir", 1, 1},
    [SYS_GETCWD] = {getcwd_handler, "getcwd", 2, 0},
    [SYS_MMAP] = {mmap_handler, "mmap", 6, 0},
    [SYS_SIGACTION] = {sigaction_handler, "sigaction", 3, 0},
    [SYS_SIGPROCMASK] = {sigprocmask_handler, "sigprocmask", 3, 0},
    [SYS_SIGPENDING] = {sigpending_handler, "sigpending", 1, 0},
    [SYS_SIGSUSPEND] = {sigsuspend_handler, "sigsuspend", 1, 0},
    [SYS_STAT] = {stat_handler, "stat", 2, 1},
    [SYS_LSEEK] = {lseek_handler, "lseek", 3, 0},
    [SYS_SYNC] = {sync_handler, "sync", 0, 0},
    [SYS_MKDIR] = {mkdir_handler, "mkdir", 2, 1},
    [SYS_RMDIR] = {rmdir_handler, "rmdir", 1, 1},
    [SYS_UNLINK] = {unlink_handler, "unlink", 1, 1},
    [SYS_RENAME] = {rename_handler, "rename", 2, 2},
    [SYS_FSYNC] = {fsync_handler, "fsync", 1, 0},
    [SYS_FCNTL] = {fcntl_handler, "fcntl", 3, 0},
    [SYS_PREAD] = {pread_handler, "pread", 4, 0},
    [SYS_PWRITE] = {pwrite_handler, "pwrite", 4, 0},
    [SYS_GETPPID] = {getppid_handler, "getppid", 0, 0},
    [SYS_SETPGID] = {setpgid_handler, "setpgid", 2, 0},
    [SYS_GETPGID] = {getpgid_handler, "getpgid", 1, 0},
    [SYS_TCSETPGRP] = {tcsetpgrp_handler, "tcsetpgrp", 2, 0},
    [SYS_TCGETPGRP] = {tcgetpgrp_handler, "tcgetpgrp", 1, 0},
    [SYS_SETSID] = {setsid_handler, "setsid", 0, 0},
    [SYS_GETSID] = {getsid_handler, "getsid", 1, 0},
    [SYS_GETTIMEOFDAY] = {gettimeofday_handler, "gettimeofday", 2, 0},
    [SYS_CLOCK_GETTIME] = {clock_gettime_handler, "clock_gettime", 2, 0},
    [SYS_NANOSLEEP] = {nanosleep_handler, "nanosleep", 2, 0},
    [SYS_FSTAT] = {fstat_handler, "fstat", 2, 0},
    [SYS_TRUNCATE] = {truncate_handler, "truncate", 2, 1},
    [SYS_FTRUNCATE] = {ftruncate_handler, "ftruncate", 2, 0},
    [SYS_SIGALTSTACK] = {sigaltstack_handler, "sigaltstack", 2, 0},
};

// Logged once per boot: a program looping on a bad number would otherwise hold the console.
static int64_t unknown_syscall(uint64_t nr)
{
    static int warned;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED)) {
        pr_warn("syscall: unknown syscall: %lu (further ones are not logged)\n", nr);
    }
    return -ENOSYS;
}

const struct syscall_desc *syscall_lookup(uint64_t nr)
{
    return nr <= SYS_MAX && syscall_table[nr].handler ? &syscall_table[nr] : NULL;
}

void syscall_handle(struct exception_trap_frame *tf)
{
    uint64_t syscall_nr = tf->x[8];
    struct task *curr = sched_current_task();

    // A syscall always runs with a live slot; refused rather than faulting at EL1 if not.
    struct process *p = process_slot(curr->pid);
    if (!p) {
        tf->x[0] = (uint64_t)-ESRCH;
        return;
    }

    curr->in_syscall = 1;
    curr->syscall_arg0 = tf->x[0];

    // Read once, so a call that changes the setting is recorded whole or not at all.
    int traced = __atomic_load_n(&p->trace_syscalls, __ATOMIC_RELAXED);
    if (traced) {
        syscall_trace_enter(p->pid, syscall_nr, tf->x);
    }

    const struct syscall_desc *desc = syscall_lookup(syscall_nr);
    int64_t ret = desc ? desc->handler(tf) : unknown_syscall(syscall_nr);
    if (ret != SYSCALL_RETAIN_FRAME) {
        tf->x[0] = (uint64_t)ret;
    } else {
        // x0 is the installed frame's, not a result the restart check may read.
        curr->in_syscall = 0;
        ret = 0;
    }

    if (traced) {
        syscall_trace_exit(p->pid, syscall_nr, ret);
    }
}
