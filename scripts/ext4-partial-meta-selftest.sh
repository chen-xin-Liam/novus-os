#!/usr/bin/env bash
# ext4 metadata writes that fail part way. See
# scripts/ext4-partial-meta-selftest.c: a torn bitmap or inode table block must
# be written back whole, so one failed write does not cost a whole block group
# or the neighbours of the inode being written.
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-partial-meta-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-partial-meta-selftest" || exit 1

if "$OUT/ext4-partial-meta-selftest" >"$OUT/partial-meta.log" 2>&1; then
  echo "ext4 partial-meta: $(tail -1 "$OUT/partial-meta.log")"
else
  echo "ext4 partial-meta: failed"
  grep -E 'FAIL|checks' "$OUT/partial-meta.log" | head -12
  exit 1
fi
