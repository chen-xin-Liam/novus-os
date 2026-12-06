# nus-python：Novus OS Python 解释器实现计划

## Repository Research

### 架构硬约束（必须先解决）
- **apps/ 是 `no_std` Rust crate**：`apps/Cargo.toml` 无 allocator、无 std、无第三方依赖；不能用 `Vec`/`String`/`Box`/`HashMap`/`::std::fs`/`::std::net`。
- **syscall 暴露不足**：`apps/src/sys.rs` 目前只有 `write/pid/time/process/power/session/IPC`，**没有文件 I/O、没有网络**。标准库模块（os、io、pathlib、socket、http）无法实现，pip 无法联网。
- **二进制形态**：编译产物静态链接进 `novuslib_rs.lib`，再链进 Novus OS EFI 内核镜像；或独立 `.nuc` blob 由内核加载。
- **无动态链接**：`no_std` + PE 静态链接，解释器只能是单文件 blob。

### 已有基础设施（可复用）
- `apps/src/nuomi.rs`：Lisp 风格解释器，**自带 arena/bump allocator + 递归求值引擎**，约 4000 行。是"解释器如何嵌入 apps crate"的直接模板。
- `apps/src/nsh.rs`：shell，已有行编辑/历史/REPL 模式，可参考 REPL 交互。
- `apps/src/bin/settings.rs`：典型的 Fluent UI 应用入口模式（WM 窗口 + display list 绘制）。
- `apps/src/wm.rs`：WM 客户端协议（窗口创建、文本绘制、焦点）。
- `apps/src/ui.rs`：Fluent UI 辅助库。

### 可行性评估（诚实边界）
- **完整 CPython 语法**（含 async/await、描述符、元类、协程生成器、类型注解、walrus）+ 全部 200+ 标准库模块 → 十年量级工程，Novus OS 单仓库不现实。
- **MicroPython 级别子集**（核心语法 + 约 30 个高频标准库模块 + pip 基础）→ 现实目标；**参考 MicroPython/RustPython/Python 源码的实现方式，自行重写代码，不抄袭**。

**本次 Plan 定范围**：MicroPython 级别的 Python 3.x 语法子集 + 解释器核心 + REPL + 15 个高频标准库模块 + pip 离线安装。**不做** async/await、类型注解、描述符协议完整实现、socket/http。网络/pip 联网需内核侧先打通 net syscall，作为第二阶段。

## Files and Modules

### Rust 侧：词法、语法、编译（新增）
| 文件 | 职责 |
|------|------|
| `apps/src/bin/nuspython.rs` | 应用入口：WM 窗口 + 键盘输入路由 + REPL 主循环 + 脚本文件执行 |
| `apps/src/py/mod.rs` | 模块根 + pub re-export |
| `apps/src/py/lexer.rs` | 词法分析器（Tokenizer）：生成 token 流 |
| `apps/src/py/parser.rs` | 递归下降解析器：token → AST 节点树 |
| `apps/src/py/ast.rs` | AST 节点枚举定义（Literal、Identifier、BinOp、UnaryOp、Call、FuncDef、ClassDef、If、While、For、Return、Assign、AugAssign、Import、Try、With、Global、Nonlocal 等） |
| `apps/src/py/compiler.rs` | AST → 字节码（Bytecode）：指令发射器、常量池、符号表、作用域分析 |
| `apps/src/py/bc.rs` | 字节码指令集定义（LOAD_CONST、LOAD_FAST、STORE_FAST、BINARY_ADD、CALL、RETURN_VALUE、JUMP_ABSOLUTE、POP_JUMP_IF_FALSE、MAKE_FUNCTION、BUILD_LIST、BUILD_TUPLE、BUILD_CLASS、IMPORT_NAME ...） |
| `apps/src/py/stdlib/mod.rs` | 标准库模块注册表 |
| `apps/src/py/stdlib/builtins.rs` | 内建函数：`print`/`range`/`len`/`str`/`int`/`float`/`bool`/`list`/`tuple`/`dict`/`set`/`max`/`min`/`sum`/`abs`/`round`/`sorted`/`enumerate`/`zip`/`map`/`filter`/`open`（占位）/`reversed`/`all`/`any`/`isinstance`/`type`/`callable`/`id`/`hash`/`chr`/`ord`/`repr`/`input`（从 REPL 读取）/`compile`（执行内联代码） |

### C 侧：字节码虚拟机 + 对象模型 + GC（新增）
| 文件 | 职责 |
|------|------|
| `apps/src/py/vm.c` | 字节码解释主循环 + 栈帧管理 + 异常栈 + return/raise/finally |
| `apps/src/py/obj.c` | 对象模型：PyObject 基类 + PyInt + PyFloat + PyStr + PyBool + PyNone + PyList + PyTuple + PyDict + PySet + PyFunction + PyClass + PyInstance + PyModule + PyException |
| `apps/src/py/gc.c` | 分代垃圾回收（标记-清扫）：对象头埋 mark 位、根集扫描（栈帧 locals + globals + 常量池） |
| `apps/src/py/arena.c` | `no_std` 友好 arena/bump allocator（从 Nuomi 的 arena 模式演化） |
| `apps/src/py/ffi.rs` | Rust ↔ C 边界层：extern "C" 声明 + 桥接 |
| `apps/src/py/stdlib/math_impl.c` | math 模块（纯 C 实现） |
| `apps/src/py/stdlib/os_impl.c` | os 模块（先占位，等 syscall 扩展后接通） |
| `apps/src/py/stdlib/sys_impl.c` | sys 模块：`sys.version`/`sys.platform`/`sys.argv`/`sys.path`/`sys.modules`/`sys.stdout`/`sys.stderr`/`sys.stdin` |
| `apps/src/py/stdlib/io_impl.c` | io.StringIO / io.BytesIO（内存文件） |
| `apps/src/py/stdlib/json_impl.c` | json.dumps/json.loads |
| `apps/src/py/stdlib/time_impl.c` | time.time() / time.sleep() / time.strftime()（通过 `sys_time()` syscall） |

### syscall 层扩展（必需前置）
| 文件 | 职责 |
|------|------|
| `apps/src/sys.rs` | 新增 fs syscall：`open(path, flags, mode)` / `read(fd, buf, count)` / `write(fd, buf, count)` / `close(fd)` / `stat(path)` / `opendir(path)` / `readdir(dir_fd)` / `mkdir(path)` / `remove(path)` / `rename(old, new)` |

**注意**：内核侧 `kernel/svc.c` 也必须同步增加对应 syscall handler。但本 Plan 聚焦 apps crate 的 Python 实现；内核 syscall 扩展作为前置依赖任务。

### 构建系统
- **Makefile**：追加 `apps/src/py/` 下所有 `.c` 文件的编译规则。C 代码用 `x86_64-w64-mingw32-gcc -nostdlib` 编译成 `.o`，然后用 `ar` 合进 `novuslib_rs.lib`（和 Rust 产出合并）。
- **Cargo.toml**：新增 `nuspython` binary target，在 [[bin]] 列表追加。

### 参考项目
- **MicroPython**（BSD 协议）：解释器架构、字节码、对象模型
- **RustPython**（MIT 协议）：Rust 实现思路，但需要 `std`，我们要改写为 `no_std`
- **Python 3.12 源码**（PSF 协议）：语法规则、字节码指令参考、标准库模块接口

**纪律**：参考实现方式和算法，但**逐行手写代码**，不复制粘贴。

## Implementation Steps

### Phase 0：syscall 前置（硬依赖）
1. `kernel/svc.c` 新增 fs syscall handler（open/read/write/close/stat/readdir/mkdir/remove）
2. `apps/src/sys.rs` 新增 fs mod + C FFI shim
3. 编译 + 调用 selftest 验证

### Phase 1：基础设施与骨架
4. 创建 `apps/src/py/` 目录 + `mod.rs` + Cargo.toml binary target
5. C 侧 arena allocator（arena.c）：固定 256KB arena + bump 分配 + 整 arena reset（GC collect 时 reset）
6. 对象头：`struct PyObject { uint8_t kind; uint8_t mark; uint16_t refcnt; ... };` + 各具体类型头部 + 派生
7. Rust↔C FFI shim：`extern "C"` 声明 + `from_c_pyobj()`/`to_c_pyobj()` 转换

### Phase 2：词法 + 语法
8. Lexer：token 类型枚举 + 增量扫描（`peek/advance/skip_ws`）+ 行号/列号追踪 + 错误定位
9. Parser：递归下降
   - 表达式（赋值、三元、比较、算术、调用、属性、下标、元组/列表/字典/集合字面量、lambda、星号展开）
   - 语句（函数/类定义、import from、if/elif/else、while、for、break/continue、try/except/finally/else、with、raise、global/nonlocal、pass）
   - **MVP 明确不做**：async/await、类型注解（语法上接受但运行时忽略）、match/walrus/海象运算符、f-string（语法上接受但运行时忽略）

### Phase 3：编译器（AST → 字节码）
10. 字节码指令集：参考 CPython 3.12 但**大幅裁剪**（不做泛化、不做 peephole、不做 SSA）
11. 编译器：作用域链 + 局部变量索引 + 常量池（String/Int/Float/Bytes/Tuple）+ 指令发射器
12. 模块级 `__main__`：`codeobject` 构造 + 顶层执行

### Phase 4：字节码 VM（C）
13. 主循环（switch on opcode）：每 opcode 一个 case
14. 栈帧：局部变量表 + 操作栈 + globals + 回退（return 地址）
15. 内建函数调用（BUILTIN_TABLE 派发）
16. 异常系统：try block stack + raise / except 匹配 / finally 保证执行

### Phase 5：对象系统与 GC（C）
17. 各类型构造 + 析构：`py_int_new/py_float_new/py_str_new/py_list_new/py_dict_new/...`
18. 容器操作：list append/insert/pop/slice + dict setitem/getitem/keys/items/values + set add/discard
19. GC：标记-清扫；根集 = 所有 frame 的 locals + globals + 常量池；对象头 mark 位；arena reset 作为大清扫

### Phase 6：标准库模块（优先级排序）
20. **P0（核心）**：builtins（全部函数）、sys、io.StringIO/io.BytesIO、time（通过 novus sys_time）、math（纯 C）、json（纯 C）
21. **P1（高频）**：os（os.getcwd/os.listdir/os.path.*，通过 Phase 0 fs syscall）、os.path（纯 Python/C 实现）、re（简化版）、collections（Counter/OrderedDict/defaultdict/deque）、functools、itertools
22. **P2（进阶）**：pathlib、struct、copy、datetime、hashlib（简化）、base64
23. **不做**：socket/http/urllib（需要 net syscall，第二阶段）、tkinter、multiprocessing、threading

### Phase 7：REPL 与脚本执行
24. REPL：WM 窗口（宽 800 × 高 600）+ 单行或多行输入（冒号缩进触发）+ `>>>` / `...` 提示符 + 输出 redirect 到窗口 text + error 红色
25. 命令行：`nuspython file.py [args...]` → 加载文件 → `sys.argv` → exec → 退出码
26. 单行：`nuspython -c "import math; print(math.pi)"`

### Phase 8：pip 基础（离线）
27. 建立 `/Novus/lib/python3/` 作为 site-packages 根目录，Phase 0 fs syscall 写文件
28. 纯 Python wheel 包解析：`.whl` 其实是 zip → 解压 → `__init__.py`/`.py` 文件落盘
29. **不做**联网下载（需要 net syscall）；第一阶段 pip 只接受本地 wheel 文件 `pip install ./foo.whl`
30. **第二阶段**（不在本 Plan 范围）：打通 HTTPS → PyPI 元数据 → 下载 → 解压

### Phase 9：集成测试与验收
31. **语法兼容性**：运行官方 `test_syntax.txt`、`test_basic.py`、Python 迷你语法糖测试套件（~100 条 case）
32. **内建库**：逐个模块 smoke test
33. **REPL**：交互录制（输入 → 输出 对齐预期）
34. **压力**：长循环、递归、大列表/字典/字符串拼接、GC 触发
35. **构建**：`make clean && make -j4 all` exit 0 + EFI 嵌入 nuspython blob
36. **QEMU**：启动 Novus OS → 运行 nuspython → import this / fibonacci / 100000 次循环

## Dependencies and Considerations
- **Phase 0 硬依赖**：fs syscall 扩展；不完成则 os/pathlib/pip 离线都无法实现。
- **no_std 下无 Vec/String/HashMap**：Rust 侧需自己实现动态数组（growable byte array arena-backed）、哈希表（开放寻址）、字符串（byte slice + 长度）。
- **Rust ↔ C ABI**：C 编 `x86_64-w64-mingw32-gcc -nostdlib`，Rust 侧 `x86_64-pc-windows-msvc` target；通过 `ar` 合并 `.o`。C 函数暴露 `extern "C"`，Rust 侧 `unsafe extern "C"`。
- **解释器内存**：256KB arena 起步（Nuomi 用的也是这个量级），不够再翻倍；GC 在 arena 满 80% 时触发清扫。
- **字节码栈帧大小**：固定 64 slots 操作栈 + 固定 32 局部变量 slot（运行时计算超限则 raise RuntimeError: "stack overflow"）。
- **不做的语法特性**：async/await、match/walrus、类型注解（接受但忽略）、f-string（接受但忽略）、typing/stubs。明确在 REPL banner 里提示。
- **pip 联网**：第二阶段，需要内核侧 net syscall（novus 已有 E1000/virtio net 驱动但 apps 侧无暴露）。不在本 Plan 范围。

## Validation
- `make clean && make -j4 all` exit 0，无 error；EFI 嵌入 nuspython blob
- QEMU 启动 Novus OS → shell 运行 `nuspython` → REPL banner 正常
- `import this` / `print(2+3*4)` / `for i in range(10): print(i)` / `def fib(n): ...` 递归 20 → 正常
- `import math; print(math.pi, math.sqrt(2))` → 3.1415926535... / 1.4142...
- `python -c "import json; print(json.dumps({'a': [1,2,3]}))"` → `{"a": [1, 2, 3]}`
- GC 压测：10 万次 list append + 大字符串拼接 → 不 crash、内存正常回收
- `nuspython test_compat.py`（~100 条语法 case）→ 全部 PASS

## Risks
- **no_std 实现 HashMap/String 成本高** → 走 arena-backed + 开放寻址 HashMap（简单实现），string 用 byte array 自己 grow
- **字节码 VM 性能**（C 实现，比 Rust 慢 ~2x 但比 Rust no_std + unsafe 复杂堆结构快）
- **Rust↔C 链接**：`x86_64-w64-mingw32-gcc` 编 C `.o` 与 `x86_64-pc-windows-msvc` 编 Rust `.lib`，ABI 一致但工具链不同；用 `ar x` 提取 obj → `ar` 合并 → 再给 mingw PE 链接器，已在项目其他 C 扩展上验证过
- **syscall 扩展**：Phase 0 涉及内核侧改动，与解释器主任务解耦，需要单独审批；本 Plan 假设已完成
- **范围蔓延**：明确 async/await/类型注解/match/walrus 不做；REPL banner 里直接告诉用户 `nus-python 3.11 (MicroPython subset)`
