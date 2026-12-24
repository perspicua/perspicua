/*
 * device.c - Devices and their drivers: devicetree probing, binding, and what each device holds.
 */

#include "driver/device.h"

#include <stddef.h>
#include <stdint.h>

#include "stdio.h"
#include "string.h"

#include "uapi/errno.h"

#include "core/mutex.h"
#include "driver/gic.h"
#include "mm/addr.h"
#include "mm/slab.h"
#include "panic.h"

// Bus addresses the DTB uses: the ARM-local block at 0x40000000, and the VideoCore's 0x7E window.
#define ARM_LOCAL_BUS_BASE  0x40000000UL
#define ARM_LOCAL_BUS_END   0x41000000UL
#define ARM_LOCAL_PHYS_BASE 0xFF800000UL
#define VC_PERIPH_PHYS_BASE 0xFE000000UL

extern struct device_driver __drivers_core_start[];
extern struct device_driver __drivers_core_end[];

extern struct device_driver __drivers_irq_start[];
extern struct device_driver __drivers_irq_end[];

extern struct device_driver __drivers_device_start[];
extern struct device_driver __drivers_device_end[];

// Serialises binding once the scheduler runs; the boot probes are alone on the boot core.
static struct kmutex device_mutex = KMUTEX_INIT;
static struct device *devices;

// The core drivers' devices, made before there is an allocator.
static struct device early_devices[16];
static size_t nr_early_devices;
static int slab_ready;

const char *device_name(const struct device *dev)
{
    return (const char *)(dev->fdt_node + 1);
}

struct device *device_find(const char *driver_name, int index)
{
    for (struct device *d = devices; d; d = d->next) {
        if (d->driver && strcmp(d->driver->name, driver_name) == 0 && index-- == 0) {
            return d;
        }
    }
    return NULL;
}

void device_rebase_nodes(uintptr_t offset)
{
    for (struct device *d = devices; d; d = d->next) {
        d->fdt_node = (const uint32_t *)((uintptr_t)d->fdt_node + offset);
    }
}

static struct device *device_for_node(const uint32_t *node)
{
    struct device **end = &devices;
    for (; *end; end = &(*end)->next) {
        if ((*end)->fdt_node == node) {
            return *end;
        }
    }

    struct device *dev = NULL;
    if (slab_ready) {
        dev = slab_alloc(sizeof(*dev));
    } else if (nr_early_devices < sizeof(early_devices) / sizeof(early_devices[0])) {
        dev = &early_devices[nr_early_devices++];
    }
    if (dev) {
        memset(dev, 0, sizeof(*dev));
        dev->fdt_node = node;
        *end = dev;
    }
    return dev;
}

static void release_resource(const struct devres *res)
{
    switch (res->type) {
        case DEVRES_MMIO:
            break; // The linear map covers every peripheral, so there is no mapping to remove.
        case DEVRES_IRQ:
            if (gic_ready()) {
                gic_disable_irq(res->irq);
            }
            free_irq(res->irq);
            break;
        case DEVRES_MEMORY:
            slab_free(res->memory);
            break;
        case DEVRES_TIMER:
            ktimer_cancel(res->timer);
            break;
        case DEVRES_ACTION:
            res->action.undo(res->action.arg);
            break;
    }
}

// Newest first, as a later resource may use an earlier one.
static void detach_driver(struct device *dev)
{
    while (dev->nr_resources > 0) {
        release_resource(&dev->resources[--dev->nr_resources]);
    }
    dev->priv = NULL;
    dev->driver = NULL;
}

static int attach_driver(struct device *dev, const struct device_driver *drv)
{
    if (dev->driver) {
        return -EBUSY;
    }
    dev->driver = drv;
    int err = drv->probe(dev);
    if (err != 0) {
        detach_driver(dev);
    }
    return err;
}

static int node_enabled(const uint32_t *node)
{
    struct fdt_property status;
    if (fdt_get_property(node, "status", &status) != 0) {
        return 1;
    }
    return strcmp(status.value, "okay") == 0 || strcmp(status.value, "ok") == 0;
}

static int probe_nodes(const struct device_driver *drv)
{
    int taken = 0;
    const uint32_t *node = NULL;
    while ((node = fdt_next_node_by_compatible(node, drv->compatible))) {
        if (!node_enabled(node)) {
            continue;
        }
        struct device *dev = device_for_node(node);
        if (!dev) {
            pr_err("driver: %s: no memory for a device\n", drv->name);
            break;
        }
        if (dev->driver) {
            continue;
        }

        int err = attach_driver(dev, drv);
        // ENOENT: not my hardware. EEXIST: the driver runs one device, and has it.
        if (err != 0 && err != -ENOENT && err != -EEXIST) {
            pr_err("driver: %s probe of %s failed with error %d\n", drv->name, device_name(dev),
                   err);
        } else if (err == 0) {
            pr_info("driver: %s probed %s successfully\n", drv->name, device_name(dev));
            taken++;
        }
    }
    return taken;
}

static void probe_driver_list(struct device_driver *start, struct device_driver *end)
{
    for (struct device_driver *drv = start; drv < end; drv++) {
        if (drv->compatible && drv->probe) {
            probe_nodes(drv);
        }
    }
}

int driver_probe(const struct device_driver *drv)
{
    kmutex_lock(&device_mutex);
    int taken = probe_nodes(drv);
    kmutex_unlock(&device_mutex);
    return taken;
}

int device_bind(struct device *dev, const struct device_driver *drv)
{
    kmutex_lock(&device_mutex);
    int err = attach_driver(dev, drv);
    kmutex_unlock(&device_mutex);
    return err;
}

int device_unbind(struct device *dev)
{
    int err = 0;
    kmutex_lock(&device_mutex);
    if (!dev->driver) {
        err = -ENODEV;
    } else if (!dev->driver->remove) {
        err = -ENOTSUP;
    } else {
        dev->driver->remove(dev);
        detach_driver(dev);
    }
    kmutex_unlock(&device_mutex);
    return err;
}

void driver_probe_core(void)
{
    pr_info("driver: probing CORE level drivers...\n");
    probe_driver_list(__drivers_core_start, __drivers_core_end);
}

void driver_probe_irqs(void)
{
    pr_info("driver: probing IRQ level drivers...\n");
    slab_ready = 1;
    probe_driver_list(__drivers_irq_start, __drivers_irq_end);
}

void driver_probe_devices(void)
{
    pr_info("driver: probing DEVICE level drivers...\n");
    probe_driver_list(__drivers_device_start, __drivers_device_end);
}

uintptr_t device_reg_base(const uint32_t *fdt_node, int index, size_t *size)
{
    if (!fdt_node) {
        return 0;
    }

    struct fdt_property reg_prop;
    if (fdt_get_property(fdt_node, "reg", &reg_prop) != 0) {
        return 0;
    }

    const uint32_t *reg_data = (const uint32_t *)reg_prop.value;

    // The parent's #address-cells and #size-cells size each reg entry; 1 each when absent.
    uint32_t address_cells = 1;
    uint32_t size_cells = 1;

    const uint32_t *parent = fdt_get_parent_node(fdt_node);
    if (parent) {
        struct fdt_property ac_prop;
        if (fdt_get_property(parent, "#address-cells", &ac_prop) == 0) {
            address_cells = fdt32_to_cpu(*(const uint32_t *)ac_prop.value);
        }

        struct fdt_property sc_prop;
        if (fdt_get_property(parent, "#size-cells", &sc_prop) == 0) {
            size_cells = fdt32_to_cpu(*(const uint32_t *)sc_prop.value);
        }
    }

    uint32_t entry_cells = address_cells + size_cells;
    uint32_t offset = index * entry_cells;

    if ((offset + entry_cells) * 4 > reg_prop.size) {
        return 0;
    }
    if (size) {
        *size = size_cells ? fdt32_to_cpu(reg_data[offset + entry_cells - 1]) : 0;
    }

    uint64_t phys_base = 0;
    if (address_cells == 1) {
        phys_base = fdt32_to_cpu(reg_data[offset]);
    } else if (address_cells == 2) {
        phys_base =
            ((uint64_t)fdt32_to_cpu(reg_data[offset]) << 32) | fdt32_to_cpu(reg_data[offset + 1]);
    } else {
        return 0; // Unsupported #address-cells size
    }

    if (phys_base >= ARM_LOCAL_BUS_BASE && phys_base < ARM_LOCAL_BUS_END) {
        phys_base = (phys_base & 0x00FFFFFF) | ARM_LOCAL_PHYS_BASE;
    } else if (phys_base < BCM2711_PERIPH_BASE) {
        phys_base = (phys_base & 0x01FFFFFF) | VC_PERIPH_PHYS_BASE;
    }

    return P2V((uintptr_t)phys_base);
}

unsigned int device_irq(const uint32_t *fdt_node, int index)
{
    if (!fdt_node) {
        return 0;
    }

    struct fdt_property irq_prop;
    if (fdt_get_property(fdt_node, "interrupts", &irq_prop) != 0) {
        return 0;
    }

    const uint32_t *irq_data = (const uint32_t *)irq_prop.value;

    // GIC bindings: type, number, flags. SPIs are numbered from GIC ID 32, PPIs from 16.
    if ((uint32_t)(index * 3 + 2) * 4 > irq_prop.size) {
        return 0;
    }

    uint32_t type = fdt32_to_cpu(irq_data[index * 3]);
    uint32_t num = fdt32_to_cpu(irq_data[index * 3 + 1]);

    return type == 0 ? num + 32 : num + 16;
}

static int devres_add(struct device *dev, struct devres res)
{
    if (dev->nr_resources == DEVICE_MAX_RESOURCES) {
        pr_err("driver: %s holds too many resources\n", device_name(dev));
        return -ENOMEM;
    }
    dev->resources[dev->nr_resources++] = res;
    return 0;
}

uintptr_t devm_get_io_base(struct device *dev, int index)
{
    size_t size;
    uintptr_t base = device_reg_base(dev->fdt_node, index, &size);
    struct devres res = {.type = DEVRES_MMIO, .mmio = {.base = base, .size = size}};
    return base && devres_add(dev, res) == 0 ? base : 0;
}

int devm_request_irq(struct device *dev, unsigned int irq, irq_handler_t handler, void *ctx,
                     const char *name)
{
    int err = request_irq(irq, handler, ctx, name);
    if (err != 0) {
        return err;
    }
    err = devres_add(dev, (struct devres){.type = DEVRES_IRQ, .irq = irq});
    if (err != 0) {
        free_irq(irq);
        return err;
    }
    // The GIC's own probe enables what was claimed before it.
    if (gic_ready()) {
        gic_enable_irq(irq);
    }
    return 0;
}

void *devm_alloc(struct device *dev, size_t size)
{
    void *memory = slab_alloc(size);
    if (memory && devres_add(dev, (struct devres){.type = DEVRES_MEMORY, .memory = memory}) != 0) {
        slab_free(memory);
        return NULL;
    }
    if (memory) {
        memset(memory, 0, size);
    }
    return memory;
}

int devm_timer_init(struct device *dev, struct ktimer *timer, ktimer_fn_t fn, void *arg)
{
    ktimer_init(timer, fn, arg);
    return devres_add(dev, (struct devres){.type = DEVRES_TIMER, .timer = timer});
}

int devm_add_action(struct device *dev, void (*undo)(void *arg), void *arg)
{
    return devres_add(dev,
                      (struct devres){.type = DEVRES_ACTION, .action = {.undo = undo, .arg = arg}});
}
