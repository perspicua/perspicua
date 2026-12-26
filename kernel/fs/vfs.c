/*
 * vfs.c - Implementation of the Virtual Filesystem (VFS) layer.
 *
 * vfs_tree_mutex serialises everything that changes which names there are, and is taken before
 * any filesystem's lock. vfs_lock is a spinlock held only to read or change the mounts, the name
 * cache and the vnodes' names and parents: nothing is called, and no reference dropped, under it.
 */

#include "fs/vfs.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/lock.h"
#include "core/mutex.h"
#include "mm/heap.h"
#include "mm/slab.h"
#include "fs/devfs.h"
#include "fs/pagecache.h"
#include "sched/process.h"

static struct kmutex vfs_tree_mutex = KMUTEX_INIT;
static spinlock_t vfs_lock = SPINLOCK_INIT;

static struct vfs_mount *vfs_mounts[VFS_MAX_MOUNTS];
static int vfs_mount_count = 0;

static int empty_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    (void)file;
    (void)buffer;
    (void)count;
    return 0;
}

// Directories with no filesystem behind them: what "/" is mounted on, and made mount points.
static struct vfs_vnode_ops empty_dir_ops = {.readdir = empty_readdir};
static struct vfs_vnode vfs_base = {
    .type = VFS_VNODE_TYPE_DIR, .ops = &empty_dir_ops, .refcount = ATOMIC_INIT(1)};

/*
 * struct name_entry - What a lookup of name in dir found: node, or NULL for nothing.
 *
 * Holds a reference to both, so a directory's address cannot come to mean another one.
 */
struct name_entry {
    struct vfs_vnode *dir;
    struct vfs_vnode *node;
    struct name_entry *hash_next;
    struct name_entry *lru_prev;
    struct name_entry *lru_next;
    char name[];
};

#define NAME_CACHE_MAX  512
#define NAME_CACHE_HASH 256

static struct name_entry *name_hash[NAME_CACHE_HASH];
static struct name_entry *name_lru_head;
static struct name_entry *name_lru_tail;
static int name_count;
// Counts changes to the tree: a lookup caches its result only if none finished while it ran.
static unsigned long name_changes;

static size_t hash_name(const struct vfs_vnode *dir, const char *name)
{
    size_t h = (uintptr_t)dir >> 6;
    for (; *name; name++) {
        h = h * 31 + (uint8_t)*name;
    }
    return h % NAME_CACHE_HASH;
}

static void name_lru_unlink_locked(struct name_entry *e)
{
    *(e->lru_prev ? &e->lru_prev->lru_next : &name_lru_head) = e->lru_next;
    *(e->lru_next ? &e->lru_next->lru_prev : &name_lru_tail) = e->lru_prev;
}

static void name_lru_push_locked(struct name_entry *e)
{
    e->lru_prev = NULL;
    e->lru_next = name_lru_head;
    *(name_lru_head ? &name_lru_head->lru_prev : &name_lru_tail) = e;
    name_lru_head = e;
}

static struct name_entry *name_find_locked(const struct vfs_vnode *dir, const char *name)
{
    struct name_entry *e = name_hash[hash_name(dir, name)];
    while (e && (e->dir != dir || strcmp(e->name, name) != 0)) {
        e = e->hash_next;
    }
    if (e && e != name_lru_head) {
        name_lru_unlink_locked(e);
        name_lru_push_locked(e);
    }
    return e;
}

// Takes e out of the cache and chains it on doomed, for names_free once vfs_lock is dropped.
static void name_remove_locked(struct name_entry *e, struct name_entry **doomed)
{
    struct name_entry **pp = &name_hash[hash_name(e->dir, e->name)];
    while (*pp != e) {
        pp = &(*pp)->hash_next;
    }
    *pp = e->hash_next;
    name_lru_unlink_locked(e);
    name_count--;

    e->hash_next = *doomed;
    *doomed = e;
}

static void names_free(struct name_entry *doomed)
{
    while (doomed) {
        struct name_entry *next = doomed->hash_next;
        vfs_vnode_put(doomed->node);
        vfs_vnode_put(doomed->dir);
        slab_free(doomed);
        doomed = next;
    }
}

static struct name_entry *name_alloc(const char *name)
{
    size_t len = strlen(name) + 1;
    struct name_entry *e = slab_alloc(sizeof(*e) + len);
    if (e) {
        memcpy(e->name, name, len);
    }
    return e;
}

static void name_insert_locked(struct name_entry *e, struct vfs_vnode *dir, struct vfs_vnode *node,
                               struct name_entry **doomed)
{
    if (name_count >= NAME_CACHE_MAX) {
        name_remove_locked(name_lru_tail, doomed);
    }
    atomic_inc(&dir->refcount);
    e->dir = dir;
    e->node = node;
    if (node) {
        atomic_inc(&node->refcount);
    }

    size_t h = hash_name(dir, e->name);
    e->hash_next = name_hash[h];
    name_hash[h] = e;
    name_lru_push_locked(e);
    name_count++;
}

// Forgets every name of node, every name in it, and every name dir was found not to have.
static void names_forget_locked(const struct vfs_vnode *dir, const struct vfs_vnode *node,
                                struct name_entry **doomed)
{
    name_changes++;
    for (struct name_entry *e = name_lru_head, *next; e; e = next) {
        next = e->lru_next;
        if (e->node ? node && (e->node == node || e->dir == node)
                    : e->dir == dir || e->dir == node) {
            name_remove_locked(e, doomed);
        }
    }
}

static void names_forget_all(void)
{
    struct name_entry *doomed = NULL;
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    name_changes++;
    while (name_lru_head) {
        name_remove_locked(name_lru_head, &doomed);
    }
    spin_unlock_irqrestore(&vfs_lock, flags);
    names_free(doomed);
}

#ifdef CONFIG_TESTS
void vfs_test_drop_names(void)
{
    names_forget_all();
}
#endif

// Unlike strncpy, does not clear the rest of the buffer.
static void copy_path(char to[VFS_MAX_PATH_LEN], const char *path)
{
    size_t len = strnlen(path, VFS_MAX_PATH_LEN - 1);
    memcpy(to, path, len);
    to[len] = '\0';
}

/*
 * Vnodes made anew by each lookup, by directory and name, so that lookups of one file share one.
 * The table holds no reference: vfs_vnode_put takes a vnode out as its last one goes.
 */
#define SHARED_HASH 32
static struct vfs_vnode *shared_hash[SHARED_HASH];

// The vnode to use for a lookup's result, with a reference: node itself unless there was one.
static struct vfs_vnode *vnode_share_locked(struct vfs_vnode *node)
{
    struct vfs_vnode **bucket = &shared_hash[hash_name(node->parent, node->name) % SHARED_HASH];
    for (struct vfs_vnode *n = *bucket; n; n = n->shared_next) {
        if (!n->removed && n->parent == node->parent && n->ops == node->ops
            && n->internal_info == node->internal_info && strcmp(n->name, node->name) == 0
            && atomic_inc_not_zero(&n->refcount)) {
            return n;
        }
    }
    node->shared = 1;
    node->shared_next = *bucket;
    *bucket = node;
    return node;
}

static void vnode_unshare_locked(struct vfs_vnode *node)
{
    if (!node->shared) {
        return;
    }
    struct vfs_vnode **pp = &shared_hash[hash_name(node->parent, node->name) % SHARED_HASH];
    while (*pp != node) {
        pp = &(*pp)->shared_next;
    }
    *pp = node->shared_next;
    node->shared = 0;
}

static int mount_index_locked(const struct vfs_vnode *root)
{
    for (int i = 0; i < vfs_mount_count; i++) {
        if (vfs_mounts[i]->root == root) {
            return i;
        }
    }
    return -1;
}

// Where a walk that reached node goes on from: the root of what is mounted there, or node.
static struct vfs_vnode *cross_mounts_locked(struct vfs_vnode *node)
{
    for (int i = 0; i < vfs_mount_count; i++) {
        if (vfs_mounts[i]->covered == node) {
            return vfs_mounts[i]->root;
        }
    }
    return node;
}

static struct vfs_vnode *made_mount_locked(const struct vfs_vnode *dir, const char *name)
{
    for (int i = 0; i < vfs_mount_count; i++) {
        const struct vfs_mount *m = vfs_mounts[i];
        if (m->made_point && m->covered->parent == dir && strcmp(m->covered->name, name) == 0) {
            return m->root;
        }
    }
    return NULL;
}

/*
 * lookup_child - The file dir knows as name, across a mount, with a reference taken.
 *
 * Answered from the name cache when it can be. Returns NULL and sets *error on failure, -ENOENT
 * when there is no such name.
 */
static struct vfs_vnode *lookup_child(struct vfs_vnode *dir, const char *name, int *error)
{
    int cached = dir->ops && dir->ops->names_cached;

    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    struct vfs_vnode *node = made_mount_locked(dir, name);
    int known = node != NULL;
    if (!known && cached) {
        const struct name_entry *e = name_find_locked(dir, name);
        known = e != NULL;
        node = e && e->node ? cross_mounts_locked(e->node) : NULL;
    }
    if (node) {
        atomic_inc(&node->refcount);
    }
    unsigned long changes = name_changes;
    spin_unlock_irqrestore(&vfs_lock, flags);

    if (known || !dir->ops || !dir->ops->lookup) {
        *error = node ? 0 : -ENOENT;
        return node;
    }

    struct vfs_vnode *found = dir->ops->lookup(dir, name);
    if ((uintptr_t)found >= (uintptr_t)VFS_LOOKUP_ERROR(-VFS_LOOKUP_ERROR_MAX)) {
        *error = (int)(intptr_t)found;
        return NULL;
    }
    if (!found && !cached) {
        *error = -ENOENT;
        return NULL;
    }

    struct name_entry *entry = cached ? name_alloc(name) : NULL;
    struct name_entry *doomed = NULL;
    struct vfs_vnode *duplicate = NULL;
    struct vfs_vnode *covered = NULL;

    flags = spin_lock_irqsave(&vfs_lock);
    node = found;
    if (node && node->name[0] == '\0') {
        strncpy(node->name, name, sizeof(node->name) - 1);
    }
    if (node && !cached && !node->shared && node->refcount.counter == 1) {
        node = vnode_share_locked(node);
        duplicate = node != found ? found : NULL;
    }
    if (entry && changes == name_changes && !dir->removed && !name_find_locked(dir, name)) {
        name_insert_locked(entry, dir, node, &doomed);
        entry = NULL;
    }
    struct vfs_vnode *mounted = node ? cross_mounts_locked(node) : NULL;
    if (mounted != node) {
        atomic_inc(&mounted->refcount);
        covered = node;
        node = mounted;
    }
    spin_unlock_irqrestore(&vfs_lock, flags);

    slab_free(entry);
    vfs_vnode_put(duplicate);
    vfs_vnode_put(covered);
    names_free(doomed);
    *error = node ? 0 : -ENOENT;
    return node;
}

static int vfs_vnode_stat(struct vfs_vnode *node, struct stat *buf)
{
    if (!node || !buf) {
        return -EINVAL;
    }

    memset(buf, 0, sizeof(struct stat));

    if (node->type == VFS_VNODE_TYPE_DIR) {
        buf->st_mode = S_IFDIR | 0755;
    } else if (node->type == VFS_VNODE_TYPE_DEVICE) {
        buf->st_mode = S_IFCHR | 0666;
    } else {
        buf->st_mode = S_IFREG | 0644;
    }

    buf->st_size = (uint64_t)node->file_size;
    buf->st_nlink = 1;
    buf->st_uid = 0;
    buf->st_gid = 0;

    if (node->ops && node->ops->stat) {
        return node->ops->stat(node, buf);
    }

    return 0;
}

void vfs_init(void)
{
    pr_info("vfs: Virtual File System initialized\n");
}

#ifdef CONFIG_TESTS
static atomic_t vfs_live_files = ATOMIC_INIT(0);

unsigned long vfs_test_live_files(void)
{
    return (unsigned long)vfs_live_files.counter;
}

struct vfs_file *vfs_test_file_at(int fd)
{
    struct process *p = process_current();
    if (fd < 0 || fd >= VFS_MAX_FDS || !p) {
        return NULL;
    }

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *f = p->fd_table[fd];
    spin_unlock_irqrestore(&p->fd_lock, fdflags);
    return f;
}
#endif

// A trailing slash asserts the path names a directory.
static int has_trailing_slash(const char *path)
{
    size_t len = strlen(path);
    return len > 1 && path[len - 1] == '/';
}

/*
 * vfs_split_parent - Splits a path into its directory and final component.
 *
 * Rewrites kpath in place -- the separator becomes a terminator -- so *parent
 * and *name point into it. A path with no slash yields parent ".", which the
 * caller resolves against its own cwd.
 */
static void vfs_split_parent(char *kpath, const char **parent, const char **name)
{
    /*
     * "dir/" names the same thing as "dir". Splitting on the last slash before
     * dropping the trailing ones would make the final component empty, and the
     * caller would go looking for a file with no name -- which is why
     * `rm -rf dir/` failed while `rm -rf dir` worked. Root keeps its slash: it
     * is the whole path, not a trailing separator.
     */
    size_t len = strlen(kpath);
    while (len > 1 && kpath[len - 1] == '/') {
        kpath[--len] = '\0';
    }

    char *slash = strrchr(kpath, '/');

    if (!slash) {
        *parent = ".";
        *name = kpath;
    } else if (slash == kpath) {
        *parent = "/";
        *name = slash + 1;
    } else {
        *slash = '\0';
        *parent = kpath;
        *name = slash + 1;
    }
}

/*
 * vfs_resolve_parent - Resolves the directory holding a path's last component.
 *
 * Rewrites kpath in place (see vfs_split_parent) and returns that directory
 * with a reference taken, with *name pointing at the final component inside
 * kpath. Release the directory with vfs_vnode_put().
 */
static struct vfs_vnode *vfs_resolve_parent(char *kpath, const char **name, int *error)
{
    const char *parent_path;
    vfs_split_parent(kpath, &parent_path, name);

    struct process *p = process_current();
    if (!p) {
        *error = -ESRCH;
        return NULL;
    }

    struct vfs_vnode *parent = vfs_resolve_path(parent_path, p->cwd, error);
    if (!parent) {
        return NULL;
    }

    if (parent->type != VFS_VNODE_TYPE_DIR) {
        vfs_vnode_put(parent);
        *error = -ENOTDIR;
        return NULL;
    }

    return parent;
}

/*
 * vfs_file_get - The open file behind a descriptor, with a reference taken.
 *
 * The reference keeps the file, and the vnode it holds, alive for the whole
 * operation even if the descriptor is closed meanwhile. Release it with
 * vfs_file_put(). Returns NULL and sets *error on a bad descriptor.
 */
static struct vfs_file *vfs_file_get(int fd, int *error)
{
    if (fd < 0 || fd >= VFS_MAX_FDS) {
        *error = -EBADF;
        return NULL;
    }

    struct process *p = process_current();
    if (!p) {
        *error = -ESRCH;
        return NULL;
    }

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *f = p->fd_table[fd];
    if (f) {
        atomic_inc(&f->refcount);
    }
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    if (!f) {
        *error = -EBADF;
    }
    return f;
}

/*
 * vfs_file_alloc - Allocates an open-file object holding one reference.
 */
struct vfs_file *vfs_file_alloc(void)
{
    struct vfs_file *f = (struct vfs_file *)slab_alloc(sizeof(struct vfs_file));
    if (!f) {
        return NULL;
    }

    memset(f, 0, sizeof(*f));
    atomic_set(&f->refcount, 1);
    kmutex_init(&f->pos_lock);

#ifdef CONFIG_TESTS
    atomic_inc(&vfs_live_files);
#endif
    return f;
}

void vfs_file_put(struct vfs_file *f)
{
    if (!f) {
        return;
    }

    if (!atomic_dec_and_test(&f->refcount)) {
        return;
    }

    if (f->node) {
        if (f->node->ops && f->node->ops->close) {
            f->node->ops->close(f);
        }
        vfs_vnode_put(f->node);
    }

#ifdef CONFIG_TESTS
    atomic_dec_and_test(&vfs_live_files);
#endif
    slab_free(f);
}

// A loop, not recursion: a chain as deep as nested chdirs made it costs no stack per level.
void vfs_vnode_put(struct vfs_vnode *node)
{
    while (node && atomic_dec_and_test(&node->refcount)) {
        if (node->shared) {
            unsigned long flags = spin_lock_irqsave(&vfs_lock);
            vnode_unshare_locked(node);
            spin_unlock_irqrestore(&vfs_lock, flags);
        }
        struct vfs_vnode *parent = node->parent;

        if (node->ops && node->ops->write_page) {
            pagecache_forget_vnode(node);
        }
        if (node->ops && node->ops->release) {
            node->ops->release(node);
        }
        slab_free(node);

        node = parent;
    }
}

// What path is to be mounted on, with a reference: a directory, or a stand-in for a missing one.
static struct vfs_vnode *mount_point(const char *path, int *made, int *error)
{
    *made = 0;
    if (path[strspn(path, "/")] == '\0') {
        atomic_inc(&vfs_base.refcount);
        return &vfs_base;
    }

    struct vfs_vnode *point = vfs_resolve_path(path, NULL, error);
    if (point && point->type != VFS_VNODE_TYPE_DIR) {
        vfs_vnode_put(point);
        *error = -ENOTDIR;
        return NULL;
    }
    if (point || *error != -ENOENT) {
        return point;
    }

    char kpath[VFS_MAX_PATH_LEN];
    copy_path(kpath, path);
    const char *parent_path, *name;
    vfs_split_parent(kpath, &parent_path, &name);

    struct vfs_vnode *parent = vfs_resolve_path(parent_path, NULL, error);
    if (!parent) {
        return NULL;
    }
    if (parent->type != VFS_VNODE_TYPE_DIR || strlen(name) >= sizeof(point->name)) {
        *error = parent->type != VFS_VNODE_TYPE_DIR ? -ENOTDIR : -ENAMETOOLONG;
        vfs_vnode_put(parent);
        return NULL;
    }
    point = slab_alloc(sizeof(*point));
    if (!point) {
        vfs_vnode_put(parent);
        *error = -ENOMEM;
        return NULL;
    }
    memset(point, 0, sizeof(*point));
    point->type = VFS_VNODE_TYPE_DIR;
    point->ops = &empty_dir_ops;
    point->parent = parent;
    atomic_set(&point->refcount, 1);
    strcpy(point->name, name);
    *made = 1;
    return point;
}

int vfs_mount(const char *path, const struct vfs_fs *fs, void *fs_private, struct vfs_vnode *root)
{
    if (!path || path[0] != '/' || !fs || !root || root->type != VFS_VNODE_TYPE_DIR) {
        return -EINVAL;
    }
    struct vfs_mount *m = slab_alloc(sizeof(*m));
    if (!m) {
        return -ENOMEM;
    }

    kmutex_lock(&vfs_tree_mutex);
    int err = 0;
    int made = 0;
    struct vfs_vnode *point = mount_point(path, &made, &err);
    if (point) {
        *m = (struct vfs_mount){
            .fs = fs, .fs_private = fs_private, .root = root, .covered = point, .made_point = made};

        unsigned long flags = spin_lock_irqsave(&vfs_lock);
        if (mount_index_locked(point) >= 0 || cross_mounts_locked(point) != point) {
            err = -EEXIST;
        } else if (mount_index_locked(root) >= 0) {
            err = -EBUSY;
        } else if (vfs_mount_count >= VFS_MAX_MOUNTS) {
            err = -ENFILE;
        } else {
            err = 0;
            // The root stands in for what it covers, so a walk up from it leaves the mount.
            root->parent = point->parent;
            if (root->parent) {
                atomic_inc(&root->parent->refcount);
            }
            strcpy(root->name, point->name);
            atomic_inc(&root->refcount);
            vfs_mounts[vfs_mount_count++] = m;
        }
        spin_unlock_irqrestore(&vfs_lock, flags);
    }
    kmutex_unlock(&vfs_tree_mutex);

    if (err != 0) {
        vfs_vnode_put(point);
        slab_free(m);
    }
    return err;
}

// Whether node lies in or below dir, dir itself included. Caller holds vfs_lock or the tree mutex.
static int vnode_within(const struct vfs_vnode *node, const struct vfs_vnode *dir)
{
    while (node && node != dir) {
        node = node->parent;
    }
    return node != NULL;
}

int vfs_unmount(const char *path)
{
    if (!path || path[0] != '/') {
        return -ENOENT;
    }

    kmutex_lock(&vfs_tree_mutex);
    int err = 0;
    struct vfs_vnode *root = vfs_resolve_path(path, NULL, &err);
    if (!root) {
        kmutex_unlock(&vfs_tree_mutex);
        return err;
    }

    struct vfs_mount *m = NULL;
    struct vfs_vnode *parent = NULL;
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    int at = mount_index_locked(root);
    if (at < 0) {
        err = -ENOENT;
    }
    for (int i = 0; i < vfs_mount_count && err == 0; i++) {
        if (i != at && vnode_within(vfs_mounts[i]->covered, root)) {
            err = -EBUSY;
        }
    }
    if (err == 0) {
        m = vfs_mounts[at];
        vfs_mount_count--;
        for (int i = at; i < vfs_mount_count; i++) {
            vfs_mounts[i] = vfs_mounts[i + 1];
        }
        parent = root->parent;
        root->parent = NULL;
        root->name[0] = '\0';
    }
    spin_unlock_irqrestore(&vfs_lock, flags);
    kmutex_unlock(&vfs_tree_mutex);

    if (m) {
        names_forget_all();
        if (m->fs->unmounted) {
            m->fs->unmounted(m);
        }
        vfs_vnode_put(parent);
        vfs_vnode_put(m->covered);
        vfs_vnode_put(m->root);
        slab_free(m);
    }
    vfs_vnode_put(root);
    return err;
}

static int vnode_path_locked(const struct vfs_vnode *node, char *buf, size_t size)
{
    if (!node->parent) {
        if (node->name[0] != '\0') {
            buf[0] = '\0';
            return 0;
        }
        if (size < 2) {
            return -EINVAL;
        }
        strcpy(buf, "/");
        return 1;
    }

    size_t at = size - 1;
    buf[at] = '\0';
    for (; node->parent; node = node->parent) {
        size_t len = strlen(node->name);
        if (at < len + 1) {
            return -EINVAL;
        }
        at -= len;
        memcpy(buf + at, node->name, len);
        buf[--at] = '/';
    }
    memmove(buf, buf + at, size - at);
    return (int)(size - 1 - at);
}

int vfs_vnode_path(struct vfs_vnode *node, char *buf, size_t size)
{
    if (!node || !buf || size == 0) {
        return -EINVAL;
    }
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    int len = vnode_path_locked(node, buf, size);
    spin_unlock_irqrestore(&vfs_lock, flags);
    return len;
}

int vfs_get_mount(size_t index, char *path, size_t size, const char **fs_name)
{
    if (!path || size == 0) {
        return -EINVAL;
    }

    int err = -ENOENT;
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    if (index < (size_t)vfs_mount_count) {
        err = 0;
        if (vnode_path_locked(vfs_mounts[index]->root, path, size) < 0) {
            strncpy(path, "?", size);
        }
        *fs_name = vfs_mounts[index]->fs->name;
    }
    spin_unlock_irqrestore(&vfs_lock, flags);
    return err;
}

// One step of a walk, with a reference taken; NULL and *error on failure.
static struct vfs_vnode *walk_step(struct vfs_vnode *dir, const char *name, int *error)
{
    // A filesystem's lookup would read a file's data as directory entries.
    if (dir->type != VFS_VNODE_TYPE_DIR) {
        *error = -ENOTDIR;
        return NULL;
    }
    int up = strcmp(name, "..") == 0;
    if (!up && strcmp(name, ".") != 0) {
        return lookup_child(dir, name, error);
    }

    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    struct vfs_vnode *next = up && dir->parent ? dir->parent : dir;
    atomic_inc(&next->refcount);
    spin_unlock_irqrestore(&vfs_lock, flags);
    return next;
}

/*
 * vfs_resolve_path - Thread-safe path resolution from a given CWD.
 */
struct vfs_vnode *vfs_resolve_path(const char *path, struct vfs_vnode *cwd, int *error)
{
    if (path[0] == '\0') {
        *error = -ENOENT;
        return NULL;
    }

    struct vfs_vnode *curr = cwd;
    if (path[0] == '/' || !cwd) {
        unsigned long flags = spin_lock_irqsave(&vfs_lock);
        curr = cross_mounts_locked(&vfs_base);
        atomic_inc(&curr->refcount);
        spin_unlock_irqrestore(&vfs_lock, flags);
    } else {
        atomic_inc(&curr->refcount);
    }

    char filepath[VFS_MAX_PATH_LEN];
    copy_path(filepath, path);

    char *saveptr = NULL;
    for (char *token = strtok_r(filepath, "/", &saveptr); token;
         token = strtok_r(NULL, "/", &saveptr)) {
        struct vfs_vnode *next = walk_step(curr, token, error);
        vfs_vnode_put(curr);
        if (!next) {
            return NULL;
        }
        curr = next;
    }

    if (has_trailing_slash(path) && curr->type != VFS_VNODE_TYPE_DIR) {
        vfs_vnode_put(curr);
        *error = -ENOTDIR;
        return NULL;
    }

    *error = 0;
    return curr;
}

// Runs a filesystem's create or mkdir. Caller holds the tree mutex.
static int make_name(struct vfs_vnode *parent, const char *name,
                     int (*make)(struct vfs_vnode *parent, const char *name))
{
    // Only "/" splits into a parent and no name.
    if (name[0] == '\0') {
        return -EEXIST;
    }

    int err;
    struct vfs_vnode *there = walk_step(parent, name, &err);
    if (there) {
        vfs_vnode_put(there);
        return -EEXIST;
    }
    if (err != -ENOENT) {
        return err;
    }

    int res = make(parent, name);

    struct name_entry *doomed = NULL;
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    names_forget_locked(parent, NULL, &doomed);
    spin_unlock_irqrestore(&vfs_lock, flags);
    names_free(doomed);
    return res;
}

// Runs a filesystem's unlink or rmdir. Caller holds the tree mutex.
static int remove_name(struct vfs_vnode *parent, const char *name,
                       int (*remove)(struct vfs_vnode *parent, const char *name))
{
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EINVAL;
    }

    int err;
    struct vfs_vnode *victim = lookup_child(parent, name, &err);
    if (!victim) {
        return err;
    }

    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    int is_mount = mount_index_locked(victim) >= 0;
    spin_unlock_irqrestore(&vfs_lock, flags);
    if (is_mount) {
        vfs_vnode_put(victim);
        return -EBUSY;
    }

    int res = remove(parent, name);
    // Even one that failed may have got as far as the disk.
    struct name_entry *doomed = NULL;
    flags = spin_lock_irqsave(&vfs_lock);
    if (res == 0) {
        victim->removed = 1;
    }
    names_forget_locked(NULL, victim, &doomed);
    spin_unlock_irqrestore(&vfs_lock, flags);
    names_free(doomed);
    vfs_vnode_put(victim);
    return res;
}

static int vfs_vnode_truncate(struct vfs_vnode *node, vfs_off_t length);

// Opens path for pid without a descriptor: the caller holds the only reference.
struct vfs_file *vfs_open_file(const char *path, int flags, uint32_t pid, int *err)
{
    int error = 0;
    struct process *p = process_find(pid);
    if (!p) {
        *err = -ESRCH;
        return NULL;
    }

    struct vfs_vnode *node = vfs_resolve_path(path, p->cwd, &error);
    if (!node) {
        // Only a name that is not there is created; any other failure stands.
        if (!(flags & O_CREAT) || error != -ENOENT) {
            *err = error;
            return NULL;
        }
        if (has_trailing_slash(path)) {
            *err = -EISDIR;
            return NULL;
        }

        // Split path into parent + name, resolve parent, call create
        char kpath[VFS_MAX_PATH_LEN];
        copy_path(kpath, path);

        const char *parent_path, *name;
        vfs_split_parent(kpath, &parent_path, &name);

        struct vfs_vnode *parent = vfs_resolve_path(parent_path, p->cwd, &error);
        if (!parent) {
            *err = error;
            return NULL;
        }

        if (parent->type != VFS_VNODE_TYPE_DIR) {
            vfs_vnode_put(parent);
            *err = -ENOTDIR;
            return NULL;
        }

        if (!parent->ops || !parent->ops->create) {
            vfs_vnode_put(parent);
            *err = -ENOTSUP;
            return NULL;
        }

        // EEXIST: another open created it since the lookup, so open that one.
        kmutex_lock(&vfs_tree_mutex);
        int cres = make_name(parent, name, parent->ops->create);
        kmutex_unlock(&vfs_tree_mutex);
        vfs_vnode_put(parent);
        if (cres != 0 && cres != -EEXIST) {
            *err = cres;
            return NULL;
        }

        node = vfs_resolve_path(path, p->cwd, &error);
        if (!node) {
            *err = error;
            return NULL;
        }
    }

    if (node->type == VFS_VNODE_TYPE_DIR && (flags & O_ACCMODE) != O_RDONLY) {
        vfs_vnode_put(node);
        *err = -EISDIR;
        return NULL;
    }
    struct vfs_file *new_file = vfs_file_alloc();
    if (!new_file) {
        vfs_vnode_put(node);
        *err = -ENOMEM;
        return NULL;
    }

    new_file->node = node;
    new_file->flags = flags;
    return new_file;
}

// Gives file the lowest free descriptor; with file NULL, only looks for one.
static int fd_install(struct process *p, struct vfs_file *file, int flags)
{
    int slot = -EMFILE;
    unsigned long irq = spin_lock_irqsave(&p->fd_lock);
    for (int i = 0; i < VFS_MAX_FDS && slot < 0; i++) {
        if (!p->fd_table[i]) {
            slot = i;
        }
    }
    if (slot >= 0 && file) {
        p->fd_table[slot] = file;
        p->fd_flags[slot] = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    }
    spin_unlock_irqrestore(&p->fd_lock, irq);
    return slot;
}

int vfs_open_pid(const char *path, int flags, uint32_t pid)
{
    struct process *p = process_find(pid);
    if (!p) {
        return -ESRCH;
    }
    // An open that is going to fail creates no file and empties none.
    int slot = fd_install(p, NULL, 0);
    if (slot < 0) {
        return slot;
    }

    int error = 0;
    struct vfs_file *file = vfs_open_file(path, flags, pid, &error);
    if (!file) {
        return error;
    }

    if ((flags & O_TRUNC) && file->node->type == VFS_VNODE_TYPE_REGULAR
        && (flags & O_ACCMODE) != O_RDONLY) {
        error = vfs_vnode_truncate(file->node, 0);
        if (error != 0 && error != -ENOTSUP) {
            vfs_file_put(file);
            return error;
        }
    }

    slot = fd_install(p, file, flags);
    if (slot < 0) {
        vfs_file_put(file);
    }
    return slot;
}

int vfs_open(const char *path, int flags)
{
    int pid = process_current_pid();
    if (pid < 0) {
        return pid;
    }
    return vfs_open_pid(path, flags, (uint32_t)pid);
}

int vfs_close(int fd)
{
    if (fd < 0 || fd >= VFS_MAX_FDS) {
        return -EBADF;
    }

    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *f = p->fd_table[fd];

    if (!f) {
        spin_unlock_irqrestore(&p->fd_lock, fdflags);
        return -EBADF;
    }

    p->fd_table[fd] = NULL;
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    vfs_file_put(f);
    return 0;
}

static void pos_lock(struct vfs_file *f)
{
    if (!f->node->ops->stream) {
        kmutex_lock(&f->pos_lock);
    }
}

static void pos_unlock(struct vfs_file *f)
{
    if (!f->node->ops->stream) {
        kmutex_unlock(&f->pos_lock);
    }
}

static vfs_off_t lseek_file(struct vfs_file *f, vfs_off_t offset, int whence)
{
    vfs_off_t new_offset;
    switch (whence) {
        case SEEK_SET:
            new_offset = offset;
            break;
        case SEEK_CUR:
            new_offset = f->offset + offset;
            break;
        case SEEK_END:
            new_offset = f->node->file_size + offset;
            break;
        default:
            return -EINVAL;
    }

    if (new_offset < 0) {
        return -EINVAL;
    }

    if (f->node->type == VFS_VNODE_TYPE_DIR) {
        if (new_offset != 0) {
            return -EINVAL;
        }
        f->dir_pos = (struct vfs_dir_pos){0};
    }

    f->offset = new_offset;
    return new_offset;
}

vfs_off_t vfs_lseek(int fd, vfs_off_t offset, int whence)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }
    pos_lock(f);
    vfs_off_t res = lseek_file(f, offset, whence);
    pos_unlock(f);
    vfs_file_put(f);
    return res;
}

// user says that buffer is user memory.
static int read_at(struct vfs_file *f, void *buffer, size_t count, vfs_off_t *pos, int user)
{
    int mode = f->flags & O_ACCMODE;
    if (mode != O_RDONLY && mode != O_RDWR) {
        return -EBADF;
    }
    if (f->node->type == VFS_VNODE_TYPE_DIR) {
        return -EISDIR;
    }
    const struct vfs_vnode_ops *ops = f->node->ops;
    if (!ops->read) {
        return -EINVAL;
    }
    if (*pos < 0) {
        return -EINVAL;
    }
    if (!user) {
        return ops->read(f, buffer, count, pos);
    }
    return ops->read_user ? ops->read_user(f, buffer, count, pos) : -ENOTSUP;
}

static int read_fd(int fd, void *buffer, size_t count, int user)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }
    pos_lock(f);
    int bytes = read_at(f, buffer, count, &f->offset, user);
    pos_unlock(f);
    vfs_file_put(f);
    return bytes;
}

static int pread_fd(int fd, void *buffer, size_t count, vfs_off_t offset, int user)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }
    int bytes = read_at(f, buffer, count, &offset, user);
    vfs_file_put(f);
    return bytes;
}

int vfs_read(int fd, void *buffer, size_t count)
{
    return read_fd(fd, buffer, count, 0);
}

int vfs_read_user(int fd, void *ubuf, size_t count)
{
    return read_fd(fd, ubuf, count, 1);
}

int vfs_file_pread(struct vfs_file *f, void *buffer, size_t count, vfs_off_t offset)
{
    return read_at(f, buffer, count, &offset, 0);
}

int vfs_pread(int fd, void *buffer, size_t count, vfs_off_t offset)
{
    return pread_fd(fd, buffer, count, offset, 0);
}

int vfs_pread_user(int fd, void *ubuf, size_t count, vfs_off_t offset)
{
    return pread_fd(fd, ubuf, count, offset, 1);
}

static int readdir_file(struct vfs_file *f, void *buffer, size_t count)
{
    /* Entries are written whole; a partial buffer would also underflow the
     * remaining-space arithmetic below. */
    if (count < sizeof(struct dirent)) {
        return -EINVAL;
    }

    if (f->node->type != VFS_VNODE_TYPE_DIR || !f->node->ops->readdir) {
        return -ENOTDIR;
    }

    size_t dirent_size = sizeof(struct dirent);
    size_t max_entries = count / dirent_size;
    struct dirent *dirents = (struct dirent *)buffer;

    uint32_t mount_idx = f->dir_pos.mount_idx;
    uint32_t dot_idx = f->dir_pos.dot_idx;

    // The filesystem's readdir advances this through f->offset.
    vfs_off_t entry_offset = (vfs_off_t)f->dir_pos.fs_offset;
    f->offset = entry_offset;

    int res = 0;

    // 1. Handle "." and ".."
    if (dot_idx < 2) {
        if ((size_t)res < max_entries && dot_idx == 0) {
            strncpy(dirents[res].d_name, ".", 255);
            dirents[res].d_name[255] = '\0';
            dirents[res].d_ino = 1;
            res++;
            dot_idx = 1;
        }

        if ((size_t)res < max_entries && dot_idx == 1) {
            strncpy(dirents[res].d_name, "..", 255);
            dirents[res].d_name[255] = '\0';
            dirents[res].d_ino = 2;
            res++;
            dot_idx = 2;
        }

        if ((size_t)res >= max_entries) {
            goto readdir_done;
        }
    }

    // 2. Handle Filesystem-specific entries
    if (mount_idx == 0) {
        int fs_res = f->node->ops->readdir(f, buffer + res * dirent_size,
                                           (max_entries - (size_t)res) * dirent_size);
        if (fs_res < 0) {
            // dir_pos is only written at readdir_done, so the listing position
            // is already intact; just undo what the filesystem moved.
            f->offset = entry_offset;
            return fs_res;
        }
        res += fs_res;

        if ((size_t)res == max_entries) {
            goto readdir_done;
        }
        mount_idx = 1;
    }

    // 3. Handle VFS Mount points
    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    while ((size_t)res < max_entries && (mount_idx - 1) < (uint32_t)vfs_mount_count) {
        int i = mount_idx - 1;
        const struct vfs_vnode *point = vfs_mounts[i]->covered;
        // The filesystem listed any mount point it has itself.
        if (vfs_mounts[i]->made_point && point->parent == f->node) {
            strncpy(dirents[res].d_name, point->name, 255);
            dirents[res].d_name[255] = '\0';
            dirents[res].d_ino = 9000 + (uint32_t)i;
            res++;
        }
        mount_idx++;
    }
    spin_unlock_irqrestore(&vfs_lock, flags);

readdir_done:
    f->dir_pos.fs_offset = (uint32_t)f->offset;
    f->dir_pos.dot_idx = dot_idx;
    f->dir_pos.mount_idx = mount_idx;

    return res;
}

int vfs_readdir(int fd, void *buffer, size_t count)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }
    pos_lock(f);
    int res = readdir_file(f, buffer, count);
    pos_unlock(f);
    vfs_file_put(f);
    return res;
}

int vfs_write(int fd, const void *buffer, size_t count)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }

    int mode = f->flags & O_ACCMODE;
    if (mode != O_WRONLY && mode != O_RDWR) {
        vfs_file_put(f);
        return -EBADF;
    }
    if (!f->node->ops->write) {
        vfs_file_put(f);
        return -EINVAL;
    }

    pos_lock(f);
    int bytes = f->node->ops->write(f, buffer, count, &f->offset);
    pos_unlock(f);
    vfs_file_put(f);
    return bytes;
}

int vfs_pwrite(int fd, const void *buffer, size_t count, vfs_off_t offset)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }

    if (offset < 0) {
        vfs_file_put(f);
        return -EINVAL;
    }

    int mode = f->flags & O_ACCMODE;
    if (mode != O_WRONLY && mode != O_RDWR) {
        vfs_file_put(f);
        return -EBADF;
    }
    if (!f->node->ops->write) {
        vfs_file_put(f);
        return -EINVAL;
    }

    // With O_APPEND the filesystem writes at the end, whatever the given offset.
    int bytes = f->node->ops->write(f, buffer, count, &offset);
    vfs_file_put(f);
    return bytes;
}

int vfs_stat(const char *path, struct stat *buf)
{
    struct process *proc = process_current();
    if (!proc) {
        return -ESRCH;
    }

    int error = 0;
    struct vfs_vnode *node = vfs_resolve_path(path, proc->cwd, &error);
    if (!node) {
        return error;
    }

    int res = vfs_vnode_stat(node, buf);
    vfs_vnode_put(node);
    return res;
}

int vfs_fstat(int fd, struct stat *buf)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }

    int res = vfs_vnode_stat(f->node, buf);
    vfs_file_put(f);
    return res;
}

static int vfs_vnode_truncate(struct vfs_vnode *node, vfs_off_t length)
{
    if (length < 0) {
        return -EINVAL;
    }
    if (node->type == VFS_VNODE_TYPE_DIR) {
        return -EISDIR;
    }
    if (!node->ops || !node->ops->truncate) {
        return -ENOTSUP;
    }
    return node->ops->truncate(node, length);
}

int vfs_ftruncate(int fd, vfs_off_t length)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }

    int acc = f->flags & O_ACCMODE;
    if (acc != O_WRONLY && acc != O_RDWR) {
        vfs_file_put(f);
        return -EBADF;
    }

    int res = vfs_vnode_truncate(f->node, length);
    vfs_file_put(f);
    return res;
}

int vfs_truncate(const char *path, vfs_off_t length)
{
    struct process *proc = process_current();
    if (!proc) {
        return -ESRCH;
    }

    int error = 0;
    struct vfs_vnode *node = vfs_resolve_path(path, proc->cwd, &error);
    if (!node) {
        return error;
    }

    int res = vfs_vnode_truncate(node, length);
    vfs_vnode_put(node);
    return res;
}

int vfs_dup2(int oldfd, int newfd)
{
    if (oldfd < 0 || oldfd >= VFS_MAX_FDS || newfd < 0 || newfd >= VFS_MAX_FDS) {
        return -EBADF;
    }

    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    struct vfs_file *to_free = NULL;

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_file *old_f = p->fd_table[oldfd];
    if (!old_f) {
        spin_unlock_irqrestore(&p->fd_lock, fdflags);
        return -EBADF;
    }

    if (oldfd == newfd) {
        spin_unlock_irqrestore(&p->fd_lock, fdflags);
        return newfd;
    }

    to_free = p->fd_table[newfd];
    p->fd_table[newfd] = old_f;
    p->fd_flags[newfd] = 0; // POSIX specifies dup2 clears FD_CLOEXEC
    atomic_inc(&old_f->refcount);
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    vfs_file_put(to_free);
    return newfd;
}

int vfs_chdir(const char *kpath)
{
    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    int error = 0;

    struct vfs_vnode *node = vfs_resolve_path(kpath, p->cwd, &error);
    if (!node) {
        return error;
    }

    if (node->type != VFS_VNODE_TYPE_DIR) {
        vfs_vnode_put(node);
        return -ENOTDIR;
    }

    // Released outside the lock: the last reference may sleep in release.
    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_vnode *old = p->cwd;
    p->cwd = node;
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    if (old) {
        vfs_vnode_put(old);
    }

    return 0;
}

int vfs_getcwd(char *buf, size_t size)
{
    if (!buf || size == 0) {
        return -EINVAL;
    }

    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    unsigned long fdflags = spin_lock_irqsave(&p->fd_lock);
    struct vfs_vnode *curr_node = p->cwd;
    if (!curr_node) {
        spin_unlock_irqrestore(&p->fd_lock, fdflags);
        return -ENOENT;
    }
    atomic_inc(&curr_node->refcount);
    spin_unlock_irqrestore(&p->fd_lock, fdflags);

    int len = vfs_vnode_path(curr_node, buf, size);
    vfs_vnode_put(curr_node);
    if (len == 0) {
        return -ENOENT;
    }
    return len < 0 ? len : 0;
}

int vfs_mkdir(const char *path)
{
    if (path[0] == '\0') {
        return -ENOENT;
    }

    char kpath[VFS_MAX_PATH_LEN];
    copy_path(kpath, path);

    const char *name;
    int error = 0;

    struct vfs_vnode *parent = vfs_resolve_parent(kpath, &name, &error);
    if (!parent) {
        return error;
    }

    if (!parent->ops || !parent->ops->mkdir) {
        vfs_vnode_put(parent);
        return -ENOTSUP;
    }

    kmutex_lock(&vfs_tree_mutex);
    int res = make_name(parent, name, parent->ops->mkdir);
    kmutex_unlock(&vfs_tree_mutex);
    vfs_vnode_put(parent);
    return res;
}

int vfs_rmdir(const char *path)
{
    char kpath[VFS_MAX_PATH_LEN];
    copy_path(kpath, path);

    const char *name;
    int error = 0;

    struct vfs_vnode *parent = vfs_resolve_parent(kpath, &name, &error);
    if (!parent) {
        return error;
    }

    if (!parent->ops || !parent->ops->rmdir) {
        vfs_vnode_put(parent);
        return -ENOTSUP;
    }

    kmutex_lock(&vfs_tree_mutex);
    int res = remove_name(parent, name, parent->ops->rmdir);
    kmutex_unlock(&vfs_tree_mutex);
    vfs_vnode_put(parent);
    return res;
}

int vfs_unlink(const char *path)
{
    /*
     * A trailing slash asserts the target is a directory, and unlink never
     * removes one. Checked before the path is normalised, because stripping
     * the slash first would turn `unlink("file/")` into a successful delete of
     * a file the caller did not name.
     */
    if (has_trailing_slash(path)) {
        return -ENOTDIR;
    }

    char kpath[VFS_MAX_PATH_LEN];
    copy_path(kpath, path);

    const char *name;
    int error = 0;

    struct vfs_vnode *parent = vfs_resolve_parent(kpath, &name, &error);
    if (!parent) {
        return error;
    }

    if (!parent->ops || !parent->ops->unlink) {
        vfs_vnode_put(parent);
        return -ENOTSUP;
    }

    kmutex_lock(&vfs_tree_mutex);
    int res = remove_name(parent, name, parent->ops->unlink);
    kmutex_unlock(&vfs_tree_mutex);
    vfs_vnode_put(parent);
    return res;
}

// Puts the vnode that was renamed where it now is, and forgets the names that changed.
static void vnode_renamed(struct vfs_vnode *node, struct vfs_vnode *replaced,
                          struct vfs_vnode *new_parent, const char *name)
{
    struct name_entry *doomed = NULL;
    unsigned long flags = spin_lock_irqsave(&vfs_lock);

    vnode_unshare_locked(node);
    struct vfs_vnode *old_parent = node->parent;
    atomic_inc(&new_parent->refcount);
    node->parent = new_parent;
    // A replaced file's entry is taken over, and its spelling of the name with it.
    strncpy(node->name, replaced ? replaced->name : name, sizeof(node->name) - 1);
    names_forget_locked(new_parent, node, &doomed);
    if (replaced) {
        replaced->removed = 1;
        names_forget_locked(NULL, replaced, &doomed);
    }

    spin_unlock_irqrestore(&vfs_lock, flags);
    names_free(doomed);
    vfs_vnode_put(old_parent);
}

// Renames within one filesystem. Caller holds the tree mutex and references to both parents.
static int rename_in(struct vfs_vnode *old_parent, const char *name_old,
                     struct vfs_vnode *new_parent, const char *name_new, int wants_dir)
{
    if (old_parent->type != VFS_VNODE_TYPE_DIR || new_parent->type != VFS_VNODE_TYPE_DIR) {
        return -ENOTDIR;
    }
    // A filesystem reads only its own directories' internal_info.
    if (new_parent->ops != old_parent->ops) {
        return -EXDEV;
    }
    if (strcmp(name_old, ".") == 0 || strcmp(name_old, "..") == 0 || strcmp(name_new, ".") == 0
        || strcmp(name_new, "..") == 0 || name_old[0] == '\0' || name_new[0] == '\0') {
        return -EINVAL;
    }

    int err;
    struct vfs_vnode *node = lookup_child(old_parent, name_old, &err);
    if (!node) {
        return err;
    }
    struct vfs_vnode *target = lookup_child(new_parent, name_new, &err);
    if (!target && err != -ENOENT) {
        vfs_vnode_put(node);
        return err;
    }

    unsigned long flags = spin_lock_irqsave(&vfs_lock);
    int is_mount = mount_index_locked(node) >= 0 || (target && mount_index_locked(target) >= 0);
    spin_unlock_irqrestore(&vfs_lock, flags);

    int res;
    if (is_mount) {
        res = -EBUSY;
    } else if (node->type != VFS_VNODE_TYPE_DIR && wants_dir) {
        res = -ENOTDIR;
    } else if (node->type == VFS_VNODE_TYPE_DIR && vnode_within(new_parent, node)) {
        res = -EINVAL;
    } else if (!old_parent->ops->rename) {
        res = -ENOTSUP;
    } else {
        char stored[VFS_NAME_SIZE];
        strncpy(stored, name_new, sizeof(stored) - 1);
        stored[sizeof(stored) - 1] = '\0';
        res = old_parent->ops->rename(old_parent, name_old, new_parent, name_new, stored);
        if (res == 0) {
            vnode_renamed(node, target != node ? target : NULL, new_parent, stored);
        } else {
            // Even one that failed may have got as far as the disk.
            struct name_entry *doomed = NULL;
            flags = spin_lock_irqsave(&vfs_lock);
            names_forget_locked(new_parent, node, &doomed);
            names_forget_locked(NULL, target, &doomed);
            spin_unlock_irqrestore(&vfs_lock, flags);
            names_free(doomed);
        }
    }

    vfs_vnode_put(target);
    vfs_vnode_put(node);
    return res;
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    if (oldpath[0] == '\0' || newpath[0] == '\0') {
        return -ENOENT;
    }

    char kold[VFS_MAX_PATH_LEN];
    copy_path(kold, oldpath);

    char knew[VFS_MAX_PATH_LEN];
    copy_path(knew, newpath);

    struct process *p = process_current();
    if (!p) {
        return -ESRCH;
    }

    const char *parent_old, *name_old, *parent_new, *name_new;
    vfs_split_parent(kold, &parent_old, &name_old);
    vfs_split_parent(knew, &parent_new, &name_new);

    kmutex_lock(&vfs_tree_mutex);
    int res = 0;
    struct vfs_vnode *old_parent = vfs_resolve_path(parent_old, p->cwd, &res);
    struct vfs_vnode *new_parent = old_parent ? vfs_resolve_path(parent_new, p->cwd, &res) : NULL;
    if (new_parent) {
        res = rename_in(old_parent, name_old, new_parent, name_new, has_trailing_slash(newpath));
    }
    kmutex_unlock(&vfs_tree_mutex);

    vfs_vnode_put(new_parent);
    vfs_vnode_put(old_parent);
    return res;
}

int vfs_fsync(int fd)
{
    int err;
    struct vfs_file *f = vfs_file_get(fd, &err);
    if (!f) {
        return err;
    }

    if (!f->node) {
        vfs_file_put(f);
        return -EBADF;
    }

    int result = pagecache_writeback(f->node);
    if (result >= 0 && f->node->ops && f->node->ops->fsync) {
        result = f->node->ops->fsync(f->node);
    }

    vfs_file_put(f);
    return result >= 0 ? 0 : result;
}
