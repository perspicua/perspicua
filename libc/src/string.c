/*
 * string.c - Implementation of string and memory manipulation utilities.
 */

#include "string.h"

#include <stddef.h>
#include <stdint.h>

#include "errno.h"
#include "stdio.h"
#include "stdlib.h"

#ifdef __KERNEL__
    #include "core/lock.h"
// Global synchronization for thread-unsafe string tokenization.
static spinlock_t strtok_lock = SPINLOCK_INIT;
#endif

size_t strlen(const char *str)
{
    size_t size = 0;
    while (str && *str != '\0') {
        str++;
        size++;
    }
    return size;
}

size_t strnlen(const char *str, size_t size)
{
    if (!str) {
        return 0;
    }

    size_t sz = 0;
    while (sz < size && str[sz] != '\0') {
        sz++;
    }
    return sz;
}

char *strcpy(char *dest, const char *src)
{
    char *start = dest;
    while ((*dest = *src) != '\0') {
        dest++;
        src++;
    }
    return start;
}

char *strncpy(char *dest, const char *src, size_t count)
{
    char *start = dest;
    size_t len = 0;
    while (len < count && (*dest = *src) != '\0') {
        dest++;
        src++;
        len++;
    }
    while (len < count) {
        *dest++ = '\0';
        len++;
    }
    return start;
}

char *strcat(char *dest, const char *src)
{
    char *start = dest;
    while (*dest != '\0') {
        dest++;
    }
    while ((*dest = *src) != '\0') {
        dest++;
        src++;
    }
    return start;
}

char *strncat(char *dest, const char *src, size_t count)
{
    char *start = dest;
    size_t len = 0;
    while (*dest != '\0') {
        dest++;
    }
    while (len < count && (*dest = *src) != '\0') {
        dest++;
        src++;
        len++;
    }
    *dest = '\0';
    return start;
}

int strcmp(const char *lhs, const char *rhs)
{
    while (*lhs && (*lhs == *rhs)) {
        lhs++;
        rhs++;
    }
    return *(unsigned char *)lhs - *(unsigned char *)rhs;
}

int strncmp(const char *lhs, const char *rhs, size_t count)
{
    if (count == 0) {
        return 0;
    }
    size_t len = 0;
    while (len < count - 1 && *lhs && (*lhs == *rhs)) {
        lhs++;
        rhs++;
        len++;
    }
    return *(unsigned char *)lhs - *(unsigned char *)rhs;
}

char *strchr(const char *str, int c)
{
    while (str) {
        if (*str == (char)c) {
            return (char *)str;
        }
        if (*str == '\0') {
            break;
        }
        str++;
    }
    return NULL;
}

char *strrchr(const char *str, int c)
{
    char *last = NULL;
    while (str) {
        if (*str == (char)c) {
            last = (char *)str;
        }
        if (*str == '\0') {
            break;
        }
        str++;
    }
    return last;
}

char *strstr(const char *haystack, const char *needle)
{
    size_t needle_len = strlen(needle);
    if (needle_len == 0) {
        return (char *)haystack;
    }
    while (*haystack != '\0') {
        if (*haystack == *needle) {
            size_t i;
            for (i = 1; i < needle_len; i++) {
                if (haystack[i] != needle[i]) {
                    break;
                }
            }
            if (i == needle_len) {
                return (char *)haystack;
            }
        }
        haystack++;
    }
    return NULL;
}

size_t strspn(const char *s, const char *accept)
{
    size_t count = 0;
    while (s && *s && strchr(accept, *s++)) {
        count++;
    }
    return count;
}

size_t strcspn(const char *s, const char *reject)
{
    size_t count = 0;
    while (s && *s && !strchr(reject, *s++)) {
        count++;
    }
    return count;
}

char *strtok_r(char *str, const char *delim, char **saveptr)
{
    if (!str) {
        str = *saveptr;
    }

    if (!str || *str == '\0') {
        *saveptr = NULL;
        return NULL;
    }

    str += strspn(str, delim);
    if (*str == '\0') {
        *saveptr = NULL;
        return NULL;
    }

    char *end = str + strcspn(str, delim);
    if (*end == '\0') {
        *saveptr = NULL;
    } else {
        *end = '\0';
        *saveptr = end + 1;
    }

    return str;
}

char *strtok(char *str, const char *delim)
{
    static char *last_token;
#ifdef __KERNEL__
    unsigned long flags = spin_lock_irqsave(&strtok_lock);
    char *result = strtok_r(str, delim, &last_token);
    spin_unlock_irqrestore(&strtok_lock, flags);
    return result;
#else
    return strtok_r(str, delim, &last_token);
#endif
}

int memcmp(const void *ptr1, const void *ptr2, size_t num)
{
    const unsigned char *p1 = (const unsigned char *)ptr1;
    const unsigned char *p2 = (const unsigned char *)ptr2;
    for (size_t i = 0; i < num; i++) {
        if (p1[i] != p2[i]) {
            return p1[i] - p2[i];
        }
    }
    return 0;
}

typedef uint64_t __attribute__((may_alias, aligned(1))) word_t;

// Moves 64 bytes. All are loaded before any is stored, so the two may overlap.
static inline void move_block(word_t *to, const word_t *from)
{
    uint64_t a = from[0], b = from[1], c = from[2], d = from[3];
    uint64_t e = from[4], f = from[5], g = from[6], h = from[7];
    to[0] = a;
    to[1] = b;
    to[2] = c;
    to[3] = d;
    to[4] = e;
    to[5] = f;
    to[6] = g;
    to[7] = h;
}

void *memset(void *dest, int val, size_t num)
{
    unsigned char *d8 = (unsigned char *)dest;
    unsigned char v8 = (unsigned char)val;

    while (num && ((uintptr_t)d8 & 7)) {
        *d8++ = v8;
        num--;
    }

    uint64_t v64 = (uint64_t)v8 | ((uint64_t)v8 << 8) | ((uint64_t)v8 << 16) | ((uint64_t)v8 << 24)
                   | ((uint64_t)v8 << 32) | ((uint64_t)v8 << 40) | ((uint64_t)v8 << 48)
                   | ((uint64_t)v8 << 56);
    word_t *d64 = (word_t *)d8;
    for (; num >= 64; num -= 64, d64 += 8) {
        d64[0] = v64;
        d64[1] = v64;
        d64[2] = v64;
        d64[3] = v64;
        d64[4] = v64;
        d64[5] = v64;
        d64[6] = v64;
        d64[7] = v64;
    }
    while (num >= 8) {
        *d64++ = v64;
        num -= 8;
    }

    d8 = (unsigned char *)d64;
    while (num--) {
        *d8++ = v8;
    }

    return dest;
}

void *memcpy(void *dest, const void *src, size_t count)
{
    unsigned char *d8 = (unsigned char *)dest;
    const unsigned char *s8 = (const unsigned char *)src;

    word_t *d64 = (word_t *)d8;
    const word_t *s64 = (const word_t *)s8;

    for (; count >= 64; count -= 64, d64 += 8, s64 += 8) {
        move_block(d64, s64);
    }
    while (count >= 8) {
        *d64++ = *s64++;
        count -= 8;
    }

    d8 = (unsigned char *)d64;
    s8 = (const unsigned char *)s64;
    while (count--) {
        *d8++ = *s8++;
    }

    return dest;
}

void *memmove(void *dest, const void *src, size_t count)
{
    unsigned char *d8 = (unsigned char *)dest;
    const unsigned char *s8 = (const unsigned char *)src;

    if (d8 < s8) {
        word_t *d64 = (word_t *)d8;
        const word_t *s64 = (const word_t *)s8;
        for (; count >= 64; count -= 64, d64 += 8, s64 += 8) {
            move_block(d64, s64);
        }
        while (count >= 8) {
            *d64++ = *s64++;
            count -= 8;
        }
        d8 = (unsigned char *)d64;
        s8 = (const unsigned char *)s64;
        while (count--) {
            *d8++ = *s8++;
        }
    } else if (d8 > s8) {
        d8 += count;
        s8 += count;
        word_t *d64 = (word_t *)d8;
        const word_t *s64 = (const word_t *)s8;
        for (; count >= 64; count -= 64) {
            d64 -= 8;
            s64 -= 8;
            move_block(d64, s64);
        }
        while (count >= 8) {
            *--d64 = *--s64;
            count -= 8;
        }
        d8 = (unsigned char *)d64;
        s8 = (const unsigned char *)s64;
        while (count--) {
            *--d8 = *--s8;
        }
    }
    return dest;
}

char *strdup(const char *str)
{
    if (str == NULL) {
        return NULL;
    }

    size_t len = strlen(str) + 1;
    char *dup = malloc(len);

    if (dup == NULL) {
        return NULL;
    }

    return memcpy(dup, str, len);
}

char *strndup(const char *str, size_t size)
{
    if (str == NULL) {
        return NULL;
    }

    size_t len = strnlen(str, size);

    char *dup = malloc(len + 1);
    if (dup == NULL) {
        return NULL;
    }

    dup[len] = '\0';
    return memcpy(dup, str, len);
}

static const char *const error_table[] = {
    [0] = "Success",
    [EPERM] = "Operation not permitted",
    [ENOENT] = "No such file or directory",
    [ESRCH] = "No such process",
    [EINTR] = "Interrupted system call",
    [EIO] = "I/O error",
    [ENXIO] = "No such device or address",
    [E2BIG] = "Argument list too long",
    [ENOEXEC] = "Exec format error",
    [EBADF] = "Bad file descriptor",
    [ECHILD] = "No child processes",
    [EAGAIN] = "Resource temporarily unavailable",
    [ENOMEM] = "Out of memory",
    [EACCES] = "Permission denied",
    [EFAULT] = "Bad address",
    [EBUSY] = "Device or resource busy",
    [EEXIST] = "File exists",
    [EXDEV] = "Cross-device link",
    [ENODEV] = "No such device",
    [ENOTDIR] = "Not a directory",
    [EISDIR] = "Is a directory",
    [EINVAL] = "Invalid argument",
    [ENFILE] = "Too many open files in system",
    [EMFILE] = "Too many open files",
    [ENOTTY] = "Inappropriate ioctl for device",
    [EFBIG] = "File too large",
    [ENOSPC] = "No space left on device",
    [ESPIPE] = "Illegal seek",
    [EROFS] = "Read-only file system",
    [EPIPE] = "Broken pipe",
    [ERANGE] = "Result too large",
    [EDEADLK] = "Resource deadlock avoided",
    [ENAMETOOLONG] = "File name too long",
    [ENOSYS] = "Function not implemented",
    [ENOTEMPTY] = "Directory not empty",
    [ELOOP] = "Too many levels of symbolic links",
    [ENOTSUP] = "Operation not supported",
    [ETIMEDOUT] = "Connection timed out",
    [ECONNREFUSED] = "Connection refused",
};

#define ERROR_TABLE_SIZE (sizeof(error_table) / sizeof(error_table[0]))

char *strerror(int errnum)
{
    // Shared, so strerror is not reentrant; a kernel caller would race on it across cores.
    static char unknown_buf[32];

    if (errnum >= 0 && (size_t)errnum < ERROR_TABLE_SIZE && error_table[errnum] != NULL) {
        return (char *)error_table[errnum];
    }

    snprintf(unknown_buf, sizeof(unknown_buf), "Unknown error %d", errnum);
    return unknown_buf;
}
