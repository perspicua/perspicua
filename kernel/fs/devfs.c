/*
 * devfs.c - Implementation of the Device Filesystem.
 */

#include "fs/devfs.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/lock.h"
#include "core/tty.h"
#include "fs/vfs.h"
#include "mm/heap.h"
#include "mm/slab.h"
#include "panic.h"

struct devfs_node {
    char name[32];
    struct vfs_vnode *vnode;
    struct devfs_node *next;
};

static struct vfs_vnode *devfs_root_vnode = NULL;
static struct devfs_node *devfs_devices = NULL;
static spinlock_t devfs_lock = SPINLOCK_INIT;

extern struct tty console_tty;

static struct vfs_vnode *devfs_root_lookup(struct vfs_vnode *dir, const char *filename)
{
    if (dir != devfs_root_vnode) {
        return NULL;
    }

    unsigned long fdflags = spin_lock_irqsave(&devfs_lock);
    struct devfs_node *curr = devfs_devices;
    while (curr) {
        if (strcmp(curr->name, filename) == 0) {
            struct vfs_vnode *node = curr->vnode;
            atomic_inc(&node->refcount);
            spin_unlock_irqrestore(&devfs_lock, fdflags);
            return node;
        }
        curr = curr->next;
    }
    spin_unlock_irqrestore(&devfs_lock, fdflags);

    return NULL;
}

static int devfs_root_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    struct dirent *dirent_buf = (struct dirent *)buffer;
    size_t max_entries = count / sizeof(struct dirent);
    int entries_read = 0;
    uint32_t current_idx = 0;

    unsigned long fdflags = spin_lock_irqsave(&devfs_lock);
    struct devfs_node *curr = devfs_devices;

    while (curr && current_idx < (uint32_t)file->offset) {
        curr = curr->next;
        current_idx++;
    }

    while (curr && entries_read < (int)max_entries) {
        struct dirent *ent = &dirent_buf[entries_read];
        strncpy(ent->d_name, curr->name, 255);
        ent->d_name[255] = '\0';
        ent->d_ino = 0;
        file->offset++;
        entries_read++;
        curr = curr->next;
    }
    spin_unlock_irqrestore(&devfs_lock, fdflags);

    return entries_read;
}

static int devfs_tty_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    (void)offset; // A terminal has no position.

    struct tty *tty = (struct tty *)file->node->internal_info;
    return tty_read(tty, file, (char *)buffer, size);
}

static int devfs_tty_write(struct vfs_file *file, const void *buffer, size_t size,
                           vfs_off_t *offset)
{
    (void)offset; // A terminal has no position.

    struct tty *tty = (struct tty *)file->node->internal_info;
    return tty_write(tty, (const char *)buffer, size);
}

static struct vfs_vnode_ops devfs_root_ops = {.lookup = devfs_root_lookup,
                                              .readdir = devfs_root_readdir};

struct vfs_vnode_ops devfs_tty_ops = {
    .read = devfs_tty_read, .write = devfs_tty_write, .stream = 1};

static int devfs_null_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    (void)file;
    (void)buffer;
    (void)size;
    (void)offset;
    return 0;
}

static int devfs_null_write(struct vfs_file *file, const void *buffer, size_t size,
                            vfs_off_t *offset)
{
    (void)file;
    (void)buffer;
    (void)offset;
    return (int)size;
}

static struct vfs_vnode_ops devfs_null_ops = {
    .read = devfs_null_read, .write = devfs_null_write, .stream = 1};

void devfs_unregister_device(const char *name)
{
    unsigned long flags = spin_lock_irqsave(&devfs_lock);
    struct devfs_node **pp = &devfs_devices;
    while (*pp && strcmp((*pp)->name, name) != 0) {
        pp = &(*pp)->next;
    }
    struct devfs_node *gone = *pp;
    if (gone) {
        *pp = gone->next;
    }
    spin_unlock_irqrestore(&devfs_lock, flags);

    if (gone) {
        vfs_vnode_put(gone->vnode);
        slab_free(gone);
    }
}

int devfs_register_device(const char *name, struct vfs_vnode_ops *ops, void *internal_info)
{
    struct vfs_vnode *node = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
    if (!node) {
        return -ENOMEM;
    }

    // slab_alloc does not zero, and name[] is 256 bytes of recycled heap.
    memset(node, 0, sizeof(*node));
    node->type = VFS_VNODE_TYPE_DEVICE;
    node->ops = ops;
    node->internal_info = internal_info;
    node->parent = devfs_root_vnode;
    atomic_set(&node->refcount, 1);

    struct devfs_node *dev_node = (struct devfs_node *)slab_alloc(sizeof(struct devfs_node));
    if (!dev_node) {
        slab_free(node);
        return -ENOMEM;
    }

    strncpy(dev_node->name, name, 31);
    dev_node->name[31] = '\0';
    dev_node->vnode = node;

    unsigned long fdflags = spin_lock_irqsave(&devfs_lock);
    if (node->parent) {
        atomic_inc(&node->parent->refcount);
    }
    dev_node->next = devfs_devices;
    devfs_devices = dev_node;
    spin_unlock_irqrestore(&devfs_lock, fdflags);

    return 0;
}

static const struct vfs_fs devfs_type = {.name = "devfs"};

int devfs_mount(const char *path)
{
    return vfs_mount(path, &devfs_type, NULL, devfs_root_vnode);
}

void devfs_init(void)
{
    devfs_root_vnode = (struct vfs_vnode *)slab_alloc(sizeof(struct vfs_vnode));
    if (!devfs_root_vnode) {
        PANIC("devfs: root allocation failed");
    }

    memset(devfs_root_vnode, 0, sizeof(*devfs_root_vnode));
    devfs_root_vnode->type = VFS_VNODE_TYPE_DIR;
    devfs_root_vnode->ops = &devfs_root_ops;
    atomic_set(&devfs_root_vnode->refcount, 1);

    if (devfs_register_device("console", &devfs_tty_ops, &console_tty) != 0) {
        PANIC("devfs: console registration failed");
    }
    if (devfs_register_device("null", &devfs_null_ops, NULL) != 0) {
        PANIC("devfs: null registration failed");
    }

    pr_info("devfs: Device File System initialized\n");
}
