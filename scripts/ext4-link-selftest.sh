#!/usr/bin/env bash
# ext4 hard links: our own formatter builds a volume, ext4_link() gives one
# inode several names, and the i_links_count that landed is read straight out
# of the image. e2fsck then judges the volume (when the host has it), because
# a link count that does not match the number of names is exactly what it
# checks.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-link-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" \
      "$ROOT/fs/ext4/inode.c" "$ROOT/fs/ext4/dir.c" \
      "$ROOT/fs/ext4/csum.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" \
      -o "$OUT/ext4-link-selftest" || exit 1

img="$OUT/link.img"
rm -f "$img"
if ! "$OUT/ext4-link-selftest" "$img" > "$img.out" 2>&1; then
  echo "ext4 link: FAILED"
  cat "$img.out"
  exit 1
fi
tail -1 "$img.out"

if command -v e2fsck >/dev/null 2>&1; then
  for img in "$img" "$img.linked.img"; do
    if [ ! -f "$img" ]; then
      continue
    fi
    if ! e2fsck -fn "$img" > "$img.e2fsck" 2>&1; then
      echo "ext4 link: e2fsck rejected $img"
      cat "$img.e2fsck"
      exit 1
    fi
    if grep -q "WARNING" "$img.e2fsck"; then
      echo "ext4 link: e2fsck still reports errors on $img"
      cat "$img.e2fsck"
      exit 1
    fi
    echo "ext4 link: e2fsck clean on $img ($(tail -1 "$img.e2fsck"))"
  done
fi

echo "ext4 link: ok"
