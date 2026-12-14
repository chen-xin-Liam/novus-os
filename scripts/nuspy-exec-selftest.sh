#!/usr/bin/env bash
# Host-side end-to-end test for nus-python: Rust front end -> flat code blob ->
# the real C VM (arena.c + obj.c + gc.c + vm.c). Nothing covered this path
# before, so the interpreter could not execute anything at all:
#   * compile_expr() emitted `LOAD_CONST 0` for every literal (no constant pool
#     existed), so print(1 + 2) pushed arena zeroes;
#   * the blob's names/varnames tables stored *host pointers* from the compiler
#     process, which the VM then dereferenced as PyStr -> the whole run died on
#     the first LOAD_NAME;
#   * parse_number_lit()/parse_string_lit() fed 64/256 zero-padded bytes to
#     the value parser, so every int literal was 0 and every str had 254 NULs;
#   * PyDict kept its slot array inline, so dict_rehash() copied a wider table
#     over the next arena object and LOAD_NAME "print" read back an int;
#   * `if` / `while` / `for` / `def` bodies were dropped by parse_suite()
#     (it never consumed INDENT), so a branch never ran its statements;
#   * `a = b = 5` kept the value of `b` as the value (the 5 was thrown away).
#
# 第 187 批补上循环这一层（此前一个 `for` 就能让整个程序停下）：
#   * 编译器从一开始就发 LOAD_NEXT / POP_JUMP_IF_NONE，但 py.h 里没有这些
#     操作码、C VM 也没有 case —— 任何 `for` 都落到 "unknown opcode" 直接 -2；
#   * `break` / `continue` 一律发 `JUMP_ABSOLUTE 0`，等于把模块从头再跑一遍；
#   * LOAD_NEXT 现在自带退出目标（CPython FOR_ITER 语义），迭代游标占一个栈槽；
#   * BUILD_LIST 逐个 vm_pop 直接 append，列表字面量是反序的（[7, 8] → 8, 7）；
#   * parse_suite() 把连续 Dedent 全排空，内层块吃掉外层的 Dedent，嵌套块后面
#     那条语句被上级 suite 吞掉（`while ...: if ...: break` 之后的语句消失）。
#
# The test builds one blob per source snippet, runs it on the host build of the
# VM and compares the captured print() output with the expected text.
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "nuspy-exec-selftest: no rustc found" >&2
    exit 2
fi

CC="${CC:-}"
if [ -z "$CC" ]; then
    for cand in gcc /c/msys64/mingw64/bin/gcc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then
            CC="$cand"
            break
        fi
    done
fi
if [ -z "$CC" ]; then
    echo "nuspy-exec-selftest: no gcc found" >&2
    exit 2
fi

# An absolute-path gcc still needs its own bin dir on PATH: cc1/as/ld are
# resolved by name, and without them gcc exits silently with status 1.
case "$CC" in
    /*) PATH="$(dirname "$CC"):$PATH"; export PATH ;;
esac

OUT_DIR="${TMPDIR:-/tmp}/novus-nuspy-exec"
mkdir -p "$OUT_DIR"

"$RUSTC" -O -A warnings scripts/nuspy-exec-selftest.rs -o "$OUT_DIR/gen"

# The host runner links the very same C sources the kernel image compiles.
"$CC" -O1 -w -I apps/src/py scripts/nuspy_vm_host.c \
    apps/src/py/arena.c apps/src/py/obj.c apps/src/py/gc.c apps/src/py/vm.c \
    -o "$OUT_DIR/vm_host"

rm -f "$OUT_DIR"/*.npy "$OUT_DIR"/*.expect
"$OUT_DIR/gen" "$OUT_DIR"

fail=0
cases=0
for f in "$OUT_DIR"/*.npy; do
    base="${f%.npy}"
    name="$(basename "$base")"
    cases=$((cases + 1))
    out="$("$OUT_DIR/vm_host" "$f" 2>"$OUT_DIR/$name.err")" || {
        echo "FAIL $name: vm exited nonzero: $(cat "$OUT_DIR/$name.err")"
        fail=$((fail + 1))
        continue
    }
    if [ "$out" != "$(cat "$base.expect")" ]; then
        echo "FAIL $name: output mismatch"
        echo "  got: $out"
        echo "  exp: $(cat "$base.expect")"
        fail=$((fail + 1))
    fi
done

echo "nuspy-exec-selftest: $cases cases, $fail failures"
[ "$fail" -eq 0 ]