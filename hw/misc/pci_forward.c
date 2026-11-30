/*
 * A PCI device whose registers live in another program.
 *
 * Every read and write of its BARs is sent over a Unix socket and answered by
 * the program on the other end; a second connection lets that program raise
 * and lower the device's interrupt.  The other program reaches guest memory by
 * mapping the same file the guest's RAM is backed by.  This is the shape a
 * real card behind a user-space PCI driver would be forwarded in.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pci_bridge.h"
#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#endif
#include "hw/core/qdev-properties.h"
#include "qom/object.h"
#include <sys/socket.h>
#include <sys/un.h>

#define TYPE_PCI_FORWARD "pci-forward"
OBJECT_DECLARE_SIMPLE_TYPE(PCIForwardState, PCI_FORWARD)

typedef struct PCIForwardBar {
    PCIForwardState *dev;
    int index;
    MemoryRegion mr;
} PCIForwardBar;

struct PCIForwardState {
    PCIDevice pdev;
    char *path;
    int io_fd, irq_fd;
    PCIForwardBar bar[6];       /* by the card's BAR number */
    /* Overrides of the card's own IDs (0: the card's, from the server's description). */
    uint16_t device_id, subsys_vendor_id, subsys_id;
    uint8_t revision;
    /* BARs (bit n: the card's BAR n) the guest reaches directly, mapped from the Jacket driver, instead of
     * each access going over the socket. direct-wc: map them write-combined. */
    uint32_t direct_bars;
    bool direct_wc;
    bool posted_writes;         /* the server takes writes without answering them */
#ifdef __APPLE__
    io_connect_t jk_conn;
#endif
};

/* One request, one reply, both little-endian. */
struct QEMU_PACKED fwd_req {
    uint8_t op;      /* 0 read, 1 write, 2 link (addr: target gen, value: retrain; reply: gen now),
                      * 3 describe (reply: struct fwd_desc, not a u64), 4 posted write (no reply) */
    uint8_t bar;
    uint8_t size;
    uint8_t pad[5];
    uint64_t addr;
    uint64_t value;
};

/* The card, as the server describes it: any vendor, any layout. */
struct QEMU_PACKED fwd_desc {
    uint16_t vendor, device, subsys_vendor, subsys;
    uint32_t class_code;     /* base << 16 | sub << 8 | programming interface */
    uint8_t revision;
    uint8_t features;        /* bit 0: the server takes posted writes (op 4) */
    uint8_t pad[2];
    uint64_t bar_size[6];    /* 0: no BAR here (or the upper half of a 64-bit one) */
    uint32_t bar_flags[6];   /* the BAR register's low bits: 1 I/O, 4 64-bit, 8 prefetchable */
};

static bool xfer(int fd, void *buf, size_t len, bool out)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = out ? write(fd, p, len) : read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

static uint64_t forward(PCIForwardBar *b, int op, hwaddr addr, uint64_t val,
                        unsigned size)
{
    struct fwd_req req = { .op = op, .bar = b->index, .size = size,
                           .addr = cpu_to_le64(addr), .value = cpu_to_le64(val) };
    uint64_t reply = 0;

    if (!xfer(b->dev->io_fd, &req, sizeof(req), true) ||
        !xfer(b->dev->io_fd, &reply, sizeof(reply), false)) {
        return ~0ULL;   /* what a bus returns when nothing answers */
    }
    return le64_to_cpu(reply);
}

static uint64_t fwd_read(void *opaque, hwaddr addr, unsigned size)
{
    return forward(opaque, 0, addr, 0, size);
}

static void fwd_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    PCIForwardBar *b = opaque;

    if (b->dev->posted_writes) {
        /* Posted, as PCIe writes are: the server does them in order, and a later read waits behind them on
         * the same socket. The vCPU does not wait for the round trip. */
        struct fwd_req req = { .op = 4, .bar = b->index, .size = size,
                               .addr = cpu_to_le64(addr), .value = cpu_to_le64(val) };
        xfer(b->dev->io_fd, &req, sizeof(req), true);
        return;
    }
    forward(opaque, 1, addr, val, size);
}

static const MemoryRegionOps fwd_ops = {
    .read = fwd_read,
    .write = fwd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* The other program writes one byte per change: 1 raises the line, 0 lowers it. */
static void fwd_irq_ready(void *opaque)
{
    PCIForwardState *s = opaque;
    uint8_t level;

    if (read(s->irq_fd, &level, 1) != 1) {
        qemu_set_fd_handler(s->irq_fd, NULL, NULL, NULL);
        return;
    }
    pci_set_irq(&s->pdev, level ? 1 : 0);
}

static int fwd_connect(const char *path, Error **errp)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        error_setg_errno(errp, errno, "pci-forward: cannot connect to %s", path);
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}

#ifdef __APPLE__
/*
 * Map one of the card's BARs into this process through the Jacket driver (macOS), as its second client:
 * while Jacket serve holds the card, the driver lets another program map BARs and nothing else. The memory
 * then becomes a RAM-device region, which HVF maps into the guest (read/write, never executable).
 */
static void *jk_map_bar(PCIForwardState *s, int bar, uint64_t size, Error **errp)
{
    if (!s->jk_conn) {
        CFMutableDictionaryRef match = IOServiceMatching("IOUserService");
        CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(props, CFSTR("IOUserClass"), CFSTR("JacketPCI"));
        CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), props);
        CFRelease(props);
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (!svc) {
            error_setg(errp, "pci-forward: no card bound by the Jacket driver");
            return NULL;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &s->jk_conn);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS) {
            error_setg(errp, "pci-forward: opening the Jacket driver: 0x%x", kr);
            return NULL;
        }
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t got = 0;
    uint32_t type = (s->direct_wc ? 0x200u : 0x100u) + bar;
    kern_return_t kr = IOConnectMapMemory64(s->jk_conn, type, mach_task_self(), &addr, &got,
                                            kIOMapAnywhere);
    if (kr != KERN_SUCCESS || got < size) {
        error_setg(errp, "pci-forward: mapping BAR %d: 0x%x (%llu of %llu bytes)", bar, kr,
                   (unsigned long long)got, (unsigned long long)size);
        return NULL;
    }
    return (void *)(uintptr_t)addr;
}
#endif

static void fwd_realize(PCIDevice *pdev, Error **errp)
{
    PCIForwardState *s = PCI_FORWARD(pdev);
    struct fwd_desc d;

    if (!s->path) {
        error_setg(errp, "pci-forward: the 'socket' property is required");
        return;
    }
    s->io_fd = fwd_connect(s->path, errp);
    if (s->io_fd < 0) {
        return;
    }
    s->irq_fd = fwd_connect(s->path, errp);
    if (s->irq_fd < 0) {
        return;
    }
    qemu_set_fd_handler(s->irq_fd, fwd_irq_ready, NULL, s);

    /* What the card is: IDs, class and BAR layout, from the server (the real card's). */
    struct fwd_req q = { .op = 3 };
    if (!xfer(s->io_fd, &q, sizeof(q), true) || !xfer(s->io_fd, &d, sizeof(d), false)) {
        error_setg(errp, "pci-forward: the server did not describe the card");
        return;
    }
    pci_config_set_vendor_id(pdev->config, le16_to_cpu(d.vendor));
    pci_config_set_device_id(pdev->config, le16_to_cpu(d.device));
    pci_config_set_revision(pdev->config, d.revision);
    s->posted_writes = d.features & 1;
    pci_config_set_class(pdev->config, le32_to_cpu(d.class_code) >> 8);
    pci_config_set_prog_interface(pdev->config, le32_to_cpu(d.class_code) & 0xff);
    pci_set_word(pdev->config + PCI_SUBSYSTEM_VENDOR_ID, le16_to_cpu(d.subsys_vendor));
    pci_set_word(pdev->config + PCI_SUBSYSTEM_ID, le16_to_cpu(d.subsys));

    pci_config_set_interrupt_pin(pdev->config, 1);
    /* Behind a PCIe port, be a PCIe endpoint with the card's own link capability (Gen4 x16), so the
     * guest's driver finds a PCIe port above the card and can learn the host's speed. */
    if (pci_is_express(pdev)) {
        if (pcie_endpoint_cap_init(pdev, 0x80) < 0) {
            error_setg(errp, "pci-forward: PCIe capability");
            return;
        }
        pcie_cap_fill_link_ep_usp(pdev, QEMU_PCI_EXP_LNK_X16, QEMU_PCI_EXP_LNK_16GT, false);
    }
    if (s->device_id) {
        pci_config_set_device_id(pdev->config, s->device_id);
    }
    if (s->revision) {
        pci_config_set_revision(pdev->config, s->revision);
    }
    if (s->subsys_vendor_id || s->subsys_id) {
        pci_set_word(pdev->config + PCI_SUBSYSTEM_VENDOR_ID, s->subsys_vendor_id);
        pci_set_word(pdev->config + PCI_SUBSYSTEM_ID, s->subsys_id);
    }
    for (int i = 0; i < 6; i++) {
        uint64_t size = le64_to_cpu(d.bar_size[i]);
        uint32_t flags = le32_to_cpu(d.bar_flags[i]);
        if (!size || (flags & PCI_BASE_ADDRESS_SPACE_IO)) {
            continue;   /* no BAR, or I/O space (not forwarded) */
        }
        g_autofree char *name = g_strdup_printf("pci-forward-bar%d", i);
        s->bar[i].dev = s;
        s->bar[i].index = i;
        if (s->direct_bars & (1u << i)) {
#ifdef __APPLE__
            void *ptr = jk_map_bar(s, i, size, errp);
            if (!ptr) {
                return;
            }
            memory_region_init_ram_device_ptr(&s->bar[i].mr, OBJECT(s), name, size, ptr);
#else
            error_setg(errp, "pci-forward: direct-bars needs macOS");
            return;
#endif
        } else {
            memory_region_init_io(&s->bar[i].mr, OBJECT(s), &fwd_ops, &s->bar[i], name, size);
        }
        pci_register_bar(pdev, i, PCI_BASE_ADDRESS_SPACE_MEMORY |
                         (flags & PCI_BASE_ADDRESS_MEM_TYPE_64) | (flags & PCI_BASE_ADDRESS_MEM_PREFETCH),
                         &s->bar[i].mr);
    }
}

static void fwd_exit(PCIDevice *pdev)
{
    PCIForwardState *s = PCI_FORWARD(pdev);

    if (pci_is_express(pdev)) {
        pcie_cap_exit(pdev);
    }
#ifdef __APPLE__
    if (s->jk_conn) {
        IOServiceClose(s->jk_conn);     /* the mappings go with the connection */
        s->jk_conn = 0;
    }
#endif
    qemu_set_fd_handler(s->irq_fd, NULL, NULL, NULL);
    close(s->irq_fd);
    close(s->io_fd);
}

/*
 * jacket-root-port: a pcie-root-port whose link requests reach the real link. When the guest's driver
 * sets the target speed (Link Control 2) and then Retrain Link (Link Control) on this port, as NVIDIA's
 * driver does to change the card's PCIe generation, the request goes over the pci-forward socket of the
 * card behind the port; the other end retrains the real link (on the eGPU box's bridge) and answers with
 * the speed reached, which this port then shows in its Link Status.
 */
#define TYPE_JACKET_ROOT_PORT "jacket-root-port"
static void (*jk_parent_write)(PCIDevice *d, uint32_t addr, uint32_t val, int len);

static void jk_rp_write_config(PCIDevice *d, uint32_t addr, uint32_t val, int len)
{
    uint32_t lnkctl = d->exp.exp_cap + PCI_EXP_LNKCTL;
    bool retrain = addr <= lnkctl && lnkctl < addr + len &&
                   ((val >> ((lnkctl - addr) * 8)) & PCI_EXP_LNKCTL_RL);

    jk_parent_write(d, addr, val, len);
    if (!retrain) {
        return;
    }
    PCIBus *sec = pci_bridge_get_sec_bus(PCI_BRIDGE(d));
    PCIDevice *child = sec ? sec->devices[0] : NULL;
    if (!child || !object_dynamic_cast(OBJECT(child), TYPE_PCI_FORWARD)) {
        return;
    }
    PCIForwardState *s = PCI_FORWARD(child);
    uint8_t *cfg = d->config + d->exp.exp_cap;
    unsigned target = pci_get_word(cfg + PCI_EXP_LNKCTL2) & PCI_EXP_LNKCTL2_TLS;
    struct fwd_req req = { .op = 2, .addr = cpu_to_le64(target), .value = cpu_to_le64(1) };
    uint64_t now = 0;
    if (!xfer(s->io_fd, &req, sizeof(req), true) || !xfer(s->io_fd, &now, sizeof(now), false)) {
        return;
    }
    now = le64_to_cpu(now);
    /* Retrain Link reads as 0; Link Status shows the speed the real link reached. */
    pci_set_word(cfg + PCI_EXP_LNKCTL, pci_get_word(cfg + PCI_EXP_LNKCTL) & ~PCI_EXP_LNKCTL_RL);
    if (now >= 1 && now <= 6) {
        uint16_t sta = pci_get_word(cfg + PCI_EXP_LNKSTA);
        pci_set_word(cfg + PCI_EXP_LNKSTA, (sta & ~(PCI_EXP_LNKSTA_CLS | PCI_EXP_LNKSTA_LT)) | now);
    }
}

static void jk_rp_class_init(ObjectClass *class, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);
    jk_parent_write = k->config_write;
    k->config_write = jk_rp_write_config;
}

static const Property fwd_properties[] = {
    DEFINE_PROP_STRING("socket", PCIForwardState, path),
    DEFINE_PROP_UINT16("device-id", PCIForwardState, device_id, 0),
    DEFINE_PROP_UINT16("subsystem-vendor-id", PCIForwardState, subsys_vendor_id, 0),
    DEFINE_PROP_UINT16("subsystem-id", PCIForwardState, subsys_id, 0),
    DEFINE_PROP_UINT8("revision", PCIForwardState, revision, 0),
    DEFINE_PROP_UINT32("direct-bars", PCIForwardState, direct_bars, 0),
    DEFINE_PROP_BOOL("direct-wc", PCIForwardState, direct_wc, false),
};

/* A hybrid device is conventional PCI unless it says otherwise before it is registered (as virtio-pci
 * does): on a PCIe bus (behind a root port), become express so the endpoint capability fits. */
static DeviceRealize fwd_parent_dc_realize;

static void fwd_dc_realize(DeviceState *qdev, Error **errp)
{
    PCIDevice *pdev = PCI_DEVICE(qdev);
    if (pci_bus_is_express(PCI_BUS(qdev_get_parent_bus(qdev)))) {
        pdev->cap_present |= QEMU_PCI_CAP_EXPRESS;
    }
    fwd_parent_dc_realize(qdev, errp);
}

static void fwd_class_init(ObjectClass *class, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(class);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);

    k->realize = fwd_realize;
    k->exit = fwd_exit;
    /* IDs, class and BARs come from the card itself, at realize (the server's description). */
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    device_class_set_props(dc, fwd_properties);
    device_class_set_parent_realize(dc, fwd_dc_realize, &fwd_parent_dc_realize);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo fwd_types[] = {
    {
        .name          = TYPE_JACKET_ROOT_PORT,
        .parent        = "pcie-root-port",
        .class_init    = jk_rp_class_init,
    },
    {
        .name          = TYPE_PCI_FORWARD,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(PCIForwardState),
        .class_init    = fwd_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { INTERFACE_PCIE_DEVICE },          /* express when on a PCIe bus (a root port) */
            { },
        },
    },
};

DEFINE_TYPES(fwd_types)
