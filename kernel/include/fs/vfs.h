/*
 * vfs.h - Public API for the Virtual Filesystem (VFS) layer.
 */

#ifndef PERSPICUA_FS_VFS_H
#define PERSPICUA_FS_VFS_H

#include <stddef.h>
#include <stdint.h>

#include "uapi/fcntl.h"
#include "uapi/dirent.h"
#include "uapi/stat.h"

#include "core/lock.h"
#include "core/mutex.h"

#define VFS_MAX_PATH_LEN 4096

#ifdef CONFIG_MAX_FDS
    #define VFS_MAX_FDS CONFIG_MAX_FDS
#else
    #define VFS_MAX_FDS 64
#endif
#define VFS_MAX_MOUNTS 8

typedef int64_t vfs_off_t;

/*
 * enum vfs_vnode_type - Categories of filesystem objects.
 */
enum vfs_vnode_type {
    VFS_VNODE_TYPE_REGULAR,
    VFS_VNODE_TYPE_DIR,
    VFS_VNODE_TYPE_DEVICE
};

struct vfs_vnode;
struct vfs_file;

#define VFS_NAME_SIZE 256

/*
 * struct vfs_vnode_ops - Functional interface for filesystem-specific operations.
 */
struct vfs_vnode_ops {
    /*
     * read/write operate at *offset and advance it by what they transferred.
     * The cursor is passed rather than taken from file->offset so pread and
     * pwrite can supply their own without disturbing the descriptor's. Streams
     * with no position (pipes, ttys) leave it alone.
     */
    int (*read)(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset);
    // read into user memory; optional. Bytes copied before a fault count as read.
    int (*read_user)(struct vfs_file *file, void *ubuf, size_t size, vfs_off_t *offset);
    int (*write)(struct vfs_file *file, const void *buffer, size_t size, vfs_off_t *offset);

    // A stream has no position and its reads may block indefinitely, so no position lock is taken.
    int stream;

    // Set when a directory changes only through these ops, so what a lookup found stays true.
    int names_cached;

    // Called once, as the last reference goes. May sleep.
    void (*release)(struct vfs_vnode *node);
    int (*truncate)(struct vfs_vnode *node, vfs_off_t length);
    // The named file with a reference, NULL when there is none, or VFS_LOOKUP_ERROR. The
    // filesystem may name a new vnode; one it leaves unnamed gets filename.
    struct vfs_vnode *(*lookup)(struct vfs_vnode *dir, const char *filename);
    int (*readdir)(struct vfs_file *file, void *buffer, size_t count);
    int (*close)(struct vfs_file *file);
    int (*stat)(struct vfs_vnode *node, struct stat *buf);
    int (*mmap)(struct vfs_file *file, uintptr_t vaddr, size_t length, int prot, int flags);
    int (*write_page)(struct vfs_vnode *node, size_t page_index, void *data, size_t valid_bytes);

    // Writes what the filesystem still owes the disk for node besides its pages. NULL when nothing.
    int (*fsync)(struct vfs_vnode *node);
    int (*mkdir)(struct vfs_vnode *parent, const char *name);
    int (*create)(struct vfs_vnode *parent, const char *name);
    int (*rmdir)(struct vfs_vnode *parent, const char *name);
    int (*unlink)(struct vfs_vnode *parent, const char *name);
    // stored holds new_name, and is left holding the name the file is listed under.
    int (*rename)(struct vfs_vnode *old_parent, const char *old_name, struct vfs_vnode *new_parent,
                  const char *new_name, char stored[VFS_NAME_SIZE]);
};

// What a lookup returns when it could not tell whether the name is there.
#define VFS_LOOKUP_ERROR(err) ((struct vfs_vnode *)(intptr_t)(err))
#define VFS_LOOKUP_ERROR_MAX  4095

/*
 * struct vfs_vnode - The primary VFS object representing a file or directory.
 *
 * A file has one vnode for as long as anything refers to it. name and parent change when it is
 * renamed: read them under the VFS's lock, through vfs_vnode_path or a path walk.
 */
struct vfs_vnode {
    enum vfs_vnode_type type;
    char name[VFS_NAME_SIZE];
    vfs_off_t file_size;
    struct vfs_vnode *parent;
    struct vfs_vnode_ops *ops;
    void *internal_info;
    void *fs_data; // the filesystem's own
    atomic_t refcount;

    // The VFS's: whether no name leads here any more, and the table lookup results are shared by.
    int removed;
    int shared;
    struct vfs_vnode *shared_next;
};

struct vfs_mount;

/*
 * struct vfs_fs - A filesystem type.
 */
struct vfs_fs {
    const char *name;
    // Optional, called once the mount is out of the tree. May sleep.
    void (*unmounted)(struct vfs_mount *m);
};

/*
 * struct vfs_mount - A mounted filesystem: a walk that reaches covered goes on from root.
 */
struct vfs_mount {
    const struct vfs_fs *fs;
    void *fs_private;
    struct vfs_vnode *root;
    struct vfs_vnode *covered;
    int made_point; // covered was made for the mount, as the filesystem has no such directory
};

/*
 * struct vfs_dir_pos - Where a directory listing has got to.
 */
struct vfs_dir_pos {
    uint32_t fs_offset; // position the filesystem's readdir understands
    uint32_t mount_idx; // how far through the mount table synthetic entries are
    uint32_t dot_idx;   // 0 = "." next, 1 = ".." next, 2 = done
};

/*
 * struct vfs_file - An open instance of a vnode (file descriptor state).
 */
struct vfs_file {
    struct vfs_vnode *node;
    vfs_off_t offset;
    struct vfs_dir_pos dir_pos;
    int flags;
    atomic_t refcount;
    // Serialises offset and dir_pos between the holders a fork leaves sharing this file.
    struct kmutex pos_lock;
};

void vfs_init(void);
struct vfs_vnode *vfs_resolve_path(const char *path, struct vfs_vnode *cwd, int *error);
void vfs_vnode_put(struct vfs_vnode *node);
struct vfs_file *vfs_file_alloc(void);

/*
 * vfs_file_put - Drops a reference, releasing the file with the last one.
 *
 * The only correct way to release a struct vfs_file: dropping the count
 * without this runs neither the driver's close nor the vnode put.
 */
void vfs_file_put(struct vfs_file *f);

#ifdef CONFIG_TESTS
// Empties the name cache, releasing the vnodes it holds.
void vfs_test_drop_names(void);

// Open-file objects allocated but not yet released.
unsigned long vfs_test_live_files(void);

// The open-file object behind a descriptor, or NULL.
struct vfs_file *vfs_test_file_at(int fd);
#endif

int vfs_open(const char *path, int flags);

// Opens path for pid without taking a descriptor; NULL with *err set on failure.
struct vfs_file *vfs_open_file(const char *path, int flags, uint32_t pid, int *err);

// pread through a file the caller holds rather than through a descriptor.
int vfs_file_pread(struct vfs_file *f, void *buffer, size_t count, vfs_off_t offset);
int vfs_open_pid(const char *path, int flags, uint32_t pid);
int vfs_close(int fd);
vfs_off_t vfs_lseek(int fd, vfs_off_t offset, int whence);
int vfs_read(int fd, void *buffer, size_t count);
int vfs_pread(int fd, void *buffer, size_t count, vfs_off_t offset);

// The same into user memory, without a kernel buffer between. -ENOTSUP, with nothing read, when
// the file cannot do that.
int vfs_read_user(int fd, void *ubuf, size_t count);
int vfs_pread_user(int fd, void *ubuf, size_t count, vfs_off_t offset);
int vfs_write(int fd, const void *buffer, size_t count);
int vfs_pwrite(int fd, const void *buffer, size_t count, vfs_off_t offset);
int vfs_readdir(int fd, void *buffer, size_t count);
int vfs_stat(const char *path, struct stat *buf);
int vfs_fstat(int fd, struct stat *buf);
int vfs_truncate(const char *path, vfs_off_t length);
int vfs_ftruncate(int fd, vfs_off_t length);
int vfs_mkdir(const char *path);
int vfs_rmdir(const char *path);
int vfs_unlink(const char *path);
int vfs_rename(const char *oldpath, const char *newpath);
int vfs_fsync(int fd);
int vfs_dup2(int oldfd, int newfd);

/*
 * vfs_mount - Mounts a filesystem on a directory, or on a name its parent does not have.
 *
 * The mount takes its own reference to root. -EEXIST if something is mounted there, -EBUSY if
 * root is mounted elsewhere.
 */
int vfs_mount(const char *path, const struct vfs_fs *fs, void *fs_private, struct vfs_vnode *root);

// -EBUSY while another filesystem is mounted inside this one.
int vfs_unmount(const char *path);

// The path and type of the index-th mount, or -ENOENT past the last.
int vfs_get_mount(size_t index, char *path, size_t size, const char **fs_name);

// Writes node's absolute path to buf. Returns its length, 0 for a node that is in no directory, or
// -EINVAL when it does not fit.
int vfs_vnode_path(struct vfs_vnode *node, char *buf, size_t size);
int vfs_chdir(const char *path);
int vfs_getcwd(char *buf, size_t size);

#endif // PERSPICUA_FS_VFS_H
