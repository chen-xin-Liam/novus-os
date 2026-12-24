#!/usr/bin/env bash
# ext4: a 64-bit offset past the 32-bit block number must be refused, not
# wrapped onto block 0. See scripts/ext4-hugeoff-selftest.c.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-hugeoff-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-hugeoff-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-hugeoff-selftest" $arg >"$OUT/hugeoff-$mode.log" 2>&1; then
    echo "ext4 hugeoff[$mode]: $(tail -1 "$OUT/hugeoff-$mode.log")"
  else
    echo "ext4 hugeoff[$mode]: failed"
    grep -E 'FAIL|case|remount|mounted' "$OUT/hugeoff-$mode.log" | head -14
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 hugeoff: $fails run(s) failed"
  exit 1
fi