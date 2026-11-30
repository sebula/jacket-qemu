#!/bin/sh
# Builds Jacket's QEMU: only the Arm (aarch64) system emulator, on macOS with Hypervisor.framework, user-mode
# networking, only the devices in configs/devices/aarch64-softmmu/jacket.mak (the virt machine, PCIe root ports,
# virtio, Jacket's devices), and no GUI, docs or tools. Output: build/qemu-system-aarch64.
#   ./jacket-build.sh [build-dir]        (default: build)
set -e
cd "$(dirname "$0")"
B=${1:-build}
mkdir -p "$B"
cd "$B"
[ -f build.ninja ] || ../configure \
  --target-list=aarch64-softmmu --enable-hvf --enable-slirp \
  --without-default-devices --with-devices-aarch64=jacket \
  --disable-pvg --disable-docs --disable-werror --disable-gtk --disable-sdl --disable-cocoa --disable-vnc \
  --disable-tools --disable-guest-agent --disable-capstone
ninja qemu-system-aarch64
ls -la qemu-system-aarch64
