# 第 680 批：rm/cp/mv/ln GNU 帮助与诊断对齐及 umask 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 为 `rm`、`cp`、`mv`、`ln` 四个核心文件命令补齐 GNU coreutils 8.32 完整 `--help`/`--version`、表驱动长选项解析（唯一前缀、空长前缀歧义、隐藏别名）、`Try '... --help'` 页脚、missing operand/源缺失/目录/空路径诊断与若干操作数语义，共 35 项真实缺陷。
2. 按 `templates/shell-command/README.md` 开发手册新增 `umask` 内建（`apps/src/shell/umask.rs`）。

## 修复缺陷

### rm（9 项）
1. 新增 `--help`，完整 GNU coreutils 8.32 2075 字节（MD5 `588c481353954a3bb190b99c53b3c288`），此前被 unrecognized 拒绝。
2. 新增 `--version` 输出 `rm (Novus OS nsh) 1.0`。
3. 11 项长选项表（force/interactive/one-file-system/no-preserve-root/preserve-root/隐藏 `---presume-input-tty`/recursive/dir/verbose/help/version）驱动，支持唯一前缀且精确优先。
4. `--=`/`--=x` 报 ambiguous，按 GNU 顺序列出全部 11 项（含 `'---presume-input-tty'`）并保留原 token 与 Try 页脚。
5. unrecognized/invalid option 诊断补 `Try 'rm --help' for more information.` 页脚，rc=1。
6. missing operand 补 Try 页脚；`rm -f` 无操作数仍静默 rc=0。
7. 运行时诊断对齐 GNU：`cannot remove 'x': No such file or directory`、`cannot remove 'd': Is a directory`、`Directory not empty`、`Operation not permitted`；递归 `/` 补 `use --no-preserve-root to override this failsafe` 第二行，`refusing to remove '.' or '..'` 加引号。
8. `-i`/`-I`/`--interactive` 与 `--no-preserve-root` 不再静默删除或误报 invalid，改为显式 `rm: option '...' is not supported in nsh` rc=1。
9. `--one-file-system`、`--preserve-root[=all]` 与隐藏 `---presume-input-tty` 作为兼容开关接受（NovusFS 单文件系统、无交互 tty 探测），不再报 unrecognized。

### cp（9 项）
1. 新增 `--help`，完整 GNU coreutils 8.32 4887 字节（MD5 `c5f1fd0bb35202a7d119aa5f9a2cc801`）。
2. 新增 `--version` 输出 `cp (Novus OS nsh) 1.0`。
3. 29 项长选项表（含隐藏 `--path` 别名）驱动，支持唯一前缀（如 `--rec`/`--no-cl`）且精确优先。
4. `--=`/`--=x` 报 ambiguous，按 GNU 顺序列出全部 29 个候选并保留原 token 与 Try 页脚。
5. `cp` 与 `cp one` 的 missing file/destination operand 补 Try 页脚；`--ver` 正确报 `'--verbose' '--version'` 歧义。
6. 源不存在由 `cannot open for read: <解析后的绝对路径>` 改为 GNU 一致的 `cp: cannot stat 'src': No such file or directory`，空源报 `cannot stat ''`。
7. `cp dir dest` 未带递归时改为 `cp: -r not specified; omitting directory 'dir'`（此前进入 copy_file 报打开失败并泄漏绝对路径）。
8. 空目标报 `cp: cannot create regular file '': No such file or directory`；`-a`/`--archive` 支持为递归复制；`--target-directory`/`-t` 行为保持并补全校验。
9. 未实现的元数据/交互/备份/链接选项（`-p`、`-i`、`-s`、`-l`、`-u`、`-b`、`-S`、`-T`、`--preserve` 等）显式报 `option '...' is not supported in nsh`，不静默忽略或误当操作数。

### mv（8 项）
1. 新增 `--help`，完整 GNU coreutils 8.32 2181 字节（MD5 `d6ccb9493f2f5e375dd7465fe392cc5a`）。
2. 新增 `--version` 输出 `mv (Novus OS nsh) 1.0`。
3. 13 项长选项表驱动，支持唯一前缀（`--no-cl`/`--target-dir` 等）且精确优先。
4. `--=`/`--=x` 报 ambiguous，按 GNU 顺序列出全部 13 项候选并保留原 token 与 Try 页脚。
5. missing file/destination operand 补 Try 页脚；`--ver` 正确报 verbose/version 歧义。
6. 空源报 `mv: cannot stat '': No such file or directory`；空目标报 `mv: cannot move 'src' to '': No such file or directory` 且保留源文件。
7. `--context`/`--strip-trailing-slashes` 与 `-Z` 作为兼容无操作开关接受。
8. `-i`/`--interactive`/`-T`/`--no-target-directory`/`-b`/`-S`/`-u` 显式报 not supported，不误报 invalid 或静默覆盖。

### ln（9 项）
1. 新增 `--help`，完整 GNU coreutils 8.32 2945 字节（MD5 `fd43ff7cb6cd504b1c58eb8a190ebc40`）。
2. 新增 `--version` 输出 `ln (Novus OS nsh) 1.0`。
3. 15 项长选项表驱动，支持唯一前缀且精确优先；`--ver` 正确报 `'--verbose' '--version'` 歧义。
4. `--=`/`--=x` 报 ambiguous，按 GNU 顺序列出全部 15 项候选、保留原 token 与 Try 页脚。
5. 无操作数由旧 `usage: ln <file> <new-name> (NovusFS hard link)` rc=2 改为 `ln: missing file operand` + Try 页脚 rc=1；空源报 `failed to access '': No such file or directory`。
6. unrecognized option 补 Try 页脚；无效短选项与 `-T` 缺目标、`-T` extra operand 均给出 GNU 风格诊断。
7. 支持多 `TARGET... DIRECTORY` 形式：把每个源按 leaf 名链接进目标目录，非目录目标报 `ln: target 'c': No such file or directory`。
8. 新增 `-t/--target-directory`（支持 `=`/分离参数、缺参诊断）与 `-T/--no-target-directory`（目标按普通文件处理、互斥检查），目标目录/已有文件/同文件/force 语义与 GNU 对齐。
9. NovusFS 无符号链接：`-s`/`--symbolic`、`-r`/`--relative` 与交互/备份选项显式报 not supported rc=1；`-n`、`-d`、`-F`、`-L`、`-P` 作为兼容无操作接受。

## 按开发手册新增功能：umask

新增 `apps/src/shell/umask.rs`（独立模块，在 `mod.rs` 新增 `pub umask: u16` 并默认 `0o022`，在 `cmds.rs`/`help.rs` 注册）：

- 无入参输出四位八进制掩码（默认 `0022`）；`-S` 输出 `u=rwx,g=rx,o=rx`；`-p` 输出可复用赋值 `umask 0022`。
- 支持 1–4 位八进制设置（`umask 077`→`0077`、`umask 7777`→`7777`，非法如 `999` 报 `octal number out of range` rc1）。
- 支持符号模式：`[ugoa]*[+=-][rwxX]*` 以逗号分隔多子句，按“允许权限 = ~mask”语义修改后再取反（`u=rwx,g=,o=`、`go-rwx`、`u-w`、`u+r` 等结果与 bash 一致）。
- 选项支持 `-S`、`-p`、`--`、`--help`（633 字节）、`--version`；非法选项/参数过多按 `umask: usage: umask [-p] [-S] [mode]` rc2 诊断。
- 边界：NovusFS 采用扁平权限模型，掩码作为 shell 状态供脚本查询/保存，不由 VFS 强制执行；该限制写入帮助文本。

## 测试与差分

- release 构建 exit=0，5 条既有 lib warning（dot/ifs_len/in_word/item_len/on；`grep -c '^warning:'` 含汇总行=6）；`rebuild_probe.sh` exit=0。
- GNU 差分：`rm`/`cp`/`mv`/`ln` 的 `--help` 输出与主机 coreutils 8.32 规范化文本逐字节一致（长度 2075/4887/2181/2945，MD5 全匹配）；`--=x`、`--ver`、`-Q`、无操作数共 16 个用例与主机 GNU 输出逐字节一致（仅去除 `/usr/bin/` 调用路径）。
- 行为探针覆盖：rm missing/is-dir/empty/nonempty/verbose/递归前缀/交互拒绝；cp 源缺失/目录未 -r/空路径/`-a`/`-t`；mv 空路径/`--no-cl`/交互拒绝；ln 单/多操作数与 `-t`/`-T`/非目录目标/符号链接拒绝；umask 全套输出与错误诊断。
- `scripts/shell-exec-selftest.rs` 新增 `n680.*` 断言 84 条（rm 18、cp 16、mv 13、ln 16、umask 21），并更新 6 条 `emptypath.*` 断言以匹配 GNU 空路径诊断；checks 13583→13667，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/umask.rs` | 233 | `e18edbe4e4298ad31b9b114592893787` |
| `apps/src/shell/cmds.rs` | 16447 | `cc5c49a558cb8ca176974d49166d4fe7` |
| `apps/src/shell/mod.rs` | 2026 | `957a4f9444830c6a6000f2febcdd626b` |
| `apps/src/shell/help.rs` | 84 | `034f4240f6953b38365898f4bd6ae367` |
| `scripts/shell-exec-selftest.rs` | 24435 | `abe6fcfd5e0fe4c7be8906bfcdde6bee` |
