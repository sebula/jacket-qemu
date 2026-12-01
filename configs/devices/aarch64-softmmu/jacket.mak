# Jacket's device set (configure --without-default-devices --with-devices-aarch64=jacket):
# the virt machine and what a Jacket GPU machine uses. Nothing here is specific to one GPU vendor: a card of
# any vendor reaches the guest through pci-forward (hw/misc, built with PCI) behind a PCIe root port.

CONFIG_ARM_VIRT=y           # the machine; it selects its own GIC, UART, RTC, PCIe host bridge, fw_cfg, virtio-mmio

CONFIG_PCIE_PORT=y          # pcie-root-port, and jacket-root-port built on it: the card's upstream port
CONFIG_VIRTIO_PCI=y         # virtio over PCI; also builds virtio-fs-mac (hw/virtio)
CONFIG_VIRTIO_NET=y         # the guest's network (user-mode networking: SSH for Jacket's commands)
CONFIG_VIRTIO_BLK=y         # the guest's disks: system, cloud-init seed, data
CONFIG_VIRTIO_9P=y          # the old Mac-folder share, kept as a fallback (SHAREFS=9p)
CONFIG_VIRTIO_BALLOON=y     # free page reporting: memory the guest no longer uses goes back to the Mac
