#!/usr/bin/env bash
# ext4 formatter test: let our own formatter build a volume, write into it
# through our own driver, and have e2fsck judge the result. Also checks that
# the sparse-group superblock copies are usable, by destroying the primary
# superblock and opening the volume from a backup. Skips (exit 0) when the
# host lacks e2fsck.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

if ! command -v e2fsck >/dev/null 2>&1; then
  echo "ext4 format: e2fsck not available, skipped"
  exit 0
fi

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-format-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" \
      "$ROOT/fs/ext4/inode.c" "$ROOT/fs/ext4/dir.c" \
      "$ROOT/fs/ext4/csum.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" \
      -o "$OUT/ext4-format-selftest" || exit 1

# 4 MiB is one short group, 64 MiB one full group, 129/200 MiB two groups
# (the second one short), 512 MiB many groups with sparse superblocks.
for mib in 4 64 129 200 512; do
  img="$OUT/fmt-$mib.img"
  log="$img.e2fsck"
  rm -f "$img"
  if ! "$OUT/ext4-format-selftest" "$img" "$mib" > "$img.out" 2>&1; then
    echo "ext4 format: $mib MiB: formatter or write path failed"
    cat "$img.out"
    exit 1
  fi
  if ! e2fsck -fn "$img" > "$log" 2>&1; then
    echo "ext4 format: $mib MiB: e2fsck rejected the volume"
    cat "$log"
    exit 1
  fi
  grep -q "WARNING" "$log" && {
    echo "ext4 format: $mib MiB: e2fsck still reports errors"; cat "$log"; exit 1; }
  echo "ext4 format: $mib MiB clean ($(tail -1 "$log"))"
done

# The primary superblock destroyed, the sparse copy in group 1 has to open
# the volume on its own.
img="$OUT/fmt-recover.img"
rm -f "$img"
"$OUT/ext4-format-selftest" "$img" 200 nowrite > "$img.out" 2>&1 || {
  echo "ext4 format: recovery setup failed"; cat "$img.out"; exit 1; }
dd if=/dev/zero of="$img" bs=1 seek=1024 count=1024 conv=notrunc status=none \
  || exit 1
if ! e2fsck -fn -b 32768 "$img" > "$img.e2fsck" 2>&1; then
  echo "ext4 format: backup superblock in group 1 is not usable"
  cat "$img.e2fsck"
  exit 1
fi
grep -q "WARNING" "$img.e2fsck" && {
  echo "ext4 format: backup superblock volume is not clean"
  cat "$img.e2fsck"; exit 1; }
echo "ext4 format: group-1 backup superblock opens the volume"
