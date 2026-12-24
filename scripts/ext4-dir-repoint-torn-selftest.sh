#!/usr/bin/env bash
# ext4 cross-parent directory rename over a torn directory block. No mkfs: the
# volume is formatted by the driver itself (see the C file), so this runs on
# any host with a C compiler.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-dir-repoint-torn-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-dir-repoint-torn-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-dir-repoint-torn-selftest" $arg >"$OUT/dotdot-$mode.log" 2>&1; then
    echo "ext4 dir-repoint-torn[$mode]: $(tail -1 "$OUT/dotdot-$mode.log")"
  else
    echo "ext4 dir-repoint-torn[$mode]: failed"
    grep -E 'FAIL|mounted|rename over' "$OUT/dotdot-$mode.log" | head -10
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 dir-repoint-torn: $fails run(s) failed"
  exit 1
fi