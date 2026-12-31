# 第 606 批：为 stat 实现格式化输出 `-c/--format` 与 `--printf`

日期：2026-12-24

## 动机

第 606 批命令差分探测（109 组，覆盖 touch/rm/mkdir/cp/mv/stat/cut/tr/seq/
printf/test/head/tail）发现：`stat -c '%s' f`、`stat -L f` 等直接报
`stat: cannot stat '-c'`（把选项当成文件名）并仍输出默认格式，退出码 1。
`-c/--format` 是 shell 脚本读取文件大小、名字、类型（`stat -c %s`,
`stat -c '%n %F'`）的标准手段；`--printf` 则用于不带尾换行、解释反斜杠转义
的格式输出。nsh 的 `cmd_stat` 此前完全不解析选项。

## 修改

`apps/src/shell/cmds.rs`（10286 行，MD5 `e15e70ac8e1a2c8563b005d4ec502232`）：

- 重写 `cmd_stat` 参数解析：支持 `-c FORMAT` / `-cFORMAT` / `--format=FORMAT`
  / `--format FORMAT`、`--printf=FORMAT` / `--printf FORMAT`（解释反斜杠转义
  且不自动追加尾换行）、`-L`/`--dereference`（NovusFS 无符号链接，作为兼容
  无操作）、`--`、选项与操作数混排、`--help`/`--version`。缺失参数、非法
  短/长选项给出 GNU 风格提示并 rc1；无操作数仍保持既有
  `stat: missing operand` rc1。
- 新增 `stat_emit_format` 格式引擎：
  - `%n` 操作数原始写法文件名、`%N` 单引号包裹的名字、`%s` 十进制字节大小、
    `%F` 类型字符串（`regular file` / `regular empty file` / `directory`）、
    `%%` 百分号；`-c` 模式对每个操作数无条件追加尾换行，`--printf` 不追加。
  - 支持 GNU 风格宽度/对齐/补零：`%5s` 右对齐空格、`%-5s` 左对齐、`%05s`
    数字补零（字符串指令 `%n`/`%N`/`%F` 忽略 0 标志只补空格，与 GNU
    `%010n` 实测一致），以及可忽略的 `.精度` 前缀。
  - `--printf` 解释 `\a \b \e \f \n \r \t \v \\ \"`、`\xHH`、最多 3 位八进制
    `\NNN`；`-c/--format` 按 GNU 不解释反斜杠。
  - 不在 NovusFS 元数据模型中的指令（权限位 `%A/%a/%f`、所有者 `%u/%g`、
    时间 `%x/%y/%z/%X/%Y/%Z`、块/链接 `%b/%B/%h/%i` 等）与 GNU 对未知指令
    的行为一致输出 `?`，不伪造权限/时间/所有者。
- 默认（无格式选项）输出与既有三行 `File/Size/Type` 完全不变。

`scripts/shell-exec-selftest.rs`（12164 行，MD5 `344bf3e4d1259997ad2527dd7af4054b`）：
6883 → 6920 checks（+37）。新增 `test_shell_posix_606_stat`：`%n`、`%s`、
`%F` 三种类型、多操作数组合、`--format=`、`-c%s`、`-L`/`-Lc%s`、`%N`、
`--printf` 无换行/`\n`/`\t`/`\x41\102`、宽度/左右对齐/补零、`%15F`、`%%`、
末尾裸 `%`、`-c` 不解转义、未知指令 `%q`、不可用元数据指令输出 `?`、
缺失文件 rc1 与混合操作数、`--`、`-c`/`--printf` 缺参、未知长短选项、
`--help`/`--version`。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-606.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check606_stat.py`：45 组中 29 组逐字节一致；16 组差异
  全部属于既知/设计边界：NovusFS 目录 `st_size=0` 对比 ext4 的 4096（5 组）、
  不可用元数据指令输出 `?`（2 组）、默认三行输出与 GNU 多字段布局不同（4 组）、
  缺失文件诊断措辞（4 组）、`--version` 文案（1 组）。所有已支持指令
  （`%n/%N/%s/%F/%%/宽度/对齐/补零/--printf 转义`）在文件与空文件上与 GNU
  逐字节一致，退出码一致。
- 回归：`check605_find.py` 28/28；`check604_ls.py` 32/33；`check603_cat.py`
  252/258（后两者的差异均为既有设计/文案）。
- 全套宿主机验证：`shell-exec-selftest.sh` **6920 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-606.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-606.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- NovusFS 只记录类型、大小等基础元数据，不记录权限位、属主/组、inode、块数
  与时间；对应格式指令输出 `?`（不伪造），默认输出仍为 nsh 精简三行。
- NovusFS 目录大小报告为 0（不模拟 ext4 的 4096），因此 `%s`/`%n|%s|%F`
  对目录的数值与 GNU 不同，但 `%F` 类型字符串一致。
- 错误文案沿用 nsh 既有 `stat: cannot stat 'x'`（GNU 为
  `cannot statx 'x': No such file or directory`），退出码一致。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
