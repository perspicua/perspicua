/*
 * pipe.c - Implementation of anonymous unidirectional pipes.
 */

#include "fs/pipe.h"

#include <limits.h>
#include <stddef.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/lock.h"
#include "core/signals.h"
#include "fs/vfs.h"
#include "mm/heap.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "panic.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "sched/wait.h"

struct pipe {
    char *buffer; // PIPE_CAPACITY bytes, a ring
    size_t head;
    size_t tail;
    size_t count;

    int readers;
    int writers;

    spinlock_t lock;

    struct wait_queue read_wq;
    struct wait_queue write_wq;
};

// Copies n bytes out at tail; the caller has checked they are there.
static void pipe_take(struct pipe *pipe, char *dst, size_t n)
{
    size_t first = PIPE_CAPACITY - pipe->tail;
    if (first > n) {
        first = n;
    }
    memcpy(dst, &pipe->buffer[pipe->tail], first);
    memcpy(dst + first, pipe->buffer, n - first);
    pipe->tail = (pipe->tail + n) % PIPE_CAPACITY;
    pipe->count -= n;
}

static void pipe_free(struct pipe *pipe)
{
    pmm_free_pages(pipe->buffer);
    heap_free(pipe);
}

static int pipe_read(struct vfs_file *file, void *buffer, size_t count, vfs_off_t *offset)
{
    (void)offset; // A pipe has no position.

    struct pipe *pipe = (struct pipe *)file->node->internal_info;
    char *buf = (char *)buffer;
    size_t read = 0;

    if (!pipe) {
        return -EBADF;
    }

    unsigned long fdflags = spin_lock_irqsave(&pipe->lock);

    while (read < count) {
        if (pipe->count > 0) {
            size_t n = count - read < pipe->count ? count - read : pipe->count;
            pipe_take(pipe, buf + read, n);
            read += n;
        } else {
            if (read > 0 || pipe->writers == 0) {
                break;
            }
            if (file->flags & O_NONBLOCK) {
                if (read == 0) {
                    spin_unlock_irqrestore(&pipe->lock, fdflags);
                    return -EAGAIN;
                }
                break;
            }
            // A partial read is a result the caller must see; only an empty one restarts.
            int r = wq_wait_event_interruptible_locked(
                &pipe->read_wq, pipe->count > 0 || pipe->writers == 0, &pipe->lock);
            if (r != 0) {
                spin_unlock_irqrestore(&pipe->lock, fdflags);
                return r;
            }
        }
    }

    wq_wake_all(&pipe->write_wq);

    spin_unlock_irqrestore(&pipe->lock, fdflags);
    return (int)read;
}

// Copies n bytes in at head; the caller has checked they fit.
static void pipe_put(struct pipe *pipe, const char *src, size_t n)
{
    size_t first = PIPE_CAPACITY - pipe->head;
    if (first > n) {
        first = n;
    }
    memcpy(&pipe->buffer[pipe->head], src, first);
    memcpy(pipe->buffer, src + first, n - first);
    pipe->head = (pipe->head + n) % PIPE_CAPACITY;
    pipe->count += n;
}

static int pipe_write(struct vfs_file *file, const void *buffer, size_t count, vfs_off_t *offset)
{
    (void)offset; // A pipe has no position.

    struct pipe *pipe = (struct pipe *)file->node->internal_info;
    const char *buf = (const char *)buffer;
    size_t written = 0;

    if (!pipe) {
        return -EBADF;
    }

    // A write this small goes in whole, so no other writer's bytes land inside it.
    size_t need = count <= PIPE_BUF ? count : 1;

    unsigned long fdflags = spin_lock_irqsave(&pipe->lock);

    while (written < count) {
        if (pipe->readers == 0) {
            spin_unlock_irqrestore(&pipe->lock, fdflags);
            // Without the signal a writer that ignores the error spins forever.
            signal_send((uint32_t)process_current_pid(), SIGPIPE);
            return written > 0 ? (int)written : -EPIPE;
        }

        size_t space = PIPE_CAPACITY - pipe->count;
        if (space >= need) {
            size_t n = count - written < space ? count - written : space;
            pipe_put(pipe, buf + written, n);
            written += n;
            continue;
        }

        if (file->flags & O_NONBLOCK) {
            if (written == 0) {
                spin_unlock_irqrestore(&pipe->lock, fdflags);
                return -EAGAIN;
            }
            break;
        }
        // Wake waiting readers before blocking so writes larger than the buffer don't deadlock.
        wq_wake_all(&pipe->read_wq);

        int r = wq_wait_event_interruptible_locked(
            &pipe->write_wq, PIPE_CAPACITY - pipe->count >= need || pipe->readers == 0,
            &pipe->lock);
        if (r != 0) {
            spin_unlock_irqrestore(&pipe->lock, fdflags);
            return written > 0 ? (int)written : r;
        }
    }

    wq_wake_all(&pipe->read_wq);

    spin_unlock_irqrestore(&pipe->lock, fdflags);
    return (int)written;
}

static int pipe_close(struct vfs_file *file)
{
    struct pipe *pipe = (struct pipe *)file->node->internal_info;
    if (!pipe) {
        return 0;
    }

    int is_write = (file->flags & O_ACCMODE) != O_RDONLY;

    unsigned long fdflags = spin_lock_irqsave(&pipe->lock);
    if (is_write) {
        pipe->writers--;
    } else {
        pipe->readers--;
    }

    int destroy = (pipe->readers == 0 && pipe->writers == 0);

    // A waiter holds its own end open, so the last close never finds one queued.
    if (destroy && (pipe->read_wq.head || pipe->write_wq.head)) {
        PANIC("pipe: last close with waiters still queued");
    }

    wq_wake_all(&pipe->read_wq);
    wq_wake_all(&pipe->write_wq);

    if (destroy) {
        file->node->internal_info = NULL;
    }
    spin_unlock_irqrestore(&pipe->lock, fdflags);

    if (destroy) {
        pipe_free(pipe);
    }

    return 0;
}

static int pipe_stat(struct vfs_vnode *node, struct stat *buf)
{
    (void)node;
    buf->st_mode = S_IFIFO | 0600;
    buf->st_size = 0;
    return 0;
}

static struct vfs_vnode_ops pipe_ops = {
    .stream = 1, .read = pipe_read, .write = pipe_write, .close = pipe_close, .stat = pipe_stat};

int pipe_is_pipe(const struct vfs_vnode *node)
{
    return node && node->ops == &pipe_ops;
}

int pipe_create(int pipefd[2])
{
    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    struct pipe *pipe = (struct pipe *)heap_malloc(sizeof(struct pipe));
    if (!pipe) {
        return -ENOMEM;
    }

    memset(pipe, 0, sizeof(struct pipe));
    pipe->buffer = pmm_alloc_pages_nozero(PIPE_CAPACITY / PAGE_SIZE);
    if (!pipe->buffer) {
        heap_free(pipe);
        return -ENOMEM;
    }
    pipe->readers = 1;
    pipe->writers = 1;
    wq_init(&pipe->read_wq);
    wq_init(&pipe->write_wq);

    struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
    if (!node) {
        pipe_free(pipe);
        return -ENOMEM;
    }

    memset(node, 0, sizeof(struct vfs_vnode));
    // The VFS has no FIFO type; pipe_stat reports one, and the syscalls refuse to seek it.
    node->type = VFS_VNODE_TYPE_REGULAR;
    node->ops = &pipe_ops;
    node->internal_info = pipe;
    atomic_set(&node->refcount, 2);

    struct vfs_file *f_read = vfs_file_alloc();
    struct vfs_file *f_write = vfs_file_alloc();

    if (!f_read || !f_write) {
        // No vnode attached yet, so these just free the objects.
        vfs_file_put(f_read);
        vfs_file_put(f_write);
        slab_free(node);
        pipe_free(pipe);
        return -ENOMEM;
    }

    f_read->node = node;
    f_read->flags = O_RDONLY;

    f_write->node = node;
    f_write->flags = O_WRONLY;

    int fd_r = -1, fd_w = -1;
    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);

    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (!p->fd_table[i]) {
            if (fd_r == -1) {
                fd_r = i;
            } else if (fd_w == -1) {
                fd_w = i;
                break;
            }
        }
    }

    if (fd_r != -1 && fd_w != -1) {
        p->fd_table[fd_r] = f_read;
        p->fd_flags[fd_r] = 0;
        p->fd_table[fd_w] = f_write;
        p->fd_flags[fd_w] = 0;
    }
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    if (fd_r == -1 || fd_w == -1) {
        // Both ends are attached, so releasing them runs pipe_close and frees the pipe and node.
        vfs_file_put(f_read);
        vfs_file_put(f_write);
        return -ENFILE;
    }

    pipefd[0] = fd_r;
    pipefd[1] = fd_w;

    return 0;
}
