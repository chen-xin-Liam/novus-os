#!/usr/bin/env bash
# shellcheck source=../configs/host_paths.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/../configs/host_paths.sh"
#
# Novus OS - QEMU runner
#
# Boots the UEFI image (out/NOVUS.EFI) under QEMU with OVMF firmware and
# wires the guest serial port (COM1) to this terminal's stdio. The guest
# gets two vCPUs for the AB dual-core SMP boot (README part 2): vCPU 0 is
# the A core (BSP), vCPU 1 the B core (AP).
#
# Usage: scripts/run.sh [MEM]    (guest memory size, defaults to 4G)

set -euo pipefail

MEM="${1:-4G}"

# Always run from the repository root so relative paths are stable.
cd "$(dirname "$0")/.."

# Lay out the ESP and make sure a built image exists.
mkdir -p esp/EFI/BOOT out
if [ ! -f out/NOVUS.EFI ]; then
    echo "out/NOVUS.EFI not found. Run 'make' first." >&2
    exit 1
fi
cp out/NOVUS.EFI esp/EFI/BOOT/BOOTX64.EFI

# The live root is the system image, not a directory the kernel can read
# later: the boot stage reads SYSTEM.IMG off this ESP before it exits boot
# services. Copying only the EFI binary here left the kernel with no root,
# every file-manager/terminal path lookup failed, and the desktop showed
# "未检测到可用的文件系统" although the image existed in out/. Always stage
# the exact image this build produced, so a stale esp/ cannot make the
# symptom reappear.
if [ ! -f out/novus.img ]; then
    echo "out/novus.img not found. Run 'make' first." >&2
    exit 1
fi
cp out/novus.img esp/SYSTEM.IMG

# The installer template is optional for a live desktop, but carrying it
# keeps the "安装系统" entry working in a make run session too.
if [ -f out/esp-tpl.img ]; then
    cp out/esp-tpl.img esp/ESP.IMG
fi

# Stage the wallpaper package on the ESP so the live desktop shows a photo
# rather than a flat colour. The boot stage reads WPAPERS.PKG off the ESP
# before ExitBootServices; without it the loader falls back to a solid fill.
if [ -f out/wallpapers.pkg ]; then
    cp out/wallpapers.pkg esp/WPAPERS.PKG
else
    echo "warning: out/wallpapers.pkg not built; desktop will be a flat colour" >&2
fi

# Copy pristine OVMF non-volatile variables on first use only, so boot
# entries and firmware state persist across runs.
if [ ! -f out/OVMF_VARS.fd ]; then
    cp ${OVMF_VARS} out/OVMF_VARS.fd
fi

# Show a window when a display is available; otherwise run headless.
# Serial output on stdio is fully functional either way.
if [ -n "${DISPLAY:-}" ]; then
    DISPLAY_ARGS="-display gtk"
else
    DISPLAY_ARGS="-display none"
fi

# The vvfat drive is mounted read-write so the EFI application can
# persist state on the ESP if it wants to.
#
# Networking: QEMU's user-mode stack gives the guest DHCP (10.0.2.2), DNS
# (10.0.2.3) and NAT to the real internet, which is what the NCSI probe in
# drivers/net/net_ncsi.c needs to reach ncsi.novus-os.ryzn.pro.
#
# NIC models the kernel drives: e1000, e1000e, virtio-net-pci, rtl8139.
# Pick one with NOVUS_NIC, e.g.  NOVUS_NIC=virtio-net-pci make run
NIC="${NOVUS_NIC:-e1000}"
exec qemu-system-x86_64 -machine q35 -smp 2 -m "$MEM" \
    -drive if=pflash,format=raw,readonly=on,file=${OVMF_CODE} \
    -drive if=pflash,format=raw,file=out/OVMF_VARS.fd \
    -drive format=raw,file=fat:rw:esp \
    -serial stdio -no-reboot $DISPLAY_ARGS \
    -netdev user,id=novusnet -device "$NIC",netdev=novusnet
