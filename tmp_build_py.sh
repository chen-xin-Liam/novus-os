#!/bin/bash
set -e
cd "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p /tmp/py-test

CC="x86_64-w64-mingw32-gcc"
CFLAGS="-ffreestanding -fno-builtin -nostdlib -fno-stack-protector -fno-pic -mno-red-zone"
INC="-Isrc/py -Isrc/py/stdlib -I../kernel -I../arch/x86_64/include"

FILES=(
  apps/src/py/arena.c
  apps/src/py/gc.c
  apps/src/py/obj.c
  apps/src/py/vm.c
  apps/src/py/stdlib/math_impl.c
  apps/src/py/stdlib/json_impl.c
  apps/src/py/stdlib/time_impl.c
  apps/src/py/stdlib/sys_impl.c
  apps/src/py/stdlib/io_impl.c
)

for f in "${FILES[@]}"; do
  base=$(basename "$f" .c)
  echo "=== $f ==="
  $CC $CFLAGS $INC -c "$f" -o "/tmp/py-test/$base.o" 2>&1
done

ls -la /tmp/py-test/
echo "=== ALL $(( ${#FILES[@]} )) FILES OK ==="

# Try a final link step to catch missing symbol issues
echo "=== LINK CHECK ==="
x86_64-w64-mingw32-ld -r /tmp/py-test/*.o -o /tmp/py-test/py_core.o 2>&1 || true
echo "=== DONE ==="
