/*
 * device.h - Devicetree-driven driver model: registration by boot phase, probing, resources.
 */

#ifndef PERSPICUA_DRIVER_DEVICE_H
#define PERSPICUA_DRIVER_DEVICE_H

#include <stddef.h>
#include <stdint.h>

#include "arch/irq.h"
#include "core/ktimer.h"
#include "devicetree/fdt.h"

struct device_driver;

enum devres_type {
    DEVRES_MMIO,
    DEVRES_IRQ,
    DEVRES_MEMORY,
    DEVRES_TIMER,
    DEVRES_ACTION,
};

/*
 * struct devres - One thing a device holds, and what it takes to give it back.
 */
struct devres {
    enum devres_type type;
    union {
        struct {
            uintptr_t base;
            size_t size;
        } mmio;
        unsigned int irq;
        void *memory;
        struct ktimer *timer;
        struct {
            void (*undo)(void *arg);
            void *arg;
        } action;
    };
};

// In the device rather than allocated: the core drivers probe before there is an allocator.
#define DEVICE_MAX_RESOURCES 8

/*
 * struct device - A devicetree node a driver has been offered. Never freed.
 */
struct device {
    const uint32_t *fdt_node;
    const struct device_driver *driver; // NULL while no driver is bound
    void *priv;                         // the bound driver's
    struct devres resources[DEVICE_MAX_RESOURCES];
    int nr_resources;
    struct device *next;
};

/*
 * struct device_driver - remove undoes what probe did to the hardware and to the rest of the
 * kernel. What probe took through devm_* calls is released for it, last first, after remove
 * returns or when probe fails. A driver without remove cannot be unbound.
 */
struct device_driver {
    const char *name;
    const char *compatible;
    int (*probe)(struct device *dev);
    void (*remove)(struct device *dev);
};

// Registers a driver for one boot phase, through a linker section per phase.
#define CORE_DRIVER(_name) \
    static const struct device_driver _name __attribute__((used, section(".drivers.core")))

#define DEVICE_DRIVER(_name) \
    static const struct device_driver _name __attribute__((used, section(".drivers.device")))

#define IRQ_DRIVER(_name) \
    static const struct device_driver _name __attribute__((used, section(".drivers.irq")))

// Probes every driver registered for that phase; main.c calls each at its stage.
void driver_probe_core(void);
void driver_probe_irqs(void);
void driver_probe_devices(void);

// Offers the driver every enabled node it is compatible with that has no driver. Returns how many
// it took.
int driver_probe(const struct device_driver *drv);

// -EBUSY if dev has a driver, or what probe returned.
int device_bind(struct device *dev, const struct device_driver *drv);

// -ENODEV if dev has no driver, -ENOTSUP if its driver has no remove.
int device_unbind(struct device *dev);

// The index-th device the named driver is bound to, or NULL.
struct device *device_find(const char *driver_name, int index);

// The node's name in the devicetree, such as "mmc@7e340000".
const char *device_name(const struct device *dev);

// Follows the devicetree to its address under the MMU, offset bytes from where it was.
void device_rebase_nodes(uintptr_t offset);

// A node's index-th reg entry as a mapped address, or 0; size may be NULL.
uintptr_t device_reg_base(const uint32_t *fdt_node, int index, size_t *size);

// A node's index-th interrupt as a GIC ID, or 0.
unsigned int device_irq(const uint32_t *fdt_node, int index);

/*
 * The calls below take something for as long as dev has this driver. Only probe makes them, and
 * the driver never releases what they return.
 */

// The mapped address of the index-th reg entry, or 0.
uintptr_t devm_get_io_base(struct device *dev, int index);

// Claims and enables an interrupt line. ctx is passed to the handler.
int devm_request_irq(struct device *dev, unsigned int irq, irq_handler_t handler, void *ctx,
                     const char *name);

// Zeroed memory, up to the slab allocator's largest size, or NULL.
void *devm_alloc(struct device *dev, size_t size);

// Initialises a timer that is cancelled, and its callback waited for, on release.
int devm_timer_init(struct device *dev, struct ktimer *timer, ktimer_fn_t fn, void *arg);

// Calls undo(arg) on release.
int devm_add_action(struct device *dev, void (*undo)(void *arg), void *arg);

#endif // PERSPICUA_DRIVER_DEVICE_H
