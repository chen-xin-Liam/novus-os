#!/usr/bin/env bash
# ext4 allocation whose group descriptor or superblock write fails. See
# scripts/ext4-alloc-rollback-selftest.c: the failed write now makes alloc/free
# return -1 and puts the bitmap bit, the descriptors and the counters back,
# instead of returning success and leaving the bitmap disagreeing with its
# descriptor checksum on the medium.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-alloc-rollback-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-alloc-rollback-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-alloc-rollback-selftest" $arg >"$OUT/alloc-rollback-$mode.log" 2>&1; then
    echo "ext4 alloc-rollback[$mode]: $(tail -1 "$OUT/alloc-rollback-$mode.log")"
  else
    echo "ext4 alloc-rollback[$mode]: failed"
    grep -E 'FAIL|case |mounted' "$OUT/alloc-rollback-$mode.log" | head -12
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 alloc-rollback: $fails run(s) failed"
  exit 1
fi