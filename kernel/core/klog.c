/*
 * klog.c - The kernel log's record ring, and its text form.
 */

#include "core/klog.h"

#include "stdio.h"
#include "string.h"

#include "arch/cpu.h"
#include "arch/irq.h"

#include "core/lock.h"
#include "core/syscall_trace.h"
#include "core/timer.h"
#include "panic.h"

_Static_assert((KLOG_RING_SIZE & (KLOG_RING_SIZE - 1)) == 0, "positions wrap at a power of two");

// Tries at the lock once a panic is under way, before going on without it.
#define KLOG_PANIC_TRIES 100000

// Static and zeroed, so the first printk is kept, long before there is a console or an allocator.
static struct klog_ring klog_ring;
static spinlock_t klog_lock = SPINLOCK_INIT;

static int klog_level = KLOG_INFO;

static uint64_t record_span(uint32_t length)
{
    return (sizeof(struct klog_record) + length + 7) & ~7UL;
}

static void ring_put(struct klog_ring *ring, uint64_t pos, const void *src, size_t len)
{
    size_t at = pos % KLOG_RING_SIZE;
    size_t first = len < KLOG_RING_SIZE - at ? len : KLOG_RING_SIZE - at;
    memcpy(ring->data + at, src, first);
    memcpy(ring->data, (const uint8_t *)src + first, len - first);
}

static void ring_get(const struct klog_ring *ring, uint64_t pos, void *dst, size_t len)
{
    size_t at = pos % KLOG_RING_SIZE;
    size_t first = len < KLOG_RING_SIZE - at ? len : KLOG_RING_SIZE - at;
    memcpy(dst, ring->data + at, first);
    memcpy((uint8_t *)dst + first, ring->data, len - first);
}

static uint64_t next_record(const struct klog_ring *ring, uint64_t pos)
{
    struct klog_record rec;
    ring_get(ring, pos, &rec, sizeof(rec));
    return pos + record_span(rec.length);
}

uint64_t klog_ring_write(struct klog_ring *ring, uint16_t type, const void *payload, size_t length)
{
    if (length > KLOG_PAYLOAD_MAX) {
        length = KLOG_PAYLOAD_MAX;
    }

    struct klog_record rec = {
        .ticks = timer_ticks(),
        .cpu = (uint16_t)cpu_id(),
        .type = type,
        .length = (uint32_t)length,
    };
    uint64_t head = ring->head;
    uint64_t end = head + record_span(rec.length);

    uint64_t tail = ring->tail;
    while (end - tail > KLOG_RING_SIZE) {
        tail = next_record(ring, tail);
    }

    // Tail before the bytes and head after them: a core that dies in between leaves a whole ring.
    __atomic_store_n(&ring->tail, tail, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ring_put(ring, head, &rec, sizeof(rec));
    ring_put(ring, head + sizeof(rec), payload, length);
    __atomic_store_n(&ring->head, end, __ATOMIC_RELEASE);

    return rec.ticks;
}

uint64_t klog_ring_seek(const struct klog_ring *ring, uint64_t pos)
{
    if (pos >= ring->head) {
        return ring->head;
    }

    uint64_t at = ring->tail;
    while (at < pos) {
        at = next_record(ring, at);
    }
    return at;
}

int klog_ring_read(const struct klog_ring *ring, uint64_t *pos, uint64_t *next,
                   struct klog_record *rec, void *payload, size_t size)
{
    if (*pos < ring->tail) {
        *pos = ring->tail;
    }
    if (*pos >= ring->head) {
        return 0;
    }

    ring_get(ring, *pos, rec, sizeof(*rec));
    ring_get(ring, *pos + sizeof(*rec), payload, rec->length < size ? rec->length : size);
    *next = *pos + record_span(rec->length);
    return 1;
}

// The panicking core may itself hold the lock, so the wait for it is bounded then.
static int klog_lock_take(unsigned long *flags)
{
    *flags = irq_save();
    if (!kernel_panicked) {
        spin_lock(&klog_lock);
        return 1;
    }
    for (int i = 0; i < KLOG_PANIC_TRIES; i++) {
        if (spin_trylock(&klog_lock)) {
            return 1;
        }
    }
    return 0;
}

static void klog_lock_drop(int taken, unsigned long flags)
{
    if (taken) {
        spin_unlock_irqrestore(&klog_lock, flags);
    } else {
        irq_restore(flags);
    }
}

uint64_t klog_write(uint16_t type, const void *payload, size_t length)
{
    unsigned long flags;
    int taken = klog_lock_take(&flags);
    uint64_t ticks = klog_ring_write(&klog_ring, type, payload, length);
    klog_lock_drop(taken, flags);
    return ticks;
}

uint64_t klog_seek(uint64_t pos)
{
    unsigned long flags;
    int taken = klog_lock_take(&flags);
    uint64_t at = klog_ring_seek(&klog_ring, pos);
    klog_lock_drop(taken, flags);
    return at;
}

int klog_read(uint64_t *pos, uint64_t *next, struct klog_record *rec, void *payload, size_t size)
{
    unsigned long flags;
    int taken = klog_lock_take(&flags);
    int found = klog_ring_read(&klog_ring, pos, next, rec, payload, size);
    klog_lock_drop(taken, flags);
    return found;
}

size_t klog_format(const struct klog_record *rec, const void *payload, char *line)
{
    unsigned long ms = timer_ticks_to_ms(rec->ticks);
    size_t len = (size_t)snprintf(line, KLOG_LINE_MAX, "[%5lu.%06lu cpu%u] ", ms / 1000,
                                  ms % 1000 * 1000, rec->cpu);

    if (rec->type == KLOG_SYSCALL_ENTER || rec->type == KLOG_SYSCALL_EXIT) {
        return len + syscall_trace_format(rec, payload, line + len, KLOG_LINE_MAX - len);
    }
    if (rec->type != KLOG_TEXT) {
        return len
               + (size_t)snprintf(line + len, KLOG_LINE_MAX - len, "(type %u, %u bytes)\n",
                                  rec->type, rec->length);
    }

    memcpy(line + len, payload, rec->length);
    len += rec->length;
    if (rec->length == 0 || line[len - 1] != '\n') {
        line[len++] = '\n';
    }
    return len;
}

void klog_set_level(enum klog_level level)
{
    __atomic_store_n(&klog_level, (int)level, __ATOMIC_RELAXED);
}

enum klog_level klog_get_level(void)
{
    return (enum klog_level)__atomic_load_n(&klog_level, __ATOMIC_RELAXED);
}
