//! nus-python 前端用例：lexer → parser → compiler 收下哪些 Python 写法。
//!
//! 这一层以前没有任何宿主机用例，只能点开 nuspython 窗口按 Run —— 窗口里跑的
//! 是同一段 `print(1 + 2)`，所以编译器能收下什么写法从来没被量过。
//!
//! 这里把 `apps/src/py/{arena,bc,ast,lexer,parser,compiler}.rs` 原样编进来，
//! 用真实 Python 3 片段驱动，断言编译成功、保留的语句数，以及编译产物的形状
//! （flat blob：bc_len u32 + nnames u16 + nvarnames u16 + pad u16 + 字节码）。

/* The shipped tree is `crate::py::*`; keep the same shape here so the files
 * compile unmodified (they name their siblings by absolute crate paths). */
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

struct Runner {
    checks: u32,
    fails: u32,
}

/// (是否编译成功, 语句数, 字节码长度)
struct Built {
    ok: bool,
    stmts: usize,
    bc: usize,
}

impl Runner {
    fn new() -> Runner {
        Runner { checks: 0, fails: 0 }
    }

    fn ok(&mut self, cond: bool, what: &str) {
        self.checks += 1;
        if !cond {
            self.fails += 1;
            std::println!("FAIL {}", what);
        }
    }

    fn build(&mut self, src: &str) -> Built {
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
            return Built { ok: false, stmts: 0, bc: 0 };
        }
        let stmts = unsafe { (*(module as *const TupleNode)).n } as usize;
        let mut c = Compiler::new(&mut arena);
        let code = unsafe { c.compile_module(module) };
        if code.is_null() {
            return Built { ok: false, stmts, bc: 0 };
        }
        let bc = unsafe { std::ptr::read_unaligned(code as *const u32) } as usize;
        Built { ok: true, stmts, bc }
    }

    /// 编译成功、保留的语句数正好 `stmts`、字节码非空且是 opcode+u16 三元组。
    fn accepts(&mut self, src: &str, stmts: usize, what: &str) {
        let b = self.build(src);
        let src1 = src.replace('\n', "\\n");
        self.ok(b.ok, &std::format!("should compile: {} ({})", what, src1));
        if b.ok {
            self.ok(b.stmts == stmts,
                    &std::format!("{} statement(s) kept, got {} ({})", stmts, b.stmts, what));
            self.ok(b.bc > 0 && b.bc % 3 == 0,
                    &std::format!("bytecode is opcode+u16 triples: {} ({})", b.bc, what));
        }
    }

    fn bc_len(&mut self, src: &str) -> usize {
        let b = self.build(src);
        if b.ok { b.bc } else { 0 }
    }

    fn rejects(&mut self, src: &str, what: &str) {
        let bad = !self.build(src).ok;
        let src1 = src.replace('\n', "\\n");
        self.ok(bad, &std::format!("should be rejected: {} ({})", what, src1));
    }
}

fn main() {
    let mut r = Runner::new();

    /* 基本语句形态 */
    r.accepts("print(1 + 2)", 1, "smoke");
    r.accepts("x = 1\ny = x * 2", 2, "assignment");
    r.accepts("x = 1\nx += 2", 2, "augmented assign");
    r.accepts("if 1:\n    print(1)\nelse:\n    print(2)", 1, "if/else");
    r.accepts("while 1:\n    break", 1, "while/break");
    r.accepts("def f(a, b=1):\n    return a + b", 1, "def with default");
    r.accepts("def f(*args, **kw):\n    return args", 1, "star args");
    r.accepts("class A:\n    def f(self):\n        return 1", 1, "class");
    r.accepts("try:\n    x = 1\nexcept Exception as e:\n    x = 2\nfinally:\n    x = 3", 1,
              "try/except/finally");
    r.accepts("pass", 1, "pass");
    r.accepts("# comment only\nx = 1", 1, "comment");
    r.accepts("print(1)\n\nprint(2)", 2, "blank line");

    /* 逗号与冒号：词法把 `,` `:` 归到 Operator，解析器只按 Punctuator 匹配时
     * 整条语句会「成功一半」——`print(1, 2)` 丢掉第二个参数、`[1, 2, 3]` 只剩
     * 第一个元素、每个 `if`/`for`/`try` 头都丢了冒号。 */
    r.accepts("print(1, 2)", 1, "call with two arguments");
    r.accepts("print('a', 'b', 'c')", 1, "call with three arguments");
    r.accepts("l = [1, 2, 3]", 1, "list with three elements");
    r.accepts("d = {'a': 1, 'b': 2}", 1, "dict with two pairs");
    r.accepts("f(1, g(2, 3))", 1, "nested calls");

    /* `for` 头：目标以前用 parse_expr() 解析，把 `in` 当成比较运算符吃掉了，
     * 于是每个 for 循环都以 "expected 'in'" 被整条丢弃。 */
    r.accepts("for i in range(3):\n    print(i)", 1, "for loop");
    r.accepts("for a, b in pairs:\n    pass", 1, "for with tuple target");

    /* 元组字面量：`(a)` 仍是分组，`()` / `(a,)` / `(a, b)` 是元组。
     * 以前逗号留在流里，值退化成第一个元素——`t = (1, 2)` 静默赋成 1。 */
    r.accepts("t = (1, 2)", 1, "two-element tuple");
    r.accepts("t = (1,)", 1, "one-element tuple");
    r.accepts("t = ()", 1, "empty tuple");
    r.accepts("t = (1 + 2) * 3", 1, "parenthesised group still groups");
    r.accepts("def f():\n    return (1, 2)", 1, "tuple return");

    /* 参数/元素真的进了字节码：逗号不认时 `print(1, 2)` 与 `print(1)` 生成
     * 完全相同的指令序列（第二个参数被丢掉），列表同理。 */
    {
        let one = r.bc_len("print(1)");
        let two = r.bc_len("print(1, 2)");
        let three = r.bc_len("print(1, 2, 3)");
        r.ok(two > one && three > two,
                &std::format!("each extra call argument adds bytecode: {} {} {}", one, two, three));
        let l1 = r.bc_len("l = [1]");
        let l3 = r.bc_len("l = [1, 2, 3]");
        r.ok(l3 > l1, &std::format!("each extra list element adds bytecode: {} {}", l1, l3));
        let d1 = r.bc_len("d = {'a': 1}");
        let d2 = r.bc_len("d = {'a': 1, 'b': 2}");
        r.ok(d2 > d1, &std::format!("each extra dict pair adds bytecode: {} {}", d1, d2));
        let g = r.bc_len("t = (1)");
        let t2 = r.bc_len("t = (1, 2)");
        r.ok(t2 > g, &std::format!("a two-element tuple is bigger than a group: {} {}", g, t2));
    }
    /* 没有右值的赋值以前被当成合法语句（Assign 的 value 是空指针） */
    r.rejects("x = ", "assignment without a value");
    r.rejects("x += ", "augmented assignment without a value");

    /* 已知未实现（本用例不要求，记录现状）：
     *   `lambda`、推导式、`assert`、`x[0] = v` 订阅赋值、隐式字符串拼接、
     *   `;` 分隔的多语句、`match`。它们目前不会报语法错误，而是按已解析的
     *   部分执行，属于下一批工作。 */

    std::println!("{} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}