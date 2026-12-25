/*
 * pagecache.c - The one cache of disk contents: file pages and block-device pages.
 *
 * Every entry is a 4 KB page owned either by a file or by a block device, keyed by
 * (owner ops, owner id, page index), on one hash and one LRU, under one capacity:
 *   - A file page holds 4 KB of a file's contents. The filesystem fills it, it may be dirty,
 *     and only pagecache_writeback, pagecache_sync and pagecache_invalidate write it back,
 *     through the vnode's write_page. Eviction and truncation never do.
 *   - A device page holds PAGE_SIZE / block_size consecutive blocks of a device, for a
 *     filesystem's own structures (FAT, directories) and for raw /dev access. Writes go to
 *     the device first and then update the page, so a device page is never dirty and the
 *     device always holds the newest bytes.
 * A page handed out by pagecache_get_page or pagecache_add_page is pinned, and nothing
 * evicts or frees a pinned page.
 */

#include "fs/pagecache.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "driver/block.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "core/lock.h"

#define PAGECACHE_HASH_SIZE 2048

struct page_cache_entry {
    // Who owns the page. For a file page, vnode is the one that added it and is used to
    // write it back; NULL once that vnode is freed. Always NULL for a device page.
    void *owner_ops;
    void *owner_id;
    struct vfs_vnode *vnode;
    size_t page_index;
    void *data;
    int dirty;
    int pincount;
    struct page_cache_entry *next;
    struct page_cache_entry *lru_next;
    struct page_cache_entry *lru_prev;
};

// The owner_ops of every device page; the device itself is the owner_id.
static const char device_owner;
#define DEVICE_OWNER ((void *)&device_owner)

static struct page_cache_entry *hash_table[PAGECACHE_HASH_SIZE];
static struct page_cache_entry *lru_head = NULL;
static struct page_cache_entry *lru_tail = NULL;
static size_t cache_count = 0;
static spinlock_t pagecache_lock = SPINLOCK_INIT;

// Bumped under the lock by every device write; a device read caches what it read only if
// no write landed while it was at the device.
static unsigned long device_write_gen;

#ifdef CONFIG_TESTS
void (*pagecache_test_before_fill)(struct block_device *dev, size_t first_block);
unsigned long pagecache_test_device_fills;
#endif

static size_t key_hash(void *owner_ops, void *owner_id, size_t page_index)
{
    return ((uintptr_t)owner_ops + (uintptr_t)owner_id + page_index) % PAGECACHE_HASH_SIZE;
}

static void lru_remove(struct page_cache_entry *entry)
{
    if (entry->lru_prev) {
        entry->lru_prev->lru_next = entry->lru_next;
    } else {
        lru_head = entry->lru_next;
    }

    if (entry->lru_next) {
        entry->lru_next->lru_prev = entry->lru_prev;
    } else {
        lru_tail = entry->lru_prev;
    }

    entry->lru_next = entry->lru_prev = NULL;
}

static void lru_add_head(struct page_cache_entry *entry)
{
    entry->lru_next = lru_head;
    entry->lru_prev = NULL;
    if (lru_head) {
        lru_head->lru_prev = entry;
    }
    lru_head = entry;
    if (!lru_tail) {
        lru_tail = entry;
    }
}

// Under the lock. Does not count as a use: callers that use the page move it to the LRU head.
static struct page_cache_entry *find_locked(void *owner_ops, void *owner_id, size_t page_index)
{
    struct page_cache_entry *e = hash_table[key_hash(owner_ops, owner_id, page_index)];
    for (; e; e = e->next) {
        if (e->owner_ops == owner_ops && e->owner_id == owner_id && e->page_index == page_index) {
            return e;
        }
    }
    return NULL;
}

static struct page_cache_entry *find_file_locked(struct vfs_vnode *node, size_t page_index)
{
    return find_locked(node->ops, node->internal_info, page_index);
}

// Under the lock: takes the entry off the hash and the LRU. Nothing can find it afterwards.
static void detach_locked(struct page_cache_entry *entry)
{
    struct page_cache_entry **pp =
        &hash_table[key_hash(entry->owner_ops, entry->owner_id, entry->page_index)];
    while (*pp && *pp != entry) {
        pp = &(*pp)->next;
    }
    if (*pp == entry) {
        *pp = entry->next;
    }
    lru_remove(entry);
    cache_count--;
}

static void free_entry(struct page_cache_entry *entry)
{
    pmm_free_pages(entry->data);
    slab_free(entry);
}

static void free_chain(struct page_cache_entry *doomed)
{
    while (doomed) {
        struct page_cache_entry *next = doomed->next;
        free_entry(doomed);
        doomed = next;
    }
}

/*
 * make_room_locked - Evicts least-recently-used clean, unpinned pages until there is room.
 *
 * Eviction never writes a page back: a dirty page stays until pagecache_writeback or
 * pagecache_sync writes it. Eviction runs inside filesystem calls that hold the
 * filesystem's lock, and starting writeback there would re-enter the filesystem under it.
 * The cap is soft: when every page is pinned or dirty, the cache grows past it.
 */
static void make_room_locked(void)
{
    while (cache_count >= PAGECACHE_MAX_PAGES) {
        struct page_cache_entry *victim = lru_tail;
        while (victim && (victim->pincount != 0 || victim->dirty)) {
            victim = victim->lru_prev;
        }
        if (!victim) {
            return;
        }
        detach_locked(victim);
        free_entry(victim);
    }
}

// Under the lock, with no entry for the key: links a new entry for data at the LRU head.
static int insert_locked(void *owner_ops, void *owner_id, size_t page_index,
                         struct vfs_vnode *vnode, void *data, int pincount)
{
    struct page_cache_entry *entry = slab_alloc(sizeof(*entry));
    if (!entry) {
        return -ENOMEM;
    }

    entry->owner_ops = owner_ops;
    entry->owner_id = owner_id;
    entry->vnode = vnode;
    entry->page_index = page_index;
    entry->data = data;
    entry->dirty = 0;
    entry->pincount = pincount;

    size_t h = key_hash(owner_ops, owner_id, page_index);
    entry->next = hash_table[h];
    hash_table[h] = entry;
    lru_add_head(entry);
    cache_count++;
    return 0;
}

void pagecache_init(void)
{
    pr_info("pagecache: initialized with capacity for %d pages\n", PAGECACHE_MAX_PAGES);
}

// File pages.

void *pagecache_get_page(struct vfs_vnode *node, size_t page_index)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *entry = find_file_locked(node, page_index);
    void *data = NULL;
    if (entry) {
        lru_remove(entry);
        lru_add_head(entry);
        entry->pincount++; // Held until the caller calls pagecache_put_page
        data = entry->data;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
    return data;
}

void pagecache_put_page(struct vfs_vnode *node, size_t page_index)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *entry = find_file_locked(node, page_index);
    if (entry && entry->pincount > 0) {
        entry->pincount--;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
}

int pagecache_add_page(struct vfs_vnode *node, size_t page_index, void *data)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);

    int err = -EEXIST;
    if (!find_file_locked(node, page_index)) {
        make_room_locked();
        // The caller holds a pin until pagecache_put_page.
        err = insert_locked(node->ops, node->internal_info, page_index, node, data, 1);
    }

    spin_unlock_irqrestore(&pagecache_lock, flags);
    return err;
}

void pagecache_mark_dirty(struct vfs_vnode *node, size_t page_index)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *entry = find_file_locked(node, page_index);
    if (entry) {
        entry->dirty = 1;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
}

void pagecache_clear_dirty(struct vfs_vnode *node, size_t page_index)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *entry = find_file_locked(node, page_index);
    if (entry) {
        entry->dirty = 0;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
}

/*
 * write_back_matching - Writes back dirty file pages.
 *
 * With node set, only that file's pages, written through node; with node NULL, every dirty
 * page, through the vnode that added it. Each page is pinned while the lock is dropped for its
 * write, which keeps it and its hash link in place. Returns the number of pages written.
 */
static int write_back_matching(struct vfs_vnode *node)
{
    int pages_written = 0;
    // The last page's vnode. Its put waits until that page is unpinned: a final one discards it.
    struct vfs_vnode *held = NULL;
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);

    for (size_t h = 0; h < PAGECACHE_HASH_SIZE; h++) {
        struct page_cache_entry *curr = hash_table[h];
        while (curr) {
            struct vfs_vnode *writer = node ? node : curr->vnode;
            int wanted =
                curr->dirty && writer && writer->ops && writer->ops->write_page
                && (!node
                    || (curr->owner_ops == node->ops && curr->owner_id == node->internal_info));
            if (!wanted || (!node && !atomic_inc_not_zero(&writer->refcount))) {
                curr = curr->next;
                continue;
            }

            curr->pincount++;
            spin_unlock_irqrestore(&pagecache_lock, flags);
            vfs_vnode_put(held);

            int result = writer->ops->write_page(writer, curr->page_index, curr->data, PAGE_SIZE);

            flags = spin_lock_irqsave(&pagecache_lock);
            if (result >= 0) {
                curr->dirty = 0;
                pages_written++;
            }
            struct page_cache_entry *next = curr->next;
            curr->pincount--;
            curr = next;
            held = node ? NULL : writer;
        }
    }

    spin_unlock_irqrestore(&pagecache_lock, flags);
    vfs_vnode_put(held);
    return pages_written;
}

int pagecache_writeback(struct vfs_vnode *node)
{
    if (!node || !node->ops || !node->ops->write_page) {
        return -EINVAL;
    }
    return write_back_matching(node);
}

int pagecache_sync(void)
{
    return write_back_matching(NULL);
}

/*
 * unhook_matching - Detaches every unpinned page of one owner.
 *
 * Caller holds pagecache_lock. The result is chained through ->next and is off
 * the hash and the LRU, so the caller may write it back with the lock dropped.
 */
static struct page_cache_entry *unhook_matching(void *owner_ops, void *owner_id)
{
    struct page_cache_entry *doomed = NULL;

    for (size_t h = 0; h < PAGECACHE_HASH_SIZE; h++) {
        struct page_cache_entry **pp = &hash_table[h];
        while (*pp) {
            struct page_cache_entry *entry = *pp;

            // Skip other owners' pages and any page currently pinned in use.
            if (entry->owner_ops != owner_ops || entry->owner_id != owner_id
                || entry->pincount != 0) {
                pp = &entry->next;
                continue;
            }

            *pp = entry->next;
            lru_remove(entry);
            cache_count--;

            entry->next = doomed;
            doomed = entry;
        }
    }

    return doomed;
}

void pagecache_invalidate(struct vfs_vnode *node)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *doomed = unhook_matching(node->ops, node->internal_info);
    spin_unlock_irqrestore(&pagecache_lock, flags);

    while (doomed) {
        struct page_cache_entry *next = doomed->next;
        if (doomed->dirty && node->ops && node->ops->write_page) {
            node->ops->write_page(node, doomed->page_index, doomed->data, PAGE_SIZE);
        }
        free_entry(doomed);
        doomed = next;
    }
}

void pagecache_truncate(struct vfs_vnode *node, size_t length)
{
    size_t keep_pages = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t tail = length % PAGE_SIZE;
    struct page_cache_entry *doomed = NULL;

    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    for (size_t h = 0; h < PAGECACHE_HASH_SIZE; h++) {
        struct page_cache_entry **pp = &hash_table[h];
        while (*pp) {
            struct page_cache_entry *entry = *pp;
            if (entry->owner_ops != node->ops || entry->owner_id != node->internal_info) {
                pp = &entry->next;
                continue;
            }

            if (tail != 0 && entry->page_index == keep_pages - 1) {
                // The page the new end falls in: what lies past the end must read as zeros.
                memset((uint8_t *)entry->data + tail, 0, PAGE_SIZE - tail);
            } else if (entry->page_index >= keep_pages && entry->pincount == 0) {
                *pp = entry->next;
                lru_remove(entry);
                cache_count--;
                entry->next = doomed;
                doomed = entry;
                continue;
            }
            pp = &entry->next;
        }
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);

    // No writeback: these pages lie wholly past the file's new end.
    free_chain(doomed);
}

void pagecache_drop_page(struct vfs_vnode *node, size_t page_index)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *entry = find_file_locked(node, page_index);
    if (entry && entry->pincount == 0) {
        detach_locked(entry);
    } else {
        entry = NULL;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);

    if (entry) {
        free_entry(entry);
    }
}

void pagecache_forget_vnode(struct vfs_vnode *node)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);

    for (size_t h = 0; h < PAGECACHE_HASH_SIZE; h++) {
        for (struct page_cache_entry *e = hash_table[h]; e; e = e->next) {
            if (e->vnode == node) {
                e->vnode = NULL;
            }
        }
    }

    spin_unlock_irqrestore(&pagecache_lock, flags);
}

void pagecache_discard(void *fs_ops, void *file_id)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    struct page_cache_entry *doomed = unhook_matching(fs_ops, file_id);
    spin_unlock_irqrestore(&pagecache_lock, flags);

    // No writeback: the file these belong to no longer exists.
    free_chain(doomed);
}

// Device pages.

static size_t blocks_per_page(const struct block_device *dev)
{
    return PAGE_SIZE / dev->block_size;
}

// Whether the device's blocks tile a page; a device that does not is read and written uncached.
static int device_cacheable(const struct block_device *dev)
{
    return dev->block_size != 0 && dev->block_size <= PAGE_SIZE && PAGE_SIZE % dev->block_size == 0;
}

/*
 * fill_device_page - Reads device page page_index from the device and caches it.
 *
 * Copies blocks [offset, offset + count) of the page to out whether or not it can be cached.
 * The page is cached only if no device write landed while it was being read, since the read
 * may have missed it.
 */
static int fill_device_page(struct block_device *dev, size_t page_index, size_t offset,
                            size_t count, uint8_t *out, unsigned long gen)
{
    size_t per_page = blocks_per_page(dev);
    size_t first = page_index * per_page;
    size_t present = dev->block_count - first;
    if (present > per_page) {
        present = per_page;
    }

    uint8_t *page = pmm_alloc_page();
    if (!page) {
        // No page to cache into: the caller still gets its blocks.
        return block_read(dev, out, first + offset, count);
    }

    int res = block_read(dev, page, first, present);
    if (res != 0) {
        pmm_free_pages(page);
        // A bad block elsewhere in the page must not fail a read that does not include it.
        return block_read(dev, out, first + offset, count);
    }
#ifdef CONFIG_TESTS
    __atomic_fetch_add(&pagecache_test_device_fills, 1, __ATOMIC_RELAXED);
    if (pagecache_test_before_fill) {
        pagecache_test_before_fill(dev, first);
    }
#endif
    memcpy(out, page + offset * dev->block_size, count * dev->block_size);

    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    int cached = 0;
    if (gen == device_write_gen && !find_locked(DEVICE_OWNER, dev, page_index)) {
        make_room_locked();
        cached = insert_locked(DEVICE_OWNER, dev, page_index, NULL, page, 0) == 0;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);

    if (!cached) {
        pmm_free_pages(page);
    }
    return 0;
}

int pagecache_read_blocks(struct block_device *dev, void *buffer, size_t start_block,
                          size_t num_blocks)
{
    if (!block_request_in_range(dev, start_block, num_blocks)) {
        return -EIO;
    }
    if (!device_cacheable(dev)) {
        return block_read(dev, buffer, start_block, num_blocks);
    }

    size_t per_page = blocks_per_page(dev);
    size_t bs = dev->block_size;
    uint8_t *out = buffer;

    while (num_blocks > 0) {
        size_t page_index = start_block / per_page;
        size_t offset = start_block % per_page;
        size_t count = per_page - offset;
        if (count > num_blocks) {
            count = num_blocks;
        }

        unsigned long flags = spin_lock_irqsave(&pagecache_lock);
        struct page_cache_entry *entry = find_locked(DEVICE_OWNER, dev, page_index);
        if (entry) {
            lru_remove(entry);
            lru_add_head(entry);
            memcpy(out, (uint8_t *)entry->data + offset * bs, count * bs);
            spin_unlock_irqrestore(&pagecache_lock, flags);
        } else {
            unsigned long gen = device_write_gen;
            spin_unlock_irqrestore(&pagecache_lock, flags);
            int res = fill_device_page(dev, page_index, offset, count, out, gen);
            if (res != 0) {
                return res;
            }
        }

        out += count * bs;
        start_block += count;
        num_blocks -= count;
    }
    return 0;
}

int pagecache_write_blocks(struct block_device *dev, const void *buffer, size_t start_block,
                           size_t num_blocks)
{
    if (!block_request_in_range(dev, start_block, num_blocks)) {
        return -EIO;
    }

    int res = block_write(dev, buffer, start_block, num_blocks);
    if (res != 0 || !device_cacheable(dev)) {
        return res;
    }

    // The device has the new bytes; bring any cached copy of them up to date.
    size_t per_page = blocks_per_page(dev);
    size_t bs = dev->block_size;
    const uint8_t *in = buffer;

    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    device_write_gen++;
    for (size_t i = 0; i < num_blocks; i++) {
        size_t block = start_block + i;
        struct page_cache_entry *entry = find_locked(DEVICE_OWNER, dev, block / per_page);
        if (entry) {
            memcpy((uint8_t *)entry->data + (block % per_page) * bs, in + i * bs, bs);
        }
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
    return 0;
}

void pagecache_drop_device(struct block_device *dev)
{
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    // Device pages are never dirty or pinned, so this takes all of them.
    struct page_cache_entry *doomed = unhook_matching(DEVICE_OWNER, dev);
    spin_unlock_irqrestore(&pagecache_lock, flags);

    free_chain(doomed);
}

#ifdef CONFIG_TESTS
size_t pagecache_test_device_pages(struct block_device *dev)
{
    size_t pages = 0;
    unsigned long flags = spin_lock_irqsave(&pagecache_lock);
    for (struct page_cache_entry *e = lru_head; e; e = e->lru_next) {
        pages += e->owner_ops == DEVICE_OWNER && e->owner_id == dev;
    }
    spin_unlock_irqrestore(&pagecache_lock, flags);
    return pages;
}
#endif
