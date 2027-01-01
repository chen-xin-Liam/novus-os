#!/usr/bin/env bash
# Unit gate for the separated driver layout and the public driver contract.
#
# Checks the directory skeleton, the public headers under include/novus/, the
# build module wiring, the probe declarations and the absence of legacy
# kernel/<driver>.* paths or forwarding headers. Runs on the host without QEMU.
set -euo pipefail

cd "$(dirname "$0")/../.."
HOSTCC="${HOSTCC:-cc}"
fail=0

ok()   { printf '[PASS] drivers.unit: %s\n' "$1"; }
bad()  { printf '[FAIL] drivers.unit: %s\n' "$1"; fail=$((fail + 1)); }

dirs=(
  drivers/usb/xhci drivers/usb/hid drivers/usb/ehci
  drivers/storage/ahci drivers/storage/nvme
  drivers/net drivers/gpu/drm drivers/audio
  include/novus
)
for d in "${dirs[@]}"; do
  if [ -d "$d" ]; then ok "directory $d"; else bad "missing directory $d"; fi
done

headers=(include/novus/driver.h include/novus/block.h include/novus/usb.h include/novus/drm.h)
for h in "${headers[@]}"; do
  if [ -f "$h" ]; then ok "public header $h"; else bad "missing public header $h"; fi
done

# Every driver translation unit must be in the kernel's pinned source list.
# drivers/reference/ is deliberately excluded: it is a standalone reference
# implementation (see drivers/reference/README.md) that is never linked into
# the image and is gated by its own host unit tests instead.
missing_src=0
while IFS= read -r src; do
  if ! grep -Fq "$src" Makefile; then
    bad "Makefile SRC is missing $src"
    missing_src=1
  fi
done < <(find drivers -path 'drivers/reference' -prune -o -name '*.c' -print | sort)
if [ "$missing_src" -eq 0 ]; then ok "all driver sources listed in Makefile SRC"; fi

# No driver source or public header may remain in kernel/.
leftover=$(find kernel -maxdepth 1 -type f \( -name 'blkdev.h' -o -name 'gpu.h' -o -name 'usb.h' -o \
  -name 'ahci.*' -o -name 'nvme.*' -o -name 'ide.*' -o -name 'usb.*' -o -name 'uhci.*' -o \
  -name 'usblog.*' -o -name 'xhci_fields.h' -o -name 'hid.*' -o -name 'hid_boot.*' -o \
  -name 'i2c_hid.*' -o -name 'hda.*' -o -name 'net.*' -o -name 'net_*.c' -o \
  -name 'gpu.*' -o -name 'gpu_*.c' -o -name 'gpu2d.*' -o -name 'gfx3d.*' -o \
  -name 'vga.*' -o -name 'vidmem.*' -o -name 'crtc.*' -o -name 'fbcon.*' \) | sort)
if [ -z "$leftover" ]; then
  ok "kernel/ holds no separated driver sources or forwarding headers"
else
  bad "leftover files in kernel/: $(echo "$leftover" | tr '\n' ' ')"
fi

# The driver module is part of the modular build, and kmain consumes the
# public contract rather than probing through private driver headers alone.
grep -q '^NOVUS_MODULES .*drivers' tools/modules.mk \
  && ok "drivers registered in tools/modules.mk" \
  || bad "drivers missing from NOVUS_MODULES"
grep -q '#include "novus/driver.h"' kernel/kmain.c \
  && ok "kernel/kmain.c includes novus/driver.h" \
  || bad "kernel/kmain.c does not include novus/driver.h"

# Probe declarations and class constants live in the public header.
for decl in ahci_init nvme_init ide_init net_init vga_init crtc_init intel_gpu_init hda_init; do
  grep -Eq "^int ${decl}\(void\);|^void ${decl}\(void\);" include/novus/driver.h \
    && ok "driver.h declares $decl" \
    || bad "driver.h missing probe declaration $decl"
done
for cls in NOVUS_DRIVER_USB_XHCI NOVUS_DRIVER_USB_HID NOVUS_DRIVER_STORAGE \
           NOVUS_DRIVER_NET NOVUS_DRIVER_GPU_DRM NOVUS_DRIVER_AUDIO; do
  grep -q "^#define ${cls} " include/novus/driver.h \
    && ok "driver.h defines $cls" \
    || bad "driver.h missing class $cls"
done

# Upper layers must use the public headers directly, not the old bare names.
legacy=$(grep -rlE '^[[:space:]]*#[[:space:]]*include[[:space:]]+"(blkdev|gpu|usb)\.h"' \
  --include='*.c' --include='*.h' arch drivers fs graphics kernel security scripts wm 2>/dev/null || true)
if [ -z "$legacy" ]; then
  ok "all C sources use include/novus/*.h"
else
  bad "legacy includes remain: $(echo "$legacy" | tr '\n' ' ')"
fi

# The public header must compile on its own in a hosted translation unit.
mkdir -p build/tests
printf '#include "novus/driver.h"\nint main(void) { return NOVUS_DRIVER_AUDIO == 6u ? 0 : 1; }\n' \
  > build/tests/novus-driver-header.c
if "$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -ffreestanding \
    -Wall -Wextra -Werror -c build/tests/novus-driver-header.c \
    -o build/tests/novus-driver-header.o >/dev/null 2>&1; then
  ok "novus/driver.h is self-contained"
else
  bad "novus/driver.h failed standalone compile"
fi

if [ "$fail" -ne 0 ]; then
  printf 'driver-layout: %d check(s) failed\n' "$fail" >&2
  exit 1
fi
printf 'driver-layout: all checks passed\n'
