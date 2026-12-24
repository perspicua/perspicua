/*
 * guard_pool.c - Sampled allocations placed against unmapped pages, so a stray access faults.
 */

#include "mm/guard_pool.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "arch/exception.h"

#include "core/lock.h"
#include "core/timer.h"
#include "mm/addr.h"
#include "mm/mmu.h"
#include "panic.h"
#include "sched/sched.h"

#define GUARD_FRAMES 10
#define GUARD_FILL   0xA5
// Fewer free slots than this and nothing is sampled, so a freed page is always held back a while.
#define GUARD_HOLD_BACK (GUARD_POOL_SLOTS / 4)

#define SLOT_NONE (-1)

struct guard_event {
    unsigned long task_id;
    unsigned int pid;
    unsigned long pcs[GUARD_FRAMES];
};

struct guard_slot {
    int live;
    int used; // has held an object, so object, size and allocated are valid
    unsigned long object;
    unsigned long size;
    struct guard_event allocated;
    struct guard_event freed;
};

unsigned long guard_pool_base;

static struct guard_slot slots[GUARD_POOL_SLOTS];
// Free slots, oldest first.
static unsigned char free_ring[GUARD_POOL_SLOTS];
static unsigned int free_head;
static unsigned int free_count;
static spinlock_t guard_lock = SPINLOCK_INIT;

static unsigned long sample_interval = GUARD_POOL_INTERVAL;
static unsigned long sample_countdown = GUARD_POOL_INTERVAL;

#ifdef CONFIG_TESTS
static backtrace_printf_fn test_catch;

unsigned long guard_pool_test_set_interval(unsigned long n)
{
    __atomic_store_n(&sample_countdown, n, __ATOMIC_RELAXED);
    return __atomic_exchange_n(&sample_interval, n, __ATOMIC_RELAXED);
}

void guard_pool_test_catch(backtrace_printf_fn fn)
{
    __atomic_store_n(&test_catch, fn, __ATOMIC_RELEASE);
}
#endif

static unsigned long slot_page(int slot)
{
    return guard_pool_base + (2UL * (unsigned long)slot + 1) * PAGE_SIZE;
}

static void guard_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void guard_print(const char *fmt, ...)
{
    char line[160];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    printk("%s", line);
}

static backtrace_printf_fn report_fn(void)
{
#ifdef CONFIG_TESTS
    backtrace_printf_fn fn = __atomic_load_n(&test_catch, __ATOMIC_ACQUIRE);
    if (fn) {
        return fn;
    }
#endif
    return guard_print;
}

static void record_event(struct guard_event *e)
{
    const struct task *t = sched_current_task();
    e->task_id = t ? t->id : 0;
    e->pid = t ? t->pid : 0;
    backtrace_save(e->pcs, GUARD_FRAMES);
}

static void print_event(const char *what, const struct guard_event *e, backtrace_printf_fn print_fn)
{
    print_fn("  %s by task %lu (pid %u):\n", what, e->task_id, e->pid);
    backtrace_print_saved(e->pcs, GUARD_FRAMES, print_fn);
}

static void print_history(const struct guard_slot *s, backtrace_printf_fn print_fn)
{
    print_event("allocated", &s->allocated, print_fn);
    if (!s->live) {
        print_event("freed", &s->freed, print_fn);
    }
}

void guard_pool_init(void)
{
    unsigned char *base = pmm_alloc_pages(GUARD_POOL_PAGES);
    if (!base) {
        PANIC("guard_pool: failed to allocate the pool");
    }

    for (int i = 0; i < GUARD_POOL_PAGES; i++) {
        if (mmu_unmap_page((unsigned long)base + (unsigned long)i * PAGE_SIZE) != 0) {
            PANIC("guard_pool: failed to unmap the pool");
        }
    }
    for (int i = 0; i < GUARD_POOL_SLOTS; i++) {
        free_ring[i] = (unsigned char)i;
    }
    free_count = GUARD_POOL_SLOTS;
    guard_pool_base = (unsigned long)base;

    pr_info("guard_pool: %d objects, sampling 1 allocation in %d\n", GUARD_POOL_SLOTS,
            GUARD_POOL_INTERVAL);
}

// The countdown is shared without a lock: a lost decrement only moves which allocation is sampled.
static int sample_now(void)
{
    unsigned long n = __atomic_load_n(&sample_countdown, __ATOMIC_RELAXED);
    if (n > 1) {
        __atomic_store_n(&sample_countdown, n - 1, __ATOMIC_RELAXED);
        return 0;
    }

    unsigned long interval = __atomic_load_n(&sample_interval, __ATOMIC_RELAXED);
    // Spread around the interval, so a loop of allocations is not always caught at the same one.
    unsigned long next = interval / 2 + timer_ticks() % (interval + 1);
    __atomic_store_n(&sample_countdown, next, __ATOMIC_RELAXED);
    return interval != 0;
}

void *guard_pool_alloc(unsigned long size)
{
    if (size == 0 || size > PAGE_SIZE || !sample_now() || !guard_pool_base) {
        return NULL;
    }

    unsigned long flags = spin_lock_irqsave(&guard_lock);
    if (free_count <= GUARD_HOLD_BACK) {
        spin_unlock_irqrestore(&guard_lock, flags);
        return NULL;
    }
    int slot = free_ring[free_head];
    free_head = (free_head + 1) % GUARD_POOL_SLOTS;
    free_count--;
    spin_unlock_irqrestore(&guard_lock, flags);

    unsigned long page = slot_page(slot);
    if (mmu_map_page(page, V2P(page), MMU_FLAGS_KERNEL_RW) != 0) {
        PANIC("guard_pool: failed to map an object's page");
    }
    memset((void *)page, GUARD_FILL, PAGE_SIZE);

    // The end of the page, so the first byte past a size that is a multiple of 16 faults.
    struct guard_slot *s = &slots[slot];
    s->size = size;
    s->object = page + PAGE_SIZE - ((size + 15) & ~15UL);
    s->used = 1;
    record_event(&s->allocated);
    __atomic_store_n(&s->live, 1, __ATOMIC_RELEASE);
    return (void *)s->object;
}

// The first byte around the object that no longer holds the fill, or 0.
static unsigned long find_damage(const struct guard_slot *s, unsigned long page)
{
    for (unsigned long p = page; p < page + PAGE_SIZE; p++) {
        if (p == s->object) {
            p += s->size;
            if (p >= page + PAGE_SIZE) {
                break;
            }
        }
        if (*(const unsigned char *)p != GUARD_FILL) {
            return p;
        }
    }
    return 0;
}

static void bad_free(const char *msg, const struct guard_slot *s, unsigned long addr)
{
    backtrace_printf_fn print_fn = report_fn();
    print_fn("\n[GUARD POOL] %s: 0x%016lx\n", msg, addr);
    if (s && s->used) {
        print_fn("  object   : 0x%016lx, %lu bytes\n", s->object, s->size);
        print_history(s, print_fn);
    }
    if (print_fn == guard_print) {
        PANIC("guard_pool: bad free");
    }
}

void guard_pool_free(void *ptr)
{
    unsigned long addr = (unsigned long)ptr;
    unsigned long index = (addr - guard_pool_base) / PAGE_SIZE;
    if (index % 2 == 0) {
        bad_free("free of an address in a guard page", NULL, addr);
        return;
    }

    int slot = (int)(index / 2);
    struct guard_slot *s = &slots[slot];

    unsigned long flags = spin_lock_irqsave(&guard_lock);
    int live = s->live;
    int start = s->object == addr;
    if (live && start) {
        s->live = 0;
    }
    spin_unlock_irqrestore(&guard_lock, flags);

    if (!live) {
        bad_free("double free", s, addr);
        return;
    }
    if (!start) {
        bad_free("free of a pointer that is not the start of its object", s, addr);
        return;
    }

    record_event(&s->freed);
    unsigned long page = slot_page(slot);
    unsigned long damage = find_damage(s, page);
    if (damage) {
        bad_free("write outside the object, found when it was freed", s, damage);
    }
    if (mmu_unmap_page(page) != 0) {
        PANIC("guard_pool: failed to unmap an object's page");
    }

    flags = spin_lock_irqsave(&guard_lock);
    free_ring[(free_head + free_count) % GUARD_POOL_SLOTS] = (unsigned char)slot;
    free_count++;
    spin_unlock_irqrestore(&guard_lock, flags);
}

// How far far lies outside a slot's object: negative before it, positive past its last byte.
static long distance(const struct guard_slot *s, unsigned long far)
{
    if (far < s->object) {
        return -(long)(s->object - far);
    }
    if (far >= s->object + s->size) {
        return (long)(far - (s->object + s->size)) + 1;
    }
    return 0;
}

// The slot an address belongs to: its own page's, or for a guard page the nearer live neighbour's.
static int blame_slot(unsigned long far)
{
    int page = (int)((far - guard_pool_base) / PAGE_SIZE);
    if (page % 2 == 1) {
        return slots[page / 2].used ? page / 2 : SLOT_NONE;
    }

    int best = SLOT_NONE;
    for (int slot = page / 2 - 1; slot <= page / 2; slot++) {
        if (slot < 0 || slot >= GUARD_POOL_SLOTS || !slots[slot].used) {
            continue;
        }
        if (best == SLOT_NONE || slots[slot].live > slots[best].live) {
            best = slot;
        } else if (slots[slot].live == slots[best].live) {
            long a = distance(&slots[slot], far);
            long b = distance(&slots[best], far);
            if ((a < 0 ? -a : a) < (b < 0 ? -b : b)) {
                best = slot;
            }
        }
    }
    return best;
}

void guard_pool_fault(struct exception_trap_frame *tf, unsigned long far, int is_write)
{
    backtrace_printf_fn print_fn = report_fn();
    int slot = blame_slot(far);
    const struct guard_slot *s = slot == SLOT_NONE ? NULL : &slots[slot];
    long off = s ? distance(s, far) : 0;

    const char *kind = "wild access";
    if (s && !s->live) {
        kind = "use after free";
    } else if (s) {
        kind = off < 0 ? "underflow" : "overflow";
    }

    unsigned long pc_offset = 0;
    const char *sym = panic_resolve_symbol(tf->elr_el1, &pc_offset);
    print_fn("\n[GUARD POOL] %s: %s at 0x%016lx\n", kind, is_write ? "write" : "read", far);
    print_fn("  by PC    : 0x%016lx <%s+0x%lx>\n", tf->elr_el1, sym ? sym : "?", pc_offset);
    if (s) {
        print_fn("  object   : 0x%016lx, %lu bytes", s->object, s->size);
        if (off < 0) {
            print_fn(", %ld bytes before it\n", -off);
        } else if (off > 0) {
            print_fn(", %ld bytes past its last\n", off);
        } else {
            print_fn(", at offset %lu\n", far - s->object);
        }
        print_history(s, print_fn);
    }

    if (print_fn == guard_print) {
        PANIC_TF("Stray access to a guarded kernel object", tf);
    }
}
