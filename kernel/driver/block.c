/*
 * block.c - The block-device registry, requests and their in-flight lists, and /dev access.
 */

#include "driver/block.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/lockdep.h"
#include "core/timer.h"
#include "fs/vfs.h"
#include "fs/devfs.h"
#include "fs/pagecache.h"
#include "mm/failinject.h"

#define BLOCK_MAX_DEVICES 8

int block_request_in_range(const struct block_device *dev, size_t start_block, size_t num_blocks)
{
    return start_block <= dev->block_count && num_blocks <= dev->block_count - start_block;
}

#ifdef CONFIG_TESTS
unsigned long block_test_reads;
static struct fail_arming block_fail;

unsigned long block_test_fail_nth(unsigned long n)
{
    return fail_arm(&block_fail, n);
}
#endif

void block_submit(struct block_request *req)
{
    struct block_device *dev = req->dev;
    req->done = 0;
    req->submitted = timer_ticks();
    req->next = NULL;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    struct block_request *last = dev->in_flight;
    while (last && last->next) {
        last = last->next;
    }
    req->prev = last;
    *(last ? &last->next : &dev->in_flight) = req;
    spin_unlock_irqrestore(&dev->lock, flags);

    if (!block_request_in_range(dev, req->first, req->count)) {
        block_complete(req, -EIO);
        return;
    }
#ifdef CONFIG_TESTS
    if (fail_fire(&block_fail)) {
        block_complete(req, -EIO);
        return;
    }
    if (req->op == BLOCK_READ) {
        __atomic_fetch_add(&block_test_reads, 1, __ATOMIC_RELAXED);
    }
#endif
    dev->submit(req);
}

void block_complete(struct block_request *req, int status)
{
    struct block_device *dev = req->dev;

    unsigned long flags = spin_lock_irqsave(&dev->lock);
    *(req->prev ? &req->prev->next : &dev->in_flight) = req->next;
    if (req->next) {
        req->next->prev = req->prev;
    }
    spin_unlock_irqrestore(&dev->lock, flags);

    req->status = status;
    __atomic_store_n(&req->done, 1, __ATOMIC_RELEASE);
    // req may be gone by now: its owner is free to return.
    wq_wake_all(&dev->completed);
}

int block_wait(struct block_request *req)
{
    lockdep_might_sleep();
    if (!__atomic_load_n(&req->done, __ATOMIC_ACQUIRE)) {
        wq_wait_event(&req->dev->completed, __atomic_load_n(&req->done, __ATOMIC_ACQUIRE));
    }
    return req->status;
}

static int submit_and_wait(struct block_device *dev, enum block_op op, void *buffer, size_t first,
                           size_t count)
{
    struct block_request req = {
        .dev = dev, .op = op, .first = first, .count = count, .buffer = buffer};
    block_submit(&req);
    return block_wait(&req);
}

int block_read(struct block_device *dev, void *buffer, size_t first, size_t count)
{
    return submit_and_wait(dev, BLOCK_READ, buffer, first, count);
}

int block_write(struct block_device *dev, const void *buffer, size_t first, size_t count)
{
    return submit_and_wait(dev, BLOCK_WRITE, (void *)(uintptr_t)buffer, first, count);
}

static struct block_device *devices[BLOCK_MAX_DEVICES];
static size_t nr_devices = 0;
static spinlock_t devices_lock = SPINLOCK_INIT;

static int block_device_vfs_read(struct vfs_file *file, void *buffer, size_t size,
                                 vfs_off_t *offset)
{
    struct block_device *dev = (struct block_device *)file->node->internal_info;

    // Enforce block-aligned offsets and sizes
    if (*offset % dev->block_size != 0 || size % dev->block_size != 0) {
        return -EINVAL;
    }

    size_t start_block = (size_t)(*offset / dev->block_size);
    if (start_block >= dev->block_count) {
        return 0;
    }
    size_t num_blocks = size / dev->block_size;
    if (num_blocks > dev->block_count - start_block) {
        num_blocks = dev->block_count - start_block;
        size = num_blocks * dev->block_size;
    }

    // Through the page cache, so raw access and a mounted filesystem see the same bytes.
    int res = pagecache_read_blocks(dev, buffer, start_block, num_blocks);
    if (res == 0) {
        *offset += (vfs_off_t)size;
        return (int)size;
    }

    return res;
}

static int block_device_vfs_write(struct vfs_file *file, const void *buffer, size_t size,
                                  vfs_off_t *offset)
{
    struct block_device *dev = (struct block_device *)file->node->internal_info;

    if (*offset % dev->block_size != 0 || size % dev->block_size != 0) {
        return -EINVAL;
    }

    size_t start_block = (size_t)(*offset / dev->block_size);
    size_t num_blocks = size / dev->block_size;

    int res = pagecache_write_blocks(dev, buffer, start_block, num_blocks);
    if (res == 0) {
        *offset += (vfs_off_t)size;
        return (int)size;
    }

    return res;
}

// Operation mapping for devfs registration
static struct vfs_vnode_ops block_device_vfs_ops = {
    .read = block_device_vfs_read, .write = block_device_vfs_write, .lookup = NULL, .close = NULL};

void block_device_register(struct block_device *dev)
{
    if (!dev) {
        return;
    }

    unsigned long flags = spin_lock_irqsave(&devices_lock);
    int full = nr_devices >= BLOCK_MAX_DEVICES;
    if (!full) {
        devices[nr_devices++] = dev;
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    if (full) {
        pr_err("block: registration failed: table full\n");
        return;
    }

    if (devfs_register_device(dev->name, &block_device_vfs_ops, dev) != 0) {
        pr_err("block: failed to register /dev/%s\n", dev->name);
    }

    pr_info("block: registered /dev/%s, %zu blocks of %zu bytes\n", dev->name, dev->block_count,
            dev->block_size);
}

void block_device_unregister(struct block_device *dev)
{
    unsigned long flags = spin_lock_irqsave(&devices_lock);
    size_t i = 0;
    while (i < nr_devices && devices[i] != dev) {
        i++;
    }
    int found = i < nr_devices;
    for (; i + 1 < nr_devices; i++) {
        devices[i] = devices[i + 1];
    }
    nr_devices -= (size_t)found;
    spin_unlock_irqrestore(&devices_lock, flags);

    if (found) {
        devfs_unregister_device(dev->name);
        pagecache_drop_device(dev);
    }
}

struct block_device *block_device_lookup(const char *name)
{
    struct block_device *found = NULL;
    unsigned long flags = spin_lock_irqsave(&devices_lock);
    for (size_t i = 0; name && !found && i < nr_devices; i++) {
        if (strcmp(name, devices[i]->name) == 0) {
            found = devices[i];
        }
    }
    spin_unlock_irqrestore(&devices_lock, flags);
    return found;
}

int block_in_flight(size_t index, const char **name, struct block_flight *out, size_t max)
{
    unsigned long table_flags = spin_lock_irqsave(&devices_lock);
    struct block_device *dev = index < nr_devices ? devices[index] : NULL;
    spin_unlock_irqrestore(&devices_lock, table_flags);
    if (!dev) {
        return -ENOENT;
    }
    *name = dev->name;

    int n = 0;
    unsigned long flags = spin_lock_irqsave(&dev->lock);
    for (const struct block_request *r = dev->in_flight; r; r = r->next, n++) {
        if ((size_t)n < max) {
            out[n] = (struct block_flight){
                .op = r->op, .first = r->first, .count = r->count, .submitted = r->submitted};
        }
    }
    spin_unlock_irqrestore(&dev->lock, flags);
    return n;
}
