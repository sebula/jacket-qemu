# Jacket's QEMU

QEMU as used by [Jacket](https://sebula.com) to run a Linux machine with a real NVIDIA graphics card, connected
over Thunderbolt to an Apple silicon Mac, on Apple's Hypervisor framework.

This is upstream QEMU (see `README.rst`) with Jacket's changes as separate commits on the `jacket` branch, on top
of the release tag they were made for (now `v11.1.3`):

| Commit | What |
|---|---|
| hvf/arm: emulate MMIO accesses that come without a syndrome | device loads and stores the CPU reports without decoding information are emulated |
| hvf: map RAM-device regions without execute permission | device memory given straight to the guest is read/write only |
| physmem: `/dev/fd/<n>` memory backends | guest RAM from a descriptor another program made (macOS shared memory) |
| hw/misc: `pci-forward`, `jacket-root-port` | a PCI device answered by another program over a socket; a root port passing link retrains to it |
| hw/virtio: `virtio-fs-mac` | virtio-fs with its file server inside QEMU, so it works on macOS |

Build: `./jacket-build.sh` (macOS, Xcode command-line tools, ninja, meson, glib, pixman, libslirp). Only the
devices Jacket uses are built (`configs/devices/aarch64-softmmu/jacket.mak`: the virt machine, PCIe root ports,
virtio-pci with network, block and 9p, and Jacket's devices): 23 devices instead of 364, a 16 MB binary instead of
37 MB. None of them is tied to one GPU vendor.

Licence: GPL-2.0, as QEMU (see `COPYING` and `LICENSE`); Jacket's new files are GPL-2.0-or-later.
Copyright of Jacket's changes: Sebula Bilisim Teknolojileri Ltd. Sti.
