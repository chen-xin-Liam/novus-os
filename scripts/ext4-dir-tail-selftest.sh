#!/usr/bin/env bash
# ext4 directory entry vs. checksum tail test. No mkfs: the volume is formatted
# by the driver itself (see scripts/ext4-dir-tail-selftest.c), so this runs on
# any host with a C compiler.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-dir-tail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-dir-tail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-dir-tail-selftest" $arg >"$OUT/tail-$mode.log" 2>&1; then
    echo "ext4 dir-tail[$mode]: $(tail -1 "$OUT/tail-$mode.log")"
  else
    echo "ext4 dir-tail[$mode]: failed"
    grep -E 'FAIL|lost|mounted|created' "$OUT/tail-$mode.log" | head -8
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 dir-tail: $fails run(s) failed"
  exit 1
fi