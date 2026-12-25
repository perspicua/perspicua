/*
 * process.c - Process management and lifecycle. Lock order: process_table_lock, then fd_lock.
 */

#include "sched/process.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"
#include "uapi/wait.h"

#include "arch/exception.h"
#include "arch/irq.h"
#include "arch/uaccess.h"

#include "core/elf.h"
#include "core/timer.h"
#include "core/tty.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/asid.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "panic.h"
#include "sched/sched.h"

spinlock_t process_table_lock = SPINLOCK_INIT;
struct process *process_table[PROCESS_TABLE_SIZE];
unsigned long process_forks;

static struct process *all_processes;
// Where the search for a free pid goes on from; 1 is init's and never handed out.
#define PID_FIRST 2
static uint32_t next_pid = PID_FIRST;

// Performs ERET to EL0 using the trap frame on the kernel stack
extern void ret_to_user(void);

static void va_init(struct va_allocator *va)
{
    va->count = 0;
    for (size_t i = 0; i < USER_VA_MAX_REGIONS; i++) {
        va->regions[i].base = 0;
        va->regions[i].pages = 0;
    }
}

static void open_std_fds(uint32_t pid)
{
    vfs_open_pid("/dev/console", O_RDONLY, pid);
    vfs_open_pid("/dev/console", O_WRONLY, pid);
    vfs_open_pid("/dev/console", O_WRONLY, pid);
}

// Names a process after the file it runs, truncating rather than overflowing.
static void process_set_name(struct process *p, const char *path)
{
    const char *last_slash = strrchr(path, '/');
    const char *filename = last_slash ? last_slash + 1 : path;

    strncpy(p->name, filename, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = '\0';
}

// Every signal at its default disposition, as a process with no history has.
static void process_init_signals(struct process *p)
{
    memset(p->signal_handlers, 0, sizeof(p->signal_handlers));
    for (int i = 0; i < NSIG; i++) {
        p->signal_handlers[i].sa_handler = SIG_DFL;
    }
}

// Under the parent's fd_lock, so a concurrent close cannot free a file before it is referenced.
static void process_clone_fds(struct process *child, struct process *parent)
{
    unsigned long fdflags = spin_lock_irqsave(&parent->fd_lock);
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (parent->fd_table[i]) {
            child->fd_table[i] = parent->fd_table[i];
            child->fd_flags[i] = parent->fd_flags[i];
            atomic_inc(&child->fd_table[i]->refcount);
        }
    }
    spin_unlock_irqrestore(&parent->fd_lock, fdflags);
}

// Publishes a built task as the process's thread and makes it runnable.
static void process_start_task(struct process *p, struct task *t)
{
    p->main_task = sched_task_get(t);
    sched_enqueue(t);
}

// Each file is put outside fd_lock: the last reference may sleep in release.
static void close_all_fds(struct process *p)
{
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
        struct vfs_file *f = p->fd_table[i];
        p->fd_table[i] = NULL;
        spin_unlock_irqrestore(&p->fd_lock, fdflags);

        vfs_file_put(f);
    }
}

// ret_to_user pops the frame at the stack top: a built frame and a forked copy land at one address.
static struct exception_trap_frame *kstack_trap_frame(uintptr_t kstack_base)
{
    uintptr_t top = kstack_top((const void *)kstack_base);
    return (struct exception_trap_frame *)((top - sizeof(struct exception_trap_frame)) & ~15UL);
}

static struct exception_trap_frame *build_trap_frame(uintptr_t kstack_base, uint64_t entry_pc,
                                                     uintptr_t user_sp_top)
{
    struct exception_trap_frame *tf = kstack_trap_frame(kstack_base);

    memset(tf, 0, sizeof(*tf));
    tf->elr_el1 = entry_pc;
    tf->spsr_el1 = SPSR_EL0_USER;
    tf->sp_el0 = user_sp_top & ~15UL;

    return tf;
}

static uintptr_t setup_user_stack(struct va_allocator *va, unsigned long *pgd, size_t pages)
{
    uintptr_t vbase = process_va_alloc(va, pages);
    if (!vbase) {
        return 0;
    }

    for (size_t i = 0; i < pages; i++) {
        void *page = pmm_alloc_page();
        if (!page) {
            process_va_free(va, vbase);
            return 0;
        }
        if (mmu_user_map_page(pgd, vbase + i * PAGE_SIZE, V2P(page), MMU_PAGE_USER_DATA) != 0) {
            pmm_free_page(page);
            process_va_free(va, vbase);
            return 0;
        }
    }
    return vbase;
}

// Page by page through the target pgd: the new stack's pages are not physically contiguous.
static void stack_copy_in(unsigned long *pgd, uintptr_t user_dst, const void *src, size_t len)
{
    const uint8_t *s = (const uint8_t *)src;

    while (len > 0) {
        unsigned long paddr;
        if (!mmu_user_query(pgd, user_dst & ~0xFFFUL, &paddr, NULL)) {
            return;
        }

        size_t page_off = (size_t)(user_dst & 0xFFFUL);
        size_t chunk = PAGE_SIZE - page_off;
        if (chunk > len) {
            chunk = len;
        }

        memcpy((void *)(P2V(paddr) + page_off), s, chunk);
        user_dst += chunk;
        s += chunk;
        len -= chunk;
    }
}

void process_flush_icache_range(void *start, size_t size)
{
    unsigned long addr = (unsigned long)start & ~63UL;
    unsigned long end = ((unsigned long)start + size + 63UL) & ~63UL;

    for (unsigned long a = addr; a < end; a += 64) {
        asm volatile("dc cvau, %0" : : "r"(a) : "memory");
    }
    asm volatile("dsb ish" : : : "memory");

    unsigned long ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    // IC IVAU through this alias reaches the user alias only on a PIPT instruction cache.
    if (((ctr >> 14) & 3) == 3) {
        for (unsigned long a = addr; a < end; a += 64) {
            asm volatile("ic ivau, %0" : : "r"(a) : "memory");
        }
    } else {
        asm volatile("ic ialluis" : : : "memory");
    }
    asm volatile("dsb ish" : : : "memory");
    asm volatile("isb");
}

uintptr_t process_va_alloc(struct va_allocator *va, size_t pages)
{
    if (pages == 0 || va->count >= USER_VA_MAX_REGIONS) {
        return 0;
    }

    size_t size = pages * PAGE_SIZE;
    if (size / PAGE_SIZE != pages) {
        return 0;
    }

    // The lowest gap that fits, so a released region's range is reused, a failed mmap's included.
    uintptr_t candidate = USER_VA_BASE;
    size_t slot = va->count;

    for (size_t i = 0; i < va->count; i++) {
        uintptr_t region_base = va->regions[i].base;

        if (candidate + size <= region_base) {
            slot = i;
            break;
        }

        uintptr_t region_end = region_base + va->regions[i].pages * PAGE_SIZE;
        if (region_end > candidate) {
            candidate = region_end;
        }
    }

    if (candidate + size < candidate || candidate + size > USER_VA_LIMIT) {
        return 0;
    }

    for (size_t j = va->count; j > slot; j--) {
        va->regions[j] = va->regions[j - 1];
    }
    va->regions[slot].base = candidate;
    va->regions[slot].pages = pages;
    va->count++;

    return candidate;
}

void process_va_free(struct va_allocator *va, uintptr_t base)
{
    for (size_t i = 0; i < va->count; i++) {
        if (va->regions[i].base != base) {
            continue;
        }
        for (size_t j = i; j + 1 < va->count; j++) {
            va->regions[j] = va->regions[j + 1];
        }
        va->count--;
        return;
    }
}

int process_current_pid(void)
{
    struct task *t = sched_current_task();
    return t ? (int)t->pid : -ESRCH;
}

struct process *process_current(void)
{
    struct task *t = sched_current_task();
    if (!t) {
        return NULL;
    }
    return t->process ? t->process : process_find(t->pid);
}

unsigned long process_get_ttbr0(uint32_t pid)
{
    unsigned long flags = spin_lock_irqsave(&process_table_lock);

    struct process *p = process_find(pid);
    if (!p || p->state == PROCESS_STATE_DEAD) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return mmu_kernel_ttbr0();
    }

    unsigned long ttbr0 = p->ttbr0;
    spin_unlock_irqrestore(&process_table_lock, flags);
    return ttbr0;
}

// Initialised but unpublished: no other core can reach it until it is stored in the table.
static struct process *process_alloc_pcb(void)
{
    struct process *p = heap_malloc(sizeof(struct process));
    if (!p) {
        return NULL;
    }

    memset(p, 0, sizeof(*p));
    atomic_set(&p->refs, 1);
    p->has_execed = 0;
    p->state = PROCESS_STATE_RUNNING;
    p->fd_lock = (spinlock_t)SPINLOCK_INIT;
    p->start_ticks = timer_ticks();
    return p;
}

struct process *process_get(struct process *p)
{
    atomic_inc(&p->refs);
    return p;
}

void process_put(struct process *p)
{
    if (!p || !atomic_dec_and_test(&p->refs)) {
        return;
    }

    if (p->main_task) {
        PANIC("proc: last reference to a process with a live task dropped");
    }

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (process_find(p->pid) == p) {
        PANIC("proc: last reference to a process still in the table dropped");
    }
    struct process **link = &all_processes;
    while (*link && *link != p) {
        link = &(*link)->all_next;
    }
    if (*link) {
        *link = p->all_next;
    }
    spin_unlock_irqrestore(&process_table_lock, flags);

    heap_free(p);
}

// Caller holds process_table_lock, and the slot is free. The caller's reference becomes the table's.
static void process_publish_locked(struct process *p, uint32_t pid)
{
    p->pid = pid;
    p->pgid = pid;
    p->sid = pid;
    process_table[pid % PROCESS_TABLE_SIZE] = p;
    p->all_next = all_processes;
    all_processes = p;
}

// Takes the table's reference with it: process_put once the lock is dropped.
static void process_unpublish_locked(struct process *p)
{
    process_table[p->pid % PROCESS_TABLE_SIZE] = NULL;
}

static void process_release_slot(uint32_t pid)
{
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_find(pid);
    if (p) {
        process_unpublish_locked(p);
    }
    spin_unlock_irqrestore(&process_table_lock, flags);

    process_put(p);
}

int process_next_pid_locked(uint32_t from)
{
    int best = -1;
    for (int i = 0; i < PROCESS_TABLE_SIZE; i++) {
        struct process *p = process_table[i];
        if (p && p->pid >= from && (best < 0 || (int)p->pid < best)) {
            best = (int)p->pid;
        }
    }
    return best;
}

void process_init(void)
{
    for (size_t i = 0; i < PROCESS_TABLE_SIZE; i++) {
        process_table[i] = NULL;
    }

    // Slot 0 is the kernel itself: always present, never reaped.
    struct process *kernel = process_alloc_pcb();
    if (!kernel) {
        PANIC("proc: cannot allocate the kernel PCB");
    }
    strcpy(kernel->name, "kernel");
    process_publish_locked(kernel, 0);

    pr_info("proc: initialized (%zu slots, %zu bytes per process)\n", (size_t)PROCESS_TABLE_SIZE,
            sizeof(struct process));
}

int process_create_from_file(const char *path, uint32_t pid)
{
    if (pid >= PROCESS_PID_MAX) {
        return -EINVAL;
    }

    // Allocated before the lock: heap_malloc must not run with interrupts off.
    struct process *p = process_alloc_pcb();
    if (!p) {
        return -ENOMEM;
    }

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (process_table[pid % PROCESS_TABLE_SIZE]) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        heap_free(p);
        return -EEXIST;
    }
    process_publish_locked(p, pid);
    spin_unlock_irqrestore(&process_table_lock, flags);

    va_init(&p->va);

    unsigned long *user_pgd = mmu_create_user_pgd();
    if (!user_pgd) {
        process_release_slot(pid);
        return -ENOMEM;
    }

    uint64_t entry_point;
    if (elf_load(path, user_pgd, &entry_point) != 0) {
        mmu_destroy_user_pgd(user_pgd);
        process_release_slot(pid);
        return -ENOEXEC;
    }

    uintptr_t vaddr_stack = setup_user_stack(&p->va, user_pgd, PROCESS_USER_STACK_PAGES);
    void *kstack = kstack_alloc();

    if (!vaddr_stack || !kstack) {
        mmu_destroy_user_pgd(user_pgd);
        kstack_free(kstack);
        process_release_slot(pid);
        return -ENOMEM;
    }

    p->parent_pid = 0;
    p->user_pgd = user_pgd;
    p->asid = 0;
    p->asid_generation = 0;
    p->ttbr0 = V2P(user_pgd);
    p->vaddr_code = (uintptr_t)entry_point;
    p->vaddr_user_stack = vaddr_stack;
    p->vaddr_kernel_stack = (uintptr_t)kstack;
    p->paddr_kernel_stack = V2P(kstack);

    process_set_name(p, path);

    uintptr_t user_sp_top = vaddr_stack + PROCESS_USER_STACK_PAGES * PAGE_SIZE;
    struct exception_trap_frame *tf = build_trap_frame((uintptr_t)kstack, entry_point, user_sp_top);

    int err;
    p->cwd = vfs_resolve_path("/", NULL, &err);
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        p->fd_table[i] = NULL;
        p->fd_flags[i] = 0;
    }
    open_std_fds(pid);

    process_init_signals(p);

    struct task *t = sched_create_user_task((unsigned long)tf, (unsigned long)ret_to_user,
                                            p->vaddr_kernel_stack, p);
    if (!t) {
        close_all_fds(p);
        if (p->cwd) {
            vfs_vnode_put(p->cwd);
        }
        kstack_free(kstack);
        mmu_destroy_user_pgd(user_pgd);
        process_release_slot(pid);
        return -ENOMEM;
    }

    process_start_task(p, t);

    pr_info("proc: loaded '%s' (PID %u)\n", path, pid);
    return 0;
}

// Limits on a single exec vector: entries, and bytes per entry.
#define EXEC_MAX_VECTOR 128
#define EXEC_MAX_ARG    1024

static void free_vector(char **vec, int count)
{
    for (int i = 0; i < count; i++) {
        heap_free(vec[i]);
    }
}

// Up to the first NULL, which out[] keeps and *out_count excludes; past the limits is -E2BIG.
static int copy_user_vector(char *const user_vec[], char **out, int *out_count)
{
    int count = 0;
    *out_count = 0;
    out[0] = NULL;

    if (!user_vec) {
        return 0;
    }

    for (;;) {
        char *uentry;
        if (copy_from_user(&uentry, &user_vec[count], sizeof(char *)) != 0) {
            return -EFAULT;
        }
        if (!uentry) {
            break;
        }
        // The last slot of out[] is the terminator's.
        if (count == EXEC_MAX_VECTOR - 1) {
            return -E2BIG;
        }

        char *kentry = heap_malloc(EXEC_MAX_ARG);
        if (!kentry) {
            return -ENOMEM;
        }

        long len = strncpy_from_user(kentry, uentry, EXEC_MAX_ARG);
        if (len < 0) {
            heap_free(kentry);
            return len == -ENAMETOOLONG ? -E2BIG : (int)len;
        }

        out[count++] = kentry;
        *out_count = count;
    }

    out[count] = NULL;
    return 0;
}

int process_exec(const char *path, char *const argv[], char *const envp[])
{
    int pid = process_current_pid();
    if (pid < 0) {
        return pid;
    }

    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    // Copied before the old image goes; a bad or overlong string fails exec, never truncates.
    char *kargv[EXEC_MAX_VECTOR];
    char *kenvp[EXEC_MAX_VECTOR];
    int argc = 0;
    int envc = 0;

    int copy_err = copy_user_vector(argv, kargv, &argc);
    if (copy_err != 0) {
        free_vector(kargv, argc);
        return copy_err;
    }

    copy_err = copy_user_vector(envp, kenvp, &envc);
    if (copy_err != 0) {
        free_vector(kargv, argc);
        free_vector(kenvp, envc);
        return copy_err;
    }

    // Sized now, while exec can still fail: the vectors may take half the new stack.
    size_t need = (size_t)(argc + envc + 2) * sizeof(uintptr_t) + 32;
    for (int i = 0; i < argc; i++) {
        need += strlen(kargv[i]) + 1 + 7;
    }
    for (int i = 0; i < envc; i++) {
        need += strlen(kenvp[i]) + 1 + 7;
    }
    if (need > PROCESS_USER_STACK_PAGES * PAGE_SIZE / 2) {
        free_vector(kargv, argc);
        free_vector(kenvp, envc);
        return -E2BIG;
    }

    unsigned long *new_pgd = mmu_create_user_pgd();
    if (!new_pgd) {
        free_vector(kargv, argc);
        free_vector(kenvp, envc);
        return -ENOMEM;
    }

    uint64_t entry_point;
    int load_err = elf_load(path, new_pgd, &entry_point);
    if (load_err != 0) {
        mmu_destroy_user_pgd(new_pgd);
        free_vector(kargv, argc);
        free_vector(kenvp, envc);
        return load_err;
    }

    struct va_allocator new_va;
    va_init(&new_va);
    uintptr_t new_stack_base = setup_user_stack(&new_va, new_pgd, PROCESS_USER_STACK_PAGES);
    if (!new_stack_base) {
        mmu_destroy_user_pgd(new_pgd);
        free_vector(kargv, argc);
        free_vector(kenvp, envc);
        return -ENOMEM;
    }

    // Past the last failure point: a failed exec changes nothing. Only FD_CLOEXEC fds close.
    int fds_to_close[VFS_MAX_FDS];
    int close_count = 0;

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (p->fd_table[i] && (p->fd_flags[i] & FD_CLOEXEC)) {
            fds_to_close[close_count++] = i;
        }
    }
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    for (int i = 0; i < close_count; i++) {
        vfs_close(fds_to_close[i]);
    }

    uintptr_t user_sp = new_stack_base + PROCESS_USER_STACK_PAGES * PAGE_SIZE;
    uintptr_t karg_user_vaddrs[EXEC_MAX_VECTOR];

    for (int i = 0; i < argc; i++) {
        size_t len = strlen(kargv[i]) + 1;
        user_sp = (user_sp - len) & ~7UL;
        stack_copy_in(new_pgd, user_sp, kargv[i], len);
        karg_user_vaddrs[i] = user_sp;
    }

    user_sp = (user_sp - (argc + 1) * sizeof(uintptr_t)) & ~15UL;
    uintptr_t argv_ptr = user_sp;

    for (int i = 0; i < argc; i++) {
        unsigned long paddr;
        if (mmu_user_query(new_pgd, (user_sp + i * 8) & ~0xFFFUL, &paddr, NULL)) {
            *(uintptr_t *)(P2V(paddr) + ((user_sp + i * 8) & 0xFFF)) = karg_user_vaddrs[i];
        }
    }
    unsigned long paddr_null;
    if (mmu_user_query(new_pgd, (user_sp + argc * 8) & ~0xFFFUL, &paddr_null, NULL)) {
        *(uintptr_t *)(P2V(paddr_null) + ((user_sp + argc * 8) & 0xFFF)) = 0;
    }

    free_vector(kargv, argc);

    uintptr_t kenv_user_vaddrs[EXEC_MAX_VECTOR];

    for (int i = 0; i < envc; i++) {
        size_t len = strlen(kenvp[i]) + 1;
        user_sp = (user_sp - len) & ~7UL;
        stack_copy_in(new_pgd, user_sp, kenvp[i], len);
        kenv_user_vaddrs[i] = user_sp;
    }

    user_sp = (user_sp - (envc + 1) * sizeof(uintptr_t)) & ~15UL;
    uintptr_t envp_ptr = user_sp;

    for (int i = 0; i < envc; i++) {
        unsigned long paddr;
        if (mmu_user_query(new_pgd, (user_sp + i * 8) & ~0xFFFUL, &paddr, NULL)) {
            *(uintptr_t *)(P2V(paddr) + ((user_sp + i * 8) & 0xFFF)) = kenv_user_vaddrs[i];
        }
    }
    unsigned long paddr_envp_null;
    if (mmu_user_query(new_pgd, (user_sp + envc * 8) & ~0xFFFUL, &paddr_envp_null, NULL)) {
        *(uintptr_t *)(P2V(paddr_envp_null) + ((user_sp + envc * 8) & 0xFFF)) = 0;
    }

    free_vector(kenvp, envc);

    for (int i = 0; i < NSIG; i++) {
        if (p->signal_handlers[i].sa_handler != SIG_IGN) {
            memset(&p->signal_handlers[i], 0, sizeof(struct sigaction));
            p->signal_handlers[i].sa_handler = SIG_DFL;
        }
    }
    // POSIX keeps the pending set across exec, so a SIGKILL sent during exec still lands.

    // The new image does not own the old one's alt stack address.
    memset(&p->sigaltstack, 0, sizeof(p->sigaltstack));

    unsigned long *old_pgd = p->user_pgd;
    p->user_pgd = new_pgd;
    p->vaddr_code = (uintptr_t)entry_point;
    p->vaddr_user_stack = new_stack_base;
    p->va = new_va;

    // p->asid alone may be from a retired generation, sharing an ASID with another live space.
    asid_get_active(&p->asid, &p->asid_generation);
    p->ttbr0 = V2P(new_pgd) | asid_ttbr_field(p->asid);

    process_set_name(p, path);

    // The ASID is flushed while no TTBR0 names it, so old and new tables never meet in the TLB.
    mmu_leave_user();
    unsigned long asid_field = asid_ttbr_field(p->asid);
    asm volatile("dsb ish" ::: "memory");
    asm volatile("tlbi aside1is, %0" : : "r"(asid_field));
    asm volatile("dsb ish" ::: "memory");
    asm volatile("isb");
    mmu_switch_user(new_pgd, p->asid);

    if (old_pgd) {
        mmu_destroy_user_pgd(old_pgd);
    }

    struct exception_trap_frame *tf = build_trap_frame(p->vaddr_kernel_stack, entry_point, user_sp);
    tf->x[0] = (uint64_t)argc;
    tf->x[1] = (uint64_t)argv_ptr;
    tf->x[2] = (uint64_t)envp_ptr;

    struct task *curr = sched_current_task();
    if (curr) {
        curr->skip_signals = 1;
    }

    p->has_execed = 1;
    pr_debug("proc: PID %d exec '%s'\n", pid, path);
    return 0;
}

// A stopped member and none whose parent can resume it; caller holds process_table_lock.
static int pgid_orphaned_stopped_locked(uint32_t pgid)
{
    int stopped = 0;
    for (int i = 1; i < PROCESS_TABLE_SIZE; i++) {
        struct process *p = process_table[i];
        if (!p || p->state != PROCESS_STATE_RUNNING || p->pgid != pgid) {
            continue;
        }
        struct process *parent = process_find(p->parent_pid);
        if (parent && parent->state == PROCESS_STATE_RUNNING && parent->pgid != pgid
            && parent->sid == p->sid) {
            return 0;
        }
        if (p->main_task && p->main_task->state == SCHED_TASK_STOPPED) {
            stopped = 1;
        }
    }
    return stopped;
}

#define ORPHAN_GROUPS_MAX 16

void process_exit(uint32_t pid, int exit_status)
{
    struct process *p = process_find(pid);
    if (!p) {
        PANIC("process_exit: no such process");
    }

    // Nothing reaps orphans or restarts the shell once init is gone, so its end is loud.
    if (pid == 1) {
        PANIC("init exited");
    }

    process_state_t expected = PROCESS_STATE_RUNNING;
    if (!__atomic_compare_exchange_n(&p->state, &expected, PROCESS_STATE_DEAD, 0, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST)) {
        sched_exit_current();
    }

    // A death by signal arrives with them masked, and freeing a large process takes many ticks.
    enable_interrupts();

    if (p->sid == p->pid) {
        tty_session_exit(p->sid);
    }

    pr_debug("proc: PID %u exiting with status %d\n", pid, exit_status);

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    int orphaned_zombie = 0;
    uint32_t groups[ORPHAN_GROUPS_MAX];
    int ngroups = 0;
    for (int i = 1; i < PROCESS_TABLE_SIZE; i++) {
        struct process *child = process_table[i];
        if (!child || child == p || child->parent_pid != pid) {
            continue;
        }
        child->parent_pid = 1;
        if (child->state == PROCESS_STATE_ZOMBIE) {
            orphaned_zombie = 1;
            continue;
        }
        int seen = 0;
        for (int g = 0; g < ngroups; g++) {
            seen |= groups[g] == child->pgid;
        }
        if (!seen && ngroups < ORPHAN_GROUPS_MAX) {
            groups[ngroups++] = child->pgid;
        }
    }

    // POSIX: a group this exit orphans, with a stopped member, gets SIGHUP then SIGCONT.
    int nhup = 0;
    for (int g = 0; g < ngroups; g++) {
        if (pgid_orphaned_stopped_locked(groups[g])) {
            groups[nhup++] = groups[g];
        }
    }
    spin_unlock_irqrestore(&process_table_lock, flags);

    for (int g = 0; g < nhup; g++) {
        signal_send_group(groups[g], SIGHUP);
        signal_send_group(groups[g], SIGCONT);
    }

    close_all_fds(p);

    // procfs takes its cwd reference under fd_lock, so the pointer is cleared under it too.
    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_vnode *cwd = p->cwd;
    p->cwd = NULL;
    spin_unlock_irqrestore(&p->fd_lock, fdflags);
    if (cwd) {
        vfs_vnode_put(cwd);
    }

    unsigned long *pgd = p->user_pgd;
    p->user_pgd = NULL;
    if (pgd) {
        // Off TTBR0 before the pages are freed, then the ASID, whose release broadcasts the TLBI.
        mmu_leave_user();
        asid_free(&p->asid, &p->asid_generation);
        mmu_destroy_user_pgd(pgd);
    }

    // 8 bits, so no exit value can carry __W_STOPPED.
    p->exit_status = exit_status & 0xFF;

    flags = spin_lock_irqsave(&process_table_lock);
    p->va.count = 0;
    p->state = PROCESS_STATE_ZOMBIE;
    p->cpu_ticks = sched_task_cpu_ticks(sched_current_task());

    // Cleared as the zombie is published: the task goes soon, the process only when reaped.
    struct task *self = p->main_task;
    p->main_task = NULL;

    uint32_t ppid = p->parent_pid;
    struct process *parent = process_find(ppid);
    int notify_parent = (ppid != 0 && parent && parent->state == PROCESS_STATE_RUNNING);
    spin_unlock_irqrestore(&process_table_lock, flags);

    // Never the last one: this task runs on the scheduler's reference.
    sched_task_put(self);

    // Outside the lock, waking a waitpid parent even if it ignores SIGCHLD; it may be gone by then.
    if (notify_parent) {
        signal_send(ppid, SIGCHLD);

        flags = spin_lock_irqsave(&process_table_lock);
        parent = process_find(ppid);
        if (parent && parent->state == PROCESS_STATE_RUNNING && parent->main_task != NULL) {
            sched_unblock(parent->main_task);
        }
        spin_unlock_irqrestore(&process_table_lock, flags);
    }

    // Init was never told of these deaths, so it would wait in waitpid holding their slots.
    if (orphaned_zombie && pid != 1) {
        signal_send(1, SIGCHLD);

        flags = spin_lock_irqsave(&process_table_lock);
        struct process *initp = process_find(1);
        if (initp && initp->state == PROCESS_STATE_RUNNING && initp->main_task != NULL) {
            sched_unblock(initp->main_task);
        }
        spin_unlock_irqrestore(&process_table_lock, flags);
    }

    sched_exit_current();
}

// Whether id still names a process, a group or a session, one reaped but still referenced included.
static int id_in_use_locked(uint32_t id)
{
    for (struct process *p = all_processes; p; p = p->all_next) {
        if (p->pid == id || p->pgid == id || p->sid == id) {
            return 1;
        }
    }
    return 0;
}

static int table_full_locked(void)
{
    for (int i = 0; i < PROCESS_TABLE_SIZE; i++) {
        if (!process_table[i]) {
            return 0;
        }
    }
    return 1;
}

// The first pid from next_pid on that nothing names and whose slot is free, or 0.
static uint32_t alloc_pid_locked(void)
{
    if (table_full_locked()) {
        return 0;
    }

    for (int tried = 0; tried < PROCESS_PID_MAX; tried++) {
        uint32_t pid = next_pid;
        next_pid = pid + 1 < PROCESS_PID_MAX ? pid + 1 : PID_FIRST;
        if (!process_table[pid % PROCESS_TABLE_SIZE] && !id_in_use_locked(pid)) {
            return pid;
        }
    }
    return 0;
}

// Returns the pid, with *out in the table under it, or a negative errno. A child of parent, when
// there is one, joins its group as it appears, so a signal to the group reaches both or neither.
static int process_claim_pid(struct process **out, const struct process *parent)
{
    // Built whole before the pointer is stored, so no core can see a half-initialised process.
    struct process *p = process_alloc_pcb();
    if (!p) {
        return -ENOMEM;
    }

    int err = -EAGAIN;
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    uint32_t pid = 0;
    if (signal_pending(parent)) {
        err = -ERESTARTNOINTR; // the parent takes it first, as if it came before the fork
    } else {
        pid = alloc_pid_locked();
    }
    if (pid) {
        process_publish_locked(p, pid);
        if (parent) {
            p->parent_pid = parent->pid;
            p->pgid = parent->pgid;
            p->sid = parent->sid;
            memcpy(p->signal_handlers, parent->signal_handlers, sizeof(p->signal_handlers));
            p->blocked_signals = parent->blocked_signals;
        }
    }
    spin_unlock_irqrestore(&process_table_lock, flags);

    if (!pid) {
        heap_free(p);
        return err;
    }
    *out = p;
    return (int)pid;
}

#ifdef CONFIG_TESTS
int process_test_claim_slot(void)
{
    struct process *p;
    return process_claim_pid(&p, NULL);
}

void process_test_set_next_pid(uint32_t pid)
{
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    next_pid = pid;
    spin_unlock_irqrestore(&process_table_lock, flags);
}

void process_test_release_slot(uint32_t pid)
{
    process_release_slot(pid);
}
#endif

int process_fork(struct exception_trap_frame *parent_tf)
{
    int parent_pid = process_current_pid();
    if (parent_pid < 0) {
        return parent_pid;
    }

    struct process *parent = process_current();
    if (!parent) {
        return -ESRCH;
    }

    struct process *child;
    int child_pid = process_claim_pid(&child, parent);
    if (child_pid < 0) {
        return child_pid;
    }

    unsigned long *child_pgd = mmu_copy_user_pgd(parent->user_pgd);
    void *kstack = kstack_alloc();

    if (!child_pgd || !kstack) {
        mmu_destroy_user_pgd(child_pgd);
        kstack_free(kstack);
        process_release_slot((uint32_t)child_pid);
        return -ENOMEM;
    }

    child->user_pgd = child_pgd;
    child->asid = 0;
    child->asid_generation = 0;
    child->ttbr0 = V2P(child_pgd);
    child->vaddr_code = parent->vaddr_code;
    child->vaddr_user_stack = parent->vaddr_user_stack;
    child->vaddr_kernel_stack = (uintptr_t)kstack;
    child->paddr_kernel_stack = V2P(kstack);
    child->va = parent->va;
    child->has_execed = 0;
    child->trace_syscalls = __atomic_load_n(&parent->trace_syscalls, __ATOMIC_RELAXED);
    strncpy(child->name, parent->name, sizeof(child->name) - 1);
    child->name[sizeof(child->name) - 1] = '\0';

    child->sigaltstack = parent->sigaltstack;

    if (parent->cwd) {
        child->cwd = parent->cwd;
        atomic_inc(&child->cwd->refcount);
    }

    process_clone_fds(child, parent);

    struct exception_trap_frame *child_tf = kstack_trap_frame((uintptr_t)kstack);

    memcpy(child_tf, parent_tf, sizeof(*child_tf));
    child_tf->x[0] = 0; // Child returns 0 from fork

    struct task *t = sched_create_user_task((unsigned long)child_tf, (unsigned long)ret_to_user,
                                            (uintptr_t)kstack, child);
    if (!t) {
        close_all_fds(child);
        if (child->cwd) {
            vfs_vnode_put(child->cwd);
        }
        kstack_free(kstack);
        mmu_destroy_user_pgd(child_pgd);
        process_release_slot((uint32_t)child_pid);
        return -ENOMEM;
    }

    process_start_task(child, t);
    __atomic_fetch_add(&process_forks, 1, __ATOMIC_RELAXED);

    pr_debug("proc: PID %d forked -> PID %d\n", parent_pid, child_pid);
    return child_pid;
}

void process_wait_commit(int pid)
{
    int parent_pid = process_current_pid();
    if (pid <= 0 || parent_pid < 0) {
        return;
    }

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *child = process_find((uint32_t)pid);
    if (!child || child->parent_pid != (uint32_t)parent_pid) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return;
    }
    if (child->state != PROCESS_STATE_ZOMBIE) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return;
    }
    process_unpublish_locked(child);
    spin_unlock_irqrestore(&process_table_lock, flags);
    process_put(child);
}

int process_waitpid(int pid, int *status, int options)
{
    int parent_pid = process_current_pid();
    if (parent_pid < 0) {
        return -ESRCH;
    }

    for (;;) {
        unsigned long irqf = irq_save();
        spin_lock(&process_table_lock);

        struct process *self = process_current();
        uint32_t caller_pgid = self ? self->pgid : 0;
        int has_children = 0;
        for (int i = 1; i < PROCESS_TABLE_SIZE; i++) {
            struct process *candidate = process_table[i];

            if (!candidate) {
                continue;
            }
            if (candidate->parent_pid != (uint32_t)parent_pid) {
                continue;
            }
            // pid > 0 names a child, 0 the caller's group, -1 any child, below -1 group -pid.
            if (pid > 0 && (int)candidate->pid != pid) {
                continue;
            }
            if (pid == 0 && candidate->pgid != caller_pgid) {
                continue;
            }
            if (pid < -1 && (int64_t)candidate->pgid != -(int64_t)pid) {
                continue;
            }

            has_children = 1;

            if (candidate->state == PROCESS_STATE_ZOMBIE) {
                int found_pid = (int)candidate->pid;
                if (status) {
                    *status = candidate->exit_status;
                }
                if (options & PROCESS_WAIT_PEEK) {
                    spin_unlock(&process_table_lock);
                    irq_restore(irqf);
                    return found_pid;
                }
                process_unpublish_locked(candidate);
                spin_unlock(&process_table_lock);
                irq_restore(irqf);
                process_put(candidate);
                return found_pid;
            }

            // Once per stop, so waiting again blocks instead of spinning on a still-stopped child.
            if ((options & WUNTRACED) && !candidate->stop_reported && candidate->main_task
                && candidate->main_task->state == SCHED_TASK_STOPPED) {
                int found_pid = (int)candidate->pid;
                candidate->stop_reported = 1;
                if (status) {
                    *status = __W_STOPPED | candidate->stop_sig;
                }
                spin_unlock(&process_table_lock);
                irq_restore(irqf);
                return found_pid;
            }
        }

        if (!has_children) {
            spin_unlock(&process_table_lock);
            irq_restore(irqf);
            return -ECHILD;
        }

        if (options & WNOHANG) {
            spin_unlock(&process_table_lock);
            irq_restore(irqf);
            return 0;
        }

        // Under the table lock the sender holds too, so no signal slips in before the transition.
        if (signal_pending(self)) {
            spin_unlock(&process_table_lock);
            irq_restore(irqf);
            return -ERESTARTSYS;
        }

        struct task *curr = sched_current_task();
        if (curr) {
            sched_task_set_blocked(curr);
        }

        spin_unlock(&process_table_lock);
        sched_schedule();
        irq_restore(irqf);
    }
}
