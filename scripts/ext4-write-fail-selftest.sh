#!/usr/bin/env bash
# ext4 write that fails part way through. See scripts/ext4-write-fail-selftest.c:
# the block already handed to the file must be reported (short count) and owned
# by the inode on the medium, not left allocated with nothing pointing at it.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-write-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-write-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-write-fail-selftest" $arg >"$OUT/wfail-$mode.log" 2>&1; then
    echo "ext4 write-fail[$mode]: $(tail -1 "$OUT/wfail-$mode.log")"
  else
    echo "ext4 write-fail[$mode]: failed"
    grep -E 'FAIL|free:|returned|mounted' "$OUT/wfail-$mode.log" | head -10
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 write-fail: $fails run(s) failed"
  exit 1
fi