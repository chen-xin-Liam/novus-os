#!/usr/bin/env bash
# ext4 inode / extent node checksum test. No mkfs: the volume is formatted by
# the driver itself (see scripts/ext4-inode-csum-selftest.c) and stamped the
# way mkfs.ext4 would, so this runs on any host with a C compiler.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-inode-csum-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-inode-csum-selftest" || exit 1

if "$OUT/ext4-inode-csum-selftest" >"$OUT/inode-csum.log" 2>&1; then
  echo "ext4 inode csum: $(tail -1 "$OUT/inode-csum.log")"
else
  echo "ext4 inode csum: failed"
  grep -E 'FAIL|panic' "$OUT/inode-csum.log" | head -8
  exit 1
fi