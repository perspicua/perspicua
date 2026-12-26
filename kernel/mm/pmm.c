/*
 * pmm.c - Binary Buddy Physical Memory Manager.
 */

#include "mm/pmm.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/lock.h"
#include "devicetree/fdt.h"
#include "mm/addr.h"
#include "mm/failinject.h"
#include "panic.h"

#define PMM_MAX_RESERVED_RANGES 64

// TCR_EL1.IPS leaves physical addresses at 32 bits, and mmu_init maps 4 GB.
#define PMM_PHYS_LIMIT 0x100000000UL

#define PMM_PFN_NULL 0xFFFFFFFFU

#define PMM_PAGE_SLAB     0x01U
#define PMM_PAGE_RESERVED 0x02U // set by pmm_init, for good

struct pmm_page {
    uint32_t next;
    uint32_t prev;
    uint16_t refcount;
    uint8_t order;
    uint8_t is_free;
    uint8_t flags;
    uint8_t _pad[3];
};

_Static_assert(sizeof(struct pmm_page) == 16, "pmm_page must be 16 bytes");

struct pmm_reserved_range {
    unsigned long start_phys;
    unsigned long end_phys;
    const char *tag;
};

unsigned long pmm_metadata_end = 0;

extern char __kernel_end[];

static struct pmm_range pmm_ram[PMM_MAX_RAM_RANGES];
static int pmm_ram_count = 0;
static unsigned long pmm_num_pages = 0;
static unsigned long pmm_managed_pages = 0;
static unsigned long pmm_free_pages_count = 0;

static struct pmm_page *pmm_page_array = NULL;
static uint32_t pmm_free_lists[PMM_MAX_ORDER + 1];
static struct pmm_reserved_range pmm_reserved_ranges[PMM_MAX_RESERVED_RANGES];
static unsigned int pmm_reserved_range_count = 0;

static spinlock_t pmm_lock = SPINLOCK_INIT;
static int pmm_ready = 0;

static inline unsigned int get_order(unsigned long count)
{
    if (count == 0) {
        return 0;
    }

    unsigned int order = 0;
    unsigned long size = 1UL;

    while (size < count) {
        if (order >= PMM_MAX_ORDER) {
            return PMM_MAX_ORDER + 1;
        }
        size <<= 1;
        order++;
    }
    return order;
}

static inline struct pmm_page *pfn_to_page(unsigned long pfn)
{
    return &pmm_page_array[pfn];
}

static int reserved_range_overlaps(unsigned long a_start, unsigned long a_end,
                                   unsigned long b_start, unsigned long b_end)
{
    return a_start < b_end && b_start < a_end;
}

int pmm_range_is_reserved(unsigned long phys_start, unsigned long size)
{
    for (unsigned int i = 0; i < pmm_reserved_range_count; i++) {
        if (reserved_range_overlaps(phys_start, phys_start + size,
                                    pmm_reserved_ranges[i].start_phys,
                                    pmm_reserved_ranges[i].end_phys)) {
            return 1;
        }
    }
    return 0;
}

static int range_overlaps_reserved_pfns(unsigned long start_pfn, unsigned long end_pfn)
{
    for (unsigned int i = 0; i < pmm_reserved_range_count; i++) {
        unsigned long rstart = pmm_reserved_ranges[i].start_phys;
        unsigned long rend = pmm_reserved_ranges[i].end_phys;

        unsigned long r_pfn_start = rstart / PAGE_SIZE;
        unsigned long r_pfn_end;

        if (rend >= (unsigned long)(-1) - (PAGE_SIZE - 1)) {
            r_pfn_end = (unsigned long)(-1) / PAGE_SIZE + 1;
        } else {
            r_pfn_end = (rend + PAGE_SIZE - 1) / PAGE_SIZE;
        }

        if (r_pfn_start >= pmm_num_pages) {
            continue;
        }
        if (r_pfn_end > pmm_num_pages) {
            r_pfn_end = pmm_num_pages;
        }

        if (r_pfn_start < r_pfn_end && start_pfn < r_pfn_end && r_pfn_start < end_pfn) {
            return 1;
        }
    }
    return 0;
}

static inline int pfn_is_reserved(unsigned long pfn)
{
    return (__atomic_load_n(&pmm_page_array[pfn].flags, __ATOMIC_RELAXED) & PMM_PAGE_RESERVED) != 0;
}

static void pmm_list_add(unsigned int order, unsigned long pfn)
{
    struct pmm_page *p = pfn_to_page(pfn);

    p->prev = PMM_PFN_NULL;
    p->next = pmm_free_lists[order];
    if (p->next != PMM_PFN_NULL) {
        pfn_to_page(p->next)->prev = (uint32_t)pfn;
    }
    pmm_free_lists[order] = (uint32_t)pfn;
}

static void pmm_list_del(unsigned int order, unsigned long pfn)
{
    struct pmm_page *p = pfn_to_page(pfn);

    if (p->prev == PMM_PFN_NULL) {
        if (pmm_free_lists[order] != (uint32_t)pfn) {
            PANIC("pmm: free page is not on the list it claims");
        }
        pmm_free_lists[order] = p->next;
    } else {
        pfn_to_page(p->prev)->next = p->next;
    }

    if (p->next != PMM_PFN_NULL) {
        pfn_to_page(p->next)->prev = p->prev;
    }

    p->next = PMM_PFN_NULL;
    p->prev = PMM_PFN_NULL;
}

static void pmm_free_buddy_internal(unsigned long pfn, unsigned int order)
{
    while (order < PMM_MAX_ORDER) {
        unsigned long buddy_pfn = pfn ^ (1UL << order);
        if (buddy_pfn >= pmm_num_pages) {
            break;
        }

        struct pmm_page *buddy = pfn_to_page(buddy_pfn);
        if (!buddy->is_free || buddy->order != order) {
            break;
        }

        pmm_list_del(order, buddy_pfn);
        buddy->is_free = 0;
        buddy->order = 0;

        pfn = (pfn < buddy_pfn) ? pfn : buddy_pfn;
        order++;
    }

    struct pmm_page *p = pfn_to_page(pfn);
    p->is_free = 1;
    p->order = (uint8_t)order;
    pmm_list_add(order, pfn);
}

void pmm_reserve_range(unsigned long phys_start, unsigned long size, const char *tag)
{
    if (size == 0) {
        return;
    }

    if (pmm_reserved_range_count >= PMM_MAX_RESERVED_RANGES) {
        PANIC("pmm: max reserved ranges exceeded");
    }

    if (pmm_ready) {
        PANIC("pmm: reserve called post-init");
    }

    unsigned long start = phys_start;
    unsigned long end = phys_start + size;

    int merged;
    do {
        merged = 0;
        for (unsigned int i = 0; i < pmm_reserved_range_count; i++) {
            unsigned long cs = pmm_reserved_ranges[i].start_phys;
            unsigned long ce = pmm_reserved_ranges[i].end_phys;

            if (reserved_range_overlaps(start, end, cs, ce) || end == cs || start == ce) {
                if (cs < start) {
                    start = cs;
                }
                if (ce > end) {
                    end = ce;
                }

                unsigned int last = pmm_reserved_range_count - 1;
                pmm_reserved_ranges[i] = pmm_reserved_ranges[last];
                pmm_reserved_range_count--;
                merged = 1;
                break;
            }
        }
    } while (merged);

    unsigned int slot = pmm_reserved_range_count++;
    pmm_reserved_ranges[slot].start_phys = start;
    pmm_reserved_ranges[slot].end_phys = end;
    pmm_reserved_ranges[slot].tag = tag;
}

static uint32_t fdt_root_cells(const char *name, uint32_t fallback)
{
    const uint32_t *root = fdt_find_node_by_path("/");
    struct fdt_property prop;

    if (!root || fdt_get_property(root, name, &prop) != 0 || prop.size < sizeof(uint32_t)) {
        pr_warn("pmm: DTB has no %s, assuming %u\n", name, fallback);
        return fallback;
    }
    return fdt32_to_cpu(*(const uint32_t *)prop.value);
}

static unsigned long read_cells(const uint32_t *cells, uint32_t count)
{
    unsigned long value = 0;
    for (uint32_t i = 0; i < count; i++) {
        value = (value << 32) | fdt32_to_cpu(cells[i]);
    }
    return value;
}

// Field widths come from the root's #address-cells and #size-cells, never a fixed layout.
int pmm_parse_ram_ranges(const uint32_t *cells, unsigned long bytes, uint32_t addr_cells,
                         uint32_t size_cells, unsigned long limit, struct pmm_range *out, int max,
                         unsigned long *ignored)
{
    if (addr_cells == 0 || addr_cells > 2 || size_cells == 0 || size_cells > 2) {
        return -EINVAL;
    }

    unsigned long entry_bytes = (addr_cells + size_cells) * sizeof(uint32_t);
    if (bytes == 0 || bytes % entry_bytes != 0) {
        return -EINVAL;
    }

    int count = 0;
    for (unsigned long e = 0; e < bytes / entry_bytes; e++) {
        const uint32_t *entry = cells + e * (addr_cells + size_cells);
        unsigned long start = read_cells(entry, addr_cells);
        unsigned long size = read_cells(entry + addr_cells, size_cells);
        unsigned long end = start + size;

        if (end < start) {
            return -EINVAL;
        }
        if (end > limit) {
            unsigned long cut_from = start > limit ? start : limit;
            if (ignored) {
                *ignored += end - cut_from;
            }
            end = cut_from;
        }

        start = (start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1UL);
        end &= ~(PAGE_SIZE - 1UL);
        if (start >= end) {
            continue;
        }

        int at = count;
        while (at > 0 && out[at - 1].start > start) {
            at--;
        }
        if ((at > 0 && out[at - 1].end > start) || (at < count && end > out[at].start)) {
            return -EINVAL;
        }
        if (count == max) {
            return -ENOSPC;
        }

        for (int i = count; i > at; i--) {
            out[i] = out[i - 1];
        }
        out[at].start = start;
        out[at].end = end;
        count++;
    }
    return count;
}

static void fdt_memory_ranges(void)
{
    uint32_t addr_cells = fdt_root_cells("#address-cells", 2);
    uint32_t size_cells = fdt_root_cells("#size-cells", 1);

    const uint32_t *mem_node = fdt_find_node_by_path("/memory@0");
    if (!mem_node) {
        PANIC("pmm: memory node not found");
    }

    struct fdt_property reg;
    if (fdt_get_property(mem_node, "reg", &reg) != 0) {
        PANIC("pmm: memory node has no reg property");
    }

    unsigned long ignored = 0;
    pmm_ram_count =
        pmm_parse_ram_ranges((const uint32_t *)reg.value, reg.size, addr_cells, size_cells,
                             PMM_PHYS_LIMIT, pmm_ram, PMM_MAX_RAM_RANGES, &ignored);
    if (pmm_ram_count < 0) {
        PANIC("pmm: memory reg property does not describe disjoint RAM");
    }
    if (pmm_ram_count == 0) {
        PANIC("pmm: no RAM reported");
    }

    for (int i = 0; i < pmm_ram_count; i++) {
        pr_info("pmm: RAM 0x%lx-0x%lx (%lu MB)\n", pmm_ram[i].start, pmm_ram[i].end,
                (pmm_ram[i].end - pmm_ram[i].start) / (1024UL * 1024));
    }
    if (ignored) {
        pr_warn("pmm: ignoring %lu MB above the 4 GB the kernel maps\n", ignored / (1024UL * 1024));
    }
}

void pmm_init(void)
{
    fdt_memory_ranges();

    pmm_num_pages = pmm_ram[pmm_ram_count - 1].end / PAGE_SIZE;
    if (pmm_num_pages >= PMM_PFN_NULL) {
        PANIC("pmm: more pages than a free-list link can address");
    }

    // Allocate metadata array immediately after the kernel binary
    unsigned long kernel_end = (unsigned long)__kernel_end;
    unsigned long array_start = (kernel_end + 15UL) & ~15UL;
    unsigned long array_bytes = pmm_num_pages * sizeof(struct pmm_page);

    pmm_page_array = (struct pmm_page *)array_start;
    unsigned long usable_start_va =
        (array_start + array_bytes + PAGE_SIZE - 1) & ~(unsigned long)(PAGE_SIZE - 1);
    pmm_metadata_end = usable_start_va;

    pr_info("pmm: metadata: %lu KB at %p\n", array_bytes / 1024, pmm_page_array);

    unsigned long usable_start_phys = V2P(usable_start_va);
    if (usable_start_phys >= pmm_ram[0].end) {
        PANIC("pmm: kernel and metadata overrun the first RAM range");
    }
    pmm_reserve_range(0, usable_start_phys, "kernel+metadata");

    // The gaps between RAM ranges are firmware memory or nothing at all.
    unsigned long prev_end = 0;
    for (int i = 0; i < pmm_ram_count; i++) {
        pmm_reserve_range(prev_end, pmm_ram[i].start - prev_end, "not RAM");
        prev_end = pmm_ram[i].end;
    }

    for (int i = 0; i <= PMM_MAX_ORDER; i++) {
        pmm_free_lists[i] = PMM_PFN_NULL;
    }

    memset(pmm_page_array, 0, array_bytes);

    // Not zero: a zero link names pfn 0, a real page, and hides a stray unlink from pmm_list_del.
    for (unsigned long i = 0; i < pmm_num_pages; i++) {
        pmm_page_array[i].next = PMM_PFN_NULL;
        pmm_page_array[i].prev = PMM_PFN_NULL;
    }

    unsigned long pfn = 0;
    while (pfn < pmm_num_pages) {
        if (range_overlaps_reserved_pfns(pfn, pfn + 1)) {
            pmm_page_array[pfn].flags = PMM_PAGE_RESERVED;
            pfn++;
            continue;
        }

        unsigned int order = PMM_MAX_ORDER;
        while (order > 0) {
            unsigned long block_size = 1UL << order;
            if ((pfn & (block_size - 1)) == 0 && pfn + block_size <= pmm_num_pages
                && !range_overlaps_reserved_pfns(pfn, pfn + block_size)) {
                break;
            }
            order--;
        }

        pmm_free_pages_count += (1UL << order);
        pmm_free_buddy_internal(pfn, order);
        pfn += (1UL << order);
    }

    pmm_managed_pages = pmm_free_pages_count;
    pmm_ready = 1;
    pr_info("pmm: %lu MB free - buddy system ready\n",
            (pmm_free_pages_count * PAGE_SIZE) / (1024UL * 1024));
}

#ifdef CONFIG_TESTS
static struct fail_arming pmm_fail;

unsigned long pmm_test_fail_nth(unsigned long n)
{
    return fail_arm(&pmm_fail, n);
}

int pmm_test_free_order(void *ptr)
{
    unsigned long pfn = V2P((unsigned long)ptr) / PAGE_SIZE;
    if (pfn >= pmm_num_pages) {
        return -1;
    }

    unsigned long irq = spin_lock_irqsave(&pmm_lock);
    struct pmm_page *p = pfn_to_page(pfn);
    int order = p->is_free ? (int)p->order : -1;
    spin_unlock_irqrestore(&pmm_lock, irq);
    return order;
}
#endif

void *pmm_alloc_pages_nozero(unsigned long count)
{
    if (count == 0) {
        return NULL;
    }

    unsigned int target_order = get_order(count);
    if (target_order > PMM_MAX_ORDER) {
        return NULL;
    }

#ifdef CONFIG_TESTS
    if (fail_fire(&pmm_fail)) {
        return NULL;
    }
#endif

    unsigned long irq = spin_lock_irqsave(&pmm_lock);

    unsigned int current_order = target_order;
    while (current_order <= PMM_MAX_ORDER && pmm_free_lists[current_order] == PMM_PFN_NULL) {
        current_order++;
    }

    if (current_order > PMM_MAX_ORDER) {
        spin_unlock_irqrestore(&pmm_lock, irq);
        return NULL;
    }

    unsigned long pfn = pmm_free_lists[current_order];
    struct pmm_page *p = pfn_to_page(pfn);

    pmm_list_del(current_order, pfn);
    p->is_free = 0;
    pmm_free_pages_count -= (1UL << current_order);

    while (current_order > target_order) {
        current_order--;
        unsigned long buddy_pfn = pfn + (1UL << current_order);
        struct pmm_page *buddy = pfn_to_page(buddy_pfn);

        buddy->is_free = 1;
        buddy->order = (uint8_t)current_order;
        buddy->refcount = 0;
        pmm_list_add(current_order, buddy_pfn);
        pmm_free_pages_count += (1UL << current_order);
    }

    p->order = (uint8_t)target_order;
    p->refcount = 1;

    // Every page, not just the head: slab_owns and heap_free ask about pointers inside the block.
    for (unsigned long i = 0; i < (1UL << target_order); i++) {
        pfn_to_page(pfn + i)->flags = 0;
    }

    spin_unlock_irqrestore(&pmm_lock, irq);

    return (void *)P2V(pfn * PAGE_SIZE);
}

void pmm_clear_pages(void *vaddr, unsigned long count)
{
    unsigned long dczid;
    asm volatile("mrs %0, dczid_el0" : "=r"(dczid));
    if (dczid & (1UL << 4)) { // dc zva is switched off
        memset(vaddr, 0, count * PAGE_SIZE);
        return;
    }

    unsigned long block = 4UL << (dczid & 0xF);
    unsigned long end = (unsigned long)vaddr + count * PAGE_SIZE;
    for (unsigned long va = (unsigned long)vaddr; va < end; va += block) {
        asm volatile("dc zva, %0" : : "r"(va) : "memory");
    }
}

void *pmm_alloc_pages(unsigned long count)
{
    void *vaddr = pmm_alloc_pages_nozero(count);
    if (vaddr) {
        pmm_clear_pages(vaddr, 1UL << get_order(count));
    }
    return vaddr;
}

// Drops a reference with pmm_lock held; what is wrong with the page if it cannot.
static const char *put_locked(unsigned long pfn)
{
    struct pmm_page *p = pfn_to_page(pfn);
    if (p->is_free) {
        return "pmm: double free";
    }
    if (p->refcount == 0) {
        return "pmm: free with zero refcount";
    }

    p->refcount--;
    if (p->refcount > 0) {
        return NULL;
    }
    if (p->order > PMM_MAX_ORDER) {
        return "pmm: corrupt page metadata";
    }

    pmm_free_pages_count += (1UL << p->order);
    pmm_free_buddy_internal(pfn, p->order);
    return NULL;
}

// Takes a reference with pmm_lock held; what is wrong with the page if it cannot.
static const char *hold_locked(unsigned long pfn)
{
    struct pmm_page *p = pfn_to_page(pfn);
    if (p->is_free) {
        return "pmm: hold on free page";
    }
    if (p->refcount == (uint16_t)-1) {
        return "pmm: refcount overflow";
    }
    p->refcount++;
    return NULL;
}

static void each_locked(const unsigned long *phys, size_t n, const char *(*op)(unsigned long pfn))
{
    const char *bad = NULL;
    unsigned long irq = spin_lock_irqsave(&pmm_lock);
    for (size_t i = 0; i < n && !bad; i++) {
        unsigned long pfn = phys[i] / PAGE_SIZE;
        if (pfn < pmm_num_pages && !pfn_is_reserved(pfn)) {
            bad = op(pfn);
        }
    }
    spin_unlock_irqrestore(&pmm_lock, irq);
    if (bad) {
        PANIC(bad);
    }
}

void pmm_hold_many(const unsigned long *phys, size_t n)
{
    each_locked(phys, n, hold_locked);
}

void pmm_free_many(const unsigned long *phys, size_t n)
{
    each_locked(phys, n, put_locked);
}

void pmm_free_pages(void *ptr)
{
    if (!ptr) {
        return;
    }

    if ((unsigned long)ptr < KERNEL_VMA) {
        PANIC("pmm: invalid pointer in free");
    }

    unsigned long phys = V2P((unsigned long)ptr);
    pmm_free_many(&phys, 1);
}

void pmm_hold_page(void *ptr)
{
    if (ptr) {
        unsigned long phys = V2P((unsigned long)ptr);
        pmm_hold_many(&phys, 1);
    }
}

unsigned int pmm_page_refcount(void *ptr)
{
    if (!ptr) {
        return 0;
    }

    unsigned long pfn = V2P((unsigned long)ptr) / PAGE_SIZE;
    if (pfn >= pmm_num_pages || pfn_is_reserved(pfn)) {
        return 0;
    }

    unsigned long irq = spin_lock_irqsave(&pmm_lock);
    unsigned int count = pmm_page_array[pfn].refcount;
    spin_unlock_irqrestore(&pmm_lock, irq);
    return count;
}

int pmm_is_managed(void *ptr)
{
    if (!ptr) {
        return 0;
    }
    unsigned long pfn = V2P((unsigned long)ptr) / PAGE_SIZE;
    return pfn < pmm_num_pages && !pfn_is_reserved(pfn);
}

// From the page's metadata, never its contents, which belong to whoever allocated it. No lock:
// the flag does not change while the caller holds an object in the page.
int pmm_is_slab(void *ptr)
{
    if (!pmm_is_managed(ptr)) {
        return 0;
    }

    unsigned long pfn = V2P((unsigned long)ptr) / PAGE_SIZE;
    return (__atomic_load_n(&pmm_page_array[pfn].flags, __ATOMIC_ACQUIRE) & PMM_PAGE_SLAB) != 0;
}

void pmm_set_slab(void *ptr, int is_slab)
{
    if (!pmm_is_managed(ptr)) {
        PANIC("pmm: slab flag set on a page the allocator does not own");
    }

    unsigned long pfn = V2P((unsigned long)ptr) / PAGE_SIZE;
    unsigned long irq = spin_lock_irqsave(&pmm_lock);

    if (pmm_page_array[pfn].is_free) {
        spin_unlock_irqrestore(&pmm_lock, irq);
        PANIC("pmm: slab flag set on a free page");
    }

    __atomic_store_n(&pmm_page_array[pfn].flags, is_slab ? PMM_PAGE_SLAB : 0, __ATOMIC_RELEASE);

    spin_unlock_irqrestore(&pmm_lock, irq);
}

void *pmm_alloc_page(void)
{
    return pmm_alloc_pages(1);
}

void pmm_free_page(void *ptr)
{
    pmm_free_pages(ptr);
}

unsigned long pmm_get_free_pages(void)
{
    return pmm_free_pages_count;
}

unsigned long pmm_get_total_pages(void)
{
    return pmm_managed_pages;
}

int pmm_get_ram_ranges(const struct pmm_range **ranges)
{
    *ranges = pmm_ram;
    return pmm_ram_count;
}
