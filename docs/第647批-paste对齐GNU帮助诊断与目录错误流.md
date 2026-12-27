# 第 647 批：`paste` 对齐 GNU coreutils 8.32（完整帮助、ambiguous/ quoting 诊断、目录错误流与并行保存分隔符）

日期：2026-12-27

## 上游同步

开工时以 SSH 私钥 `/home/user/.ssh/id_ed25519_zcy` 执行 `git fetch upstream main`：`upstream/main` 仍为 `ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。`paste` 此前只在基础表格拼接上对齐，仍有以下真实差异：

- `--help` 仍是旧简化版 584 字节，缺 GNU 页脚（在线帮助、翻译报告、Full documentation、info 入口），GNU 原文为 852 字节（MD5 `c011154cefad0b32e54c3b81c008f24f`）。
- 空长选项名（`--=x`）被当作 `unrecognized option`，GNU getopt 报 ambiguous 并按 longopts 声明顺序列出 `'--serial' '--delimiters' '--zero-terminated' '--help' '--version'`。
- `-d` 尾部未转义反斜杠诊断直接输出原始参数；GNU 使用 `quotearg_n_style_colon(0, c_maybe_quoting_style, arg)`：普通文本裸输出，遇到冒号、双引号或非可打印字节时改用双引号并输出 C 转义/三位八进制（如 `a:b\` → `"a:b\\"`，`\x01\` → `"\001\\"`）。
- 操作数 errno 文案为小写 `no such file` / `is a directory`，且未按 GNU `quotef()` 引用特殊文件名。
- **目录操作数行为完全不同**：GNU 对目录 `fopen()` 成功，直到首次 `getc()` 才触发 `EISDIR`，因此：
  - 串行模式即使读取失败也会先输出记录终止符（`\n` 或 `-z` 的 NUL），再报 `paste: NAME: Is a directory`，然后继续处理后续文件；
  - 并行模式不会在打开前中止，而是在该列首次读取的精确时刻中途输出 `paste: NAME: Is a directory`，关闭该列后其余文件继续输出表格，后续缺失列的分隔符按 GNU 的 `delims_saved` 缓冲语义延迟输出；
  - 只有真正的 `fopen()` 失败（文件不存在）才会在输出任何内容前整体中止。
- 旧并行循环用“按列号立即补分隔符”的简化模型，在连续目录列/目录夹在列中间时输出顺序与 GNU 不一致（例如 `paste pa pdir pdir pb` 错误行之间会多出 TAB、下一字段前少 TAB）。本批为修复该问题重写了并行行循环，使其与 GNU `paste_parallel` 的 `delims_saved`/`files_open`/逐列分隔符推进语义一致。

## 修改内容

### `apps/src/shell/paste.rs`（695→780 行，MD5 `d779f85c29c89ad0bd8b5610b517ec19`）

1. **GNU `--help` 原文**：补齐 852 字节完整帮助（与 `/usr/bin/paste --help` 逐字节一致）。
2. **空长选项 ambiguous 诊断**：`resolve_long` 改为返回 `-2` 表示多候选匹配；新增 `LONG_DISPLAY_ORDER = [1,0,2,3,4]` 按 GNU longopts 顺序输出候选表，并保留 `Try 'paste --help' for more information.`。
3. **`-d` 反斜杠诊断引用**：新增 `put_delim_quoted` 实现 `c_maybe_quoting_style` + colon 规则（普通字节裸输出；冒号/双引号/控制字符/高位字节触发双引号，内部按 GNU 使用 `\a \b \t \n \v \f \r`、`\\`、`\"` 和三位八进制）。
4. **操作数错误诊断**：新增 `put_operand`（复用 `cut::put_filename`，即 GNU `quotef()`）与 `operand_error`；缺文件统一 `paste: NAME: No such file or directory`，目录统一 `paste: NAME: Is a directory`（含空格/冒号/单引号文件名按 GNU 引用）。
5. **串行目录行为**：`paste_serial_file` 遇到目录时先写出 `rec`（`\n`/NUL），再报错并返回 rc=1；调用方仍按顺序继续处理后续操作数。
6. **并行目录与保存分隔符**：
   - slots 状态扩展为 `0 stdin / 1 open file / 2 directory pending first read / 3 closed`；目录在打开阶段仅标记，不提前中止；缺文件仍在任何输出前清理已开 fd 并 rc=1。
   - 重写并行行循环：维护 `files_open`、每行 `delim_index` 与 `saved` 分隔符缓冲；列有数据时先冲刷已保存分隔符再输出记录，非末列写完记录立即输出当前分隔符并推进索引；缺失/已关闭/目录列把分隔符压入 `saved`，末列缺失且本行已有数据时冲刷 `saved` 并写 `rec`；目录错误在对应列首次读取时输出、置 rc=1、关闭该列并继续后续列与后续行，与 GNU 的 stderr/stdout 先后顺序一致。
   - `Delims` 增加 `byte(index)` 供保存分隔符使用，`emit` 复用之。

### `scripts/shell-exec-selftest.rs`（18925→18985 行，MD5 `d10afb7b96e24e708596b3658bce686b`）

- 更新既有 Round 493 `paste` 断言 6 条为 GNU 新语义：`paste.dashdash_unknown`、`paste.missing_parallel_abort`、`paste.missing_serial_skip`、`paste.missing_serial_only` 改用 `No such file or directory`；`paste.dir_parallel` 改为 `a\tpaste: /: Is a directory\n\nb\t\n`；`paste.dir_serial_skip` 改为 `\npaste: /: Is a directory\na\tb\n`。
- 新增 `test_shell_posix_647_paste_gnu_parity`，main 中紧随 646 注册；共 46 项检查（setup 1 + 断言 45）：
  - 帮助 852 字节、末行、前缀、翻译地址（4）；
  - 空长选项 `--=x`、`--==x` ambiguous（2）；
  - 反斜杠诊断：裸 `x\`、冒号 `a:b\`、控制字节 `\x01\`（3）；
  - `quotef` 缺文件引用：空格、冒号、单引号、串行串（4）；
  - 缺文件：并行头/中/尾中止与串行继续（4）；
  - 串行目录/空文件/缺失继续（5）；
  - 并行目录：中/头/尾/连续双目录/仅目录（6）；
  - 目录名引用：并行目录名、目录行、串行目录名（3）；
  - 正常表格/分隔符/`\0`/`-z`/重复文件/stdin（14）。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，5 条 lib warning 均为既有（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警（日志 `/tmp/g647_nsh.log`）。
- **探针差分矩阵**（`/home/user/.novus-tools/novus-probe` 与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较，文件类用例内联创建夹具，避免探针每条命令重置 VFS）：
  - 基础/文件/目录/诊断矩阵 87 项：86/87 逐字节一致；唯一差异为 `paste --version` 的有意 nsh 品牌串（`/tmp/g647_diff5.log`）；
  - 针对性边界矩阵 90 项（目录组合、文件名引用、`-d` 变体、`-z`、stdin、重复文件、缺文件中止等）：**90/90 一致**（`/tmp/g647_diff7.log`）；
  - 随机 fuzz 200 项（随机文件内容/长尾无换行、1–5 列、`-s/-z/-d` 组合与 stdin）：**200/200 一致**（`/tmp/g647_diff6.log`）。
  - 合计 377 项，376 项与 GNU 逐字节一致，1 项为有意保留的 `--version` 品牌差异。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9942 checks，0 failures**（646 批 9896 → 9942，+46；日志 `/tmp/g647_shell_exec2.log`）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**（日志 `/tmp/g647_scan.log`）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46（日志 `/tmp/g647_mem.log`、`/tmp/g647_proc.log`）。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（日志 `/tmp/g647_check_host.log`）。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `paste --version` 保持 `paste (Novus OS nsh) 1.0` 品牌串（有意不与 GNU 正文一致），`--help` 已逐字节一致。
- `-d` 分隔符列表仍受 shell 单参数 255 字节限制，`DELIM_MAX = 256` 无堆上限保持不变；多次 `-d` 采用最后一次值。
- 缺文件以外（如权限错误）的 `fs::open` 失败仍统一按 `No such file or directory` 展示；目录在无堆 VFS 中以“已打开、首次读取报 EISDIR”的状态机模拟，不实际打开目录 fd。
- 差分基于 C locale 单字节语义；未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。
