#!/usr/bin/env bash
# ext4 extent-tree node geometry on the read/write walkers. See
# scripts/ext4-extent-geom-selftest.c: a node whose entry count does not fit
# its buffer, or whose depth disagrees with its parent, is refused instead of
# being scanned past the end of the buffer or followed around a loop.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-extent-geom-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-extent-geom-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-extent-geom-selftest" $arg >"$OUT/extent-geom-$mode.log" 2>&1; then
    echo "ext4 extent-geom[$mode]: $(tail -1 "$OUT/extent-geom-$mode.log")"
  else
    echo "ext4 extent-geom[$mode]: failed"
    grep -E 'FAIL|case |mounted' "$OUT/extent-geom-$mode.log" | head -20
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 extent-geom: $fails run(s) failed"
  exit 1
fi