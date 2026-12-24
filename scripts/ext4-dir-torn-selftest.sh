#!/usr/bin/env bash
# ext4 torn directory block test. No mkfs: the volume is formatted by the
# driver itself (see scripts/ext4-dir-torn-selftest.c), so this runs on any
# host with a C compiler.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-dir-torn-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-dir-torn-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-dir-torn-selftest" $arg >"$OUT/torn-$mode.log" 2>&1; then
    echo "ext4 torn[$mode]: $(tail -1 "$OUT/torn-$mode.log")"
  else
    echo "ext4 torn[$mode]: failed"
    grep -E 'FAIL|mounted' "$OUT/torn-$mode.log" | head -6
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 torn: $fails run(s) failed"
  exit 1
fi