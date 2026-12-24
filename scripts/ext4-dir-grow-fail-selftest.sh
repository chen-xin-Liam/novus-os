#!/usr/bin/env bash
# ext4 directory growth whose inode write fails. See
# scripts/ext4-dir-grow-fail-selftest.c: the failed inode write now puts the
# extent leaf / block-map pointer blocks back and releases the new block (and
# any fresh leaf or indirect block) instead of leaving them charged in the
# bitmap with nothing describing them on the medium.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-dir-grow-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-dir-grow-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-dir-grow-fail-selftest" $arg >"$OUT/dir-grow-fail-$mode.log" 2>&1; then
    echo "ext4 dir-grow-fail[$mode]: $(tail -1 "$OUT/dir-grow-fail-$mode.log")"
  else
    echo "ext4 dir-grow-fail[$mode]: failed"
    grep -E 'FAIL|case |mounted' "$OUT/dir-grow-fail-$mode.log" | head -20
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 dir-grow-fail: $fails run(s) failed"
  exit 1
fi