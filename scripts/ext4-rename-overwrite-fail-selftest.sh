#!/usr/bin/env bash
# ext4 rename over an existing name: a lost write must never leave the old
# name in place while the destination name (and file) has disappeared. See
# scripts/ext4-rename-overwrite-fail-selftest.c: the old order unlinked the
# destination first and inserted the new name afterwards, so a failed insert
# returned -1 with the destination gone.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-rename-overwrite-fail-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-rename-overwrite-fail-selftest" || exit 1

fails=0

for mode in csum nocsum; do
  arg=""
  if [ "$mode" = nocsum ]; then
    arg="--nocsum"
  fi
  if "$OUT/ext4-rename-overwrite-fail-selftest" $arg >"$OUT/renover-$mode.log" 2>&1; then
    echo "ext4 rename-overwrite-fail[$mode]: $(tail -1 "$OUT/renover-$mode.log")"
  else
    echo "ext4 rename-overwrite-fail[$mode]: failed"
    grep -E 'FAIL|trial|dry rename|mounted|trials=' "$OUT/renover-$mode.log" | head -20
    fails=$((fails + 1))
  fi
done

if [ "$fails" -ne 0 ]; then
  echo "ext4 rename-overwrite-fail: $fails run(s) failed"
  exit 1
fi