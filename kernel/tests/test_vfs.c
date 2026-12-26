/*
 * test_vfs.c - Boot-phase tests for the virtual filesystem layer.
 */

#include <stddef.h>
#include <stdint.h>

#include "test.h"

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "driver/block.h"
#include "fs/fat32.h"
#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "mm/slab.h"
#include "sched/sched.h"

// Scratch paths live at the root of the mounted image.
#define SCRATCH_FILE "/tvfs.tmp"
#define SCRATCH_DIR  "/tvfsdir"
#define RENAMED_FILE "/tvfs2.tmp"

/*
 * Readdir buffers are placed so guard bytes sit immediately either side,
 * making any write outside the declared length visible.
 */
#define RD_ARENA_SIZE 2048
#define RD_SPLIT      1024
#define RD_GUARD_BYTE 0x5A

static uint8_t rd_arena[RD_ARENA_SIZE];

static void *readdir_arena(size_t count)
{
    memset(rd_arena, RD_GUARD_BYTE, sizeof(rd_arena));
    return rd_arena + RD_SPLIT - count;
}

static int readdir_arena_intact(size_t count)
{
    size_t declared_start = RD_SPLIT - count;

    for (size_t i = 0; i < sizeof(rd_arena); i++) {
        if (i >= declared_start && i < RD_SPLIT) {
            continue;
        }
        if (rd_arena[i] != RD_GUARD_BYTE) {
            return 0;
        }
    }
    return 1;
}

#define DEEP_CHAIN 3000

static int deep_released;
static struct vfs_vnode *deep_leaf;
static volatile int deep_done;

static void count_release(struct vfs_vnode *node)
{
    (void)node;
    deep_released++;
}

static struct vfs_vnode_ops deep_ops = {.release = count_release};

// On a task's own kernel stack, which is what a process exiting with a deep cwd uses.
static void release_deep_chain(void)
{
    vfs_vnode_put(deep_leaf);
    deep_done = 1;
}

// A filesystem of one directory whose lookups each make a vnode, and which only knows "file".
static int mfs_unmounted;
static struct vfs_vnode mfs_root;

static int mfs_read(struct vfs_file *file, void *buffer, size_t size, vfs_off_t *offset)
{
    (void)file;
    if (*offset != 0 || size < 3) {
        return 0;
    }
    memcpy(buffer, "mfs", 3);
    *offset = 3;
    return 3;
}

static struct vfs_vnode_ops mfs_file_ops = {.read = mfs_read};

static struct vfs_vnode *mfs_lookup(struct vfs_vnode *dir, const char *name)
{
    if (strcmp(name, "broken") == 0) {
        return VFS_LOOKUP_ERROR(-EIO);
    }
    struct vfs_vnode *node = strcmp(name, "file") == 0 ? slab_alloc(sizeof(*node)) : NULL;
    if (node) {
        memset(node, 0, sizeof(*node));
        node->ops = &mfs_file_ops;
        node->parent = dir;
        atomic_inc(&dir->refcount);
        atomic_set(&node->refcount, 1);
    }
    return node;
}

static int mfs_readdir(struct vfs_file *file, void *buffer, size_t count)
{
    (void)file;
    (void)buffer;
    (void)count;
    return 0;
}

static void mfs_unmount(struct vfs_mount *m)
{
    mfs_unmounted += m->fs_private == &mfs_unmounted;
}

static struct vfs_vnode_ops mfs_dir_ops = {.lookup = mfs_lookup, .readdir = mfs_readdir};
static const struct vfs_fs mfs = {.name = "mfs", .unmounted = mfs_unmount};
static struct vfs_vnode mfs_root = {
    .type = VFS_VNODE_TYPE_DIR, .ops = &mfs_dir_ops, .refcount = ATOMIC_INIT(1)};

static int make_file(const char *path, const char *text)
{
    int fd = vfs_open(path, O_RDWR | O_CREAT | O_TRUNC);
    if (fd < 0) {
        return fd;
    }
    int n = vfs_write(fd, text, strlen(text));
    vfs_close(fd);
    return n;
}

// What path reads as, up to a small limit; "" when it does not open.
static const char *read_file(const char *path)
{
    static char text[32];
    memset(text, 0, sizeof(text));
    int fd = vfs_open(path, O_RDONLY);
    if (fd >= 0) {
        vfs_read(fd, text, sizeof(text) - 1);
        vfs_close(fd);
    }
    return text;
}

static int times_listed(const char *path, const char *name)
{
    static struct dirent batch[4];
    int found = 0, n;
    int fd = vfs_open(path, O_RDONLY);
    while (fd >= 0 && (n = vfs_readdir(fd, batch, sizeof(batch))) > 0) {
        for (int i = 0; i < n; i++) {
            found += strcmp(batch[i].d_name, name) == 0;
        }
    }
    vfs_close(fd);
    return found;
}

static struct vfs_vnode *resolve(const char *path)
{
    int err;
    return vfs_resolve_path(path, NULL, &err);
}

// Whether both paths lead to one vnode.
static int same_vnode(const char *a, const char *b)
{
    struct vfs_vnode *na = resolve(a), *nb = resolve(b);
    int same = na && na == nb;
    vfs_vnode_put(na);
    vfs_vnode_put(nb);
    return same;
}

static const char *cwd(void)
{
    static char path[128];
    return vfs_getcwd(path, sizeof(path)) == 0 ? path : "";
}

static void test_vnode_identity(void)
{
    struct stat st;
    vfs_mkdir("/tident");
    vfs_mkdir("/tident/sub");
    TEST_ASSERT_EQ("identity: file made", make_file("/tident/Mixed Case.txt", "one"), 3);

    TEST_ASSERT("identity: one file, one vnode",
                same_vnode("/tident/Mixed Case.txt", "/tident/Mixed Case.txt"));
    TEST_ASSERT("identity: by any path to it",
                same_vnode("/tident/sub/../mixed case.TXT", "/tident/Mixed Case.txt"));
    TEST_ASSERT("identity: a directory too", same_vnode("/tident/sub", "/tident/sub/."));
    TEST_ASSERT("identity: not another file", !same_vnode("/tident", "/tident/sub"));
    TEST_ASSERT("identity: nor when the cache is empty between them", ({
                    struct vfs_vnode *a = resolve("/tident/sub");
                    vfs_test_drop_names();
                    struct vfs_vnode *b = resolve("/tident/sub");
                    int same = a && a == b;
                    vfs_vnode_put(a);
                    vfs_vnode_put(b);
                    same;
                }));
    TEST_ASSERT("identity: a vnode a filesystem makes per lookup",
                same_vnode("/proc/0/status", "/proc/0/status"));

    // The name is the directory's spelling, whatever was typed.
    vfs_chdir("/TIDENT/SUB");
    TEST_ASSERT("identity: getcwd spells the name as it is stored",
                strcmp(cwd(), "/tident/sub") == 0);

    // a second lookup does not walk the directory, whether or not the name was there
    vfs_test_drop_names();
    vfs_stat("/tident/Mixed Case.txt", &st);
    vfs_stat("/tident/none", &st);
    unsigned long walks = fat32_test_dir_walks();
    int hit = vfs_stat("/tident/Mixed Case.txt", &st);
    int miss = vfs_stat("/tident/none", &st);
    TEST_ASSERT_EQ("names: a second lookup walks no directory", fat32_test_dir_walks(), walks);
    TEST_ASSERT_EQ("names: and finds the file", hit, 0);
    TEST_ASSERT_EQ("names: and still misses the other", miss, -ENOENT);

    // every change to a directory is seen by the next lookup in it
    TEST_ASSERT_EQ("names: create a name known missing", make_file("/tident/none", "two"), 3);
    TEST_ASSERT("names: it is there", strcmp(read_file("/tident/none"), "two") == 0);
    vfs_stat("/tident/NONE", &st);
    TEST_ASSERT_EQ("names: unlink it", vfs_unlink("/tident/none"), 0);
    TEST_ASSERT_EQ("names: gone", vfs_stat("/tident/none", &st), -ENOENT);
    TEST_ASSERT_EQ("names: gone under its other spelling", vfs_stat("/tident/NONE", &st), -ENOENT);
    vfs_stat("/tident/dir", &st);
    TEST_ASSERT_EQ("names: mkdir a name known missing", vfs_mkdir("/tident/dir"), 0);
    TEST_ASSERT_EQ("names: it is there", vfs_stat("/tident/dir", &st), 0);
    vfs_stat("/tident/dir/inner", &st);
    TEST_ASSERT_EQ("names: rmdir it", vfs_rmdir("/tident/dir"), 0);
    TEST_ASSERT_EQ("names: gone", vfs_stat("/tident/dir", &st), -ENOENT);

    // more names than the cache holds
    char path[48];
    int right = 0;
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 300; i++) {
            snprintf(path, sizeof(path), "/tident/absent%d", i);
            right += vfs_stat(path, &st) == -ENOENT;
        }
    }
    TEST_ASSERT_EQ("names: a full cache still answers right", right, 600);
    TEST_ASSERT_EQ("names: and still finds what is there", vfs_stat("/tident/sub", &st), 0);

    // an open file and a working directory follow a rename
    int fd = vfs_open("/tident/Mixed Case.txt", O_RDWR);
    TEST_ASSERT_EQ("rename: file", vfs_rename("/tident/Mixed Case.txt", "/tident/sub/moved.txt"),
                   0);
    TEST_ASSERT_EQ("rename: old name gone", vfs_stat("/tident/Mixed Case.txt", &st), -ENOENT);
    TEST_ASSERT("rename: an open file keeps its vnode", ({
                    struct vfs_vnode *n = resolve("/tident/sub/moved.txt");
                    int same = n && n == vfs_test_file_at(fd)->node;
                    vfs_vnode_put(n);
                    same;
                }));
    vfs_lseek(fd, 0, SEEK_END);
    vfs_write(fd, "+more", 5);
    vfs_test_drop_names();
    TEST_ASSERT_EQ("rename: a write through it", vfs_stat("/tident/sub/moved.txt", &st), 0);
    TEST_ASSERT_EQ("rename: reaches the entry under the new name", st.st_size, 8);
    TEST_ASSERT_EQ("rename: the directory it is in", vfs_rename("/tident/sub", "/tident/was"), 0);
    TEST_ASSERT("rename: getcwd follows", strcmp(cwd(), "/tident/was") == 0);
    TEST_ASSERT_EQ("rename: to upper case", vfs_rename("/tident/was", "/tident/UP"), 0);
    TEST_ASSERT_EQ("rename: is listed in upper", times_listed("/tident", "UP"), 1);
    TEST_ASSERT("rename: getcwd agrees", strcmp(cwd(), "/tident/UP") == 0);
    TEST_ASSERT_EQ("rename: and back", vfs_rename("/tident/up", "/tident/was"), 0);
    TEST_ASSERT("rename: a relative path still works",
                strcmp(read_file("moved.txt"), "one+more") == 0);

    // replacing a file leaves the old one to whoever has it open
    make_file("/tident/new", "new");
    TEST_ASSERT_EQ("replace: rename over an open file",
                   vfs_rename("/tident/new", "/tident/was/moved.txt"), 0);
    char text[16] = {0};
    TEST_ASSERT_EQ("replace: the old file still reads", vfs_pread(fd, text, 15, 0), 8);
    TEST_ASSERT("replace: as itself", strcmp(text, "one+more") == 0);
    TEST_ASSERT_EQ("replace: and can be cut", vfs_ftruncate(fd, 2), 0);
    TEST_ASSERT("replace: the name leads to the new one",
                strcmp(read_file("/tident/was/moved.txt"), "new") == 0);
    vfs_close(fd);
    TEST_ASSERT("replace: which outlives the old one's close",
                strcmp(read_file("/tident/was/moved.txt"), "new") == 0);

    // a removed directory takes no new files, though something still has it open
    vfs_unlink("/tident/was/moved.txt");
    TEST_ASSERT_EQ("removed: rmdir the working directory", vfs_rmdir("/tident/was"), 0);
    TEST_ASSERT_EQ("removed: no file is created in it", vfs_open("x", O_RDWR | O_CREAT), -ENOENT);
    TEST_ASSERT_EQ("removed: nor directory", vfs_mkdir("d"), -ENOENT);
    vfs_chdir("/");

    TEST_ASSERT_EQ("dot names cannot be removed", vfs_rmdir("/tident/."), -EINVAL);
    TEST_ASSERT_EQ("identity: clean up", vfs_rmdir("/tident"), 0);
}

static void test_mounts(void)
{
    struct stat st;
    char path[64];
    const char *type = "";
    int fds = 0;

    vfs_mkdir("/tmnt");
    vfs_mkdir("/tmnt/at");
    make_file("/tmnt/at/file", "covered");

    mfs_unmounted = 0;
    TEST_ASSERT_EQ("mount: on a file is refused", vfs_mount("/tmnt/at/file", &mfs, NULL, &mfs_root),
                   -ENOTDIR);
    TEST_ASSERT_EQ("mount: below a missing directory is refused",
                   vfs_mount("/tmnt/no/at", &mfs, NULL, &mfs_root), -ENOENT);
    TEST_ASSERT_EQ("mount: below a subdirectory",
                   vfs_mount("/tmnt/at", &mfs, &mfs_unmounted, &mfs_root), 0);
    TEST_ASSERT_EQ("mount: twice on one place", vfs_mount("/tmnt/at", &mfs, NULL, &mfs_root),
                   -EEXIST);
    TEST_ASSERT_EQ("mount: one root in two places", vfs_mount("/tmnt", &mfs, NULL, &mfs_root),
                   -EBUSY);

    TEST_ASSERT("mount: reached by an absolute path",
                strcmp(read_file("/tmnt/at/file"), "mfs") == 0);
    vfs_chdir("/tmnt");
    TEST_ASSERT("mount: reached by a relative one", strcmp(read_file("at/file"), "mfs") == 0);
    TEST_ASSERT("mount: and by the filesystem's other spelling",
                strcmp(read_file("/TMNT/AT/file"), "mfs") == 0);
    vfs_test_drop_names();
    TEST_ASSERT("mount: with nothing cached", strcmp(read_file("at/file"), "mfs") == 0);
    vfs_chdir("at");
    TEST_ASSERT("mount: getcwd inside it", strcmp(cwd(), "/tmnt/at") == 0);
    TEST_ASSERT("mount: .. leaves it", same_vnode("/tmnt/at/..", "/tmnt"));
    TEST_ASSERT("mount: its lookups share a vnode", same_vnode("/tmnt/at/file", "/tmnt/at/file"));
    TEST_ASSERT_EQ("mount: a lookup's error is not a missing file",
                   vfs_open("/tmnt/at/broken", O_RDWR | O_CREAT), -EIO);
    vfs_chdir("/");

    TEST_ASSERT_EQ("mount: its directory is listed once", times_listed("/tmnt", "at"), 1);
    TEST_ASSERT_EQ("mount: rmdir of a mount point", vfs_rmdir("/tmnt/at"), -EBUSY);
    TEST_ASSERT_EQ("mount: rename of a mount point", vfs_rename("/tmnt/at", "/tmnt/b"), -EBUSY);
    vfs_mkdir("/tmnt/dir");
    TEST_ASSERT_EQ("mount: rename onto one", vfs_rename("/tmnt/dir", "/tmnt/at"), -EBUSY);
    TEST_ASSERT_EQ("mount: rename of what it is in", vfs_rename("/tmnt", "/tmnt2"), 0);
    TEST_ASSERT("mount: moves it", strcmp(read_file("/tmnt2/at/file"), "mfs") == 0);
    int listed = 0;
    for (size_t i = 0; vfs_get_mount(i, path, sizeof(path), &type) == 0; i++) {
        listed += strcmp(path, "/tmnt2/at") == 0 && strcmp(type, "mfs") == 0;
    }
    TEST_ASSERT_EQ("mount: and the list of mounts says so", listed, 1);

    fds = vfs_open("/tmnt2/at/file", O_RDONLY);
    TEST_ASSERT_EQ("unmount: not from inside it", vfs_unmount("/tmnt2/at/file"), -ENOENT);
    TEST_ASSERT_EQ("unmount", vfs_unmount("/tmnt2/at"), 0);
    TEST_ASSERT_EQ("unmount: the filesystem is told once", mfs_unmounted, 1);
    TEST_ASSERT_EQ("unmount: an open file still reads", vfs_read(fds, path, 3), 3);
    vfs_close(fds);
    TEST_ASSERT_EQ("unmount: every reference is returned", mfs_root.refcount.counter, 1);
    TEST_ASSERT("unmount: what was covered is back",
                strcmp(read_file("/tmnt2/at/file"), "covered") == 0);

    // a name the filesystem does not have can be a mount point too
    TEST_ASSERT_EQ("made point: mount", vfs_mount("/tmnt2/made", &mfs, NULL, &mfs_root), 0);
    TEST_ASSERT("made point: reached", strcmp(read_file("/tmnt2/made/file"), "mfs") == 0);
    TEST_ASSERT_EQ("made point: listed", times_listed("/tmnt2", "made"), 1);
    TEST_ASSERT_EQ("made point: mkdir finds it there", vfs_mkdir("/tmnt2/made"), -EEXIST);
    TEST_ASSERT_EQ("made point: rmdir", vfs_rmdir("/tmnt2/made"), -EBUSY);
    TEST_ASSERT_EQ("made point: the root cannot go first", vfs_unmount("/"), -EBUSY);
    TEST_ASSERT_EQ("made point: unmount", vfs_unmount("/tmnt2/made"), 0);
    TEST_ASSERT_EQ("made point: gone", vfs_stat("/tmnt2/made", &st), -ENOENT);

    vfs_unlink("/tmnt2/at/file");
    vfs_rmdir("/tmnt2/at");
    vfs_rmdir("/tmnt2/dir");
    TEST_ASSERT_EQ("mount: clean up", vfs_rmdir("/tmnt2"), 0);
}

// A filesystem in which "late" is made by someone else while the first lookup of it runs.
static int late_lookups;
static int late_made;

static struct vfs_vnode *late_lookup(struct vfs_vnode *dir, const char *name)
{
    if (strcmp(name, "late") != 0) {
        return NULL;
    }
    if (late_made) {
        return mfs_lookup(dir, "file");
    }
    if (late_lookups++ == 0) {
        vfs_mkdir("/tlate/late");
    }
    return NULL;
}

static int late_mkdir(struct vfs_vnode *parent, const char *name)
{
    (void)parent;
    (void)name;
    late_made = 1;
    return 0;
}

static struct vfs_vnode_ops late_ops = {
    .lookup = late_lookup, .mkdir = late_mkdir, .readdir = mfs_readdir, .names_cached = 1};
static struct vfs_vnode late_root = {
    .type = VFS_VNODE_TYPE_DIR, .ops = &late_ops, .refcount = ATOMIC_INIT(1)};

static volatile int racers_stop;
static volatile int racers_running;

static void look_up_until_stopped(void *arg)
{
    (void)arg;
    while (!racers_stop) {
        vfs_vnode_put(resolve("/trace_dir/name"));
        vfs_vnode_put(resolve("/trace_dir/other"));
        sched_schedule();
    }
    __atomic_fetch_sub(&racers_running, 1, __ATOMIC_RELEASE);
}

// A lookup that ran while a name changed must not leave its answer behind.
static void test_lookup_races(void)
{
    struct stat st;
    late_lookups = late_made = 0;
    TEST_ASSERT_EQ("races: mount", vfs_mount("/tlate", &mfs, NULL, &late_root), 0);
    TEST_ASSERT_EQ("races: a lookup overtaken by a mkdir", vfs_stat("/tlate/late", &st), -ENOENT);
    TEST_ASSERT_EQ("races: is not remembered", vfs_stat("/tlate/late", &st), 0);
    TEST_ASSERT_EQ("races: unmount", vfs_unmount("/tlate"), 0);

    int wrong = 0;
    vfs_mkdir("/trace_dir");
    racers_stop = 0;
    racers_running = 2;
    struct task *racers[2];
    for (int i = 0; i < 2; i++) {
        racers[i] = sched_create_kernel_task(look_up_until_stopped, NULL, SCHED_ANY_CPU);
        if (racers[i]) {
            sched_enqueue(sched_task_get(racers[i]));
        }
    }

    for (int i = 0; i < 40; i++) {
        make_file("/trace_dir/name", "x");
        wrong += vfs_stat("/trace_dir/name", &st) != 0;
        vfs_rename("/trace_dir/name", "/trace_dir/other");
        wrong += vfs_stat("/trace_dir/name", &st) != -ENOENT;
        wrong += vfs_stat("/trace_dir/other", &st) != 0;
        vfs_unlink("/trace_dir/other");
        wrong += vfs_stat("/trace_dir/other", &st) != -ENOENT;
    }
    racers_stop = 1;
    WAIT_UNTIL(racers_running == 0);
    // Gone for good, or their memory is freed in the middle of the leak test that follows.
    for (int i = 0; i < 2; i++) {
        WAIT_UNTIL(!racers[i] || !sched_test_task_linked(racers[i]));
        sched_task_put(racers[i]);
    }
    TEST_ASSERT_EQ("races: every change is seen at once", wrong, 0);
    TEST_ASSERT_EQ("races: the lookups ended", racers_running, 0);
    TEST_ASSERT_EQ("races: clean up", vfs_rmdir("/trace_dir"), 0);
}

// Slab use with nothing cached: neither names nor the device pages a directory was read from.
static unsigned long slab_used_uncached(void)
{
    vfs_test_drop_names();
    pagecache_drop_device(block_device_lookup("sd0"));
    return slab_get_used();
}

// Every vnode and name a change to the tree makes is given back.
// Paths whose last component is empty never reach a filesystem as a name.
static void test_empty_names(void)
{
    struct stat st;
    int before = times_listed("/", "");
    TEST_ASSERT_EQ("empty: mkdir /", vfs_mkdir("/"), -EEXIST);
    TEST_ASSERT_EQ("empty: mkdir //", vfs_mkdir("//"), -EEXIST);
    TEST_ASSERT_EQ("empty: mkdir nothing", vfs_mkdir(""), -ENOENT);
    TEST_ASSERT_EQ("empty: open nothing", vfs_open("", O_RDONLY), -ENOENT);
    TEST_ASSERT_EQ("empty: create nothing", vfs_open("", O_RDWR | O_CREAT), -ENOENT);
    TEST_ASSERT_EQ("empty: stat nothing", vfs_stat("", &st), -ENOENT);
    TEST_ASSERT_EQ("empty: chdir nothing", vfs_chdir(""), -ENOENT);
    vfs_mkdir("/tempty");
    TEST_ASSERT_EQ("empty: rename to nothing", vfs_rename("/tempty", ""), -ENOENT);
    TEST_ASSERT_EQ("empty: rename to /", vfs_rename("/tempty", "/"), -EINVAL);
    TEST_ASSERT_EQ("empty: doubled slashes still work", vfs_mkdir("//tempty//in"), 0);
    TEST_ASSERT_EQ("empty: clean up inside", vfs_rmdir("/tempty/in"), 0);
    TEST_ASSERT_EQ("empty: clean up", vfs_rmdir("/tempty"), 0);
    TEST_ASSERT_EQ("empty: no nameless entry was made", vfs_stat("/_~1", &st), -ENOENT);
    TEST_ASSERT_EQ("empty: none is listed", times_listed("/", ""), before);
}

static void test_vnode_leaks(void)
{
    unsigned long before = slab_used_uncached();
    for (int i = 0; i < 3; i++) {
        vfs_mkdir("/tleak");
        make_file("/tleak/a", "x");
        vfs_rename("/tleak/a", "/tleak/b");
        read_file("/proc/0/status");
        vfs_mount("/tleak/m", &mfs, NULL, &mfs_root);
        read_file("/tleak/m/file");
        vfs_unmount("/tleak/m");
        vfs_unlink("/tleak/b");
        vfs_rmdir("/tleak");
    }
    TEST_ASSERT_EQ("nothing the tree held is left", slab_used_uncached(), before);
}

void test_vfs(void)
{
    TEST_SUITE_BEGIN("VFS");

    // path resolution
    {
        int err = 0;
        struct vfs_vnode *root = vfs_resolve_path("/", NULL, &err);
        TEST_ASSERT("resolve root", root != NULL);
        TEST_ASSERT_EQ("root is a directory", root->type, VFS_VNODE_TYPE_DIR);
        vfs_vnode_put(root);

        err = 0;
        struct vfs_vnode *missing = vfs_resolve_path("/definitely_not_here", NULL, &err);
        TEST_ASSERT("resolve missing returns NULL", missing == NULL);
        TEST_ASSERT("resolve missing sets error", err != 0);
    }

    // opening a file that does not exist must fail rather than create one
    {
        int fd = vfs_open("/definitely_not_here", O_RDONLY);
        TEST_ASSERT("open missing fails", fd < 0);
    }

    /*
     * Create, write, read back, and remove a scratch file. This exercises the
     * whole FAT32 write path (directory entry creation, cluster allocation,
     * write-through) through the VFS interface.
     */
    {
        static const char payload[] = "perspicua vfs scratch payload";
        const size_t len = sizeof(payload) - 1;

        int fd = vfs_open(SCRATCH_FILE, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create scratch file", fd >= 0);

        int written = vfs_write(fd, payload, len);
        TEST_ASSERT_EQ("write returns full length", written, (int)len);

        vfs_off_t pos = vfs_lseek(fd, 0, SEEK_SET);
        TEST_ASSERT_EQ("lseek to start", (int)pos, 0);

        static char readbuf[64];
        memset(readbuf, 0, sizeof(readbuf));
        int got = vfs_read(fd, readbuf, len);
        TEST_ASSERT_EQ("read returns full length", got, (int)len);
        TEST_ASSERT("read matches written", memcmp(readbuf, payload, len) == 0);

        vfs_off_t end = vfs_lseek(fd, 0, SEEK_END);
        TEST_ASSERT_EQ("lseek to end reports size", (int)end, (int)len);

        TEST_ASSERT_EQ("close scratch file", vfs_close(fd), 0);
    }

    // the file must be visible to stat with the size just written
    {
        struct stat st;
        memset(&st, 0, sizeof(st));
        TEST_ASSERT_EQ("stat scratch file", vfs_stat(SCRATCH_FILE, &st), 0);
        TEST_ASSERT_EQ("stat reports size", (int)st.st_size, 29);
    }

    // an open with no descriptor left leaves the file as it was, and makes none
    {
        int fds[VFS_MAX_FDS];
        int n = 0;
        while (n < VFS_MAX_FDS && (fds[n] = vfs_open(SCRATCH_FILE, O_RDONLY)) >= 0) {
            n++;
        }
        int refused = vfs_open(SCRATCH_FILE, O_WRONLY | O_TRUNC);
        int no_new = vfs_open("/tnofd.tmp", O_WRONLY | O_CREAT);
        while (n > 0) {
            vfs_close(fds[--n]);
        }
        struct stat st = {0};
        TEST_ASSERT_EQ("no descriptor: open fails", refused, -EMFILE);
        TEST_ASSERT_EQ("no descriptor: and does not truncate",
                       vfs_stat(SCRATCH_FILE, &st) == 0 ? (int)st.st_size : -1, 29);
        TEST_ASSERT_EQ("no descriptor: nor create", no_new, -EMFILE);
        TEST_ASSERT_EQ("no descriptor: no file was made", vfs_stat("/tnofd.tmp", &st), -ENOENT);
    }

    // reopening must see the persisted contents, not a fresh file
    {
        int fd = vfs_open(SCRATCH_FILE, O_RDONLY);
        TEST_ASSERT("reopen scratch file", fd >= 0);

        static char buf[64];
        memset(buf, 0, sizeof(buf));
        int got = vfs_read(fd, buf, sizeof(buf) - 1);
        TEST_ASSERT_EQ("reopen read length", got, 29);
        TEST_ASSERT("reopen contents persisted", strncmp(buf, "perspicua vfs", 13) == 0);
        vfs_close(fd);
    }

    // rename then unlink
    {
        TEST_ASSERT_EQ("rename scratch file", vfs_rename(SCRATCH_FILE, RENAMED_FILE), 0);

        struct stat st;
        TEST_ASSERT("old name is gone", vfs_stat(SCRATCH_FILE, &st) != 0);
        TEST_ASSERT_EQ("new name exists", vfs_stat(RENAMED_FILE, &st), 0);

        TEST_ASSERT_EQ("unlink renamed file", vfs_unlink(RENAMED_FILE), 0);
        TEST_ASSERT("unlinked file is gone", vfs_stat(RENAMED_FILE, &st) != 0);
    }

    // directory create and remove
    {
        TEST_ASSERT_EQ("mkdir", vfs_mkdir(SCRATCH_DIR), 0);

        struct stat st;
        TEST_ASSERT_EQ("stat new directory", vfs_stat(SCRATCH_DIR, &st), 0);

        int err = 0;
        struct vfs_vnode *dir = vfs_resolve_path(SCRATCH_DIR, NULL, &err);
        TEST_ASSERT("resolve new directory", dir != NULL);
        TEST_ASSERT_EQ("new directory is a dir", dir->type, VFS_VNODE_TYPE_DIR);
        vfs_vnode_put(dir);

        TEST_ASSERT_EQ("rmdir", vfs_rmdir(SCRATCH_DIR), 0);
        TEST_ASSERT("removed directory is gone", vfs_stat(SCRATCH_DIR, &st) != 0);
    }

    // readdir must consult max_entries before writing an entry, so a buffer
    // too small for one dirent receives nothing rather than a 260-byte write
    {
        const size_t dirent_size = sizeof(struct dirent);

        int fd = vfs_open("/", O_RDONLY);
        TEST_ASSERT("open root directory", fd >= 0);

        void *buf = readdir_arena(1);
        TEST_ASSERT("readdir with a 1-byte buffer fails", vfs_readdir(fd, buf, 1) < 0);
        TEST_ASSERT("1-byte buffer not overrun", readdir_arena_intact(1));

        buf = readdir_arena(dirent_size - 1);
        TEST_ASSERT("readdir below one entry fails", vfs_readdir(fd, buf, dirent_size - 1) < 0);
        TEST_ASSERT("partial-entry buffer not overrun", readdir_arena_intact(dirent_size - 1));

        vfs_close(fd);
    }

    // a buffer sized for exactly one entry must yield exactly one entry
    {
        const size_t dirent_size = sizeof(struct dirent);

        int fd = vfs_open("/", O_RDONLY);
        TEST_ASSERT("reopen root directory", fd >= 0);

        void *buf = readdir_arena(dirent_size);
        int res = vfs_readdir(fd, buf, dirent_size);
        TEST_ASSERT_EQ("single-entry buffer returns one entry", res, 1);
        TEST_ASSERT("single-entry buffer not overrun", readdir_arena_intact(dirent_size));

        struct dirent *got = (struct dirent *)buf;
        TEST_ASSERT("first entry is \".\"", strcmp(got->d_name, ".") == 0);

        vfs_close(fd);
    }

    /*
     * The I/O paths hold a reference for the duration of the call, so a close
     * arriving mid-read leaves them holding the last one. Dropping that last
     * reference must run the driver close and free the object.
     */
    {
        unsigned long before = vfs_test_live_files();

        int fd = vfs_open(SCRATCH_FILE, O_RDWR | O_CREAT);
        TEST_ASSERT("open for refcount test", fd >= 0);

        struct vfs_file *f = vfs_test_file_at(fd);
        TEST_ASSERT("descriptor has a file", f != NULL);
        TEST_ASSERT_EQ("open allocated one file", vfs_test_live_files(), before + 1);

        // stand in for an I/O call in flight
        atomic_inc(&f->refcount);

        // the close is no longer the last reference, so it must not free
        TEST_ASSERT_EQ("close with io in flight", vfs_close(fd), 0);
        TEST_ASSERT_EQ("file survives while io holds it", vfs_test_live_files(), before + 1);

        // the in-flight release is now the last one out
        vfs_file_put(f);
        TEST_ASSERT_EQ("last reference releases the file", vfs_test_live_files(), before);

        vfs_unlink(SCRATCH_FILE);
    }

    // an ordinary open/close pair must balance
    {
        unsigned long before = vfs_test_live_files();

        int fd = vfs_open(SCRATCH_FILE, O_RDWR | O_CREAT);
        TEST_ASSERT("open for balance test", fd >= 0);
        TEST_ASSERT_EQ("close balances open", vfs_close(fd), 0);
        TEST_ASSERT_EQ("no file leaked", vfs_test_live_files(), before);

        vfs_unlink(SCRATCH_FILE);
    }

    // bad descriptors must be rejected, not indexed blindly
    {
        static char buf[8];
        TEST_ASSERT("read on bad fd fails", vfs_read(-1, buf, sizeof(buf)) < 0);
        TEST_ASSERT("read on unopened fd fails", vfs_read(VFS_MAX_FDS - 1, buf, sizeof(buf)) < 0);
        TEST_ASSERT("close on bad fd fails", vfs_close(-1) < 0);
        TEST_ASSERT("close on out-of-range fd fails", vfs_close(VFS_MAX_FDS + 100) < 0);
    }

    /*
     * "dir/" and "dir" name the same directory. The path is split on its last
     * slash to find the parent, so a trailing one used to leave an empty final
     * component and every caller went looking for a nameless file -- rmdir and
     * rename included.
     */
    {
        const char *d = "/tslash";

        TEST_ASSERT_EQ("mkdir for slash test", vfs_mkdir(d), 0);
        TEST_ASSERT_EQ("rmdir with trailing slash", vfs_rmdir("/tslash/"), 0);
        TEST_ASSERT("directory is gone", vfs_mkdir(d) == 0);

        TEST_ASSERT_EQ("mkdir with trailing slash", vfs_mkdir("/tslash2/"), 0);
        TEST_ASSERT_EQ("created without the slash", vfs_rmdir("/tslash2"), 0);
        TEST_ASSERT_EQ("cleanup slash test", vfs_rmdir(d), 0);
    }

    /*
     * A trailing slash asserts the target is a directory, so it must not
     * delete a file -- stripping it blindly would make unlink("f/") remove f.
     */
    {
        const char *f = "/tslashf.txt";

        int fd = vfs_open(f, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create file for slash test", fd >= 0);
        vfs_close(fd);

        TEST_ASSERT_EQ("unlink file with trailing slash fails", vfs_unlink("/tslashf.txt/"),
                       -ENOTDIR);
        int survivor = vfs_open(f, O_RDONLY);
        TEST_ASSERT("file survived", survivor >= 0);
        if (survivor >= 0) {
            vfs_close(survivor);
        }
        TEST_ASSERT_EQ("cleanup slash file", vfs_unlink(f), 0);
    }

    /*
     * A directory's listing position used to live in the high bits of the byte
     * offset, so any lseek on a directory fd silently rewrote it. It has its
     * own field now, and lseek does the one thing that is defined: rewind.
     */
    {
        int fd = vfs_open("/", O_RDONLY);
        TEST_ASSERT("open root for seek test", fd >= 0);

        struct dirent first[2];
        int n = vfs_readdir(fd, first, sizeof(first));
        TEST_ASSERT("first readdir returned entries", n > 0);

        TEST_ASSERT_EQ("seek to a non-zero directory position fails", vfs_lseek(fd, 64, SEEK_SET),
                       -EINVAL);

        TEST_ASSERT_EQ("rewind a directory", vfs_lseek(fd, 0, SEEK_SET), 0);

        struct dirent again[2];
        int m = vfs_readdir(fd, again, sizeof(again));
        TEST_ASSERT_EQ("rewound readdir returns the same count", m, n);
        TEST_ASSERT("rewound readdir restarts the listing",
                    strcmp(again[0].d_name, first[0].d_name) == 0);

        vfs_close(fd);
    }

    // Two descriptors on one file agree on its size, so the second writer does not shrink it.
    {
        const char *f = "/tcoh.tmp";
        vfs_unlink(f);

        int fd1 = vfs_open(f, O_WRONLY | O_CREAT);
        int fd2 = vfs_open(f, O_WRONLY);
        int wrote1 = -1, wrote2 = -1;
        struct stat st;
        int statted = -1;

        if (fd1 >= 0 && fd2 >= 0) {
            wrote1 = vfs_write(fd1, "aaaa", 4);
            wrote2 = vfs_write(fd2, "bb", 2);
            statted = vfs_stat(f, &st);
        }

        if (fd1 >= 0) {
            vfs_close(fd1);
        }
        if (fd2 >= 0) {
            vfs_close(fd2);
        }

        TEST_ASSERT("two descriptors opened", fd1 >= 0 && fd2 >= 0);
        TEST_ASSERT_EQ("first descriptor wrote", wrote1, 4);
        TEST_ASSERT_EQ("second descriptor wrote", wrote2, 2);
        TEST_ASSERT_EQ("stat succeeded", statted, 0);
        TEST_ASSERT_EQ("a shorter second write does not shrink the file", st.st_size, 4);

        vfs_unlink(f);
    }

    // The same divergence on the offset side.
    {
        const char *f = "/tcoha.tmp";
        vfs_unlink(f);

        int fd1 = vfs_open(f, O_WRONLY | O_CREAT | O_APPEND);
        int fd2 = vfs_open(f, O_WRONLY | O_APPEND);
        char buf[8];
        int got = -1;
        struct stat st;
        int statted = -1;

        if (fd1 >= 0 && fd2 >= 0) {
            vfs_write(fd1, "aaaa", 4);
            vfs_write(fd2, "bb", 2);
            statted = vfs_stat(f, &st);

            vfs_close(fd1);
            vfs_close(fd2);
            fd1 = fd2 = -1;

            int rfd = vfs_open(f, O_RDONLY);
            if (rfd >= 0) {
                memset(buf, 0, sizeof(buf));
                got = vfs_read(rfd, buf, sizeof(buf));
                vfs_close(rfd);
            }
        }

        if (fd1 >= 0) {
            vfs_close(fd1);
        }
        if (fd2 >= 0) {
            vfs_close(fd2);
        }

        TEST_ASSERT_EQ("append stat succeeded", statted, 0);
        TEST_ASSERT_EQ("appends from both descriptors accumulate", st.st_size, 6);
        TEST_ASSERT_EQ("read back the whole file", got, 6);
        TEST_ASSERT("second append went after the first", memcmp(buf, "aaaabb", 6) == 0);

        vfs_unlink(f);
    }

    // A trailing slash asserts a directory, and a path cannot run through a file
    {
        const char *f = "/tslash.tmp";
        struct stat st;

        TEST_ASSERT_EQ("create never makes a file from dir/",
                       vfs_open("/tslnew/", O_RDWR | O_CREAT), -EISDIR);
        TEST_ASSERT("nothing was created", vfs_stat("/tslnew", &st) != 0);

        int fd = vfs_open(f, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create slash probe file", fd >= 0);
        if (fd >= 0) {
            vfs_write(fd, "data", 4);
            vfs_close(fd);
        }

        TEST_ASSERT_EQ("a file named with a slash is not a directory",
                       vfs_stat("/tslash.tmp/", &st), -ENOTDIR);
        TEST_ASSERT_EQ("a path cannot continue through a file",
                       vfs_open("/tslash.tmp/inner", O_RDWR | O_CREAT), -ENOTDIR);
        TEST_ASSERT_EQ("rename refuses a file into dir/", vfs_rename(f, "/tslother/"), -ENOTDIR);

        TEST_ASSERT_EQ("stat after the refusals", vfs_stat(f, &st), 0);
        TEST_ASSERT_EQ("the file was not written through", st.st_size, 4);

        vfs_unlink(f);
    }

    // a rename stays inside one filesystem: procfs's internal_info is a pid, not a cluster
    {
        const char *f = "/txdev.tmp";
        int fd = vfs_open(f, O_RDWR | O_CREAT | O_TRUNC);
        TEST_ASSERT("create cross-device probe", fd >= 0);
        if (fd >= 0) {
            vfs_write(fd, "keep", 4);
            vfs_close(fd);
        }

        TEST_ASSERT_EQ("rename into a procfs directory is refused",
                       vfs_rename(f, "/proc/0/txdev.tmp"), -EXDEV);
        TEST_ASSERT_EQ("rename into the procfs root is refused", vfs_rename(f, "/proc/txdev.tmp"),
                       -EXDEV);

        struct stat st;
        TEST_ASSERT("the source survives the refusals", vfs_stat(f, &st) == 0 && st.st_size == 4);
        vfs_unlink(f);
    }

    // a create that finds the name already there refuses rather than adding a second entry
    {
        const char *name = "tdup_long_name.tmp";
        int err = 0;
        struct vfs_vnode *root = vfs_resolve_path("/", NULL, &err);
        TEST_ASSERT("resolve root for the duplicate create", root != NULL);
        if (root) {
            TEST_ASSERT_EQ("first create", root->ops->create(root, name), 0);
            TEST_ASSERT_EQ("second create of the same name", root->ops->create(root, name),
                           -EEXIST);
            vfs_vnode_put(root);
        }

        int entries = 0;
        int fd = vfs_open("/", O_RDONLY);
        static struct dirent batch[8];
        int n;
        while (fd >= 0 && (n = vfs_readdir(fd, batch, sizeof(batch))) > 0) {
            for (int i = 0; i < n; i++) {
                entries += strcmp(batch[i].d_name, name) == 0;
            }
        }
        if (fd >= 0) {
            vfs_close(fd);
        }
        TEST_ASSERT_EQ("the name has one directory entry", entries, 1);

        int ofd = vfs_open("/tdup_long_name.tmp", O_RDWR | O_CREAT);
        TEST_ASSERT("O_CREAT on the existing name opens it", ofd >= 0);
        if (ofd >= 0) {
            vfs_close(ofd);
        }
        while (vfs_unlink("/tdup_long_name.tmp") == 0) {}
    }

    // SEEK_END sees what another descriptor appended, and whence is checked
    {
        const char *f = "/tseek.tmp";
        int fd1 = vfs_open(f, O_RDWR | O_CREAT | O_TRUNC);
        int fd2 = vfs_open(f, O_RDWR);
        TEST_ASSERT("open seek probes", fd1 >= 0 && fd2 >= 0);

        if (fd1 >= 0 && fd2 >= 0) {
            vfs_write(fd1, "abcdef", 6);
            TEST_ASSERT_EQ("SEEK_END through the other descriptor",
                           (int)vfs_lseek(fd2, 0, SEEK_END), 6);
            TEST_ASSERT_EQ("an unknown whence", (int)vfs_lseek(fd2, 0, 99), -EINVAL);
        }
        if (fd1 >= 0) {
            vfs_close(fd1);
        }
        if (fd2 >= 0) {
            vfs_close(fd2);
        }
        vfs_unlink(f);
    }

    // The access mode an fd was opened with is checked as EBADF
    {
        const char *f = "/tmode.tmp";
        char c = 0;

        int wfd = vfs_open(f, O_WRONLY | O_CREAT | O_TRUNC);
        int rfd = vfs_open(f, O_RDONLY);
        TEST_ASSERT("open mode probes", wfd >= 0 && rfd >= 0);

        if (wfd >= 0) {
            TEST_ASSERT_EQ("read on a write-only fd", vfs_read(wfd, &c, 1), -EBADF);
            vfs_close(wfd);
        }
        if (rfd >= 0) {
            TEST_ASSERT_EQ("write on a read-only fd", vfs_write(rfd, "x", 1), -EBADF);
            vfs_close(rfd);
        }
        vfs_unlink(f);
    }

    // releasing the last reference to a deep chain walks it without a stack frame per level
    {
        struct vfs_vnode *leaf = NULL;
        int built = 0;
        for (int i = 0; i < DEEP_CHAIN; i++) {
            struct vfs_vnode *n = slab_alloc(sizeof(struct vfs_vnode));
            if (!n) {
                break;
            }
            memset(n, 0, sizeof(*n));
            n->ops = &deep_ops;
            n->parent = leaf;
            atomic_set(&n->refcount, 1);
            leaf = n;
            built++;
        }
        deep_released = 0;
        deep_done = 0;
        deep_leaf = leaf;
        sched_create_task(release_deep_chain);
        WAIT_UNTIL(deep_done);
        TEST_ASSERT_EQ("a deep chain is released whole", deep_released, built);
        TEST_ASSERT_EQ("setup: the chain was built", built, DEEP_CHAIN);
    }

    test_vnode_identity();
    test_mounts();
    test_lookup_races();
    test_empty_names();
    test_vnode_leaks();

    TEST_SUITE_END("VFS");
}
