# 第 646 批：`fold` 对齐 GNU coreutils 8.32（移除 16 KiB 行/宽度上限、完整帮助、废弃 -N 宽度与诊断）

日期：2026-12-27

## 上游同步

开工时执行 `git fetch upstream main`（SSH 私钥 `/home/user/.ssh/id_ed25519_zcy`）：`upstream/main` 仍为 `ba89a01`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。`fold` 存在以下真实缺陷/差异：

- 固定 `SEG_MAX = 16384` 的行缓冲：`fold -w 16385` 被直接拒绝（`invalid number of columns: '16385'`），而 GNU 接受任意 `1..=SIZE_MAX-9` 的宽度；同时旧实现把整行缓存在 `[u8; 16384]`，`-s` 模式或含大量退格/回车的长行在 `len` 超过 16384 时还会越界；旧实现用 `if len > 0` 判断，无法在超宽行（宽 tab）后正确继续。
- GNU 宽度上限是 `SIZE_MAX - TAB_WIDTH - 1`（`u64::MAX - 9 = 18446744073709551606`），`18446744073709551607` 及以上应报 `Value too large for defined data type`；旧实现只对 `> u64::MAX` 判溢出，且更早被 16384 截断。
- 缺少 GNU 废弃的 `-N` 宽度写法（`-2`、`-23`、`-s3` 等；`-1s` 按 GNU 解析为非法 `'1s'`）。
- 空长选项名（`--=x`）GNU 报 ambiguous 并列出全部候选，旧实现报 unrecognized。
- `--help` 是旧简化版，缺页脚；文件错误为小写 `no such file` / `is a directory`，且未按 GNU `quotef()` 引用特殊文件名。

## 修改内容

### `apps/src/shell/fold.rs`（501→542 行，MD5 `33aa0e618b8e19c3f7edaf1b91cf6780`）

1. **GNU `--help` 原文**：替换为 GNU coreutils 8.32 `LC_ALL=C` 完整帮助（731 字节，MD5 `d6ad3f75abbda0e65ada33e5e819f12a`，与 `/usr/bin/fold --help` 逐字节一致）。
2. **重写为流式折叠算法，移除 16384 上限**：
   - 不再分配 `[u8; SEG_MAX]` 整行缓冲。`-s` 模式下，当前行到最近一个空白（空格/tab）及之前的字节在确认后立即流式输出，仅把*最后一个空白之后*的非空白尾段暂存在静态 256 KiB arena（`FOLD_TAIL`，无堆分配）；
   - 宽度溢出时按 GNU 语义：若存在空白则输出换行并重放尾段、重算列号后重新尝试当前字符；无空白时在非空行尾换行后重新处理当前字符；空行遇到超宽单字符（如 width<8 的 tab）按 GNU 直接保留该字符不循环；
   - 普通无空白长行、`-s` 模式的完整空白前缀不再受 16384 字节限制；每字符仅在尾段 arena 满时安全报 `fold: line too long (limit 262144 bytes)` 并 rc=1（不再越界）。
3. **宽度解析对齐 GNU**：`MAX_WIDTH = u64::MAX - 9`；`parse_width` 用 `u128` 累加并将 `> MAX_WIDTH` 判为 `Value too large for defined data type`，`0` 仍为 `Numerical result out of range`；接受前导空白与 `+`，拒绝尾随字符/负号/空串。
4. **支持废弃 `-N` 宽度语法**：短选项解析 `0..=9` 取当前参数剩余整段作为宽度（`-2`=2，`-23`=23，`-1s` 报 `'1s'` 非法），并保留后出现 `-w/-N` 覆盖前值的 GNU 行为。
5. **空长选项名 ambiguous 诊断**：`--=x` 输出 GNU 原文 `fold: option '--=x' is ambiguous; possibilities: '--bytes' '--spaces' '--width' '--help' '--version'` + Try 提示。
6. **errno 诊断对齐**：引入 `fold_file_error` 调用 `cut::put_filename`（GNU `quotef` 语义），文件不存在/目录输出 `fold: NAME: No such file or directory` / `fold: NAME: Is a directory`，含空格/冒号的文件名按 GNU 引用。

### `apps/src/shell/cut.rs`（1202 行，MD5 `c45d17fadad408a5d0e9421ec3cef7cb`）

- 仅将 `put_filename` 改为 `pub(super)` 供 `fold` 复用 GNU `quotef()` 文件名引用，无行为改动。

### `scripts/shell-exec-selftest.rs`（18861→18925 行，MD5 `07c95fa302b328d4b8f452eb29e9de9b`）

- 更新既有 Round 499 检查：`fold.missing_then_valid`/`fold.missing_file`/`fold.dir` 改为 GNU 大小写与引用文案；`fold.bad_width_cap` 改为 `fold.width_16385`（expect `abc\n`、rc=0）；`fold.help`/`fold.help_prefix` 改为完整 731 字节 GNU 帮助。
- 新增 `test_shell_posix_646_fold_gnu_parity`，main 中紧随 645 注册；共 32 项检查：
  - GNU help 731 字节/末行/翻译地址/前缀（4）；
  - >16384 宽度：100000、4294967296、i64::MAX、`u64::MAX-9`、`+max`、`max+1`、`u64::MAX`、`u64::MAX+1`（8）；
  - 长输入实际折叠：`seq 1 5000 | tr ...` 在 `-w 16385`（无 -s / -s）与 `-w 100` 的行数/字节数（6）；
  - 废弃 -N：`-2`/`-23`/`-1s`/`-s3`/`-s -3`/`-b2`/`-0`/`-w2 -3`/`-3 -w2`（9）；
  - `--=x` ambiguous（1）；GNU quotef 文件名诊断（`a b`、`a:b`，2）；宽 tab 与 CR 重放（2）。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警（日志 `/tmp/g646/build.log`）。
- **探针差分矩阵**（nsh 探针与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - `/tmp/g646/cases.txt` 92 项：91/92 逐字节一致；唯一差异 `fold --vers` 为有意保留的 nsh 品牌版本串（3 行输出差异日志）；
  - `/tmp/g646/fuzz.txt` 300 项随机 `a/b/c/空格/tab/退格/CR/换行` 字符串 × 14 种 `-w/-s/-b/-N` 组合：**300/300 逐字节一致**。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9896 checks，0 failures**（645 批 9864 → 9896，+32；日志 `/tmp/g646/exec.log`）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**（日志 `/tmp/g646/scan.log`）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9896/0；日志 `/tmp/g646/check-host.log`）。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `fold --version` 保持 `fold (Novus OS nsh) 1.0` 品牌串（有意不与 GNU version 正文一致），`--help` 已逐字节一致。
- `-s` 模式的“最后一个空白之后的非空白尾段”使用固定 256 KiB 静态 arena（no-heap 约束）；超过 262144 字节时输出 `fold: line too long (limit 262144 bytes)` 并 rc=1，不复刻 GNU 动态 heap 的无限行缓冲。无前置空白的整行及所有前缀仍可任意流式通过，不再有 16384 字节行/宽度限制。
- 本实现无堆分配；`fs::open` 失败但非不存在/目录的其他 errno 仍统一显示 `No such file or directory`，`fold: read error` 文案沿用既有。
- 差分基于 C locale 单字节语义，未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。
