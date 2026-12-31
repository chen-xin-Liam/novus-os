# 第 613 批：为 `ls` 增加 inode 显示，补齐 `find -exec` 与 `du`

日期：2026-12-24

## 动机

第 612 批之后继续按常用 POSIX 命令清单补齐终端能力：`ls` 缺少查看 inode 的
`-i`/`--inode`，`find` 只有筛选没有动作谓词 `-exec`（脚本里批量处理匹配结果
的常用写法），目录占用统计 `du` 则完全不存在。本轮一次补齐这三项，并保持
NovusFS 的真实边界（目录 `st_size=0`、无符号链接）。

## 修改

`apps/src/shell/cmds.rs`（12584 行，MD5 `1c40b22beebb4350d69a56a354e67955`，
+288/-13）：

1. **`ls -i` / `ls --inode`**
   - `LsOpts` 新增 `inode` 字段，解析短选项 `-i` 与长选项 `--inode`。
   - `ls_list` 预扫描目录求 inode 最大十进制宽度，按该宽度右对齐输出；
     单列/多列格式为 `ino name`（`-1` 每行 `ino name`），长格式 `-il` 为
     `ino mode size name`。
   - 新增 `ls_dec_digits`/`ls_put_ino`/`ls_lookup_ino`/`ls_visibility_ok`；
     显式操作数（如 `ls -i d/a`、`ls -id dir`）通过父目录 readdir 查 inode，
     未知节点输出 `?` 占位而不是崩溃。
2. **`du`**（新内建，注册到命令表）
   - 递归统计目录树大小，复用与 find/tree 相同的 `dir_entry_at` 单条目遍历，
     递归过程不长期持有目录描述符，不受 16 fd 上限影响；路径过长/不可读
     按 find 风格报错并返回 1。
   - 选项：`-a/--all`（列出文件）、`-s/--summarize`（每个操作数只输出总计）、
     `-c/--total`（末尾追加 `total`）、`-b/--bytes`（表观字节数）、
     `-h/--human-readable`、`-k`/`--block-size=1024`（1 KiB 块模式）。
   - 块模式按每个文件向上取整到 1 KiB 累加（与 `du` 按 inode 记账一致，
     0 字节文件计 0 块），目录总额等于其所有文件块数之和；`-b` 输出原始
     字节总和。输出格式为 `<size>\t<path>`；缺失操作数报
     `du: cannot access '...': No such file or directory` 并返回 1，非法选项
     返回 1。

`apps/src/shell/search.rs`（3044 行，MD5 `28447a1fdbfbc3f1c7b539ef2e193385`，
+266/-13）：

3. **`find -exec CMD ... \;` 与 `find -exec CMD ... +`**
   - `FindOpts` 新增 `print_explicit`/`print_early`/`exec_set`/`exec_plus`/
     `exec_argc`/`exec_argv`；解析 `-exec` 到 `;` 或 `+` 终止符，缺命令或
     缺终止符报 `find: missing argument to '-exec'` 并给出 usage 返回 2。
   - `\;` 对每个匹配项执行一次：将参数中的 `{}` 替换为匹配路径，含空格或
     引号的参数用单引号安全转义（`find_put_quoted`），通过
     `Shell::run_env_command` 在隔离子 Shell 中执行；任一命令退出非零时
     find 最终返回 1。
   - `+` 将匹配路径批量追加到 `{}` 位置，每批最多 8 项或 1 KiB，批量执行
     并在遍历结束时自动冲刷；`{}` 之外参数原样传递。
   - 指定 `-exec` 后抑制默认打印；显式 `-print`/`-print0` 仍然生效，并按
     命令行出现顺序与 `-exec` 交错执行（`-print -exec ...` 先打印路径再执行，
     `-exec ... -print` 先执行再打印）。
   - usage 行同步加入 `-exec CMD ... ;|+`，旧 `find -size` 错误诊断测试同步更新。

`scripts/shell-exec-selftest.rs`（12636 行，MD5 `0faed2c6fa6c2ecafb3e20157ac12298`，
+60/-1）：

- 新增 `test_shell_posix_613_ls_inode_find_exec`（29 项）：覆盖 `ls -i1`、
  `--inode`、`-il`、`-id`、显式文件 inode、inode 数量；`find -exec` 的
  `\;` 单次执行、`+` 批量执行（10 个文件分两批）、路径含空格时的引号安全、
  参数内 `{}` 替换（`P{}Q`）、默认打印抑制、`-print` 在 exec 前后顺序、
  执行失败 rc=1、`-maxdepth 0`、缺参报错；以及 `du` 的目录汇总、`-a`、
  `-s`、`-b`、`-h`、`-c`、单文件、长选项、非法选项与缺失路径。
- 同步更新第 612 批 `find612.bad` 的 usage 期望（加入 `-exec`）。

## 验证

- 上游同步：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 174`，
  上游 `main` 无新提交（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。
- nsh 构建：`BUILD_RC=0`（仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-613.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7146 → 7175 checks（+29），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-613.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch613.rc=0`，日志 `/home/user/.novus-tools/check-host-613.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `ls -i1 /tmp/i` → `11 a` / `12 b` / ` 7 d` / `13 longname`（按最大宽度对齐）；
    `ls -il` → `11 - 0 a` / ` 7 d 0 d`；`ls -id i i/a` → `6 i` / `11 i/a`。
  - `find /tmp/t -type f -exec echo F {} \;` 逐项输出；含空格路径
    `find . -name 'c d.txt' -exec test -f {} \;` → `rc=0`；`-exec ... +`
    批量输出 `X /tmp/m/1 ... /tmp/m/8` 与第二批 `X /tmp/m/9 /tmp/m/10`；
    `-print -exec` 顺序为路径后执行结果，`-exec -print` 相反。
  - `du d` → `1 d/sub` / `0 d/empty` / `3 d`；`du -b -a d` 输出 5/3/3 字节与
    总计 11；`du -h` → `1K`/`3K`；`du -q` → 非法选项 rc=1；
    `du /tmp/nope` → 缺失路径 rc=1。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `find -exec` 只支持单个起始路径（沿用 find 既有约束），命令在隔离子 Shell
  中执行，不能修改父 Shell 变量；`-execdir`/`-ok` 未实现。
- `find -exec ... +` 批量阈值固定为 8 项/1 KiB，只支持独立参数 `{}` 的批量
  替换，不支持 GNU 的 `{}` 必须是最后一个参数的严格校验。
- `du` 的 VFS 无块分配元数据，按每个文件向上取整到 1 KiB 估算块数，空目录
  计 0 块；与 ext4 按 4 KiB 块分配、目录本身也占块的真实值会有差异；
  不跟随符号链接（VFS 无符号链接）。
- `ls -i` 的 inode 来自 VFS 节点索引（节点号+1），不是磁盘原生 inode 号。
