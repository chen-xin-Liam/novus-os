#!/usr/bin/env bash
# ext4 metadata_csum image test: mount a real mkfs.ext4 image, change it, and
# let e2fsck judge the result. Skips (exit 0) when the host lacks mkfs/e2fsck.
#
# Five layouts are covered because each stresses a different part of the
# on-disk checksum layout: the default 4 KiB volume, 1 KiB blocks (the extent
# tail no longer lands on a power-of-two offset), 128-byte inodes (no
# i_checksum_hi), a volume with three block groups (group descriptors past the
# first one), and a volume without metadata_csum at all (the plain path must
# stay untouched).
set -u

CC="${CC:-cc}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"

for tool in mkfs.ext4 e2fsck; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "ext4 csum: $tool not available, skipped"
    exit 0
  fi
done

"$CC" -DNOVUS_HOSTED_BUILD=1 -I"$ROOT/arch/x86_64/include" -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/fs/ext4" \
      -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
      -DCONFIG_BIOS_BOOT=0 \
      "$ROOT/scripts/ext4-image-csum-selftest.c" \
      "$ROOT/fs/ext4/volume.c" "$ROOT/fs/ext4/alloc.c" \
      "$ROOT/fs/ext4/mount.c" "$ROOT/fs/ext4/inode.c" \
      "$ROOT/fs/ext4/dir.c" "$ROOT/fs/ext4/csum.c" \
      -o "$OUT/ext4-image-csum-selftest" || exit 1

fails=0

run_case() {
  local name="$1" mb="$2"
  shift 2
  local img="$OUT/csum-$name.img" out="$OUT/csum-$name-out.img"
  rm -f "$img" "$out" "$out.e2fsck"
  dd if=/dev/zero of="$img" bs=1M count="$mb" status=none || return 1
  if ! mkfs.ext4 -q -F "$@" "$img" >/dev/null 2>&1; then
    echo "ext4 csum[$name]: mkfs failed"
    return 1
  fi
  if ! "$OUT/ext4-image-csum-selftest" "$img" "$out" >"$OUT/csum-$name.log" 2>&1; then
    echo "ext4 csum[$name]: the test program failed"
    tail -5 "$OUT/csum-$name.log"
    return 1
  fi
  if ! e2fsck -fn "$out" >"$out.e2fsck" 2>&1; then
    echo "ext4 csum[$name]: e2fsck rejected the written image"
    grep -v '^Pass' "$out.e2fsck" | head -8
    return 1
  fi
  echo "ext4 csum[$name]: e2fsck clean"
  return 0
}

run_case default 32 || fails=$((fails + 1))
run_case 1k-block 48 -b 1024 || fails=$((fails + 1))
run_case 128-inode 32 -I 128 || fails=$((fails + 1))
run_case 3groups 300 || fails=$((fails + 1))
run_case nocsum 32 -O ^metadata_csum || fails=$((fails + 1))

if [ "$fails" -ne 0 ]; then
  echo "ext4 csum: $fails layout(s) failed"
  exit 1
fi

if command -v debugfs >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
  img="$OUT/csum-default-out.img"
  python3 - "$OUT/want.bin" <<'PY'
import sys
open(sys.argv[1], 'wb').write(bytes((i * 7 + 3) & 0xFF for i in range(5000)))
PY
  debugfs -R "dump /csum-a.txt $OUT/got.bin" "$img" >/dev/null 2>&1
  # Compare with python3 rather than `cmp`: cmp comes from diffutils, which a
  # base MSYS2 install does not carry, and this branch would then report a
  # content mismatch whenever the tool was simply absent. python3 is already a
  # requirement of the branch above, so it is the one tool that is guaranteed.
  if ! python3 - "$OUT/want.bin" "$OUT/got.bin" <<'PY'
import sys
want = open(sys.argv[1], "rb").read()
got = open(sys.argv[2], "rb").read()
sys.exit(0 if want == got else 1)
PY
  then
    echo "ext4 csum: csum-a.txt content does not match what was written"
    exit 1
  fi
  debugfs -R "stat /csum-dir" "$img" >/dev/null 2>&1 || {
    echo "ext4 csum: csum-dir is missing from the image"; exit 1; }
  echo "ext4 csum: file content and directory present"
fi
