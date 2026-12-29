# 第 678 批：GNU 完整帮助/长选项对齐与 uptime 内建

- 日期：2026-12-29
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 修复 `env`、`mkdir`、`rmdir`、`groups`、`logname`、`sync`、`arch` 的 GNU 完整帮助、长选项表驱动解析、唯一前缀/歧义候选、带值/缺参诊断与 `Try '... --help'` 页脚，共 34 项真实缺陷。
2. 按 `templates/shell-command/README.md` 开发手册新增 `uptime` 内建（`apps/src/shell/uptime.rs`）。

## 修复缺陷

### env（10 项）
1. `--help` 补全为 GNU coreutils 8.32 完整 1538 字节（MD5 `a3e8db01d2cb85398904e9dd6c238635`），此前被 unrecognized 拒绝 rc125。
2. 新增 `--version` 输出 `env (Novus OS nsh) 1.0`。
3. 12 项长选项表驱动解析，支持唯一前缀（`--he`/`--ver`/`--ign...` 等）且精确匹配优先。
4. `--=`/`--=x` 由 unrecognized 改为 ambiguous，按 GNU 顺序列出 12 个候选并保留原 token 与 Try 页脚；`--i`、`--d` 等二义前缀同样输出候选。
5. 无参长选项带 `=值` 按规范名报 `doesn't allow an argument`（如 `--he=1` 报 `--help`）。
6. 缺参长选项按规范名报 `requires an argument`（`--unset`/`--chdir`/`--split-string`），短选项 `-u`/`-C`/`-S` 保留 `option requires an argument -- 'x'`。
7. 短选项支持簇与紧贴参数：`-i0` 同时生效、`-uHOME`、`-C/tmp`。
8. 实现 `-C`/`--chdir`：切换工作目录后执行命令并在退出前恢复原 cwd；不存在报 `env: cannot change directory to '<dir>': No such file or directory` rc125，非目录报 `Not a directory`。
9. 实现 `-v`/`--debug` 与信号类选项 `--default-signal`、`--ignore-signal`、`--block-signal`（可选 `=SIG`）、`--list-signal-handling` 的兼容无操作路径（nsh 无信号处置/子进程调试状态）。
10. `-S`/`--split-string` 不再误报 invalid option 或静默跳过：缺参正常诊断，带值明确报 `env: option '--split-string' is not supported in nsh` rc125。

### mkdir（8 项）
1. 新增 `--help`，完整 GNU 8.32 997 字节（MD5 `482f6c285e2110b90eca988b70e0f9ef`）。
2. 新增 `--version` 输出 `mkdir (Novus OS nsh) 1.0`。
3. 6 项长选项表（context/mode/parents/verbose/help/version）驱动，支持唯一前缀且精确优先。
4. `--v` 报 ambiguous `'--verbose' '--version'`；`--=`/`--=x` 列出全部 6 项。
5. 无参长选项带值按规范名拒绝并附 Try 页脚。
6. `--mode` 缺参报规范名 `option '--mode' requires an argument`；`-m` 缺参报 `option requires an argument -- 'm'`；`-m755`/`--mode=755` 兼容解析。
7. 接受 `-Z`/`--context` 为兼容无操作（不误当路径或 unknown option）。
8. missing operand、invalid option、unrecognized option 诊断统一补 `Try 'mkdir --help' for more information.`。

### rmdir（8 项）
1. 新增 `--help`，完整 GNU 8.32 788 字节（MD5 `4262cfd2140dad02bcfa96e6a1e95768`）。
2. 新增 `--version` 输出 `rmdir (Novus OS nsh) 1.0`。
3. 长选项表含 GNU 隐藏同义项 `--path`（与 `--parents` 共享语义 id），`--p`/`--pa`/`--path`/`--parents` 均作为 parents 接受而非误报歧义。
4. 按语义 id 去重判定歧义：`--v` 报 `'--verbose' '--version'`，`--=`/`--=x` 按完整表列出含 `--path` 的 6 个候选并保留原 token。
5. 无参长选项带值按规范名拒绝（`--verbose=1` 报 `--verbose`）。
6. missing operand、invalid option、unrecognized option 补 Try 页脚。
7. 新增 `-v`/`--verbose` 功能：每次尝试删除前输出 `rmdir: removing directory, 'ARG'`，`-p` 上溯每级按当前参数拼写打印。
8. 保持 `.`/`..` 拒绝与 `--ignore-fail-on-non-empty`，`-v` 与它们组合行为对齐 GNU。

### arch / logname / groups（4 项）
1. `ARCH_HELP` 替换为 GNU 完整 416 字节（MD5 `fc8f4283ef1a1c3503d5d06084944852`）。
2. `LOGNAME_HELP` 替换为 GNU 完整 430 字节（MD5 `9d84e1144d211d5ea576f0083dcd9551`）。
3. `GROUPS_HELP` 替换为 GNU 完整 561 字节（MD5 `0968ae54710ce4ac86b53edacca225c8`）。
4. 共享 `long_opt` 修复：允许空前缀参与匹配，`--=`/`--=x` 输出原 token 歧义及 `'--help' '--version'`；带值按规范名拒绝，未知/非法短选项补 Try 页脚。

### sync（4 项）
1. `SYNC_HELP` 替换为 GNU 完整 667 字节（MD5 `a77a1aec0a874e39daef36f2f14a8678`）。
2. 删除旧 `long_name`，改为 data/file-system/help/version 四表解析，支持唯一前缀且精确优先。
3. `--=`/`--=x` 输出原 token 与 4 项完整候选歧义；`--v`/`--ver` 正确落到 version（sync 无 verbose）。
4. 无参长选项带值按规范名拒绝，缺参短选项/未知选项补 Try 页脚；保留 `-d/-f` 原有语义。

## 按开发手册新增功能：uptime

- 新增 `apps/src/shell/uptime.rs`（339 行、MD5 `d89129a227838d6ec38f6e6c8302f4eb`，无堆静态实现），并在 `mod.rs`、`cmds.rs` 注册、`help.rs` 增加主题；自动接入 `which`/`type`/管道/重定向/命令替换/短路。
- 数据来源：`sinfo::stats(shell.sys_port)` 的 `Stats.uptime`（10 ms tick，除以 100 得秒），端口为 0 时尝试 `ipc::lookup(sinfo::PORT_NAME)`，服务不可达时安全回落 0。
- 选项：`-p/--pretty`、`-h/--help`、`-s/--since`、`-V/--version`，长选项表 `pretty/help/since/version` 支持唯一前缀（`--p`/`--pre`/`--he`/`--ver`）且精确优先。
- 诊断对齐 procps-ng 3.3.17：`--=`/`--=x` 歧义列 4 个候选，`--help=1` 按规范名拒绝，未知长选项/非法短选项/额外操作数均报错后打印完整帮助，rc1；短选项簇 `-ph` 顺序处理（`h` 立即输出帮助 rc0）。
- 输出：
  - 默认：`HH:MM:SS up <时长>,  1 user,  load average: 0.00, 0.00, 0.00`，时长按 `N day(s), H:MM`、`H:MM`、`M min` 分档。
  - `-p`：`up N day(s), N hour(s), N minute(s)`，单复数正确，0 秒为 `up 0 minutes`。
  - `-s`：以本地时间减 uptime 秒数输出 `YYYY-MM-DD HH:MM:SS`（内建民用日历换算，含闰年/负天数处理）。
  - `--help` 与 procps 逐字节一致 241 字节（MD5 `41f7a8dc163f31c56ce943e6e4512036`）；`--version` 为 `uptime (Novus OS nsh) 1.0`。

### uptime 边界
- Novus 调度器不统计 load average，三项负载固定 `0.00` 并占位。
- nsh 只有一个交互会话，用户数固定显示 `1 user`（单数），而非读取 utmp。
- `Stats.uptime` 精度为 10 ms；sinfo 不可用时默认显示 `up 0 min`，`-s` 退化为当前本地时间。
- 未实现 `-V` 之外的扩展选项/字段，与 procps-ng 的 241 字节帮助保持一致。

## 测试与差分

- 重建探针 `rebuild_probe.sh` exit=0。
- GNU 差分矩阵：8 命令共 91 个选项/诊断用例，89 项与主机 GNU 8.32/procps-ng 3.17 逐字节一致；另 2 项为已知环境差异（`mkdir --context=1` 主机在非 SELinux 内核额外打印忽略警告，nsh 按兼容无操作静默；`uptime -ph` 对比管线截断行数）。
- 额外行为探针：`env -C` 同命令内建目录后 `pwd` 切换并恢复、`rmdir -pv` 相对路径上溯输出、`mkdir -pv` 逐级 created、`uptime` 默认/`-p`/`-s` 与固定本地时间 `2026-12-21 21:30:05` 一致。
- `scripts/shell-exec-selftest.rs` 新增 `n678.*` 断言 93 条（env 25、mkdir 16、rmdir 15、groups 6、logname 3、arch 2、sync 5、uptime 21，合计 checks 13409→13502，0 failures）；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- release 构建 exit=0，`grep -c '^warning:'`=6（既有 5 条 lib warning + 汇总）；`check-host` exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/uptime.rs` | 339 | `d89129a227838d6ec38f6e6c8302f4eb` |
| `apps/src/shell/ident.rs` | 258 | `3a7a4ea03eb18aa17629d51068137741` |
| `apps/src/shell/sync.rs` | 280 | `fe75515b1cc73588313d4692e0670fae` |
| `apps/src/shell/cmds.rs` | 15853 | `84cf5b9e91d3725487c37d7a6536fa90` |
| `apps/src/shell/mod.rs` | 2021 | `97561215be3c7f0e48e80c7be6bcbc68` |
| `apps/src/shell/help.rs` | 82 | `f523739446cb56e80364fceacc4a2107` |
| `scripts/shell-exec-selftest.rs` | 24146 | `dbca25e00c038adfd29fb42a2bdb7e5d` |
