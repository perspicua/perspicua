/*
 * fat32.c - Implementation of the FAT32 filesystem driver.
 */

#include "fs/fat32.h"
#include "core/timer.h"

#include "fs/vfs.h"
#include "stdio.h"
#include "string.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "uapi/errno.h"

#include "arch/uaccess.h"
#include "core/lock.h"
#include "core/mutex.h"
#include "core/signals.h"
#include "mm/slab.h"
#include "fs/pagecache.h"
#include "mm/pmm.h"
#include "mm/addr.h"

/*
 * A FAT32 long name is at most 255 characters, carried 13 at a time by up to
 * 20 chained LFN entries. The sequence number of an entry indexes the write, so
 * these bounds are load-bearing: they come off the disk and cannot be trusted.
 */
#define FAT32_LFN_CHARS_PER_ENTRY 13
#define FAT32_LFN_MAX_SEQ         20

static struct fat32_fs current_fs;

/*
 * Coarse filesystem lock. FAT32 does blocking SD I/O, so this must be a
 * sleeping mutex (a spinlock can't be held across sched_schedule()). It is recursive
 * because a read/write already holding it can re-enter write_page via the page
 * cache eviction path.
 */
static struct kmutex fat32_lock = KMUTEX_INIT;

static struct vfs_vnode_ops fat32_vnode_ops;
static int fat32_free_cluster_chain(uint32_t start_cluster);
static int fat32_update_dir_entry(struct vfs_vnode *node);

/*
 * fat32_dir_slot - Where one 32-byte directory entry lives on disk.
 */
struct fat32_dir_slot {
    uint32_t lba; // absolute sector LBA
    int index;    // entry within that sector, 0..15
};

/*
 * struct fat32_node - What the driver keeps for each vnode it has handed out, at node->fs_data.
 *
 * A file has one vnode at a time, found again by its start cluster, or by its slot while it has
 * no cluster. The vnode's size and cluster are the newest there are, and its entry is written
 * from them. Unlinking or replacing a file with a vnode leaves its chain to the vnode's release.
 * Under fat32_lock.
 */
struct fat32_node {
    struct vfs_vnode *vnode;
    struct fat32_dir_slot slot; // lba 0 for the root, and once no entry names the file
    // Where the last page access found itself in the chain: cluster number cursor_index of
    // the chain is cursor_cluster, 0 when unset. Growing the chain keeps it valid; truncate
    // resets it. Saves walking the chain from its start for every page of a sequential read.
    uint32_t cursor_index;
    uint32_t cursor_cluster;
    int entry_behind; // the entry on disk missed an update: fsync and release write it again
    struct fat32_node *next;
};

static struct fat32_node *fat32_nodes;

static uint32_t node_cluster(const struct vfs_vnode *node)
{
    return (uint32_t)(uintptr_t)node->internal_info;
}

static struct fat32_node *node_data(const struct vfs_vnode *node)
{
    return (struct fat32_node *)node->fs_data;
}

static int same_slot(const struct fat32_dir_slot *a, const struct fat32_dir_slot *b)
{
    return a->lba == b->lba && a->index == b->index;
}

static struct fat32_node *node_with_cluster(uint32_t cluster)
{
    for (struct fat32_node *n = fat32_nodes; n; n = n->next) {
        if (cluster >= 2 && node_cluster(n->vnode) == cluster) {
            return n;
        }
    }
    return NULL;
}

// Moves every vnode of the file at from to slot to, NULL for nowhere. Returns how many there were.
static int nodes_move(const struct fat32_dir_slot *from, const struct fat32_dir_slot *to)
{
    int moved = 0;
    for (struct fat32_node *n = from->lba ? fat32_nodes : NULL; n; n = n->next) {
        if (same_slot(&n->slot, from)) {
            n->slot = to ? *to : (struct fat32_dir_slot){0};
            moved++;
        }
    }
    return moved;
}

// Whether dir has been removed: nothing may be added to a directory no entry names.
static int dir_removed(const struct vfs_vnode *dir)
{
    return node_data(dir)->slot.lba == 0 && node_cluster(dir) != current_fs.root_cluster;
}

// The file's vnode with a reference, made if it has none. NULL when out of memory.
static struct vfs_vnode *node_get(enum vfs_vnode_type type, uint32_t cluster,
                                  const struct fat32_dir_slot *slot)
{
    for (struct fat32_node *n = fat32_nodes; n; n = n->next) {
        int same = cluster >= 2 ? node_cluster(n->vnode) == cluster : same_slot(&n->slot, slot);
        // One whose last reference is gone is waiting for the lock to be released.
        if (same && atomic_inc_not_zero(&n->vnode->refcount)) {
            return n->vnode;
        }
    }

    struct vfs_vnode *node = slab_alloc(sizeof(*node));
    struct fat32_node *data = slab_alloc(sizeof(*data));
    if (!node || !data) {
        slab_free(node);
        slab_free(data);
        return NULL;
    }
    memset(node, 0, sizeof(*node));
    node->type = type;
    node->ops = &fat32_vnode_ops;
    node->internal_info = (void *)(uintptr_t)cluster;
    node->fs_data = data;
    atomic_set(&node->refcount, 1);

    memset(data, 0, sizeof(*data));
    data->vnode = node;
    data->slot = *slot;
    data->next = fat32_nodes;
    fat32_nodes = data;
    return node;
}

// Drops the vnode's record, and the file's chain with it if no entry names the file any more.
static void node_release(struct vfs_vnode *node)
{
    struct fat32_node *data = node_data(node);
    uint32_t cluster = node_cluster(node);
    int unnamed = dir_removed(node);
    if (data->entry_behind) {
        fat32_update_dir_entry(node);
    }

    struct fat32_node **pp = &fat32_nodes;
    while (*pp != data) {
        pp = &(*pp)->next;
    }
    *pp = data->next;
    slab_free(data);

    if (unnamed && cluster >= 2 && !node_with_cluster(cluster)) {
        pagecache_discard(&fat32_vnode_ops, (void *)(uintptr_t)cluster);
        fat32_free_cluster_chain(cluster);
    }
}

// Frees the chain of the file whose entry at slot is gone, or leaves it to its vnode's release.
static int fat32_release_chain(uint32_t cluster, const struct fat32_dir_slot *slot)
{
    if (nodes_move(slot, NULL) > 0 || cluster < 2 || node_with_cluster(cluster)) {
        return 0;
    }

    pagecache_discard(&fat32_vnode_ops, (void *)(uintptr_t)cluster);
    return fat32_free_cluster_chain(cluster);
}

// Every read and write path in this driver assumes 512-byte sectors.
#define FAT32_SECTOR_SIZE 512

// Highest cluster number FAT32 can address; above this are reserved markers.
#define FAT32_CLUSTER_MAX 0x0FFFFFF6U

// FAT cluster values at or above this are the reserved range 0x0FFFFFF8 to
// 0x0FFFFFFF: end-of-chain and bad-cluster markers. Nothing in this driver
// distinguishes the two, so one threshold covers both.
#define FAT32_CLUSTER_EOC_MIN 0x0FFFFFF8U
// Canonical "chain terminates here" value written into a FAT entry.
#define FAT32_CLUSTER_EOC 0x0FFFFFFFU
// A raw 32-bit FAT entry's top 4 bits are reserved and must be masked off
// before the value is used as a cluster number.
#define FAT32_CLUSTER_MASK 0x0FFFFFFFU

/*
 * fat32_dir_walk - Shared cluster -> sector -> 16-entry directory scan.
 *
 * Every directory operation (lookup, unlink, rmdir, rename, ...) needs this
 * same walk; only what happens on a given entry differs. fat32_dir_walk does
 * the walking and hands each real entry (a live entry, a deleted entry, or
 * the end-of-directory marker) to `cb`, along with whatever long name was
 * assembled from any LFN fragments immediately before it. LFN-continuation
 * entries themselves are consumed internally and never shown to `cb`.
 *
 * fat32_vfs_readdir does NOT go through this walker: it has to resume a
 * listing from an arbitrary byte offset across separate syscalls, which is
 * state this walker's "run to completion or to a cb-decided stop" contract
 * has no room for. It keeps its own copy of the same cluster/sector/entry
 * scan deliberately, not as an oversight.
 *
 * Declared up here because fat32_update_dir_entry (below) needs it before its
 * definition further down the file, next to its first caller.
 */
enum fat32_walk_action {
    FAT32_WALK_CONTINUE = 0, // not it -- keep scanning
    FAT32_WALK_STOP = 1,     // found what I wanted, stop the whole walk
    FAT32_WALK_ERROR = 2,    // cb hit its own failure; error is left in *out_err
};

// A long name is at most 255 characters, 13 per LFN entry.
#define FAT32_LFN_MAX_ENTRIES 20

// Ceiling on a directory's cluster chain; a chain that loops has no other one.
#define FAT32_MAX_DIR_CLUSTERS 65536U

/*
 * fat32_dir_pos - The entry's position, and the LFN entries that name it.
 *
 * lfn_slots is what lets a caller remove a name completely: the LFN entries
 * sit immediately before the 8.3 entry and are invisible to cb otherwise, so
 * deleting only the entry cb was handed would leave them behind as orphans
 * that still carry the old name.
 */
struct fat32_dir_pos {
    uint32_t lba;
    int sector_index;
    int entry_index;

    const char *lfn_name;
    int has_lfn;

    const struct fat32_dir_slot *lfn_slots;
    int lfn_count;

    uint32_t ordinal; // slot number from the start of the directory, LFN slots included
};

/*
 * cb sets *dirty to persist any change it made to *entry: fat32_dir_walk
 * writes the whole sector back itself, so cb never needs to reconstruct the
 * sector buffer or call block_write on its own.
 */
typedef enum fat32_walk_action (*fat32_dir_walk_cb)(struct fat32_dir_entry *entry,
                                                    const struct fat32_dir_pos *pos, void *ctx,
                                                    int *out_err, int *dirty);

static int fat32_dir_walk(uint32_t parent_cluster, int grow_chain, fat32_dir_walk_cb cb, void *ctx);

/*
 * The three ways this driver reaches the disk. FAT and directory sectors are read through
 * the page cache's device pages. File contents are read straight from the device: the
 * file's own page in the page cache is what caches them, and a second copy would only
 * double the memory. Every write goes through to the device and updates any cached device
 * page, so the device always has the newest bytes and neither read path is ever stale.
 */
static int meta_read(void *buffer, uint32_t lba, uint32_t count)
{
    return pagecache_read_blocks(current_fs.dev, buffer, lba, count);
}

static int data_read(void *buffer, uint32_t lba, uint32_t count)
{
    return block_read(current_fs.dev, buffer, lba, count);
}

static int disk_write(const void *buffer, uint32_t lba, uint32_t count)
{
    return pagecache_write_blocks(current_fs.dev, buffer, lba, count);
}

/*
 * cluster_valid - True for a cluster the data area can actually address.
 *
 * Cluster numbers come from directory entries and the FAT itself, so they are
 * untrusted input however deep in the driver they surface.
 */
static int cluster_valid(uint32_t cluster)
{
    return cluster >= 2 && cluster <= current_fs.max_cluster;
}

/*
 * cluster_to_lba - Converts a FAT cluster number to a Logical Block Address.
 *
 * Callers add a sector offset to the result, so the out-of-range sentinel has
 * to stay huge after that addition: 0xFFFFFFFF + 1 wraps to zero, which is the
 * MBR, and one caller writes there. sectors_per_cluster is capped at 128 when
 * the volume is mounted, so this value cannot wrap.
 */
#define FAT32_LBA_INVALID 0xFFF00000U

static uint32_t cluster_to_lba(uint32_t cluster)
{
    if (!cluster_valid(cluster)) {
        return FAT32_LBA_INVALID;
    }
    return current_fs.data_lba_start + (cluster - 2) * current_fs.sectors_per_cluster;
}

// A FAT that could not be read. Past any masked entry, so a walker stops on
// it, but a caller about to extend the chain must not: the link is still live.
#define FAT32_CLUSTER_IOERR 0xFFFFFFFFU

#ifdef CONFIG_TESTS
static unsigned long fat_lookups;
#endif

static uint32_t get_next_cluster(uint32_t cluster)
{
    // Terminate the chain rather than index the FAT with a corrupt value.
    if (!cluster_valid(cluster)) {
        return FAT32_CLUSTER_EOC;
    }
#ifdef CONFIG_TESTS
    fat_lookups++;
#endif

    uint32_t fat_sector = current_fs.fat_lba_start + (cluster / 128);
    uint32_t fat_offset = cluster % 128;
    uint32_t fat_buffer[128];

    if (meta_read(&fat_buffer, fat_sector, 1) != 0) {
        return FAT32_CLUSTER_IOERR;
    }

    return fat_buffer[fat_offset] & FAT32_CLUSTER_MASK;
}

/*
 * Where the search for a free cluster starts: past the last one found, so that filling a card
 * does not scan again what is known to be full. Advisory: a wrong one costs a scan, no more.
 */
static uint32_t next_free_hint = 2;

// The FSInfo sector as words: three signatures, the free count and the next-free hint.
enum {
    FSINFO_SIG1 = 0,
    FSINFO_SIG2 = 121,
    FSINFO_FREE = 122,
    FSINFO_NEXT = 123,
    FSINFO_SIG3 = 127
};

static int fsinfo_valid(const uint32_t sector[128])
{
    return sector[FSINFO_SIG1] == 0x41615252 && sector[FSINFO_SIG2] == 0x61417272
           && sector[FSINFO_SIG3] == 0xAA550000;
}

// Counts clusters that the first FAT copy now shows as freed; negative for claimed.
static void count_freed(int n)
{
    if (n == 0) {
        return;
    }
    current_fs.fsinfo_behind = 1;
    if (current_fs.free_clusters == FAT32_FREE_UNKNOWN) {
        return;
    }
    int64_t now = (int64_t)current_fs.free_clusters + n;
    // Below zero, the card's count was wrong to begin with.
    current_fs.free_clusters = now >= 0 ? (uint32_t)now : FAT32_FREE_UNKNOWN;
}

// Writes the free count if it changed. A failure is retried at the next call.
static void fsinfo_flush(void)
{
    uint32_t sector[128];
    if (!current_fs.fsinfo_behind || current_fs.fsinfo_lba == 0
        || meta_read(sector, current_fs.fsinfo_lba, 1) != 0) {
        return;
    }
    sector[FSINFO_FREE] = current_fs.free_clusters;
    sector[FSINFO_NEXT] = next_free_hint;
    if (disk_write(sector, current_fs.fsinfo_lba, 1) == 0) {
        current_fs.fsinfo_behind = 0;
    }
}

// Ends an operation after which the card should be whole.
static void unlock_flushed(void)
{
    fsinfo_flush();
    kmutex_unlock(&fat32_lock);
}

// Sets one entry of a FAT sector in memory; returns how many clusters that frees, -1 for a claim.
static int fat_set(uint32_t fat[128], uint32_t cluster, uint32_t value)
{
    uint32_t *entry = &fat[cluster % 128];
    int was_free = (*entry & FAT32_CLUSTER_MASK) == 0;
    *entry = value & FAT32_CLUSTER_MASK;
    return (*entry == 0) - was_free;
}

/*
 * set_fat_entry - Writes a value to a FAT entry for a given cluster.
 *
 * Updates all FAT copies to maintain filesystem consistency.
 */
static int set_fat_entry(uint32_t cluster, uint32_t value)
{
    // An out-of-range cluster addresses a sector past the FAT, over file data.
    if (!cluster_valid(cluster)) {
        return -EINVAL;
    }

    uint32_t fat_sector_offset = cluster / 128;
    uint32_t fat_buffer[128];

    for (uint32_t i = 0; i < current_fs.num_fats; i++) {
        uint32_t fat_sector =
            current_fs.fat_lba_start + (i * current_fs.sectors_per_fat) + fat_sector_offset;

        if (meta_read(fat_buffer, fat_sector, 1) != 0) {
            return -EIO;
        }

        int freed = fat_set(fat_buffer, cluster, value);

        if (disk_write(fat_buffer, fat_sector, 1) != 0) {
            return -EIO;
        }
        count_freed(i == 0 ? freed : 0);
    }

    return 0;
}

// Finds a free cluster without claiming it; 0 if none is left or the FAT cannot be read.
static uint32_t find_free_cluster(void)
{
    uint32_t fat_buffer[128];
    uint32_t last_sector = (uint32_t)-1;

    if (next_free_hint < 2 || next_free_hint > current_fs.max_cluster) {
        next_free_hint = 2;
    }

    // From the hint to the end, then wrap and cover what was skipped.
    uint32_t total = current_fs.max_cluster - 1;
    for (uint32_t n = 0; n < total; n++) {
        uint32_t cluster = next_free_hint + n;
        if (cluster > current_fs.max_cluster) {
            cluster = 2 + (cluster - current_fs.max_cluster - 1);
        }

        uint32_t fat_sector = current_fs.fat_lba_start + (cluster / 128);
        uint32_t fat_offset = cluster % 128;

        if (fat_sector != last_sector) {
            if (meta_read(fat_buffer, fat_sector, 1) != 0) {
                return 0;
            }
            last_sector = fat_sector;
        }

        uint32_t entry = fat_buffer[fat_offset] & FAT32_CLUSTER_MASK;
        if (entry == 0) {
            next_free_hint = (cluster < current_fs.max_cluster) ? cluster + 1 : 2;
            return cluster;
        }
    }

    return 0;
}

/*
 * allocate_cluster - Finds a free cluster in the FAT and marks it as end-of-chain.
 *
 * Returns the cluster number on success, or 0 on failure.
 */
static uint32_t allocate_cluster(void)
{
    uint32_t cluster = find_free_cluster();
    if (cluster == 0 || set_fat_entry(cluster, FAT32_CLUSTER_EOC) != 0) {
        return 0;
    }
    return cluster;
}

// Sets a, then b; when both live in one FAT sector each copy takes a single write holding both.
static int set_fat_entries(uint32_t a, uint32_t a_value, uint32_t b, uint32_t b_value)
{
    if (!cluster_valid(a) || !cluster_valid(b)) {
        return -EINVAL;
    }
    if (a / 128 != b / 128) {
        return set_fat_entry(a, a_value) != 0 ? -EIO : set_fat_entry(b, b_value);
    }

    uint32_t fat_buffer[128];
    for (uint32_t i = 0; i < current_fs.num_fats; i++) {
        uint32_t fat_sector = current_fs.fat_lba_start + (i * current_fs.sectors_per_fat) + a / 128;
        if (meta_read(fat_buffer, fat_sector, 1) != 0) {
            return -EIO;
        }
        int freed = fat_set(fat_buffer, a, a_value) + fat_set(fat_buffer, b, b_value);
        if (disk_write(fat_buffer, fat_sector, 1) != 0) {
            return -EIO;
        }
        count_freed(i == 0 ? freed : 0);
    }
    return 0;
}

/*
 * extend_cluster_chain - Allocates a new cluster and links it to an existing chain.
 *
 * Returns the newly allocated cluster number, or 0 on failure.
 */
/*
 * zero_cluster - Blanks every sector of a cluster.
 *
 * A directory cluster must read back as free slots. allocate_cluster hands out
 * whatever the cluster last held, so a directory that grows would otherwise
 * find file data where it expects entries, and read it as one.
 */
// Zeroes a cluster from byte offset from on; a partial first sector keeps what lies before it.
static int zero_cluster_from(uint32_t cluster, uint32_t from)
{
    static const uint8_t zeros[PAGE_SIZE];
    uint32_t base = cluster_to_lba(cluster);
    uint32_t s = from / 512;
    if (from % 512) {
        uint8_t sector[512];
        if (data_read(sector, base + s, 1) != 0) {
            return -EIO;
        }
        memset(sector + from % 512, 0, sizeof(sector) - from % 512);
        if (disk_write(sector, base + s, 1) != 0) {
            return -EIO;
        }
        s++;
    }
    while (s < current_fs.sectors_per_cluster) {
        uint32_t n = current_fs.sectors_per_cluster - s;
        n = n < sizeof(zeros) / 512 ? n : sizeof(zeros) / 512;
        if (disk_write(zeros, base + s, n) != 0) {
            return -EIO;
        }
        s += n;
    }
    return 0;
}

static int zero_cluster(uint32_t cluster)
{
    return zero_cluster_from(cluster, 0);
}

// The spec writes the root as cluster 0 in a "..", whatever its real number.
static uint32_t dotdot_cluster(uint32_t parent_cluster)
{
    return parent_cluster == current_fs.root_cluster ? 0 : parent_cluster;
}

static uint32_t extend_cluster_chain(uint32_t last_cluster)
{
    // A file's bytes past its size are zero on disk, so a cluster joins a file zeroed.
    if (last_cluster == 0) {
        uint32_t first = allocate_cluster();
        if (first != 0 && zero_cluster(first) != 0) {
            set_fat_entry(first, 0);
            return 0;
        }
        return first;
    }

    uint32_t new_cluster = find_free_cluster();
    if (new_cluster == 0 || zero_cluster(new_cluster) != 0) {
        return 0;
    }

    // The new cluster ends the chain before anything links to it.
    if (set_fat_entries(new_cluster, FAT32_CLUSTER_EOC, last_cluster, new_cluster) != 0) {
        // Free only once nothing links to it: a lost cluster is harmless, a shared one is not.
        if (set_fat_entry(last_cluster, FAT32_CLUSTER_EOC) == 0) {
            set_fat_entry(new_cluster, 0);
        }
        return 0;
    }

    return new_cluster;
}

static char fold_upper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static int name_eq_nocase(const char *a, const char *b)
{
    for (; *a && fold_upper(*a) == fold_upper(*b); a++, b++) {}
    return fold_upper(*a) == fold_upper(*b);
}

/*
 * name_as_83 - Spells a name the way an 8.3 entry holds it, case folded.
 *
 * False when the name has no exact 8.3 spelling. It is never cut down to fit:
 * a long name lives under LFN entries and an alias, and a truncated spelling
 * would match some other file's short name.
 */
static int name_as_83(const char *name, uint8_t out_name[8], uint8_t out_ext[3])
{
    memset(out_name, ' ', 8);
    memset(out_ext, ' ', 3);

    if (name[0] == '\0' || name[0] == '.') {
        return 0;
    }

    int i = 0;
    for (int j = 0; name[i] != '\0' && name[i] != '.'; i++) {
        if (j == 8) {
            return 0;
        }
        out_name[j++] = (uint8_t)fold_upper(name[i]);
    }
    if (name[i] == '.') {
        i++;
        for (int j = 0; name[i] != '\0'; i++) {
            if (name[i] == '.' || j == 3) {
                return 0;
            }
            out_ext[j++] = (uint8_t)fold_upper(name[i]);
        }
    }
    return 1;
}

/*
 * entry_named - Whether a name is how an entry is known: its long name, or an
 * exact spelling of its short one. Neither compares case, as on any FAT.
 */
static int entry_named(const char *name, const struct fat32_dir_entry *entry,
                       const struct fat32_dir_pos *pos)
{
    if (entry->attributes & 0x08) {
        return 0; // the volume label
    }
    if (pos->has_lfn && name_eq_nocase(name, pos->lfn_name)) {
        return 1;
    }

    uint8_t short_name[8], short_ext[3];
    return name_as_83(name, short_name, short_ext) && memcmp(short_name, entry->name, 8) == 0
           && memcmp(short_ext, entry->ext, 3) == 0;
}

/*
 * extract_lfn_part - Places one 13-character fragment of a long name.
 *
 * The destination index is derived from the entry's on-disk sequence number, so
 * it is range-checked before any write: an out-of-spec sequence would otherwise
 * scatter the fragment far outside name_buf. Returns 0 on success, or -1 if the
 * entry is malformed and the caller should discard the name assembled so far.
 */
static int extract_lfn_part(const struct fat32_lfn_entry *lfn, char *name_buf, size_t buf_len)
{
    unsigned int seq = lfn->sequence & 0x3F;
    if (seq < 1 || seq > FAT32_LFN_MAX_SEQ) {
        return -1;
    }

    size_t limit = buf_len - 1; // Reserve the terminator.
    size_t pos = (size_t)(seq - 1) * FAT32_LFN_CHARS_PER_ENTRY;
    if (pos >= limit) {
        return -1;
    }

    /*
     * The final fragment of a maximum-length name runs a few characters past
     * the last usable byte; copy what fits rather than rejecting a valid name.
     * Members are read individually because the entry struct is packed.
     */
    for (int i = 0; i < 5 && pos < limit; i++) {
        name_buf[pos++] = (char)lfn->name1[i];
    }
    for (int i = 0; i < 6 && pos < limit; i++) {
        name_buf[pos++] = (char)lfn->name2[i];
    }
    for (int i = 0; i < 2 && pos < limit; i++) {
        name_buf[pos++] = (char)lfn->name3[i];
    }

    return 0;
}

#ifdef CONFIG_TESTS
void fat32_test_set_alloc_hint(uint32_t cluster)
{
    next_free_hint = cluster;
}

void fat32_test_leave_free(uint32_t n)
{
    static uint32_t real_max;
    kmutex_lock(&fat32_lock);
    if (real_max != 0) {
        current_fs.max_cluster = real_max;
        real_max = 0;
    }
    if (n > 0) {
        uint32_t last = 0;
        next_free_hint = 2;
        while (n-- > 0) {
            last = find_free_cluster();
        }
        real_max = current_fs.max_cluster;
        current_fs.max_cluster = last;
    }
    next_free_hint = 2;
    kmutex_unlock(&fat32_lock);
}

int fat32_test_extract_lfn_part(const struct fat32_lfn_entry *lfn, char *name_buf, size_t buf_len)
{
    return extract_lfn_part(lfn, name_buf, buf_len);
}
#endif

static void fat32_stamp_entry(struct fat32_dir_entry *entry, int created);

static uint32_t entry_cluster(const struct fat32_dir_entry *entry)
{
    return ((uint32_t)entry->cluster_high << 16) | entry->cluster_low;
}

// Writes a vnode's size and start cluster to its entry; one no entry names has nothing to write.
static int fat32_update_dir_entry(struct vfs_vnode *node)
{
    const struct fat32_dir_slot *slot = &node_data(node)->slot;
    node_data(node)->entry_behind = 0;
    if (slot->lba == 0) {
        return 0;
    }
    node_data(node)->entry_behind = 1;

    struct fat32_dir_entry sector[16];
    if (meta_read(sector, slot->lba, 1) != 0) {
        return -EIO;
    }
    struct fat32_dir_entry *entry = &sector[slot->index];
    entry->size = (uint32_t)node->file_size;
    entry->cluster_high = (uint16_t)(node_cluster(node) >> 16);
    entry->cluster_low = (uint16_t)(node_cluster(node) & 0xFFFF);
    fat32_stamp_entry(entry, 0);
    if (disk_write(sector, slot->lba, 1) != 0) {
        return -EIO;
    }
    node_data(node)->entry_behind = 0;
    return 0;
}

#define PAGE_SECTORS (PAGE_SIZE / 512)

// Sectors that sit back to back on the disk, moved in one request.
struct sector_run {
    uint32_t lba;
    uint32_t count;
};

// The next cluster for a chain that ends early: a negative errno when it cannot grow.
static int chain_grow(uint32_t last, uint32_t *next)
{
    // A gap can be the whole card, zeroed cluster by cluster with the filesystem locked.
    if (signal_fatal_pending()) {
        return -EINTR;
    }
    *next = extend_cluster_chain(last);
    return *next != 0 ? 0 : -ENOSPC;
}

/*
 * chain_seek - Finds cluster number index of the file's chain.
 *
 * Walks from the file's cursor when that is not past index, and leaves the cursor at the
 * result. With grow set, a chain that ends early is extended; without it that is -EIO.
 */
static int chain_seek(struct vfs_vnode *node, uint32_t index, int grow, uint32_t *out)
{
    struct fat32_node *data = node_data(node);
    uint32_t cluster = node_cluster(node);
    uint32_t at = 0;
    if (data->cursor_cluster != 0 && data->cursor_index <= index) {
        cluster = data->cursor_cluster;
        at = data->cursor_index;
    }

    while (at < index) {
        uint32_t next = get_next_cluster(cluster);
        if (next == FAT32_CLUSTER_IOERR) {
            return -EIO;
        }
        if (next >= FAT32_CLUSTER_EOC_MIN) {
            if (!grow) {
                return -EIO;
            }
            int err = chain_grow(cluster, &next);
            if (err != 0) {
                return err;
            }
        }
        cluster = next;
        at++;
    }

    data->cursor_index = at;
    data->cursor_cluster = cluster;
    *out = cluster;
    return 0;
}

/*
 * page_runs - Maps a page's sectors to runs, starting at sector first of cluster.
 *
 * Clusters that follow each other on the disk share a run. With grow set, a
 * chain that ends before the page does is extended; without it that is -EIO.
 * Returns the number of runs, or a negative errno.
 */
static int page_runs(uint32_t cluster, uint32_t first, uint32_t sectors, int grow,
                     struct sector_run runs[PAGE_SECTORS])
{
    int n = 0;
    for (uint32_t s = 0; s < sectors;) {
        uint32_t take = current_fs.sectors_per_cluster - first;
        if (take > sectors - s) {
            take = sectors - s;
        }
        uint32_t lba = cluster_to_lba(cluster) + first;
        if (n > 0 && runs[n - 1].lba + runs[n - 1].count == lba) {
            runs[n - 1].count += take;
        } else {
            runs[n].lba = lba;
            runs[n].count = take;
            n++;
        }
        s += take;
        first = 0;

        if (s < sectors) {
            uint32_t next = get_next_cluster(cluster);
            if (next == FAT32_CLUSTER_IOERR) {
                return -EIO;
            }
            if (next >= FAT32_CLUSTER_EOC_MIN) {
                if (!grow) {
                    return -EIO;
                }
                int err = chain_grow(cluster, &next);
                if (err != 0) {
                    return err;
                }
            }
            cluster = next;
        }
    }
    return n;
}

static int fat32_read_page(struct vfs_vnode *node, size_t page_index, void *page_buffer)
{
    memset(page_buffer, 0, PAGE_SIZE);

    uint32_t start_offset = page_index * PAGE_SIZE;
    if (start_offset >= node->file_size) {
        return 0;
    }

    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;

    // Below the recorded size every byte has to come off the disk: a chain that
    // ends early, or a sector that will not read, is an error and not zeros.
    uint32_t cluster;
    int err = chain_seek(node, start_offset / bytes_per_cluster, 0, &cluster);
    if (err != 0) {
        return err;
    }

    uint32_t to_read = PAGE_SIZE;
    if (start_offset + to_read > node->file_size) {
        to_read = node->file_size - start_offset;
    }

    struct sector_run runs[PAGE_SECTORS];
    uint32_t sectors = (to_read + 511) / 512;
    int n = page_runs(cluster, (start_offset % bytes_per_cluster) / 512, sectors, 0, runs);
    if (n < 0) {
        return n;
    }

    uint8_t *dst = page_buffer;
    for (int i = 0; i < n; i++) {
        int rerr = data_read(dst, runs[i].lba, runs[i].count);
        if (rerr != 0) {
            return rerr < 0 ? rerr : -EIO;
        }
        dst += runs[i].count * 512;
    }

    // The last sector's bytes past the end of the file are not the file's.
    memset((uint8_t *)page_buffer + to_read, 0, sectors * 512 - to_read);
    return 0;
}

// Assigns a start cluster to a file that has none, recording it on disk.
static int fat32_ensure_start_cluster(struct vfs_vnode *node)
{
    if (node_cluster(node) != 0) {
        return 0;
    }

    uint32_t cluster = allocate_cluster();
    if (cluster == 0) {
        return -ENOSPC;
    }
    if (zero_cluster(cluster) != 0) {
        set_fat_entry(cluster, 0);
        return -EIO;
    }

    node->internal_info = (void *)(uintptr_t)cluster;
    fat32_update_dir_entry(node);
    return 0;
}

/*
 * fat32_write_page - Writes a 4KB page to the file's data clusters.
 *
 * Allocates new clusters as needed to accommodate the write position. The whole page is valid
 * memory, zero past the end of the file, so the last sector is written whole.
 */
static int fat32_write_page(struct vfs_vnode *node, size_t page_index, void *page_buffer,
                            size_t valid_bytes)
{
    uint32_t start_offset = page_index * PAGE_SIZE;
    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;

    int err = fat32_ensure_start_cluster(node);
    if (err != 0) {
        return err;
    }

    uint32_t cluster;
    err = chain_seek(node, start_offset / bytes_per_cluster, 1, &cluster);
    if (err != 0) {
        return err;
    }

    struct sector_run runs[PAGE_SECTORS];
    int n = page_runs(cluster, (start_offset % bytes_per_cluster) / 512, (valid_bytes + 511) / 512,
                      1, runs);
    if (n < 0) {
        return n;
    }

    const uint8_t *src = page_buffer;
    for (int i = 0; i < n; i++) {
        if (disk_write(src, runs[i].lba, runs[i].count) != 0) {
            return -EIO;
        }
        src += runs[i].count * 512;
    }

    return (int)valid_bytes;
}

// Where a chain is cut to hold length bytes: its new last cluster, and the first one past that;
// 0 for each there is none of. The first cluster always stays: it is the file's identity.
static void chain_cut_point(uint32_t start, vfs_off_t length, uint32_t *tail, uint32_t *doomed)
{
    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;
    uint32_t last = start;
    for (uint32_t i = length > 0 ? (uint32_t)((length - 1) / bytes_per_cluster) : 0; i > 0; i--) {
        last = get_next_cluster(last);
    }

    *tail = cluster_valid(last) ? last : 0;
    uint32_t next = *tail ? get_next_cluster(last) : 0;
    *doomed = cluster_valid(next) ? next : 0;
}

// Zeroes what a chain's last cluster holds past the file's length: it would show if the file grew.
static void zero_past_end(uint32_t tail, vfs_off_t length)
{
    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;
    uint32_t from = length == 0 ? 0 : (uint32_t)((length - 1) % bytes_per_cluster) + 1;
    if (from < bytes_per_cluster) {
        zero_cluster_from(tail, from);
    }
}

// Takes back what a write that failed part-way left past the file's end.
static void chain_trim(struct vfs_vnode *node)
{
    uint32_t tail, doomed;
    chain_cut_point(node_cluster(node), node->file_size, &tail, &doomed);
    node_data(node)->cursor_index = 0;
    node_data(node)->cursor_cluster = 0;
    if (tail) {
        zero_past_end(tail, node->file_size);
    }
    if (doomed && set_fat_entry(tail, FAT32_CLUSTER_EOC) == 0) {
        fat32_free_cluster_chain(doomed);
    }
}

/*
 * chain_append - Adds up to count clusters, all in one FAT sector, to the chain ending at tail.
 *
 * index is the first one's number in the chain. Those not wholly inside bytes [from, to), which
 * the caller is about to write, are zeroed. Returns how many it added, the last one in *last, or
 * a negative errno with the chain as it was.
 */
static int chain_append(uint32_t tail, uint32_t index, uint32_t count, uint64_t from, uint64_t to,
                        uint32_t *last)
{
    uint32_t first = find_free_cluster();
    if (first == 0) {
        return -ENOSPC;
    }
    uint32_t sector = first / 128;
    uint32_t fat[128];
    if (meta_read(fat, current_fs.fat_lba_start + sector, 1) != 0) {
        return -EIO;
    }

    uint32_t fresh[128];
    uint32_t n = 0;
    for (uint32_t c = first; n < count && c / 128 == sector && cluster_valid(c); c++) {
        if ((fat[c % 128] & FAT32_CLUSTER_MASK) == 0) {
            fresh[n++] = c;
        }
    }
    next_free_hint = fresh[n - 1] + 1;

    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;
    for (uint32_t k = 0; k < n; k++) {
        uint64_t start = (uint64_t)(index + k) * bytes_per_cluster;
        if (from <= start && start + bytes_per_cluster <= to) {
            continue;
        }
        // A gap can be the whole card, zeroed cluster by cluster with the filesystem locked.
        if (signal_fatal_pending()) {
            return -EINTR;
        }
        if (zero_cluster(fresh[k]) != 0) {
            return -EIO;
        }
    }

    // The new clusters end the chain before anything links to them.
    int err = 0;
    for (uint32_t i = 0; i < current_fs.num_fats && err == 0; i++) {
        uint32_t lba = current_fs.fat_lba_start + i * current_fs.sectors_per_fat + sector;
        err = meta_read(fat, lba, 1);
        if (err == 0) {
            int freed = 0;
            for (uint32_t k = 0; k < n; k++) {
                freed += fat_set(fat, fresh[k], k + 1 < n ? fresh[k + 1] : FAT32_CLUSTER_EOC);
            }
            if (tail / 128 == sector) {
                freed += fat_set(fat, tail, first);
            }
            err = disk_write(fat, lba, 1);
            count_freed(i == 0 && err == 0 ? freed : 0);
        }
    }
    if (err == 0 && tail / 128 != sector) {
        err = set_fat_entry(tail, first);
    }
    if (err != 0) {
        // Free only once nothing links to them: a lost cluster is harmless, a shared one is not.
        if (set_fat_entry(tail, FAT32_CLUSTER_EOC) == 0) {
            fat32_free_cluster_chain(first);
        }
        return -EIO;
    }
    *last = fresh[n - 1];
    return (int)n;
}

// Grows the file's chain for a write of bytes [from, to). Returns where the part of it that the
// chain can hold ends, with the reason in *err if that is before to.
static uint64_t chain_cover(struct vfs_vnode *node, uint64_t from, uint64_t to, int *err)
{
    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;
    uint32_t need = (uint32_t)((to - 1) / bytes_per_cluster);
    struct fat32_node *data = node_data(node);
    uint32_t tail = node_cluster(node);
    uint32_t at = 0;
    if (data->cursor_cluster != 0 && data->cursor_index <= need) {
        tail = data->cursor_cluster;
        at = data->cursor_index;
    }

    *err = 0;
    while (at < need) {
        uint32_t next = get_next_cluster(tail);
        if (next == FAT32_CLUSTER_IOERR) {
            *err = -EIO;
            break;
        }
        int added = 1;
        if (next >= FAT32_CLUSTER_EOC_MIN) {
            added = chain_append(tail, at + 1, need - at, from, to, &next);
            if (added < 0) {
                *err = added;
                break;
            }
        }
        tail = next;
        at += (uint32_t)added;
    }

    uint64_t end = (uint64_t)(at + 1) * bytes_per_cluster;
    return end < to ? end : to;
}

// Writes count of the file's sectors from its sector first on, in runs as long as the chain has.
static int data_write(struct vfs_vnode *node, uint32_t first, uint32_t count, const uint8_t *src)
{
    uint32_t per_cluster = current_fs.sectors_per_cluster;
    while (count > 0) {
        uint32_t cluster;
        int err = chain_seek(node, first / per_cluster, 0, &cluster);
        if (err != 0) {
            return err;
        }
        uint32_t lba = cluster_to_lba(cluster) + first % per_cluster;
        uint32_t run = per_cluster - first % per_cluster;
        while (run < count) {
            uint32_t next = get_next_cluster(cluster);
            if (next != cluster + 1 || !cluster_valid(next)) {
                break;
            }
            cluster = next;
            run += per_cluster;
        }
        run = run < count ? run : count;
        if (disk_write(src, lba, run) != 0) {
            return -EIO;
        }
        src += (size_t)run * 512;
        first += run;
        count -= run;
    }
    return 0;
}

// The file's cached page, pinned; read from the card if it is not cached, or, with whole set,
// left for the caller to fill. NULL with the reason in *err.
static void *page_for_write(struct vfs_vnode *node, size_t page_index, int whole, int *err)
{
    void *page = pagecache_get_page(node, page_index);
    if (page) {
        return page;
    }
    void *fresh = pmm_alloc_pages_nozero(1);
    if (!fresh) {
        *err = -ENOMEM;
        return NULL;
    }
    *err = whole ? 0 : fat32_read_page(node, page_index, fresh);
    if (*err == 0) {
        *err = pagecache_add_page(node, page_index, fresh); // add_page pins it
    }
    if (*err != 0) {
        pmm_free_pages(fresh);
        return NULL;
    }
    return fresh;
}

// The most data one request carries.
#define WRITE_SPAN (64U * 1024)

/*
 * write_span - Writes the start of src's n bytes at offset, which the file's chain already holds.
 *
 * Takes as many whole pages as one request carries, or else one part of a page. They go through
 * the page cache, but never dirty, so a sync finds no page to write late. Returns how many bytes
 * landed, or a negative errno with the pages dropped, so the next read comes from the card.
 */
static int write_span(struct vfs_vnode *node, uint32_t offset, const uint8_t *src, size_t n)
{
    size_t page_index = offset / PAGE_SIZE;
    uint32_t in_page = offset % PAGE_SIZE;
    // The card's driver reads whole words.
    int direct = in_page == 0 && n >= PAGE_SIZE && ((uintptr_t)src & 7) == 0;
    uint32_t want = PAGE_SIZE - in_page;
    if (direct) {
        want = (uint32_t)(n < WRITE_SPAN ? n / PAGE_SIZE * PAGE_SIZE : WRITE_SPAN);
    } else if (want > n) {
        want = (uint32_t)n;
    }

    int err = 0;
    uint32_t span = 0;
    uint8_t *page = NULL;
    while (span < want) {
        uint32_t take = want - span < PAGE_SIZE ? want - span : PAGE_SIZE;
        page = page_for_write(node, page_index + span / PAGE_SIZE, take == PAGE_SIZE, &err);
        if (!page) {
            break;
        }
        memcpy(page + in_page, src + span, take);
        span += take;
    }
    if (span == 0) {
        return err;
    }

    if (direct) {
        err = data_write(node, offset / 512, span / 512, src);
    } else {
        // The sectors it touches, with the bytes around it that the page holds.
        uint32_t first = in_page / 512;
        uint32_t end = (in_page + span + 511) / 512;
        err = data_write(node, (uint32_t)(page_index * PAGE_SECTORS) + first, end - first,
                         page + first * 512);
    }
    for (uint32_t b = 0; b < span; b += PAGE_SIZE) {
        pagecache_put_page(node, page_index + b / PAGE_SIZE);
        if (err != 0) {
            pagecache_drop_page(node, page_index + b / PAGE_SIZE);
        }
    }
    return err != 0 ? err : (int)span;
}

// user says that buffer is user memory.
static int fat32_vfs_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *pos,
                          int user)
{
    if (!file || !file->node || !buffer) {
        return -EINVAL;
    }

    // Truncating to 32 bits would read from the wrong place instead of EOF.
    if (*pos < 0 || (uint64_t)*pos > UINT32_MAX) {
        return 0;
    }

    uint32_t file_size = (uint32_t)file->node->file_size;
    uint32_t offset = (uint32_t)*pos;

    if (offset >= file_size) {
        return 0;
    }
    if (offset + size > file_size) {
        size = file_size - offset;
    }

    uint32_t bytes_read = 0;
    uint8_t *out_buf = (uint8_t *)buffer;
    int err = 0;

    while (bytes_read < size) {
        size_t current_offset = offset + bytes_read;
        size_t page_index = current_offset / PAGE_SIZE;
        size_t offset_in_page = current_offset % PAGE_SIZE;

        size_t to_copy = PAGE_SIZE - offset_in_page;
        if (to_copy > size - bytes_read) {
            to_copy = size - bytes_read;
        }

        void *page_data = pagecache_get_page(file->node, page_index);
        if (!page_data) {
            void *fresh = pmm_alloc_pages_nozero(1);
            if (!fresh) {
                err = -ENOMEM;
                break;
            }

            int rerr = fat32_read_page(file->node, page_index, fresh);
            if (rerr != 0) {
                pmm_free_pages(fresh);
                err = rerr;
                break;
            }

            if (pagecache_add_page(file->node, page_index, fresh) == 0) {
                page_data = fresh; // add_page pinned it
            } else {
                pmm_free_pages(fresh);
                page_data = pagecache_get_page(file->node, page_index);
            }
        }

        if (!page_data) {
            err = -ENOMEM;
            break;
        }

        const uint8_t *from = (const uint8_t *)page_data + offset_in_page;
        size_t left = 0;
        if (user) {
            left = copy_to_user(out_buf + bytes_read, from, to_copy);
        } else {
            memcpy(out_buf + bytes_read, from, to_copy);
        }
        pagecache_put_page(file->node, page_index);

        bytes_read += (uint32_t)(to_copy - left);
        if (left != 0) {
            err = -EFAULT;
            break;
        }
    }

    if (bytes_read == 0 && err != 0) {
        return err;
    }

    *pos += (vfs_off_t)bytes_read;
    return (int)bytes_read;
}

static int fat32_vfs_write(struct vfs_file *file, const void *buffer, size_t size, vfs_off_t *pos)
{
    if (!file || !file->node || !buffer) {
        return -EINVAL;
    }

    if (file->node->type == VFS_VNODE_TYPE_DIR) {
        return -EISDIR;
    }

    // A FAT32 size field is 32 bits; past that is unwritable, not wrappable.
    if (*pos < 0 || (uint64_t)*pos + size > UINT32_MAX) {
        return -EFBIG;
    }
    if (size == 0) {
        return 0;
    }

    int cluster_err = fat32_ensure_start_cluster(file->node);
    if (cluster_err != 0) {
        return cluster_err;
    }

    uint32_t offset = (uint32_t)*pos;
    uint32_t bytes_written = 0;
    int err;
    // On a card that fills up, what fits is written.
    uint64_t end_held = chain_cover(file->node, offset, (uint64_t)offset + size, &err);
    size_t fits = end_held > offset ? (size_t)(end_held - offset) : 0;
    while (bytes_written < fits) {
        int n = write_span(file->node, offset + bytes_written,
                           (const uint8_t *)buffer + bytes_written, fits - bytes_written);
        if (n < 0) {
            err = n;
            break;
        }
        bytes_written += (uint32_t)n;
    }

    if (bytes_written == 0) {
        chain_trim(file->node);
        return err;
    }

    // What landed before a failure is the caller's: the offset and the size
    // have to cover it, or a retry overwrites it.
    vfs_off_t end = *pos + (vfs_off_t)bytes_written;
    if (end > file->node->file_size) {
        file->node->file_size = end;
    }
    if (err != 0) {
        chain_trim(file->node);
    }

    // Also the modification time, which moves whether or not the file grew.
    err = fat32_update_dir_entry(file->node);
    if (err != 0) {
        return err;
    }
    *pos = end;
    return (int)bytes_written;
}

static struct vfs_vnode_ops fat32_vnode_ops;

/*
 * fat32_stamp_entry - Fills in an entry's dates from the wall clock.
 *
 * FAT packs a date as (year-1980)<<9 | month<<5 | day and a time as
 * hour<<11 | minute<<5 | second/2 -- two-second resolution is the format's,
 * not ours. Everything is local time with no zone recorded, which is why two
 * systems can disagree about when the same file was written.
 */
static void fat32_stamp_entry(struct fat32_dir_entry *entry, int created)
{
    int64_t secs = (int64_t)timer_get_wall_time();
    int64_t days = secs / 86400;
    int64_t rem = secs % 86400;

    // Inverse of the era arithmetic in timer_get_wall_time.
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);

    if (y < 1980) {
        y = 1980; // the format cannot represent anything earlier
    }

    uint16_t date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d);
    uint16_t time = (uint16_t)(((rem / 3600) << 11) | ((rem % 3600 / 60) << 5) | (rem % 60 / 2));

    entry->last_mod_date = date;
    entry->last_mod_time = time;
    entry->last_access_date = date;

    if (created) {
        entry->create_date = date;
        entry->create_time = time;
        entry->create_time_ms = 0;
    }
}

// Longest name a directory entry can carry, in characters.
#define FAT32_LFN_MAX_NAME 255

/*
 * fat32_put_slot - Writes one 32-byte entry into its slot on disk.
 *
 * Read-modify-write of the containing sector: a run of LFN entries can span
 * sectors, so the caller places them one slot at a time rather than assuming
 * they share a buffer.
 */
static int fat32_put_slot(const struct fat32_dir_slot *slot, const struct fat32_dir_entry *entry)
{
    struct fat32_dir_entry sector[16];

    if (meta_read(sector, slot->lba, 1) != 0) {
        return -EIO;
    }
    sector[slot->index] = *entry;
    if (disk_write(sector, slot->lba, 1) != 0) {
        return -EIO;
    }
    return 0;
}

/*
 * fat32_clear_lfn_slots - Marks an entry's LFN entries deleted.
 *
 * Removing a name means removing all of it. The LFN entries sit immediately
 * before the 8.3 entry and still spell the old name, so an entry deleted
 * without them leaves fragments that a later scan can still assemble.
 *
 * Slots inside the caller's own sector are edited in that buffer: fat32_dir_walk
 * writes the whole sector back after the callback returns, and would otherwise
 * undo a separate write to it.
 */
static int fat32_clear_lfn_slots(const struct fat32_dir_pos *pos,
                                 struct fat32_dir_entry *sector_base)
{
    for (int k = 0; k < pos->lfn_count; k++) {
        const struct fat32_dir_slot *slot = &pos->lfn_slots[k];

        if (slot->lba == pos->lba) {
            sector_base[slot->index].name[0] = 0xE5;
            continue;
        }

        struct fat32_dir_entry sector[16];
        if (meta_read(sector, slot->lba, 1) != 0) {
            return -EIO;
        }
        sector[slot->index].name[0] = 0xE5;
        if (disk_write(sector, slot->lba, 1) != 0) {
            return -EIO;
        }
    }
    return 0;
}

/*
 * lfn_checksum - Ties LFN entries to the 8.3 entry they name.
 *
 * Every LFN entry carries this checksum of the short name. A tool that does
 * not understand long names can rename or replace the 8.3 entry, and the
 * mismatch is how the orphaned fragments are then recognised as stale.
 */
static uint8_t lfn_checksum(const uint8_t name[8], const uint8_t ext[3])
{
    uint8_t sum = 0;

    for (int i = 0; i < 8; i++) {
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
    }
    for (int i = 0; i < 3; i++) {
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + ext[i]);
    }
    return sum;
}

/*
 * struct lfn_run - A long name being assembled from the fragments before an entry.
 *
 * Fragments sit in descending sequence order, the first flagged 0x40, and all
 * carry the checksum of the short name they belong to. A run that breaks any
 * of that is discarded, so a fragment a FAT tool orphaned is never read as the
 * name of whichever entry happens to follow it.
 */
struct lfn_run {
    char name[FAT32_LFN_BUF_SIZE];
    int active;
    unsigned int next_seq; // sequence the next fragment must carry; 0 once complete
    uint8_t sum;
};

static void lfn_reset(struct lfn_run *run)
{
    // extract_lfn_part writes no terminator, so a shorter name assembled next
    // would keep this one's tail.
    memset(run->name, 0, sizeof(run->name));
    run->active = 0;
    run->next_seq = 0;
}

// Returns 0 when the fragment extends the run, -1 when the run was discarded.
static int lfn_add(struct lfn_run *run, const struct fat32_lfn_entry *lfn)
{
    unsigned int seq = lfn->sequence & 0x3F;

    if (lfn->sequence & 0x40) {
        lfn_reset(run);
        run->active = 1;
        run->next_seq = seq;
        run->sum = lfn->checksum;
    }

    if (!run->active || seq != run->next_seq || lfn->checksum != run->sum
        || extract_lfn_part(lfn, run->name, sizeof(run->name)) != 0) {
        lfn_reset(run);
        return -1;
    }

    run->next_seq--;
    return 0;
}

static int lfn_names(const struct lfn_run *run, const struct fat32_dir_entry *entry)
{
    return run->active && run->next_seq == 0 && run->sum == lfn_checksum(entry->name, entry->ext);
}

// Characters FAT refuses in a short name; a long name may still contain them.
static int short_name_char_ok(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return 1;
    }
    if (c >= '0' && c <= '9') {
        return 1;
    }
    return strchr("$%'-_@~`!(){}^#&", c) != NULL;
}

/*
 * name_fits_83 - True when the name survives the trip through an 8.3 entry.
 *
 * Lowercase counts as not fitting: the 8.3 entry cannot hold it, so a name
 * typed as readme.txt needs LFN entries to come back as anything but
 * README.TXT.
 */
static int name_fits_83(const char *name)
{
    if (name[0] == '\0' || name[0] == '.') {
        return 0;
    }

    int base = 0, ext = 0, dots = 0;
    const char *p = name;

    for (; *p && *p != '.'; p++, base++) {
        if (!short_name_char_ok(*p)) {
            return 0;
        }
    }
    if (*p == '.') {
        dots++;
        for (p++; *p; p++, ext++) {
            if (*p == '.') {
                return 0; // a second dot has no 8.3 spelling
            }
            if (!short_name_char_ok(*p)) {
                return 0;
            }
        }
    }
    (void)dots;
    return base >= 1 && base <= 8 && ext <= 3;
}

struct short_name_taken_ctx {
    const uint8_t *name;
    const uint8_t *ext;
    int taken;
};

static enum fat32_walk_action short_name_taken_cb(struct fat32_dir_entry *entry,
                                                  const struct fat32_dir_pos *pos, void *ctx_,
                                                  int *out_err, int *dirty)
{
    struct short_name_taken_ctx *ctx = ctx_;
    (void)pos;
    (void)out_err;
    (void)dirty;

    if (entry->name[0] == 0x00) {
        return FAT32_WALK_STOP;
    }
    if (entry->name[0] == 0xE5) {
        return FAT32_WALK_CONTINUE;
    }

    if (memcmp(entry->name, ctx->name, 8) == 0 && memcmp(entry->ext, ctx->ext, 3) == 0) {
        ctx->taken = 1;
        return FAT32_WALK_STOP;
    }
    return FAT32_WALK_CONTINUE;
}

// Tails up to this are settled by one scan of the directory.
#define FAT32_ALIAS_SCAN 1024

// Writes BASE~N, shortening the base to make room for the tail.
static int alias_with_tail(const uint8_t *base, int base_len, uint32_t n, uint8_t out[8])
{
    char tail[8];
    int tail_len = snprintf(tail, sizeof(tail), "~%lu", (unsigned long)n);
    if (tail_len <= 0 || tail_len > 7) {
        return -1;
    }

    int keep = base_len + tail_len > 8 ? 8 - tail_len : base_len;
    memcpy(out, base, (size_t)keep);
    memcpy(out + keep, tail, (size_t)tail_len);
    memset(out + keep + tail_len, ' ', (size_t)(8 - keep - tail_len));
    return 0;
}

struct alias_scan_ctx {
    const uint8_t *base;
    int base_len;
    const uint8_t *ext;
    uint8_t taken[FAT32_ALIAS_SCAN / 8 + 1];
};

static enum fat32_walk_action alias_scan_cb(struct fat32_dir_entry *entry,
                                            const struct fat32_dir_pos *pos, void *ctx_,
                                            int *out_err, int *dirty)
{
    struct alias_scan_ctx *ctx = ctx_;
    (void)pos;
    (void)out_err;
    (void)dirty;

    if (entry->name[0] == 0x00) {
        return FAT32_WALK_STOP;
    }
    if (entry->name[0] == 0xE5 || memcmp(entry->ext, ctx->ext, 3) != 0) {
        return FAT32_WALK_CONTINUE;
    }

    int t = 0;
    while (t < 8 && entry->name[t] != '~') {
        t++;
    }
    uint32_t n = 0;
    for (int d = t + 1; d < 8 && entry->name[d] >= '0' && entry->name[d] <= '9'; d++) {
        n = n * 10 + (uint32_t)(entry->name[d] - '0');
    }
    if (t == 8 || n == 0 || n > FAT32_ALIAS_SCAN) {
        return FAT32_WALK_CONTINUE;
    }

    // The number is read off the entry; rebuilding the alias confirms the rest.
    uint8_t alias[8];
    if (alias_with_tail(ctx->base, ctx->base_len, n, alias) == 0
        && memcmp(alias, entry->name, 8) == 0) {
        ctx->taken[n / 8] |= (uint8_t)(1u << (n % 8));
    }
    return FAT32_WALK_CONTINUE;
}

/*
 * generate_short_name - Builds the 8.3 alias a long name is stored under.
 *
 * Follows the usual BASE~N.EXT shape. The tail has to make the alias unique
 * within this directory, because the short name is what every FAT tool that
 * ignores long names will see -- two files sharing one is two files that are
 * the same file.
 */
static int generate_short_name(uint32_t dir_cluster, const char *filename, uint8_t out_name[8],
                               uint8_t out_ext[3])
{
    memset(out_name, ' ', 8);
    memset(out_ext, ' ', 3);

    // Longest trailing extension, as the shell means it.
    const char *dot = NULL;
    for (const char *p = filename; *p; p++) {
        if (*p == '.') {
            dot = p;
        }
    }

    int j = 0;
    for (const char *p = filename; *p && (!dot || p < dot) && j < 6; p++) {
        char c = *p;
        if (c >= 'a' && c <= 'z') {
            c -= 32;
        }
        if (c == ' ') {
            continue;
        }
        out_name[j++] = short_name_char_ok(c) ? (uint8_t)c : (uint8_t)'_';
    }
    if (j == 0) {
        out_name[j++] = '_';
    }

    if (dot) {
        int k = 0;
        for (const char *p = dot + 1; *p && k < 3; p++) {
            char c = *p;
            if (c >= 'a' && c <= 'z') {
                c -= 32;
            }
            out_ext[k++] = short_name_char_ok(c) ? (uint8_t)c : (uint8_t)'_';
        }
    }

    uint8_t base[8];
    memcpy(base, out_name, sizeof(base));

    struct alias_scan_ctx scan = {.base = base, .base_len = j, .ext = out_ext};
    memset(scan.taken, 0, sizeof(scan.taken));
    int scanned = fat32_dir_walk(dir_cluster, /*grow_chain=*/0, alias_scan_cb, &scan);
    if (scanned != 0 && scanned != -ENOENT) {
        return scanned;
    }

    for (uint32_t n = 1; n <= FAT32_ALIAS_SCAN; n++) {
        if (!(scan.taken[n / 8] & (1u << (n % 8)))) {
            return alias_with_tail(base, j, n, out_name) == 0 ? 0 : -EEXIST;
        }
    }

    // Past the scanned range each candidate costs a walk of its own.
    for (uint32_t n = FAT32_ALIAS_SCAN + 1; n < 1000000; n++) {
        if (alias_with_tail(base, j, n, out_name) != 0) {
            break;
        }

        struct short_name_taken_ctx ctx = {.name = out_name, .ext = out_ext, .taken = 0};
        int ret = fat32_dir_walk(dir_cluster, /*grow_chain=*/0, short_name_taken_cb, &ctx);
        if (ret != 0 && ret != -ENOENT) {
            return ret;
        }
        if (!ctx.taken) {
            return 0;
        }
    }
    return -EEXIST;
}

struct find_slots_ctx {
    int needed;
    int found;
    uint32_t last; // ordinal of the run's latest slot
    struct fat32_dir_slot *out;
};

/*
 * A long name's LFN entries and its 8.3 entry must be consecutive, so the
 * slots are claimed as one run. Anything from the end-of-directory marker
 * onward is free -- fat32_dir_walk zeroes a directory cluster when it grows
 * one, so there is no stale data past the marker to mistake for an entry.
 */
static enum fat32_walk_action find_slots_cb(struct fat32_dir_entry *entry,
                                            const struct fat32_dir_pos *pos, void *ctx_,
                                            int *out_err, int *dirty)
{
    struct find_slots_ctx *ctx = ctx_;
    (void)out_err;

    uint8_t first = entry->name[0];
    if (first != 0x00 && first != 0xE5) {
        ctx->found = 0; // a live entry breaks the run
        return FAT32_WALK_CONTINUE;
    }

    // Live LFN slots are never shown here, so a gap in the ordinals is one.
    if (ctx->found > 0 && pos->ordinal != ctx->last + 1) {
        ctx->found = 0;
    }
    ctx->last = pos->ordinal;

    ctx->out[ctx->found].lba = pos->lba;
    ctx->out[ctx->found].index = pos->entry_index;
    ctx->found++;

    if (ctx->found == ctx->needed) {
        return FAT32_WALK_STOP;
    }

    if (first == 0x00) {
        /*
         * Claim the marker so the walk does not stop here: everything after it
         * is free, and the run still needs more slots. Writing a deleted mark
         * is safe either way -- if the walk then fails to grow the directory,
         * the slot is simply free again.
         */
        entry->name[0] = 0xE5;
        *dirty = 1;
    }
    return FAT32_WALK_CONTINUE;
}

/*
 * fat32_write_dir_entries - Adds one name to a directory.
 *
 * A name that fits 8.3 is a single entry, as before. Anything else -- longer,
 * lowercase, or carrying characters 8.3 has no room for -- is stored as LFN
 * entries followed by a generated 8.3 alias. The LFN entries go on disk in
 * reverse order, last fragment first, which is what lets a reader assemble the
 * name having seen only the entries preceding the one it matched. The slot the
 * 8.3 entry went to is left in *at.
 */
static int fat32_write_dir_entries(uint32_t dir_cluster, const char *filename,
                                   struct fat32_dir_entry *short_entry, struct fat32_dir_slot *at)
{
    size_t len = strlen(filename);
    if (len > FAT32_LFN_MAX_NAME) {
        return -ENAMETOOLONG;
    }

    int n_lfn = 0;
    short_entry->case_flags = 0; // a renamed entry brings those of its old name
    if (name_fits_83(filename)) {
        name_as_83(filename, short_entry->name, short_entry->ext);
    } else {
        int ret = generate_short_name(dir_cluster, filename, short_entry->name, short_entry->ext);
        if (ret != 0) {
            return ret;
        }
        n_lfn = (int)((len + 12) / 13);
    }

    struct fat32_dir_slot slots[FAT32_LFN_MAX_ENTRIES + 1];
    struct find_slots_ctx ctx = {.needed = n_lfn + 1, .found = 0, .out = slots};

    int ret = fat32_dir_walk(dir_cluster, /*grow_chain=*/1, find_slots_cb, &ctx);
    if (ret != 0 && ret != -ENOENT) {
        return ret;
    }
    if (ctx.found < ctx.needed) {
        return -ENOSPC;
    }

    uint8_t checksum = lfn_checksum(short_entry->name, short_entry->ext);

    // Fragment n (1-based) holds characters [(n-1)*13, n*13). On disk the
    // highest-numbered fragment comes first, so slot k holds fragment n_lfn-k.
    for (int k = 0; k < n_lfn; k++) {
        int seq = n_lfn - k;

        struct fat32_lfn_entry lfn;
        memset(&lfn, 0, sizeof(lfn));
        lfn.sequence = (uint8_t)(seq == n_lfn ? (0x40 | seq) : seq);
        lfn.attributes = 0x0F;
        lfn.type = 0;
        lfn.checksum = checksum;
        lfn.first_cluster = 0;

        uint16_t chars[13];
        for (int c = 0; c < 13; c++) {
            size_t idx = (size_t)(seq - 1) * 13 + (size_t)c;
            if (idx < len) {
                chars[c] = (uint16_t)(uint8_t)filename[idx];
            } else if (idx == len) {
                chars[c] = 0x0000; // terminator
            } else {
                chars[c] = 0xFFFF; // padding
            }
        }
        memcpy(lfn.name1, &chars[0], sizeof(lfn.name1));
        memcpy(lfn.name2, &chars[5], sizeof(lfn.name2));
        memcpy(lfn.name3, &chars[11], sizeof(lfn.name3));

        ret = fat32_put_slot(&slots[k], (struct fat32_dir_entry *)&lfn);
        if (ret != 0) {
            return ret;
        }
    }

    *at = slots[n_lfn];
    return fat32_put_slot(at, short_entry);
}

static int fat32_free_cluster_chain(uint32_t start_cluster)
{
    uint32_t fat[128];
    uint32_t freed[128];
    uint32_t current = start_cluster;
    while (cluster_valid(current)) {
        // All of the chain that one FAT sector holds goes in a single write per copy.
        uint32_t sector = current / 128;
        if (meta_read(fat, current_fs.fat_lba_start + sector, 1) != 0) {
            return -EIO;
        }
        uint32_t n = 0;
        while (n < 128 && cluster_valid(current) && current / 128 == sector) {
            uint32_t at = current % 128;
            freed[n++] = at;
            current = fat[at] & FAT32_CLUSTER_MASK;
            fat[at] = 0;
        }
        for (uint32_t i = 0; i < current_fs.num_fats; i++) {
            uint32_t lba = current_fs.fat_lba_start + i * current_fs.sectors_per_fat + sector;
            if (meta_read(fat, lba, 1) != 0) {
                return -EIO;
            }
            int count = 0;
            for (uint32_t k = 0; k < n; k++) {
                count += fat_set(fat, freed[k], 0);
            }
            if (disk_write(fat, lba, 1) != 0) {
                return -EIO;
            }
            count_freed(i == 0 ? count : 0);
        }
    }
    return 0;
}

#ifdef CONFIG_TESTS
uint32_t fat32_test_entry_size(const struct vfs_file *file)
{
    const struct fat32_dir_slot *slot = &node_data(file->node)->slot;
    struct fat32_dir_entry sector[16];
    kmutex_lock(&fat32_lock);
    int err = meta_read(sector, slot->lba, 1);
    kmutex_unlock(&fat32_lock);
    return err == 0 ? sector[slot->index].size : UINT32_MAX;
}
#endif

#ifdef CONFIG_TESTS
uint32_t fat32_test_chain_length(const struct vfs_file *file)
{
    kmutex_lock(&fat32_lock);
    uint32_t n = 0;
    for (uint32_t c = node_cluster(file->node); cluster_valid(c); c = get_next_cluster(c)) {
        n++;
    }
    kmutex_unlock(&fat32_lock);
    return n;
}
#endif

struct lookup_ctx {
    const char *filename;
    struct fat32_dir_entry entry;
    struct fat32_dir_slot slot;
    char name[FAT32_LFN_BUF_SIZE];
};

#ifdef CONFIG_TESTS
static unsigned long dir_walks;
#endif

static int fat32_dir_walk(uint32_t parent_cluster, int grow_chain, fat32_dir_walk_cb cb, void *ctx_)
{
#ifdef CONFIG_TESTS
    dir_walks++;
#endif
    uint32_t cluster = parent_cluster;
    struct fat32_dir_entry dirs[16];

    struct lfn_run run;
    lfn_reset(&run);

    // Where the LFN entries for the name being assembled live, so a caller
    // that removes the entry can clear them in the same pass.
    struct fat32_dir_slot lfn_slots[FAT32_LFN_MAX_ENTRIES];
    int lfn_count = 0;
    uint32_t ordinal = 0;

    // Nothing in a cluster cycle is EOC or out of range, so only a cap ends it.
    uint32_t visited = 0;

    while (cluster_valid(cluster)) {
        if (++visited > FAT32_MAX_DIR_CLUSTERS) {
            pr_err("fat32: directory chain at cluster %u does not terminate\n", parent_cluster);
            return -EIO;
        }

        uint32_t lba = cluster_to_lba(cluster);
        for (int s = 0; s < (int)current_fs.sectors_per_cluster; s++) {
            if (meta_read(&dirs, lba + s, 1) != 0) {
                return -EIO;
            }
            for (int i = 0; i < 16; i++, ordinal++) {
                // LFN-continuation entries are consumed here and never shown
                // to cb; a deleted or end-marker byte always wins over that.
                if (dirs[i].attributes == 0x0F && dirs[i].name[0] != 0x00
                    && dirs[i].name[0] != 0xE5) {
                    struct fat32_lfn_entry *lfn = (struct fat32_lfn_entry *)&dirs[i];
                    if (lfn->sequence & 0x40) {
                        lfn_count = 0;
                    }
                    if (lfn_add(&run, lfn) != 0) {
                        lfn_count = 0;
                        continue;
                    }
                    if (lfn_count < FAT32_LFN_MAX_ENTRIES) {
                        lfn_slots[lfn_count].lba = lba + (uint32_t)s;
                        lfn_slots[lfn_count].index = i;
                        lfn_count++;
                    }
                    continue;
                }

                int named = lfn_names(&run, &dirs[i]);
                int out_err = 0;
                int dirty = 0;
                struct fat32_dir_pos pos = {
                    .lba = lba + (uint32_t)s,
                    .sector_index = s,
                    .entry_index = i,
                    .lfn_name = run.name,
                    .has_lfn = named,
                    .lfn_slots = lfn_slots,
                    .lfn_count = named ? lfn_count : 0,
                    .ordinal = ordinal,
                };
                enum fat32_walk_action action = cb(&dirs[i], &pos, ctx_, &out_err, &dirty);

                if (dirty) {
                    if (disk_write(&dirs, lba + s, 1) != 0) {
                        return -EIO;
                    }
                }

                switch (action) {
                    case FAT32_WALK_STOP:
                        return 0;
                    case FAT32_WALK_ERROR:
                        return out_err;
                    case FAT32_WALK_CONTINUE:
                        break;
                }

                lfn_reset(&run);
                lfn_count = 0;

                // Nothing valid follows the end marker: stop the whole walk
                // right here, unless cb already claimed this slot above.
                if (dirs[i].name[0] == 0x00) {
                    return -ENOENT;
                }
            }
        }

        uint32_t next = get_next_cluster(cluster);
        if (next == FAT32_CLUSTER_IOERR) {
            return -EIO;
        }
        if (next >= FAT32_CLUSTER_EOC_MIN) {
            if (!grow_chain) {
                return -ENOENT;
            }
            next = extend_cluster_chain(cluster);
            if (next == 0) {
                return -ENOSPC;
            }
        }
        cluster = next;
    }
    return -ENOENT;
}

// Set in an entry when its short name, or that name's extension, was given in lower case.
#define CASE_LOWER_BASE 0x08
#define CASE_LOWER_EXT  0x10

static size_t append_short(char *out, size_t len, const uint8_t *chars, int count, int lower)
{
    for (int i = 0; i < count; i++) {
        uint8_t c = chars[i];
        if (c != ' ' && c != 0) {
            out[len++] = (char)(lower && c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        }
    }
    return len;
}

// The name an entry is shown under: its long name, or its short one in the case it records.
static void entry_name(const struct fat32_dir_entry *entry, const char *lfn,
                       char out[FAT32_LFN_BUF_SIZE])
{
    if (lfn) {
        strncpy(out, lfn, FAT32_LFN_BUF_SIZE - 1);
        out[FAT32_LFN_BUF_SIZE - 1] = '\0';
        return;
    }

    size_t len = append_short(out, 0, entry->name, 8, entry->case_flags & CASE_LOWER_BASE);
    if (entry->ext[0] != ' ' && entry->ext[0] != 0) {
        out[len++] = '.';
        len = append_short(out, len, entry->ext, 3, entry->case_flags & CASE_LOWER_EXT);
    }
    out[len] = '\0';
}

static enum fat32_walk_action lookup_cb(struct fat32_dir_entry *entry,
                                        const struct fat32_dir_pos *pos, void *ctx_, int *out_err,
                                        int *dirty)
{
    struct lookup_ctx *ctx = ctx_;
    (void)out_err;
    (void)dirty;

    if (entry->name[0] == 0x00 || entry->name[0] == 0xE5) {
        return FAT32_WALK_CONTINUE;
    }
    if (!entry_named(ctx->filename, entry, pos)) {
        return FAT32_WALK_CONTINUE;
    }

    ctx->entry = *entry;
    ctx->slot.lba = pos->lba;
    ctx->slot.index = pos->entry_index;
    entry_name(entry, pos->has_lfn ? pos->lfn_name : NULL, ctx->name);
    return FAT32_WALK_STOP;
}

// Returns 0 with *out holding a reference, -ENOENT when dir has no such name, or another error.
static int fat32_find(struct vfs_vnode *dir, const char *filename, struct vfs_vnode **out)
{
    if (dir_removed(dir)) {
        return -ENOENT;
    }

    struct lookup_ctx ctx = {.filename = filename};
    int ret = fat32_dir_walk(node_cluster(dir), 0, lookup_cb, &ctx);
    if (ret != 0) {
        return ret;
    }

    enum vfs_vnode_type type =
        (ctx.entry.attributes & 0x10) ? VFS_VNODE_TYPE_DIR : VFS_VNODE_TYPE_REGULAR;
    struct vfs_vnode *node = node_get(type, entry_cluster(&ctx.entry), &ctx.slot);
    if (!node) {
        return -ENOMEM;
    }
    // A vnode just made, and not the root, which a corrupt entry can name.
    if (!node->parent && node_data(node)->slot.lba != 0) {
        node->file_size = ctx.entry.size;
        strcpy(node->name, ctx.name);
        atomic_inc(&dir->refcount);
        node->parent = dir;
    }
    *out = node;
    return 0;
}

// Whether dir has the name, as 1 or 0, or an error.
static int fat32_name_exists(struct vfs_vnode *dir, const char *name)
{
    struct vfs_vnode *existing;
    int ret = fat32_find(dir, name, &existing);
    if (ret == 0) {
        vfs_vnode_put(existing);
        return 1;
    }
    return ret == -ENOENT ? 0 : ret;
}

// A file's inode number is where its entry is: an empty file has no cluster to be known by.
static uint32_t slot_ino(uint32_t lba, uint32_t index)
{
    return (lba - current_fs.data_lba_start) * 16 + index + 1;
}

static int fat32_vfs_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    if (file->node->type != VFS_VNODE_TYPE_DIR) {
        return -ENOTDIR;
    }

    struct dirent *dirent_buf = (struct dirent *)buffer;
    size_t max_entries = count / sizeof(struct dirent);
    int entries_read = 0;

    uint32_t cluster = node_cluster(file->node);
    uint32_t bytes_per_cluster = current_fs.sectors_per_cluster * 512;

    if (file->offset / bytes_per_cluster > FAT32_MAX_DIR_CLUSTERS) {
        return 0;
    }

    uint32_t clusters_to_skip = (uint32_t)(file->offset / bytes_per_cluster);
    for (uint32_t i = 0; i < clusters_to_skip; i++) {
        cluster = get_next_cluster(cluster);
        if (cluster >= FAT32_CLUSTER_EOC_MIN) {
            return 0;
        }
    }

    struct lfn_run run;
    lfn_reset(&run);

    struct fat32_dir_entry dirs[16];
    uint32_t visited = 0;

    while (cluster_valid(cluster) && entries_read < (int)max_entries) {
        if (++visited > FAT32_MAX_DIR_CLUSTERS) {
            pr_err("fat32: directory chain at cluster %u does not terminate\n",
                   node_cluster(file->node));
            return -EIO;
        }

        uint32_t offset_in_cluster = (uint32_t)(file->offset % bytes_per_cluster);
        uint32_t start_sector = offset_in_cluster / 512;

        for (uint32_t s = start_sector;
             s < current_fs.sectors_per_cluster && entries_read < (int)max_entries; s++) {
            uint32_t lba = cluster_to_lba(cluster) + s;
            if (meta_read(&dirs, lba, 1) != 0) {
                return -EIO;
            }

            uint32_t start_entry = (uint32_t)((file->offset % 512) / 32);
            for (int i = (int)start_entry; i < 16 && entries_read < (int)max_entries; i++) {
                file->offset += 32;

                if (dirs[i].name[0] == 0x00) {
                    return entries_read;
                }

                if (dirs[i].name[0] == 0xE5) {
                    lfn_reset(&run);
                    continue;
                }
                if (dirs[i].attributes == 0x0F) {
                    lfn_add(&run, (struct fat32_lfn_entry *)&dirs[i]);
                    continue;
                }
                // Skip . and .., and the volume label, which is not a file.
                if (dirs[i].name[0] == '.' || (dirs[i].attributes & 0x08)) {
                    lfn_reset(&run);
                    continue;
                }

                struct dirent *ent = &dirent_buf[entries_read];
                entry_name(&dirs[i], lfn_names(&run, &dirs[i]) ? run.name : NULL, ent->d_name);

                lfn_reset(&run);
                ent->d_ino = slot_ino(lba, (uint32_t)i);
                entries_read++;
            }
        }
        cluster = get_next_cluster(cluster);
    }

    return entries_read;
}

// Stops as soon as it sees anything that isn't deleted, ".", or "..";
// fat32_dir_is_empty turns that outcome (or the lack of one) into a bool.
static enum fat32_walk_action dir_empty_cb(struct fat32_dir_entry *entry,
                                           const struct fat32_dir_pos *pos, void *ctx_,
                                           int *out_err, int *dirty)
{
    (void)pos;
    (void)ctx_;
    (void)out_err;
    (void)dirty;

    if (entry->name[0] == 0x00 || entry->name[0] == 0xE5 || entry->name[0] == '.') {
        return FAT32_WALK_CONTINUE;
    }
    return FAT32_WALK_STOP; // found a real entry: not empty
}

// Whether a directory holds anything but "." and "..", as its own small walk
// over that directory. Returns 1 if empty, 0 if not, or a negative error.
static int fat32_dir_is_empty(uint32_t cluster)
{
    int ret = fat32_dir_walk(cluster, 0, dir_empty_cb, NULL);
    if (ret == -ENOENT) {
        return 1; // walked off the end without seeing a real entry
    }
    if (ret == 0) {
        return 0; // dir_empty_cb stopped on a real entry
    }
    return ret;
}

/*
 * Removing a name and releasing its clusters are two separate on-disk writes,
 * and the order between them is what decides how a crash in the middle lands.
 *
 * Entry first, then chain: an interrupted delete leaves clusters allocated with
 * nothing referring to them -- space a scan can reclaim later.
 *
 * Chain first, then entry: an interrupted delete leaves a live-looking entry
 * pointing at clusters the allocator has already handed to the next file. Two
 * files then share data, and unlinking either frees the other's.
 *
 * So the callback never frees anything. It marks the entry and reports the
 * chain through its context; fat32_remove_entry releases it only once the walk
 * has written the entry back.
 */
struct remove_entry_ctx {
    const char *name;
    int want_dir;           // rmdir refuses a file, unlink refuses a directory
    uint32_t freed_cluster; // chain to release once the entry is on disk
    struct fat32_dir_slot slot;
};

static enum fat32_walk_action remove_entry_cb(struct fat32_dir_entry *entry,
                                              const struct fat32_dir_pos *pos, void *ctx_,
                                              int *out_err, int *dirty)
{
    struct remove_entry_ctx *ctx = ctx_;

    if (entry->name[0] == 0x00 || entry->name[0] == 0xE5) {
        return FAT32_WALK_CONTINUE;
    }
    if (!entry_named(ctx->name, entry, pos)) {
        return FAT32_WALK_CONTINUE;
    }

    int is_dir = (entry->attributes & 0x10) != 0;
    if (ctx->want_dir && !is_dir) {
        *out_err = -ENOTDIR;
        return FAT32_WALK_ERROR;
    }
    if (!ctx->want_dir && is_dir) {
        *out_err = -EISDIR;
        return FAT32_WALK_ERROR;
    }

    uint32_t target_cluster = ((uint32_t)entry->cluster_high << 16) | entry->cluster_low;

    if (ctx->want_dir) {
        int empty = fat32_dir_is_empty(target_cluster);
        if (empty < 0) {
            *out_err = empty;
            return FAT32_WALK_ERROR;
        }
        if (!empty) {
            *out_err = -ENOTEMPTY;
            return FAT32_WALK_ERROR;
        }
    }

    // entry points into the walk's sector buffer; back up to its first entry.
    int lfn_err = fat32_clear_lfn_slots(pos, entry - pos->entry_index);
    if (lfn_err != 0) {
        *out_err = lfn_err;
        return FAT32_WALK_ERROR;
    }

    entry->name[0] = 0xE5;
    *dirty = 1;
    ctx->freed_cluster = target_cluster;
    ctx->slot.lba = pos->lba;
    ctx->slot.index = pos->entry_index;
    return FAT32_WALK_STOP;
}

static int fat32_remove_entry(uint32_t parent_cluster, const char *name, int want_dir)
{
    struct remove_entry_ctx ctx = {.name = name, .want_dir = want_dir, .freed_cluster = 0};

    int ret = fat32_dir_walk(parent_cluster, 0, remove_entry_cb, &ctx);
    if (ret != 0) {
        return ret;
    }

    return fat32_release_chain(ctx.freed_cluster, &ctx.slot);
}

static int fat32_unlink(struct vfs_vnode *parent, const char *name)
{
    return fat32_remove_entry(node_cluster(parent), name, 0);
}

static int fat32_rmdir(struct vfs_vnode *parent, const char *name)
{
    return fat32_remove_entry(node_cluster(parent), name, 1);
}

static int fat32_mkdir(struct vfs_vnode *parent, const char *name)
{
    if (strlen(name) > 255) {
        return -EINVAL;
    }

    if (dir_removed(parent)) {
        return -ENOENT;
    }
    int exists = fat32_name_exists(parent, name);
    if (exists != 0) {
        return exists < 0 ? exists : -EEXIST;
    }

    uint32_t new_cluster = allocate_cluster();
    if (new_cluster == 0) {
        return -ENOSPC;
    }

    // Nothing on disk refers to the cluster until the entry lands, so every
    // failure below has to free it.
    if (zero_cluster(new_cluster) != 0) {
        fat32_free_cluster_chain(new_cluster);
        return -EIO;
    }

    struct fat32_dir_entry sector[16];
    memset(sector, 0, sizeof(sector));

    memset(sector[0].name, ' ', 8);
    sector[0].name[0] = '.';
    memset(sector[0].ext, ' ', 3);
    sector[0].attributes = 0x10;
    sector[0].cluster_high = new_cluster >> 16;
    sector[0].cluster_low = new_cluster & 0xFFFF;

    memset(sector[1].name, ' ', 8);
    sector[1].name[0] = '.';
    sector[1].name[1] = '.';
    memset(sector[1].ext, ' ', 3);
    sector[1].attributes = 0x10;
    uint32_t parent_cluster = node_cluster(parent);
    uint32_t dotdot = dotdot_cluster(parent_cluster);
    sector[1].cluster_high = dotdot >> 16;
    sector[1].cluster_low = dotdot & 0xFFFF;

    if (disk_write(sector, cluster_to_lba(new_cluster), 1) != 0) {
        fat32_free_cluster_chain(new_cluster);
        return -EIO;
    }

    struct fat32_dir_entry new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    new_entry.attributes = 0x10;
    new_entry.cluster_high = new_cluster >> 16;
    new_entry.cluster_low = new_cluster & 0xFFFF;
    new_entry.size = 0;
    fat32_stamp_entry(&new_entry, /*created=*/1);

    struct fat32_dir_slot at;
    int err = fat32_write_dir_entries(parent_cluster, name, &new_entry, &at);
    if (err != 0) {
        fat32_free_cluster_chain(new_cluster);
    }
    return err;
}

struct rename_find_ctx {
    const char *name;
    struct fat32_dir_entry entry;
    struct fat32_dir_slot slot;

    // Copied out of the walk, whose array is gone once it returns.
    struct fat32_dir_slot lfn_slots[FAT32_LFN_MAX_ENTRIES];
    int lfn_count;
};

static enum fat32_walk_action rename_find_cb(struct fat32_dir_entry *entry,
                                             const struct fat32_dir_pos *pos, void *ctx_,
                                             int *out_err, int *dirty)
{
    struct rename_find_ctx *ctx = ctx_;
    (void)out_err;
    (void)dirty;

    if (entry->name[0] == 0x00 || entry->name[0] == 0xE5) {
        return FAT32_WALK_CONTINUE;
    }
    if (!entry_named(ctx->name, entry, pos)) {
        return FAT32_WALK_CONTINUE;
    }

    ctx->entry = *entry;
    ctx->slot.lba = pos->lba;
    ctx->slot.index = pos->entry_index;

    ctx->lfn_count = pos->lfn_count;
    for (int k = 0; k < pos->lfn_count; k++) {
        ctx->lfn_slots[k] = pos->lfn_slots[k];
    }
    return FAT32_WALK_STOP;
}

// A directory's ".." is its second slot.
static int fat32_set_dotdot(uint32_t dir_cluster, uint32_t parent_cluster)
{
    struct fat32_dir_entry sector[16];
    uint32_t lba = cluster_to_lba(dir_cluster);

    if (meta_read(sector, lba, 1) != 0) {
        return -EIO;
    }
    if (sector[1].name[0] != '.' || sector[1].name[1] != '.') {
        return 0;
    }

    uint32_t dotdot = dotdot_cluster(parent_cluster);
    sector[1].cluster_high = (uint16_t)(dotdot >> 16);
    sector[1].cluster_low = (uint16_t)(dotdot & 0xFFFF);
    return disk_write(sector, lba, 1) != 0 ? -EIO : 0;
}

static int fat32_rename(struct vfs_vnode *old_parent, const char *old_name,
                        struct vfs_vnode *new_parent, const char *new_name,
                        char stored[VFS_NAME_SIZE])
{
    if (old_parent->ops != &fat32_vnode_ops || new_parent->ops != &fat32_vnode_ops) {
        return -EXDEV;
    }
    if (dir_removed(new_parent)) {
        return -ENOENT;
    }

    uint32_t old_cluster = node_cluster(old_parent);
    struct rename_find_ctx ctx = {.name = old_name};
    int found = fat32_dir_walk(old_cluster, 0, rename_find_cb, &ctx);
    if (found != 0) {
        return found;
    }

    uint32_t new_parent_cluster = node_cluster(new_parent);
    int is_dir = (ctx.entry.attributes & 0x10) != 0;

    // An existing target is replaced once the kinds agree. Finding the entry
    // being renamed is a change of case, not a target.
    struct rename_find_ctx target = {.name = new_name};
    int t = fat32_dir_walk(new_parent_cluster, 0, rename_find_cb, &target);
    if (t != 0 && t != -ENOENT) {
        return t;
    }

    uint32_t replaced = 0; // the target's chain, freed once no entry names it
    int has_vnode = 0;     // or by the release of the target's vnode

    if (t == 0 && (target.slot.lba != ctx.slot.lba || target.slot.index != ctx.slot.index)) {
        int target_is_dir = (target.entry.attributes & 0x10) != 0;
        if (is_dir != target_is_dir) {
            return is_dir ? -ENOTDIR : -EISDIR;
        }

        uint32_t target_cluster =
            ((uint32_t)target.entry.cluster_high << 16) | (uint32_t)target.entry.cluster_low;
        if (target_is_dir) {
            int empty = fat32_dir_is_empty(target_cluster);
            if (empty <= 0) {
                return empty < 0 ? empty : -ENOTEMPTY;
            }
        }

        // The source takes over the target's entry, name and all, so there is
        // no moment at which the target name is missing and no slot to find.
        struct fat32_dir_entry sector[16];
        if (meta_read(sector, target.slot.lba, 1) != 0) {
            return -EIO;
        }
        struct fat32_dir_entry taken = ctx.entry;
        memcpy(taken.name, target.entry.name, sizeof(taken.name));
        memcpy(taken.ext, target.entry.ext, sizeof(taken.ext));
        taken.case_flags = target.entry.case_flags;
        sector[target.slot.index] = taken;
        if (disk_write(sector, target.slot.lba, 1) != 0) {
            return -EIO;
        }

        uint32_t source_cluster =
            ((uint32_t)ctx.entry.cluster_high << 16) | (uint32_t)ctx.entry.cluster_low;
        // A corrupt volume can have both entries name one chain, which is then still in use.
        if (target_cluster != source_cluster || target_cluster < 2) {
            replaced = target_cluster;
            has_vnode = nodes_move(&target.slot, NULL) > 0;
        }
        nodes_move(&ctx.slot, &target.slot);
    } else {
        struct fat32_dir_entry new_entry = ctx.entry;
        struct fat32_dir_slot at;
        int res = fat32_write_dir_entries(new_parent_cluster, new_name, &new_entry, &at);
        if (res != 0) {
            return res;
        }
        nodes_move(&ctx.slot, &at);
        if (name_fits_83(new_name)) {
            entry_name(&new_entry, NULL, stored);
        }
    }

    /*
     * The new name is on disk now, so the old one can go. Deleting it second
     * is deliberate: a crash between the two leaves the file reachable under
     * both names, where the other order would leave it reachable under
     * neither.
     *
     * Re-read the slot rather than trusting a buffer from the earlier walk --
     * the insert above may have grown or rewritten the directory.
     */
    struct fat32_dir_entry dirs[16];
    if (meta_read(&dirs, ctx.slot.lba, 1) != 0) {
        return -EIO;
    }
    dirs[ctx.slot.index].name[0] = 0xE5;
    if (disk_write(&dirs, ctx.slot.lba, 1) != 0) {
        return -EIO;
    }

    // The old name's LFN entries spell the old name and must go with it.
    for (int k = 0; k < ctx.lfn_count; k++) {
        struct fat32_dir_entry sector[16];
        if (meta_read(sector, ctx.lfn_slots[k].lba, 1) != 0) {
            return -EIO;
        }
        sector[ctx.lfn_slots[k].index].name[0] = 0xE5;
        if (disk_write(sector, ctx.lfn_slots[k].lba, 1) != 0) {
            return -EIO;
        }
    }

    // Last, so a crash before this leaks the chain rather than cross-links it.
    if (!has_vnode) {
        fat32_release_chain(replaced, &(struct fat32_dir_slot){0});
    }

    // The rename has happened by now; a stale ".." is for fsck, not the caller.
    if (is_dir && new_parent_cluster != old_cluster
        && fat32_set_dotdot(entry_cluster(&ctx.entry), new_parent_cluster) != 0) {
        pr_err("fat32: could not update .. of a moved directory\n");
    }
    return 0;
}

static int fat32_create(struct vfs_vnode *parent, const char *name)
{
    // Checked under fat32_lock, so a create racing another on one name loses instead of doubling it.
    if (dir_removed(parent)) {
        return -ENOENT;
    }
    int exists = fat32_name_exists(parent, name);
    if (exists != 0) {
        return exists < 0 ? exists : -EEXIST;
    }

    /*
     * Allocate the first cluster up front so the file has a unique, stable
     * start cluster from creation. internal_info (the start cluster) is the
     * page-cache key; leaving it 0 until the first write makes every empty
     * file alias the same key and cross-contaminate their cached pages.
     */
    uint32_t new_cluster = allocate_cluster();
    if (new_cluster == 0) {
        return -ENOSPC;
    }

    // Zero the cluster so stale data from a deleted file cannot surface.
    if (zero_cluster(new_cluster) != 0) {
        fat32_free_cluster_chain(new_cluster);
        return -EIO;
    }

    struct fat32_dir_entry new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    new_entry.attributes = 0x20; // archive = regular file
    new_entry.cluster_high = (uint16_t)(new_cluster >> 16);
    new_entry.cluster_low = (uint16_t)(new_cluster & 0xFFFF);
    new_entry.size = 0;
    fat32_stamp_entry(&new_entry, /*created=*/1);

    uint32_t parent_cluster = node_cluster(parent);
    struct fat32_dir_slot at;
    int res = fat32_write_dir_entries(parent_cluster, name, &new_entry, &at);
    if (res != 0) {
        fat32_free_cluster_chain(new_cluster);
    }
    return res;
}

// Unpacks a FAT date/time pair into seconds since the Unix epoch.
static time_t fat32_decode_time(uint16_t date, uint16_t time)
{
    if (date == 0) {
        return 0; // never stamped
    }

    int year = 1980 + (date >> 9);
    int month = (date >> 5) & 0x0F;
    int day = date & 0x1F;
    int hour = time >> 11;
    int min = (time >> 5) & 0x3F;
    int sec = (time & 0x1F) * 2;

    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    return timer_civil_to_epoch(year, month, day, hour, min, sec);
}

/*
 * fat32_stat - Adds the times and the inode number to what the VFS already filled in.
 *
 * They live in the directory entry rather than on the vnode. FAT has no change-time, so st_ctime
 * reports creation, which is what the field means on the systems this format came from.
 */
static int fat32_stat(struct vfs_vnode *node, struct stat *buf)
{
    const struct fat32_dir_slot *slot = &node_data(node)->slot;
    if (slot->lba == 0) {
        return 0; // no entry names it
    }
    buf->st_ino = slot_ino(slot->lba, (uint32_t)slot->index);

    struct fat32_dir_entry sector[16];
    if (meta_read(sector, slot->lba, 1) != 0) {
        return -EIO;
    }
    const struct fat32_dir_entry *entry = &sector[slot->index];

    buf->st_mtime = (uint32_t)fat32_decode_time(entry->last_mod_date, entry->last_mod_time);
    buf->st_ctime = (uint32_t)fat32_decode_time(entry->create_date, entry->create_time);
    buf->st_atime = buf->st_mtime;
    return 0;
}

static int fat32_op_stat(struct vfs_vnode *node, struct stat *buf)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_stat(node, buf);
    kmutex_unlock(&fat32_lock);
    return r;
}

/*
 * Registered vnode ops. Each is a thin wrapper that serializes a FAT32 entry
 * point under fat32_lock; the internal helpers above assume the lock is held.
 * The lock is recursive so page-cache eviction can re-enter write_page while a
 * read/write already holds it.
 */
static int fat32_op_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *pos)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_vfs_read(file, buffer, size, pos, 0);
    kmutex_unlock(&fat32_lock);
    return r;
}

static int fat32_op_read_user(struct vfs_file *file, void *ubuf, size_t size, vfs_off_t *pos)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_vfs_read(file, ubuf, size, pos, 1);
    kmutex_unlock(&fat32_lock);
    return r;
}

static int fat32_op_write(struct vfs_file *file, const void *buffer, size_t size, vfs_off_t *pos)
{
    kmutex_lock(&fat32_lock);
    // The end is read under the lock, or two appenders would both write at the same one.
    if (file->flags & O_APPEND) {
        *pos = file->node->file_size;
    }
    int r = fat32_vfs_write(file, buffer, size, pos);
    kmutex_unlock(&fat32_lock);
    return r;
}

static struct vfs_vnode *fat32_op_lookup(struct vfs_vnode *dir, const char *name)
{
    kmutex_lock(&fat32_lock);
    struct vfs_vnode *n = NULL;
    int err = fat32_find(dir, name, &n);
    kmutex_unlock(&fat32_lock);
    return err == 0 || err == -ENOENT ? n : VFS_LOOKUP_ERROR(err);
}

static int fat32_op_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_vfs_readdir(file, buffer, count);
    kmutex_unlock(&fat32_lock);
    return r;
}

static int fat32_op_write_page(struct vfs_vnode *node, size_t page_index, void *page_buffer,
                               size_t valid_bytes)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_write_page(node, page_index, page_buffer, valid_bytes);
    kmutex_unlock(&fat32_lock);
    return r;
}

static int fat32_op_mkdir(struct vfs_vnode *parent, const char *name)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_mkdir(parent, name);
    unlock_flushed();
    return r;
}

static int fat32_op_create(struct vfs_vnode *parent, const char *name)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_create(parent, name);
    unlock_flushed();
    return r;
}

static int fat32_op_rmdir(struct vfs_vnode *parent, const char *name)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_rmdir(parent, name);
    unlock_flushed();
    return r;
}

static int fat32_op_unlink(struct vfs_vnode *parent, const char *name)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_unlink(parent, name);
    unlock_flushed();
    return r;
}

static int fat32_op_rename(struct vfs_vnode *old_parent, const char *old_name,
                           struct vfs_vnode *new_parent, const char *new_name,
                           char stored[VFS_NAME_SIZE])
{
    kmutex_lock(&fat32_lock);
    int r = fat32_rename(old_parent, old_name, new_parent, new_name, stored);
    unlock_flushed();
    return r;
}

static int fat32_truncate(struct vfs_vnode *node, vfs_off_t length)
{
    if (length > node->file_size) {
        return -ENOTSUP; // grow: TODO, first cut
    }
    if (length == node->file_size) {
        return 0; // no-op
    }

    node_data(node)->cursor_index = 0;
    node_data(node)->cursor_cluster = 0;

    /*
     * Same ordering rule as fat32_remove_entry: shrink the entry before the
     * chain, never the reverse.
     */
    uint32_t start_cluster = node_cluster(node);
    uint32_t new_tail; // cluster to cap with an end-of-chain marker
    uint32_t doomed;   // first cluster of the chain to release

    void *old_internal = node->internal_info;
    vfs_off_t old_size = node->file_size;

    chain_cut_point(start_cluster, length, &new_tail, &doomed);

    node->file_size = length;

    /*
     * If the entry cannot be updated, the clusters stay where they are: the
     * on-disk entry still describes the old length and must keep referring to
     * a chain that covers it.
     */
    int err = fat32_update_dir_entry(node);
    if (err != 0) {
        // The vnode goes back too, or the next write allocates a second chain
        // and orphans the one the entry still names.
        node->internal_info = old_internal;
        node->file_size = old_size;
        return err;
    }

    // Only now that the cut stands. Under fat32_lock, so no writeback: pagecache_truncate
    // drops what lies past the end and zeroes the rest of the last page in place.
    pagecache_truncate(node, (size_t)length);

    if (new_tail) {
        set_fat_entry(new_tail, FAT32_CLUSTER_EOC);
        zero_past_end(new_tail, length);
    }
    if (doomed) {
        fat32_free_cluster_chain(doomed);
    }
    return 0;
}

static int fat32_op_truncate(struct vfs_vnode *node, vfs_off_t length)
{
    kmutex_lock(&fat32_lock);
    int r = fat32_truncate(node, length);
    unlock_flushed();
    return r;
}

static int fat32_op_fsync(struct vfs_vnode *node)
{
    kmutex_lock(&fat32_lock);
    int r = node_data(node)->entry_behind ? fat32_update_dir_entry(node) : 0;
    unlock_flushed();
    return r;
}

static int fat32_op_close(struct vfs_file *file)
{
    (void)file;
    kmutex_lock(&fat32_lock);
    unlock_flushed();
    return 0;
}

static void fat32_op_release(struct vfs_vnode *node)
{
    kmutex_lock(&fat32_lock);
    node_release(node);
    unlock_flushed();
}

static struct vfs_vnode_ops fat32_vnode_ops = {
    .read = fat32_op_read,
    .read_user = fat32_op_read_user,
    .write = fat32_op_write,
    .names_cached = 1,
    .close = fat32_op_close,
    .release = fat32_op_release,
    .truncate = fat32_op_truncate,
    .stat = fat32_op_stat,
    .lookup = fat32_op_lookup,
    .readdir = fat32_op_readdir,
    .write_page = fat32_op_write_page,
    .fsync = fat32_op_fsync,
    .mkdir = fat32_op_mkdir,
    .create = fat32_op_create,
    .rmdir = fat32_op_rmdir,
    .unlink = fat32_op_unlink,
    .rename = fat32_op_rename,
};

struct vfs_vnode *fat32_get_root_node(void)
{
    kmutex_lock(&fat32_lock);
    struct vfs_vnode *node =
        node_get(VFS_VNODE_TYPE_DIR, current_fs.root_cluster, &(struct fat32_dir_slot){0});
    kmutex_unlock(&fat32_lock);
    return node;
}

static const struct vfs_fs fat32_fs_type = {.name = "fat32"};

int fat32_mount(const char *path)
{
    struct vfs_vnode *root = fat32_get_root_node();
    if (!root) {
        return -ENOMEM;
    }
    int err = vfs_mount(path, &fat32_fs_type, &current_fs, root);
    vfs_vnode_put(root);
    return err;
}

/*
 * fat32_geometry_from_bpb - Validates a BPB and derives the runtime geometry.
 *
 * Every field here is attacker-controlled on a removable volume, and the driver
 * divides by some of them and turns others into block addresses. Reject a
 * volume that cannot be described rather than mount it and misbehave later.
 */
static int fat32_geometry_from_bpb(const struct fat32_bpb *bpb, uint32_t partition_lba,
                                   uint64_t device_blocks, struct fat32_fs *out)
{
    uint32_t spc = bpb->sectors_per_cluster;
    uint32_t reserved = bpb->reserved_sectors;
    uint32_t num_fats = bpb->num_fats;
    uint32_t sectors_per_fat = bpb->sectors_per_fat_32;

    if (bpb->bytes_per_sector != FAT32_SECTOR_SIZE) {
        return -ENOTSUP;
    }

    /* A power of two up to 128 keeps a cluster within the 64 KB the spec allows
     * and, more importantly here, keeps it non-zero: it is a divisor. */
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0) {
        return -EINVAL;
    }
    if (reserved == 0 || sectors_per_fat == 0 || num_fats < 1 || num_fats > 2) {
        return -EINVAL;
    }
    if (bpb->root_cluster < 2) {
        return -EINVAL;
    }

    /* Compute in 64 bits: num_fats * sectors_per_fat overflows a uint32_t for
     * plausible-looking values, wrapping data_lba_start back over the FAT. */
    uint64_t fat_lba = (uint64_t)partition_lba + reserved;
    uint64_t data_lba = fat_lba + (uint64_t)num_fats * sectors_per_fat;

    // The volume ends where its BPB says, which may be well before the device does.
    uint64_t total = bpb->total_sectors_32 ? bpb->total_sectors_32 : bpb->total_sectors_16;
    uint64_t end = device_blocks;
    if (total != 0 && partition_lba + total < end) {
        end = partition_lba + total;
    }

    if (data_lba >= end) {
        return -EINVAL;
    }

    uint64_t cluster_count = (end - data_lba) / spc;
    if (cluster_count == 0) {
        return -EINVAL;
    }

    // Clusters are numbered from 2, and the top values are reserved markers.
    uint64_t max_cluster = cluster_count + 1;
    if (max_cluster > FAT32_CLUSTER_MAX) {
        max_cluster = FAT32_CLUSTER_MAX;
    }

    // The FAT is the real limit at 128 entries per sector, and a BPB can
    // describe a data area larger than it addresses.
    uint64_t fat_capacity = (uint64_t)sectors_per_fat * (FAT32_SECTOR_SIZE / 4);
    if (max_cluster >= fat_capacity) {
        max_cluster = fat_capacity - 1;
    }
    if (max_cluster < 2) {
        return -EINVAL;
    }

    if (bpb->root_cluster > max_cluster) {
        return -EINVAL;
    }

    out->bytes_per_sector = FAT32_SECTOR_SIZE;
    out->sectors_per_cluster = spc;
    out->reserved_sectors = reserved;
    out->num_fats = num_fats;
    out->sectors_per_fat = sectors_per_fat;
    out->root_cluster = bpb->root_cluster;
    out->partition_lba_start = partition_lba;
    out->fat_lba_start = (uint32_t)fat_lba;
    out->data_lba_start = (uint32_t)data_lba;
    out->max_cluster = (uint32_t)max_cluster;

    return 0;
}

/*
 * fat32_read_volume - Finds the FAT32 volume on a device and derives its geometry.
 */
static int fat32_read_volume(struct block_device *dev, struct fat32_fs *out)
{
    // A volume read before, or since changed under the cache, must not be served from it.
    pagecache_drop_device(dev);

    uint8_t sector0[512];
    if (block_read(dev, sector0, 0, 1) != 0) {
        return -EIO;
    }

    uint16_t sig = *(uint16_t *)(sector0 + 510);
    if (sig != 0xAA55) {
        return -EINVAL;
    }

    uint32_t partition_lba = 0;
    if (sector0[0] != 0xEB && sector0[0] != 0xE9) {
        struct mbr *mbr = (struct mbr *)sector0;
        int found = 0;
        for (size_t i = 0; i < 4 && !found; i++) {
            if (mbr->partitions[i].type == 0x0B || mbr->partitions[i].type == 0x0C) {
                partition_lba = mbr->partitions[i].lba_start;
                found = 1;
            }
        }
        if (!found) {
            return -ENOENT;
        }
    }

    struct fat32_bpb bpb;
    if (block_read(dev, &bpb, partition_lba, 1) != 0) {
        return -EIO;
    }

    int geom = fat32_geometry_from_bpb(&bpb, partition_lba, (uint64_t)dev->block_count, out);
    if (geom != 0) {
        pr_err("fat32: rejecting volume with an implausible BPB\n");
        return geom;
    }

    out->dev = dev;

    // Advisory, so a volume without a usable one is mounted all the same.
    out->free_clusters = FAT32_FREE_UNKNOWN;
    uint32_t fsinfo[128];
    if (bpb.fs_info_sector != 0 && bpb.fs_info_sector < bpb.reserved_sectors
        && block_read(dev, fsinfo, partition_lba + bpb.fs_info_sector, 1) == 0
        && fsinfo_valid(fsinfo)) {
        out->fsinfo_lba = partition_lba + bpb.fs_info_sector;
        out->next_free = fsinfo[FSINFO_NEXT];
        if (fsinfo[FSINFO_FREE] < out->max_cluster) {
            out->free_clusters = fsinfo[FSINFO_FREE];
        }
    }
    return 0;
}

#ifdef CONFIG_TESTS
int fat32_test_geometry_from_bpb(const struct fat32_bpb *bpb, uint32_t partition_lba,
                                 uint64_t device_blocks, struct fat32_fs *out)
{
    return fat32_geometry_from_bpb(bpb, partition_lba, device_blocks, out);
}

int fat32_test_dotdot(struct vfs_vnode *dir, uint32_t *out)
{
    struct fat32_dir_entry sector[16];

    kmutex_lock(&fat32_lock);
    uint32_t lba = cluster_to_lba(node_cluster(dir));
    int r = meta_read(sector, lba, 1);
    kmutex_unlock(&fat32_lock);

    if (r != 0) {
        return -EIO;
    }
    *out = ((uint32_t)sector[1].cluster_high << 16) | sector[1].cluster_low;
    return 0;
}

int fat32_test_free_counts(uint32_t *recorded, uint32_t *real)
{
    uint32_t sector[128];
    kmutex_lock(&fat32_lock);
    int err = meta_read(sector, current_fs.fsinfo_lba, 1);
    *recorded = sector[FSINFO_FREE];
    *real = 0;
    for (uint32_t c = 2; c <= current_fs.max_cluster && err == 0; c++) {
        if (c == 2 || c % 128 == 0) {
            err = meta_read(sector, current_fs.fat_lba_start + c / 128, 1);
        }
        *real += (sector[c % 128] & FAT32_CLUSTER_MASK) == 0;
    }
    kmutex_unlock(&fat32_lock);
    return err;
}

uint32_t fat32_test_cluster_bytes(void)
{
    return current_fs.sectors_per_cluster * FAT32_SECTOR_SIZE;
}

unsigned long fat32_test_fat_lookups(void)
{
    return fat_lookups;
}

unsigned long fat32_test_dir_walks(void)
{
    return dir_walks;
}

int fat32_test_read_volume(struct block_device *dev)
{
    struct fat32_fs fs = {0};
    return fat32_read_volume(dev, &fs);
}

void fat32_test_entry_name(const struct fat32_dir_entry *entry, char out[FAT32_LFN_BUF_SIZE])
{
    entry_name(entry, NULL, out);
}

int fat32_test_scan_root(struct block_device *dev, const char *name, int *found, int *readdir_ret)
{
    struct fat32_fs fs = {0};
    int err = fat32_read_volume(dev, &fs);
    if (err != 0) {
        return err;
    }

    kmutex_lock(&fat32_lock);
    struct fat32_fs live = current_fs;
    struct fat32_node *live_nodes = fat32_nodes;
    current_fs = fs;
    fat32_nodes = NULL;

    struct vfs_vnode *root = fat32_get_root_node();
    if (root) {
        struct vfs_vnode *node = NULL;
        *found = fat32_find(root, name, &node) == 0;
        if (node) {
            vfs_vnode_put(node);
        }

        struct dirent ents[2];
        struct vfs_file file = {.node = root};
        *readdir_ret = fat32_vfs_readdir(&file, ents, sizeof(ents));
        vfs_vnode_put(root);
    } else {
        err = -ENOMEM;
    }

    current_fs = live;
    fat32_nodes = live_nodes;
    kmutex_unlock(&fat32_lock);
    return err;
}
#endif

int fat32_init(const char *device_name)
{
    struct block_device *dev = block_device_lookup(device_name);
    if (!dev) {
        return -ENOENT;
    }

    // Validated whole before it replaces anything, so a rejected volume leaves
    // the mounted one intact.
    struct fat32_fs fs = {0};
    int err = fat32_read_volume(dev, &fs);
    if (err != 0) {
        return err;
    }

    kmutex_lock(&fat32_lock);
    current_fs = fs;
    next_free_hint = fs.next_free;
    kmutex_unlock(&fat32_lock);

    pr_info("fat32: partition at LBA %u, %u clusters of %u sectors\n", fs.partition_lba_start,
            fs.max_cluster - 1, fs.sectors_per_cluster);
    return 0;
}
