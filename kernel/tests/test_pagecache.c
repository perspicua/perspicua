/*
 * test_pagecache.c - Device pages in the page cache: hits, the device's end, write-through,
 * and a write racing a fill.
 */

#include "test.h"

#include <stddef.h>
#include <stdint.h>

#include "string.h"

#include "uapi/errno.h"

#include "driver/block.h"
#include "fs/pagecache.h"

#define RAM_BLOCK_SIZE 512
// Two whole pages of eight blocks and a partial third, so the device's end falls inside a page.
#define RAM_BLOCKS 20

static uint8_t ram[RAM_BLOCKS * RAM_BLOCK_SIZE];
static int ram_reads;
static int ram_writes_fail;

static int ram_read_blocks(struct block_device *dev, void *buffer, size_t start_block,
                           size_t num_blocks)
{
    (void)dev;
    if (start_block + num_blocks > RAM_BLOCKS) {
        return -EINVAL; // The cache must never ask for blocks past the end.
    }
    ram_reads++;
    memcpy(buffer, ram + start_block * RAM_BLOCK_SIZE, num_blocks * RAM_BLOCK_SIZE);
    return 0;
}

static int ram_write_blocks(struct block_device *dev, const void *buffer, size_t start_block,
                            size_t num_blocks)
{
    (void)dev;
    if (ram_writes_fail) {
        return -EIO;
    }
    memcpy(ram + start_block * RAM_BLOCK_SIZE, buffer, num_blocks * RAM_BLOCK_SIZE);
    return 0;
}

static struct block_device ram_dev = {
    .name = "pcram",
    .block_count = RAM_BLOCKS,
    .block_size = RAM_BLOCK_SIZE,
    .read_blocks = ram_read_blocks,
    .write_blocks = ram_write_blocks,
    .present = 1,
};

// Every byte of block b is b + 1, so a block read from the wrong place shows.
static void fill_ram(void)
{
    for (size_t b = 0; b < RAM_BLOCKS; b++) {
        memset(ram + b * RAM_BLOCK_SIZE, (int)(b + 1), RAM_BLOCK_SIZE);
    }
}

static int block_is(const uint8_t *block, uint8_t value)
{
    for (size_t i = 0; i < RAM_BLOCK_SIZE; i++) {
        if (block[i] != value) {
            return 0;
        }
    }
    return 1;
}

static const uint8_t *race_data;
static int race_fired;

static void write_during_fill(struct block_device *dev, size_t first_block)
{
    (void)first_block;
    pagecache_test_before_fill = NULL;
    race_fired = pagecache_write_blocks(dev, race_data, 2, 1) == 0;
}

void test_pagecache(void)
{
    TEST_SUITE_BEGIN("Page Cache");

    static uint8_t buf[3 * RAM_BLOCK_SIZE];
    fill_ram();
    ram_reads = 0;
    ram_writes_fail = 0;

    // A miss reads the whole page once; the rest of that page is then served from memory.
    {
        int first = pagecache_read_blocks(&ram_dev, buf, 1, 1);
        int reads_after_first = ram_reads;
        int second = pagecache_read_blocks(&ram_dev, buf + RAM_BLOCK_SIZE, 6, 1);
        TEST_ASSERT("device: a block reads", first == 0 && block_is(buf, 2));
        TEST_ASSERT_EQ("device: a miss reads the device once", reads_after_first, 1);
        TEST_ASSERT("device: another block of the page is a hit",
                    second == 0 && block_is(buf + RAM_BLOCK_SIZE, 7) && ram_reads == 1);
    }

    // A read across a page boundary gets each block from the right page, in order.
    {
        int rc = pagecache_read_blocks(&ram_dev, buf, 7, 3);
        TEST_ASSERT("device: a read across pages lands in order",
                    rc == 0 && block_is(buf, 8) && block_is(buf + RAM_BLOCK_SIZE, 9)
                        && block_is(buf + 2 * RAM_BLOCK_SIZE, 10));
    }

    // The last page is partial: its blocks read, and nothing past the device's end does.
    {
        TEST_ASSERT("device: the last block reads",
                    pagecache_read_blocks(&ram_dev, buf, RAM_BLOCKS - 1, 1) == 0
                        && block_is(buf, RAM_BLOCKS));
        TEST_ASSERT_EQ("device: a read off the end is refused",
                       pagecache_read_blocks(&ram_dev, buf, RAM_BLOCKS - 1, 2), -EIO);
        TEST_ASSERT_EQ("device: a write off the end is refused",
                       pagecache_write_blocks(&ram_dev, buf, RAM_BLOCKS, 1), -EIO);
    }

    // A write reaches the device before it returns, and the cached copy follows it.
    {
        static uint8_t newer[RAM_BLOCK_SIZE];
        memset(newer, 0xC3, sizeof(newer));
        int reads_before = ram_reads;
        int rc = pagecache_write_blocks(&ram_dev, newer, 3, 1);
        TEST_ASSERT("device: a write reaches the device at once",
                    rc == 0 && block_is(ram + 3 * RAM_BLOCK_SIZE, 0xC3));
        TEST_ASSERT("device: a cached block reads back the write",
                    pagecache_read_blocks(&ram_dev, buf, 3, 1) == 0 && block_is(buf, 0xC3)
                        && ram_reads == reads_before);
    }

    // A write the device refuses leaves the cached copy as the device has it.
    {
        static uint8_t refused[RAM_BLOCK_SIZE];
        memset(refused, 0x99, sizeof(refused));
        ram_writes_fail = 1;
        int rc = pagecache_write_blocks(&ram_dev, refused, 4, 1);
        ram_writes_fail = 0;
        TEST_ASSERT_EQ("device: a failed write reports it", rc, -EIO);
        TEST_ASSERT("device: a failed write leaves the cache alone",
                    pagecache_read_blocks(&ram_dev, buf, 4, 1) == 0 && block_is(buf, 5));
    }

    // Dropping the device's pages sends the next read to the device.
    {
        memset(ram + 5 * RAM_BLOCK_SIZE, 0x5D, RAM_BLOCK_SIZE); // behind the cache's back
        pagecache_drop_device(&ram_dev);
        int reads_before = ram_reads;
        int rc = pagecache_read_blocks(&ram_dev, buf, 5, 1);
        TEST_ASSERT("device: after a drop, a read reaches the device",
                    rc == 0 && block_is(buf, 0x5D) && ram_reads == reads_before + 1);
    }

    // A write that lands while a read is at the device is not undone by that read's fill.
    {
        static uint8_t raced[RAM_BLOCK_SIZE];
        memset(raced, 0xE7, sizeof(raced));
        fill_ram();
        pagecache_drop_device(&ram_dev);
        race_data = raced;
        race_fired = 0;
        pagecache_test_before_fill = write_during_fill;
        int first = pagecache_read_blocks(&ram_dev, buf, 2, 1);
        pagecache_test_before_fill = NULL;
        int second = pagecache_read_blocks(&ram_dev, buf, 2, 1);
        TEST_ASSERT("race: the write landed inside the read", first == 0 && race_fired);
        TEST_ASSERT("race: the next read sees the write", second == 0 && block_is(buf, 0xE7));
    }

    pagecache_drop_device(&ram_dev);
    TEST_SUITE_END("Page Cache");
}
