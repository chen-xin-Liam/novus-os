//! nus-python 前端用例：lexer → parser → compiler 收下哪些 Python 写法。
//!
//! 这一层以前没有任何宿主机用例，只能点开 nuspython 窗口按 Run —— 窗口里跑的
//! 是同一段 `print(1 + 2)`，所以编译器能收下什么写法从来没被量过。
//!
//! 这里把 `apps/src/py/{arena,bc,ast,lexer,parser,compiler}.rs` 原样编进来，
//! 用真实 Python 3 片段驱动，断言编译成功、保留的语句数，以及编译产物的形状
//! （flat blob：bc_len u32 + nnames u16 + nvarnames u16 + pad u16 + 字节码）。

/* The shipped tree is `crate::py::*`; keep the same shape here so the files
 * compile unmodified (they name their siblings by absolute crate paths).
 *
 * Declared as one out-of-line module instead of an inline `mod py { ... }`
 * with a `#[path]` per child: rustc prefixes a `#[path]` inside an inline
 * module with `<dir of this file>/<module name>/`, so the per-child form
 * resolved to `scripts/py/../../apps/src/py/<child>.rs` and only worked where the
 * OS normalises `..` through a directory that need not exist (Windows does,
 * Linux does not - there the whole file failed to load). One `#[path]` on an
 * out-of-line module resolves against this file's own directory on both, and
 * apps/src/py/mod.rs already lists the same children. */
#[path = "../apps/src/py/mod.rs"]
pub mod py;

use py::ast::{TupleNode, AssignNode, IfNode, WhileNode, ForNode, FunctionDefNode, StrNode};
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

    /// 解析并返回模块里第 `idx` 条语句的裸指针（不做编译）。
    fn stmt_ptr(&mut self, src: &str, idx: usize) -> *mut u8 {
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
        let module = {
            let mut p = Parser::new(toks_s, &mut arena);
            p.parse_module()
        };
        if module.is_null() { return core::ptr::null_mut(); }
        let (body, n) = unsafe {
            let t = &*(module as *const TupleNode);
            (t.elts, t.n as usize)
        };
        if idx >= n { return core::ptr::null_mut(); }
        unsafe { *body.add(idx) }
    }

    fn rejects(&mut self, src: &str, what: &str) {
        let bad = !self.build(src).ok;
        let src1 = src.replace('\n', "\\n");
        self.ok(bad, &std::format!("should be rejected: {} ({})", what, src1));
    }
}

/// 把源码词法成 (kind, text) 列表，停在 Eof 之前（Newline 保留）。
fn lex(src: &str) -> Vec<(TokenKind, Vec<u8>)> {
    let mut toks: [Token; 4096] = std::array::from_fn(|_| Token {
        kind: TokenKind::Error,
        line: 0,
        start: 0,
        len: 0,
        text: b"",
    });
    let n = {
        let s = unsafe { std::slice::from_raw_parts_mut(toks.as_mut_ptr(), 4096) };
        let mut lx = Lexer::new(src.as_bytes(), s);
        lx.run()
    };
    let mut out = Vec::new();
    for i in 0..n {
        let t = toks[i];
        if t.kind == TokenKind::Eof {
            break;
        }
        out.push((t.kind, t.text.to_vec()));
    }
    out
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

    /* 块体不能再被整块丢掉：parse_suite() 以前只在先看到 NEWLINE 时才吃
     * INDENT，而所有调用者都已经用 expect_newline() 把 NEWLINE 吞掉了，
     * 于是第一轮就在 INDENT 上调 parse_stmt() → null → resync() 把整个
     * 缩进块清空。结果是 `if`/`while`/`for`/`def` 的 body 条数全是 0，
     * 条件成立也什么都不执行。 */
    fn body_of(r: &mut Runner, src: &str) -> u16 {
        let p = r.stmt_ptr(src, 0);
        if p.is_null() { return 0xFFFF; }
        unsafe {
            match py::ast::kind_of(p) {
                py::ast::AstKind::If => (*(p as *const IfNode)).nbody,
                py::ast::AstKind::While => (*(p as *const WhileNode)).nbody,
                py::ast::AstKind::For => (*(p as *const ForNode)).nbody,
                py::ast::AstKind::FunctionDef => (*(p as *const FunctionDefNode)).nbody,
                _ => 0xFFFE,
            }
        }
    }
    {
        let b1 = body_of(&mut r, "if 1:\n    print(1)");
        r.ok(b1 == 1, &std::format!("if body has one statement, got {}", b1));
        let b2 = body_of(&mut r, "if 1:\n    a = 1\n    b = 2");
        r.ok(b2 == 2, &std::format!("if body keeps two statements, got {}", b2));
        let b3 = body_of(&mut r, "if 1:\n    if 1:\n        a = 1\n    b = 2");
        r.ok(b3 == 2, &std::format!("nested blocks keep the outer body, got {}", b3));
        let b4 = body_of(&mut r, "while 0:\n    a = 1");
        r.ok(b4 == 1, &std::format!("while body has one statement, got {}", b4));
        let b5 = body_of(&mut r, "for i in x:\n    a = 1\n    b = 2");
        r.ok(b5 == 2, &std::format!("for body keeps two statements, got {}", b5));
        let b6 = body_of(&mut r, "def f():\n    return 1");
        r.ok(b6 == 1, &std::format!("def body has one statement, got {}", b6));
        let b7 = body_of(&mut r, "if 1: pass");
        r.ok(b7 == 1, &std::format!("one-line if body is kept, got {}", b7));
        /* else 分支也要有语句，否则 `else:` 后面同样整段丢失 */
        let p = r.stmt_ptr("if 1:\n    a = 1\nelse:\n    b = 1\n    c = 2", 0);
        let nor = if p.is_null() { 0 } else { unsafe { (*(p as *const IfNode)).nor } };
        r.ok(nor == 2, &std::format!("else body keeps two statements, got {}", nor));

        /* 嵌套块只能吃掉自己的 Dedent。以前 parse_suite() 用
         * `while peek == Dedent { advance() }` 把连续 Dedent 全部排空，
         * 内层块顺手吃掉了外层的 Dedent，于是外层 suite 继续把下一层
         * 缩进级别的语句吞进自己体内——循环后面那条语句整个消失。 */
        let b8 = body_of(&mut r, "while 1:\n    if 1:\n        break\n    print(2)");
        r.ok(b8 == 2, &std::format!("while keeps the statement after a nested if, got {}", b8));
        let after = r.build("while 1:\n    if 1:\n        break\nprint(3)");
        r.ok(after.ok && after.stmts == 2,
                &std::format!("statement after a nested block stays at module level, got {}", after.stmts));
    }

    /* 链式赋值：`a = b = 5` 以前把「右值」当成第二个目标，真正的 5 被丢掉，
     * 编出来是 `a = b`（b 未定义 → None）。这里断言两个目标且右值是常量。 */
    {
        let p = r.stmt_ptr("a = b = 5", 0);
        let (nt, vkind) = if p.is_null() { (0u16, 0xFFu8) } else { unsafe {
            ((*(p as *const AssignNode)).ntargets,
             py::ast::kind_of((*(p as *const AssignNode)).value) as u8)
        } };
        r.ok(nt == 2, &std::format!("chained assign keeps two targets, got {}", nt));
        r.ok(vkind == py::ast::AstKind::Int as u8,
             &std::format!("chained assign value is the int literal, kind {}", vkind));
    }

    /* 词法：字符串前缀与最长运算符匹配。
     *
     * 两处都是「整条语句根本进不来」的硬错误，不是数字算错：
     *   - `b"hi"` / `r"a\nb"` / `rb"x"` 以前被拆成 Name("b") + String，
     *     因为标识符分支排在字符串前缀分支前面，那几支永远走不到；
     *     解析器里的 is_bytes_lit()、scan_string() 的 prefix_len 全是死代码。
     *   - `//=` 和 `**=` 以前先命中表里更靠前的 `//` / `**`，剩下的 `=`
     *     单独成一个运算符，`a //= 2` 于是是语法错误。 */
    {
        let t = lex("a //= 2");
        r.ok(t.len() >= 2 && t[1].0 == TokenKind::Operator && t[1].1 == b"//=",
             &std::format!("`//=` is one operator, got {:?}",
                           t.get(1).map(|x| String::from_utf8_lossy(&x.1).to_string())));
        let t = lex("a **= 3");
        r.ok(t.len() >= 2 && t[1].1 == b"**=",
             &std::format!("`**=` is one operator, got {:?}",
                           t.get(1).map(|x| String::from_utf8_lossy(&x.1).to_string())));
        let t = lex("a <<= 1");
        r.ok(t.len() >= 2 && t[1].1 == b"<<=", "`<<=` is still one operator");
        let t = lex("a // b");
        r.ok(t.len() >= 2 && t[1].1 == b"//", "`//` alone still lexes as floor division");

        for lit in ["b\"hi\"", "B\"hi\"", "r\"a\\nb\"", "r'a\\nb'", "rb\"x\"", "bR\"x\""] {
            let t = lex(lit);
            r.ok(t.len() >= 1 && t[0].0 == TokenKind::String
                     && t[0].1 == lit.as_bytes(),
                 &std::format!("`{}` is one String token spelling itself, got {:?}",
                               lit, t.first().map(|x| String::from_utf8_lossy(&x.1).to_string())));
            r.ok(lex(lit).len() == 1, &std::format!("`{}` is a single token", lit));
        }
        /* 前缀后面必须真的是引号，否则 `rblock`/`bring` 会被当成 raw 字符串
         * 一路吃到行尾。 */
        for name in ["rblock = 1", "bring = 2", "brass = 3", "bed = 4"] {
            let t = lex(name);
            r.ok(t.len() >= 1 && t[0].0 == TokenKind::Name
                     && t[0].1 == name.split(' ').next().unwrap().as_bytes(),
                 &std::format!("`{}` starts with an identifier, got {:?}", name,
                               t.first().map(|x| String::from_utf8_lossy(&x.1).to_string())));
        }

        /* 落到编译层：这些写法以前整条是语法错误。 */
        r.accepts("x = b\"hi\"", 1, "bytes literal");
        r.accepts("x = r\"a\\nb\"", 1, "raw string");
        r.accepts("x = rb\"ab\"", 1, "raw bytes literal");
        r.accepts("x = 6\nx //= 4", 2, "floor-division assign");
        r.accepts("x = 2\nx **= 3", 2, "power assign");

        /* 转义只在非 raw 字面量里解码：raw 要原样保留反斜杠。 */
        let raw = {
            let p = r.stmt_ptr("x = r\"a\\nb\"", 0);
            if p.is_null() { Vec::new() } else { unsafe {
                let v = (*(p as *const AssignNode)).value as *const StrNode;
                std::slice::from_raw_parts((*v).data, (*v).len as usize).to_vec()
            } }
        };
        r.ok(raw == b"a\\nb".to_vec(),
             &std::format!("raw string keeps its backslash: {:?}", String::from_utf8_lossy(&raw)));
        let cooked = {
            let p = r.stmt_ptr("x = \"a\\nb\"", 0);
            if p.is_null() { Vec::new() } else { unsafe {
                let v = (*(p as *const AssignNode)).value as *const StrNode;
                std::slice::from_raw_parts((*v).data, (*v).len as usize).to_vec()
            } }
        };
        r.ok(cooked == b"a\nb".to_vec(),
             &std::format!("plain string still decodes \\n: {:?}", String::from_utf8_lossy(&cooked)));
    }

    /* 已知未实现（本用例不要求，记录现状）：
     *   `lambda`、推导式、`assert`、`x[0] = v` 订阅赋值、隐式字符串拼接、
     *   `;` 分隔的多语句、`match`。它们目前不会报语法错误，而是按已解析的
     *   部分执行，属于下一批工作。 */

    std::println!("{} checks, {} failures", r.checks, r.fails);
    if r.fails != 0 {
        std::process::exit(1);
    }
}