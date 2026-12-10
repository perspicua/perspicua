/*
 * block.h - Block devices: the registry and the range check on every request. Caching is
 * the page cache's (fs/pagecache.h).
 */

#ifndef PERSPICUA_DRIVER_BLOCK_H
#define PERSPICUA_DRIVER_BLOCK_H

#include <stddef.h>

/*
 * struct block_device - Represents a generic storage unit.
 *
 * Provides a unified abstraction for hardware-specific block operations
 * (read/write).
 */
struct block_device {
    char name[64];
    size_t block_count;
    size_t block_size;

    int (*read_blocks)(struct block_device *dev, void *buffer, size_t start_block,
                       size_t num_blocks);
    int (*write_blocks)(struct block_device *dev, const void *buffer, size_t start_block,
                        size_t num_blocks);

    int present;
    void *private_data;
};

// Whether [start_block, start_block + num_blocks) lies wholly inside the device. Block numbers
// are often worked out from what is on the disk, which is untrusted.
int block_request_in_range(const struct block_device *dev, size_t start_block, size_t num_blocks);

// Wraps the device's read_blocks and write_blocks: from then on a request that does not lie
// wholly inside the device fails with -EIO before it reaches the driver.
void block_device_register(struct block_device *dev);

struct block_device *block_device_lookup(const char *name);

#ifdef CONFIG_TESTS
// Reads that reached a registered device's driver since boot.
extern unsigned long block_test_reads;
#endif

#endif // PERSPICUA_DRIVER_BLOCK_H
