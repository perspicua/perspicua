/*
 * main.c - Kernel entry point and system initialization sequence.
 */

#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "arch/irq.h"

#include "build_info.h"
#include "core/cmdline.h"
#include "core/klog.h"
#include "core/lock.h"
#include "core/lockdep.h"
#include "core/timer.h"
#include "core/tty.h"
#include "debug/crash_test.h"
#include "core/ipi.h"
#include "devicetree/fdt.h"
#include "driver/block.h"
#include "driver/device.h"
#include "driver/fb.h"
#include "driver/fb_console.h"
#include "driver/gic.h"
#include "driver/gpio.h"
#include "driver/mailbox.h"
#include "driver/sd.h"
#include "driver/uart.h"
#include "fs/devfs.h"
#include "fs/fat32.h"
#include "fs/pagecache.h"
#include "fs/procfs.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/heap.h"
#include "mm/mmu.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "core/reboot.h"
#include "panic.h"
#include "sched/hung_task.h"
#include "sched/process.h"
#include "sched/sched.h"

#ifdef CONFIG_TESTS
    #include "test.h"
#endif

// Defined in arch/boot.S
extern void _entry(void);

#ifdef CONFIG_SMP

static volatile int cores_online_count = 1;

// Releases the parked secondary cores through the FDT spin-table addresses.
static void smp_init(void)
{
    pr_info("smp: Bringing up secondary cores...\n");

    unsigned long entry_phys = V2P((unsigned long)_entry);
    int target_cores = 1;

    for (int i = 1; i < CPU_MAX_CORES; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/cpus/cpu@%d", i);
        const uint32_t *node = fdt_find_node_by_path(path);
        if (!node) {
            continue;
        }

        struct fdt_property prop;
        if (fdt_get_property(node, "cpu-release-addr", &prop) == 0) {
            unsigned long release_addr = 0;
            const uint32_t *val = (const uint32_t *)prop.value;

            if (prop.size == 8) {
                release_addr = ((unsigned long)fdt32_to_cpu(val[0]) << 32) | fdt32_to_cpu(val[1]);
            } else if (prop.size == 4) {
                release_addr = fdt32_to_cpu(val[0]);
            }

            if (release_addr) {
                volatile unsigned long *spin_table = (unsigned long *)P2V(release_addr);
                *spin_table = entry_phys;
                asm volatile("dc cvac, %0" : : "r"(spin_table));
                target_cores++;
            }
        }
    }

    asm volatile("dsb sy");
    asm volatile("sev");

    while (cores_online_count < target_cores) {
        asm volatile("wfe");
    }
}

// Entered from boot.S on each secondary core.
void secondary_main(void);

__attribute__((used)) void secondary_main(void)
{
    mmu_secondary_init();
    gic_secondary_init();
    timer_interrupt_init();

    pr_info("smp: CPU%d online\n", cpu_id());

    __atomic_fetch_add(&cores_online_count, 1, __ATOMIC_SEQ_CST);
    asm volatile("sev");

    sched_secondary_init();

    for (;;) {
        asm volatile("wfe");
    }
}

#else // !CONFIG_SMP

static void smp_init(void)
{
    pr_info("smp: disabled (single-core mode)\n");
}

#endif // CONFIG_SMP

static void print_banner(void)
{
    pr_info("perspicua kernel v%s (built %s)\n", PERSPICUA_VERSION, PERSPICUA_BUILD_DATE);
}

__attribute__((used)) int main(uintptr_t global_dtb_ptr)
{
    // Stage 0: Devicetree parser initialization
    fdt_init(global_dtb_ptr);
    if (cmdline_has("quiet")) {
        klog_set_level(KLOG_WARN);
    }

    // Stage 1: Basic hardware and console bring-up
    driver_probe_core();

    fb_init();
    fb_console_init();
    tty_init(&console_tty);

    print_banner();

    int arm_mhz = mbox_arm_clock_to_max();
    if (arm_mhz > 0) {
        pr_info("cpu: ARM clock set to %d MHz\n", arm_mhz);
    } else {
        pr_warn("cpu: firmware did not raise the ARM clock\n");
    }

    lockdep_init();

    // Stage 2: Memory management initialization
    fdt_parse_memory_reservations();
    crash_test_reserve_memory();

    pmm_init();
    mmu_init();

    pagecache_init();

    // Re-base DTB pointers to virtual addresses post-MMU
    fdt_rebase(P2V(global_dtb_ptr));
    device_rebase_nodes(P2V(global_dtb_ptr) - global_dtb_ptr);

    fb_remap_pages();
    heap_init();

    reboot_record_init();

    // Stage 3: Interrupts and scheduling
    driver_probe_irqs();

    uart_enable_interrupts();
    timer_interrupt_init();
    sched_init();

    // Stage 4: Multi-processing and Filesystems
    ipi_init();
    smp_init();

    vfs_init();
    process_init();
    devfs_init();
    fb_register_device();

    driver_probe_devices();

    if (fat32_init("sd0") == 0) {
        fat32_mount("/");
    } else {
        PANIC("fat32: failed to mount root filesystem from sd0 — cannot continue");
    }

    devfs_mount("/dev");
    procfs_init();

    enable_interrupts();
    crash_test_start();
#ifdef CONFIG_TESTS
    run_all_tests();
    run_scheduler_tests();
#endif

    // After the boot-time suites: the detector's task stays on the heap, and the heap suite's
    // placement checks depend on the layout boot leaves.
    hung_task_init();

    if (process_create_from_file("/bin/init.elf", 1) != 0) {
        pr_err("init: Failed to load init\n");
    }

#ifdef CONFIG_TESTS
    // Suites that need a live process to target run once init exists.
    run_post_init_tests();
#endif

    // Nothing is left for the boot thread; a parked one would still take turns on a core.
    sched_exit_current();
}
