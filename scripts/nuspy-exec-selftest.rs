//! nus-python 端到端用例：把源码编成 flat code object，交给宿主机上的
//! 真实 C VM（arena.c + obj.c + gc.c + vm.c）执行，比对标 print 输出。
//!
//! 这一层以前没有任何用例：编译器把每个字面量都写成 `LOAD_CONST 0`，
//! 而 `py_vm_exec` 只把裸字节码塞进 PyCode（nconsts/nnames 都是 0），
//! 所以常量表、名字表从来没有真正被填过。
//!
//! 用法：nuspy-exec-selftest <输出目录>   —— 生成 <case>.npy 与 <case>.expect，
//! 由 nuspy-exec-selftest.sh 用 C 驱动跑出实际输出后逐条 diff。

pub mod py {
    #[path = "../../apps/src/py/arena.rs"]
    pub mod arena;
    #[path = "../../apps/src/py/bc.rs"]
    pub mod bc;
    #[path = "../../apps/src/py/ast.rs"]
    pub mod ast;
    #[path = "../../apps/src/py/lexer.rs"]
    pub mod lexer;
    #[path = "../../apps/src/py/parser.rs"]
    pub mod parser;
    #[path = "../../apps/src/py/compiler.rs"]
    pub mod compiler;
}

use py::ast::TupleNode;
use py::compiler::Compiler;
use py::lexer::{Lexer, Token, TokenKind};
use py::parser::Parser;

struct Case {
    name: &'static str,
    src: &'static str,
    expect: &'static str,
}

/* Flat code-object header: bc_len u32, then nconsts / nnames / nvarnames /
 * nargs / vararg / kwarg / ncellvars / nfreevars u16. Every shape assertion
 * below walks the bytecode from here, so the width lives in one place — it grew
 * from 12 to 16 when `*args` / `**kwargs` needed a slot index each, and to 20
 * when closures needed a cell / free variable count each. */
const HDR: usize = 20;

const CASES: &[Case] = &[
    Case { name: "add", src: "print(1 + 2)", expect: "3\n" },
    Case { name: "str", src: "print('hello')", expect: "hello\n" },
    Case { name: "multi_arg", src: "print(1, 2, 3)", expect: "1 2 3\n" },
    Case { name: "bools", src: "print(True)\nprint(False)", expect: "True\nFalse\n" },
    Case { name: "none", src: "print(None)", expect: "None\n" },
    Case { name: "precedence", src: "print(7 - 2 * 3)", expect: "1\n" },
    Case { name: "negative", src: "print(0 - 5)", expect: "-5\n" },
    Case { name: "float", src: "print(3.5)", expect: "3.5\n" },
    Case { name: "augassign", src: "x = 41\nx += 1\nprint(x)", expect: "42\n" },
    Case { name: "chained_assign", src: "a = b = 5\nprint(a, b)", expect: "5 5\n" },
    Case { name: "if_branch", src: "if 1:\n    print('yes')\nelse:\n    print('no')", expect: "yes\n" },
    Case { name: "while_loop", src: "i = 0\nwhile i < 3:\n    print(i)\n    i += 1", expect: "0\n1\n2\n" },
    Case { name: "list_store", src: "l = [1, 2, 3]\nl[1] = 9\nprint(l[1])", expect: "9\n" },
    Case { name: "dict_store", src: "d = {'a': 1}\nd['b'] = 2\nprint(d['b'])", expect: "2\n" },
    Case { name: "len_builtin", src: "print(len('abcd'))", expect: "4\n" },
    Case { name: "const_dedup", src: "print(1)\nprint(1)\nprint(2)", expect: "1\n1\n2\n" },
    /* `for` used to be a dead statement: the compiler emitted LOAD_NEXT /
     * POP_JUMP_IF_NONE, which the C VM had no case for, so the whole run
     * aborted with "unknown opcode". `break` / `continue` emitted
     * `JUMP_ABSOLUTE 0`, i.e. restarted the module from the top. */
    Case { name: "for_range", src: "for i in range(3):\n    print(i)", expect: "0\n1\n2\n" },
    Case { name: "for_str", src: "for c in 'ab':\n    print(c)", expect: "a\nb\n" },
    Case { name: "for_list", src: "for v in [7, 8]:\n    print(v)", expect: "7\n8\n" },
    Case { name: "for_break", src: "for i in range(5):\n    if i == 2:\n        break\n    print(i)\nprint('done')", expect: "0\n1\ndone\n" },
    Case { name: "for_continue", src: "for i in range(4):\n    if i == 2:\n        continue\n    print(i)", expect: "0\n1\n3\n" },
    Case { name: "for_nested", src: "for i in range(2):\n    for j in range(2):\n        print(i, j)", expect: "0 0\n0 1\n1 0\n1 1\n" },
    Case { name: "for_else", src: "for i in range(2):\n    print(i)\nelse:\n    print('end')", expect: "0\n1\nend\n" },
    Case { name: "while_break", src: "i = 0\nwhile 1:\n    i += 1\n    if i > 2:\n        break\nprint(i)", expect: "3\n" },
    Case { name: "while_continue", src: "i = 0\nwhile i < 4:\n    i += 1\n    if i == 2:\n        continue\n    print(i)", expect: "1\n3\n4\n" },
    Case { name: "for_accumulate", src: "total = 0\nfor i in range(1, 5):\n    total += i\nprint(total)", expect: "10\n" },
    /* 列表字面量曾按反序建表（BUILD_LIST 逐个 vm_pop 直接 append）。 */
    Case { name: "list_order", src: "l = [1, 2, 3]\nprint(l[0], l[2])", expect: "1 3\n" },
    Case { name: "list_iter_order", src: "for v in [1, 2, 3]:\n    print(v)", expect: "1\n2\n3\n" },
    /* `try` had no working form: SETUP_FINALLY / POP_FINALLY existed only in
     * the compiler's output, so the VM stopped with "unknown opcode" (rc=-2),
     * and every `except` body was emitted inline — a working no-op would have
     * run all clauses unconditionally, whether or not anything was raised. */
    Case {
        name: "try_except",
        src: "try:\n    raise RuntimeError\nexcept RuntimeError:\n    print('caught')\nprint('after')",
        expect: "caught\nafter\n",
    },
    Case {
        name: "try_except_as",
        src: "try:\n    raise ValueError('x')\nexcept ValueError:\n    print('v')",
        expect: "v\n",
    },
    Case {
        name: "try_except_type_miss",
        src: "try:\n    raise ValueError\nexcept TypeError:\n    print('wrong')\nexcept ValueError:\n    print('right')",
        expect: "right\n",
    },
    Case {
        name: "try_except_tuple",
        src: "try:\n    raise RuntimeError\nexcept (ValueError, RuntimeError):\n    print('tuple')",
        expect: "tuple\n",
    },
    Case {
        name: "try_else",
        src: "try:\n    print('body')\nexcept:\n    print('no')\nelse:\n    print('else')",
        expect: "body\nelse\n",
    },
    Case {
        name: "try_finally",
        src: "try:\n    print('a')\nfinally:\n    print('fin')",
        expect: "a\nfin\n",
    },
    Case {
        name: "try_except_finally",
        src: "try:\n    raise RuntimeError\nexcept RuntimeError:\n    print('h')\nfinally:\n    print('fin')",
        expect: "h\nfin\n",
    },
    Case {
        name: "try_nested_outer_catches",
        src: "try:\n    try:\n        raise RuntimeError\n    except ValueError:\n        print('inner')\nexcept RuntimeError:\n    print('outer')",
        expect: "outer\n",
    },
    Case {
        name: "try_loop_catch_accum",
        src: "x = 0\nfor i in range(3):\n    try:\n        raise ValueError\n    except ValueError:\n        x += 1\nprint(x)",
        expect: "3\n",
    },
    Case {
        name: "try_loop_finally_accum",
        src: "x = 0\nfor i in range(3):\n    try:\n        x += 1\n    finally:\n        x += 10\nprint(x)",
        expect: "33\n",
    },
    /* `break` / `continue` out of a `try:` must drop the handler block, or the
     * next exception jumps into a handler the program already left.
     *
     * 第 191 批：这条用例原来写的是「跳过 finally」的期望值（0 f 1 f 3 f），
     * 也就是把 bug 的产物当成了标准。CPython 在 continue 生效之前先跑
     * finally，i == 2 那次也必须打一个 f，所以是四个 f。 */
    Case {
        name: "try_loop_continue_finally",
        src: "for i in range(4):\n    try:\n        if i == 2:\n            continue\n        print(i)\n    finally:\n        print('f')",
        expect: "0\nf\n1\nf\nf\n3\nf\n",
    },
    Case {
        name: "try_loop_break",
        src: "i = 0\nwhile 1:\n    i += 1\n    try:\n        if i > 2:\n            break\n        print(i)\n    except:\n        print('x')\nprint(i)",
        expect: "1\n2\n3\n",
    },
    /* 第 191 批：`break` / `continue` 穿过 `try/finally` 时，编译器只发了一条
     * POP_FINALLY 就把块丢了，finally 体一次都没跑 —— `for ...: try: break
     * finally: print('fin')` 只打一次 fin（第一轮正常走到 finally），break
     * 那一轮的 fin 完全消失。下面几条把三条出口（正常走完 / break / continue）
     * 都钉住。 */
    Case {
        name: "for_break_finally",
        src: "for i in range(3):\n    try:\n        if i == 1:\n            break\n    finally:\n        print('fin')\nprint('after', i)",
        expect: "fin\nfin\nafter 1\n",
    },
    Case {
        name: "while_break_finally",
        src: "i = 0\nwhile i < 5:\n    i += 1\n    try:\n        if i == 2:\n            break\n        print(i)\n    finally:\n        print('w')\nprint('done', i)",
        expect: "1\nw\nw\ndone 2\n",
    },
    Case {
        name: "while_continue_finally",
        src: "x = 0\nwhile x < 3:\n    x += 1\n    try:\n        if x == 2:\n            continue\n        print('body', x)\n    finally:\n        print('fin', x)\nprint('end', x)",
        expect: "body 1\nfin 1\nfin 2\nbody 3\nfin 3\nend 3\n",
    },
    Case {
        name: "for_break_nested_finally",
        src: "for i in range(3):\n    try:\n        try:\n            if i == 1:\n                break\n        finally:\n            print('in')\n    finally:\n        print('out')\nprint('end')",
        expect: "in\nout\nin\nout\nend\n",
    },
    Case {
        name: "for_break_finally_except",
        src: "for i in range(4):\n    try:\n        if i == 1:\n            raise ValueError\n        if i == 3:\n            break\n        print('body', i)\n    except ValueError:\n        print('caught')\n    finally:\n        print('fin')\nprint('done')",
        expect: "body 0\nfin\ncaught\nfin\nbody 2\nfin\nfin\ndone\n",
    },
    Case {
        name: "for_continue_finally_accum",
        src: "n = 0\nfor i in range(5):\n    try:\n        if i % 2 == 0:\n            continue\n        n += i\n    finally:\n        n += 1\nprint(n)",
        expect: "9\n",
    },
    /* `return` 写在 finally 里时压过还没执行的 break（CPython 同款）。 */
    Case {
        name: "def_break_finally_return_wins",
        src: "def f():\n    for i in range(3):\n        try:\n            break\n        finally:\n            return 9\n    return 0\nprint(f())",
        expect: "9\n",
    },
    Case {
        name: "def_break_finally_deep",
        src: "def f(n):\n    t = 0\n    for i in range(n):\n        try:\n            try:\n                try:\n                    if i == 2:\n                        break\n                finally:\n                    t += 1\n            finally:\n                t += 10\n        finally:\n            t += 100\n    return t\nprint(f(5))",
        expect: "333\n",
    },
    Case {
        name: "for_break_finally_many_iter",
        src: "s = 0\nfor i in range(50):\n    try:\n        if i == 25:\n            break\n    finally:\n        s += 1\nprint(s)",
        expect: "26\n",
    },
    /* `def` 以前只是个占位：编译成 `LOAD_CONST 0`（None）+ MAKE_FUNCTION，
     * 函数对象里根本没有 code，调用它等于让 VM 带着 NULL code 建帧。 */
    Case {
        name: "def_return",
        src: "def add(a, b):\n    return a + b\nprint(add(2, 3))",
        expect: "5\n",
    },
    Case {
        name: "def_no_args",
        src: "def greet():\n    print('hi')\ngreet()",
        expect: "hi\n",
    },
    Case {
        name: "def_implicit_none",
        src: "def f():\n    pass\nprint(f())",
        expect: "None\n",
    },
    /* Locals must not leak into the module namespace: `x` inside the function
     * is a different variable from the module-level `x`. */
    Case {
        name: "def_local_shadow",
        src: "x = 1\ndef f():\n    x = 2\n    return x\nprint(f(), x)",
        expect: "2 1\n",
    },
    Case {
        name: "def_param_shadow",
        src: "def f(x):\n    x = x + 1\n    return x\nprint(f(1))",
        expect: "2\n",
    },
    Case {
        name: "def_recursion",
        src: "def fact(n):\n    if n <= 1:\n        return 1\n    return n * fact(n - 1)\nprint(fact(5))",
        expect: "120\n",
    },
    Case {
        name: "def_loop_local",
        src: "def total(n):\n    s = 0\n    for i in range(1, n + 1):\n        s += i\n    return s\nprint(total(4))",
        expect: "10\n",
    },
    Case {
        name: "def_early_return",
        src: "def first_even(l):\n    for v in l:\n        if v % 2 == 0:\n            return v\n    return -1\nprint(first_even([1, 3, 4, 6]))",
        expect: "4\n",
    },
    Case {
        name: "def_global_decl",
        src: "g = 0\ndef bump():\n    global g\n    g += 1\nbump()\nbump()\nprint(g)",
        expect: "2\n",
    },
    Case {
        name: "def_calls_def",
        src: "def sq(x):\n    return x * x\ndef sum_sq(a, b):\n    return sq(a) + sq(b)\nprint(sum_sq(3, 4))",
        expect: "25\n",
    },
    Case {
        name: "def_nested",
        src: "def outer():\n    def inner(x):\n        return x + 1\n    return inner(2)\nprint(outer())",
        expect: "3\n",
    },
    Case {
        name: "def_while_break",
        src: "def first_above(limit):\n    i = 0\n    while 1:\n        i += 1\n        if i * i > limit:\n            break\n    return i\nprint(first_above(10))",
        expect: "4\n",
    },
    Case {
        name: "def_return_in_try",
        src: "def f():\n    try:\n        raise ValueError('bad')\n    except ValueError:\n        return 'caught'\nprint(f())",
        expect: "caught\n",
    },
    Case {
        name: "def_print_then_return",
        src: "def show(a, b):\n    print(a, b)\n    return a + b\nr = show(1, 2)\nprint(r)",
        expect: "1 2\n3\n",
    },
    /* 参数个数不匹配必须报 TypeError，而不是把多的参数丢掉、少的留成 NULL。 */
    Case {
        name: "def_arity_error",
        src: "def f(a):\n    return a\ntry:\n    print(f(1, 2))\nexcept TypeError:\n    print('arity')",
        expect: "arity\n",
    },
    Case {
        name: "def_return_list",
        src: "def pair():\n    return [1, 2]\nl = pair()\nprint(l[0], l[1])",
        expect: "1 2\n",
    },
    /* ---- return must go through `finally` (第 190 批) ---- */
    Case {
        name: "def_return_finally",
        src: "def f():\n    try:\n        return 1\n    finally:\n        print('fin')\nprint(f())",
        expect: "fin\n1\n",
    },
    Case {
        name: "def_return_finally_nested",
        src: "def f():\n    try:\n        try:\n            return 1\n        finally:\n            print('inner')\n    finally:\n        print('outer')\nprint(f())",
        expect: "inner\nouter\n1\n",
    },
    Case {
        name: "def_return_in_except_finally",
        src: "def f():\n    try:\n        raise ValueError\n    except ValueError:\n        return 9\n    finally:\n        print('fin')\nprint(f())",
        expect: "fin\n9\n",
    },
    Case {
        name: "def_return_finally_raise",
        src: "def f():\n    try:\n        return 1\n    finally:\n        raise ValueError('boom')\ntry:\n    print(f())\nexcept ValueError:\n    print('caught')",
        expect: "caught\n",
    },
    Case {
        name: "def_return_loop_finally",
        src: "def f():\n    for i in range(5):\n        try:\n            if i == 2:\n                return i\n        finally:\n            print(i)\n    return -1\nprint(f())",
        expect: "0\n1\n2\n2\n",
    },
    Case {
        name: "def_finally_return_wins",
        src: "def f():\n    try:\n        return 1\n    finally:\n        return 2\nprint(f())",
        expect: "2\n",
    },
    Case {
        name: "def_return_try_except_skips_handler",
        src: "def f():\n    try:\n        return 5\n    except ValueError:\n        return 6\nprint(f())",
        expect: "5\n",
    },
    Case {
        name: "def_try_return_then_finally_flow",
        src: "def f():\n    try:\n        try:\n            raise ValueError\n        except ValueError:\n            return 7\n    finally:\n        print('f')\nprint(f())",
        expect: "f\n7\n",
    },
    /* Name table budget regression: names are stored as (u16 len + bytes), so a
     * name longer than the 8-byte pointer slot used to overflow the code blob
     * and come back truncated ("ValueErr"), which made the function's
     * LOAD_GLOBAL resolve nothing. */
    Case {
        name: "def_long_name_error_cross_frame",
        src: "def g():\n    raise ValueError('boom')\ntry:\n    g()\nexcept ValueError:\n    print('caught')",
        expect: "caught\n",
    },
    /* print() / str() / repr() used to answer "<object>" for every container.
     * Expectations below are CPython 3 output. */
    Case {
        name: "print_list_repr",
        src: "l = [1, 2, 3]\nprint(l)\nprint([])\nprint(['a', 'b'])",
        expect: "[1, 2, 3]\n[]\n['a', 'b']\n",
    },
    Case {
        name: "print_nested_list",
        src: "print([[1, 2], [3]])\nprint([None, True, False])",
        expect: "[[1, 2], [3]]\n[None, True, False]\n",
    },
    Case {
        name: "print_tuple_repr",
        src: "print((1, 2))\nprint((1,))\nprint(())",
        expect: "(1, 2)\n(1,)\n()\n",
    },
    Case {
        name: "print_dict_repr",
        src: "print({'k': 1})\nprint({})\nprint({'k': [1]})",
        expect: "{'k': 1}\n{}\n{'k': [1]}\n",
    },
    Case {
        name: "print_set_literal",
        src: "print({'x'})\nprint(set())",
        expect: "{'x'}\nset()\n",
    },
    Case {
        name: "set_literal_len",
        src: "s = {'a', 'b'}\nprint(len(s))\nprint('a' in s)",
        expect: "2\nTrue\n",
    },
    Case {
        name: "repr_quotes",
        src: "print(repr('hi'))\nprint(repr(\"it's\"))\nprint(repr('a\"b'))",
        expect: "'hi'\n\"it's\"\n'a\"b'\n",
    },
    Case {
        name: "list_str_escapes",
        src: "print(['a\\nb', 'tab\\there', 'q\\\\z'])",
        expect: "['a\\nb', 'tab\\there', 'q\\\\z']\n",
    },
    Case {
        name: "float_keeps_point",
        src: "print(1.0)\nprint(3.5)\nprint(str(2.0))",
        expect: "1.0\n3.5\n2.0\n",
    },
    Case {
        name: "str_of_list",
        src: "print(str([1, 2]))\nprint('x' + str([1]))",
        expect: "[1, 2]\nx[1]\n",
    },
    Case {
        name: "exc_message_str",
        src: "try:\n    raise ValueError('bad thing')\nexcept ValueError as e:\n    print(e)",
        expect: "bad thing\n",
    },
    Case {
        name: "exc_message_repr",
        src: "try:\n    raise ValueError('bad thing')\nexcept ValueError as e:\n    print(repr(e))",
        expect: "ValueError('bad thing')\n",
    },
    /* `assert` used to be dropped by the parser (it hit the catch-all arm and
     * reported "'match' not supported"), so `assert 1 == 2` never raised.
     * Expectations are CPython 3 output. */
    Case {
        name: "assert_passes",
        src: "assert True\nprint('ok')",
        expect: "ok\n",
    },
    Case {
        name: "assert_caught",
        src: "try:\n    assert 1 == 2, 'nope'\nexcept AssertionError as e:\n    print('caught', e)",
        expect: "caught nope\n",
    },
    Case {
        name: "assert_message_is_lazy",
        src: "def se():\n    print('side')\n    return 'm'\nassert True, se()\nprint('done')",
        expect: "done\n",
    },
    Case {
        name: "assert_in_function",
        src: "def f(n):\n    assert n > 0, 'must'\n    return n * 2\ntry:\n    f(0)\nexcept AssertionError as e:\n    print('bad', e)\nprint(f(2))",
        expect: "bad must\n4\n",
    },
    Case {
        name: "assert_without_message",
        src: "try:\n    assert False\nexcept AssertionError as e:\n    print(repr(str(e)))",
        expect: "''\n",
    },
    /* ';' separates statements on one line. It used to reach parse_stmt() as
     * an operator token, produce null and throw the rest of the line away. */
    Case {
        name: "semicolon_statements",
        src: "x = 1; y = 2\nprint(x + y)",
        expect: "3\n",
    },
    Case {
        name: "semicolon_in_oneliner",
        src: "if True: print('a'); print('b')\nprint('c')",
        expect: "a\nb\nc\n",
    },
    /* Adjacent string literals concatenate; the parser used to keep only the
     * first one and silently drop the rest. */
    Case {
        name: "implicit_str_concat",
        src: "print('ab' 'cd')\nprint('py' 'th' 'on')",
        expect: "abcd\npython\n",
    },
    Case {
        name: "implicit_concat_in_container",
        src: "print(['x' 'y'])\nprint(('p' 'q',))",
        expect: "['xy']\n('pq',)\n",
    },
    /* Newlines inside ( [ { are not logical line ends: before the lexer tracked
     * bracket depth, the continuation line was parsed as a new statement. */
    Case {
        name: "implicit_concat_multiline",
        src: "print('a'\n      'b')",
        expect: "ab\n",
    },
    Case {
        name: "multiline_list_for",
        src: "for i in [\n    1, 2,\n    3,\n]:\n    print(i)",
        expect: "1\n2\n3\n",
    },
    /* A trailing comma used to flip `{'k': 1,}` into a *set* of keys. */
    Case {
        name: "dict_trailing_comma",
        src: "d = {'k': 1,}\nprint(d['k'])\nprint(d)",
        expect: "1\n{'k': 1}\n",
    },
    /* `del obj[k]` was compiled as "store NULL at obj[k]": the entry stayed,
     * printed as None, and len() never moved. */
    Case {
        name: "dict_del_subscr",
        src: "d = {'a': 1, 'b': 2}\ndel d['a']\nprint(len(d))\nprint('a' in d)\nprint(d['b'])",
        expect: "1\nFalse\n2\n",
    },
    Case {
        name: "list_del_subscr",
        src: "l = [1, 2, 3, 4]\ndel l[1]\nprint(l)\ndel l[0]\nprint(l)\nprint(len(l))",
        expect: "[1, 3, 4]\n[3, 4]\n2\n",
    },
    Case {
        name: "list_del_negative_index",
        src: "l = [1, 2, 3]\ndel l[-1]\nprint(l)",
        expect: "[1, 2]\n",
    },
    /* Missing key / index must raise, not silently succeed. */
    Case {
        name: "dict_del_missing_key",
        src: "d = {'a': 1}\ntry:\n    del d['zz']\nexcept KeyError:\n    print('KeyError')\nprint(len(d))",
        expect: "KeyError\n1\n",
    },
    Case {
        name: "list_del_out_of_range",
        src: "l = [1]\ntry:\n    del l[5]\nexcept IndexError:\n    print('IndexError')\nprint(l)",
        expect: "IndexError\n[1]\n",
    },
    /* Deleting in the middle of an open-addressing cluster used to clear the
     * slot outright, which cut the probe chain and hid every key inserted after
     * the deleted one. */
    Case {
        name: "dict_del_keeps_probe_chain",
        src: "d = {}\ni = 0\nwhile i < 12:\n    d['k' + str(i)] = i\n    i = i + 1\ndel d['k0']\ndel d['k1']\ndel d['k5']\nprint(len(d))\nprint(d['k2'], d['k6'], d['k11'])\nd['k0'] = 100\nprint(d['k0'], len(d))",
        expect: "9\n2 6 11\n100 10\n",
    },
    /* Dict literals recorded their pairs in reverse (OP_BUILD_DICT popped
     * straight into the table), so repr() printed the source backwards. */
    Case {
        name: "dict_literal_insertion_order",
        src: "print({'b': 1, 'a': 2, 'c': 3})",
        expect: "{'b': 1, 'a': 2, 'c': 3}\n",
    },
    Case {
        name: "dict_order_after_delete_and_reinsert",
        src: "d = {'a': 1, 'b': 2, 'c': 3}\ndel d['b']\nd['b'] = 9\nprint(d)",
        expect: "{'a': 1, 'c': 3, 'b': 9}\n",
    },
    Case {
        name: "dict_order_survives_growth",
        src: "d = {}\ni = 0\nwhile i < 8:\n    d['x' + str(i)] = i\n    i = i + 1\nprint(d)",
        expect: "{'x0': 0, 'x1': 1, 'x2': 2, 'x3': 3, 'x4': 4, 'x5': 5, 'x6': 6, 'x7': 7}\n",
    },
    Case {
        name: "set_len_after_literal",
        src: "s = {'p', 'q'}\nprint(len(s))",
        expect: "2\n",
    },
    /* Keyword arguments. parse_call called parse_expr() on `end=''`, so the
     * `=` stayed on the token stream, the statement failed to parse and the
     * resync threw the whole line away — `print(i, end=' ')` in a loop printed
     * nothing at all. These cases pin both the output and the error paths. */
    Case {
        name: "print_kw_end",
        src: "print('a', end='')\nprint('b')",
        expect: "ab\n",
    },
    Case {
        name: "print_kw_sep",
        src: "print(1, 2, sep='-')\nprint(3)",
        expect: "1-2\n3\n",
    },
    Case {
        name: "print_kw_sep_end",
        src: "print(1, 2, sep='|', end='!')\nprint('z')",
        expect: "1|2!z\n",
    },
    Case {
        name: "print_kw_sep_none",
        src: "print('a', 'b', sep=None)",
        expect: "a b\n",
    },
    Case {
        name: "print_kw_in_loop",
        src: "i = 0\nwhile i < 3:\n    print(i, end=' ')\n    i = i + 1\nprint()\nprint('done')",
        expect: "0 1 2 \ndone\n",
    },
    Case {
        name: "call_kw_binds_by_name",
        src: "def f(a, b):\n    return a * 10 + b\nprint(f(b=2, a=3))",
        expect: "32\n",
    },
    Case {
        name: "call_kw_mixed_positional",
        src: "def f(a, b):\n    return a * 100 + b\nprint(f(4, b=7))",
        expect: "407\n",
    },
    Case {
        name: "call_kw_duplicate_raises",
        src: "def f(a, b):\n    return a\nx = 0\ntry:\n    f(1, a=2)\nexcept TypeError:\n    x = 1\nprint(x)",
        expect: "1\n",
    },
    Case {
        name: "call_kw_unknown_raises",
        src: "def f(a, b):\n    return a\nx = 0\ntry:\n    f(1, c=2)\nexcept TypeError:\n    x = 1\nprint(x)",
        expect: "1\n",
    },
    Case {
        name: "dict_from_kwargs",
        src: "d = dict(a=1, b=2)\nprint(d)",
        expect: "{'a': 1, 'b': 2}\n",
    },
    /* `*` / `**` unpacking. The star used to stay on the token stream, so
     * `print(*[1, 2])` printed "None 2" and `f(**d)` did not parse at all
     * (the whole statement vanished, or the call died with rc=-1). */
    Case {
        name: "star_positional_list",
        src: "print(*[1, 2])",
        expect: "1 2\n",
    },
    Case {
        name: "star_with_sep",
        src: "print(*[1, 2], sep='-')",
        expect: "1-2\n",
    },
    Case {
        name: "star_between_plain_args",
        src: "print(0, *[1, 2], 3)",
        expect: "0 1 2 3\n",
    },
    Case {
        name: "star_string",
        src: "print(*'ab')",
        expect: "a b\n",
    },
    Case {
        name: "star_empty_list",
        src: "print('a', *[], 'b')",
        expect: "a b\n",
    },
    Case {
        name: "star_twice",
        src: "print(*[1, 2], *[3, 4])",
        expect: "1 2 3 4\n",
    },
    Case {
        name: "starstar_dict",
        src: "def f(a, b):\n    return a * 10 + b\nprint(f(**{'a': 5, 'b': 6}))",
        expect: "56\n",
    },
    Case {
        name: "starstar_plus_keyword",
        src: "def f(a, b):\n    return a * 10 + b\nprint(f(**{'a': 5}, b=7))",
        expect: "57\n",
    },
    Case {
        name: "starstar_with_positional",
        src: "def f(a, b):\n    return a * 10 + b\nd = {'b': 6}\nprint(f(2, **d))",
        expect: "26\n",
    },
    Case {
        name: "dict_iterates_keys",
        src: "d = {'x': 1, 'y': 2}\nfor k in d:\n    print(k)",
        expect: "x\ny\n",
    },
    Case {
        name: "starstar_unknown_raises",
        src: "def f(a, b):\n    return a\nx = 0\ntry:\n    f(**{'x': 1})\nexcept TypeError:\n    x = 1\nprint(x)",
        expect: "1\n",
    },
    Case {
        name: "star_not_iterable_raises",
        src: "def f(a, b):\n    return a\nx = 0\ntry:\n    f(*5)\nexcept TypeError:\n    x = 1\nprint(x)",
        expect: "1\n",
    },
    /* `*` / `**` inside a literal. The parser used to hand the star to
     * parse_expr(), which produced a null/None element: `[*a, 9]` came out as
     * `[]` and `{**d, 'b': 2}` fell into the set branch (printed `set()`). */
    Case {
        name: "list_star_in_literal",
        src: "l = [0, *[1, 2], 3]\nprint(l)",
        expect: "[0, 1, 2, 3]\n",
    },
    Case {
        name: "list_star_ident",
        src: "a = [7, 8]\nprint([*a, 9])",
        expect: "[7, 8, 9]\n",
    },
    Case {
        name: "list_star_empty",
        src: "print([*[], 1])",
        expect: "[1]\n",
    },
    Case {
        name: "list_star_str",
        src: "print([*'ab'])",
        expect: "['a', 'b']\n",
    },
    Case {
        name: "list_two_stars",
        src: "a = [1]\nb = [2, 3]\nprint([*a, 0, *b])",
        expect: "[1, 0, 2, 3]\n",
    },
    Case {
        name: "tuple_star_middle",
        src: "a = [1, 2]\nprint((*a, 3))",
        expect: "(1, 2, 3)\n",
    },
    Case {
        name: "tuple_star_only",
        src: "print((*[10],))",
        expect: "(10,)\n",
    },
    Case {
        name: "dict_star_literal",
        src: "d = {'a': 1}\nprint({**d, 'b': 2})",
        expect: "{'a': 1, 'b': 2}\n",
    },
    Case {
        name: "dict_star_override",
        src: "print({**{'a': 1}, 'a': 2})",
        expect: "{'a': 2}\n",
    },
    Case {
        name: "dict_star_int_keys",
        src: "print({**{1: 'a'}, 2: 'b'})",
        expect: "{1: 'a', 2: 'b'}\n",
    },
    Case {
        name: "set_star_literal",
        src: "s = {*[1, 2], 3}\nprint(len(s))\nprint(1 in s)",
        expect: "3\nTrue\n",
    },
    Case {
        name: "nested_star_literal",
        src: "print([*[1, [2, *[3]]], 4])",
        expect: "[1, [2, 3], 4]\n",
    },
    /* `def f(*args)` / `def f(**kw)`. The signature loop only accepted a plain
     * Name, so the star hit error("expected argument name") + break and the
     * function was compiled with nargs = 0: every call with an argument was a
     * TypeError, and `args` / `kw` never existed at all. */
    Case {
        name: "def_varargs_len",
        src: "def f(*args):\n    print(len(args))\nf()\nf(1)\nf(1, 2, 3)",
        expect: "0\n1\n3\n",
    },
    Case {
        name: "def_varargs_repr",
        src: "def f(*args):\n    print(args)\nf()\nf('a')\nf(1, 2, 3)",
        expect: "()\n('a',)\n(1, 2, 3)\n",
    },
    Case {
        name: "def_varargs_sum",
        src: "def total(*vals):\n    s = 0\n    for v in vals:\n        s = s + v\n    return s\nprint(total())\nprint(total(5))\nprint(total(1, 2, 3))",
        expect: "0\n5\n6\n",
    },
    Case {
        name: "def_kwargs_len_repr",
        src: "def h(**kw):\n    print(len(kw))\n    print(kw)\nh()\nh(x=1, y=2)",
        expect: "0\n{}\n2\n{'x': 1, 'y': 2}\n",
    },
    Case {
        name: "def_kwargs_lookup",
        src: "def h(**kw):\n    print(kw['b'])\nh(a=1, b=2)",
        expect: "2\n",
    },
    Case {
        name: "def_fixed_plus_varargs",
        src: "def g(a, *rest):\n    print(a)\n    print(rest)\ng(10)\ng(10, 20, 30)",
        expect: "10\n()\n10\n(20, 30)\n",
    },
    Case {
        name: "def_fixed_plus_kwargs",
        src: "def k(a, **kw):\n    print(a)\n    print(kw)\nk(1)\nk(1, b=2, c=3)",
        expect: "1\n{}\n1\n{'b': 2, 'c': 3}\n",
    },
    Case {
        name: "def_varargs_and_kwargs",
        src: "def m(a, *args, **kw):\n    print(a, args, kw)\nm(1)\nm(1, 2, 3)\nm(1, 2, 3, z=9)\nm(1, q=8)",
        expect: "1 () {}\n1 (2, 3) {}\n1 (2, 3) {'z': 9}\n1 () {'q': 8}\n",
    },
    Case {
        name: "def_varargs_unpacked_call",
        src: "def g(*args):\n    print(args)\ng(*[4, 5])\ng(*[4], **{})",
        expect: "(4, 5)\n(4,)\n",
    },
    Case {
        name: "def_kwargs_unpacked_call",
        src: "def h(x, **kw):\n    print(x)\n    print(kw)\nh(1, **{'k': 7})",
        expect: "1\n{'k': 7}\n",
    },
    Case {
        name: "def_varargs_loop_calls",
        src: "def inner(n):\n    return n * 2\ndef outer(*vals):\n    total = 0\n    for v in vals:\n        total = total + inner(v)\n    return total\nprint(outer(1, 2, 3))",
        expect: "12\n",
    },
    Case {
        name: "def_kwargs_dict_ops",
        src: "def f(**kw):\n    print(len(kw))\n    print('a' in kw)\nf(a=1, b=2)",
        expect: "2\nTrue\n",
    },
    Case {
        name: "def_kwargs_forwarded",
        src: "def show(**kw):\n    print(kw)\ndef pass_through(**kw):\n    show(**kw)\nshow(a=1)\npass_through(b=2)",
        expect: "{'a': 1}\n{'b': 2}\n",
    },
    /* 回归对照：普通 def 的参数绑参路径必须完全不变（旧版本也是这两条）。 */
    Case {
        name: "def_plain_params_still_bind",
        src: "def f(a, b):\n    print(a)\n    print(b)\nf(1, 2)\nf(a=1, b=2)\nf(1, b=2)",
        expect: "1\n2\n1\n2\n1\n2\n",
    },
    /* Container / str methods. py_get_attr knew nothing about a list, dict, str
     * or set receiver, so `a.append(1)` loaded NULL, py_call turned that into
     * None and the statement quietly did nothing — the element was never
     * appended and no error was raised. These cases pin the mutations (not just
     * the return values) plus dict.get's two shapes. */
    Case {
        name: "method_list_append",
        src: "a = []\na.append(1)\na.append(2)\nprint(a)\nprint(len(a))",
        expect: "[1, 2]\n2\n",
    },
    Case {
        name: "method_list_mutate",
        src: "a = [1, 2, 3]\na.insert(0, 0)\nprint(a)\nprint(a.pop(0))\na.remove(2)\nprint(a)\nprint(a.index(3))\nprint(a.count(1))\na.reverse()\nprint(a)",
        expect: "[0, 1, 2, 3]\n0\n[1, 3]\n1\n1\n[3, 1]\n",
    },
    Case {
        name: "method_list_copy_sort",
        src: "a = [3, 1, 2]\na.sort()\nprint(a)\nb = a.copy()\nb.append(4)\nprint(a)\nprint(b)\nc = [2, 1]\nc.sort(reverse=True)\nprint(c)\na.clear()\nprint(a)",
        expect: "[1, 2, 3]\n[1, 2, 3]\n[1, 2, 3, 4]\n[2, 1]\n[]\n",
    },
    Case {
        name: "method_list_extend",
        src: "a = [1]\na.extend([2, 3])\na.extend('xy')\nprint(a)",
        expect: "[1, 2, 3, 'x', 'y']\n",
    },
    Case {
        name: "method_dict_get_keys",
        src: "d = {'a': 1, 'b': 2}\nprint(d.get('a'))\nprint(d.get('z'))\nprint(d.get('z', 0))\nfor k in d.keys():\n    print(k)\nfor v in d.values():\n    print(v)",
        expect: "1\nNone\n0\na\nb\n1\n2\n",
    },
    Case {
        name: "method_dict_items",
        src: "d = {'a': 1, 'b': 2}\nfor kv in d.items():\n    print(kv[0], kv[1])",
        expect: "a 1\nb 2\n",
    },
    Case {
        name: "method_dict_pop_setdefault",
        src: "d = {'a': 1}\nprint(d.pop('a'))\nprint(d)\nprint(d.setdefault('c', 3))\nprint(d.setdefault('c', 9))\nprint(d)",
        expect: "1\n{}\n3\n3\n{'c': 3}\n",
    },
    Case {
        name: "method_dict_update_clear",
        src: "d = {'a': 1}\nd.update({'b': 2})\nprint(d)\ne = d.copy()\ne.clear()\nprint(d)\nprint(e)",
        expect: "{'a': 1, 'b': 2}\n{'a': 1, 'b': 2}\n{}\n",
    },
    Case {
        name: "method_str_split",
        src: "print('a,b,,c'.split(','))\nprint('  a  b '.split())\nprint('a-b-c'.split('-', 1))",
        expect: "['a', 'b', '', 'c']\n['a', 'b']\n['a', 'b-c']\n",
    },
    Case {
        name: "method_str_strip_case",
        src: "print('  hi  '.strip())\nprint('**hi**'.strip('*'))\nprint('Hello'.upper())\nprint('Hello'.lower())",
        expect: "hi\nhi\nHELLO\nhello\n",
    },
    Case {
        name: "method_str_replace_join",
        src: "print('abcabc'.replace('a', 'z', 1))\nprint('-'.join(['a', 'b', 'c']))",
        expect: "zbcabc\na-b-c\n",
    },
    Case {
        name: "method_str_find_test",
        src: "print('hello world'.find('o'))\nprint('hello world'.find('z'))\nprint('123'.isdigit())\nprint('12a'.isdigit())",
        expect: "4\n-1\nTrue\nFalse\n",
    },
    Case {
        name: "method_set_ops",
        src: "s = {1, 2}\ns.add(3)\ns.discard(1)\nprint(s)\nt = s.copy()\nt.add(4)\nprint(s)\nprint(t)",
        expect: "{2, 3}\n{2, 3}\n{2, 3, 4}\n",
    },
    Case {
        name: "method_on_call_result",
        src: "print('a,b'.split(',').count('a'))",
        expect: "1\n",
    },
    /* The same calls from inside a function. These failed even after the method
     * table existed: a function body is compiled by its own Compiler that only
     * collects varnames, so the attribute name was never interned and
     * name_index() fell back to 0 — `lst.append` looked up names[0] (usually
     * "out") and the call silently did nothing. */
    Case {
        name: "method_in_function",
        src: "def build(*vals):\n    out = []\n    for v in vals:\n        out.append(v)\n    return out\nprint(build(1, 2, 3))\nprint(' '.join(build('a', 'b')))",
        expect: "[1, 2, 3]\na b\n",
    },
    Case {
        name: "method_dict_in_function",
        src: "def count_chars(s):\n    d = {}\n    for c in s:\n        n = d.get(c, 0)\n        d[c] = n + 1\n    return d\nprint(count_chars('aba'))",
        expect: "{'a': 2, 'b': 1}\n",
    },
    Case {
        name: "method_str_in_function",
        src: "def words(line):\n    parts = line.split(',')\n    out = []\n    for p in parts:\n        out.append(p.strip())\n    return out\nprint(words(' a , b ,c '))",
        expect: "['a', 'b', 'c']\n",
    },
    /* "Missing is not None". A missing attribute or an unbound name used to push
     * a NULL operand-stack slot that every later opcode read as None, so
     * `obj.nope()` ran, printed nothing and exited 0. These cases assert the
     * exception CPython raises, and for plain receivers the exact message. */
    Case {
        name: "missing_attr_raises",
        src: "try:\n    print([1, 2].missing)\nexcept AttributeError:\n    print('attr caught')",
        expect: "attr caught\n",
    },
    Case {
        name: "missing_attr_message",
        src: "try:\n    [1, 2].missing\nexcept AttributeError as e:\n    print(e)",
        expect: "'list' object has no attribute 'missing'\n",
    },
    Case {
        name: "missing_attr_on_str",
        src: "try:\n    print('abc'.nope(1))\nexcept AttributeError as e:\n    print('call:', e)",
        expect: "call: 'str' object has no attribute 'nope'\n",
    },
    Case {
        name: "missing_name_raises",
        src: "try:\n    print(nope_name)\nexcept NameError as e:\n    print('name:', e)",
        expect: "name: name 'nope_name' is not defined\n",
    },
    Case {
        name: "missing_name_in_function",
        src: "def f():\n    return other_missing\ntry:\n    f()\nexcept NameError as e:\n    print('fn:', e)",
        expect: "fn: name 'other_missing' is not defined\n",
    },
    Case {
        name: "store_attr_on_int",
        src: "try:\n    (5).x = 1\nexcept AttributeError:\n    print('int attr store refused')",
        expect: "int attr store refused\n",
    },
    Case {
        name: "store_attr_on_str",
        src: "try:\n    'abc'.foo = 1\nexcept AttributeError:\n    print('str attr store refused')",
        expect: "str attr store refused\n",
    },
    /* `del obj.name` used to store NULL into the dict instead of removing the
     * key; the entry stayed and `obj.name` read back as "never set". */
    Case {
        name: "del_attr_instance",
        src: "class C:\n    pass\nc = C()\nc.k = 3\nprint(c.k)\ndel c.k\ntry:\n    print(c.k)\nexcept AttributeError as e:\n    print('gone:', e)",
        expect: "3\ngone: 'C' object has no attribute 'k'\n",
    },
    Case {
        name: "del_attr_twice",
        src: "class Zed:\n    pass\nz = Zed()\nz.k = 1\ndel z.k\ntry:\n    del z.k\nexcept AttributeError as e:\n    print('twice:', e)",
        expect: "twice: 'Zed' object has no attribute 'k'\n",
    },
    /* Every class used to be named after constant #0 (the class-name operand was
     * a hard-coded `LOAD_CONST 0`), and OP_BUILD_CLASS popped a namespace dict
     * the compiler never emitted, so the name came from a random stack slot. */
    Case {
        name: "class_name_in_error",
        src: "class Widget:\n    pass\nw = Widget()\ntry:\n    w.paint\nexcept AttributeError as e:\n    print(e)",
        expect: "'Widget' object has no attribute 'paint'\n",
    },
    Case {
        name: "inherited_class_name",
        src: "class Base:\n    pass\nclass Derived(Base):\n    pass\nd = Derived()\ntry:\n    d.gone\nexcept AttributeError as e:\n    print(e)",
        expect: "'Derived' object has no attribute 'gone'\n",
    },
    /* A `class` body was never compiled: the statement emitted a BUILD_CLASS
     * and dropped the body entirely, so the class had no attributes, no
     * methods, and `C(...)` built an empty instance without running
     * `__init__`. The body is now a code object run in a fresh namespace, and
     * an instance attribute lookup on a function returns a bound method. */
    Case {
        name: "class_attr_and_init",
        src: "class P:\n    k = 5\n    def __init__(self, v):\n        self.v = v\np = P(7)\nprint(p.k, p.v)",
        expect: "5 7\n",
    },
    Case {
        name: "class_method_call",
        src: "class P:\n    def __init__(self, a, b):\n        self.a = a\n        self.b = b\n    def total(self):\n        return self.a + self.b\nprint(P(2, 3).total())",
        expect: "5\n",
    },
    Case {
        name: "class_method_mutates",
        src: "class Box:\n    def __init__(self):\n        self.n = 0\n    def add(self, k):\n        self.n = self.n + k\n        return self.n\nb = Box()\nprint(b.add(3), b.add(4))",
        expect: "3 7\n",
    },
    Case {
        name: "class_body_sees_earlier",
        src: "class C:\n    a = 2\n    b = a * 3\nprint(C.a, C.b)",
        expect: "2 6\n",
    },
    /* Class-level bindings belong to the class namespace, not the module: they
     * used to be either dropped or (once the body compiled) leaked. */
    Case {
        name: "class_attr_not_global",
        src: "class C:\n    hidden = 1\nprint(C.hidden)\ntry:\n    print(hidden)\nexcept NameError as e:\n    print(e)",
        expect: "1\nname 'hidden' is not defined\n",
    },
    Case {
        name: "subclass_inherits_method",
        src: "class A:\n    def who(self):\n        return 'A'\nclass B(A):\n    def __init__(self, n):\n        self.n = n\n    def who(self):\n        return 'B'\nb = B(3)\nprint(b.who(), b.n)",
        expect: "B 3\n",
    },
    Case {
        name: "method_keywords",
        src: "class P:\n    def __init__(self, x):\n        self.x = x\n    def plus(self, d):\n        return self.x + d\np = P(x=4)\nprint(p.plus(d=5))",
        expect: "9\n",
    },
    /* `C.m(C(...))` — a class attribute keeps the plain function, so `self` is
     * passed explicitly, exactly like CPython. */
    Case {
        name: "unbound_method_on_class",
        src: "class P:\n    def __init__(self, x):\n        self.x = x\n    def twice(self):\n        return self.x * 2\nprint(P.twice(P(4)))",
        expect: "8\n",
    },
    Case {
        name: "class_missing_method",
        src: "class P:\n    pass\np = P()\ntry:\n    p.total()\nexcept AttributeError as e:\n    print(e)",
        expect: "'P' object has no attribute 'total'\n",
    },
    /* `/`, `//` and `%` by zero pushed NULL, which every later opcode read as
     * None: `print(1 / 0)` printed "None" and `except ZeroDivisionError` never
     * fired. The numeric helpers already refuse a zero divisor, so the VM now
     * raises what CPython raises (TypeError for non-numeric operands). */
    Case {
        name: "div_zero_int",
        src: "try:\n    print(1 / 0)\nexcept ZeroDivisionError:\n    print('div0')",
        expect: "div0\n",
    },
    Case {
        name: "floordiv_zero",
        src: "try:\n    print(1 // 0)\nexcept ZeroDivisionError:\n    print('floordiv0')",
        expect: "floordiv0\n",
    },
    Case {
        name: "mod_zero",
        src: "try:\n    print(1 % 0)\nexcept ZeroDivisionError:\n    print('mod0')",
        expect: "mod0\n",
    },
    Case {
        name: "float_div_zero",
        src: "try:\n    print(1.0 / 0.0)\nexcept ZeroDivisionError:\n    print('fdiv0')",
        expect: "fdiv0\n",
    },
    Case {
        name: "div_type_error",
        src: "try:\n    print('a' / 2)\nexcept TypeError:\n    print('type err')",
        expect: "type err\n",
    },
    Case {
        name: "div_normal",
        src: "print(7 / 2)\nprint(7 // 2)\nprint(7 % 3)",
        expect: "3.5\n3\n1\n",
    },
    /* Closures. A local that a nested `def` / `class` reads lives in a cell, and
     * the nested code object reaches it through the closure tuple. Before this
     * the compiler had a stub for `nonlocal` and every nested function read an
     * outer local as a global, i.e. NameError as soon as it was called. */
    Case {
        name: "closure_factory",
        src: "def make_adder(n):\n    def add(x):\n        return x + n\n    return add\na = make_adder(5)\nb = make_adder(9)\nprint(a(1), b(1), a(10))",
        expect: "6 10 15\n",
    },
    Case {
        name: "closure_kwarg_bound",
        src: "def make(n):\n    def add(x):\n        return x + n\n    return add\nprint(make(n=3)(4))",
        expect: "7\n",
    },
    Case {
        name: "closure_nonlocal",
        src: "def counter():\n    c = 0\n    def bump():\n        nonlocal c\n        c = c + 1\n        return c\n    return bump\nb = counter()\nprint(b(), b(), b())",
        expect: "1 2 3\n",
    },
    Case {
        name: "closure_nonlocal_iadd",
        src: "def counter():\n    c = 0\n    def bump():\n        nonlocal c\n        c += 2\n        return c\n    return bump\nb = counter()\nprint(b(), b())",
        expect: "2 4\n",
    },
    Case {
        name: "closure_shared_cell",
        src: "def acc():\n    t = 0\n    def add(v):\n        nonlocal t\n        t = t + v\n    def get():\n        return t\n    add(4)\n    add(6)\n    return get()\nprint(acc())",
        expect: "10\n",
    },
    Case {
        name: "closure_three_levels",
        src: "def outer(a):\n    def mid(b):\n        def inner(c):\n            return a + b + c\n        return inner\n    return mid\nprint(outer(1)(2)(3))",
        expect: "6\n",
    },
    Case {
        name: "closure_class_attr",
        src: "def make(n):\n    class L:\n        tag = n\n    return L\nprint(make(42).tag)",
        expect: "42\n",
    },
    Case {
        name: "closure_method_reads_outer",
        src: "def make(n):\n    class L:\n        def get(self):\n            return n\n    return L\nprint(make(7)().get())",
        expect: "7\n",
    },
    Case {
        name: "closure_loop_late_binding",
        src: "def mk():\n    out = []\n    for i in [1, 2]:\n        def f():\n            return i\n        out.append(f)\n    return out\nfs = mk()\nprint(fs[0](), fs[1]())",
        expect: "2 2\n",
    },
    Case {
        name: "closure_param_shadow",
        src: "def shadow(n):\n    def inner(n):\n        return n * 2\n    return inner(n) + n\nprint(shadow(7))",
        expect: "21\n",
    },
    Case {
        name: "closure_global_not_captured",
        src: "g = 5\ndef f():\n    def h():\n        return g\n    return h()\nprint(f())",
        expect: "5\n",
    },
    Case {
        name: "tuple_return_bare",
        src: "def pair():\n    return 1, 2\nprint(pair())\nprint(pair()[1])",
        expect: "(1, 2)\n2\n",
    },
    Case {
        name: "tuple_assign_bare",
        src: "x = 1, 2\nprint(x)\nprint(len(x))",
        expect: "(1, 2)\n2\n",
    },
    Case {
        name: "tuple_unpack_assign",
        src: "a, b = 3, 4\nprint(a, b)",
        expect: "3 4\n",
    },
    Case {
        name: "tuple_unpack_return",
        src: "def pair():\n    return 5, 6\nm, n = pair()\nprint(m, n)",
        expect: "5 6\n",
    },
    Case {
        name: "tuple_unpack_list_source",
        src: "c, d = [7, 8]\nprint(c, d)",
        expect: "7 8\n",
    },
    Case {
        name: "tuple_unpack_for",
        src: "for k, v in [[1, 'a'], [2, 'b']]:\n    print(k, v)",
        expect: "1 a\n2 b\n",
    },
    Case {
        name: "tuple_swap",
        src: "m = 9\nn = 10\nm, n = n, m\nprint(m, n)",
        expect: "10 9\n",
    },
    Case {
        name: "tuple_trailing_comma",
        src: "t = 5,\nprint(t)\nprint(len(t))",
        expect: "(5,)\n1\n",
    },
    Case {
        name: "tuple_unpack_len_error",
        src: "try:\n    a, b, c = 1, 2\nexcept ValueError as e:\n    print('VE', e)",
        expect: "VE not enough values to unpack (expected 3, got 2)\n",
    },
    Case {
        name: "tuple_unpack_type_error",
        src: "try:\n    p, q = 5\nexcept TypeError as e:\n    print('TE', e)",
        expect: "TE cannot unpack non-iterable int object\n",
    },
    Case {
        name: "tuple_concat",
        src: "print((1, 2) + (3,))\nprint(() + (4,))",
        expect: "(1, 2, 3)\n(4,)\n",
    },
    Case {
        name: "tuple_repeat",
        src: "print((0,) * 3)\nprint(2 * (1, 2))",
        expect: "(0, 0, 0)\n(1, 2, 1, 2)\n",
    },
    /* The arena used to "collect" by zeroing itself once 80% was in use, which
     * deleted globals, functions and strings mid-program: this loop allocates
     * string bodies until the arena is full and then reads a name that was
     * bound before the loop. Before the fix the run died with rc = -1 and
     * printed nothing; now the exhaustion is a catchable MemoryError and the
     * names bound earlier are still there. Written against "run out of room",
     * not a byte count, so it does not depend on the arena size. */
    Case {
        name: "arena_pressure_keeps_state",
        src: "greeting = 'kept'\nn = 0\ns = ''\ntry:\n    while n < 100000:\n        s = s + '0123456789'\n        n = n + 1\n    print('no oom')\nexcept MemoryError:\n    print('oom')\nprint(greeting)\nprint(n > 100)",
        expect: "oom\nkept\nTrue\n",
    },
    /* Same exhaustion, reached through a function call, and the frame that
     * raised must come back as MemoryError too. */
    Case {
        name: "arena_oom_is_memory_error",
        src: "def grow():\n    s = ''\n    n = 0\n    while n < 100000:\n        s = s + '0123456789'\n        n = n + 1\n    return n\ntry:\n    print(grow())\nexcept MemoryError:\n    print('oom in call')\nprint('alive')",
        expect: "oom in call\nalive\n",
    },

    /* 第 204 批：默认参数。`def greet(name, punct="!", times=2)` 以前被
     * parse_function_def_raw() 的签名循环截断 —— 见到 '=' 就 break，随后
     * expect_punct(')') 失败、名字右移，`times` 变成一个从未绑定的自由名，
     * 调用时只得到 NameError，而 '=' 之后的字面量根本没人编译。
     * 现在默认值表达式作为 AST 挂在 FunctionDefNode.defaults 上，由定义处的
     * 帧求值一次（CPython 语义），PyFunction.defaults 装 tuple，绑定时补缺。 */
    Case {
        name: "default_args_basic",
        src: "def greet(name, punct='!', times=2):\n    out = ''\n    n = 0\n    while n < times:\n        out = out + 'hi ' + name + punct + ' '\n        n = n + 1\n    return out\nprint(greet('ann'))\nprint(greet('cy', '?', 1))\ndef total(a, b=10, c=100):\n    return a + b + c\nprint(total(1))\nprint(total(1, c=5))\nclass Greeter:\n    def __init__(self, who, tail='.'):\n        self.who = who\n        self.tail = tail\n    def say(self, extra='ok'):\n        return self.who + self.tail + extra\nprint(Greeter('dee').say())\nprint(Greeter('eve', '?').say('fine'))",
        expect: "hi ann! hi ann! \nhi cy? \n111\n16\ndee.ok\neve?fine\n",
    },
    Case {
        name: "default_args_bind_at_def_time",
        src: "x = 1\ndef f(a=x):\n    return a\nx = 2\nprint(f())\ndef g(v, acc=[]):\n    acc.append(v)\n    return len(acc)\nprint(g(1))\nprint(g(2))\ndef outer(n):\n    def inner(m=n, k=3):\n        return m * k\n    n = 100\n    return inner()\nprint(outer(2))",
        expect: "1\n1\n2\n6\n",
    },
    Case {
        name: "default_args_missing_required",
        src: "def f(a, b=2):\n    return a + b\ntry:\n    print(f())\nexcept TypeError:\n    print('missing')\nprint(f(1))",
        expect: "missing\n3\n",
    },
    /* `**` used to be a double computation cast back to int: 3 ** 34 lost the
     * last digit, 2 ** 100 came out as INT64_MIN, 2 ** -1 as 0 and 0 ** -1 also
     * as INT64_MIN instead of ZeroDivisionError. */
    Case {
        name: "pow_int_exact_and_overflow",
        src: "print(3 ** 34)\nprint((-2) ** 63)\nprint(2 ** 62)\ntry:\n    print(2 ** 64)\nexcept OverflowError:\n    print('overflow')",
        expect: "16677181699666569\n-9223372036854775808\n4611686018427387904\noverflow\n",
    },
    Case {
        name: "pow_negative_exponent_is_float",
        src: "print(2 ** -1)\nprint(4 ** -2)\nprint((-2) ** -1)\ntry:\n    print(0 ** -1)\nexcept ZeroDivisionError:\n    print('zdiv')",
        expect: "0.5\n0.0625\n-0.5\nzdiv\n",
    },
    Case {
        name: "pow_fractional_exponent",
        src: "print(2 ** 0.5)\nprint(abs(2 ** 0.5 - 1.4142135623730951) < 1e-12)\nprint(1.5 ** 2.5)",
        /* 6-decimal float printing now rounds instead of truncating, so these
         * two lines carry the correctly rounded value (2^0.5 = 1.41421356…,
         * 1.5^2.5 = 2.75567596…). */
        expect: "1.414214\nTrue\n2.755676\n",
    },
    /* Shift counts were used raw: 1 << -1 masked to 1 << 63 (INT64_MIN) and
     * 1 << 64 wrapped to 1, both undefined behaviour in C. */
    Case {
        name: "shift_invalid_counts",
        src: "print(1 << 10)\nprint(-8 >> 1)\ntry:\n    print(1 << -1)\nexcept ValueError:\n    print('value')\ntry:\n    print(1 << 64)\nexcept OverflowError:\n    print('overflow')\ntry:\n    print('a' << 1)\nexcept TypeError:\n    print('type')",
        expect: "1024\n-4\nvalue\noverflow\ntype\n",
    },
/* `a if cond else b` is parsed as an IfNode with expressions in its body /
     * orelse slots. compile_expr had no arm for it, so the whole expression
     * emitted nothing: `print(x if c else y)` printed nothing at all and
     * `z = a if c else b` left z unbound, silently. */
    Case {
        name: "cond_expr_value",
        src: "x = 5\nprint('big' if x > 3 else 'small')\ny = 'yes' if x == 5 else 'no'\nprint(y)\nprint(1 if x > 9 else (2 if x > 4 else 3))\nprint(len([1, 2]) if True else 0)",
        expect: "big\nyes\n2\n2\n",
    },
    /* max()/min() with one argument walk that argument; they used to compare
     * the arguments and hand back the container itself. round() ignored its
     * ndigits argument and rounded halves away from zero. */
    Case {
        name: "builtin_max_min_iterable",
        src: "print(max([2, 9, 4]), min([2, 9, 4]))\nprint(max('abc'), min('abc'))\nprint(max(3, 7, 1), min(3, 7, 1))\nnums = [4, 8, 1]\nprint(max(nums) + min(nums))\ntry:\n    max([])\nexcept ValueError:\n    print('empty')",
        expect: "9 2\nc a\n7 1\n9\nempty\n",
    },
    Case {
        name: "builtin_round_ndigits",
        src: "print(round(2.5), round(3.5), round(-2.5), round(0.5))\nprint(round(2.567, 2))\nprint(round(1234, -2), round(1250, -2), round(1350, -2))\nprint(round(5, 2), round(7))",
        expect: "2 4 -2 0\n2.57\n1200 1200 1400\n5 7\n",
    },
    /* count/find/index/startswith/endswith take the optional (start[, end])
     * slice bounds; the extra argument used to be a TypeError that aborted
     * the whole script. */
    Case {
        name: "str_bounds_arguments",
        src: "s = 'Hello, World'\nprint(s.count('o', 5))\nprint(s.count('l', 0, 4))\nprint(s.find('o', 5))\nprint(s.find('o', 5, 6))\nprint(s.find('World', -5))\nprint(s.index('W'))\nprint(s.startswith('llo', 2, 5))\nprint(s.endswith('Hell', 0, 4))\nprint(s.find('o', 0, -1))\ntry:\n    s.index('zzz')\nexcept ValueError:\n    print('idx')",
        expect: "1\n2\n8\n-1\n7\n7\nTrue\nTrue\n4\nidx\n",
    },
    /* list()/tuple()/set()/dict() consume any iterable — list("abc") used to
     * come back empty and set([1, 2, 2]) built nothing. sum() skipped every
     * non-int element and ignored its start argument. */
    Case {
        name: "container_from_iterable",
        src: "print(list('abc'))\nprint(tuple('ab'))\nprint(list({'a': 1}))\nprint(len(set([1, 2, 2, 3])))\nprint(sum([1.5, 2.5]))\nprint(sum([1, 2, 3], 10))\nd = dict([('a', 1), ('b', 2)])\nprint(d['a'], d['b'])\ntry:\n    sum(['a'])\nexcept TypeError:\n    print('sumtype')",
        expect: "['a', 'b', 'c']\n('a', 'b')\n['a']\n3\n4.0\n16\n1 2\nsumtype\n",
    },
    /* range() used to clamp at 4096 elements and report the short count as if
     * it were the answer. The arena cannot hold a larger range, so it says so. */
    Case {
        name: "range_too_large_refused",
        src: "print(len(range(10)), len(range(0, 6, 2)))\ntry:\n    print(range(5000))\nexcept MemoryError:\n    print('range')",
        expect: "10 3\nrange\n",
    },
/* int()/float() from a string: float("1.5") was 0.0 (only int and bool
     * arguments were read at all) and int("12abc") answered 12 while
     * int(" 42 ") answered 0 — digits until the first non-digit, no error. */
    /* Comprehensions. `[e for t in it]` had no form at all: `parse_list`
     * stopped at the first element, the `for` stayed on the token stream and
     * the rest of the file was parsed as garbage — a four-statement script
     * compiled to two statements and died with NameError on the loop variable.
     * These pin list/set/dict forms, `if` filters, several clauses and one
     * comprehension nested in another. */
    Case {
        name: "list_comp_basic",
        src: "print([v for v in range(4)])\nprint([v * v for v in range(6) if v % 2 == 0])",
        expect: "[0, 1, 2, 3]\n[0, 4, 16]\n",
    },
    Case {
        name: "list_comp_multi_clause_and_ifs",
        src: "print([x + y for x in [0, 10] for y in [1, 2]])\nprint([v for v in range(8) if v > 2 if v < 6])",
        expect: "[1, 2, 11, 12]\n[3, 4, 5]\n",
    },
    Case {
        name: "comp_set_and_dict",
        src: "print(len({v % 3 for v in range(10)}))\nprint({k: k * 2 for k in [1, 2]})\nprint({k: v for k, v in [('a', 1), ('b', 2)]})",
        expect: "3\n{1: 2, 2: 4}\n{'a': 1, 'b': 2}\n",
    },
    Case {
        name: "comp_nested",
        src: "print([[y for y in range(2)] for x in range(2)])\nprint([v for v in [3, 1] if v > 5])",
        expect: "[[0, 1], [0, 1]]\n[]\n",
    },
    Case {
        name: "comp_inside_function",
        src: "def f(n):\n    return [i * i for i in range(n)]\nprint(f(3))\ndef g(items):\n    return {k: len(k) for k in items}\nprint(g(['ab', 'c']))",
        expect: "[0, 1, 4]\n{'ab': 2, 'c': 1}\n",
    },
    /* Dict / set keys that are not strings used to be hashed by their *pointer*,
     * so a key that compares equal but is a different object started its probe
     * walk in another bucket and the walk stopped at the first empty slot.
     * Measured: `s = {v % 3 for v in range(10)}` then `0 in s` answered False
     * while repr printed {0, 1, 2}. */
    Case {
        name: "key_lookup_by_value",
        src: "s = {v % 3 for v in range(10)}\nprint(len(s), 0 in s, 1 in s, 2 in s)\nd = {}\nd[1] = 'a'\nprint(1 in d, d[1])\nt = {(1, 2): 'x'}\nprint((1, 2) in t, t[(1, 2)])\nprint(1.0 in d)",
        expect: "3 True True True\nTrue a\nTrue x\nTrue\n",
    },
    /* Builtin functions that stdlib/builtins.rs has advertised since the first
     * commit while builtin_table in vm.c never registered them: every call died
     * with "uncaught NameError: name 'sorted' is not defined". Also pins the two
     * comparison gaps they exposed — py_cmp() had no tuple case (two tuples
     * compared as "a < b", so sorted() returned its input order) and no bool
     * case (same fallback, sorted([True, False]) came back [True, False]). */
    Case {
        name: "builtin_sorted",
        src: "def neg(x):\n    return -x\nprint(sorted([3, 1, 2]))\nprint(sorted([3, 1, 2], reverse=True))\nprint(sorted([3, 1, 2], key=neg))\nprint(sorted(['pear', 'apple']))",
        expect: "[1, 2, 3]\n[3, 2, 1]\n[3, 2, 1]\n['apple', 'pear']\n",
    },
    Case {
        name: "builtin_enumerate_zip",
        src: "print(list(enumerate('ab', start=1)))\nprint(list(zip([1, 2], 'xy')))\nprint(dict(zip(['k'], [9])))\nprint(list(zip([1, 2, 3], [4])))",
        expect: "[(1, 'a'), (2, 'b')]\n[(1, 'x'), (2, 'y')]\n{'k': 9}\n[(1, 4)]\n",
    },
    Case {
        name: "builtin_map_filter",
        src: "def neg(x):\n    return -x\ndef is_even(x):\n    return x % 2 == 0\nprint(list(map(neg, [1, 2])))\nprint(list(filter(is_even, [1, 2, 3, 4])))\nprint(list(filter(None, [0, 1, '', 'a'])))",
        expect: "[-1, -2]\n[2, 4]\n[1, 'a']\n",
    },
    Case {
        name: "builtin_all_any_reversed",
        src: "print(all([1, 2]), all([1, 0]), any([0, 3]), any([]))\nprint(list(reversed([1, 2, 3])), list(reversed('abc')))",
        expect: "True False True False\n[3, 2, 1] ['c', 'b', 'a']\n",
    },
    Case {
        name: "builtin_callable",
        src: "def f():\n    return 1\nclass Box:\n    def __init__(self):\n        self.v = 1\nprint(callable(f), callable(len), callable(Box), callable(3), callable(Box()))",
        expect: "True True True False False\n",
    },
    Case {
        name: "cmp_tuple_and_bool",
        src: "print(sorted([(2, 'b'), (1, 'a'), (2, 'a')]))\nprint(sorted([True, False]))\nprint(sorted([1, 2.5, 0.5]))",
        expect: "[(1, 'a'), (2, 'a'), (2, 'b')]\n[False, True]\n[0.5, 1, 2.5]\n",
    },
    Case {
        name: "key_lookup_after_growth",
        src: "d = {}\ni = 0\nwhile i < 40:\n    d[i] = i\n    i += 1\nprint(len(d), d[0], d[39], 39 in d, 40 in d)",
        expect: "40 0 39 True False\n",
    },
/* 第 218 批：语义对拍（期望值来自 CPython 3.14，逐条 -c 跑出来） */
    Case { name: "div_floor_neg", src: "print(-7 // 2)\nprint(7 // -2)\nprint(-7 % 2)\nprint(7 % -2)", expect: "-4\n-4\n1\n-1\n" },
    Case { name: "divmod_neg", src: "print(divmod(-7, 2))\nprint(divmod(7, -2))", expect: "(-4, 1)\n(-4, -1)\n" },
    Case { name: "tuple_cmp", src: "print((1, 2) < (1, 3))\nprint((1, 2) < (1, 2, 0))", expect: "True\nTrue\n" },
    Case { name: "and_or_value", src: "print(0 or 'x')\nprint('a' and 'b')\nprint([] or None)", expect: "x\nb\nNone\n" },
    Case { name: "bool_empty", src: "print(not [])\nprint(bool(''))\nprint(bool({}))\nprint(bool([0]))", expect: "True\nFalse\nFalse\nTrue\n" },
    Case { name: "str_slice_neg", src: "s = 'abcdef'\nprint(s[-3:])\nprint(s[:-1])\nprint(s[1:-1])\nprint(s[-2:-1])", expect: "def\nabcde\nbcde\ne\n" },
    Case { name: "list_slice", src: "l = [1, 2, 3, 4, 5]\nprint(l[1:3])\nprint(l[:2])\nprint(l[-2:])\nprint(l[3:1])", expect: "[2, 3]\n[1, 2]\n[4, 5]\n[]\n" },
    Case { name: "str_repeat", src: "print('ab' * 3)\nprint('ab' * 0)\nprint(3 * 'x')", expect: "ababab\n\nxxx\n" },
    Case { name: "list_repeat", src: "print([1, 2] * 2)", expect: "[1, 2, 1, 2]\n" },
    Case { name: "str_split_ws", src: "print('a b  c'.split())\nprint(' a b '.split(' '))\nprint('a-b-c'.split('-', 1))", expect: "['a', 'b', 'c']\n['', 'a', 'b', '']\n['a', 'b-c']\n" },
    Case { name: "str_strip_set", src: "print('xxhixx'.strip('x'))\nprint('xxhixx'.lstrip('x'))\nprint('--a-b--'.strip('-'))", expect: "hi\nhixx\na-b\n" },
    Case { name: "str_count_empty", src: "print('abc'.count(''))\nprint('aaa'.count('aa'))", expect: "4\n1\n" },
    Case { name: "str_find_args", src: "s = 'abcabc'\nprint(s.find('c'))\nprint(s.find('c', 3))\nprint(s.find('z'))\nprint(s.rfind if False else s.find('a', 1, 4))", expect: "2\n5\n-1\n3\n" },
    Case { name: "str_replace_empty", src: "print('ab'.replace('', '-'))", expect: "-a-b-\n" },
    Case { name: "str_startswith_tuple", src: "print('hello'.startswith(('x', 'he')))\nprint('hello'.endswith(('lo', 'z')))", expect: "True\nTrue\n" },
    Case { name: "str_title_upper", src: "print('hello world'.title())\nprint('aBc'.upper())\nprint('aBc'.lower())", expect: "Hello World\nABC\nabc\n" },
    Case { name: "int_parse_ws", src: "print(int(' 42 '))\nprint(int('-7'))\nprint(int('+3'))", expect: "42\n-7\n3\n" },
    Case { name: "str_join_ints", src: "print(','.join(['a', 'b', 'c']))\nprint('-'.join([]))", expect: "a,b,c\n\n" },
    Case { name: "list_insert_clamp", src: "l = [1, 2, 3]\nl.insert(0, 0)\nl.insert(99, 9)\nl.insert(-1, 8)\nprint(l)", expect: "[0, 1, 2, 3, 8, 9]\n" },
    Case { name: "list_pop_index", src: "l = [1, 2, 3]\nprint(l.pop())\nprint(l.pop(0))\nprint(l)", expect: "3\n1\n[2]\n" },
    Case { name: "list_remove_index", src: "l = [1, 2, 3, 2]\nl.remove(2)\nprint(l)\nprint(l.index(3))\nprint(l.count(2))", expect: "[1, 3, 2]\n1\n1\n" },
    Case { name: "dict_pop_default", src: "d = {'a': 1}\nprint(d.pop('a'))\nprint(d.pop('b', 7))", expect: "1\n7\n" },
    Case { name: "dict_setdefault", src: "d = {}\nprint(d.setdefault('a', 1))\nprint(d.setdefault('a', 2))\nprint(d)", expect: "1\n1\n{'a': 1}\n" },
    Case { name: "dict_iter_order", src: "d = {'b': 1, 'a': 2}\nfor k in d:\n    print(k)", expect: "b\na\n" },
    Case { name: "dict_items_order", src: "d = {'x': 1, 'y': 2}\nfor k, v in d.items():\n    print(k, v)", expect: "x 1\ny 2\n" },
    Case { name: "set_ops", src: "s = {1, 2}\ns.add(3)\ns.discard(1)\nprint(len(s))\nprint(2 in s)", expect: "2\nTrue\n" },
    Case { name: "range_neg_step", src: "for i in range(3, 0, -1):\n    print(i)", expect: "3\n2\n1\n" },
    Case { name: "range_len", src: "print(len(range(0, 10, 3)))", expect: "4\n" },
    Case { name: "enumerate_start", src: "for i, c in enumerate('ab', 1):\n    print(i, c)", expect: "1 a\n2 b\n" },
    Case { name: "zip_map_filter", src: "print(list(zip([1, 2], 'ab')))\nprint(list(map(str, [1, 2])))\nprint(list(filter(None, [0, 1, 2])))", expect: "[(1, 'a'), (2, 'b')]\n['1', '2']\n[1, 2]\n" },
    Case { name: "sorted_key", src: "print(sorted(['bb', 'a', 'ccc'], key=len))\nprint(sorted([3, 1, 2], reverse=True))", expect: "['a', 'bb', 'ccc']\n[3, 2, 1]\n" },
    Case { name: "list_sort_key", src: "l = ['bb', 'a', 'ccc']\nl.sort(key=len)\nprint(l)", expect: "['a', 'bb', 'ccc']\n" },
    Case { name: "min_max_key", src: "print(min(['bb', 'a'], key=len))\nprint(max([1, 5, 3]))", expect: "a\n5\n" },
    Case { name: "chained_cmp", src: "print(1 < 2 < 3)\nprint(1 < 3 < 2)", expect: "True\nFalse\n" },
    Case { name: "abs_round_divmod", src: "print(abs(-5))\nprint(round(2.5))\nprint(round(3.5))\nprint(divmod(7, 2))", expect: "5\n2\n4\n(3, 1)\n" },
    Case { name: "pow_mod", src: "print(pow(2, 10))\nprint(pow(2, 10, 1000))", expect: "1024\n24\n" },
    Case { name: "float_int_mix", src: "print(1 + 2.5)\nprint(7 / 2)\nprint(6 / 2)\nprint(int(2.9))", expect: "3.5\n3.5\n3.0\n2\n" },
    Case { name: "sum_builtin", src: "print(sum([1, 2, 3]))\nprint(sum([1, 2], 10))", expect: "6\n13\n" },
    Case { name: "any_all_empty", src: "print(any([]))\nprint(all([]))", expect: "False\nTrue\n" },
    Case { name: "str_in", src: "print('ell' in 'hello')\nprint('z' not in 'hello')", expect: "True\nTrue\n" },
    Case { name: "nested_except_else", src: "try:\n    x = 1\nexcept ValueError:\n    print('bad')\nelse:\n    print('ok')", expect: "ok\n" },
    Case { name: "while_else", src: "i = 0\nwhile i < 2:\n    i += 1\nelse:\n    print('done')", expect: "done\n" },
    Case { name: "for_else_break", src: "for i in range(3):\n    if i == 1:\n        break\nelse:\n    print('no break')", expect: "" },
    Case { name: "aug_str_loop", src: "s = ''\nfor c in 'abc':\n    s += c\nprint(s)", expect: "abc\n" },
    Case { name: "multi_assign_swap", src: "a, b = 1, 2\na, b = b, a\nprint(a, b)", expect: "2 1\n" },
    Case { name: "nested_list_mutate", src: "m = [[0, 0], [0, 0]]\nm[1][0] = 5\nprint(m)", expect: "[[0, 0], [5, 0]]\n" },
    Case { name: "pct_format", src: "print('%d-%s' % (3, 'x'))", expect: "3-x\n" },
    Case { name: "str_method_chain", src: "print('  A,b '.strip().lower().split(','))", expect: "['a', 'b']\n" },
/* 第 219 批：异常/赋值/推导式/数字与 % 格式化对拍（期望值来自 CPython 3.14） */
    /* nus-python's type() answers a bare class name (type(1) is "int"), so the
     * exception object's line is "ValueError", not CPython's
     * "<class 'ValueError'>". What the old code got wrong was the *name*: every
     * exception reported "Exception", so a KeyError and a ValueError were
     * indistinguishable. */
    Case { name: "exc_str_value", src: "try:\n    raise ValueError('bad value')\nexcept ValueError as e:\n    print(e)\n    print(type(e))", expect: "bad value\nValueError\n" },
    Case { name: "exc_custom_class", src: "class MyErr(Exception):\n    pass\ntry:\n    raise MyErr('custom')\nexcept MyErr as e:\n    print(e)", expect: "custom\n" },
    Case { name: "exc_multi_clause", src: "def f(x):\n    try:\n        if x == 0:\n            raise ValueError('v')\n        raise KeyError('k')\n    except ValueError as e:\n        return 'V:' + str(e)\n    except KeyError as e:\n        return 'K:' + str(e)\ntry:\n    f(1)\nexcept KeyError:\n    print('outer')\nprint(f(0))", expect: "V:v\n" },
    Case { name: "exc_else_clause", src: "try:\n    x = 1\nexcept ValueError:\n    x = 2\nelse:\n    x = 3\nprint(x)", expect: "3\n" },
    Case { name: "exc_finally_order", src: "def g():\n    try:\n        print('body')\n        return 'r'\n    finally:\n        print('finally')\nprint(g())", expect: "body\nfinally\nr\n" },
    Case { name: "exc_nested_finally", src: "try:\n    try:\n        raise ValueError('inner')\n    finally:\n        print('f1')\nexcept ValueError:\n    print('caught')", expect: "f1\ncaught\n" },
    Case { name: "exc_bare_except", src: "try:\n    raise RuntimeError('boom')\nexcept:\n    print('bare')", expect: "bare\n" },
    Case { name: "exc_raise_no_arg", src: "def h():\n    try:\n        raise ValueError('x')\n    except ValueError:\n        raise\ntry:\n    h()\nexcept ValueError as e:\n    print('reraised', e)", expect: "reraised x\n" },
    Case { name: "aug_attr", src: "class P:\n    def __init__(self):\n        self.x = 1\np = P()\np.x += 2\np.x *= 3\nprint(p.x)", expect: "9\n" },
    Case { name: "aug_subscr", src: "l = [1, 2, 3]\nl[0] += 10\nl[1] *= 2\nprint(l)", expect: "[11, 4, 3]\n" },
    Case { name: "aug_str", src: "s = 'a'\ns += 'b'\ns *= 2\nprint(s)", expect: "abab\n" },
    Case { name: "dict_comp_filter", src: "d = {'a': 1, 'b': 2, 'c': 3}\nprint({k: v * 2 for k, v in d.items() if v > 1})", expect: "{'b': 4, 'c': 6}\n" },
    Case { name: "comp_nested", src: "print([[i * j for j in range(3)] for i in range(2)])", expect: "[[0, 0, 0], [0, 1, 2]]\n" },
    Case { name: "comp_str", src: "print(''.join([c.upper() for c in 'abc']))", expect: "ABC\n" },
    Case { name: "for_unpack_nested", src: "pairs = [(1, (2, 3)), (4, (5, 6))]\nfor a, (b, c) in pairs:\n    print(a + b + c)", expect: "6\n15\n" },
    Case { name: "while_break_else", src: "i = 0\nwhile i < 3:\n    i += 1\nelse:\n    print('done', i)", expect: "done 3\n" },
    Case { name: "lambda_default", src: "f = lambda a, b=3: a * b\nprint(f(2))\nprint(f(2, 4))", expect: "6\n8\n" },
    Case { name: "global_stmt", src: "count = 0\ndef bump():\n    global count\n    count += 1\nbump()\nbump()\nprint(count)", expect: "2\n" },
    Case { name: "default_mutable", src: "def add(x, acc=[]):\n    acc.append(x)\n    return len(acc)\nprint(add(1))\nprint(add(2))", expect: "1\n2\n" },
    Case { name: "nested_fn_closure", src: "def outer(n):\n    def inner(x):\n        return x + n\n    return inner\nf = outer(10)\nprint(f(5))", expect: "15\n" },
    Case { name: "int_base16", src: "print(int('ff', 16))\nprint(int('10', 2))", expect: "255\n2\n" },
    Case { name: "int_space_sign", src: "print(int('  -42  '))\nprint(int('+7'))", expect: "-42\n7\n" },
    Case { name: "float_exp", src: "print(float('1e3'))\nprint(float('-0.5'))", expect: "1000.0\n-0.5\n" },
    Case { name: "round_half_even", src: "print(round(2.5))\nprint(round(3.5))\nprint(round(2.675, 2))", expect: "2\n4\n2.67\n" },
    Case { name: "int_div_float", src: "print(7 / 2)\nprint(7 // 2)\nprint(7.0 // 2)", expect: "3.5\n3\n3.0\n" },
    Case { name: "fmt_zero_pad", src: "print('%05d' % 42)\nprint('%-5d|' % 7)\nprint('%+d' % 5)", expect: "00042\n7    |\n+5\n" },
    Case { name: "fmt_precision_float", src: "print('%.2f' % 2.675)\nprint('%.0f' % 2.5)\nprint('%8.3f|' % 3.14159)", expect: "2.67\n2\n   3.142|\n" },
    Case { name: "fmt_str_width", src: "print('[%5s]' % 'ab')\nprint('[%-5s]' % 'ab')\nprint('%.2s' % 'abcdef')", expect: "[   ab]\n[ab   ]\nab\n" },
    Case { name: "fmt_repr_list", src: "print('%s' % [1, 2])\nprint('%r' % 'a')", expect: "[1, 2]\n'a'\n" },
    Case { name: "fmt_percent_literal", src: "print('100%%' % ())", expect: "100%\n" },
    Case { name: "dict_nested_get", src: "d = {'a': {'b': 2}}\nprint(d.get('a', {}).get('b', 'none'))\nprint(d.get('z', {}).get('b', 'none'))", expect: "2\nnone\n" },
    Case { name: "dict_del_len", src: "d = {'a': 1, 'b': 2}\ndel d['a']\nprint(len(d))\nprint('a' in d)", expect: "1\nFalse\n" },
    Case { name: "sum_start", src: "print(sum([1, 2, 3], 10))\nprint(sum([]))", expect: "16\n0\n" },
    Case { name: "sorted_key_reverse", src: "print(sorted([('b', 1), ('a', 1), ('c', 0)], key=lambda t: t[1], reverse=True))", expect: "[('b', 1), ('a', 1), ('c', 0)]\n" },
    Case { name: "sort_stable", src: "l = [('b', 1), ('a', 1), ('c', 0)]\nl.sort(key=lambda t: t[1])\nprint(l)", expect: "[('c', 0), ('b', 1), ('a', 1)]\n" },
    Case { name: "min_multi_args", src: "print(min(3, 1, 2))\nprint(max('apple', 'banana'))", expect: "1\nbanana\n" },
    Case { name: "bool_arith", src: "print(True + True)\nprint(False * 5)\nprint(int(True))", expect: "2\n0\n1\n" },
    Case { name: "identity_is", src: "a = [1]\nb = a\nprint(a is b)\nprint([1] is [1])\nprint(None is None)", expect: "True\nFalse\nTrue\n" },
    Case { name: "none_compare", src: "print(None == None)\nprint(None is not None)\nprint(0 == False)", expect: "True\nFalse\nTrue\n" },
/* 第 219 批之二：lambda 调用/默认值、int 带 base、进位到偶（期望值来自 CPython 3.14） */
    Case { name: "lambda_iife", src: "(lambda x: x * 2)(21)\nprint((lambda x: x * 2)(21))", expect: "42\n" },
    Case { name: "lambda_two_args", src: "f = (lambda a, b: a - b)\nprint(f(10, 3))", expect: "7\n" },
    Case { name: "lambda_default_expr", src: "k = 10\ng = (lambda x, y=k: x + y)\nprint(g(5))\nprint(g(5, 1))", expect: "15\n6\n" },
    Case { name: "lambda_in_list", src: "fs = [(lambda n: n + 1), (lambda n: n * 2)]\nprint(fs[0](4))\nprint(fs[1](4))", expect: "5\n8\n" },
    Case { name: "lambda_closure", src: "def mk(n):\n    return (lambda x: x + n)\nprint(mk(7)(3))", expect: "10\n" },
    Case { name: "int_base_prefix", src: "print(int('0xff', 16))\nprint(int('0b101', 0))\nprint(int('0o17', 0))", expect: "255\n5\n15\n" },
    Case { name: "int_base_underscore", src: "print(int('1_000'))\nprint(int('ff_ff', 16))", expect: "1000\n65535\n" },
    Case { name: "int_base_spaces", src: "print(int('  -42  ', 10))", expect: "-42\n" },
    Case { name: "round_tie_even", src: "print(round(0.5))\nprint(round(1.5))\nprint(round(2.5))", expect: "0\n2\n2\n" },
    Case { name: "fmt_tie_even", src: "print('%.0f' % 0.5)\nprint('%.0f' % 1.5)\nprint('%.1f' % 0.25)\nprint('%.1f' % 0.35)", expect: "0\n2\n0.2\n0.3\n" },
    Case { name: "bool_arith_more", src: "print(True / 2)\nprint(-True)\nprint(sum([True, True, False]))\nprint(str(True))", expect: "0.5\n-1\n2\nTrue\n" },
    Case { name: "bool_key_dict", src: "d = {True: 'yes', 1: 'one'}\nprint(len(d))\nprint(d[1])", expect: "1\none\n" },
    /* 第 219 批之三：舍入进位/错位与 bool 哈希对拍（期望值来自 CPython 3.14） */
    Case { name: "fmt_tie_more", src: "print('%.0f' % 3.5)\nprint('%.0f' % 2.5)\nprint('%.0f' % 0.5)\nprint('%.0f' % 1.5)\nprint('%.0f' % -0.5)", expect: "4\n2\n0\n2\n-0\n" },
    Case { name: "fmt_tie_prec", src: "print('%.1f' % 0.25)\nprint('%.1f' % 0.75)\nprint('%.1f' % 2.25)\nprint('%.1f' % 0.15)", expect: "0.2\n0.8\n2.2\n0.1\n" },
    Case { name: "fmt_tie_neg", src: "print('%.0f' % -1.5)\nprint('%.0f' % -2.5)\nprint('%.2f' % 1.005)", expect: "-2\n-2\n1.00\n" },
    Case { name: "fmt_width_tie", src: "print('%5.1f|%-5.1f|%05.1f' % (2.25, 2.25, 2.25))", expect: "  2.2|2.2  |002.2\n" },
    Case { name: "fmt_scratch_reuse", src: "for i in range(8):\n    print('%.1f' % (i / 3))", expect: "0.0\n0.3\n0.7\n1.0\n1.3\n1.7\n2.0\n2.3\n" },
    Case { name: "bool_hash_set", src: "s = {True, 1, 1.0, 0, False}\nprint(len(s))\nprint(1 in s)\nprint(0 in s)", expect: "2\nTrue\nTrue\n" },
    Case { name: "dict_bool_int", src: "d = {0: 'z', False: 'f'}\nprint(len(d))\nprint(d[False])\nd2 = {1: 'i', True: 't'}\nprint(len(d2))\nprint(d2[True])", expect: "1\nf\n1\nt\n" },
    Case { name: "int_underscore", src: "print(int('1_000'))\nprint(int('-1_0'))\nprint(int('ff_ff', 16))\nprint(int('1_0', 2))", expect: "1000\n-10\n65535\n2\n" },
    Case { name: "round_tie_more", src: "print(round(0.125, 2))\nprint(round(1.5))\nprint(round(2.5))\nprint(round(-0.5))\nprint(round(2.675, 2))", expect: "0.12\n2\n2\n0\n2.67\n" },
    Case { name: "bool_chained", src: "print(True + True * 2)\nprint(True < 2)\nprint(False == 0.0)\nprint(not True + 1)", expect: "3\nTrue\nTrue\nFalse\n" },
    Case { name: "pct_mix_three", src: "print('%s|%d|%.2f' % ('a', 3, 1.005))\nprint('%r' % ('q',))", expect: "a|3|1.00\n'q'\n" },
];

fn compile(src: &str) -> Option<(Vec<u8>, usize)> {
    let mut toks: [Token; 4096] = std::array::from_fn(|_| Token {
        kind: TokenKind::Error,
        line: 0,
        start: 0,
        len: 0,
        text: b"",
    });
    let n_toks = {
        let s = unsafe { std::slice::from_raw_parts_mut(toks.as_mut_ptr(), 4096) };
        let mut lx = Lexer::new(src.as_bytes(), s);
        lx.run()
    };
    let toks_s = unsafe { std::slice::from_raw_parts(toks.as_ptr(), n_toks) };
    let mut arena = py::arena::Arena::new();
    let mut p = Parser::new(toks_s, &mut arena);
    let module = p.parse_module();
    if module.is_null() {
        return None;
    }
    let stmts = unsafe { (*(module as *const TupleNode)).n } as usize;
    let mut c = Compiler::new(&mut arena);
    let code = unsafe { c.compile_module(module) };
    if code.is_null() {
        return None;
    }
    let total = c.blob_len();
    let bytes = unsafe { std::slice::from_raw_parts(code as *const u8, total) }.to_vec();
    Some((bytes, stmts))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let dir = if args.len() > 1 { args[1].clone() } else { ".".to_string() };
    let mut fails = 0u32;
    let mut checks = 0u32;
    for case in CASES {
        match compile(case.src) {
            Some((blob, stmts)) => {
                if stmts == 0 {
                    std::println!("FAIL {}: no statements compiled", case.name);
                    fails += 1;
                    continue;
                }
                let npy = std::format!("{}/{}.npy", dir, case.name);
                let exp = std::format!("{}/{}.expect", dir, case.name);
                if std::fs::write(&npy, &blob).is_err() || std::fs::write(&exp, case.expect).is_err() {
                    std::println!("FAIL {}: cannot write {}", case.name, npy);
                    fails += 1;
                }
            }
            None => {
                std::println!("FAIL {}: compile failed", case.name);
                fails += 1;
            }
        }
        checks += 1;
    }

    /* 字节码形状：赋值目标的栈顺序必须和 VM 的 pop 顺序对得上。
     *   `o.x = 1`  → ... ROT_TWO, STORE_ATTR      （VM pops value, obj）
     *   `l[0] = 1` → ... ROT_THREE, ROT_THREE, STORE_SUBSCR（pops value, key, obj）
     *   `a = b = 1`→ ... DUP_TOP 出现一次           （值只求一次，两个目标各弹一次） */
    fn ops(blob: &[u8]) -> Vec<u8> {
        let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
        let mut v = Vec::new();
        let mut i = HDR;
        while i + 2 < HDR + bc_len {
            v.push(blob[i]);
            i += 3;
        }
        v
    }
    const ROT_TWO: u8 = 0x3A;
    const ROT_THREE: u8 = 0x3B;
    const STORE_ATTR: u8 = 0x0D;
    const STORE_SUBSCR: u8 = 0x10;
    const DUP_TOP: u8 = 0x39;

    match compile("o.x = 1") {
        Some((blob, _)) => {
            let mut v = ops(&blob);
            if v.last() == Some(&0x30) { v.pop(); }   /* trailing RETURN_VALUE */
            let n = v.len();
            checks += 1;
            let ok = n >= 2 && v[n - 2] == ROT_TWO && v[n - 1] == STORE_ATTR;
            if !ok {
                fails += 1;
                std::println!("FAIL attr store tail: {:02x?}", &v[n.saturating_sub(4)..]);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL attr store: compile"); }
    }
    match compile("l[0] = 1") {
        Some((blob, _)) => {
            let mut v = ops(&blob);
            if v.last() == Some(&0x30) { v.pop(); }
            let n = v.len();
            checks += 1;
            let ok = n >= 3 && v[n - 3] == ROT_THREE && v[n - 2] == ROT_THREE && v[n - 1] == STORE_SUBSCR;
            if !ok {
                fails += 1;
                std::println!("FAIL subscr store tail: {:02x?}", &v[n.saturating_sub(5)..]);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL subscr store: compile"); }
    }
    match compile("a = b = 1") {
        Some((blob, _)) => {
            let v = ops(&blob);
            checks += 1;
            let dups = v.iter().filter(|&&b| b == DUP_TOP).count();
            if dups != 1 {
                fails += 1;
                std::println!("FAIL chained assign DUP_TOP count: {}", dups);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL chained assign: compile"); }
    }

    /* 循环形状：`for` 必须是「LOAD_NEXT 带退出目标」，退出目标要正好落在
     * 循环尾那个 POP_TOP（丢掉迭代游标）上；`break` 的 JUMP 目标不能是 0。 */
    const LOAD_NEXT: u8 = 0x49;
    match compile("for i in range(3):\n    print(i)") {
        Some((blob, _)) => {
            let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
            checks += 1;
            let mut load_next_arg: Option<u16> = None;
            let mut exit_pop_off: Option<usize> = None;
            let mut off = HDR;
            while off + 3 <= HDR + bc_len {
                let op = blob[off];
                let arg = u16::from_le_bytes([blob[off + 1], blob[off + 2]]);
                if op == LOAD_NEXT { load_next_arg = Some(arg); }
                /* 循环尾的 POP_TOP：LOAD_NEXT 之后、RETURN 之前的最后一个 POP_TOP */
                if op == 0x38 { exit_pop_off = Some(off - HDR); }
                off += 3;
            }
            match (load_next_arg, exit_pop_off) {
                (Some(t), Some(exit)) if t as usize == exit && t != 0 => {}
                other => {
                    fails += 1;
                    std::println!("FAIL for-loop shape: LOAD_NEXT target {:?} (exit {:?})", other.0, other.1);
                }
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL for-loop shape: compile"); }
    }
    match compile("for i in range(3):\n    if i == 1:\n        break") {
        Some((blob, _)) => {
            let v = ops(&blob);
            checks += 1;
            /* 收集 JUMP_ABSOLUTE 的操作数：break 的那个必须非 0 */
            let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
            let mut targets: Vec<u16> = Vec::new();
            let mut off = HDR;
            while off + 3 <= HDR + bc_len {
                if blob[off] == 0x2C {
                    targets.push(u16::from_le_bytes([blob[off + 1], blob[off + 2]]));
                }
                off += 3;
            }
            if targets.is_empty() || targets.iter().any(|&t| t == 0) {
                fails += 1;
                std::println!("FAIL break target: {:?}", targets);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL break target: compile"); }
    }

    /* `try` 形状：SETUP_FINALLY 的目标必须前向指到 handler（而不是指回自己
     * 或 0），handler 里必须有 EXCEPT_MATCH，正常路径必须用 POP_FINALLY 收尾。
     * 旧编译器把 SETUP 的目标补到紧跟 body 的 POP_FINALLY 上，并且把所有
     * except 体直接内联在正常路径里 —— 那时任何 try 都跑不了。 */
    const SETUP_FINALLY: u8 = 0x3E;
    const POP_FINALLY: u8 = 0x3F;
    const EXCEPT_MATCH: u8 = 0x4A;
    const SETUP_EXCEPT: u8 = 0x4B;
    const RERAISE: u8 = 0x4C;
    match compile("try:\n    raise ValueError\nexcept ValueError:\n    print('caught')") {
        Some((blob, _)) => {
            let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
            let mut setup: Option<(usize, u16)> = None;
            let mut has_pop = false;
            let mut has_match = false;
            let mut off = HDR;
            while off + 3 <= HDR + bc_len {
                let op = blob[off];
                let arg = u16::from_le_bytes([blob[off + 1], blob[off + 2]]);
                /* The except guard has its own opcode now, so a `return` can
                 * tell it apart from a finally guard. Either is a valid setup
                 * for a `try` that has no `finally` clause. */
                if op == SETUP_FINALLY || op == SETUP_EXCEPT { setup = Some((off - HDR, arg)); }
                if op == POP_FINALLY { has_pop = true; }
                if op == EXCEPT_MATCH { has_match = true; }
                off += 3;
            }
            checks += 1;
            match setup {
                Some((at, target)) if target as usize > at && target != 0 && has_pop && has_match => {}
                other => {
                    fails += 1;
                    std::println!(
                        "FAIL try shape: setup {:?} pop {} match {}",
                        other, has_pop, has_match
                    );
                }
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL try shape: compile"); }
    }

    /* `try/finally` 形状：守卫必须是 SETUP_FINALLY（不是 except 用的
     * SETUP_EXCEPT），handler 路径最后一条跳转必须是 RERAISE —— 只有它能在
     * 「return 停在那儿」时把执行变回真正的返回，用户写在 finally 里的
     * `raise` 则是普通 RAISE_VARARGS，两边不能混。 */
    match compile("try:\n    x = 1\nfinally:\n    print('f')") {
        Some((blob, _)) => {
            checks += 1;
            let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
            let mut has_fin_setup = false;
            let mut has_except_setup = false;
            let mut last_jump = 0u8;
            let mut off = HDR;
            while off + 3 <= HDR + bc_len {
                let op = blob[off];
                if op == SETUP_FINALLY { has_fin_setup = true; }
                if op == SETUP_EXCEPT { has_except_setup = true; }
                if (0x2C..=0x2E).contains(&op) || op == RERAISE { last_jump = op; }
                off += 3;
            }
            if !has_fin_setup || has_except_setup || last_jump != RERAISE {
                fails += 1;
                std::println!(
                    "FAIL finally shape: fin_setup {} except_setup {} tail_op {:#04x}",
                    has_fin_setup, has_except_setup, last_jump
                );
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL finally shape: compile"); }
    }

    /* `def` 形状：模块常量表里必须有一个 tag 6（嵌套 code）常量，它的尾部
     * 三个字节必须是 LOAD_CONST / MAKE_FUNCTION / STORE，而且嵌套 blob 的头部
     * 必须把参数个数写进第 5 个 u16（py_call 靠它校验实参数量）。 */
    const MAKE_FUNCTION: u8 = 0x35;
    match compile("def f(a):\n    return a\nprint(f(1))") {
        Some((blob, _)) => {
            checks += 1;
            let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
            let nconsts = u16::from_le_bytes([blob[4], blob[5]]) as usize;
            let mut p = HDR + bc_len;
            let mut code_tag_at: Option<usize> = None;
            for i in 0..nconsts {
                let tag = blob[p];
                match tag {
                    0 | 1 | 2 => p += 1,
                    3 | 4 => p += 9,
                    5 => {
                        let l = u16::from_le_bytes([blob[p + 1], blob[p + 2]]) as usize;
                        p += 3 + l;
                    }
                    6 => {
                        code_tag_at = Some(p);
                        let l =
                            u32::from_le_bytes([blob[p + 1], blob[p + 2], blob[p + 3], blob[p + 4]])
                                as usize;
                        p += 5 + l;
                    }
                    _ => { p = 0; break; }
                }
                let _ = i;
            }
            let ok_tag = p != 0 && code_tag_at.is_some();
            let ok_nargs = code_tag_at.map_or(false, |at| {
                let l = u32::from_le_bytes([blob[at + 1], blob[at + 2], blob[at + 3], blob[at + 4]])
                    as usize;
                let sub = &blob[at + 5..at + 5 + l];
                l >= HDR && u16::from_le_bytes([sub[10], sub[11]]) == 1
            });
            let ok_call = {
                let n = blob.len();
                n >= 3 && blob[HDR + bc_len - 9] == MAKE_FUNCTION || {
                    /* the def is the first statement: LOAD_CONST, MAKE_FUNCTION, STORE */
                    bc_len >= 9 && blob[HDR + 3] == MAKE_FUNCTION
                }
            };
            if !(ok_tag && ok_nargs && ok_call) {
                fails += 1;
                std::println!(
                    "FAIL def shape: tag_at {:?} nargs {} call {}",
                    code_tag_at, ok_nargs, ok_call
                );
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL def shape: compile"); }
    }

    /* 第 191 批：`break` 的跳法分两种，必须由编译器按「中间有没有 finally」
     * 选对：普通 break 还是 JUMP_ABSOLUTE，穿过 finally 的那条必须是
     * JUMP_UNWIND（0x4D，目标非 0），否则 finally 体在运行期根本不会跑。
     * 这条断言钉的是「选对了没有」，用例管的是「跑对了吗」。 */
    const JUMP_ABSOLUTE: u8 = 0x2C;
    const JUMP_UNWIND: u8 = 0x4D;
    fn jump_ops(blob: &[u8]) -> (Vec<u16>, Vec<u16>) {
        let bc_len = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]) as usize;
        let mut abs: Vec<u16> = Vec::new();
        let mut unw: Vec<u16> = Vec::new();
        let mut off = HDR;
        while off + 3 <= HDR + bc_len {
            let op = blob[off];
            let arg = u16::from_le_bytes([blob[off + 1], blob[off + 2]]);
            if op == JUMP_ABSOLUTE { abs.push(arg); }
            if op == JUMP_UNWIND { unw.push(arg); }
            off += 3;
        }
        (abs, unw)
    }
    match compile("for i in range(3):\n    try:\n        break\n    finally:\n        print('f')") {
        Some((blob, _)) => {
            checks += 1;
            let (_abs, unw) = jump_ops(&blob);
            if unw.is_empty() || unw.iter().any(|&t| t == 0) {
                fails += 1;
                std::println!("FAIL break-unwind shape: no JUMP_UNWIND target {:?}", unw);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL break-unwind shape: compile"); }
    }
    /* 反证的另一半：不跨 finally 的 break 不该发 JUMP_UNWIND —— 多了它只是
     * 白走一趟块栈，还会把「有 finally 才需要 unwind」这件事藏起来。 */
    match compile("for i in range(3):\n    break") {
        Some((blob, _)) => {
            checks += 1;
            let (_abs, unw) = jump_ops(&blob);
            if !unw.is_empty() {
                fails += 1;
                std::println!("FAIL plain-break shape: unexpected JUMP_UNWIND {:?}", unw);
            }
        }
        None => { checks += 1; fails += 1; std::println!("FAIL plain-break shape: compile"); }
    }

    std::println!("{} cases generated, {} checks, {} failures", CASES.len(), checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}