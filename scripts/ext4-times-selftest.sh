#!/usr/bin/env bash
# ext4 inode timestamps: our own formatter builds a volume, the write paths
# create / write / truncate / delete on it, and the raw inode records are read
# straight out of the image. e2fsck then judges the volume (when the host has
# it), because i_dtime on a released inode is something fsck looks at.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-times-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" \
      "$ROOT/fs/ext4/inode.c" "$ROOT/fs/ext4/dir.c" \
      "$ROOT/fs/ext4/csum.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" \
      -o "$OUT/ext4-times-selftest" || exit 1

img="$OUT/times.img"
rm -f "$img"
if ! "$OUT/ext4-times-selftest" "$img" > "$img.out" 2>&1; then
  echo "ext4 times: FAILED"
  cat "$img.out"
  exit 1
fi
tail -1 "$img.out"

if command -v e2fsck >/dev/null 2>&1; then
  if ! e2fsck -fn "$img" > "$img.e2fsck" 2>&1; then
    echo "ext4 times: e2fsck rejected the volume"
    cat "$img.e2fsck"
    exit 1
  fi
  if grep -q "WARNING" "$img.e2fsck"; then
    echo "ext4 times: e2fsck still reports errors"
    cat "$img.e2fsck"
    exit 1
  fi
  echo "ext4 times: e2fsck clean ($(tail -1 "$img.e2fsck"))"
fi

echo "ext4 times: ok"
