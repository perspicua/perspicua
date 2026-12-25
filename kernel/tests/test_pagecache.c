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
#include "fs/vfs.h"
#include "mm/pmm.h"
#include "mm/slab.h"

#define RAM_BLOCK_SIZE 512
// Two whole pages of eight blocks and a partial third, so the device's end falls inside a page.
#define RAM_BLOCKS 20

static uint8_t ram[RAM_BLOCKS * RAM_BLOCK_SIZE];
static int ram_reads;
static int ram_writes_fail;
// A block whose reads fail, as a bad sector on a card does; -1 for none.
static long ram_bad_block = -1;

static int ram_read_blocks(struct block_device *dev, void *buffer, size_t start_block,
                           size_t num_blocks)
{
    (void)dev;
    if (start_block + num_blocks > RAM_BLOCKS) {
        return -EINVAL; // The cache must never ask for blocks past the end.
    }
    if (ram_bad_block >= 0 && (size_t)ram_bad_block >= start_block
        && (size_t)ram_bad_block < start_block + num_blocks) {
        return -EIO;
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

static void ram_submit(struct block_request *req)
{
    block_complete(req, req->op == BLOCK_READ
                            ? ram_read_blocks(req->dev, req->buffer, req->first, req->count)
                            : ram_write_blocks(req->dev, req->buffer, req->first, req->count));
}

static struct block_device ram_dev = {
    .name = "pcram",
    .block_count = RAM_BLOCKS,
    .block_size = RAM_BLOCK_SIZE,
    .submit = ram_submit,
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

// A file nothing backs: write_page only counts, so a test sees any writeback the cache starts.
static int file_writebacks;

static int count_write_page(struct vfs_vnode *node, size_t page_index, void *data,
                            size_t valid_bytes)
{
    (void)node;
    (void)page_index;
    (void)data;
    (void)valid_bytes;
    file_writebacks++;
    return 0;
}

static struct vfs_vnode_ops counting_ops = {.write_page = count_write_page};

// Adds a page of value to node at page_index and releases the pin; returns whether it took.
static int add_filled_page(struct vfs_vnode *node, size_t page_index, uint8_t value)
{
    uint8_t *page = pmm_alloc_page();
    if (!page) {
        return 0;
    }
    memset(page, value, PAGE_SIZE);
    if (pagecache_add_page(node, page_index, page) != 0) {
        pmm_free_pages(page);
        return 0;
    }
    pagecache_put_page(node, page_index);
    return 1;
}

// Whether node's page page_index is cached and holds value in bytes [from, to).
static int page_holds(struct vfs_vnode *node, size_t page_index, size_t from, size_t to,
                      uint8_t value)
{
    uint8_t *data = pagecache_get_page(node, page_index);
    if (!data) {
        return 0;
    }
    int same = 1;
    for (size_t i = from; same && i < to; i++) {
        same = data[i] == value;
    }
    pagecache_put_page(node, page_index);
    return same;
}

static void test_file_pages(void)
{
    static struct vfs_vnode dirty_file = {
        .ops = &counting_ops, .internal_info = (void *)0xd1, .refcount = ATOMIC_INIT(1)};
    static struct vfs_vnode filler = {.ops = &counting_ops, .internal_info = (void *)0xf1};
    file_writebacks = 0;

    // Eviction never writes back: a dirty page outlives a cache's worth of newer pages.
    {
        int added = add_filled_page(&dirty_file, 0, 0xD7);
        pagecache_mark_dirty(&dirty_file, 0);
        int filled = 1;
        for (size_t i = 0; filled && i < PAGECACHE_MAX_PAGES + 8; i++) {
            filled = add_filled_page(&filler, i, 0x11);
        }
        TEST_ASSERT("file: the pages went in", added && filled);
        TEST_ASSERT("file: a dirty page is never evicted",
                    page_holds(&dirty_file, 0, 0, PAGE_SIZE, 0xD7));
        TEST_ASSERT_EQ("file: eviction writes nothing back", file_writebacks, 0);
        TEST_ASSERT("file: clean pages are evicted to make room",
                    pagecache_get_page(&filler, 0) == NULL);
        pagecache_discard(&counting_ops, filler.internal_info);
        TEST_ASSERT_EQ("file: sync writes the dirty page back", pagecache_sync(), 1);
        pagecache_discard(&counting_ops, dirty_file.internal_info);
    }

    // Truncate fits the pages to the new end and writes nothing back.
    {
        file_writebacks = 0;
        int added = add_filled_page(&dirty_file, 0, 0xA0) && add_filled_page(&dirty_file, 1, 0xA1)
                    && add_filled_page(&dirty_file, 2, 0xA2);
        pagecache_mark_dirty(&dirty_file, 0);
        pagecache_truncate(&dirty_file, PAGE_SIZE + 100);
        TEST_ASSERT("truncate: the pages went in", added);
        TEST_ASSERT("truncate: a page before the end is untouched, dirty or not",
                    page_holds(&dirty_file, 0, 0, PAGE_SIZE, 0xA0));
        TEST_ASSERT("truncate: the last page keeps its bytes up to the end, zeros after",
                    page_holds(&dirty_file, 1, 0, 100, 0xA1)
                        && page_holds(&dirty_file, 1, 100, PAGE_SIZE, 0x00));
        TEST_ASSERT("truncate: a page past the end is dropped",
                    pagecache_get_page(&dirty_file, 2) == NULL);
        TEST_ASSERT_EQ("truncate: writes nothing back", file_writebacks, 0);
        pagecache_clear_dirty(&dirty_file, 0);
        pagecache_discard(&counting_ops, dirty_file.internal_info);
    }
}

// A file whose last descriptor closes while sync is writing its page.
static int closing_released;
static int closing_released_early;

static void closing_release(struct vfs_vnode *node)
{
    closing_released++;
    pagecache_discard(node->ops, node->internal_info);
}

static int closing_write_page(struct vfs_vnode *node, size_t page_index, void *data,
                              size_t valid_bytes)
{
    (void)page_index;
    (void)data;
    (void)valid_bytes;
    vfs_vnode_put(node);
    closing_released_early = closing_released;
    return 0;
}

static void test_sync_against_close(void)
{
    static struct vfs_vnode_ops closing_ops = {.write_page = closing_write_page,
                                               .release = closing_release};
    void *id = (void *)0xc1;
    struct vfs_vnode *node = slab_alloc(sizeof(*node));
    TEST_ASSERT("sync: a vnode to close", node != NULL);
    if (!node) {
        return;
    }
    memset(node, 0, sizeof(*node));
    node->ops = &closing_ops;
    node->internal_info = id;
    atomic_set(&node->refcount, 1);

    TEST_ASSERT("sync: the page went in", add_filled_page(node, 0, 0xC1));
    pagecache_mark_dirty(node, 0);
    TEST_ASSERT_EQ("sync: writes a file closed under it", pagecache_sync(), 1);
    TEST_ASSERT_EQ("sync: the vnode outlives the write", closing_released_early, 0);
    TEST_ASSERT_EQ("sync: and is freed after it", closing_released, 1);

    struct vfs_vnode probe = {.ops = &closing_ops, .internal_info = id};
    TEST_ASSERT("sync: no page of the freed file stays cached",
                pagecache_get_page(&probe, 0) == NULL);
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

    // A bad block fails only the reads that include it, not its neighbours in the page.
    {
        fill_ram();
        pagecache_drop_device(&ram_dev);
        ram_bad_block = 3;
        int good = pagecache_read_blocks(&ram_dev, buf, 5, 1);
        int bad = pagecache_read_blocks(&ram_dev, buf + RAM_BLOCK_SIZE, 3, 1);
        ram_bad_block = -1;
        TEST_ASSERT("bad block: a neighbour in its page still reads",
                    good == 0 && block_is(buf, 6));
        TEST_ASSERT_EQ("bad block: the bad block itself fails", bad, -EIO);
    }

    pagecache_drop_device(&ram_dev);
    test_file_pages();
    test_sync_against_close();
    TEST_SUITE_END("Page Cache");
}
