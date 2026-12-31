# 第 645 批：`expand`/`unexpand` 对齐 GNU coreutils 8.32（完整帮助、大 tab stop 与溢出诊断）

日期：2026-12-27

## 上游同步

开工时执行 `git fetch upstream main`（SSH 私钥 `/home/user/.ssh/id_ed25519_zcy`）：`upstream/main` 仍为 `ba89a01`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。`expand` / `unexpand` 的 tab stop 解析存在多重限制和诊断差异：

- 固定 `MAX_TABS = 64` 的 `[u64; 64]` 表：GNU 接受 65 项 tab stop 列表（`expand -t 1,2,...,65` 输出 `a b`，`unexpand` 同理），nsh 直接报 `too many tab stops`；
- 固定 `MAX_TAB_STOP = 65536`：GNU 接受 `65537`、`100000`、`4294967296` 直至 `u64::MAX`，nsh 报 `tab size too large`；
- 超出 `u64` 的值（如 `18446744073709551616`）GNU 报 `tab stop is too large 'ARG'`（只引用出错的那段数字，去掉 `/` 或 `+` 前缀），nsh 只输出 `tab size too large` 且不带原始参数；
- `--help` 仍是旧简化版，与 GNU 完整帮助不一致；文件不存在/目录诊断仍为小写 `no such file` / `is a directory`。

## 修改内容

### `apps/src/shell/expand.rs`（592 行，MD5 `230a8b8efb624bfc63414c97a7db6fd8`）

1. **GNU `--help` 原文**：`EXPAND_HELP` 替换为 GNU coreutils 8.32 `LC_ALL=C` 的完整帮助（1133 字节，MD5 `156f47bccb5dd5f0505053548eba289b`，与 `/usr/bin/expand --help` 逐字节一致），补齐 `Mandatory arguments to long options...`、`-t, --tabs=LIST` 说明与页脚。
2. **提升 tab stop 容量**：`MAX_TABS` 由 64 提升为 512（`[u64; 512]`，无堆分配），合法接受 65 项及跨多个 `-t` 累积的列表。
3. **移除 65536 tab stop 上限**：将原先 `saturating_mul` + `v > MAX_TAB_STOP` 改为 `checked_mul(10)` + `checked_add(digit)` 的 `u64` 检查；`0..=u64::MAX` 的 tab stop 均按 GNU 接受，仅在真正超出 `u64` 时返回 `TabError::TooLarge`。
4. **溢出诊断对齐**：`TabError::TooLarge` 改为携带出错数字段的 `(start, len)` 字节区间；`tab_error` 输出 `expand: tab stop is too large 'ARG'`，只引用溢出的那段数字（例如 `-t 1,999999999999999999999` 与 `-t /18446744073709551616` 分别输出 `'999999999999999999999'` 与 `'18446744073709551616'`）。
5. **errno 诊断对齐**：文件不存在改为 `expand: ARG: No such file or directory`，目录改为 `expand: ARG: Is a directory`。

### `apps/src/shell/unexpand.rs`（438 行，MD5 `d70d1ca08cd9d299543be3dab87aba`）

1. **GNU `--help` 原文**：`UNEXPAND_HELP` 替换为 GNU coreutils 8.32 `LC_ALL=C` 的完整帮助（1248 字节，MD5 `f123a65b58b1227776f24698dd9b8b1b`，与 `/usr/bin/unexpand --help` 逐字节一致）。
2. 复用 `expand` 的 `TabStops` / `tab_error`，同步获得 512 项容量、`u64` tab stop 与精确溢出引用诊断；文件不存在/目录诊断改为 `unexpand: ARG: No such file or directory` / `unexpand: ARG: Is a directory`。

### `scripts/shell-exec-selftest.rs`（18801→18861 行，MD5 `8b8fed082a19f8acbf2ac9b43dfdb1ee`）

- 更新 Round 499 中 4 条 errno 期望（`expand`/`unexpand` 的 missing、dir）为 GNU 大小写文案。
- 新增 `test_shell_posix_645_expand_tab_stops_gnu_parity`，main 中紧随 644 注册；共 30 项检查：
  - GNU `--help` 全文字节数、末行、翻译地址、`--he` 前缀（expand 4 + unexpand 4）；
  - 65 项 tab stop：`expand` 单参数、拆成两个 `-t` 累积、`unexpand` 对 tab 与空格（4）；
  - >65536 tab stop：`65536`/`65537`/`100000`、`/65537`、`+65537`、`u64::MAX`（无 tab 输入）、`unexpand -t 65537`、显式两项 `65537,131074`（8）；
  - u64 溢出：expand/unexpand 单项、列表中项、`/` 前缀、`+` 前缀（6）；
  - expand/unexpand 文件不存在与目录诊断（4）。
- 期望均由 GNU coreutils 8.32 `LC_ALL=C` 实测，并先经 nsh 探针逐字节核对。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警（日志 `/tmp/g645/build.log`）。
- **探针差分矩阵**（`/tmp/g645/diff_cases.txt`，29 项；nsh 探针与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：**29/29 逐字节一致**，覆盖完整帮助、65 项 stop（expand/unexpand）、重复 `-t` 累积、65536/65537/100000/`/`/`+`、u64 溢出（单项/列表中项/`/`/`+`）与 errno 诊断。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9864 checks，0 failures**（644 批 9834 → 9864，+30；日志 `/tmp/g645/exec.log`）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**（日志 `/tmp/g645/scan.log`）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9864/0；日志 `/tmp/g645/check-host.log`）。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `expand --version` / `unexpand --version` 保持 nsh 品牌串（有意不与 GNU version 正文一致），`--help` 已与 GNU 8.32 逐字节一致。
- `expand`/`unexpand` 内部 tab stop 表容量为 512 项（无堆分配）；超过 512 项仍报 `too many tab stops`。单条 shell 的命令参数受 255 字节单参数上限约束，常规列表与 40 个参数以内的常见累积都远低于该上限。
- GNU `unexpand` 对极大的显式 tab stop（如 `u64::MAX`）会因内部表分配报 `memory exhausted`；nsh 不建立堆表，按数值计算并接受，不复刻该失败方式。
- 其余路径级错误（`bad path`、`read error`）文案沿用既有实现；差分基于 C locale 单字节语义，未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。
