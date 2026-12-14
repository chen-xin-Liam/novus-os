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
        let mut i = 12;
        while i + 2 < 12 + bc_len {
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
            let mut off = 12usize;
            while off + 3 <= 12 + bc_len {
                let op = blob[off];
                let arg = u16::from_le_bytes([blob[off + 1], blob[off + 2]]);
                if op == LOAD_NEXT { load_next_arg = Some(arg); }
                /* 循环尾的 POP_TOP：LOAD_NEXT 之后、RETURN 之前的最后一个 POP_TOP */
                if op == 0x38 { exit_pop_off = Some(off - 12); }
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
            let mut off = 12usize;
            while off + 3 <= 12 + bc_len {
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

    std::println!("{} cases generated, {} checks, {} failures", CASES.len(), checks, fails);
    if fails != 0 {
        std::process::exit(1);
    }
}