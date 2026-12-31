# 第 674 批：factor/tsort/shuf 对齐 GNU 与 nproc 内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **18 个独立缺陷**（`tsort` 8 项、`factor` 6 项、`shuf` 4 项），并按手册新增 **`nproc` 处理器数量内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- 参照本机 GNU coreutils 8.32（`LC_ALL=C`），逐项对拍 `factor`、`tsort`、`shuf` 的长选项解析、帮助文本与真实行为边界。
- 按开发手册新增 `apps/src/shell/nproc.rs`（338 行，无堆静态实现），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("nproc", cmd_nproc)`，`apps/src/shell/mod.rs` 加 `mod nproc;`，`apps/src/shell/help.rs` 增加 `nproc` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 18 个真实缺陷

### tsort（GNU coreutils 8.32 对齐，8 项）

1. **自环被误判为循环**：`a a` 原输出 `tsort: -: input contains a loop:` 并返回 1；GNU `tsort` 会丢弃自环，现 `printf 'a a\n' | tsort` 只输出 `a`、返回 0，重复边仍去重。
2. **含环图的输出顺序错误**：原先把环诊断打印在全部节点之前；GNU 先输出所有已确定的无环节点，再打印 `tsort: <name>: input contains a loop:` 与剩余环节点的诊断行，最后输出剩余节点。已按 GNU 顺序修正（如 `a b / b c / c d / d b` 先输出 `a`，再报循环，再输出 `b c d`）。
3. **文件名错误未按 GNU 引用**：`tsort 'a b'` 原来输出裸名 `tsort: a b: ...`；改用 `cut::put_filename`（GNU `quotef` 风格），输出 `tsort: 'a b': No such file or directory`，空名输出 `tsort: '': No such file or directory`，普通名保持裸名。
4. **空文件名被当作当前目录**：`tsort ''` 原经 `abs_path` 解析为目录并报 `Is a directory`；现直接报 `No such file or directory`，与 GNU 一致。
5. **`--help` 缺少 GNU 页脚**：补齐 GNU coreutils 在线帮助、翻译报告、Full documentation、info 调用四行；argv0 归一化后 523 字节与 GNU 8.32 逐字节一致（MD5 `8e55ec9b665d5d660a8cadefa6b8b3fd`）。
6. **长选项唯一前缀缩写缺失**：支持 `--he`/`--hel`/`--h`、`--v`/`--ver` 等唯一前缀且精确匹配优先；`--help`/`--version` 命中立即退出 0。
7. **长选项歧义诊断缺失**：`--=x`/`--=` 由 `unrecognized option` 改为 `tsort: option '--=x' is ambiguous; possibilities: '--help' '--version'` 并附 Try 页脚，保留完整原参数体。
8. **无参长选项未拒绝 `=值`**：`--help=1`/`--version=1` 按规范名报 `tsort: option '--help' doesn't allow an argument` 并附 Try。

### factor（GNU coreutils 8.32 对齐，6 项）

9. **`--help` 缺少 GNU 页脚**：补齐四行 GNU 帮助页脚；argv0 归一化后 548 字节与 GNU 8.32 逐字节一致（MD5 `5a179b96323b95c5ba798963a3d7cedb`）。
10. **长选项唯一前缀缩写缺失**：支持 `--he`/`--hel`/`--h`、`--v`/`--ver` 等唯一前缀且精确优先。
11. **长选项歧义诊断缺失且候选表缺失隐藏项**：`--=`/`--=x` 按 GNU 选项表顺序列出 `'---debug' '--help' '--version'` 三个候选并附 Try，完整保留原 token 与 `=值`。
12. **无参长选项未拒绝 `=值`**：`--help=1`/`--version=1`/`---debug=1` 按规范名报 `factor: option '--<canon>' doesn't allow an argument` 并附 Try。
13. **操作数不接受前导 `+`**：`factor +12` 原报 `'+12' is not a valid positive integer`；现存放在 `parse_token` 中允许单个前导 `+`（`+12` 输出 `12: 2 2 3`，`+` 单独仍报错，`-- -1` 仍为非法正整数）。
14. **隐藏 `---debug` 选项缺失**：实现 GNU 隐藏调试选项 `---debug` 及唯一缩写 `---d`，按 GNU 行为在输出每个数前写入 stderr 标记 `[using single-precision arithmetic] `；无参带值按第 12 项拒绝。

### shuf（GNU coreutils 8.32 对齐，4 项）

15. **长选项唯一前缀缩写缺失**：长选项解析改为表驱动 `LONG_OPTS`（GNU 9 项顺序），支持 `--v`、`--e`、`--z`、`--hea`、`--in`、`--ran`、`--rep`、`--zero` 等唯一前缀且精确优先。
16. **长选项歧义诊断缺失**：`--h`/`--he` 报 `'--head-count' '--help'`，`--r` 报 `'--random-source' '--repeat'`，`--=`/`--=x` 按 GNU 9 项表顺序列出全部候选，均附 Try 页脚并保留完整原参数体。
17. **无参长选项未拒绝 `=值`**：`--help=1`、`--version=1`、`--echo=1`、`--repeat=1`、`--zero-terminated=1` 等按规范长名报 `shuf: option '--<canon>' doesn't allow an argument`。
18. **缺参长选项未按规范名报告**：`--i`、`--o` 等经唯一前缀解析后缺参时统一报 `option '--input-range' requires an argument` / `option '--output' requires an argument` 并附 Try；原有的重复输出文件、重复随机源、重复 `-i` 与互斥 `-e -i` 诊断保持不变。

## 按开发手册新增功能：`nproc` 处理器数量内建

`apps/src/shell/nproc.rs` 为无堆静态实现，按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `nproc [OPTION]...`：报告当前进程可用的处理器数量；Novus 用户环境仅一个已安装处理器，`--all` 固定输出 `1`。
- 默认模式遵循 GNU `nproc` 的 OpenMP 环境变量：读取 `OMP_NUM_THREADS`（裁剪首尾空白、纯十进制、0 或非法值忽略、溢出饱和）作为可用数，再用 `OMP_THREAD_LIMIT` 取较小值（非法或溢出忽略）；`--all` 忽略环境变量。
- `--ignore=N`：接受紧跟参数或 `--ignore=N`，多次指定取最后一次，从可用数扣除且结果下限为 1；支持 `--ignore=0`、超大值钳制到 1。
- 选项解析：`--all`、`--ignore`、`--help`、`--version` 表驱动长选项，支持唯一前缀、精确优先、歧义候选按 `'--all' '--ignore' '--help' '--version'` 顺序列出、无参 `=值` 拒绝、`--ignore` 缺参报 `requires an argument`、`--` 结束选项、短选项非法诊断、额外操作数报 `extra operand` 并附 Try 页脚。
- 数值诊断：`--ignore=` 空串、非十进制（含 `-1`/`x`）报 `nproc: invalid number: '<arg>'`，超过 u64 上限报 `nproc: invalid number: '<arg>': Value too large for defined data type`，返回 1。
- `--help` 为 GNU 8.32 归一化后逐字节 633 字节（MD5 `e1ae1047ee445f36f8265a6574ddc2ea`），`--version` 输出 `nproc (Novus OS nsh) 1.0`。

明确边界：已安装处理器数按 Novus 单处理运行环境固定为 1；不读取宿主机或 QEMU 拓扑；`OMP_*` 仅实现 GNU 8.32 的十进制与环境变量语义，不支持嵌套/动态调度。

## 测试与差分

- `scripts/shell-exec-selftest.rs`（23553 → **23602 行**）在 `npatch.unified_basic` 前新增 47 条断言：`factor` 9 条（帮助页脚/前缀/版本前缀/歧义含隐藏 debug/无参带值/`+12`/隐藏 debug/`-- -1`/stdin 混合非法）、`tsort` 9 条（帮助/前缀/歧义/无参带值/自环/含环先输无环/文件名含空格引用/空文件名/含环文件引用）、`shuf` 8 条（版本前缀/echo 前缀/歧义 he、r、空/无参带值/缺参前缀/`--head-count=0`）、`nproc` 21 条（注册/帮助/版本/默认与 `--all`/忽略/钳制/歧义/无参带值/非法与溢出/额外操作数/OMP 变量/最后一次 ignore 生效等）。checks 13121 → **13168**，0 failures。
- GNU coreutils 8.32 差分：`factor` 25 项参数/行为用例、`tsort` 14 项输入 + 14 项参数用例、`shuf` 34 项诊断用例，除预期中的 `--version`/`--v`/`--ver` 品牌串差异及差分脚本自身单引号转义造成的无效用例（`x'y` 输入）外，其余逐字节一致；`factor --help` 548 字节、`tsort --help` 523 字节、`shuf --help` 1101 字节、`nproc --help` 633 字节均与 GNU argv0 归一化后逐字节一致。
- `nproc` 选项诊断逐项对照 GNU 8.32 全部一致（仅本机 GNU 为 2 CPU、Novus 固定 1 CPU 导致 `--all`/无 `--ignore` 的数值按设计不同；环境变量与 `--ignore` 组合输出符合 GNU 公式：`OMP_NUM_THREADS=5` → 5、`=5 --ignore=1` → 4、`OMP_NUM_THREADS=5 OMP_THREAD_LIMIT=3` → 3、`=10 --ignore=1 --ignore=2` → 8）。

## 工程验证

- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：13121 → 13168 checks，0 failures（新增 47 条断言）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/factor.rs` | 598 | `a05b55ae9b05e005c931a61cff6c45b0` |
| `apps/src/shell/tsort.rs` | 494 | `9a38d87bc5a856e14e4448ad6261ce95` |
| `apps/src/shell/shuf.rs` | 1210 | `8cc9cacf518d165b64df71438c065289` |
| `apps/src/shell/nproc.rs`（新增） | 338 | `97d4fb3764b33fd08f1b3d8ec95e0661` |
| `apps/src/shell/cmds.rs` | 14626 | `31b2c1c7cea440ba23fb51bedc996cbf` |
| `apps/src/shell/help.rs` | 78 | `55125ad9b550b4a159df8bec3d507c31` |
| `apps/src/shell/mod.rs` | 2017 | `cb8c2ada21336cf44c96dc608b5c1718` |
| `scripts/shell-exec-selftest.rs` | 23602 | `5d21275c3a38754713c5df5df9377569` |
| `ROADMAP.md` | 433 | `c333854b0f2fde7c5fab9769716c4069` |
| `docs/系统能力完成度总表.md` | 1144 | `2c3b359607044a78afaa4799a8de3fdb`（第 674 批行 hash `3FA4CA7B042DBC0B813BB29817F90ADA`） |
