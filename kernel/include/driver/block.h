/*
 * block.h - Block devices and the requests made of them. Caching is the page cache's
 * (fs/pagecache.h).
 */

#ifndef PERSPICUA_DRIVER_BLOCK_H
#define PERSPICUA_DRIVER_BLOCK_H

#include <stddef.h>
#include <stdint.h>

#include "core/lock.h"
#include "sched/wait.h"

struct block_device;

enum block_op {
    BLOCK_READ,
    BLOCK_WRITE,
};

/*
 * struct block_request - One transfer, on its device's in-flight list from submit to completion.
 *
 * The submitter fills the first group and keeps the request and buffer until block_wait returns.
 */
struct block_request {
    struct block_device *dev;
    enum block_op op;
    size_t first;
    size_t count;
    void *buffer;

    int status;
    int done;           // set last: the driver has finished with the request
    uint64_t submitted; // timer ticks
    struct block_request *prev;
    struct block_request *next;
};

/*
 * struct block_device - Represents a generic storage unit.
 */
struct block_device {
    char name[64];
    size_t block_count;
    size_t block_size;

    // The driver's: starts a request that lies inside the device, and sees that
    // block_complete is called for it, before it returns or later. May sleep.
    void (*submit)(struct block_request *req);

    int present;

    spinlock_t lock; // guards in_flight
    struct block_request *in_flight;
    struct wait_queue completed;
};

// Whether [start_block, start_block + num_blocks) lies wholly inside the device. Block numbers
// are often worked out from what is on the disk, which is untrusted.
int block_request_in_range(const struct block_device *dev, size_t start_block, size_t num_blocks);

// The one way to a device's driver. A request that leaves the device fails with -EIO without
// reaching it.
void block_submit(struct block_request *req);

// Called by the driver when it is done with a request, from any context.
void block_complete(struct block_request *req, int status);

// Sleeps until the request completes and returns its status.
int block_wait(struct block_request *req);

// Submit and wait.
int block_read(struct block_device *dev, void *buffer, size_t first, size_t count);
int block_write(struct block_device *dev, const void *buffer, size_t first, size_t count);

/*
 * struct block_flight - A copy of what a request in flight asks for.
 */
struct block_flight {
    enum block_op op;
    size_t first;
    size_t count;
    uint64_t submitted;
};

// Copies up to max requests in flight on the index-th registered device to out, oldest first.
// Returns how many there are, or -ENOENT past the last device.
int block_in_flight(size_t index, const char **name, struct block_flight *out, size_t max);

// dev and its name must stay in place for good: a mounted filesystem or an open file may go on
// submitting requests after block_device_unregister, for the driver to refuse.
void block_device_register(struct block_device *dev);
void block_device_unregister(struct block_device *dev);

struct block_device *block_device_lookup(const char *name);

#ifdef CONFIG_TESTS
// Read requests handed to a driver since boot.
extern unsigned long block_test_reads;

// Fails the calling task's nth request from now with -EIO instead of handing it to the driver; 0
// disarms. Returns what was left of the previous arming.
unsigned long block_test_fail_nth(unsigned long n);
#endif

#endif // PERSPICUA_DRIVER_BLOCK_H
