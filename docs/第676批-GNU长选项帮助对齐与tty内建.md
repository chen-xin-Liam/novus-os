# 第 676 批：GNU 长选项/帮助对齐与 tty 内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **20 个独立缺陷**，并按手册新增 **`tty` 终端检测内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交。
- 参照本机 GNU coreutils 8.32 / binutils strings（`LC_ALL=C`），对 `expand`、`unexpand`、`seq`、`rev`、`file`、`strings`、`pathchk`、`printenv`、`sleep`、`od` 以及新增 `tty` 扫描 `--help`/`--he`/`--hel`/`--h`/`--version`/`--v`/`--ver`/`--vers`/`--=`/`--=x`/`--help=1`/`--version=1`/`--bogus`/`-Q`/`--`/`-` 选项矩阵并对比真实输出与退出码；同时用 GNU 8.32 帮助文本补齐 5 个命令的完整 `--help`。
- 按开发手册新增 `apps/src/shell/tty.rs`（187 行，无堆静态实现），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("tty", cmd_tty)`，`apps/src/shell/mod.rs` 加 `mod tty;`，`apps/src/shell/help.rs` 增加 `tty` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。

## 修复 20 个真实缺陷

### expand / unexpand / seq（3 项）

1. **expand `--=`/`--=x` 空前缀歧义失效**：`resolve_long` 在计数与候选循环中使用 `!name.is_empty()`，导致空前缀被当作零匹配并报 unrecognized；移除该限制后输出 GNU 完整候选 `'--tabs' '--initial' '--help' '--version'`，保留原 token 与 Try 页脚。
2. **unexpand `--=`/`--=x` 空前缀歧义失效**：同样移除空前缀排除，输出 GNU 完整候选 `'--tabs' '--all' '--first-only' '--help' '--version'`，保留原 token 与 Try 页脚。
3. **seq `--=`/`--=x` 被误报为 unrecognized**：原实现用布尔 `amb` 将歧义与零匹配合并；改为区分 `count == 0`（unrecognized）与 `count > 1`（ambiguous + 完整候选列表 `'--equal-width' '--format' '--separator' '--help' '--version'`），保留原 token 与 Try 页脚。

### rev（1 项）

4. **rev 将 `-` 当作字面文件名**：原实现把 `-` 走文件打开路径并报 `rev: cannot open -`；现与 GNU/util-linux rev 对齐，`-` 操作数读取 stdin，支持多文件与 `-` 混排（如 `rev f -` 顺序输出文件与标准输入），`-- -` 同样读取 stdin。

### file / strings（3 项）

5. **file 歧义消息截断原始 token**：原实现用 `'--' + key` 重组参数，`--=x`/`--=` 被显示成 `'--'`；改为直接输出原始 argv token，得到 GNU 的 `option '--=x' is ambiguous` 与 `'--='`。
6. **file 歧义候选顺序与 GNU 不符**：将 `help`、`version` 移到 30 项 `LONG_OPTS` 表头，歧义候选顺序变为 GNU 的 `'--help' '--version' '--magic-file' …`。
7. **strings `--=`/`--=x` 被报 unrecognized 且候选顺序不符**：`find_long` 改为返回 `(命中项, 匹配数)`，区分零匹配与多匹配；歧义时输出完整原 token 与 GNU 全表 12 项候选，并将 `LONGS` 按 GNU 字母序重排为 `all, bytes, data, encoding, help, include-all-whitespace, output-separator, print-file-name, radix, target, unicode, version`。

### pathchk（3 项）

8. **pathchk `--help` 缺少 GNU 页脚**：补齐翻译报告、GNU 在线帮助、Full documentation 与 info 页脚，`--help` 补齐为 GNU 一致的 **631 字节**（MD5 `46f200b458676ee27066b26bf1bd7f17`）。
9. **pathchk `--=`/`--=x` 歧义未识别**：原解析跳过空候选名；现空前缀匹配整表并输出 `pathchk: option '--=x' is ambiguous; possibilities: '--portability' '--help' '--version'` 与 Try 页脚，返回 1。
10. **pathchk 长选项不支持唯一前缀、带值拒绝未按规范名**：支持 `--port`、`--he` 等唯一前缀且精确优先；`--help=1`、`--he=1` 统一报 `option '--help' doesn't allow an argument` 并附 Try 页脚；未知长选项保留完整原 token。

### printenv（3 项）

11. **printenv `--help` 缺少 GNU 页脚**：补齐 NOTE 之后的翻译报告、GNU 在线帮助、Full documentation 与 info 页脚，`--help` 补齐为 GNU 一致的 **799 字节**（MD5 `93eb8a8f8d03f0b59c0fa3c158e2a82e`）。
12. **printenv `--=`/`--=x` 歧义未识别且候选缺失**：空前缀现按 GNU 顺序输出 `printenv: option '--=x' is ambiguous; possibilities: '--null' '--help' '--version'` 与 Try 页脚，返回 2。
13. **printenv 带值拒绝按规范名并支持前缀**：`--nu=1` 报 `option '--null' doesn't allow an argument`（退出 2），`--he` 正常输出帮助，`--nu FOO` 正常输出 NUL 结尾变量值。

### sleep（3 项）

14. **sleep `--help` 严重截断**：原帮助仅 2 行且缺乘后缀与页脚，补齐 GNU 完整帮助（`Usage: sleep NUMBER[SUFFIX]...`、乘后缀说明、页脚），归一化后 **666 字节**（MD5 `6b02f87e6c372970d8dcca0fb9492bc7`）。
15. **sleep 长选项不支持前缀与 `--version`**：建立 `help/version` 长选项解析，支持 `--he`、`--v`、`--ver` 等唯一前缀且精确优先，`--version` 输出 `sleep (Novus OS nsh) 1.0`。
16. **sleep 长选项歧义/带值/未知/短选项诊断不完整**：`--=x` 输出 `'--help' '--version'` 歧义消息，`--help=1` 按规范名报 doesn't allow an argument，`--bogus` 报 unrecognized option，非法短选项 `-Q` 报 invalid option，均附 Try 页脚。

### od（4 项）

17. **od `--help` 严重截断**：原帮助缺 `-j/--skip-bytes`、`-N/--read-bytes`、`-S/--strings`、`-w/--width`、`--endian`、传统 `+OFFSET` 说明与 GNU 页脚等；补齐为 GNU 完整 **3625 字节**（MD5 `5dc41901e7f7ab7cb84e93aa7658802b`）。
18. **od 长选项不支持唯一前缀缩写**：建立 GNU 顺序 11 项表 `skip-bytes, address-radix, read-bytes, format, output-duplicates, strings, traditional, width, endian, help, version` 与解析器，支持 `--he`/`--v`/`--tra`/`--end=big`/`--wid=2`/`--str=3` 等前缀且精确优先，`--end=big` 与 `--width`/`--strings` 前缀实际生效。
19. **od `--=`/`--=x` 歧义未识别**：空前缀按 GNU 11 项顺序输出完整候选、保留原 token 与 Try 页脚，返回 1。
20. **od 长选项带值统一拆分与规范名诊断**：新分支先按首个 `=` 拆出选项名与值，`--help=1`/`--he=1` 按规范名报 `option '--help' doesn't allow an argument`，`--bogus`/`--bogus=1` 保留完整原 token 报 unrecognized option，所有诊断均附 Try 页脚；消除旧分支只匹配精确拼写并把 `--he=1` 整体当未知项的问题。

## 按开发手册新增功能：`tty` 终端检测内建

`apps/src/shell/tty.rs` 为无堆静态实现，按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `tty [OPTION]...`：检测标准输入是否连接终端（基于 `Sink::is_tty()`；nsh 内置控制台 sink 返回 true，管道/重定向/命令替换/测试采集 sink 返回 false）。终端时输出 `/dev/console` 并返回 0；非终端输出 `not a tty` 并返回 1。
- `-s`、`--silent`、`--quiet`：不输出，仅通过退出码 0/1 表示是否为终端。
- 选项解析对齐 GNU coreutils 8.32 getopt_long 语义：`--help`/`--version`/`--silent`/`--quiet` 唯一前缀（`--he`、`--ver`、`--s`、`--q`）且精确优先；`--=`/`--=x` 歧义按 GNU 去重候选输出 `'--silent' '--help' '--version'`（不重复列出别名 quiet）；`--help=1`/`--quiet=1` 按规范名报 doesn't allow an argument；未知长选项、非法短选项/短选项簇（`-Q`、`-sQ`）、额外操作数（含 `--` 后与选项后置置换）诊断与 Try 页脚对齐，参数错误返回 2。
- `--help` 归一化后 **518 字节**（MD5 `5053ddf97d38463b202a16d1303971f6`），与 GNU 8.32 逐字节一致；`--version` 输出 `tty (Novus OS nsh) 1.0`。

明确边界：Novus nsh 无传统 pty 设备节点，终端名固定输出 `/dev/console`；tty 判定基于输出 sink 的 `is_tty()`，因此 `tty >file` 之类重定向会按非终端处理（与真实终端检测标准输入存在理论差异）。

## 测试与差分

- `scripts/shell-exec-selftest.rs`（23651 → **23798 行**、MD5 `7dbd93b57c984b38beb4272495e69d88`）：新增 `test_shell_posix_676_tty_gnu_parity` 78 条断言（expand 2、unexpand 1、seq 1、rev 3、file 3、strings 2、pathchk 7、printenv 6、sleep 9、od 13、tty 31 含正/反 TTY sink 双路径与选项置换），并更新 5 条旧断言（rev `-` 改为 stdin 语义、od 帮助说明文本、sleep 帮助首行大小写；同步补 `Out::is_tty`/`Out::new_tty()` 测试桩）。checks 13215 → **13293**，0 failures。
- GNU 8.32/binutils 差集：11 命令 × 16 参数 = 176 项中，44 项为既有 nsh `--version` 品牌串差异；`expand`/`unexpand`/`seq`/`rev`/`file`/`pathchk`/`od`/`tty` 八命令 128 项除 32 项品牌串外全部逐字节一致（0 真实差异）；`strings` 全部差异仅为 binutils 构建特定 `supported targets` 帮助页脚长度（本机 1596 vs nsh 1296 字节，歧义消息首行已逐字节一致）；`printenv --` 仅宿主机环境变量列表差异；`sleep --` 无操作数仍报 missing operand（未改 GNU 8.32 仅 `--` 返回 0 的既有边界，其余 sleep 参数均一致）。帮助归一化后 pathchk 631B/printenv 799B/sleep 666B/od 3625B/tty 518B 均与 GNU 逐字节一致。

## 工程验证

- 上游同步：收尾前再次 `git fetch upstream main`，`HEAD..upstream/main = 0`。
- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：13215 → **13293 checks**，0 failures。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/expand.rs` | 592 | `b4422cc7421febefdb3493f1be7915bf` |
| `apps/src/shell/unexpand.rs` | 438 | `12dd200d48d7ca5401357ab913165d18` |
| `apps/src/shell/seq.rs` | 1273 | `cb8a1ea2f482bd36b425e3425e7eb8cb` |
| `apps/src/shell/rev.rs` | 279 | `30a7c0159978ddaf873b6e3327555ed2` |
| `apps/src/shell/file.rs` | 1486 | `354f78ee7ed827c79744e0c6422a4efe` |
| `apps/src/shell/strings.rs` | 725 | `13259a50df46db891bc1e397fac64f1b` |
| `apps/src/shell/pathchk.rs` | 254 | `20a1a2ae6ef307d030f21afd6064b361` |
| `apps/src/shell/printenv.rs` | 175 | `bac98abaa5b23855d212779fed168243` |
| `apps/src/shell/cmds.rs` | 14816 | `b81b945dc72c57804aa57f00b38891e6` |
| `apps/src/shell/od.rs` | 2526 | `922445267feacd142100811b35f4c2b1` |
| `apps/src/shell/tty.rs`（新增） | 187 | `cfd2e50aad7d785e39f16288fc4486a4` |
| `apps/src/shell/help.rs` | 80 | `c92299987f276d0785b79cbc16498748` |
| `apps/src/shell/mod.rs` | 2019 | `da97990d4e72572fdca351acdf6175d8` |
| `scripts/shell-exec-selftest.rs` | 23798 | `7dbd93b57c984b38beb4272495e69d88` |
| `ROADMAP.md` | 433 | `eaa9be11bfd92e70e2668e9f817e649b` |
| `docs/系统能力完成度总表.md` | 1146 | `49283f962cdaaf76900552cd47400cfb`（第 676 批行 hash `187F995E4E6EFD206DE8067C43AF5C75`） |
