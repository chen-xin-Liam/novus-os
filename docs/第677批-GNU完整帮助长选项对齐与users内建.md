# 第 677 批：GNU 完整帮助/长选项对齐与 users 内建

## 本轮范围

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **20 多个真实缺陷**，并按手册新增 **`users` 内建命令**。

- 上游同步：`git fetch upstream main` 后 `upstream/main = ba89a0142e645b816d8af1c289f6a46c106ee544`，`HEAD..upstream/main = 0`，无新提交（收尾前再次 fetch 仍为 0）。
- 参照本机 GNU coreutils 8.32（`LC_ALL=C`），对 `stat`、`date`、`du`、`df`、`touch`、`dd` 及新增 `users` 扫描 `--help`/`--he`/`--hel`/`--h`/`--version`/`--v`/`--ver`/`--vers`/`--=`/`--=x`/`--help=1`/`--version=1`/`--bogus`/`-Q`/`--`/`-` 选项矩阵并逐项对比真实输出与退出码；同时用 GNU 8.32 帮助文本补齐 6 个命令的完整 `--help`。
- 在 `apps/src/shell/cmds.rs` 新增共享 helper `long_resolve_table`（按表顺序返回首个匹配索引与匹配数，精确匹配优先）和 `long_ambig_msg`（输出 GNU 风格完整候选与 Try 页脚），避免六命令继续各自堆叠不一致的解析分支。
- 按开发手册新增 `apps/src/shell/users.rs`（138 行，无堆静态实现），在 `apps/src/shell/cmds.rs` 的 `const BUILTINS` 注册 `("users", cmd_users)`，`apps/src/shell/mod.rs` 加 `mod users;`，`apps/src/shell/help.rs` 增加 `users` 详情主题；自动接入 `which`/`type`/管道/重定向/`$(...)`/`;`/`&&`/`||`。

## 修复 20 多个真实缺陷

### stat（5 项）

1. **`stat --help` 严重截断**：原帮助只有自定义的 5 行概要，缺 `--cached`、`--printf`、全部格式序列说明、`--terse` 等价格式、NOTE 与 GNU 页脚；补齐为 GNU 完整 **3598 字节**（MD5 `d01bd57e4640c95e0b4063bb2540c241`）。
2. **stat 长选项仅支持精确拼写**：原实现只认 `--dereference`/`--format`/`--printf`/`--help`/`--version`；改为 GNU 顺序 8 项表 `dereference, file-system, format, printf, terse, cached, help, version`，支持唯一前缀（`--he`、`--ver`、`--file-sys` 等）且精确优先。
3. **stat 缺 GNU 兼容选项**：原实现不认识 `--file-system`/`--terse`/`--cached`；新表纳入并接受这些开关（NovusFS 扁平权限模型下为兼容开关）。
4. **stat 歧义/带值/缺参诊断不符合 GNU**：新增 `--=`/`--=x` 完整候选歧义、`--help=1`/`--he=1`/`--version=1`/`--file-system=1` 按规范名报 doesn't allow an argument、`--format`/`--printf` 缺参报 requires an argument、未知长选项保留完整原 token，均附 Try 页脚并返回 1。
5. **stat 缺操作数漏 Try 页脚**：`stat`/`stat --` 原只输出 `stat: missing operand\n`；现补 `Try 'stat --help' for more information.\n`，与 GNU 逐字节一致。

### date（5 项）

6. **`date --help` 退化为单行**：原仅输出 `Usage: date [OPTION]... [+FORMAT]\n`；补齐 GNU 完整 **4766 字节**（MD5 `13bf81d490603cd0bec6a00e640e31e8`），含全部格式序列、标志、宽度、示例与页脚。
7. **date 长选项仅精确匹配且缺 7 项**：原只认 `--utc`/`--universal`/`--help`/`--version`/`--rfc-email`/`--date`/`--iso-8601`/`--rfc-3339`；改为 GNU 顺序 15 项表 `date, debug, file, iso-8601, reference, rfc-email, rfc-822, rfc-2822, rfc-3339, set, uct, utc, universal, help, version`，识别别名 `--rfc-822`/`--rfc-2822`/`--uct`/`--debug`，并对 `--file`/`--reference`/`--set` 报 nsh 不支持。
8. **date `--=`/`--=x` 歧义失效与候选顺序不符**：原实现走 unrecognized；现按 GNU 顺序输出完整 15 项候选（`rfc-email` 在 `rfc-822`/`rfc-2822`/`rfc-3339` 之前），保留原 token 与 Try 页脚。
9. **date `--rfc-3339` 裸形式未识别且缺参处理缺失**：原只支持 `--rfc-3339=FMT`，裸 `--rfc-3339` 被 unrecognized；现支持 `--rfc-3339 FMT` 与 `=FMT`，缺参报 `option '--rfc-3339' requires an argument` 附 Try，非法 FMT 保留 `date: invalid argument 'bad' for '--rfc-3339'`。
10. **date 带值拒绝与前缀不规范**：`--he=1`/`--debug=1`/`--version=1` 等原被 unrecognized；现按规范名报 doesn't allow an argument 并附 Try，`--version`/`--help`/`--date=@0` 等唯一前缀均生效。

### du（4 项）

11. **`du --help` 严重截断**：原帮助只有少量选项说明；补齐为 GNU 完整 **3857 字节**（MD5 `95bcb3b7dc02a7b8608dcfe83a1cdcc8`），含 `--files0-from` 用法、大小单位、页脚等。
12. **du 长选项只识别 5 项且只接受 3 个字面 block-size**：原仅认 `--all`/`--summarize`/`--total`/`--human-readable`/`--bytes` 与 `--block-size=1024|1K|1k`；改为 GNU 顺序 25 项表，覆盖 `--apparent-size`/`--exclude`/`--files0-from`/`--max-depth`/`--threshold`/`--time`/`--time-style` 等。
13. **du 前缀/歧义/带值/缺参解析缺失**：支持唯一前缀与精确优先；`--=`/`--=x` 输出 GNU 25 项完整候选和 Try 页脚；带值选项缺参报 requires an argument，无值选项带 `=` 按规范名报 doesn't allow an argument。
14. **du 选项实际生效与操作数推进**：`--apparent-size` 与 `--human-readable`/`--si` 等纳入语义，长选项分支统一推进操作数索引，修复 `--` 后操作数与选项后置解析路径。

### df（5 项）

15. **`df --help` 被当作 unsupported option**：原实现没有 `--help` 分支，`df --help` 返回 `df: unsupported option: --help` rc2；补齐 GNU 完整 **2495 字节**（MD5 `c3e19615d5904b935f42d00941704e81`）。
16. **df 除 `-h`/`--human-readable` 外全部选项被拒绝**：原任何其他短/长选项都走 `unsupported option` rc2；现整体重写为选项预扫描 + 操作数数组，接受 GNU 16 项长选项表及 `-a/-B/-H/-i/-k/-l/-m/-P/-T/-t/-x/-v` 短选项并区分带值/无值。
17. **df 短选项诊断不符 GNU**：`df -Q` 原报 `df: unsupported option: -Q\n` rc2；现报 `df: invalid option -- 'Q'\nTry 'df --help' for more information.\n` rc1，带值短选项缺参也报 `option requires an argument` 附 Try。
18. **df 长选项矩阵缺失**：支持唯一前缀（`--he`/`--ver`/`--human-r` 等）、`--=`/`--=x` 输出 GNU 16 项完整歧义候选、带值选项 `--type`/`--block-size`/`--output`/`--exclude-type` 缺参诊断、无值选项带值拒绝按规范名报错、未知长选项保留完整原 token（含 `--bytes=1`）。
19. **df 操作数与多参数处理**：操作数不再只计数，改为数组保存并逐个查询；`--` 后所有参数按路径处理，`df --type=ext4 --total` 等组合按 GNU 顺序正常输出表头且忽略无影响选项。

### touch（5 项）

20. **`touch --help`/`--version` 不可用**：原实现遇到任何未特判的 `--xxx` 均报 unrecognized，`--help`/`--version` 直接失败；补齐 GNU 完整 **1644 字节**（MD5 `631f5d1507f440df3988b806bc2d5cc8`）并实现版本输出。
21. **touch 长选项只支持 `--no-create`**：新增 GNU 顺序 7 项表 `time, no-create, date, reference, no-dereference, help, version`，支持唯一前缀且精确优先。
22. **touch 缺 `=` 拆值与规范名带值拒绝**：`--no-create=1`/`--help=1`/`--version=1`/`--no-dereference=1` 统一按规范名报 doesn't allow an argument 附 Try；`--time`/`--date`/`--reference` 缺参报 requires an argument。
23. **touch 时间戳选项静默忽略**：原实现忽略未知/未处理的时间参数并照常创建文件；现对 `--time`/`--date`/`--reference` 统一输出 `touch: setting file timestamps is not supported in nsh` 并返回 1，不假装成功修改时间戳。
24. **touch 缺操作数/非法短选项/未知长选项诊断不完整**：`touch` 无操作数与非法短选项补 Try 页脚；未知长选项保留完整原 token 并附 Try。

### dd（4 项）

25. **`dd --help` 不完整**：原帮助缺乘数后缀说明、CONV/FLAG 逐项解释、USR1 统计说明与 GNU 页脚；补齐为 GNU 完整 **3489 字节**（MD5 `ade5126b8824f9c36c6e13b2101fde14`）。
26. **dd 长选项不支持前缀/歧义**：新增 `DD_LONGS = [help, version]` 与 `dd_long_resolve`，支持 `--he`/`--h`/`--v` 等唯一前缀且精确优先，`--=`/`--=x` 输出 `'--help' '--version'` 歧义候选。
27. **dd `--=x` 丢失原 token 并误报 unrecognized**：原实现按 `=` 截出空选项名后输出 `unrecognized option '--'`；现保留原 token 输出 ambiguous 消息与 Try 页脚。
28. **dd 带值拒绝/未知长选项 token 截断**：`--he=1`/`--help=1`/`--version=1` 现按规范名报 doesn't allow an argument；`--bogus`/`--bogus=1` 保留完整原 token 报 unrecognized option，均附 Try 页脚。

## 按开发手册新增功能：`users` 会话用户列表内建

`apps/src/shell/users.rs` 为无堆静态实现，按手册在 `BUILTINS` 注册并补 `help.rs` 主题。

支持能力：

- `users [OPTION]... [FILE]`：默认输出当前会话用户名 `USER`（缺失时回退 `user`）加换行并返回 0；提供单个 FILE 操作数时返回 0 且不输出（Novus 无传统 utmp/wtmp 文件格式，只校验操作数与选项）。
- 选项解析对齐 GNU coreutils 8.32 getopt_long 语义：`--help`/`--version` 唯一前缀（`--he`、`--ver`）且精确优先；`--=`/`--=x` 歧义按 GNU 候选 `'--help' '--version'` 输出；`--help=1`/`--he=1`/`--version=1` 按规范名报 doesn't allow an argument；未知长选项 `--bogus` 保留完整原 token；非法短选项 `-Q`、`-Q FILE` 报 invalid option；支持选项后置置换（`users foo --he`）与 `--` 终止选项。
- `--help` 归一化后 **530 字节**（MD5 `7057c1029ff0e3f7fa3d0168efd8dbc7`），与 GNU 8.32 逐字节一致；`--version` 输出 `users (Novus OS nsh) 1.0`。

明确边界：Novus nsh 不解析系统 utmp 文件；单 FILE 操作数仅按 GNU 语法接受并返回 0，默认输出当前 `USER` 而非登录会话列表；`users -` 按空操作数文件路径语义返回 0。

## 测试与差分

- `scripts/shell-exec-selftest.rs`（23798 → **23995 行**、MD5 `422fa0ba6c724b191b390e5e85b6a9bb`）：在原末测试函数内追加 `n677.*` 断言 **116 条**（stat 17、date 17、du 15、df 16、touch 16、dd 13、users 22），并更新旧断言 `df611.unknown` 为 `df: invalid option -- 'Q'` rc1；checks 13293 → **13409**，0 failures。
- GNU 8.32 差集：7 命令 × 16 参数 = 112 项中，28 项为既有 nsh `--version` 品牌串差异（每命令 4 项）；`touch` 全部 16 项 0 diff；`stat` 仅 `-` 为 GNU 对 stdin FIFO 的 stat 环境差异；`date` 仅 `--` 无操作数的时钟显示格式差异；`du` 仅 `--`/`-` 的宿主机 cwd 与 stdin 操作数环境差异；`df` 仅 `--`/`-` 的宿主机文件系统/挂载环境差异；`dd` 仅 `--` 空输入缺 GNU 计时行（既有边界）；`users` 仅 `--` 因 GNU 本机无 utmp 输出空而 nsh 设计输出当前 USER。其余选项诊断、帮助与退出码均逐字节一致。帮助归一化后 stat 3598B、date 4766B、du 3857B、df 2495B、touch 1644B、dd 3489B、users 530B 均与 GNU 一致。

## 工程验证

- 上游同步：收尾前再次 `git fetch upstream main`，`HEAD..upstream/main = 0`。
- 探针重建：`rebuild_probe.sh` exit=0，与当前工作树同步。
- release 构建：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0；`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总行，无新增告警）。
- `shell-exec-selftest.sh`：13293 → **13409 checks**，0 failures。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。
- `check-host`：exit=0，日志 `[PASS]` 213 行、`[FAIL]` 0 行，`out/ci/host/report.json` 顶层 `ok=true`，181 项全部 pass。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO 与 GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/cmds.rs` | 15445 | `caba69c951f355d5d082bee1ad77b00d` |
| `apps/src/shell/dd.rs` | 1200 | `3b6ecf9077887258c7bfabfad95872bb` |
| `apps/src/shell/users.rs`（新增） | 138 | `8bb53c0a85d58b87a85166baae40ba6b` |
| `apps/src/shell/mod.rs` | 2020 | `2bb2fc1d628e65965f0fd0e9c967bb8d` |
| `apps/src/shell/help.rs` | 81 | `9098324b80368c154d103009c94e9031` |
| `scripts/shell-exec-selftest.rs` | 23995 | `88c783b39b710bb7df2ed879755f4e3b` |
| `ROADMAP.md` | 433 | `16f2136ae233c1871021a4c73e481871` |
| `docs/系统能力完成度总表.md` | 1147 | `a2992405b96a2403aae308d18d011286`（第 677 批行 hash `A4F0FC0840352D14FC73D223107350A2`） |
