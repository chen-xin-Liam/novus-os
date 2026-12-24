#!/usr/bin/env bash
# ext4 file write whose final inode write fails must roll back: no leaked
# blocks, and a depth-1 leaf split must not leave the old leaf trimmed on the
# medium. See scripts/ext4-write-inode-fail-selftest.c.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-write-inode-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-write-inode-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-write-inode-fail-selftest" $arg >"$OUT/wrino-$mode.log" 2>&1; then
    echo "ext4 write-inode-fail[$mode]: $(tail -1 "$OUT/wrino-$mode.log")"
  else
    echo "ext4 write-inode-fail[$mode]: failed"
    grep -E 'FAIL|trial|case|total|mounted|\[EXT4' "$OUT/wrino-$mode.log" | head -30
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 write-inode-fail: $fails run(s) failed"
  exit 1
fi