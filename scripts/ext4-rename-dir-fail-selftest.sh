#!/usr/bin/env bash
# ext4 cross-parent directory rename whose metadata write fails. See
# scripts/ext4-rename-dir-fail-selftest.c: ".." and the two link counts are
# rewritten before the names move and rolled back on failure, so a refused
# rename leaves the source name and all accounting untouched.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-rename-dir-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-rename-dir-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-rename-dir-fail-selftest" $arg >"$OUT/rename-dir-fail-$mode.log" 2>&1; then
    echo "ext4 rename-dir-fail[$mode]: $(tail -1 "$OUT/rename-dir-fail-$mode.log")"
  else
    echo "ext4 rename-dir-fail[$mode]: failed"
    grep -E 'FAIL|case |mounted' "$OUT/rename-dir-fail-$mode.log" | head -12
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 rename-dir-fail: $fails run(s) failed"
  exit 1
fi