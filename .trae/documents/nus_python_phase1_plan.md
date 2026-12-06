# nus-python Phase 1 实现计划

为 Novus OS 的 `apps` crate（no_std Rust）实现 MicroPython 级别的 Python 3.x 子集解释器骨架：lexer → parser → AST → 字节码 + binary 入口。VM 执行层留待后续阶段。

## 硬约束确认

- **无 std**：不能用 `Vec`、`String`、`Box`、`HashMap`、`Result`、`Option`、`std::*` 任何标准库
- **可用**：`core::*`（mem、ptr、cell、sync::atomic、ops、fmt Debug）、`#[no_mangle] extern "C"`、数组、固定大小缓冲区、裸指针
- **Arena allocator**：参考 `apps/src/nuomi.rs` 的 `Arena { base: *mut u8, len: usize, used: usize }` + `alloc(size, align) -> Option<*mut u8>`
- **Entry point**：所有 binary 通过 `#[no_mangle] pub extern "C" fn _start() -> !` 入口，调用 `sys::exit()` 退出
- **panic handler**：已在 `apps/src/lib.rs` 里定义（`#[cfg(target_os = "none")]`），py 模块不需要额外定义

## 文件创建顺序（依赖驱动）

```
1. apps/src/py/arena.rs     — arena allocator（复制 nuomi.rs 模式，独立模块）
2. apps/src/py/bc.rs        — opcode 常量（无依赖）
3. apps/src/py/ast.rs       — AST 节点枚举（依赖 arena）
4. apps/src/py/lexer.rs     — Token + Tokenizer（依赖 arena）
5. apps/src/py/parser.rs    — 递归下降 parser（依赖 lexer, ast, arena）
6. apps/src/py/compiler.rs  — AST → 字节码（依赖 ast, bc, arena）
7. apps/src/py/ffi.rs       — Rust↔C FFI shim（无内部依赖）
8. apps/src/py/stdlib/mod.rs — 标准库占位（空模块）
9. apps/src/py/mod.rs       — 模块根（声明所有子模块）
10. 修改 apps/src/lib.rs    — 追加 `pub mod py;`
11. 修改 apps/Cargo.toml    — 追加 nuspython binary
12. apps/src/bin/nuspython.rs — REPL 窗口骨架
```

## 各文件实现要点

### 1. `apps/src/py/arena.rs`
- **复用 nuomi.rs 的 Arena 模式**：`base: *mut u8, len: usize, used: usize`
- `new(buf: &mut [u8]) -> Arena`
- `alloc(&mut self, size: usize, align: usize) -> Option<*mut u8>`（对齐分配，同 nuomi.rs）
- 额外提供：`alloc_array<T>(&mut self, n: usize) -> Option<*mut T>`（typed helper）
- 额外提供：`reset(&mut self)`（重置 used=0，用于 REPL 每次重新解释）
- 额外提供：`strdup(&mut self, bytes: &[u8]) -> Option<*const u8>`（在 arena 里拷贝字符串，返回长度信息由调用者处理）

### 2. `apps/src/py/bc.rs`
- 所有 opcode 定义为 `pub const OP_XXXX: u8 = NNN`
- 按任务描述的完整 opcode 列表，顺序同 CPython 3.12
- 额外常量：`EXTENDED_ARG = 144`（多字节扩展参数）
- 额外常量：`HAVE_ARGUMENT = 90`（大于等于此值的 opcode 带参数）
- 字节码编码：`[opcode_u8, arg_u8]`，参数 > 255 时用 EXTENDED_ARG 前缀
- 注释标明每个 opcode 的语义

### 3. `apps/src/py/ast.rs`
- **不使用 Box**。所有节点在 arena 上分配，节点只存裸指针。
- 定义 `ASTArena`（包装 Arena，提供 typed alloc）
- 定义节点枚举：
  ```rust
  pub enum NodeKind {
      Module(*mut Module),
      ExprStmt(*mut ExprStmt),
      Assign(*mut Assign),
      // ... 所有节点
  }
  ```
- 每个节点结构体带 `line: u32, col: u32`（行号/列号）
- `List<T>` 类型不能用 `Vec<T>`，用 arena 分配的连续数组：
  ```rust
  pub struct NodeList {
      items: *mut *mut NodeKind,  // arena 上的指针数组
      len: usize,
      cap: usize,
  }
  ```
- 提供 `NodeList::push()`（arena realloc 模式）
- Literal：`Int { value: i64 }`, `Float { value: f64 }`, `Str { data: *const u8, len: usize }`, `Bool { value: bool }`, `None`
- Identifier：`Name { id: *const u8, len: usize }`
- 所有复合节点（BinOp、Call、For、While、If、FunctionDef、ClassDef、Try、Import 等）按 CPython ast 模块字段设计

### 4. `apps/src/py/lexer.rs`
- **输入**：`&[u8]`（源代码 byte slice）
- **输出**：arena 上分配的 `TokenBuf`（growable token 数组）
- Token 类型枚举：
  ```rust
  pub enum TokenKind {
      Name, Number, String, Operator, Punctuator, Keyword,
      Indent, Dedent, Newline, EndOfInput, Error,
  }
  pub struct Token {
      kind: TokenKind,
      start: u32,   // byte offset 或行号（用 u32）
      end: u32,
      line: u32,
      col: u32,
      // value：名称/数字/字符串的值存在 arena 的别处，Token 只存偏移
  }
  ```
- `Lexer` 结构体：`src: *const u8, len: usize, pos: usize, line: u32, col: u32, indent_stack: ...`
- **Indent/Dedent 栈**：关键实现。维护当前缩进层级数组，每行结束后比较新缩进与栈顶，输出 INDENT/DEDENT token
- **字符串处理**：单引号/双引号（含转义）、三引号 `"""/'''`（多行，保留内部换行）、原始 `r""`（忽略转义）、字节串 `b""`（先解析为字符串）
- **数字**：十进制、十六进制 `0x`、八进制 `0o`、二进制 `0b`、下划线分隔符 `1_000`、浮点数 `1.5e10`
- **运算符**：所有单字符/双字符运算符 + 复合赋值运算符 `+= -= *= /= %= **= //= @= &= |= ^= <<= >>= :=`
- **关键字表**：static byte slice 数组，按长度排列以便快速匹配
- **Ellipsis**：`...` 识别为单个 token
- **注释**：`#` 开头到行尾
- **返回值**：`TokenizerResult { tokens: *mut Token, len: usize, error: Option<&'static str>, error_line: u32 }`

### 5. `apps/src/py/parser.rs`
- 递归下降 parser，输入 arena 上的 token 数组，输出 arena 上的 AST
- `Parser` 结构体：`tokens: *const Token, len: usize, pos: usize, arena: *mut ASTArena`
- 核心方法：`parse_module() -> Option<*mut Module>`，失败返回 None
- **语句解析**：`simple_stmt`、`compound_stmt`、`if_stmt`、`while_stmt`、`for_stmt`、`try_stmt`、`with_stmt`、`function_def`、`class_def`、`import_stmt`、`global_stmt`、`nonlocal_stmt`、`return_stmt`、`yield_stmt`、`raise_stmt`、`pass/break/continue/del`
- **表达式解析**（Pratt parser）：按运算符优先级分层 - `or` → `and` → `not` → 比较 → `|` → `^` → `&` → 移位 → `加减` → `乘除模` → `一元` → `幂` → await → postfix（subscript、attribute、call）→ 原子
- **明确排除**：async/await（跳过 async 关键字，await 当作普通标识符）、match 语句（报 SyntaxError）、类型注解（接受但忽略）、f-string（语法接受为普通字符串）
- **walrus**：`:=` 接受为 Assignment（不做 named expression 节点）
- **缩进处理**：依赖 lexer 输出的 INDENT/DEDENT token，parser 用它们来确定代码块边界
- **错误恢复**：遇到错误时记录静态字符串错误消息（或返回 `None`），继续尝试（简化版）

### 6. `apps/src/py/compiler.rs`
- 输入：`*mut Module`（AST 根）+ arena
- 输出：`Bytecode`（包含指令数组、常量池、名称表、varnames）
- **作用域**：`Scope { parent: *mut Scope, names: NameTable, varnames: NameTable, level: u8, is_class: bool, is_function: bool }`
- **名称绑定**：
  - `STORE_GLOBAL` / `STORE_FAST` / `STORE_DEREF` 取决于作用域层级
  - `LOAD_GLOBAL` / `LOAD_FAST` / `LOAD_DEREF` 同理
  - `global x` → 强制 STORE_GLOBAL
  - `nonlocal x` → 强制 LOAD_DEREF / STORE_DEREF
- **局部变量索引分配**：顺序分配，`varnames[idx]` 对应 `LOAD_FAST idx`
- **常量池**：去重表，`LOAD_CONST idx`
- **指令发射器**：`emit(opcode, arg)`，带扩展参数自动处理
- **跳转回填**：条件跳转先 emit 占位 opcode，收集所有 forward jump 位置，在 `Bytecode::finish()` 里回填
- **主要编译方法**：`compile_stmt`、`compile_expr`、`compile_function_def`（含 MAKE_FUNCTION）
- **异常表**：`ExceptTableEntry { start: u16, end: u16, handler: u16, depth: u8, lasti: bool }`（try/except/finally）
- **Phase 1 简化**：循环只处理 while（for 留待 Phase 2）、with 语句只处理单上下文（多表达式留待 Phase 2）、import 只处理 `import foo` 和 `from foo import bar`（`*` 和 `as` 忽略）

### 7. `apps/src/py/ffi.rs`
- Rust 侧定义 extern "C" 函数签名：
  ```rust
  extern "C" {
      fn py_vm_exec(code_ptr: *const u8, code_len: u32, globals_ptr: *mut u8) -> i32;
      fn py_vm_eval(expr_ptr: *const u8, expr_len: u32) -> i32;
      fn py_vm_collect() -> u32;
      fn py_vm_clear();
  }
  ```
- 提供 Rust→FFI shim：`run_source(src: &[u8]) -> i32`（调用 py_vm_exec）
- Phase 1 只声明签名，不实现 VM（VM 实现留待 Phase 2）
- 补充：`py_lex`、`py_parse`、`py_compile` 调试用 C ABI 函数（便于 host-side 测试）

### 8. `apps/src/py/stdlib/mod.rs`
- 空模块骨架，留 Phase 2 填充
- 声明 `pub mod builtins;`（空占位）
- 说明性注释：stdlib 模块在后续阶段实现

### 9. `apps/src/py/mod.rs`
- `pub mod arena, bc, ast, lexer, parser, compiler, ffi;`
- `pub mod stdlib;`
- `pub use arena::Arena;`（让外部能直接用）
- 模块级文档注释说明 Phase 1 实现范围
- **不加 `#![no_std]`** — 父 crate 已经是 no_std，子模块继承

### 10. 修改 `apps/src/lib.rs`
- 在现有 `pub mod dwm;` 之后追加一行：`pub mod py;`
- 不增加任何依赖

### 11. 修改 `apps/Cargo.toml`
- 在最后一个 `[[bin]]` 之后追加：
  ```toml
  [[bin]]
  name = "nuspython"
  path = "src/bin/nuspython.rs"
  ```
- 保持现有 profile 设置不变

### 12. `apps/src/bin/nuspython.rs` — REPL 窗口骨架
- 参考 `apps/src/bin/settings.rs` 的入口模式
- `#![no_std] #![no_main]`
- `#[no_mangle] pub extern "C" fn _start() -> !`
- 功能（仅骨架）：
  1. `ipc::lookup(wm::PORT_NAME)` 获取 WM 端口
  2. 创建 800×600 窗口，标题 "nus-python"
  3. 绘制 banner：`nus-python 0.1 (no_std) MicroPython 子集解释器`
  4. 绘制 `>>> ` 提示符 + "press Esc to quit"
  5. 事件循环：处理 `KEY_ESC` → 退出，其他事件忽略
- Phase 1 不做实际输入处理（等 lexer/parser/VM 就绪后加）

## 验证计划

所有验证需要在 WSL 里用 `cargo check`（target host 或 bare-metal）：

```bash
cd apps && cargo check --target x86_64-unknown-none 2>&1 | head -100
```

分阶段检查（每步增量编译）：
1. 创建 arena + bc → cargo check（最基础，应该立即通过）
2. 加入 ast → cargo check（arena 分配 + 枚举）
3. 加入 lexer → cargo check（最复杂的无 Box 代码）
4. 加入 parser → cargo check（AST 指针操作）
5. 加入 compiler → cargo check（字节码发射）
6. 加入 ffi + mod.rs + lib.rs 修改 → cargo check
7. 加入 nuspython binary + Cargo.toml 修改 → cargo check（完整构建）

**关键检查点**：
- 所有文件零 `use std::`
- 所有 `Vec/String/Box` 用 arena 分配替代
- arena 分配后的指针在节点生命周期内有效（一次性解释完后 arena 释放）

## 后续阶段（不在本计划内）

- Phase 2：`vm.rs` 字节码解释器 + 完整 stdlib（print、range、len、str、list、dict 基本方法）
- Phase 3：完整 REPL（行编辑、多行输入、历史记录）
- Phase 4：文件加载执行（`.py` 文件）+ 模块导入系统

## 风险和注意事项

1. **no_std + 无 Option/Result**：任务描述说不能用 `Result`/`Option`，但 nuomi.rs 用了 `type Res<T> = Result<T, &'static str>` 和 `Option<*mut u8>`。这里有矛盾。**决定**：用自定义 `Res<T> = Result<T, &'static str>` 和 core 自带的 `Option`（core 里有 Option，不是 std 的）。Option 是 core::option::Option，属于 core::* 范围，任务描述里说不能用的是 std 的 Result/Option。

2. **arena 指针生命周期**：所有 AST 节点在一次解释会话里有效，arena reset 后失效。REPL 每次重新解释时 reset arena。

3. **AST 节点的 List 字段**：不能用 `Vec`，必须用 arena 分配的 growable 指针数组（参考 nuomi.rs 的 env keys/vals 模式）。

4. **Indent/Dedent**：lexer 阶段就要输出 INDENT/DEDENT token，parser 依赖它们。这是 Python 解析器最容易写错的部分。

5. **fn main 入口**：nuspython 是 binary target，必须用 `#[no_mangle] pub extern "C" fn _start() -> !`，不是 fn main。

6. **panic handler**：lib.rs 已定义，py 模块和 nuspython binary 不需要额外定义。
