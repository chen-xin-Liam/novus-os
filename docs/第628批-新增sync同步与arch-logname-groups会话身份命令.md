# 第 628 批：新增 `sync` 同步与 `arch` / `logname` / `groups` 会话身份命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 190`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（HEAD 前序为 `1db5a452f25095b1d06459b9719f32549fd393fb`，收尾前再次 fetch 仍无新提交）。

## 新增内容

1. **`apps/src/shell/sync.rs`**（256 行，MD5 `c311eeb753b063ac47b5992eec88582c`）——GNU sync 常用子集的无堆实现
   - **同步语义**：无操作数时同步根文件系统与挂载表中所有活动挂载点；有操作数时逐个同步 FILE（或 `/` 下的任意绝对/相对路径）。普通文件用 `SYS_OPENAT`（O_RDONLY）打开后调用 `SYS_FSYNC`；目录由于 `SYS_OPENAT` 拒绝目录，改用 `SYS_OPENDIR` 取得目录描述符再调用 `SYS_FSYNC`（内核 `sys_fs_sync` 不拒绝目录描述符，直接调用后端 `fs->sync`，等价刷新整个文件系统，无需新增系统调用）。
   - **选项**：`-d/--data`（仅数据，无操作数时按 GNU 报 `sync: --data needs at least one argument` rc=1）、`-f/--file-system`（同步操作数所在文件系统，无操作数时与普通 `sync` 一样刷新全部挂载）、`-d` 与 `-f` 同时出现报 `sync: cannot specify both --data and --file-system` rc=1；长短选项均支持 GNU 风格唯一前缀（`--dat`/`--d`/`--f` 等）；`--help`、`--version`、`--`；坏长选项/带参数的无参选项/坏短选项诊断按 GNU 文案 rc=1。
   - **诊断与边界**：缺失操作数按 GNU 格式输出 `sync: error opening 'NAME': No such file or directory`；其他错误映射 Permission denied / Not a directory / Is a directory / File name too long / Too many levels of symbolic links / Read-only file system / Input/output error；fsync 失败输出 `sync: error syncing 'NAME': ...`；`SVC_ENOTSUP` 与只读挂载视为成功（无可写回内容）。无参全局同步逐文件系统 best-effort，与 POSIX `sync()` 一样不因单个后端错误改变退出码；相对路径经 `Shell::abs_path` 展开并按工作目录解析。静态缓冲区，无堆。

2. **`apps/src/shell/ident.rs`**（228 行，MD5 `f87000d0596ae46692255e9a297e4a0f`）——会话身份三命令
   - **`arch`**：输出 `x86_64`（与 `uname -m` 一致），支持 `--help`/`--version`/`--`，多余操作数报 `arch: extra operand 'X'` 与 Try 提示 rc=1。
   - **`logname`**：Novus OS nsh 只有一个会话用户 `user`（与 `whoami`/`id` 一致），输出 `user`；支持 `--help`/`--version`/`--`，多余操作数按 GNU 报错 rc=1。因 nsh 没有 utmp/wtmp 登录记录数据库，未采用 GNU 在无登录记录环境下的 `no login name`，而是报告当前会话用户。
   - **`groups`**：无操作数输出 `user`；`groups user` 输出 `user : user`；未知用户输出 `groups: 'X': no such user` 并继续处理后续操作数，最终 rc=1；支持多个 USERNAME、`--`、`--help`/`--version`。
   - 三个命令共用 GNU getopt_long 风格的选项扫描：长选项唯一前缀匹配、缺参/带参拒绝、未知长选项与坏短选项诊断、`--` 终止选项，并允许操作数之后继续识别选项（如 `arch foo --help` 仍输出帮助），与 GNU 行为一致。版本品牌统一为 `<cmd> (Novus OS nsh) 1.0`。

3. **注册**
   - `apps/src/shell/mod.rs`（2005 行，MD5 `38e30a8df42fef7d89d5aab268dfc8c8`，+2）：声明 `mod sync;` 与 `mod ident;`。
   - `apps/src/shell/cmds.rs`（13204 行，MD5 `a086e0e0b8dd1fc784bb659fe94ff6ba`，+6）：导入 `cmd_sync` 与 `cmd_arch`/`cmd_logname`/`cmd_groups`，在 `BUILTINS` 注册 `sync`、`arch`、`logname`、`groups`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（14151 行，MD5 `5cf875b225aa00a3dae44e2586c7f722`，+138 行）：新增 68 项 `nsync.*` / `narch.*` / `nlogname.*` / `ngroups.*`（统一 `/tmp/t628` 隔离目录），覆盖 `sync` 无参/文件/目录/多操作数/缺失/混合失败、`-d` 无操作数与带文件、`-f` 无参/文件、`-d -f` 与 `-df` 冲突、`--data` 长选项与前缀、带参数拒绝、坏长短选项、`-` 与 `--` 操作数、选项在操作数之后、help 首行、version；`arch`/`logname`/`groups` 的正常输出、额外操作数、`-`、`-- -x`、坏选项、带参 `--help=x`、操作数后 `--help`、帮助首行与版本，以及 `groups` 多用户/未知用户/混合/空字符串参数/`--` 行为。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 190`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` dot/ifs_len、`parse.rs` in_word/item_len/on；`sync.rs`/`ident.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-628.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7865 → 7933 checks（+68），0 failures**（`/tmp/sel628.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（`/tmp/scan628.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**（`/tmp/mem628.log`）；`python3 scripts/check_proccalls.py`：**46/46**（`/tmp/proc628.log`）。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**（`/tmp/ref628.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch628.rc=0`，日志 `/home/user/.novus-tools/check-host-628.log`）。
- GNU 差分（宿主机 GNU coreutils 8.32，`LC_ALL=C`，probe 重建后逐命令比较 rc 与合流 stdout）：
  - 61 例中 57 例逐字节一致；4 例差异仅为 `--version` 品牌文案（GNU 长版权文本 vs `<cmd> (Novus OS nsh) 1.0`），无功能差异。覆盖 `sync` 无参/文件/目录/多文件/缺失/`-d`/`-f`/冲突/长前缀/错误选项/操作数位置/`--`/help，`arch`/`logname`/`groups` 的正常输出、额外操作数、坏选项、带参拒绝、操作数后的选项与帮助。
  - `logname` 正常输出在宿主机 GNU 环境中因无登录记录报 `no login name` rc=1，nsh 按其固定会话用户输出 `user`（已作为预期差异记录）；两者诊断、选项解析与其他命令行为一致。
  - selftest 68 项期望先由 probe 与 GNU 逐例核对一致后写入（`logname` 成功输出按 nsh 会话语义特判）。

## 已知边界

- `sync` 的 `-d/--data` 在 nsh 会向 `SYS_FSYNC` 传递 `data_only=true`，但内核当前 `sys_fs_sync` 对 data_only 仍调用后端完整 `fs->sync`（不做仅数据/元数据区分）；`-f/--file-system` 与普通文件同步都通过后端整文件系统刷新实现，效果与 GNU 一致。
- `sync` 操作数的 errno 文案基于 `SYS_STAT`/`SYS_OPENAT` 返回码映射；通用 `-1` 缺失按 `No such file or directory` 报告，非标准后端错误可能落到默认文案；无符号链接语义处理（VFS 当前无符号链接）。
- `logname`/`groups`/`id` 共用 nsh 单用户会话模型（`user`，uid/gid 1000），不读取 `/etc/passwd`/`/etc/group`/utmp，因此不支持任意系统用户名与组列表查询；`arch` 固定返回 `x86_64`（本用户态唯一目标架构）。
- 暂未新增 `nproc`（内核未向用户态暴露精确 CPU 核心数，`hwcap` 仅提供 multicore 是否支持）、`hostname`（无 sethostname 系统调用且仅只读别名价值有限）与 `chmod`/`chown`（内核无对应系统调用）。
- 与项目其他命令一致，诊断与 stdout 共用单一 Sink，重定向时诊断随 stdout 写入目标。
