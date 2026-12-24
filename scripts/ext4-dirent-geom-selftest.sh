#!/usr/bin/env bash
# ext4 directory record geometry test. No mkfs: the volume is formatted by the
# driver itself (see scripts/ext4-dirent-geom-selftest.c), so this runs on any
# host with a C compiler.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-dirent-geom-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-dirent-geom-selftest" || exit 1

if "$OUT/ext4-dirent-geom-selftest" >"$OUT/dirent-geom.log" 2>&1; then
  echo "ext4 dirent geometry: $(tail -1 "$OUT/dirent-geom.log")"
else
  echo "ext4 dirent geometry: failed"
  grep -E 'FAIL|panic' "$OUT/dirent-geom.log" | head -8
  exit 1
fi