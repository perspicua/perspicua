/*
 * test_device.c - Binding drivers to devices, and giving back everything a driver took.
 */

#include <stddef.h>
#include <stdint.h>

#include "test.h"

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "arch/irq.h"
#include "core/ktimer.h"
#include "core/timer.h"
#include "driver/block.h"
#include "driver/device.h"
#include "driver/gic.h"
#include "fs/pagecache.h"
#include "fs/vfs.h"
#include "mm/pmm.h"
#include "mm/slab.h"
#include "sched/sched.h"

// Lines nothing is wired to, one per instance of the test driver.
#define TEST_IRQ_BASE 230
// The devicetree's four of these have no driver of their own.
#define TEST_COMPATIBLE "arm,cortex-a72"
#define TEST_NODES      4

struct test_state {
    int index;
    struct ktimer timer;
};

static int probes;
static int removes;
static int fail_at = -1;
static int undone[32];
static int nr_undone;
static int state_seen;
static volatile int timer_fired;

static irq_result_t test_irq_handler(void *ctx)
{
    (void)ctx;
    return IRQ_HANDLED;
}

static void test_timer_fn(void *arg)
{
    (void)arg;
    timer_fired = 1;
}

static void undo_first(void *arg)
{
    undone[nr_undone++] = (int)(uintptr_t)arg;
}

// Runs while the memory it is given is still the driver's.
static void undo_last(void *arg)
{
    const struct test_state *state = arg;
    state_seen = state->index;
    undone[nr_undone++] = 2;
}

static int test_probe(struct device *dev)
{
    int index = probes++;
    if (devm_add_action(dev, undo_first, (void *)1) != 0) {
        return -ENOMEM;
    }
    struct test_state *state = devm_alloc(dev, sizeof(*state));
    if (!state) {
        return -ENOMEM;
    }
    state->index = index;
    dev->priv = state;
    int err = devm_request_irq(dev, TEST_IRQ_BASE + (unsigned int)index, test_irq_handler, state,
                               "test-dev");
    if (err != 0) {
        return err;
    }
    err = devm_timer_init(dev, &state->timer, test_timer_fn, state);
    if (err != 0) {
        return err;
    }
    ktimer_arm(&state->timer, timer_ticks() + timer_ms_to_ticks(30));
    err = devm_add_action(dev, undo_last, state);
    return index == fail_at ? -EIO : err;
}

static void test_remove(struct device *dev)
{
    removes += dev->priv != NULL;
}

static const struct device_driver test_driver = {
    .name = "test-dev", .compatible = TEST_COMPATIBLE, .probe = test_probe, .remove = test_remove};

static int irq_claimed(unsigned int irq)
{
    return irq_get_desc(irq)->handler != NULL;
}

static int greedy_probe(struct device *dev)
{
    int err = 0;
    for (int i = 0; i <= DEVICE_MAX_RESOURCES && err == 0; i++) {
        err = devm_add_action(dev, undo_first, (void *)(uintptr_t)i);
    }
    return err;
}

static void test_instances(void)
{
    probes = removes = nr_undone = timer_fired = 0;

    // a first run leaves the devices behind, which are kept for good
    TEST_ASSERT_EQ("every enabled node is probed", driver_probe(&test_driver), TEST_NODES);
    TEST_ASSERT_EQ("once each", probes, TEST_NODES);
    TEST_ASSERT_EQ("a bound device is not probed again", driver_probe(&test_driver), 0);

    struct device *dev[TEST_NODES];
    int distinct = 1;
    for (int i = 0; i < TEST_NODES; i++) {
        dev[i] = device_find("test-dev", i);
        const struct test_state *state = dev[i] ? dev[i]->priv : NULL;
        distinct &= state && state->index == i && irq_claimed(TEST_IRQ_BASE + (unsigned int)i)
                    && (i == 0 || dev[i]->fdt_node != dev[i - 1]->fdt_node);
    }
    TEST_ASSERT("each has a device and state of its own", distinct);
    TEST_ASSERT("there is no fifth", device_find("test-dev", TEST_NODES) == NULL);
    if (!distinct) {
        return;
    }
    TEST_ASSERT("a device has its node's name", strcmp(device_name(dev[1]), "cpu@1") == 0);
    TEST_ASSERT_EQ("a bound device cannot be bound", device_bind(dev[0], &test_driver), -EBUSY);

    nr_undone = 0;
    TEST_ASSERT_EQ("unbind", device_unbind(dev[0]), 0);
    TEST_ASSERT("release is last first", nr_undone == 2 && undone[0] == 2 && undone[1] == 1);
    TEST_ASSERT_EQ("before its memory goes", state_seen, 0);
    TEST_ASSERT("its line is free", !irq_claimed(TEST_IRQ_BASE));
    TEST_ASSERT("the others keep theirs", irq_claimed(TEST_IRQ_BASE + 1));
    TEST_ASSERT("nothing is on record", dev[0]->nr_resources == 0 && !dev[0]->priv);
    TEST_ASSERT_EQ("it is unbound once", device_unbind(dev[0]), -ENODEV);
    for (int i = 1; i < TEST_NODES; i++) {
        device_unbind(dev[i]);
    }
    TEST_ASSERT_EQ("remove runs for each", removes, TEST_NODES);
    timer_fired = 0;
    sched_sleep_ms(50);
    TEST_ASSERT("no timer outlives its device", !timer_fired);

    // a probe that fails gives back what it had taken
    unsigned long slab = slab_get_used();
    unsigned long pages = pmm_get_free_pages();
    probes = nr_undone = 0;
    fail_at = 2;
    TEST_ASSERT_EQ("one of four fails", driver_probe(&test_driver), TEST_NODES - 1);
    fail_at = -1;
    TEST_ASSERT("it is left without a driver", !dev[2]->driver && dev[2]->nr_resources == 0);
    TEST_ASSERT("and without its line", !irq_claimed(TEST_IRQ_BASE + 2));
    TEST_ASSERT_EQ("remove is not for a failed probe", removes, TEST_NODES);
    for (int i = 0; i < TEST_NODES; i++) {
        device_unbind(dev[i]);
    }
    TEST_ASSERT_EQ("no memory is lost", slab_get_used(), slab);
    TEST_ASSERT_EQ("nor pages", pmm_get_free_pages(), pages);

    static const struct device_driver greedy = {.name = "test-greedy", .probe = greedy_probe};
    nr_undone = 0;
    TEST_ASSERT_EQ("one resource too many is refused", device_bind(dev[0], &greedy), -ENOMEM);
    TEST_ASSERT_EQ("and the rest are released", nr_undone, DEVICE_MAX_RESOURCES);
}

#ifdef CONFIG_SMP
    #define WAIT_SGI 7

static volatile int handler_entered;
static volatile int handler_left;

static irq_result_t slow_handler(void *ctx)
{
    (void)ctx;
    handler_entered = 1;
    timer_sleep_ms(20);
    handler_left = 1;
    return IRQ_HANDLED;
}

static void test_free_waits(void)
{
    unsigned long flags = irq_save();
    int other = cpu_id() == 0 ? 1 : 0;
    TEST_ASSERT_EQ("claim a line", request_irq(WAIT_SGI, slow_handler, NULL, "test-slow"), 0);
    gic_send_sgi(other, WAIT_SGI);
    for (int i = 0; i < 1000 && !handler_entered; i++) {
        timer_sleep_ms(1);
    }
    int entered = handler_entered;
    free_irq(WAIT_SGI);
    int left = handler_left;
    irq_restore(flags);
    TEST_ASSERT("its handler runs on another core", entered);
    TEST_ASSERT("free_irq returns after the handler does", left);
}
#endif

// The lines of /proc/interrupts, without their counts: those of a line in use only grow.
static void read_lines(char *out, size_t size)
{
    size_t at = 0;
    for (unsigned int irq = 0; irq < IRQ_MAX && at < size; irq++) {
        const struct irq_desc *desc = irq_get_desc(irq);
        if (desc->handler) {
            at += (size_t)snprintf(out + at, size - at, "%u %s %p\n", irq, desc->name, desc->ctx);
        }
    }
}

static int read_text(const char *path, char *out, size_t size)
{
    memset(out, 0, size);
    int fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        return fd;
    }
    int n = vfs_read(fd, out, size - 1);
    vfs_close(fd);
    return n;
}

static void drop_file(const char *path)
{
    int fd = vfs_open(path, O_RDONLY);
    if (fd >= 0) {
        pagecache_invalidate(vfs_test_file_at(fd)->node);
        vfs_close(fd);
    }
}

static int dev_dir_users(void)
{
    int err;
    struct vfs_vnode *dir = vfs_resolve_path("/dev", NULL, &err);
    int users = dir ? dir->refcount.counter - 1 : 0;
    vfs_vnode_put(dir);
    return users;
}

// The card under the root filesystem loses its driver and gets it back.
static void test_sd_rebind(void)
{
    static char lines[2][512], mem[2][256], file[2][64];
    struct device *dev = device_find("bcm2711-emmc2", 0);
    dev = dev ? dev : device_find("bcm2835-sdhci", 0);
    TEST_ASSERT("the card has a driver", dev != NULL);
    if (!dev) {
        return;
    }
    const struct device_driver *drv = dev->driver;
    struct stat st;

    TEST_ASSERT("setup: read a file", read_text("/README.md", file[0], sizeof(file[0])) > 0);
    int fd = vfs_open("/README.md", O_RDONLY);
    drop_file("/README.md");
    pagecache_drop_device(block_device_lookup("sd0"));
    read_lines(lines[0], sizeof(lines[0]));
    read_text("/proc/meminfo", mem[0], sizeof(mem[0]));
    unsigned long slab = slab_get_used();
    unsigned long pages = pmm_get_free_pages();

    int root_refs = dev_dir_users();

    TEST_ASSERT_EQ("unbind the card's driver", device_unbind(dev), 0);
    TEST_ASSERT_EQ("/dev loses one user", dev_dir_users(), root_refs - 1);
    TEST_ASSERT("its device is gone", block_device_lookup("sd0") == NULL);
    TEST_ASSERT_EQ("and its node", vfs_stat("/dev/sd0", &st), -ENOENT);
    read_lines(lines[1], sizeof(lines[1]));
    TEST_ASSERT("and its interrupt line", strstr(lines[0], " sd ") && !strstr(lines[1], " sd "));
    char byte;
    TEST_ASSERT("a file read fails", vfs_read(fd, &byte, 1) < 0);

    TEST_ASSERT_EQ("bind it again", device_bind(dev, drv), 0);
    read_lines(lines[1], sizeof(lines[1]));
    TEST_ASSERT("the same lines are claimed", strcmp(lines[0], lines[1]) == 0);
    TEST_ASSERT_EQ("the same slab memory is used", slab_get_used(), slab);
    TEST_ASSERT_EQ("the same pages are free", pmm_get_free_pages(), pages);
    TEST_ASSERT_EQ("/dev has as many users", dev_dir_users(), root_refs);
    read_text("/proc/meminfo", mem[1], sizeof(mem[1]));
    TEST_ASSERT("meminfo reads the same", mem[0][0] && strcmp(mem[0], mem[1]) == 0);

    TEST_ASSERT_EQ("the open file reads", vfs_read(fd, &byte, 1), 1);
    vfs_close(fd);
    read_text("/README.md", file[1], sizeof(file[1]));
    TEST_ASSERT("and has its bytes", strcmp(file[0], file[1]) == 0);
    TEST_ASSERT_EQ("the device node is back", vfs_stat("/dev/sd0", &st), 0);
}

void test_device(void)
{
    TEST_SUITE_BEGIN("Devices");

    test_instances();
#ifdef CONFIG_SMP
    test_free_waits();
#endif

    struct device *uart = device_find("pl011-uart", 0);
    TEST_ASSERT("the console has a driver", uart != NULL);
    if (uart) {
        TEST_ASSERT_EQ("one without remove stays bound", device_unbind(uart), -ENOTSUP);
        TEST_ASSERT("a device found before the MMU was on has its name",
                    strcmp(device_name(uart), "serial@7e201000") == 0);
        TEST_ASSERT("its registers and line are on record", uart->nr_resources == 2);
    }
    static const struct device_driver i2c = {
        .name = "test-i2c", .compatible = "brcm,bcm2835-i2c", .probe = greedy_probe};
    nr_undone = 0;
    TEST_ASSERT("disabled nodes are there", fdt_find_node_by_compatible(i2c.compatible) != NULL);
    TEST_ASSERT("but are not probed", driver_probe(&i2c) == 0 && nr_undone == 0);

    test_sd_rebind();

    TEST_SUITE_END("Devices");
}
