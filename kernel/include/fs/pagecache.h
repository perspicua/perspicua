#ifndef PERSPICUA_FS_PAGECACHE_H
#define PERSPICUA_FS_PAGECACHE_H

#include <stddef.h>
#include "fs/vfs.h"

// 32 MB, file and device pages together. Soft: pinned and dirty pages are never evicted.
#define PAGECACHE_MAX_PAGES 8192

void pagecache_init(void);

/*
 * pagecache_get_page - Returns a pointer to the cached 4KB page data if present.
 *
 * On a hit the entry is pinned and cannot be evicted until the caller releases
 * it with pagecache_put_page(). Returns NULL if the page is not cached.
 */
void *pagecache_get_page(struct vfs_vnode *node, size_t page_index);

void pagecache_put_page(struct vfs_vnode *node, size_t page_index);

int pagecache_add_page(struct vfs_vnode *node, size_t page_index, void *data);

void pagecache_mark_dirty(struct vfs_vnode *node, size_t page_index);

void pagecache_clear_dirty(struct vfs_vnode *node, size_t page_index);

/*
 * pagecache_writeback - Writes all dirty pages for a specific vnode to disk.
 *
 * Returns the number of pages written, or a negative error code.
 */
int pagecache_writeback(struct vfs_vnode *node);

/*
 * pagecache_sync - Writes all dirty pages in the cache to disk.
 *
 * Returns the total number of pages written.
 */
int pagecache_sync(void);

/*
 * pagecache_invalidate - Removes all cached pages for a vnode.
 *
 * Dirty pages are written back before removal.
 */
void pagecache_invalidate(struct vfs_vnode *node);

/*
 * pagecache_discard - Drops every cached page of a file without writing back.
 *
 * Keyed rather than vnode-based: a delete has no vnode left to name them by,
 * and the next file given that key would be served whatever stayed cached.
 */
void pagecache_discard(void *fs_ops, void *file_id);

/*
 * pagecache_truncate - Fits a file's cached pages to a new length, without writing any back.
 *
 * Pages wholly past length are dropped, and the bytes past length in the page it falls in
 * are zeroed. Pages before it keep their contents, dirty or not. Safe under the
 * filesystem's lock, since it starts no writeback.
 */
void pagecache_truncate(struct vfs_vnode *node, size_t length);

/*
 * pagecache_drop_page - Removes one page without writing it back, if nothing
 * has it pinned. For a page whose write failed: the caller was told those
 * bytes did not land, so the next read must come from the disk.
 */
void pagecache_drop_page(struct vfs_vnode *node, size_t page_index);

/*
 * pagecache_forget_vnode - Detaches a vnode about to be freed from the pages
 * it added. Other vnodes of the same file keep using them; nothing writes
 * through the freed one.
 */
void pagecache_forget_vnode(struct vfs_vnode *node);

/*
 * Device pages: a block device's blocks, cached a page at a time beside file pages, for a
 * filesystem's own structures and for raw device access. Writes reach the device before
 * they return and update any cached copy, so the device always has the newest bytes and
 * reading it directly is never stale. Both calls fail with -EIO for a range that leaves
 * the device.
 */
struct block_device;

int pagecache_read_blocks(struct block_device *dev, void *buffer, size_t start_block,
                          size_t num_blocks);

int pagecache_write_blocks(struct block_device *dev, const void *buffer, size_t start_block,
                           size_t num_blocks);

// Drops every cached page of dev, so the next read of each block reaches the device.
void pagecache_drop_device(struct block_device *dev);

#ifdef CONFIG_TESTS
// Called by a device read between its device access and its cache fill; NULL when unset.
extern void (*pagecache_test_before_fill)(struct block_device *dev, size_t first_block);

// Device pages read from a device since boot, and how many of dev's are cached now.
extern unsigned long pagecache_test_device_fills;
size_t pagecache_test_device_pages(struct block_device *dev);
#endif

#endif // PERSPICUA_FS_PAGECACHE_H
