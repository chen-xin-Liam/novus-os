# 第 669 批：`kill` 内建功能 + `whoami`/`link`/`unlink` 对齐 GNU 选项解析

日期：2026-12-29
分支：`fix/nightly-bugfixes`

## 目标

按用户要求本轮至少修复 10 个以上真实缺陷，并按 `templates/shell-command/README.md` 开发手册推进一个功能。本轮实际定位并修复 **23 个独立缺陷**，并按手册新增 **`kill` 内建命令**。

## 功能：`kill` 内建命令

- 按开发手册在 `apps/src/shell/cmds.rs` 实现 `cmd_kill`，并在 `const BUILTINS` 注册 `("kill", cmd_kill)`；同步在 `apps/src/shell/help.rs` 增加 `kill` 详细主题。自动接入 `which`/`type`/管道/重定向/`$(...)`/`; && ||`。
- 内核接口：`apps/src/sys.rs` 新增 `sys::kill(pid, sig)` 包装 `SYS_KILL=44`（内核 `sys_kill` 转到 `signal_raise`）。`kernel/signal.c` 的 `signal_raise` 拒绝 `sig==0`，因此 `kill -0 PID` 的存在性探测改为调用 `sys::process_list` 并忽略 `state==3`（EXITED）的进程，不回退到非法 `sig=0` 系统调用。
- 选项：`-s SIGSPEC`、`-n SIGNUM`、`-SIGSPEC`（如 `-9`、`-TERM`、`-SIGCONT`）、`-l`/`-L`/`--list`、`--help`/`--version` 及唯一长选项前缀；`--` 结束选项；支持一次多个 PID 并逐个报告错误。
- 信号表：内核使用的 Linux 1..31 编号（`HUP`…`SIGSYS`，含 `STKFLT`/`POLL`/`PWR`），名称大小写不敏感并接受 `SIG` 前缀；兼容别名 `IOT`(6)、`CLD`(17)、`IO`(29)。`-l` 无参数逐行列出 31 个信号；带参数时名称转数字、数字转名称，`0`/`128` 输出 `EXIT`、`129..159` 按 `status-128` 翻译，未知规格逐项报 `invalid signal specification` 并最终返回 1。
- 发送语义：默认 SIGTERM；`-n` 只接受 0..31 数字；`-s` 与 `-SIGSPEC` 接受名称或数字；0 只探测存在性；1..31 调用 `SYS_KILL`，目标不存在报 `kill: (PID): No such process` 并返回 1；PID 必须为正整数，非法报 `invalid process ID`。
- 主机测试桩：`scripts/shell-exec-selftest.rs` 的 `sys::process_list` 返回 pid 1（nsh/RUNNING）与 pid 2（worker/READY）两个记录，新增 `sys::kill` 桩对 pid 1/2 且信号 1..31 返回成功，其余返回 -1，用于验证探测/发送/缺失目标路径。

## 修复缺陷清单（23 项）

### `whoami`（12 项）

1. `whoami` 完全忽略所有参数：`--help` 不显示帮助而仍输出 `user`；现输出与 GNU coreutils 8.32 LC_ALL=C argv0=`whoami` 逐字节一致的 477 字节帮助（MD5 `c00cb65f941b456819a571bcfdf03811`）并返回 0。
2. `--version` 被忽略；现输出 `whoami (Novus OS nsh) 1.0` 并返回 0。
3. 长选项无唯一前缀支持；现 `--h`/`--he` 命中帮助。
4. `--v`/`--ver` 前缀未命中版本；现按 GNU getopt_long 唯一前缀规则输出 nsh 版本串。
5. `--help=1`/`--help=` 未拒绝参数；现报 `whoami: option '--help' doesn't allow an argument` 与 Try 提示并返回 1。
6. `--version=1`/`--version=` 未拒绝参数；现按规范名报同样的带值诊断。
7. `--=`、`--=x` 等歧义前缀原被静默忽略；现输出完整候选 `possibilities: '--help' '--version'` 并保留原参数体。
8. 未知长选项（`--bogus`、`---help`）原被静默忽略；现报 `unrecognized option` 并返回 1。
9. 非法短选项（`-h`、`-s` 等）原被忽略；现报 `invalid option -- 'x'` 并返回 1。
10. 额外操作数（`x`、`x y`）原被忽略；现只报首个操作数 `extra operand 'x'` 并返回 1。
11. `--` 后操作数边界与 `-` 操作数原缺失；现 `whoami --` 正常输出 `user`，`whoami -- --help`/`whoami -` 报 extra operand。
12. 无 GNU 选项置换语义：`whoami x --help` 原输出 `user`；现先扫描全部选项，遇到帮助/版本立即输出且优先于 extra operand，与 GNU 一致。

### `link` / `unlink`（10 项）

13. `link --help` 缺少 GNU 8.32 的在线帮助、翻译报告、Full documentation 与 info 页脚（481 字节、MD5 `4892f12231e5fe22f00cf929f5e380fb`）；现逐字节补齐。
14. `unlink --help` 同样缺少 GNU 页脚（463 字节、MD5 `924b26a7055bd4933e804d7f37438826`）；现逐字节补齐。
15. `link` 长选项只认精确 `--help`，`--h`/`--he` 报未知选项；现支持唯一前缀。
16. `link` 的 `--v`/`--ve` 原失败；现前缀命中版本。
17. `unlink` 的 `--h`/`--he` 原失败；现前缀命中帮助。
18. `unlink` 的 `--v`/`--ve` 原失败；现前缀命中版本。
19. `link --help=1`/`--version=1` 原报 unrecognized；现按规范名报 `option '--X' doesn't allow an argument`。
20. `unlink --help=1`/`--version=1` 原报 unrecognized；现报同样的带值拒绝诊断。
21. `link --=x` 原报 unrecognized；现报歧义并列出 `'--help' '--version'` 两项候选。
22. `unlink --=x` 原报 unrecognized；现报歧义并列出两项候选。

### 帮助主题（1 项）

23. `help whoami` 主题原只有一行 `Usage: whoami`，未反映 GNU 选项；现更新为 `Usage: whoami [OPTION]...`、说明 `Same as id -un.` 及 `--help`/`--version`。

## 验证

- GNU 对照差分：`whoami`/`link`/`unlink` 各 17 项共 51 项主矩阵，除 6 项 `--v`/`--ver` 的 nsh 品牌版本串差异外，其余 45 项 stdout/stderr 与退出码逐字节一致（帮助 MD5 分别 `c00cb65f941b456819a571bcfdf03811`、`4892f12231e5fe22f00cf929f5e380fb`、`924b26a7055bd4933e804d7f37438826`）。
- `scripts/shell-exec-selftest.rs`（22814→22942 行、MD5 `686b58c6fe51fdcbb7e6fe6be752c964`）：新增 `test_shell_posix_669_whoami_link_kill` 101 条 `h.expect` 断言，覆盖三命令帮助/前缀/歧义/带值拒绝/未知选项/操作数与 `--`、`help whoami`、`kill` 的 `-s/-n/-SIGSPEC/-l/-L/--list/--help/--version`、信号名/别名/数字翻译、`-0` 探测、多 PID、缺失目标与非法信号/PID 诊断；checks 12629→12730。
- GNU 8.32 帮助与行为在 Linux 宿主机以 LC_ALL=C、argv0 对齐实测；`whoami --help` 477 字节、`link --help` 481 字节、`unlink --help` 463 字节均与 `/usr/bin/*` 逐字节一致。
- 构建：release `nsh` 构建 exit=0，仅既有 5 条 lib warning（`grep -c '^warning:'`=6 含汇总行）；探针重建 exit=0。
- 全套验证：`shell-exec` 12730 checks / 0 failures；`shell-scan` 196/0；`check-host` exit=0 且 `out/ci/host/report.json` `ok=true` 181/181 pass；`check_memcalls` 13/13；`check_proccalls` 46/46。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO、GPG 签名验证条件。

## 边界与说明

- `kill` 仅覆盖内核支持的信号 1..31，不模拟 POSIX 实时信号/作业控制（pid 必须为正整数，不接受负 PGID/jobspec）；信号 0 通过 `process_list` 探测，忽略 EXITED 记录。
- `kill` 的版本/帮助为 nsh 自有规格（非 procps-ng/bash 逐字节对齐）；`--list` 为 nsh 扩展长选项，输出格式为逐行 ` 1) SIGHUP` 等 31 行。
- `whoami`/`link`/`unlink` 帮助固定为 GNU coreutils 8.32 LC_ALL=C 文本；`--version` 保留 nsh 品牌串属于已知非缺陷差异。
- ROADMAP G-F02/P1-03 已同步：新增 `kill` 内建，剩余 `awk` 等。
