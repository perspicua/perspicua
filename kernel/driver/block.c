/*
 * block.c - The block-device registry, the range check on every request, and /dev access.
 */

#include "driver/block.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "fs/vfs.h"
#include "fs/devfs.h"
#include "fs/pagecache.h"
#include "mm/slab.h"

#define BLOCK_MAX_DEVICES 8

// The driver's own transfer calls, which block_device_register puts behind the range check.
struct block_driver_ops {
    int (*read_blocks)(struct block_device *dev, void *buffer, size_t start_block,
                       size_t num_blocks);
    int (*write_blocks)(struct block_device *dev, const void *buffer, size_t start_block,
                        size_t num_blocks);
};

int block_request_in_range(const struct block_device *dev, size_t start_block, size_t num_blocks)
{
    return start_block <= dev->block_count && num_blocks <= dev->block_count - start_block;
}

#ifdef CONFIG_TESTS
unsigned long block_test_reads;
#endif

static int checked_read_blocks(struct block_device *dev, void *buffer, size_t start_block,
                               size_t num_blocks)
{
    if (!block_request_in_range(dev, start_block, num_blocks)) {
        return -EIO;
    }
#ifdef CONFIG_TESTS
    __atomic_fetch_add(&block_test_reads, 1, __ATOMIC_RELAXED);
#endif
    struct block_driver_ops *ops = (struct block_driver_ops *)dev->private_data;
    return ops->read_blocks(dev, buffer, start_block, num_blocks);
}

static int checked_write_blocks(struct block_device *dev, const void *buffer, size_t start_block,
                                size_t num_blocks)
{
    if (!block_request_in_range(dev, start_block, num_blocks)) {
        return -EIO;
    }
    struct block_driver_ops *ops = (struct block_driver_ops *)dev->private_data;
    return ops->write_blocks(dev, buffer, start_block, num_blocks);
}

static struct block_device *devices[BLOCK_MAX_DEVICES];
static size_t nr_devices = 0;

static int block_device_vfs_read(struct vfs_file *file, void *buffer, size_t size,
                                 vfs_off_t *offset)
{
    struct block_device *dev = (struct block_device *)file->node->internal_info;

    // Enforce block-aligned offsets and sizes
    if (*offset % dev->block_size != 0 || size % dev->block_size != 0) {
        return -EINVAL;
    }

    size_t start_block = (size_t)(*offset / dev->block_size);
    size_t num_blocks = size / dev->block_size;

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

    if (nr_devices >= BLOCK_MAX_DEVICES) {
        pr_err("block: registration failed: table full\n");
        return;
    }

    struct block_driver_ops *ops = slab_alloc(sizeof(*ops));
    if (!ops) {
        pr_err("block: OOM registering /dev/%s\n", dev->name);
        return;
    }
    ops->read_blocks = dev->read_blocks;
    ops->write_blocks = dev->write_blocks;

    dev->private_data = ops;
    dev->read_blocks = checked_read_blocks;
    dev->write_blocks = checked_write_blocks;

    devices[nr_devices++] = dev;

    if (devfs_register_device(dev->name, &block_device_vfs_ops, dev) != 0) {
        pr_err("block: failed to register /dev/%s\n", dev->name);
    }

    pr_info("block: registered /dev/%s, %zu blocks of %zu bytes\n", dev->name, dev->block_count,
            dev->block_size);
}

struct block_device *block_device_lookup(const char *name)
{
    if (!name) {
        return NULL;
    }

    for (size_t i = 0; i < nr_devices; i++) {
        if (devices[i] && strcmp(name, devices[i]->name) == 0) {
            return devices[i];
        }
    }

    return NULL;
}
