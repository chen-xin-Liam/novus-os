#!/usr/bin/env bash
# ext4 symbolic links: fast inline targets and slow extent-backed targets,
# readlink, lookup and refusal cases. See scripts/ext4-symlink-selftest.c.
set -euo pipefail
CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"
"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-symlink-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" \
      "$ROOT/fs/ext4/inode.c" "$ROOT/fs/ext4/dir.c" \
      "$ROOT/fs/ext4/csum.c" "$ROOT/fs/ext4/format.c" \
      "$ROOT/fs/ext4/mount.c" \
      -o "$OUT/ext4-symlink-selftest"
"$OUT/ext4-symlink-selftest"
