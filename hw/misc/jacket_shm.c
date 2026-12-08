/*
 * jacket-shm: a PCI device whose one BAR is a host memory backend.
 *
 * Memory the guest and a program on the host both map: the guest through the device's BAR 2, the host through
 * the file the backend was made from (memory-backend-file, share=on).  What ivshmem-plain is, without the parts
 * of ivshmem that need a Linux host.  No registers, no interrupts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "system/hostmem.h"
#include "qom/object.h"

#define TYPE_JACKET_SHM "jacket-shm"
OBJECT_DECLARE_SIMPLE_TYPE(JacketShmState, JACKET_SHM)

struct JacketShmState {
    PCIDevice parent_obj;
    HostMemoryBackend *memdev;
};

static void jacket_shm_realize(PCIDevice *dev, Error **errp)
{
    JacketShmState *s = JACKET_SHM(dev);

    if (!s->memdev) {
        error_setg(errp, "jacket-shm needs memdev=<memory backend>");
        return;
    }
    if (host_memory_backend_is_mapped(s->memdev)) {
        error_setg(errp, "jacket-shm: the memory backend is already in use");
        return;
    }
    host_memory_backend_set_mapped(s->memdev, true);
    pci_register_bar(dev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_PREFETCH |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, host_memory_backend_get_memory(s->memdev));
}

static void jacket_shm_exit(PCIDevice *dev)
{
    JacketShmState *s = JACKET_SHM(dev);

    if (s->memdev) {
        host_memory_backend_set_mapped(s->memdev, false);
    }
}

static const Property jacket_shm_properties[] = {
    DEFINE_PROP_LINK("memdev", JacketShmState, memdev, TYPE_MEMORY_BACKEND, HostMemoryBackend *),
};

static void jacket_shm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = jacket_shm_realize;
    k->exit = jacket_shm_exit;
    k->vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    k->device_id = 0x1110;              /* ivshmem's, as this is its plain form */
    k->revision = 1;
    k->class_id = PCI_CLASS_MEMORY_RAM;
    device_class_set_props(dc, jacket_shm_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    dc->desc = "Memory shared with a program on the host";
}

static const TypeInfo jacket_shm_info = {
    .name = TYPE_JACKET_SHM,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(JacketShmState),
    .class_init = jacket_shm_class_init,
    .interfaces = (const InterfaceInfo[]) { { INTERFACE_CONVENTIONAL_PCI_DEVICE }, { } },
};

static void jacket_shm_register(void)
{
    type_register_static(&jacket_shm_info);
}
type_init(jacket_shm_register)
