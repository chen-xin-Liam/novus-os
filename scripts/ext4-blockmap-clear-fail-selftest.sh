#!/usr/bin/env bash
# ext4 block map: a failed rollback of a pointer slot must not free the block
# the slot still names. See scripts/ext4-blockmap-clear-fail-selftest.c: in a
# depth-2 classic map, if rewriting the existing root fails and the clear
# write of the leaf slot after it also fails, the old fail path freed the data
# block while the live leaf still pointed at it.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-blockmap-clear-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-blockmap-clear-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-blockmap-clear-fail-selftest" $arg >"$OUT/bmclear-$mode.log" 2>&1; then
    echo "ext4 blockmap-clear-fail[$mode]: $(tail -1 "$OUT/bmclear-$mode.log")"
  else
    echo "ext4 blockmap-clear-fail[$mode]: failed"
    grep -E 'FAIL|trial|map:|mounted' "$OUT/bmclear-$mode.log" | head -14
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 blockmap-clear-fail: $fails run(s) failed"
  exit 1
fi