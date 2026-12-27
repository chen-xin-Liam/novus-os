# 第 644 批：`comm` 对齐 GNU coreutils 8.32（长输出分隔符、完整帮助与 errno 诊断）

日期：2026-12-27

## 上游同步

开工时执行 `git fetch upstream main`（SSH 私钥 `/home/user/.ssh/id_ed25519_zcy`）：`upstream/main` 仍为 `ba89a01`，`git rev-list --count HEAD..upstream/main` 为 0，无新提交，本轮无需 merge。

## 本批方向

继续以 GNU coreutils 8.32 为基准做差分对齐（`LC_ALL=C`，stdout+stderr+rc 逐字节比较）。`comm` 在旧实现中存在一个静默截断缺陷：

- `--output-delimiter` 被存入固定的 `[i16; 64]` 数组并直接截到 64 字节，超过 64 字节的分隔符输出会被截短（例如 70 位分隔符只输出前 64 字节），而且 `--total` 行同样被截断；
- 重复 `--output-delimiter` 的冲突判断只比较截断后的前 64 字节，因此两个前 64 字节相同、后续不同的长分隔符会被误判为相同而静默接受；长度不同但前 64 字节相同的分隔符也会被误判；
- `comm --help` 缺少 GNU 帮助页脚（在线帮助、翻译报告地址、`Full documentation` 与 `info '(coreutils) comm invocation'`）；
- 打不开文件/目录时的诊断是小写 `no such file` / `is a directory`，与 GNU 的 `No such file or directory` / `Is a directory` 不一致。

## 修改内容

### `apps/src/shell/comm.rs`（796→738 行，MD5 `a197806e38b37a25af14353c3c7bf614`）

1. **GNU `--help` 原文**：`COMM_HELP_USAGE` 替换为 GNU coreutils 8.32 在 `LC_ALL=C` 下的完整帮助（1450 字节，MD5 `e0b5baed3d15bb432bb46ed014dfa33d`，与 `/usr/bin/comm --help` 逐字节一致），补齐页脚三行。
2. **移除 64 字节输出分隔符上限**：
   - `CommOpts` 改为带生命周期的 `CommOpts<'a>`，`delim` 直接借用 `--output-delimiter` 的参数字节切片，不再复制到 `[i16; 64]` / `[u8; 64]` 固定数组，也不存在静默截断；
   - 空分隔符语义保持不变：列缩进写一个 NUL 字节（`emit_delim`），`--total` 分隔写空串（`emit_total_delim`）；
   - `set_delim` 只保存参数切片，参数在整条命令执行期间由命令参数表持有，无需堆分配；
   - 长分隔符可用于列缩进（列 2 一份、列 3 两份）与 `--total` 的每个字段之后，支持任意可传入的参数字节数（shell 单参数上限 255 字节）。
3. **重复分隔符冲突判断改为完整比较**：`o.delim_set && o.delim != v` 同时比较长度和全部内容，修复前 64 字节相同但后续字节/长度不同时误接受的问题。
4. **errno 诊断对齐**：`open_side` 文件不存在改为 `comm: ARG: No such file or directory`，目录改为 `comm: ARG: Is a directory`。

### `scripts/shell-exec-selftest.rs`（18770→18801 行，MD5 `17c808bc38df4aadeaae52c189b96a1b`）

- 更新 Round 495 中三条 errno 期望（`comm.nofile` / `comm.directory` / `comm.second_nofile`）为 GNU 大小写文案。
- 新增 `test_shell_posix_644_comm_gnu_parity`，main 中紧随 643 注册；共 23 项检查：
  - GNU `--help` 全文 1450 字节、页脚、翻译地址与 `--h` 前缀（4 项，另 1 项初始化）；
  - 70 位十进制分隔符：`-3`、`--total`、默认三列、`-1`、`-12 --total`、64 位边界、重复相同、末字节不同冲突、长度不同冲突、值内含 `=`、空分隔符 `--total`（11 项）；
  - 80 字节 UTF-8 分隔符（40 个 `é`）用于 `-3` 与 `--total`（2 项）；
  - 文件不存在/目录/第二操作数不存在/双侧标准输入边界/品牌版本串（5 项）。
- 期望均由 GNU coreutils 8.32 `LC_ALL=C` 实测，并先经 nsh 探针逐字节核对。

## 验证

- **nsh release 构建**：`cargo build --manifest-path apps/Cargo.toml --release --target x86_64-unknown-none --bin nsh` exit=0，仅既有 5 条 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on），无新增告警（日志 `/tmp/g644/build.log`）。
- **探针差分矩阵**（`/tmp/comm_cases.txt` 47 项 + `/tmp/comm_long.txt` 7 项，共 54 项；nsh 探针与 GNU coreutils 8.32 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - **52/54 逐字节一致**，覆盖完整帮助、全部选项前缀、`-1/-2/-3/-z/--total/--check-order/--nocheck-order` 组合、空/重复/多字节分隔符、70 位长分隔符、64 位边界、值内含 `=`、错误诊断；
  - 剩余 2 项为有意保留的边界：`comm --version` 保持 nsh 品牌串，`comm - -` 保持显式 `comm: both files cannot be standard input`（GNU 在双 stdin 管道下会先输出一行再报 `Bad file descriptor`）。
- **shell-exec**：`scripts/shell-exec-selftest.sh` 实测 **9834 checks，0 failures**（643 批 9811 → 9834，+23；日志 `/tmp/g644-exec.log`）。
- **shell-scan**：`scripts/shell-scan-selftest.sh` 实测 **196 checks，0 failures**（日志 `/tmp/g644/scan.log`）。
- **memcalls/proccalls**：`scripts/check_memcalls.py` 13/13，`scripts/check_proccalls.py` 46/46。
- **check-host**：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` exit=0，`out/ci/host/report.json` `ok=true`，**181/181 PASS**（含 shell-scan 196/0、shell-exec 9834/0；日志 `/tmp/g644/check-host.log`）。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做相关验证。

## 已知边界

- `comm --version` / `--v` / `--ver` / `--vers` 保持 `comm (Novus OS nsh) 1.0` 品牌串（有意不与 GNU version 正文一致），`--help` 已与 GNU 8.32 逐字节一致。
- `comm - -` 保持显式错误并 rc=1，不复刻 GNU 双 stdin 管道先输出再报 `Bad file descriptor` 的行为。
- 分隔符长度受 nsh 单参数 255 字节限制（与 GNU 命令行同一 shell 限制一致）；本实现不再有 64 字节内部截断，且不引入堆分配。
- `fs::open` 失败而非不存在/目录的其他错误仍输出 `comm: ARG: cannot open`（当前 VFS 主要暴露不存在与目录两类错误）；差分基于 C locale 单字节语义，未覆盖多字节 locale、Windows/EFI 构建与真实 QEMU 环境。
