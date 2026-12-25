/*
 * fat32.h - Public API for the FAT32 filesystem driver.
 */

#ifndef PERSPICUA_FS_FAT32_H
#define PERSPICUA_FS_FAT32_H

#include <stddef.h>
#include <stdint.h>

#include "driver/block.h"
#include "fs/vfs.h"

/*
 * struct partition_entry - MBR partition table entry.
 */
struct partition_entry {
    uint8_t boot_flag;
    uint8_t chs_start[3];
    uint8_t type;
    uint8_t chs_end[3];
    uint32_t lba_start;
    uint32_t num_sectors;
} __attribute__((packed));

/*
 * struct mbr - Master Boot Record sector layout.
 */
struct mbr {
    uint8_t bootstrap[446];
    struct partition_entry partitions[4];
    uint16_t signature;
} __attribute__((packed));

/*
 * struct fat32_bpb - FAT32 BIOS Parameter Block.
 */
struct fat32_bpb {
    uint8_t jmp[3];
    uint8_t oem[8];
    uint16_t bytes_per_sector;
    uint8_t sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t num_fats;
    uint16_t root_entries;
    uint16_t total_sectors_16;
    uint8_t media_type;
    uint16_t sectors_per_fat_16;
    uint16_t sectors_per_track;
    uint16_t num_heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
    uint32_t sectors_per_fat_32;
    uint16_t flags;
    uint16_t fat_version;
    uint32_t root_cluster;
    uint16_t fs_info_sector;
    uint16_t backup_boot_sector;
    uint8_t reserved[12];
    uint8_t drive_number;
    uint8_t reserved1;
    uint8_t boot_signature;
    uint32_t volume_id;
    uint8_t volume_label[11];
    uint8_t system_id[8];
} __attribute__((packed));

/*
 * struct fat32_dir_entry - Standard 32-byte FAT directory entry.
 */
struct fat32_dir_entry {
    uint8_t name[8];
    uint8_t ext[3];
    uint8_t attributes;
    uint8_t case_flags;
    uint8_t create_time_ms;
    uint16_t create_time;
    uint16_t create_date;
    uint16_t last_access_date;
    uint16_t cluster_high;
    uint16_t last_mod_time;
    uint16_t last_mod_date;
    uint16_t cluster_low;
    uint32_t size;
} __attribute__((packed));

// Room for any name, long or short, and its terminator.
#define FAT32_LFN_BUF_SIZE 256

/*
 * struct fat32_lfn_entry - Long file name support for FAT.
 */
struct fat32_lfn_entry {
    uint8_t sequence;
    uint16_t name1[5];
    uint8_t attributes;
    uint8_t type;
    uint8_t checksum;
    uint16_t name2[6];
    uint16_t first_cluster;
    uint16_t name3[2];
} __attribute__((packed));

/*
 * struct fat32_fs - Runtime state of a mounted FAT32 filesystem.
 */
struct fat32_fs {
    struct block_device *dev;
    uint32_t partition_lba_start;

    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t sectors_per_fat;
    uint32_t root_cluster;

    uint32_t fat_lba_start;
    uint32_t data_lba_start;

    // Highest cluster the data area can address; anything above is corrupt.
    uint32_t max_cluster;

    // The free-cluster count kept in the FSInfo sector.
    uint32_t fsinfo_lba;    // 0 when the volume has none
    uint32_t free_clusters; // or FAT32_FREE_UNKNOWN
    uint32_t next_free;     // where the card says to start looking for a free cluster
    int fsinfo_behind;      // the count changed since it was written
};

#define FAT32_FREE_UNKNOWN 0xFFFFFFFFU

int fat32_init(const char *device_name);

// The volume's root directory, with a reference.
struct vfs_vnode *fat32_get_root_node(void);

int fat32_mount(const char *path);

#ifdef CONFIG_TESTS
/*
 * Test hook exposing the internal long-name fragment placement so its bounds
 * checks can be driven directly with entries no well-formed volume produces.
 */
int fat32_test_extract_lfn_part(const struct fat32_lfn_entry *lfn, char *name_buf, size_t buf_len);

// The size the file's directory entry holds, which is what a reboot would find.
uint32_t fat32_test_entry_size(const struct vfs_file *file);

// How many clusters the file's chain holds.
uint32_t fat32_test_chain_length(const struct vfs_file *file);

// Where the next free-cluster search starts, so a test can make a freed chain the next one used.
void fat32_test_set_alloc_hint(uint32_t cluster);

// Makes the volume end after its nth free cluster, as if the rest were in use; 0 undoes that.
void fat32_test_leave_free(uint32_t n);

/*
 * Test hook for BPB validation, so crafted geometries can be checked without
 * a device backing them.
 */
int fat32_test_geometry_from_bpb(const struct fat32_bpb *bpb, uint32_t partition_lba,
                                 uint64_t device_blocks, struct fat32_fs *out);

// The cluster a directory's ".." entry records.
int fat32_test_dotdot(struct vfs_vnode *dir, uint32_t *out);

// The name an entry with no long name is shown under.
void fat32_test_entry_name(const struct fat32_dir_entry *entry, char out[FAT32_LFN_BUF_SIZE]);

// The free clusters the FSInfo sector on the card claims, and those the FAT has.
int fat32_test_free_counts(uint32_t *recorded, uint32_t *real);

// The mounted volume's cluster size in bytes.
uint32_t fat32_test_cluster_bytes(void);

// FAT entries looked up since boot.
unsigned long fat32_test_fat_lookups(void);

// Directories walked since boot, whole or in part.
unsigned long fat32_test_dir_walks(void);

// The mount path up to the point it would replace the mounted volume.
int fat32_test_read_volume(struct block_device *dev);

/*
 * Mounts dev in place of the live volume for one lookup of name and one
 * readdir of its root, then puts the live volume back. fat32_lock is held
 * throughout, so no other FAT32 operation sees the swap.
 */
int fat32_test_scan_root(struct block_device *dev, const char *name, int *found, int *readdir_ret);
#endif

#endif // PERSPICUA_FS_FAT32_H
