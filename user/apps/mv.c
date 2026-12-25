/*
 * mv.c - Renames files, into a directory under their own names when the destination is one.
 */

#include "syscall.h"
#include "string.h"
#include "stdio.h"
#include "uapi/stat.h"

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

static int move_to(const char *src, const char *dst, int into_dir)
{
    // A truncated target would be a name nobody asked for.
    char target[512];
    if (into_dir) {
        size_t n = strlen(dst);
        const char *sep = (n > 0 && dst[n - 1] == '/') ? "" : "/";
        int len = snprintf(target, sizeof(target), "%s%s%s", dst, sep, basename_of(src));
        if (len < 0 || len >= (int)sizeof(target)) {
            fprintf(stderr, "mv: path too long: '%s'\n", dst);
            return 1;
        }
        dst = target;
    }

    if (rename(src, dst) < 0) {
        fprintf(stderr, "mv: cannot move '%s' to '%s'\n", src, dst);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: mv SRC... DST\n");
        return 1;
    }

    const char *dst = argv[argc - 1];
    int into_dir = is_dir(dst);
    if (argc > 3 && !into_dir) {
        fprintf(stderr, "mv: '%s' is not a directory\n", dst);
        return 1;
    }

    int rc = 0;
    for (int i = 1; i < argc - 1; i++) {
        rc |= move_to(argv[i], dst, into_dir);
    }
    return rc;
}
