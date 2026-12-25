/*
 * cp.c - Copies files, into a directory under their own names when the destination is one.
 */

#include <stddef.h>

#include "syscall.h"
#include "string.h"
#include "stdio.h"
#include "uapi/stat.h"

#define PATH_LEN 512

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "cp: cannot open '%s'\n", src);
        return 1;
    }

    // Opening dst truncates it, so a src that is a directory or dst itself is caught before that.
    struct stat st;
    if (fstat(in, &st) < 0) {
        fprintf(stderr, "cp: cannot stat '%s'\n", src);
        close(in);
        return 1;
    }
    if (S_ISDIR(st.st_mode)) {
        fprintf(stderr, "cp: '%s' is a directory\n", src);
        close(in);
        return 1;
    }
    // Inode 0 says that the filesystem numbers none.
    struct stat to;
    if (stat(dst, &to) == 0 && to.st_ino != 0 && to.st_ino == st.st_ino) {
        fprintf(stderr, "cp: '%s' and '%s' are the same file\n", src, dst);
        close(in);
        return 1;
    }

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC);
    if (out < 0) {
        fprintf(stderr, "cp: cannot create '%s'\n", dst);
        close(in);
        return 1;
    }

    static char buf[64 * 1024];
    int n, rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        int off = 0;
        while (off < n) {
            int w = write(out, buf + off, n - off);
            if (w <= 0) {
                fprintf(stderr, "cp: write error on '%s'\n", dst);
                rc = 1;
                goto done;
            }
            off += w;
        }
    }
    if (n < 0) {
        fprintf(stderr, "cp: read error on '%s'\n", src);
        rc = 1;
    }
done:
    close(in);
    close(out);
    return rc;
}

static int copy_to(const char *src, const char *dst, int into_dir)
{
    if (!into_dir) {
        return copy_file(src, dst);
    }

    char target[PATH_LEN];
    size_t n = strlen(dst);
    const char *sep = (n > 0 && dst[n - 1] == '/') ? "" : "/";
    int len = snprintf(target, sizeof(target), "%s%s%s", dst, sep, basename_of(src));
    if (len < 0 || len >= (int)sizeof(target)) {
        fprintf(stderr, "cp: path too long: '%s'\n", dst);
        return 1;
    }
    return copy_file(src, target);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: cp SRC... DST\n");
        return 1;
    }

    const char *dst = argv[argc - 1];
    int into_dir = is_dir(dst);
    if (argc > 3 && !into_dir) {
        fprintf(stderr, "cp: '%s' is not a directory\n", dst);
        return 1;
    }

    int rc = 0;
    for (int i = 1; i < argc - 1; i++) {
        rc |= copy_to(argv[i], dst, into_dir);
    }
    return rc;
}
