/*
 * test_fat32.c - Tests for FAT32 behaviour beyond the generic VFS paths.
 */

#include <stddef.h>
#include <stdint.h>

#include "test.h"

#include "string.h"

#include "uapi/errno.h"

#include "driver/block.h"
#include "fs/fat32.h"
#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "mm/pmm.h"
#include "mm/slab.h"

#define BIG_FILE  "/tfatbig.tmp"
#define RUN_FILE  "/tfatrun.tmp"
#define NEST_DIR  "/tfatd"
#define NEST_SUB  "/tfatd/sub"
#define NEST_FILE "/tfatd/sub/deep.txt"

// Comfortably larger than any plausible cluster size for a 32 MB volume.
#define BIG_SIZE 16384

// Long enough that walking the chain from its start for every page would show.
#define SEQ_FILE "/tfatseq.tmp"
#define SEQ_SIZE (64 * 1024)

static uint8_t big_pattern[BIG_SIZE];
static uint8_t big_readback[BIG_SIZE];

/*
 * A 256-byte name buffer fenced by guard bytes. An out-of-spec LFN sequence
 * number indexes from -13 to +806 relative to the buffer, so the fences are
 * sized to catch a write on either side.
 */
#define LFN_FENCE_LOW  64
#define LFN_NAME_SIZE  256
#define LFN_FENCE_HIGH 640
#define LFN_GUARD_BYTE 0xA5

static uint8_t lfn_guarded[LFN_FENCE_LOW + LFN_NAME_SIZE + LFN_FENCE_HIGH];

static struct dirent listing[8];

static int count_listed(const char *dir, const char *name)
{
    int fd = vfs_open(dir, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    int count = 0;
    int n;
    while ((n = vfs_readdir(fd, listing, sizeof(listing))) > 0) {
        for (int i = 0; i < n; i++) {
            if (strcmp(listing[i].d_name, name) == 0) {
                count++;
            }
        }
    }
    vfs_close(fd);
    return count;
}

// The first byte of path, or -1 if it cannot be read.
static int first_byte(const char *path)
{
    int fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    unsigned char c = 0;
    int n = vfs_read(fd, &c, 1);
    vfs_close(fd);
    return n == 1 ? c : -1;
}

static int write_file(const char *path, const char *text)
{
    int fd = vfs_open(path, O_RDWR | O_CREAT | O_TRUNC);
    if (fd < 0) {
        return fd;
    }
    int len = (int)strlen(text);
    int n = vfs_write(fd, text, (size_t)len);
    vfs_close(fd);
    return n == len ? 0 : -1;
}

// What a stat returns while every read of the card fails, with nothing cached.
static int stat_unreadable(const char *path)
{
    struct block_device *dev = block_device_lookup("sd0");
    struct stat st;
    vfs_test_drop_names();
    pagecache_drop_device(dev);
    size_t blocks = dev->block_count;
    dev->block_count = 0;
    int res = vfs_stat(path, &st);
    dev->block_count = blocks;
    return res;
}

// Whether every byte of path is c, read from the card.
static int all_bytes(const char *path, char c, size_t size)
{
    int fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    pagecache_invalidate(vfs_test_file_at(fd)->node);
    int same = vfs_read(fd, big_readback, BIG_SIZE) == (int)size;
    for (size_t i = 0; same && i < size; i++) {
        same = big_readback[i] == (uint8_t)c;
    }
    vfs_close(fd);
    return same;
}

// all_bytes for a file longer than the test's buffer.
static int all_bytes_long(const char *path, char c, size_t size)
{
    int fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    pagecache_invalidate(vfs_test_file_at(fd)->node);
    size_t total = 0;
    int same = 1, n;
    while (same && (n = vfs_read(fd, big_readback, BIG_SIZE)) > 0) {
        for (int i = 0; same && i < n; i++) {
            same = big_readback[i] == (uint8_t)c;
        }
        total += (size_t)n;
    }
    vfs_close(fd);
    return same && total == size;
}

static int fill_file(const char *path, char c, size_t size, int flags)
{
    memset(big_pattern, c, size);
    int fd = vfs_open(path, O_WRONLY | O_CREAT | flags);
    int n = fd < 0 ? fd : vfs_write(fd, big_pattern, size);
    if (fd >= 0) {
        vfs_close(fd);
    }
    return n;
}

// Appends to a file with the nth card request failing, then looks for a cluster it shares with
// a file made after a reboot, when the search for a free one starts over.
static int append_failing_at(unsigned long nth, unsigned long *left)
{
    const char *one = "/tfailone.tmp";
    const char *two = "/tfailtwo.tmp";
    fill_file(one, 'a', 4096, O_TRUNC);

    block_test_fail_nth(nth);
    fill_file(one, 'a', 4096, O_APPEND);
    *left = block_test_fail_nth(0);

    fat32_test_set_alloc_hint(2);
    fill_file(two, 'b', 8192, O_TRUNC);
    fill_file(one, 'a', 4096, O_APPEND);
    int ok = all_bytes(two, 'b', 8192);
    vfs_unlink(one);
    vfs_unlink(two);
    return ok;
}

void test_fat32(void)
{
    TEST_SUITE_BEGIN("FAT32");

    /*
     * The LFN sequence number is an on-disk byte that indexes the write into
     * the name buffer. Values outside 1..20 must be refused outright: sequence
     * 0 lands 13 bytes below the buffer and sequence 63 roughly 550 bytes past
     * the end of a 256-byte stack array, straight through the caller's saved
     * registers.
     */
    {
        struct fat32_lfn_entry lfn;
        char *name = (char *)lfn_guarded + LFN_FENCE_LOW;

        memset(lfn_guarded, LFN_GUARD_BYTE, sizeof(lfn_guarded));
        memset(name, 0, LFN_NAME_SIZE);
        memset(&lfn, 0, sizeof(lfn));

        lfn.sequence = 0x00;
        TEST_ASSERT("LFN sequence 0 refused",
                    fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE) != 0);

        lfn.sequence = 0x3F;
        TEST_ASSERT("LFN sequence 63 refused",
                    fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE) != 0);

        // the 0x40 last-entry flag must not smuggle a bad sequence past the bound
        lfn.sequence = 0x40 | 0x3F;
        TEST_ASSERT("LFN last-entry flag does not bypass the bound",
                    fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE) != 0);

        lfn.sequence = 21;
        TEST_ASSERT("LFN sequence past the 20-entry maximum refused",
                    fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE) != 0);

        int below_ok = 1, above_ok = 1;
        for (size_t i = 0; i < LFN_FENCE_LOW; i++) {
            below_ok &= lfn_guarded[i] == LFN_GUARD_BYTE;
        }
        for (size_t i = LFN_FENCE_LOW + LFN_NAME_SIZE; i < sizeof(lfn_guarded); i++) {
            above_ok &= lfn_guarded[i] == LFN_GUARD_BYTE;
        }
        TEST_ASSERT("no write below the name buffer", below_ok);
        TEST_ASSERT("no write past the name buffer", above_ok);
    }

    // a well-formed fragment still lands where the chain expects it
    {
        struct fat32_lfn_entry lfn;
        char *name = (char *)lfn_guarded + LFN_FENCE_LOW;

        memset(lfn_guarded, LFN_GUARD_BYTE, sizeof(lfn_guarded));
        memset(name, 0, LFN_NAME_SIZE);
        memset(&lfn, 0, sizeof(lfn));

        for (int i = 0; i < 5; i++) {
            lfn.name1[i] = (uint16_t)('a' + i);
        }
        for (int i = 0; i < 6; i++) {
            lfn.name2[i] = (uint16_t)('f' + i);
        }
        for (int i = 0; i < 2; i++) {
            lfn.name3[i] = (uint16_t)('l' + i);
        }

        lfn.sequence = 1;
        TEST_ASSERT_EQ("LFN sequence 1 accepted",
                       fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE), 0);
        TEST_ASSERT("first fragment lands at offset 0", memcmp(name, "abcdefghijklm", 13) == 0);

        // the last legal fragment overruns the usable area and must be clipped
        lfn.sequence = 20;
        TEST_ASSERT_EQ("LFN sequence 20 accepted",
                       fat32_test_extract_lfn_part(&lfn, name, LFN_NAME_SIZE), 0);
        TEST_ASSERT("clipped fragment stops at the terminator", name[LFN_NAME_SIZE - 1] == '\0');

        int clipped_ok = 1;
        for (size_t i = LFN_FENCE_LOW + LFN_NAME_SIZE; i < sizeof(lfn_guarded); i++) {
            clipped_ok &= lfn_guarded[i] == LFN_GUARD_BYTE;
        }
        TEST_ASSERT("clipped fragment stays in the buffer", clipped_ok);
    }

    /*
     * Every BPB field is attacker-controlled on a removable volume, and the
     * driver divides by some of them and turns others into block addresses.
     * A geometry it cannot describe must be refused at mount.
     */
    {
        struct fat32_bpb bpb;
        struct fat32_fs fs;
        const uint64_t blocks = 65536; // a 32 MB volume

        // a plausible baseline that must be accepted
        memset(&bpb, 0, sizeof(bpb));
        bpb.bytes_per_sector = 512;
        bpb.sectors_per_cluster = 8;
        bpb.reserved_sectors = 32;
        bpb.num_fats = 2;
        bpb.sectors_per_fat_32 = 128;
        bpb.root_cluster = 2;

        memset(&fs, 0, sizeof(fs));
        TEST_ASSERT_EQ("valid BPB accepted", fat32_test_geometry_from_bpb(&bpb, 0, blocks, &fs), 0);
        TEST_ASSERT_EQ("data area follows both FATs", (long)fs.data_lba_start, 32 + 2 * 128);
        TEST_ASSERT("max cluster is bounded by the device",
                    fs.max_cluster >= 2 && fs.max_cluster < blocks);

        // another partition may follow, so the volume's own size bounds it, not the device's
        const uint32_t part = 2048, part_blocks = 16384;
        struct fat32_bpb small = bpb;
        small.total_sectors_32 = part_blocks;
        TEST_ASSERT_EQ("BPB of a small partition accepted",
                       fat32_test_geometry_from_bpb(&small, part, blocks, &fs), 0);
        TEST_ASSERT_EQ("the last cluster ends inside the partition", (long)fs.max_cluster,
                       (part_blocks - (32 + 2 * 128)) / 8 + 1);
        small.total_sectors_32 = 0;
        small.total_sectors_16 = part_blocks;
        TEST_ASSERT_EQ("the 16-bit sector count works too",
                       fat32_test_geometry_from_bpb(&small, part, blocks, &fs), 0);
        TEST_ASSERT_EQ("and bounds the volume the same", (long)fs.max_cluster,
                       (part_blocks - (32 + 2 * 128)) / 8 + 1);
        small.total_sectors_16 = 32 + 2 * 128;
        TEST_ASSERT("a volume with no room for data refused",
                    fat32_test_geometry_from_bpb(&small, part, blocks, &fs) != 0);

        // sectors_per_cluster is a divisor: zero must never reach it
        struct fat32_bpb bad = bpb;
        bad.sectors_per_cluster = 0;
        TEST_ASSERT("zero sectors_per_cluster refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.sectors_per_cluster = 3; // not a power of two
        TEST_ASSERT("non-power-of-two cluster refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.sectors_per_cluster = 255;
        TEST_ASSERT("oversized cluster refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        // the driver reads 512-byte sectors everywhere
        bad = bpb;
        bad.bytes_per_sector = 4096;
        TEST_ASSERT("non-512 sector size refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.reserved_sectors = 0;
        TEST_ASSERT("zero reserved sectors refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.num_fats = 0;
        TEST_ASSERT("zero FATs refused", fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.sectors_per_fat_32 = 0;
        TEST_ASSERT("zero-length FAT refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        bad = bpb;
        bad.root_cluster = 0;
        TEST_ASSERT("root cluster below 2 refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        // num_fats * sectors_per_fat wraps a uint32_t and lands data_lba_start
        // back on top of the FAT
        bad = bpb;
        bad.num_fats = 2;
        bad.sectors_per_fat_32 = 0x80000000U;
        TEST_ASSERT("overflowing FAT size refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);

        // a data area that starts past the end of the device describes nothing
        bad = bpb;
        bad.sectors_per_fat_32 = 100000;
        TEST_ASSERT("data area past the device refused",
                    fat32_test_geometry_from_bpb(&bad, 0, blocks, &fs) != 0);
    }

    // the root node the VFS was mounted on must be a directory
    {
        struct vfs_vnode *root = fat32_get_root_node();
        TEST_ASSERT("root node exists", root != NULL);
        TEST_ASSERT_EQ("root node is a directory", root->type, VFS_VNODE_TYPE_DIR);
        TEST_ASSERT("root node has ops", root->ops != NULL);
        vfs_vnode_put(root);
    }

    /*
     * A file spanning many clusters exercises chain allocation on write and
     * chain traversal on read — the part a single-cluster test never touches.
     */
    {
        for (int i = 0; i < BIG_SIZE; i++) {
            big_pattern[i] = (uint8_t)((i * 31) & 0xFF);
        }

        int fd = vfs_open(BIG_FILE, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create multi-cluster file", fd >= 0);

        int written = vfs_write(fd, big_pattern, BIG_SIZE);
        TEST_ASSERT_EQ("write spans clusters", written, BIG_SIZE);
        TEST_ASSERT_EQ("close after write", vfs_close(fd), 0);

        struct stat st;
        TEST_ASSERT_EQ("stat multi-cluster file", vfs_stat(BIG_FILE, &st), 0);
        TEST_ASSERT_EQ("size matches bytes written", (int)st.st_size, BIG_SIZE);
    }

    // reading it back must walk the chain and return every byte in order
    {
        int fd = vfs_open(BIG_FILE, O_RDONLY);
        TEST_ASSERT("reopen multi-cluster file", fd >= 0);

        struct vfs_file *f = vfs_test_file_at(fd);
        TEST_ASSERT("multi-cluster file has an open-file object", f != NULL);
        if (f) {
            pagecache_invalidate(f->node);
        }
        pagecache_drop_device(block_device_lookup("sd0"));

        memset(big_readback, 0, BIG_SIZE);
        int got = vfs_read(fd, big_readback, BIG_SIZE);
        TEST_ASSERT_EQ("read spans clusters", got, BIG_SIZE);
        TEST_ASSERT("chain data intact", memcmp(big_readback, big_pattern, BIG_SIZE) == 0);

        vfs_close(fd);
    }

    // One cache: a file's bytes live in its own pages only, and reading it again from the card
    // fills no device page. The FAT sectors its chain needs were cached by the read above.
    {
        int fd = vfs_open(BIG_FILE, O_RDONLY);
        struct vfs_file *f = fd >= 0 ? vfs_test_file_at(fd) : NULL;
        int read_ok = 0;
        unsigned long fills = 0, card_reads = 0;
        if (f) {
            pagecache_invalidate(f->node);
            unsigned long fills_before = pagecache_test_device_fills;
            unsigned long reads_before = block_test_reads;
            read_ok = vfs_read(fd, big_readback, BIG_SIZE) == BIG_SIZE;
            fills = pagecache_test_device_fills - fills_before;
            card_reads = block_test_reads - reads_before;
        }
        if (fd >= 0) {
            vfs_close(fd);
        }
        TEST_ASSERT("unified: a file read reaches the card but fills no device page",
                    read_ok && card_reads > 0 && fills == 0);
    }

    // A directory scan the cache already holds reads nothing from the card the second time.
    {
        struct stat st;
        pagecache_drop_device(block_device_lookup("sd0"));
        unsigned long reads_before = block_test_reads;
        int first = vfs_stat("/tfatnone.tmp", &st);
        unsigned long first_reads = block_test_reads - reads_before;
        vfs_test_drop_names();
        reads_before = block_test_reads;
        int second = vfs_stat("/tfatnone.tmp", &st);
        unsigned long second_reads = block_test_reads - reads_before;
        TEST_ASSERT("unified: a second directory scan reads nothing from the card",
                    first == -ENOENT && second == -ENOENT && first_reads > 0 && second_reads == 0);
    }

    // A sequential read walks each cluster link about once, not once per page from the start.
    {
        static uint8_t seq[SEQ_SIZE], seq_back[SEQ_SIZE];
        for (size_t i = 0; i < SEQ_SIZE; i++) {
            seq[i] = (uint8_t)(i * 13 + i / 4096);
        }
        int fd = vfs_open(SEQ_FILE, O_RDWR | O_CREAT | O_TRUNC);
        int written = fd >= 0 && vfs_write(fd, seq, SEQ_SIZE) == SEQ_SIZE;
        struct vfs_file *f = fd >= 0 ? vfs_test_file_at(fd) : NULL;

        int read_ok = 0;
        unsigned long lookups = 0;
        if (written && f) {
            pagecache_invalidate(f->node);
            vfs_lseek(fd, 0, SEEK_SET);
            unsigned long before = fat32_test_fat_lookups();
            read_ok = vfs_read(fd, seq_back, SEQ_SIZE) == SEQ_SIZE
                      && memcmp(seq, seq_back, SEQ_SIZE) == 0;
            lookups = fat32_test_fat_lookups() - before;
        }
        unsigned long clusters = SEQ_SIZE / fat32_test_cluster_bytes();
        TEST_ASSERT("cursor: a sequential read returns every byte", read_ok);
        TEST_ASSERT("cursor: a sequential read looks up each link about once",
                    read_ok && lookups <= 2 * clusters);

        // Cut the chain under the cursor, regrow it, and read it all back from the card.
        int regrown = 0;
        if (written && f) {
            memset(seq + 1000, 0x6B, SEQ_SIZE - 1000);
            regrown = vfs_ftruncate(fd, 1000) == 0 && vfs_lseek(fd, 1000, SEEK_SET) == 1000
                      && vfs_write(fd, seq + 1000, SEQ_SIZE - 1000) == SEQ_SIZE - 1000;
            pagecache_invalidate(f->node);
            vfs_lseek(fd, 0, SEEK_SET);
            regrown = regrown && vfs_read(fd, seq_back, SEQ_SIZE) == SEQ_SIZE
                      && memcmp(seq, seq_back, SEQ_SIZE) == 0;
        }
        TEST_ASSERT("cursor: a file cut and regrown reads back whole", regrown);

        if (fd >= 0) {
            vfs_close(fd);
        }
        vfs_unlink(SEQ_FILE);
    }

    // seeking into a later cluster must land on the right bytes
    {
        int fd = vfs_open(BIG_FILE, O_RDONLY);
        TEST_ASSERT("open for seek", fd >= 0);

        struct vfs_file *f = vfs_test_file_at(fd);
        TEST_ASSERT("seek file has an open-file object", f != NULL);
        if (f) {
            pagecache_invalidate(f->node);
        }
        pagecache_drop_device(block_device_lookup("sd0"));

        const int offset = 8192;
        vfs_off_t pos = vfs_lseek(fd, offset, SEEK_SET);
        TEST_ASSERT_EQ("seek into later cluster", (int)pos, offset);

        static uint8_t chunk[64];
        memset(chunk, 0, sizeof(chunk));
        TEST_ASSERT_EQ("read after seek", vfs_read(fd, chunk, sizeof(chunk)), (int)sizeof(chunk));
        TEST_ASSERT("seeked data correct", memcmp(chunk, big_pattern + offset, sizeof(chunk)) == 0);

        vfs_close(fd);
    }

    /*
     * Read back from the card itself, past both caches: whole sectors travel
     * as runs, and a write ending inside a sector keeps the bytes the disk
     * already had after it. 13000 bytes ends the last page in a partial sector,
     * and every sector of the pattern differs so one out of place shows.
     */
    {
        static uint8_t odd[13000], back[13000];
        for (size_t i = 0; i < sizeof(odd); i++) {
            odd[i] = (uint8_t)((i / 512) * 31 + i * 13 + 7);
        }

        int fd = vfs_open(RUN_FILE, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create run file", fd >= 0);
        TEST_ASSERT_EQ("write run file", vfs_write(fd, odd, sizeof(odd)), (int)sizeof(odd));

        memset(odd + 12500, 0xEE, 100);
        TEST_ASSERT_EQ("seek into the last page", (int)vfs_lseek(fd, 12500, SEEK_SET), 12500);
        TEST_ASSERT_EQ("patch short of the end", vfs_write(fd, odd + 12500, 100), 100);

        struct vfs_file *f = vfs_test_file_at(fd);
        TEST_ASSERT("run file has an open-file object", f != NULL);
        pagecache_invalidate(f->node);
        pagecache_drop_device(block_device_lookup("sd0"));

        memset(back, 0, sizeof(back));
        TEST_ASSERT_EQ("rewind run file", (int)vfs_lseek(fd, 0, SEEK_SET), 0);
        TEST_ASSERT_EQ("read run file off the card", vfs_read(fd, back, sizeof(back)),
                       (int)sizeof(back));
        TEST_ASSERT("run file on the card matches", memcmp(back, odd, sizeof(odd)) == 0);

        vfs_close(fd);
        TEST_ASSERT_EQ("unlink run file", vfs_unlink(RUN_FILE), 0);
    }

    // reopening with O_TRUNC must release the chain and report size 0
    {
        int fd = vfs_open(BIG_FILE, O_RDWR | O_TRUNC);
        TEST_ASSERT("reopen with O_TRUNC", fd >= 0);
        TEST_ASSERT_EQ("close after O_TRUNC", vfs_close(fd), 0);

        struct stat st;
        TEST_ASSERT_EQ("stat truncated file", vfs_stat(BIG_FILE, &st), 0);
        TEST_ASSERT_EQ("O_TRUNC emptied the file", (int)st.st_size, 0);
    }

    {
        TEST_ASSERT_EQ("unlink multi-cluster file", vfs_unlink(BIG_FILE), 0);

        struct stat st;
        TEST_ASSERT("unlinked file is gone", vfs_stat(BIG_FILE, &st) != 0);
    }

    /*
     * Page cache pages arrive without being zeroed, so a hole written past EOF
     * reads back as whatever the page last held unless fat32_read_page clears
     * it. Dirty a batch of pages, release them, then write past EOF and
     * require the gap to be zero.
     */
    {
#define HOLE_PAGES  16
#define HOLE_BYTE   0x5A
#define HOLE_OFFSET 3000
#define HOLE_TAIL   10

        void *dirty[HOLE_PAGES];
        for (int i = 0; i < HOLE_PAGES; i++) {
            dirty[i] = pmm_alloc_pages_nozero(1);
            if (dirty[i]) {
                memset(dirty[i], HOLE_BYTE, PAGE_SIZE);
            }
        }
        for (int i = 0; i < HOLE_PAGES; i++) {
            if (dirty[i]) {
                pmm_free_page(dirty[i]);
            }
        }

        int fd = vfs_open(BIG_FILE, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("open file for hole write", fd >= 0);
        TEST_ASSERT_EQ("seek past EOF", (int)vfs_lseek(fd, HOLE_OFFSET, SEEK_SET), HOLE_OFFSET);
        TEST_ASSERT_EQ("write past EOF", vfs_write(fd, "0123456789", HOLE_TAIL), HOLE_TAIL);
        vfs_close(fd);

        memset(big_readback, HOLE_BYTE, HOLE_OFFSET + HOLE_TAIL);
        fd = vfs_open(BIG_FILE, O_RDONLY);
        TEST_ASSERT("reopen file with hole", fd >= 0);
        TEST_ASSERT_EQ("read whole file", vfs_read(fd, big_readback, HOLE_OFFSET + HOLE_TAIL),
                       HOLE_OFFSET + HOLE_TAIL);
        vfs_close(fd);

        int hole_is_zero = 1;
        for (int i = 0; i < HOLE_OFFSET; i++) {
            if (big_readback[i] != 0) {
                hole_is_zero = 0;
                break;
            }
        }
        TEST_ASSERT("hole reads as zero, not as stale page data", hole_is_zero);
        TEST_ASSERT("data after the hole is intact",
                    memcmp(big_readback + HOLE_OFFSET, "0123456789", HOLE_TAIL) == 0);

        TEST_ASSERT_EQ("unlink file with hole", vfs_unlink(BIG_FILE), 0);
    }

    // nested directories must resolve through multiple levels
    {
        TEST_ASSERT_EQ("mkdir level 1", vfs_mkdir(NEST_DIR), 0);
        TEST_ASSERT_EQ("mkdir level 2", vfs_mkdir(NEST_SUB), 0);

        int fd = vfs_open(NEST_FILE, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create file two levels deep", fd >= 0);
        TEST_ASSERT_EQ("write nested file", vfs_write(fd, "nested", 6), 6);
        vfs_close(fd);

        static char buf[16];
        memset(buf, 0, sizeof(buf));
        fd = vfs_open(NEST_FILE, O_RDONLY);
        TEST_ASSERT("reopen nested file", fd >= 0);
        TEST_ASSERT_EQ("read nested file", vfs_read(fd, buf, sizeof(buf) - 1), 6);
        TEST_ASSERT("nested contents correct", strcmp(buf, "nested") == 0);
        vfs_close(fd);
    }

    // a non-empty directory must not be removable
    {
        TEST_ASSERT("rmdir on non-empty dir fails", vfs_rmdir(NEST_SUB) != 0);
    }

    /*
     * unlink and rmdir reject each other's target. Both resolve the name the
     * same way and differ only in which kind they accept, so the two codes pin
     * that the distinction survives.
     */
    {
        TEST_ASSERT_EQ("unlink refuses a directory", vfs_unlink(NEST_SUB), -EISDIR);
        TEST_ASSERT_EQ("rmdir refuses a file", vfs_rmdir(NEST_FILE), -ENOTDIR);
    }

    /*
     * mkdir on a name that already exists must release the vnode its lookup
     * returned. That vnode holds a reference on its parent, so freeing it
     * without going through vfs_vnode_put strands the parent: the directory
     * vnode is never reclaimed, and slab use climbs once per failed call.
     */
    {
        TEST_ASSERT("duplicate mkdir refused", vfs_mkdir(NEST_SUB) != 0);

        unsigned long before = slab_get_used();
        for (int i = 0; i < 16; i++) {
            TEST_ASSERT("duplicate mkdir refused", vfs_mkdir(NEST_SUB) != 0);
        }
        TEST_ASSERT_EQ("failed mkdir reclaims every vnode", slab_get_used(), before);
    }

    /*
     * Truncating to zero releases the start cluster, and the page cache is keyed
     * on it. Rewriting afterwards must serve the new content, not whatever was
     * cached against the old key -- and the allocator hands the same cluster
     * straight back, so a stale page lands on exactly the file that freed it.
     */
    {
        const int len = 2048;
        int ok = 1;

        for (int round = 0; round < 3 && ok; round++) {
            uint8_t mark = (uint8_t)(0x10 + round);

            int fd = vfs_open(BIG_FILE, O_RDWR | O_CREAT | O_TRUNC);
            if (fd < 0) {
                ok = 0;
                break;
            }

            for (int i = 0; i < len; i++) {
                big_pattern[i] = mark;
            }
            if (vfs_write(fd, big_pattern, len) != len) {
                ok = 0;
            }

            // Read back through the same descriptor, before any close.
            memset(big_pattern, 0, len);
            if (vfs_lseek(fd, 0, SEEK_SET) != 0 || vfs_read(fd, big_pattern, len) != len) {
                ok = 0;
            }
            for (int i = 0; i < len && ok; i++) {
                if (big_pattern[i] != mark) {
                    ok = 0;
                }
            }
            vfs_close(fd);

            // And again after reopening, which must find the same bytes.
            fd = vfs_open(BIG_FILE, O_RDONLY);
            if (fd < 0) {
                ok = 0;
                break;
            }
            memset(big_pattern, 0, len);
            if (vfs_read(fd, big_pattern, len) != len) {
                ok = 0;
            }
            for (int i = 0; i < len && ok; i++) {
                if (big_pattern[i] != mark) {
                    ok = 0;
                }
            }
            vfs_close(fd);
        }

        TEST_ASSERT("rewrite after truncate reads back what was written", ok);
    }

    // teardown, innermost first
    {
        TEST_ASSERT_EQ("unlink nested file", vfs_unlink(NEST_FILE), 0);
        TEST_ASSERT_EQ("rmdir level 2", vfs_rmdir(NEST_SUB), 0);
        TEST_ASSERT_EQ("rmdir level 1", vfs_rmdir(NEST_DIR), 0);

        struct stat st;
        TEST_ASSERT("nested tree removed", vfs_stat(NEST_DIR, &st) != 0);
    }

    // the root is one vnode however often it is asked for, and the one that is mounted
    {
        int err = 0;
        struct vfs_vnode *mounted = vfs_resolve_path("/", NULL, &err);
        struct vfs_vnode *root = fat32_get_root_node();
        TEST_ASSERT("root node found", root != NULL);
        TEST_ASSERT("it is the mounted one", root == mounted);
        int refs = root ? root->refcount.counter : 0;
        TEST_ASSERT("asking for it takes a reference", ({
                        int more =
                            fat32_get_root_node() == root ? root->refcount.counter - refs : 0;
                        vfs_vnode_put(root);
                        more == 1;
                    }));
        TEST_ASSERT("root node has no parent", root && root->parent == NULL);
        TEST_ASSERT("root node name is empty", root && root->name[0] == '\0');
        vfs_vnode_put(root);
        vfs_vnode_put(mounted);
    }

    /*
     * A deleted entry keeps its old name with name[0] overwritten to 0xE5,
     * and name_as_83 only folds 'a'-'z' -- 0xE5 passes through untouched, so
     * a live file can be named to collide with a ghost byte-for-byte. unlink
     * must not treat that collision as a match: doing so frees the ghost's
     * stale start cluster, which may by then belong to a live file.
     */
    {
        const char *live = "/zzzzzzzz.txt";
        const char *ghost = "/\345zzzzzzz.txt"; // \345 == 0xE5

        int fd = vfs_open(live, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create collision-name file", fd >= 0);
        TEST_ASSERT_EQ("write collision-name file", vfs_write(fd, "hello", 5), 5);
        vfs_close(fd);
        TEST_ASSERT_EQ("unlink collision-name file", vfs_unlink(live), 0);

        TEST_ASSERT("deleted entry is not unlinkable", vfs_unlink(ghost) != 0);
    }

    /*
     * A name that does not fit 8.3 is stored as LFN entries plus a generated
     * alias. It has to survive the round trip through the directory, and the
     * LFN entries have to go away with it -- left behind, they still spell the
     * old name and a later scan will assemble it.
     */
    {
        const char *lname = "/a_name_of_exactly_forty_characters_here";
        const char *lname2 = "/renamed_to_a_different_long_name.txt";

        TEST_ASSERT_EQ("long name is 39 chars", (int)strlen(lname) - 1, 39);

        int fd = vfs_open(lname, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create long name", fd >= 0);
        TEST_ASSERT_EQ("write long-name file", vfs_write(fd, "long", 4), 4);
        vfs_close(fd);

        // Reopening by the same long name is what proves the LFN entries
        // round-tripped rather than the name being truncated to 8.3.
        fd = vfs_open(lname, O_RDONLY);
        TEST_ASSERT("reopen by long name", fd >= 0);
        char buf[8] = {0};
        TEST_ASSERT_EQ("read long-name file", vfs_read(fd, buf, sizeof(buf)), 4);
        TEST_ASSERT("long-name contents", strncmp(buf, "long", 4) == 0);
        vfs_close(fd);

        struct stat st;
        TEST_ASSERT_EQ("stat long name", vfs_stat(lname, &st), 0);
        TEST_ASSERT_EQ("long-name size", (int)st.st_size, 4);
        TEST_ASSERT("modified time was stamped", st.st_mtime != 0);

        TEST_ASSERT_EQ("rename long to long", vfs_rename(lname, lname2), 0);
        TEST_ASSERT("old long name is gone", vfs_open(lname, O_RDONLY) < 0);
        fd = vfs_open(lname2, O_RDONLY);
        TEST_ASSERT("new long name resolves", fd >= 0);
        vfs_close(fd);

        TEST_ASSERT_EQ("unlink long name", vfs_unlink(lname2), 0);
        TEST_ASSERT("unlinked long name is gone", vfs_open(lname2, O_RDONLY) < 0);

        // Recreating it must work: if the LFN entries had outlived the unlink,
        // the stale fragments would still name a file that no longer exists.
        fd = vfs_open(lname, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("recreate after unlink", fd >= 0);
        vfs_close(fd);
        TEST_ASSERT_EQ("cleanup long name", vfs_unlink(lname), 0);
    }

    // A long name is never cut down to 8.3 to find a match: these are two
    // files, and truncating the long one must leave the short one alone.
    {
        const char *short_name = "/VERYLONG.TXT";
        const char *long_name = "/verylongname.txt";
        struct stat st;

        TEST_ASSERT_EQ("create the 8.3 file", write_file(short_name, "S"), 0);
        TEST_ASSERT_EQ("create a long name sharing its prefix", write_file(long_name, "L"), 0);

        TEST_ASSERT_EQ("the 8.3 file keeps its byte", first_byte(short_name), 'S');
        TEST_ASSERT_EQ("the long file has its own", first_byte(long_name), 'L');

        TEST_ASSERT_EQ("unlink the long file", vfs_unlink(long_name), 0);
        TEST_ASSERT_EQ("the 8.3 file survives it", vfs_stat(short_name, &st), 0);
        TEST_ASSERT_EQ("unlink the 8.3 file", vfs_unlink(short_name), 0);
    }

    // Names compare without case, long ones too, so another spelling opens
    // the same file rather than creating a second one
    {
        const char *name = "/Mixed_Case_Name.txt";
        struct stat st;

        TEST_ASSERT_EQ("create a mixed-case long name", write_file(name, "c"), 0);
        TEST_ASSERT_EQ("found in upper case", vfs_stat("/MIXED_CASE_NAME.TXT", &st), 0);

        int fd = vfs_open("/mixed_case_name.txt", O_RDWR | O_CREAT);
        TEST_ASSERT("opened in lower case", fd >= 0);
        if (fd >= 0) {
            vfs_close(fd);
        }
        TEST_ASSERT_EQ(
            "no second entry was made",
            count_listed("/", "Mixed_Case_Name.txt") + count_listed("/", "mixed_case_name.txt"), 1);

        TEST_ASSERT_EQ("unlink in another case", vfs_unlink("/MIXED_CASE_NAME.TXT"), 0);
        TEST_ASSERT("the file is gone", vfs_stat(name, &st) != 0);
    }

    // a name in capitals is listed that way, whether made or given by a rename
    {
        TEST_ASSERT_EQ("mkdir in capitals", vfs_mkdir("/TFCAPS"), 0);
        TEST_ASSERT_EQ("listed in capitals", count_listed("/", "TFCAPS"), 1);
        TEST_ASSERT_EQ("rename to small letters", vfs_rename("/TFCAPS", "/tfcaps"), 0);
        TEST_ASSERT_EQ("listed in small letters", count_listed("/", "tfcaps"), 1);
        TEST_ASSERT_EQ("and no longer in capitals", count_listed("/", "TFCAPS"), 0);
        TEST_ASSERT_EQ("cleanup the capitals", vfs_rmdir("/tfcaps"), 0);

        struct fat32_dir_entry entry = {0};
        memcpy(entry.name, "README  ", 8);
        memcpy(entry.ext, "TXT", 3);
        const struct {
            uint8_t flags;
            const char *shown;
        } cases[] = {
            {0, "README.TXT"}, {0x08, "readme.TXT"}, {0x10, "README.txt"}, {0x18, "readme.txt"}};
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char shown[256];
            entry.case_flags = cases[i].flags;
            fat32_test_entry_name(&entry, shown);
            TEST_ASSERT("a short name is shown in the case it records",
                        strcmp(shown, cases[i].shown) == 0);
        }
    }

    // rename replaces an existing target of the same kind, and refuses the rest
    {
        const char *src = "/tfrsrc.tmp";
        const char *dst = "/tfrdst.tmp";
        const char *dir = "/tfrdir";
        struct stat st;

        TEST_ASSERT_EQ("create the source", write_file(src, "new"), 0);
        TEST_ASSERT_EQ("create the target", write_file(dst, "old!"), 0);

        TEST_ASSERT_EQ("rename onto an existing file", vfs_rename(src, dst), 0);
        TEST_ASSERT_EQ("the target is listed once", count_listed("/", "tfrdst.tmp"), 1);
        TEST_ASSERT_EQ("the target holds the source", first_byte(dst), 'n');
        TEST_ASSERT("the source name is gone", vfs_stat(src, &st) != 0);

        TEST_ASSERT_EQ("mkdir for the kind checks", vfs_mkdir(dir), 0);
        TEST_ASSERT_EQ("a file does not replace a directory", vfs_rename(dst, dir), -EISDIR);
        TEST_ASSERT_EQ("a directory does not replace a file", vfs_rename(dir, dst), -ENOTDIR);
        TEST_ASSERT_EQ("a directory cannot move beneath itself", vfs_rename(dir, "/tfrdir/in"),
                       -EINVAL);

        TEST_ASSERT_EQ("mkdir a second directory", vfs_mkdir("/tfrdir2"), 0);
        TEST_ASSERT_EQ("fill it", write_file("/tfrdir2/f.tmp", "f"), 0);
        TEST_ASSERT_EQ("a non-empty directory is not replaced", vfs_rename(dir, "/tfrdir2"),
                       -ENOTEMPTY);
        TEST_ASSERT_EQ("empty it", vfs_unlink("/tfrdir2/f.tmp"), 0);
        TEST_ASSERT_EQ("an empty directory is replaced", vfs_rename(dir, "/tfrdir2"), 0);
        TEST_ASSERT_EQ("the replaced name is listed once", count_listed("/", "tfrdir2"), 1);
        TEST_ASSERT("the source directory is gone", vfs_stat(dir, &st) != 0);

        TEST_ASSERT_EQ("cleanup the target", vfs_unlink(dst), 0);
        TEST_ASSERT_EQ("cleanup the directory", vfs_rmdir("/tfrdir2"), 0);
    }

    // A directory moved to another parent takes its ".." with it
    {
        int err = 0;
        uint32_t dotdot = 0;

        TEST_ASSERT_EQ("mkdir first parent", vfs_mkdir("/tfmva"), 0);
        TEST_ASSERT_EQ("mkdir second parent", vfs_mkdir("/tfmvb"), 0);
        TEST_ASSERT_EQ("mkdir the one that moves", vfs_mkdir("/tfmva/d"), 0);
        TEST_ASSERT_EQ("move it across", vfs_rename("/tfmva/d", "/tfmvb/d"), 0);

        struct vfs_vnode *moved = vfs_resolve_path("/tfmvb/d", NULL, &err);
        struct vfs_vnode *parent = vfs_resolve_path("/tfmvb", NULL, &err);
        TEST_ASSERT("moved directory resolves", moved != NULL && parent != NULL);

        if (moved && parent) {
            TEST_ASSERT_EQ("read its ..", fat32_test_dotdot(moved, &dotdot), 0);
            TEST_ASSERT_EQ("its .. names the new parent", dotdot,
                           (uint32_t)(uintptr_t)parent->internal_info);
        }
        if (moved) {
            vfs_vnode_put(moved);
        }
        if (parent) {
            vfs_vnode_put(parent);
        }

        TEST_ASSERT_EQ("cleanup moved dir", vfs_rmdir("/tfmvb/d"), 0);
        TEST_ASSERT_EQ("cleanup second parent", vfs_rmdir("/tfmvb"), 0);
        TEST_ASSERT_EQ("cleanup first parent", vfs_rmdir("/tfmva"), 0);
    }

    /*
     * A write refused partway reports what landed, and the offset and size
     * cover exactly that, so a retry from the offset repeats and loses nothing.
     * Every page allocation the write makes is refused in turn.
     */
    {
        const int len = 3 * 4096;
        int ok = 1;
        int partial = 0;

        for (int i = 0; i < len; i++) {
            big_pattern[i] = (uint8_t)(i * 7);
        }

        for (unsigned long nth = 1; nth <= 48 && ok; nth++) {
            int fd = vfs_open(BIG_FILE, O_RDWR | O_CREAT | O_TRUNC);
            if (fd < 0) {
                ok = 0;
                break;
            }

            // An unaligned buffer is written page by page, an aligned one in one request.
            pmm_test_fail_nth((nth + 1) / 2);
            int r = vfs_write(fd, big_pattern + nth % 2, (size_t)len);
            pmm_test_fail_nth(0);

            long off = vfs_lseek(fd, 0, SEEK_CUR);
            struct stat st;
            int st_ok = vfs_fstat(fd, &st) == 0;

            if (r > 0) {
                ok = off == r && st_ok && (long)st.st_size >= r;
                partial |= r < len;
            } else {
                ok = off == 0;
            }
            vfs_close(fd);
        }

        TEST_ASSERT("a refused write moves the offset by what it reports", ok);
        TEST_ASSERT("some refusal landed partway through", partial);
        vfs_unlink(BIG_FILE);
    }

    /*
     * An unlinked file stays whole through a descriptor still open on it: its
     * clusters are not handed to the next file until the last close.
     */
    {
        const char *doomed = "/tunl.tmp";
        const char *next = "/tunl2.tmp";
        const int len = 8192;
        int ok = 1;

        memset(big_pattern, 0x6B, len);
        memset(big_readback, 0x33, len);

        int fd = vfs_open(doomed, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("open the file to unlink", fd >= 0);
        if (fd >= 0) {
            TEST_ASSERT_EQ("fill it", vfs_write(fd, big_pattern, len), len);
            TEST_ASSERT_EQ("unlink it while open", vfs_unlink(doomed), 0);

            int nfd = vfs_open(next, O_RDWR | O_CREAT | O_TRUNC);
            TEST_ASSERT("create a file after it", nfd >= 0);
            if (nfd >= 0) {
                TEST_ASSERT_EQ("fill that too", vfs_write(nfd, big_readback, len), len);
                vfs_close(nfd);
            }

            memset(big_readback, 0, len);
            ok = vfs_lseek(fd, 0, SEEK_SET) == 0 && vfs_read(fd, big_readback, len) == len
                 && memcmp(big_readback, big_pattern, len) == 0;
            vfs_close(fd);
        }
        TEST_ASSERT("the unlinked file still reads back whole", ok);

        TEST_ASSERT_EQ("the later file kept its own bytes", first_byte(next), 0x33);
        vfs_unlink(next);
    }

    // A descriptor whose name was unlinked and reused writes to its own file
    {
        const char *name = "/treuse.tmp";
        struct stat st;

        int fd = vfs_open(name, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("open the first file", fd >= 0);
        if (fd >= 0) {
            vfs_write(fd, "old", 3);
            TEST_ASSERT_EQ("unlink it", vfs_unlink(name), 0);
            TEST_ASSERT_EQ("reuse the name", write_file(name, "new"), 0);
            TEST_ASSERT_EQ("write through the old descriptor", vfs_write(fd, "XXXXXXXX", 8), 8);
            vfs_close(fd);
        }

        TEST_ASSERT_EQ("stat the reused name", vfs_stat(name, &st), 0);
        TEST_ASSERT_EQ("its size is its own", (int)st.st_size, 3);
        TEST_ASSERT_EQ("so are its bytes", first_byte(name), 'n');
        vfs_unlink(name);
    }

    // Replacing a file by rename does not take its clusters from under an
    // open descriptor
    {
        const char *target = "/trrt.tmp";
        const char *source = "/trrs.tmp";
        const char *filler = "/trrx.tmp";
        char buf[8] = {0};

        int fd = vfs_open(target, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("open the target", fd >= 0);
        if (fd >= 0) {
            vfs_write(fd, "target", 6);
            TEST_ASSERT_EQ("create the source", write_file(source, "source"), 0);
            TEST_ASSERT_EQ("rename over the open target", vfs_rename(source, target), 0);

            memset(big_pattern, 0x44, 8192);
            int ffd = vfs_open(filler, O_RDWR | O_CREAT | O_TRUNC);
            if (ffd >= 0) {
                vfs_write(ffd, big_pattern, 8192);
                vfs_close(ffd);
            }

            TEST_ASSERT("the replaced file still reads", vfs_lseek(fd, 0, SEEK_SET) == 0
                                                             && vfs_read(fd, buf, 6) == 6
                                                             && memcmp(buf, "target", 6) == 0);
            vfs_close(fd);
        }

        TEST_ASSERT_EQ("the name holds the source", first_byte(target), 's');
        vfs_unlink(target);
        vfs_unlink(filler);
    }

    // What a file never wrote reads as zeros off the card, however its clusters were used before.
    {
        static uint8_t junk[32768], back[32768];
        memset(junk, 0xAA, sizeof(junk));
        int dfd = vfs_open("/tm2junk.tmp", O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("gap: write junk to reuse",
                    dfd >= 0 && vfs_write(dfd, junk, sizeof(junk)) == (int)sizeof(junk));
        struct vfs_file *jf = dfd >= 0 ? vfs_test_file_at(dfd) : NULL;
        uint32_t junk_start = jf ? (uint32_t)(uintptr_t)jf->node->internal_info : 0;
        if (dfd >= 0) {
            vfs_close(dfd);
        }
        vfs_unlink("/tm2junk.tmp");
        fat32_test_set_alloc_hint(junk_start);

        int fd = vfs_open("/tm2gap.tmp", O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("gap: a write past the end",
                    fd >= 0 && vfs_lseek(fd, sizeof(back), SEEK_SET) == (vfs_off_t)sizeof(back)
                        && vfs_write(fd, "x", 1) == 1);
        int zeros = 0;
        struct vfs_file *f = fd >= 0 ? vfs_test_file_at(fd) : NULL;
        if (f) {
            pagecache_invalidate(f->node);
            pagecache_drop_device(block_device_lookup("sd0"));
            vfs_lseek(fd, 0, SEEK_SET);
            zeros = vfs_read(fd, back, sizeof(back)) == (int)sizeof(back);
            for (size_t i = 0; zeros && i < sizeof(back); i++) {
                zeros = back[i] == 0;
            }
        }
        TEST_ASSERT("gap: the bytes skipped read as zeros", zeros);

        memset(junk, 0xCC, 1000);
        int tails = fd >= 0 && vfs_lseek(fd, 0, SEEK_SET) == 0 && vfs_ftruncate(fd, 0) == 0
                    && vfs_write(fd, junk, 1000) == 1000 && vfs_ftruncate(fd, 10) == 0
                    && vfs_lseek(fd, 5000, SEEK_SET) == 5000 && vfs_write(fd, "y", 1) == 1;
        TEST_ASSERT("tail: write, shrink and extend", tails);
        if (f) {
            pagecache_invalidate(f->node);
            pagecache_drop_device(block_device_lookup("sd0"));
            vfs_lseek(fd, 0, SEEK_SET);
            tails = vfs_read(fd, back, 5001) == 5001 && back[5000] == 'y';
            for (size_t i = 10; tails && i < 5000; i++) {
                tails = back[i] == 0;
            }
        }
        TEST_ASSERT("tail: what truncate cut reads as zeros once the file grows past it", tails);
        if (fd >= 0) {
            vfs_close(fd);
        }
        vfs_unlink("/tm2gap.tmp");
    }

    // a card that cannot be read is an error, and not remembered as a missing file
    {
        struct stat st;
        TEST_ASSERT_EQ("setup: make a file", write_file("/tunread.txt", "x"), 0);
        TEST_ASSERT_EQ("an unreadable directory", stat_unreadable("/tunread.txt"), -EIO);
        TEST_ASSERT_EQ("the file is there once it reads", vfs_stat("/tunread.txt", &st), 0);
        TEST_ASSERT_EQ("clean up", vfs_unlink("/tunread.txt"), 0);
    }

    // an append that fails at any request leaves no cluster in two files
    {
        unsigned long left = 0;
        int shared = 0;
        unsigned long nth = 1;
        for (; nth <= 200 && left == 0; nth++) {
            shared += !append_failing_at(nth, &left);
        }
        TEST_ASSERT("setup: the sweep covered the whole append", nth > 5 && left != 0);
        TEST_ASSERT_EQ("a failed append never shares a cluster with a later file", shared, 0);
    }

    // a write into part of a sector keeps the rest of it, whichever request fails
    {
        const char *path = "/tfailrmw.tmp";
        int lost = 0;
        unsigned long left = 0;
        for (unsigned long nth = 1; nth <= 20 && left == 0; nth++) {
            fill_file(path, 'a', 400, O_TRUNC);
            block_test_fail_nth(nth);
            fill_file(path, 'a', 10, 0);
            left = block_test_fail_nth(0);
            lost += !all_bytes(path, 'a', 400);
        }
        TEST_ASSERT("setup: the sweep covered the whole write", left != 0);
        TEST_ASSERT_EQ("a failed request never zeroes the bytes around a write", lost, 0);
        vfs_unlink(path);
    }

    // a write reports a size that did not reach the card, and fsync or close puts it there
    {
        const char *path = "/tfailsize.tmp";
        int silent = 0, unsynced = 0, unclosed = 0;
        unsigned long left = 0;
        for (unsigned long nth = 1; nth <= 20 && left == 0; nth++) {
            for (int sync = 0; sync < 2; sync++) {
                fill_file(path, 'a', 400, O_TRUNC);
                int fd = vfs_open(path, O_WRONLY | O_APPEND);
                block_test_fail_nth(nth);
                int n = vfs_write(fd, "a", 1);
                left = block_test_fail_nth(0);
                struct stat st;
                vfs_fstat(fd, &st);
                int synced = sync ? vfs_fsync(fd) : 0;
                size_t size = (size_t)st.st_size;
                if (sync) {
                    unsynced += synced != 0 || fat32_test_entry_size(vfs_test_file_at(fd)) != size;
                }
                vfs_close(fd);
                silent += left == 0 && n == 1;
                unclosed += !all_bytes(path, 'a', size);
            }
        }
        TEST_ASSERT("setup: the sweep covered the whole append", left != 0);
        TEST_ASSERT_EQ("a write whose size did not land fails", silent, 0);
        TEST_ASSERT_EQ("fsync writes the size", unsynced, 0);
        TEST_ASSERT_EQ("close writes the size", unclosed, 0);
        vfs_unlink(path);
    }

    // a write far past the end that fails gives back the clusters it had added
    {
        int fd = vfs_open("/tfailgap.tmp", O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT_EQ("setup: one byte", vfs_write(fd, "a", 1), 1);
        block_test_fail_nth(60);
        int n = vfs_pwrite(fd, "b", 1, 64L * 1024);
        TEST_ASSERT_EQ("setup: the failure landed in the gap", block_test_fail_nth(0), 0);
        TEST_ASSERT("the write fails", n < 0);
        TEST_ASSERT_EQ("and the file has one cluster",
                       fat32_test_chain_length(vfs_test_file_at(fd)), 1);
        TEST_ASSERT_EQ("the same write works", vfs_pwrite(fd, "b", 1, 64L * 1024), 1);
        vfs_close(fd);
        vfs_unlink("/tfailgap.tmp");
    }

    // an empty file holds no cluster: new, after a write that failed, and once truncated
    {
        int fd = vfs_open("/tnoclust.tmp", O_RDWR | O_CREAT | O_TRUNC);
        struct vfs_file *file = vfs_test_file_at(fd);
        TEST_ASSERT_EQ("a new file has no cluster", fat32_test_chain_length(file), 0);
        block_test_fail_nth(60);
        int n = vfs_pwrite(fd, "b", 1, 64L * 1024);
        TEST_ASSERT_EQ("setup: the write failed part-way", block_test_fail_nth(0), 0);
        TEST_ASSERT("the write fails", n < 0);
        TEST_ASSERT_EQ("and leaves it none", fat32_test_chain_length(file), 0);
        TEST_ASSERT_EQ("then one is written", vfs_pwrite(fd, "abc", 3, 0), 3);
        TEST_ASSERT_EQ("which takes a cluster", fat32_test_chain_length(file), 1);
        TEST_ASSERT_EQ("truncate it", vfs_ftruncate(fd, 0), 0);
        TEST_ASSERT_EQ("and the cluster is given back", fat32_test_chain_length(file), 0);
        vfs_close(fd);
        vfs_unlink("/tnoclust.tmp");
    }

    // on a card that fills up, a write lands what fits and leaves the chain that long
    {
        const uint32_t cluster = fat32_test_cluster_bytes();
        const size_t fits = 4 * cluster - 100;
        memset(big_pattern, 'f', BIG_SIZE);
        fat32_test_set_alloc_hint(2);
        int fd = vfs_open("/tfull.tmp", O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT_EQ("setup: a first cluster", vfs_write(fd, big_pattern, 100), 100);

        fat32_test_leave_free(3);
        int landed = vfs_write(fd, big_pattern, BIG_SIZE);
        int refused = vfs_write(fd, big_pattern, 100);
        int gap = vfs_pwrite(fd, "g", 1, 10 * (vfs_off_t)cluster);
        fat32_test_leave_free(0);

        // With one cluster left a directory gets it, and the next gets none.
        fat32_test_leave_free(1);
        int last_dir = vfs_mkdir("/tfulla");
        int no_dir = vfs_mkdir("/tfullb");
        fat32_test_leave_free(0);
        TEST_ASSERT_EQ("full card: the last cluster makes a directory", last_dir, 0);
        TEST_ASSERT_EQ("full card: then mkdir finds no space", no_dir, -ENOSPC);
        vfs_rmdir("/tfulla");

        TEST_ASSERT_EQ("full card: what fits is written", landed, (int)fits);
        TEST_ASSERT_EQ("full card: then nothing is", refused, -ENOSPC);
        TEST_ASSERT_EQ("full card: nor past a gap", gap, -ENOSPC);
        TEST_ASSERT_EQ("full card: the chain holds the file and no more",
                       fat32_test_chain_length(vfs_test_file_at(fd)), 4);
        vfs_close(fd);
        TEST_ASSERT("full card: the bytes are there",
                    all_bytes("/tfull.tmp", 'f', 4 * (size_t)cluster));
        vfs_unlink("/tfull.tmp");
    }

    // a write over scattered free clusters, and over a FAT sector's edge, reads back whole
    {
        const int rounds = 40;
        const uint32_t hints[] = {2, 128 * 9 - 2};
        for (size_t h = 0; h < sizeof(hints) / sizeof(hints[0]); h++) {
            const uint32_t cluster = fat32_test_cluster_bytes();
            fat32_test_set_alloc_hint(hints[h]);
            memset(big_pattern, 'x', BIG_SIZE);
            int a = vfs_open("/tfrag_a.tmp", O_WRONLY | O_CREAT | O_TRUNC);
            int b = vfs_open("/tfrag_b.tmp", O_WRONLY | O_CREAT | O_TRUNC);
            for (int i = 0; i < rounds; i++) {
                vfs_write(a, big_pattern, cluster);
                vfs_write(b, big_pattern, cluster);
            }
            vfs_close(a);
            vfs_close(b);
            vfs_unlink("/tfrag_a.tmp");

            fat32_test_set_alloc_hint(hints[h]);
            int whole = 1;
            int fd = vfs_open("/tfrag_c.tmp", O_RDWR | O_CREAT | O_TRUNC);
            for (int i = 0; i < 6; i++) {
                memset(big_pattern, 'a' + i, BIG_SIZE);
                whole &= vfs_write(fd, big_pattern, BIG_SIZE - 7) == BIG_SIZE - 7;
            }
            pagecache_invalidate(vfs_test_file_at(fd)->node);
            vfs_lseek(fd, 0, SEEK_SET);
            for (int i = 0; i < 6; i++) {
                whole &= vfs_read(fd, big_readback, BIG_SIZE - 7) == BIG_SIZE - 7;
                for (int k = 0; whole && k < BIG_SIZE - 7; k++) {
                    whole = big_readback[k] == 'a' + i;
                }
            }
            vfs_close(fd);
            TEST_ASSERT("scattered: every byte reads back", whole);
            size_t left = (size_t)rounds * cluster;
            TEST_ASSERT("scattered: the file between them is untouched",
                        all_bytes_long("/tfrag_b.tmp", 'x', left));
            vfs_unlink("/tfrag_b.tmp");
            vfs_unlink("/tfrag_c.tmp");
        }
    }

    // whatever request fails, a file that then grows shows none of what the card held before
    {
        int stale = 0;
        unsigned long left = 0, nth = 1;
        for (; nth <= 60 && left == 0; nth++) {
            fat32_test_set_alloc_hint(2);
            fill_file("/tstale_old.tmp", 'x', BIG_SIZE, O_TRUNC);
            vfs_unlink("/tstale_old.tmp");
            int fd = vfs_open("/tstale.tmp", O_RDWR | O_CREAT | O_TRUNC);
            fat32_test_set_alloc_hint(2);
            memset(big_pattern, 'y', BIG_SIZE);
            block_test_fail_nth(nth);
            int n = vfs_pwrite(fd, big_pattern, 9000, 0);
            left = block_test_fail_nth(0);
            size_t end = n > 0 ? (size_t)n : 0;
            struct stat st;
            vfs_fstat(fd, &st);
            end = (size_t)st.st_size > end ? (size_t)st.st_size : end;
            vfs_pwrite(fd, "z", 1, BIG_SIZE - 1);
            pagecache_invalidate(vfs_test_file_at(fd)->node);
            vfs_lseek(fd, 0, SEEK_SET);
            int got = vfs_read(fd, big_readback, BIG_SIZE);
            stale += got != BIG_SIZE;
            for (size_t i = 0; i < BIG_SIZE - 1; i++) {
                stale += big_readback[i] != (i < end ? 'y' : 0);
            }
            vfs_close(fd);
            vfs_unlink("/tstale.tmp");
        }
        TEST_ASSERT("setup: the sweep covered the whole write", left != 0 && nth > 4);
        TEST_ASSERT_EQ("a failed write leaves nothing stale past the end", stale, 0);
    }

    // whichever request of a rename fails, lookups agree with the card on where the file is
    {
        int wrong = 0, failed = 0;
        unsigned long left = 0;
        for (unsigned long nth = 1; nth <= 40 && left == 0; nth++) {
            struct stat st;
            vfs_close(vfs_open("/TRENOLD.TMP", O_WRONLY | O_CREAT));
            vfs_stat("/TRENNEW.TMP", &st); // remembered as absent
            block_test_fail_nth(nth);
            failed += vfs_rename("/TRENOLD.TMP", "/TRENNEW.TMP") != 0;
            left = block_test_fail_nth(0);
            int old_seen = vfs_stat("/TRENOLD.TMP", &st);
            int new_seen = vfs_stat("/TRENNEW.TMP", &st);
            vfs_test_drop_names();
            wrong += vfs_stat("/TRENOLD.TMP", &st) != old_seen;
            wrong += vfs_stat("/TRENNEW.TMP", &st) != new_seen;
            vfs_unlink("/TRENOLD.TMP");
            vfs_unlink("/TRENNEW.TMP");
        }
        TEST_ASSERT("setup: the sweep covered the whole rename", left != 0 && failed > 0);
        TEST_ASSERT_EQ("a failed rename leaves no stale name", wrong, 0);
    }

    // two empty files have no cluster to tell them apart by
    {
        struct stat st;
        int a = vfs_open("/tempty_a", O_RDWR | O_CREAT);
        int b = vfs_open("/tempty_b", O_RDWR | O_CREAT);
        TEST_ASSERT("empty files opened", a >= 0 && b >= 0);
        TEST_ASSERT("they have a vnode each",
                    vfs_test_file_at(a)->node != vfs_test_file_at(b)->node);
        TEST_ASSERT_EQ("an empty file is renamed over the other",
                       vfs_rename("/tempty_a", "/tempty_b"), 0);
        TEST_ASSERT_EQ("write to the renamed one", vfs_write(a, "aaaa", 4), 4);
        TEST_ASSERT_EQ("write to the replaced one", vfs_write(b, "b", 1), 1);
        vfs_close(b);
        vfs_test_drop_names();
        TEST_ASSERT_EQ("the name is the renamed file", vfs_stat("/tempty_b", &st), 0);
        TEST_ASSERT_EQ("with what was written to it", st.st_size, 4);
        vfs_close(a);
        TEST_ASSERT_EQ("clean up", vfs_unlink("/tempty_b"), 0);
    }

    // after everything above, failures included, the card's free count is what its FAT says
    {
        uint32_t recorded = 0, real = 0;
        TEST_ASSERT_EQ("free count read", fat32_test_free_counts(&recorded, &real), 0);
        TEST_ASSERT_EQ("the card records how many clusters are free", recorded, real);
    }

    TEST_SUITE_END("FAT32");
}
