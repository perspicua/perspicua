/*
 * klog.h - The kernel log: a ring of clock-stamped records that printk writes.
 *
 * A position is a count of bytes ever written, and it names the same record for as long as that
 * record survives. Neither the ring nor a record holds a pointer, so a ring reads the same
 * wherever its memory is mapped, by this boot or the next.
 */

#ifndef PERSPICUA_CORE_KLOG_H
#define PERSPICUA_CORE_KLOG_H

#include <stddef.h>
#include <stdint.h>

// A power of two, so that positions wrap onto it evenly.
#define KLOG_RING_SIZE 65536

// Longer payloads are cut to this.
#define KLOG_PAYLOAD_MAX 256

// Room for any record klog_format renders.
#define KLOG_LINE_MAX 320

// Stored in the ring, so a number is never reused; 0 is never written.
enum klog_type {
    KLOG_TEXT = 1,      // a printk message, unterminated
    KLOG_SYSCALL_ENTER, // core/syscall_trace.h has both payloads
    KLOG_SYSCALL_EXIT,
};

// How much a message matters, for the pr_ macros. A plain printk is always logged and shown.
enum klog_level {
    KLOG_ERR,
    KLOG_WARN,
    KLOG_INFO,
    KLOG_DEBUG,
};

// What every record starts with; length payload bytes follow, then padding to 8 bytes.
struct klog_record {
    uint64_t ticks; // generic timer count
    uint16_t cpu;
    uint16_t type;
    uint32_t length;
};

_Static_assert(sizeof(struct klog_record) == 16, "the record header is a stored format");

// Zeroed is empty. The records between tail, the oldest, and head are whole.
struct klog_ring {
    uint64_t tail;
    uint64_t head;
    uint8_t data[KLOG_RING_SIZE];
};

// On one ring, with the caller keeping everyone else off it. The klog_ calls below say the rest.
uint64_t klog_ring_write(struct klog_ring *ring, uint16_t type, const void *payload, size_t length);
uint64_t klog_ring_seek(const struct klog_ring *ring, uint64_t pos);
int klog_ring_read(const struct klog_ring *ring, uint64_t *pos, uint64_t *next,
                   struct klog_record *rec, void *payload, size_t size);

// Appends a record over the oldest ones and returns its timestamp. Callable from any context.
uint64_t klog_write(uint16_t type, const void *payload, size_t length);

// The first record at or after pos, which may be any number; the head if there is none.
uint64_t klog_seek(uint64_t pos);

/*
 * klog_read - Copies out the record at *pos, and up to size bytes of its payload.
 *
 * *pos comes from klog_seek or an earlier *next. If its record has been overwritten, *pos moves to
 * the oldest one left. Returns 1 and sets *next to the record after, or 0 at the head.
 */
int klog_read(uint64_t *pos, uint64_t *next, struct klog_record *rec, void *payload, size_t size);

// Renders a record as text ending in a newline, and returns its length. line holds KLOG_LINE_MAX.
size_t klog_format(const struct klog_record *rec, const void *payload, char *line);

/*
 * klog_set_level - Sets the least important level the console shows, KLOG_INFO at boot.
 *
 * The log keeps everything from KLOG_INFO up whatever the level, so a quiet console loses no
 * history. A KLOG_DEBUG message is neither kept nor formatted until the level asks for it.
 */
void klog_set_level(enum klog_level level);
enum klog_level klog_get_level(void);

#endif // PERSPICUA_CORE_KLOG_H
