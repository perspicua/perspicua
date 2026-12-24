/*
 * procfs.c - Implementation of the process filesystem (procfs).
 */

#include "fs/procfs.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"
#include "uapi/types.h"

#include "arch/exception.h"
#include "arch/irq.h"

#include "build_info.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/timer.h"
#include "core/tty.h"
#include "devicetree/fdt.h"
#include "driver/block.h"
#include "driver/fb.h"
#include "driver/mailbox.h"
#include "driver/uart.h"
#include "fs/vfs.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "sched/process.h"
#include "sched/sched.h"

static struct vfs_vnode root_vnode_struct;
static struct vfs_vnode *procfs_root_vnode = &root_vnode_struct;

static size_t procfs_get_vnode_path(struct vfs_vnode *node, char *buf, size_t size)
{
    if (!node || !buf || size == 0) {
        return 0;
    }

    char *ptr = buf + size - 1;
    *ptr = '\0';

    struct vfs_vnode *curr = node;

    if (!curr->parent && curr->name[0] == '\0') {
        if (size < 2) {
            return 0;
        }
        ptr--;
        *ptr = '/';
    } else {
        while (curr && curr->parent) {
            size_t nlen = strlen(curr->name);
            if ((size_t)(ptr - buf) < nlen + 1) {
                break;
            }
            ptr -= nlen;
            memcpy(ptr, curr->name, nlen);
            ptr--;
            *ptr = '/';
            curr = curr->parent;
        }
    }

    size_t len = strlen(ptr);
    if (len > 0) {
        memmove(buf, ptr, len + 1);
    } else {
        buf[0] = '\0';
    }
    return len;
}

// *pos advances only by what landed, so it stays below size and a generator can return it.
static void procfs_append(char *buf, int *pos, int size, const char *fmt, ...)
{
    if (*pos < 0 || *pos >= size) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, (size_t)(size - *pos), fmt, ap);
    va_end(ap);
    if (n > 0) {
        *pos = n < size - *pos ? *pos + n : size - 1;
    }
}

#define PROCFS_CONTENT_MAX 4096

// Serves the window the caller's offset and size ask for out of a file rendered whole.
static int procfs_copy_out(vfs_off_t *offset, void *buffer, size_t size, const char *content,
                           size_t len)
{
    if (*offset >= (vfs_off_t)len) {
        return 0;
    }

    size_t available = len - (size_t)*offset;
    size_t to_copy = (size < available) ? size : available;

    memcpy(buffer, content + *offset, to_copy);
    *offset += (vfs_off_t)to_copy;

    return (int)to_copy;
}

// Renders a whole /proc file into buf and returns its length; one consistent sample per read.
typedef int (*procfs_generate_fn)(char *buf, int size);

// Copies what a program wrote to a control file into word, less a final newline, as echo adds one.
static int procfs_written_word(const void *buffer, size_t size, char *word, size_t cap)
{
    if (size > 0 && ((const char *)buffer)[size - 1] == '\n') {
        size--;
    }
    if (size == 0 || size >= cap) {
        return -EINVAL;
    }
    memcpy(word, buffer, size);
    word[size] = '\0';
    return 0;
}

static int procfs_gen_version(char *buf, int size)
{
    int pos = 0;
    procfs_append(buf, &pos, size, "Perspicua version %s (gcc %s) built %s\n", PERSPICUA_VERSION,
                  __VERSION__, PERSPICUA_BUILD_DATE);
    return pos;
}

static int procfs_gen_uptime(char *buf, int size)
{
    unsigned long uptime_ms = timer_get_system_time();

    int pos = 0;
    procfs_append(buf, &pos, size, "%lu.%02lu\n", uptime_ms / 1000, (uptime_ms % 1000) / 10);
    return pos;
}

static int procfs_gen_meminfo(char *buf, int size)
{
    int pos = 0;
    procfs_append(buf, &pos, size,
                  "MemTotal: %lu kB\n"
                  "MemFree:  %lu kB\n"
                  "SlabUsed: %lu kB\n"
                  "SlabTotal:%lu kB\n",
                  pmm_get_total_pages() * 4, pmm_get_free_pages() * 4, slab_get_used() / 1024,
                  slab_get_total() / 1024);
    return pos;
}

static int procfs_gen_interrupts(char *buf, int size)
{
    int pos = 0;
    procfs_append(buf, &pos, size, "           ");
    for (int i = 0; i < CPU_MAX_CORES; i++) {
        procfs_append(buf, &pos, size, "CPU%-10d", i);
    }
    procfs_append(buf, &pos, size, "\n");

    for (unsigned int irq = 0; irq < IRQ_MAX; irq++) {
        const struct irq_desc *desc = irq_get_desc(irq);
        if (desc == NULL || desc->handler == NULL) {
            continue;
        }

        procfs_append(buf, &pos, size, "%-4u%-7s", irq, desc->name);
        for (int i = 0; i < CPU_MAX_CORES; i++) {
            procfs_append(buf, &pos, size, "%-13lu", irq_get_count(irq, i));
        }
        procfs_append(buf, &pos, size, "\n");
    }
    return pos;
}

static int procfs_gen_schedstat(char *buf, int size)
{
    int pos = 0;
    procfs_append(buf, &pos, size, "cpu  context_switches  idle_entries\n");
    for (int i = 0; i < CPU_MAX_CORES; i++) {
        struct sched_stats stats = sched_core_stats(i);
        procfs_append(buf, &pos, size, "%-5d%-18lu%-13lu\n", i, stats.context_switches,
                      stats.idle_count);
    }
    return pos;
}

static int procfs_gen_block(char *buf, int size)
{
    struct block_flight flights[16];
    const size_t max = sizeof(flights) / sizeof(flights[0]);
    const char *name;
    int pos = 0;
    int n;

    for (size_t i = 0; (n = block_in_flight(i, &name, flights, max)) >= 0; i++) {
        procfs_append(buf, &pos, size, "%s in_flight %d\n", name, n);
        uint64_t now = timer_ticks();
        for (size_t r = 0; r < (size_t)n && r < max; r++) {
            const struct block_flight *f = &flights[r];
            uint64_t age = now > f->submitted ? now - f->submitted : 0;
            procfs_append(buf, &pos, size, "  %s first %lu count %lu age_ms %lu\n",
                          f->op == BLOCK_READ ? "read" : "write", f->first, f->count,
                          timer_ticks_to_ms(age));
        }
    }
    return pos;
}

static int procfs_gen_mounts(char *buf, int size)
{
    char path[VFS_MAX_MOUNT_PATH];

    int pos = 0;
    for (size_t i = 0;; i++) {
        if (vfs_get_mount(i, path, sizeof(path)) != 0) {
            break;
        }
        procfs_append(buf, &pos, size, "none %s procfs rw 0 0\n", path);
    }
    return pos;
}

static int procfs_gen_cpuinfo(char *buf, int size)
{
    int pos = 0;
    for (int i = 0; i < CPU_MAX_CORES; i++) {
        procfs_append(buf, &pos, size,
                      "processor\t: %d\nmodel name\t: ARM Cortex-A72 (BCM2711)\n\n", i);
    }

    // The board as Linux reports it on a Pi: the firmware's revision code and the DTB's name.
    procfs_append(buf, &pos, size, "Hardware\t: BCM2711\n");
    uint32_t rev[2] = {0, 0};
    if (mbox_query(MBOX_TAG_BOARD_REVISION, rev) == 0) {
        procfs_append(buf, &pos, size, "Revision\t: %06x\n", rev[0]);
    }
    struct fdt_property model;
    const uint32_t *root = fdt_find_node_by_path("/");
    if (root && fdt_get_property(root, "model", &model) == 0 && model.size > 1) {
        procfs_append(buf, &pos, size, "Model\t\t: %.*s\n", (int)model.size - 1,
                      (const char *)model.value);
    }
    return pos;
}

static int arm_clock(uint32_t tag, uint32_t *hz)
{
    uint32_t v[2] = {MBOX_CLOCK_ARM, 0};
    if (mbox_query(tag, v) != 0 || v[1] == 0) {
        return -1;
    }
    *hz = v[1];
    return 0;
}

// The ARM clock as the firmware runs it, and the throttling that can hold it below its maximum.
static int procfs_gen_clock(char *buf, int size)
{
    int pos = 0;
    uint32_t hz;
    if (arm_clock(MBOX_TAG_MEASURED_RATE, &hz) == 0 || arm_clock(MBOX_TAG_CLOCK_RATE, &hz) == 0) {
        procfs_append(buf, &pos, size, "arm_mhz %u\n", hz / 1000000);
    }
    if (arm_clock(MBOX_TAG_MAX_CLOCK_RATE, &hz) == 0) {
        procfs_append(buf, &pos, size, "arm_max_mhz %u\n", hz / 1000000);
    }
    uint32_t flags[2] = {0, 0};
    if (mbox_query(MBOX_TAG_THROTTLED, flags) == 0) {
        procfs_append(buf, &pos, size, "throttled 0x%x\n", flags[0]);
    }
    uint32_t temp[2] = {0, 0};
    if (mbox_query(MBOX_TAG_TEMPERATURE, temp) == 0 && temp[1] != 0) {
        procfs_append(buf, &pos, size, "temp_mc %u\n", temp[1]);
    }
    return pos;
}

// The framebuffer's geometry; pitch is the bytes per row, which the firmware may pad.
static int procfs_gen_fb(char *buf, int size)
{
    int pos = 0;
    if (fb_info.ptr) {
        procfs_append(buf, &pos, size, "width %u\nheight %u\npitch %u\n", fb_info.width,
                      fb_info.height, fb_info.pitch);
    }
    return pos;
}

// Console input lost before a reader saw it: ring overflow, then what the PL011 flagged.
static int procfs_gen_tty(char *buf, int size)
{
    struct uart_rx_errors err;
    uart_get_rx_errors(&err);

    int pos = 0;
    procfs_append(buf, &pos, size,
                  "rx_dropped %lu\noverrun %lu\nframing %lu\nparity %lu\nbreak %lu\n",
                  __atomic_load_n(&console_tty.rx_dropped, __ATOMIC_RELAXED), err.overrun,
                  err.framing, err.parity, err.brk);
    return pos;
}

static const char *const log_level_names[] = {
    [KLOG_ERR] = "err",
    [KLOG_WARN] = "warn",
    [KLOG_INFO] = "info",
    [KLOG_DEBUG] = "debug",
};

static int procfs_gen_loglevel(char *buf, int size)
{
    int pos = 0;
    procfs_append(buf, &pos, size, "%s\n", log_level_names[klog_get_level()]);
    return pos;
}

static int procfs_loglevel_write(struct vfs_file *file, const void *buffer, size_t size,
                                 vfs_off_t *offset)
{
    (void)file;
    (void)offset;
    char word[8];
    int err = procfs_written_word(buffer, size, word, sizeof(word));
    if (err != 0) {
        return err;
    }
    for (int i = KLOG_ERR; i <= KLOG_DEBUG; i++) {
        if (strcmp(word, log_level_names[i]) == 0) {
            klog_set_level((enum klog_level)i);
            return (int)size;
        }
    }
    return -EINVAL;
}

static int procfs_gen_stat(char *buf, int size)
{
    uint64_t total_ctx = 0;
    for (int i = 0; i < CPU_MAX_CORES; i++) {
        total_ctx += sched_core_stats(i).context_switches;
    }

    unsigned long forks = __atomic_load_n(&process_forks, __ATOMIC_RELAXED);
    long btime = (long)timer_get_wall_time() - (long)(timer_get_system_time() / 1000);

    int pos = 0;
    procfs_append(buf, &pos, size, "ctxt %llu\nbtime %ld\nprocesses %lu\n",
                  (unsigned long long)total_ctx, btime, forks);
    // One line per online core: busy and idle milliseconds since it came up.
    for (int cpu = 0; cpu < CPU_MAX_CORES; cpu++) {
        uint64_t busy, idle;
        if (sched_core_cpu_ticks(cpu, &busy, &idle) == 0) {
            procfs_append(buf, &pos, size, "cpu%d %lu %lu\n", cpu,
                          (unsigned long)timer_ticks_to_ms(busy),
                          (unsigned long)timer_ticks_to_ms(idle));
        }
    }
    return pos;
}

static int procfs_generated_read(struct vfs_file *file, void *buffer, size_t size,
                                 vfs_off_t *offset)
{
    procfs_generate_fn generate = (procfs_generate_fn)(uintptr_t)file->node->internal_info;
    if (!generate) {
        return -EIO;
    }

    char *buf = heap_malloc(PROCFS_CONTENT_MAX);
    if (!buf) {
        return -ENOMEM;
    }

    int len = generate(buf, PROCFS_CONTENT_MAX);
    int ret = (len > 0) ? procfs_copy_out(offset, buffer, size, buf, (size_t)len) : 0;

    heap_free(buf);
    return ret;
}

_Static_assert(USER_VA_MAX_REGIONS
                       * sizeof("0000000000000000-0000000000000000 18446744073709551615 pages\n")
                   <= PROCFS_CONTENT_MAX,
               "a maps line per region must fit");

static int procfs_pid_maps_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    uintptr_t pid = (uintptr_t)file->node->internal_info;
    char *buf = heap_malloc(PROCFS_CONTENT_MAX);
    if (!buf) {
        return -ENOMEM;
    }

    int pos = 0;
    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (!process_table[pid]) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        heap_free(buf);
        return 0;
    }

    for (size_t i = 0; i < process_table[pid]->va.count; i++) {
        struct va_region *r = &process_table[pid]->va.regions[i];
        procfs_append(buf, &pos, PROCFS_CONTENT_MAX, "%016lx-%016lx %lu pages\n", r->base,
                      r->base + r->pages * PAGE_SIZE, r->pages);
    }
    spin_unlock_irqrestore(&process_table_lock, flags);

    int ret = procfs_copy_out(offset, buffer, size, buf, (size_t)pos);

    heap_free(buf);
    return ret;
}

static int procfs_pid_status_read(struct vfs_file *file, void *buffer, size_t size,
                                  vfs_off_t *offset)
{
    uintptr_t pid = (uintptr_t)file->node->internal_info;
    char buf[512];

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (!process_table[pid]) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return 0;
    }

    const char *state_str = "unknown";
    switch (process_table[pid]->state) {
        case PROCESS_STATE_RUNNING:
            state_str = "running";
            break;
        case PROCESS_STATE_ZOMBIE:
            state_str = "zombie";
            break;
        case PROCESS_STATE_DEAD:
            state_str = "dead";
            break;
        default:
            break;
    }

    unsigned long vm_size = 0;
    for (size_t i = 0; i < process_table[pid]->va.count; i++) {
        vm_size += process_table[pid]->va.regions[i].pages * 4;
    }

    struct task *main_task = process_table[pid]->main_task;
    uint64_t cpu_ticks =
        main_task ? sched_task_cpu_ticks(main_task) : process_table[pid]->cpu_ticks;

    snprintf(buf, sizeof(buf),
             "Name:   %s\n"
             "Pid:    %lu\n"
             "PPid:   %u\n"
             "State:  %s\n"
             "VmSize: %lu kB\n"
             "CpuTime: %lu ms\n"
             "StartTicks: %lu\n"
             "SigPnd: %08x\n"
             "SigBlk: %08x\n",
             process_table[pid]->name, pid, process_table[pid]->parent_pid, state_str, vm_size,
             (unsigned long)timer_ticks_to_ms(cpu_ticks),
             (unsigned long)process_table[pid]->start_ticks,
             (unsigned int)process_table[pid]->pending_signals,
             (unsigned int)process_table[pid]->blocked_signals);
    spin_unlock_irqrestore(&process_table_lock, flags);

    size_t len = strlen(buf);
    return procfs_copy_out(offset, buffer, size, buf, len);
}

static int procfs_pid_cmdline_read(struct vfs_file *file, void *buffer, size_t size,
                                   vfs_off_t *offset)
{
    uintptr_t pid = (uintptr_t)file->node->internal_info;
    char buf[128];

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (!process_table[pid]) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return 0;
    }
    snprintf(buf, sizeof(buf), "%s\n", process_table[pid]->name);
    spin_unlock_irqrestore(&process_table_lock, flags);

    size_t len = strlen(buf);
    return procfs_copy_out(offset, buffer, size, buf, len);
}

static int procfs_pid_trace_read(struct vfs_file *file, void *buffer, size_t size,
                                 vfs_off_t *offset)
{
    uint32_t pid = (uint32_t)(uintptr_t)file->node->internal_info;

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_slot(pid);
    int traced = p && p->trace_syscalls;
    spin_unlock_irqrestore(&process_table_lock, flags);

    return p ? procfs_copy_out(offset, buffer, size, traced ? "1\n" : "0\n", 2) : 0;
}

static int procfs_pid_trace_write(struct vfs_file *file, const void *buffer, size_t size,
                                  vfs_off_t *offset)
{
    (void)offset;
    uint32_t pid = (uint32_t)(uintptr_t)file->node->internal_info;
    char word[2];
    int err = procfs_written_word(buffer, size, word, sizeof(word));
    if (err != 0) {
        return err;
    }
    if (word[0] != '0' && word[0] != '1') {
        return -EINVAL;
    }

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_slot(pid);
    if (p) {
        __atomic_store_n(&p->trace_syscalls, word[0] == '1', __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&process_table_lock, flags);
    return p ? (int)size : -ESRCH;
}

// Locks pid's cwd and fd table under process_table_lock too, so no reaper frees the PCB; else NULL.
static struct process *pid_lock_fds(uint32_t pid, unsigned long *flags, unsigned long *fdflags)
{
    *flags = spin_lock_irqsave(&process_table_lock);
    struct process *p = process_slot(pid);
    if (!p) {
        spin_unlock_irqrestore(&process_table_lock, *flags);
        return NULL;
    }
    *fdflags = spin_lock_irqsave(&p->fd_lock);
    return p;
}

static void pid_unlock_fds(struct process *p, unsigned long flags, unsigned long fdflags)
{
    spin_unlock_irqrestore(&p->fd_lock, fdflags);
    spin_unlock_irqrestore(&process_table_lock, flags);
}

static int procfs_pid_cwd_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    uint32_t pid = (uint32_t)(uintptr_t)file->node->internal_info;
    struct vfs_vnode *cwd_node = NULL;

    unsigned long flags, fdflags;
    struct process *p = pid_lock_fds(pid, &flags, &fdflags);
    if (!p) {
        return 0;
    }
    if (p->cwd) {
        cwd_node = p->cwd;
        atomic_inc(&cwd_node->refcount);
    }
    pid_unlock_fds(p, flags, fdflags);

    if (!cwd_node) {
        return 0;
    }

    char path_buf[VFS_MAX_PATH_LEN];
    size_t len = procfs_get_vnode_path(cwd_node, path_buf, sizeof(path_buf));
    vfs_vnode_put(cwd_node);

    if (len > 0 && len < sizeof(path_buf) - 1) {
        path_buf[len++] = '\n';
        path_buf[len] = '\0';
    }

    return procfs_copy_out(offset, buffer, size, path_buf, len);
}

static int procfs_pid_fd_entry_read(struct vfs_file *file, void *buffer, size_t size,
                                    vfs_off_t *offset)
{
    uintptr_t info = (uintptr_t)file->node->internal_info;
    uint32_t pid = (info >> 16) & 0xFFFF;
    uint32_t fd = info & 0xFFFF;

    if (pid >= PROCESS_TABLE_SIZE || fd >= VFS_MAX_FDS) {
        return -EINVAL;
    }

    struct vfs_vnode *target_node = NULL;

    unsigned long flags, fdflags;
    struct process *p = pid_lock_fds(pid, &flags, &fdflags);
    if (!p) {
        return 0;
    }
    if (p->fd_table[fd]) {
        target_node = p->fd_table[fd]->node;
        atomic_inc(&target_node->refcount);
    }
    pid_unlock_fds(p, flags, fdflags);

    if (!target_node) {
        return 0;
    }

    char path_buf[VFS_MAX_PATH_LEN];
    size_t len = procfs_get_vnode_path(target_node, path_buf, sizeof(path_buf));
    vfs_vnode_put(target_node);

    if (len > 0 && len < sizeof(path_buf) - 1) {
        path_buf[len++] = '\n';
        path_buf[len] = '\0';
    }

    return procfs_copy_out(offset, buffer, size, path_buf, len);
}

// A /proc/kmsg offset is a log position, a bit for KMSG_GAP going first, and the bytes already read.
#define KMSG_USED_BITS 9
#define KMSG_GAP_BIT   (1UL << KMSG_USED_BITS)
#define KMSG_POS_SHIFT (KMSG_USED_BITS + 1)
#define KMSG_GAP       "(records lost: overwritten before they were read)\n"

_Static_assert(sizeof(KMSG_GAP) + KLOG_LINE_MAX <= KMSG_GAP_BIT,
               "an offset must reach any byte of a line and the notice before it");

// A reader that falls behind is told so, and goes on from the oldest record left.
static int procfs_kmsg_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    (void)file;
    struct klog_record rec;
    char payload[KLOG_PAYLOAD_MAX];
    char text[sizeof(KMSG_GAP) + KLOG_LINE_MAX];

    uint64_t want = (uint64_t)*offset >> KMSG_POS_SHIFT;
    uint64_t gap = (uint64_t)*offset & KMSG_GAP_BIT;
    size_t used = (size_t)*offset & (KMSG_GAP_BIT - 1);

    uint64_t pos = klog_seek(want);
    if (pos != want) {
        used = 0;
        gap = want != 0 && pos == klog_seek(0) ? KMSG_GAP_BIT : 0;
    }

    uint64_t next;
    size_t done = 0;
    while (done < size) {
        want = pos;
        if (!klog_read(&pos, &next, &rec, payload, sizeof(payload))) {
            break;
        }
        if (pos != want) {
            used = 0;
            gap = KMSG_GAP_BIT;
        }

        size_t len = gap ? sizeof(KMSG_GAP) - 1 : 0;
        memcpy(text, KMSG_GAP, len);
        len += klog_format(&rec, payload, text + len);

        // Only a buffer too small for one line splits it, as its rest may be overwritten meanwhile.
        size_t left = used < len ? len - used : 0;
        if (left > size - done && done > 0) {
            break;
        }
        size_t n = left < size - done ? left : size - done;
        memcpy((char *)buffer + done, text + used, n);
        done += n;
        if (n < left) {
            used += n;
            break;
        }
        pos = next;
        used = 0;
        gap = 0;
    }

    *offset = (vfs_off_t)(pos << KMSG_POS_SHIFT | gap | used);
    return (int)done;
}

static struct vfs_vnode_ops procfs_generated_ops = {.read = procfs_generated_read};
static struct vfs_vnode_ops procfs_kmsg_ops = {.read = procfs_kmsg_read};
static struct vfs_vnode_ops procfs_loglevel_ops = {.read = procfs_generated_read,
                                                   .write = procfs_loglevel_write};

// The files directly under /proc: adding one is adding a row, generator and vnode share its index.
static const struct procfs_static_file {
    const char *name;
    procfs_generate_fn generate; // NULL for kmsg, which is read from the log's records
    struct vfs_vnode_ops *ops;
} procfs_static_files[] = {
    {"version", procfs_gen_version, &procfs_generated_ops},
    {"uptime", procfs_gen_uptime, &procfs_generated_ops},
    {"meminfo", procfs_gen_meminfo, &procfs_generated_ops},
    {"interrupts", procfs_gen_interrupts, &procfs_generated_ops},
    {"schedstat", procfs_gen_schedstat, &procfs_generated_ops},
    {"mounts", procfs_gen_mounts, &procfs_generated_ops},
    {"block", procfs_gen_block, &procfs_generated_ops},
    {"cpuinfo", procfs_gen_cpuinfo, &procfs_generated_ops},
    {"stat", procfs_gen_stat, &procfs_generated_ops},
    {"clock", procfs_gen_clock, &procfs_generated_ops},
    {"fb", procfs_gen_fb, &procfs_generated_ops},
    {"tty", procfs_gen_tty, &procfs_generated_ops},
    {"kmsg", NULL, &procfs_kmsg_ops},
    {"loglevel", procfs_gen_loglevel, &procfs_loglevel_ops},
};

#define PROCFS_STATIC_COUNT (sizeof(procfs_static_files) / sizeof(procfs_static_files[0]))

#ifdef CONFIG_TESTS
int procfs_test_generate(size_t index, char *buf, int size)
{
    if (index >= PROCFS_STATIC_COUNT) {
        return -ENOENT;
    }
    procfs_generate_fn generate = procfs_static_files[index].generate;
    return generate ? generate(buf, size) : 0;
}
#endif

static struct vfs_vnode procfs_static_vnodes[PROCFS_STATIC_COUNT];

static struct vfs_vnode_ops procfs_pid_status_ops = {.read = procfs_pid_status_read};
static struct vfs_vnode_ops procfs_pid_maps_ops = {.read = procfs_pid_maps_read};
static struct vfs_vnode_ops procfs_pid_cmdline_ops = {.read = procfs_pid_cmdline_read};
static struct vfs_vnode_ops procfs_pid_cwd_ops = {.read = procfs_pid_cwd_read};
static struct vfs_vnode_ops procfs_pid_trace_ops = {.read = procfs_pid_trace_read,
                                                    .write = procfs_pid_trace_write};
static struct vfs_vnode_ops procfs_pid_fd_entry_ops = {.read = procfs_pid_fd_entry_read};

static int procfs_pid_fd_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    struct dirent *vfs_buffer = (struct dirent *)buffer;
    uint32_t pid = (uint32_t)(uintptr_t)file->node->internal_info;
    size_t max_entries = count / sizeof(struct dirent);
    int entries_written = 0;

    while (entries_written < (int)max_entries) {
        int fd_idx = (int)file->offset;
        int found = 0;

        unsigned long flags, fdflags;
        struct process *p = pid_lock_fds(pid, &flags, &fdflags);
        if (!p) {
            break;
        }

        for (int i = fd_idx; i < VFS_MAX_FDS; i++) {
            if (p->fd_table[i]) {
                vfs_buffer[entries_written].d_ino = (ino_t)(1000 + i);
                snprintf(vfs_buffer[entries_written].d_name,
                         sizeof(vfs_buffer[entries_written].d_name), "%d", i);
                file->offset = (vfs_off_t)(i + 1);
                found = 1;
                break;
            }
        }
        pid_unlock_fds(p, flags, fdflags);

        if (!found) {
            file->offset = (vfs_off_t)(VFS_MAX_FDS);
            break;
        }
        entries_written++;
    }
    return entries_written;
}

static struct vfs_vnode *procfs_pid_fd_lookup(struct vfs_vnode *dir, const char *filename)
{
    uint32_t pid = (uint32_t)(uintptr_t)dir->internal_info;
    uint32_t fd = 0;
    const char *p = filename;

    if (*p == '\0') {
        return NULL;
    }
    while (*p) {
        if (*p < '0' || *p > '9') {
            return NULL;
        }
        fd = fd * 10 + (*p - '0');
        p++;
    }

    if (fd >= VFS_MAX_FDS) {
        return NULL;
    }

    unsigned long flags = spin_lock_irqsave(&process_table_lock);
    if (!process_table[pid]) {
        spin_unlock_irqrestore(&process_table_lock, flags);
        return NULL;
    }

    unsigned long fdflags = spin_lock_irqsave(&process_table[pid]->fd_lock);
    if (!process_table[pid]->fd_table[fd]) {
        spin_unlock_irqrestore(&process_table[pid]->fd_lock, fdflags);
        spin_unlock_irqrestore(&process_table_lock, flags);
        return NULL;
    }
    spin_unlock_irqrestore(&process_table[pid]->fd_lock, fdflags);
    spin_unlock_irqrestore(&process_table_lock, flags);

    struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
    if (!node) {
        return NULL;
    }
    memset(node, 0, sizeof(struct vfs_vnode));
    node->type = VFS_VNODE_TYPE_REGULAR;
    node->ops = &procfs_pid_fd_entry_ops;
    atomic_set(&node->refcount, 1);
    node->internal_info = (void *)(uintptr_t)((pid << 16) | fd);
    node->parent = dir;
    atomic_inc(&dir->refcount);
    strncpy(node->name, filename, sizeof(node->name) - 1);
    return node;
}

static struct vfs_vnode_ops procfs_pid_fd_dir_ops = {.lookup = procfs_pid_fd_lookup,
                                                     .readdir = procfs_pid_fd_readdir};

// What every /proc/<pid> holds.
static const struct procfs_pid_file {
    const char *name;
    struct vfs_vnode_ops *ops;
    enum vfs_vnode_type type;
} procfs_pid_files[] = {
    {"status", &procfs_pid_status_ops, VFS_VNODE_TYPE_REGULAR},
    {"maps", &procfs_pid_maps_ops, VFS_VNODE_TYPE_REGULAR},
    {"cmdline", &procfs_pid_cmdline_ops, VFS_VNODE_TYPE_REGULAR},
    {"cwd", &procfs_pid_cwd_ops, VFS_VNODE_TYPE_REGULAR},
    {"trace", &procfs_pid_trace_ops, VFS_VNODE_TYPE_REGULAR},
    {"fd", &procfs_pid_fd_dir_ops, VFS_VNODE_TYPE_DIR},
};

#define PROCFS_PID_COUNT (sizeof(procfs_pid_files) / sizeof(procfs_pid_files[0]))

static int procfs_pid_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    struct dirent *vfs_buffer = (struct dirent *)buffer;
    size_t max_entries = count / sizeof(struct dirent);
    int entries_written = 0;

    while ((size_t)entries_written < max_entries && file->offset < (vfs_off_t)PROCFS_PID_COUNT) {
        vfs_buffer[entries_written].d_ino = file->offset + 10;
        strcpy(vfs_buffer[entries_written].d_name, procfs_pid_files[file->offset].name);
        file->offset++;
        entries_written++;
    }
    return entries_written;
}

static struct vfs_vnode *procfs_pid_lookup(struct vfs_vnode *dir, const char *filename)
{
    for (size_t i = 0; i < PROCFS_PID_COUNT; i++) {
        if (strcmp(filename, procfs_pid_files[i].name) == 0) {
            struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
            if (!node) {
                return NULL;
            }
            memset(node, 0, sizeof(struct vfs_vnode));
            node->type = procfs_pid_files[i].type;
            node->ops = procfs_pid_files[i].ops;
            atomic_set(&node->refcount, 1);
            node->internal_info = dir->internal_info;
            node->parent = dir;
            atomic_inc(&dir->refcount);
            strcpy(node->name, procfs_pid_files[i].name);
            return node;
        }
    }
    return NULL;
}

static struct vfs_vnode_ops procfs_pid_dir_ops = {.lookup = procfs_pid_lookup,
                                                  .readdir = procfs_pid_readdir};

static int procfs_root_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    struct dirent *vfs_buffer = (struct dirent *)buffer;
    size_t max_entries = count / sizeof(struct dirent);
    int entries_written = 0;

    // The generated files, then "self", then one entry per live process.
    int static_count = (int)PROCFS_STATIC_COUNT + 1;

    while (entries_written < (int)max_entries) {
        if (file->offset < static_count) {
            const char *name = (file->offset < (vfs_off_t)PROCFS_STATIC_COUNT)
                                   ? procfs_static_files[file->offset].name
                                   : "self";
            vfs_buffer[entries_written].d_ino = (ino_t)(file->offset + 1);
            strncpy(vfs_buffer[entries_written].d_name, name, 255);
            vfs_buffer[entries_written].d_name[255] = '\0';
            file->offset++;
            entries_written++;
        } else {
            int pid_idx = (int)file->offset - static_count;
            int found = 0;

            for (int i = pid_idx; i < PROCESS_TABLE_SIZE; i++) {
                unsigned long flags = spin_lock_irqsave(&process_table_lock);
                if (process_table[i]) {
                    vfs_buffer[entries_written].d_ino = (ino_t)(100 + i);
                    snprintf(vfs_buffer[entries_written].d_name,
                             sizeof(vfs_buffer[entries_written].d_name), "%d", i);
                    spin_unlock_irqrestore(&process_table_lock, flags);
                    file->offset = (vfs_off_t)(static_count + i + 1);
                    found = 1;
                    break;
                }
                spin_unlock_irqrestore(&process_table_lock, flags);
            }

            if (!found) {
                file->offset = (vfs_off_t)(static_count + PROCESS_TABLE_SIZE);
                break;
            }
            entries_written++;
        }
    }
    return entries_written;
}

static struct vfs_vnode *procfs_root_lookup(struct vfs_vnode *dir, const char *filename)
{
    for (size_t i = 0; i < PROCFS_STATIC_COUNT; i++) {
        if (strcmp(filename, procfs_static_files[i].name) == 0) {
            atomic_inc(&procfs_static_vnodes[i].refcount);
            return &procfs_static_vnodes[i];
        }
    }
    if (strcmp(filename, "self") == 0) {
        int pid = process_current_pid();
        if (pid < 0) {
            return NULL;
        }
        struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
        if (!node) {
            return NULL;
        }
        memset(node, 0, sizeof(struct vfs_vnode));
        node->type = VFS_VNODE_TYPE_DIR;
        node->ops = &procfs_pid_dir_ops;
        atomic_set(&node->refcount, 1);
        node->internal_info = (void *)(uintptr_t)pid;
        node->parent = dir;
        atomic_inc(&dir->refcount);
        strcpy(node->name, "self");
        return node;
    }

    long pid = -1;
    const char *p = filename;
    if (*p >= '0' && *p <= '9') {
        pid = 0;
        while (*p >= '0' && *p <= '9') {
            pid = pid * 10 + (*p - '0');
            p++;
        }
        if (*p != '\0') {
            pid = -1;
        }
    }

    if (pid >= 0 && pid < PROCESS_TABLE_SIZE) {
        unsigned long flags = spin_lock_irqsave(&process_table_lock);
        if (process_table[pid]) {
            spin_unlock_irqrestore(&process_table_lock, flags);
            struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
            if (!node) {
                return NULL; // process_table_lock already released above
            }
            memset(node, 0, sizeof(struct vfs_vnode));
            node->type = VFS_VNODE_TYPE_DIR;
            node->ops = &procfs_pid_dir_ops;
            atomic_set(&node->refcount, 1);
            node->internal_info = (void *)(uintptr_t)pid;
            node->parent = dir;
            atomic_inc(&dir->refcount);
            snprintf(node->name, sizeof(node->name), "%ld", pid);
            return node;
        }
        spin_unlock_irqrestore(&process_table_lock, flags);
    }

    return NULL;
}

static struct vfs_vnode_ops procfs_root_ops = {.readdir = procfs_root_readdir,
                                               .lookup = procfs_root_lookup};

void procfs_init(void)
{
    memset(procfs_root_vnode, 0, sizeof(struct vfs_vnode));
    procfs_root_vnode->type = VFS_VNODE_TYPE_DIR;
    procfs_root_vnode->ops = &procfs_root_ops;
    atomic_set(&procfs_root_vnode->refcount, 1);
    procfs_root_vnode->parent = NULL;
    strcpy(procfs_root_vnode->name, "proc");

    for (size_t i = 0; i < PROCFS_STATIC_COUNT; i++) {
        struct vfs_vnode *node = &procfs_static_vnodes[i];

        memset(node, 0, sizeof(*node));
        node->type = VFS_VNODE_TYPE_REGULAR;
        node->ops = procfs_static_files[i].ops;
        node->internal_info = (void *)(uintptr_t)procfs_static_files[i].generate;
        atomic_set(&node->refcount, 1);
        node->parent = procfs_root_vnode;
        atomic_inc(&procfs_root_vnode->refcount);
        strcpy(node->name, procfs_static_files[i].name);
    }

    vfs_mount("/proc", procfs_root_vnode);

    pr_info("procfs: mounted at /proc\n");
}
