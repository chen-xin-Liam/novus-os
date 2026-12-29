# 第 682 批：文件命令诊断与参数解析对齐及 pushd/popd/dirs 内建

- 日期：2026-12-30
- 分支：`fix/nightly-bugfixes`
- 上游：`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，开工 `HEAD..upstream/main=0`，收尾前复查仍为 0

## 本轮范围

1. 修复 `rm`/`cp`/`mv`/`ln` 的带值 `--help=X`/`--version=X` 拒绝、`mv` 同文件误覆盖、`mkdir`/`rmdir`/`touch`/`cat`/`head`/`tail`/`nl` 的 GNU 对齐诊断与参数校验。
2. 修复 `cp` 同文件消息显示被归一化后的目标路径问题。
3. 按 `templates/shell-command/README.md` 开发手册新增 `pushd`/`popd`/`dirs` 目录栈内建（`apps/src/shell/dirstack.rs`）。

## 修复缺陷（共 22 项，按可验证行为族计）

### rm / cp / mv / ln（5 项）
1. `rm --help=X`、`rm --version=X` 不再静默忽略参数，输出 `rm: option '--help' doesn't allow an argument` 与 `Try 'rm --help' for more information.`，rc1。
2. `cp --help=X`、`cp --version=X` 同上，输出规范 `cp` 程序名并 rc1。
3. `mv --help=X`、`mv --version=X` 同上，输出规范 `mv` 程序名并 rc1。
4. `ln --help=X`、`ln --version=X` 同上，输出规范 `ln` 程序名并 rc1。
5. `mv a ./a`（同文件）不再覆盖/截断源文件，规范绝对路径相等时输出 `mv: 'a' and './a' are the same file` rc1；`-n` 判断先于同文件检查，`mv -n a a` 仍 rc0 且保留原文件，与 GNU 一致。

### mkdir（5 项）
1. 非 `-p` 创建在已存在目录/文件上分别报 `mkdir: cannot create directory 'P': File exists`/`Not a directory` rc1，不再输出笼统失败。
2. `mkdir -p` 中间组件是普通文件时准确报中间路径 `Not a directory`，末目标为文件时报 `File exists`；相对操作数按用户拼写输出（`f` 而非 `/cwd/f`）。
3. `mkdir ''` 报 `mkdir: cannot create directory '': No such file or directory` rc1。
4. 新增 `-m`/`--mode=` 参数捕获与校验：接受 1-4 位八进制或逗号分隔符号子句（如 `+x`、`u=rwx,g=`），拒绝 `x`/`755x`/空/`u` 等，统一输出 `mkdir: invalid mode 'VAL'` rc1 且不创建目录。
5. `mkdir -m x` 缺操作数时保持 `mkdir: missing operand` 与 Try 页脚 rc1，不误报 invalid mode。

### rmdir（4 项）
1. 删除普通文件/非目录组件报 `rmdir: failed to remove 'ARG': Not a directory` rc1。
2. 路径缺失报 `No such file or directory`，空参数报 `rmdir: failed to remove '': No such file or directory` rc1。
3. `-p` 首组件失败用 `failed to remove 'ARG': REASON`，父目录失败用 `failed to remove directory 'ARG': REASON`，大小写与 GNU 一致。
4. 非空目录报 `Directory not empty`，权限/已存在分别映射为 `Permission denied`/`File exists`。

### touch / cat / head / tail / nl（6 项）
1. `touch` 已存在目录不再报错，按 GNU 返回 rc0（NovusFS 无 utime 语义，视作成功 no-op）。
2. `touch ''` 报 `touch: cannot touch '': No such file or directory` rc1，`touch -c ''` 仍 rc0；父目录缺失报错补齐 `: No such file or directory`。
3. `cat` 缺失文件报 `cat: PATH: No such file or directory`、目录报 `cat: PATH: Is a directory`、空路径报 `cat: '': No such file or directory` rc1。
4. `nl` 补齐缺失/目录/空路径诊断：`nl: PATH: No such file or directory`、`nl: PATH: Is a directory`、`nl: '': No such file or directory`。
5. `head` 缺失路径报 `head: cannot open 'PATH' for reading: No such file or directory`，目录报 `head: error reading 'PATH': Is a directory`（含 `-c` 路径），空路径先走 open 诊断不再落回 cwd 目录。
6. `tail` 与 `head` 同口径补齐 open/read 诊断与空路径处理。

### cp（1 项）
1. `cp a ./a` 同文件消息改显示原始源/目标拼写 `cp: 'a' and './a' are the same file` rc1，不再显示归一化目标路径。

## 按开发手册新增功能（1 项）

- `pushd [-n] [DIR | +N | -N]`、`popd [-n] [+N | -N]`、`dirs [-clpv] [+N | -N]`（`apps/src/shell/dirstack.rs`，`mod.rs` 增加 15 层目录栈与初始化，`cmds.rs` 注册，`help.rs` 追加主题）：
  - 逻辑 cwd 始终为目录栈第 0 项；支持 `pushd DIR` 打印切换后的完整栈并切换、`pushd` 无参交换当前目录与栈顶、`pushd -n DIR` 只压栈不切换。
  - 支持 `+N`/`-N` 旋转/索引、`popd` 移除栈顶并切回、`popd +N` 定点弹出、空栈报 `popd: directory stack empty` rc1、`pushd` 无其他目录报 `pushd: no other directory` rc1。
  - `dirs -c` 清空保存项、`-p` 逐行、`-v` 带 ` 0  ` 编号、`-l` 关闭 `~` 缩写；默认栈显示保留 `~` 首段省略；非法选项/越界索引带 usage 诊断 rc1/rc2，诊断文案与 GNU bash 对齐。
  - `which pushd/popd/dirs` 返回 builtin，`help pushd` 主题与 `--version`/`--help` 可用。

## 测试与差分

- `rebuild_probe.sh` exit=0；release 构建 exit=0，5 条既有 lib warning（`grep -c '^warning:'` 含汇总行=6）。
- GNU 差分：`rm/cp/mv/ln --help=X/--version=X`、`mv a a`/`mv a ./a`/`mv -n a a`、`cp a ./a`、`mkdir`/`mkdir -p` 相对/绝对诊断、`rmdir`/`rmdir -p`、`touch ''`/`touch -c ''`/目录、`cat/head/tail/nl` 缺失/目录/空路径与主机 coreutils 8.32 一致；`pushd/popd/dirs` 基本/无参/`-n`/`-p`/`-v`/`-l`/`+N`/`-N`/`-c`/`~` 与主机 bash 一致。
- `scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_682_dirstack_and_diag`/`n682.*` 断言 58 条（生成 64 checks），更新 16 条旧断言文案/顺序；checks 13751→13815，0 failures；`shell-scan` 196/0；`check_memcalls` 13/13；`check_proccalls` 46/46。
- check-host exit=0，`out/ci/host/report.json` ok=true 181/181 pass，日志 213 PASS/0 FAIL。
- 无 UI 改动，未做 QEMU 截图；Linux 环境无 Windows 构建脚本、EFI/ISO/GPG 验证条件。

## 改动文件

| 文件 | 行数 | MD5 |
|---|---:|---|
| `apps/src/shell/dirstack.rs` | 532 | `a3d62e87e447a3e335ee820aa8534628` |
| `apps/src/shell/cmds.rs` | 16705 | `78d76e87aec6e54c1cdde9d353143947` |
| `apps/src/shell/mod.rs` | 2044 | `b26a6b191da62754e2dbc3316353cf05` |
| `apps/src/shell/nl.rs` | 924 | `aebdbf76a5dd547659d8073453c0f1ed` |
| `apps/src/shell/help.rs` | 88 | `ce2bec5f94838529226fc9014e378fe7` |
| `scripts/shell-exec-selftest.rs` | 24722 | `ef3fa75cc8829a35774a509587f603e5` |
