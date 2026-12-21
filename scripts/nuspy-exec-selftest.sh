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
# 第 188 批补上异常这一层（此前任何 `try:` 都让整个程序停下）：
#   * 编译器从一开始就发 SETUP_FINALLY / POP_FINALLY，但 C VM 没有这两个
#     操作码的 case —— 第一个 try 就落到 "unknown opcode"，rc = -2；
#   * 而且 SETUP_FINALLY 的目标被补到紧跟 body 的 POP_FINALLY 上、所有
#     except 体直接内联在正常路径里：就算把 setup 当 no-op，也会无条件跑遍
#     每个 clause（不管有没有异常）；
#   * `raise ValueError('x')` 里的类调用落到 __call__ 查找后返回 None，抛出去
#     的其实是个 None，任何 except 都匹配不上；
#   * py.h 只登记了 RuntimeError 一个异常类，其余 `except X` 求值到未定义名。
#   落地：PyFrame 增加 handler 块栈（SETUP/POP/unwind），新增 EXCEPT_MATCH
#   按类名/基类链匹配（支持 tuple），py_call 对异常类构造 PyException，
#   break/continue 离开 try 时补 POP_FINALLY（否则下游异常跳回旧 handler）。
#
# 第 189 批补上函数这一层（此前 `def` 只是个「看起来能跑」的空壳）：
#   * parse_function_def_raw() / parse_class_def() 从不消费签名后的 ':'，裸
#     `def f(): pass` 靠 resync() 吃掉头行才对上 INDENT，suite 的 indented
#     标志为假 → 收尾的 DEDENT 没人消费 → 模块循环撞 DEDENT → resync() 把
#     后面整个文件扔掉（实测 def 之后那行 print 完全消失）；
#   * compile_stmt 的 FunctionDef 分支发的是 LOAD_CONST None + MAKE_FUNCTION，
#     函数对象的 code 是 NULL，一调用就拿 NULL code 建帧；
#   * 所以常量表新增 tag 6 = 嵌套 code（u32 长度 + 同布局子 blob），头里第 5
#     个 u16（原 padding）改写成参数个数 nargs，供 py_call 校验实参个数；
#   * VM 端把 py_vm_exec_blob 拆出递归 code_from_blob()（深度上限 8）；
#   * 名字查找原本全是指针比较（源码里同一个名字每次出现都是独立切片，地址
#     必然不同），函数参数对函数体不可见 —— 改为按内容比较，并补上
#     in_function 语义：函数体内未绑定的名字走 LOAD_GLOBAL/STORE_GLOBAL。
#
# 第 190 批补上「离开 try 的第三条路」——`return`（此前只有正常走出和抛异常）：
#   * OP_RETURN_VALUE 直接让帧退出，try/finally 挂在帧上的块被一起丢掉，
#     `try: return 1 finally: print('fin')` 只打 1、finally 体一次都没跑；
#   * except 与 finally 两种块原本都用 SETUP_FINALLY 压栈，VM 无从区分，
#     现在 except 用新操作码 OP_SETUP_EXCEPT，块里记 kind；
#   * return 时按块种类 unwind：except 块直接丢，finally 块跳进 handler（压
#     一个 None 占位），finally 体末尾的收尾指令换成新的 OP_RERAISE ——
#     ret_set 还挂着就继续返回（外层还有 finally 就再走一层），否则把带着的
#     异常重新抛出；
#   * 顺带修掉一个更底层的越界：build_code_obj 给 names/varnames 仍按旧的
#     「指针 + u16」每项 10 字节预留，而实际写的是「u16 长度 + 字节」，名字
#     超过 8 字节就写出界，把名字尾部换成相邻对象的字节（实测 "ValueErr"
#     后面跟着 05 00），于是函数里的 LOAD_GLOBAL 查不到任何东西、
#     `raise ValueError('boom')` 跨帧抛出去的是 None。
#
# 第 191 批补上离开 try 的另外两条路 —— `break` / `continue`：
#   * 编译器在 emit_break / emit_continue 里只发一条 POP_FINALLY 就把 handler
#     块丢掉，然后直接 JUMP —— finally 体在运行期根本不经过，`for ...:
#     try: break finally: print('fin')` 里 break 那一轮一个 fin 都没有；
#   * 而且块栈上原来看不出「这是 except 还是 finally」，编译器无从判断该丢
#     还是该跑，现在 Compiler 多一张 block_kinds 与 nblocks 同步；
#   * 跨 finally 的 break/continue 改发新操作码 OP_JUMP_UNWIND：落地偏移存进
#     帧里（jump_target/jump_set），先按块种类走一遍（except 丢、finally 进
#     handler 压 None 占位），finally 体末尾的 OP_RERAISE 再把它变回跳转；
#     异常仍然优先（vm_unwind 清 jump_set），finally 里写 return 也压过 break；
#   * `for` 的迭代游标必须等 finally 跑完才能丢，所以 break 的落地地址先落到
#     紧跟 JUMP_UNWIND 的两条指令（POP_TOP + JUMP）上 —— 正常流走不到那儿，
#     break 一定是跳过去的。
#   顺带改正一条把 bug 当标准的旧用例：try_loop_continue_finally 原来期望
#   三个 f（把 continue 那次跳过 finally 的结果写成了预期），CPython 是四个。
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

# --edition 2021, unlike the parse case: the module tree now comes in through
# apps/src/py/mod.rs (instead of six hand-written `#[path]` children), so it
# also pulls in ffi.rs, whose `use core::ffi::c_void;` only resolves from the
# 2018+ extern prelude. Under the 2015 default rustc answers
# "cannot find `core` in the crate root".
"$RUSTC" -O -A warnings --edition 2021 scripts/nuspy-exec-selftest.rs -o "$OUT_DIR/gen"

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