# 第 602 批：为 grep 补齐 `--fixed-regexp` 旧别名、obsolete `-u` 警告与 GNU 缺失文件诊断

日期：2026-12-24

## 动机

逐项对比 GNU grep 8.32 选项表后，发现三处仍未对齐：

1. GNU 仍接受 sed 时代的旧别名 `--fixed-regexp`（等价 `-F`），且
   `--fixed`、`--fix` 等在 `fixed-regexp/fixed-strings` 两个同义项之间
   **不报歧义**；但 `--fi`/`--f` 与 `file/files-*` 冲突时，GNU 的候选表
   只列 `--fixed-regexp` 而不重复列同义别名 `--fixed-strings`。
2. GNU 接受过时的 `-u`/`--unix-byte-offsets`（每出现一次向 stderr 打印
   `grep: warning: --unix-byte-offsets (-u) is obsolete`，然后正常运行）。
3. GNU 对缺失文件统一报 `grep: FILE: No such file or directory`（`-f` 模式
   文件、`--exclude-from`、普通文件操作数以及 `-L` 都一致）；nsh 之前报
   `cannot open file`，这是此前多批差分脚本残留差异的主要来源之一。

## 修改

`apps/src/shell/search.rs`（2592 行，MD5 `a18684a3840574eea626f4b3dd1c52cf`）：

- `GREP_LONG_OPTS` 47→49 项，按 GNU 声明位置补入 `fixed-regexp`（`file`
  之前）与 `unix-byte-offsets`；`fixed-regexp | fixed-strings` 都设
  `pattern_mode = 2`。前缀同时候选二者时视为同义别名不报歧义，并规范到
  `fixed-regexp`；非空前缀的歧义候选输出跳过已被同义项 `fixed-regexp`
  列出的 `fixed-strings`（以及 `color`/`colour` 同理），与 GNU `--fi`/`--f`
  完全一致。
- 短选项 `-u` 与长选项 `--unix-byte-offsets` 每次出现输出过时警告：
  `grep: warning: --unix-byte-offsets (-u) is obsolete\n`，不影响匹配和
  退出码；带等号 `--unix-byte-offsets=1` 仍走无参选项校验报
  `doesn't allow an argument` rc2。
- 4 处缺失/打不开文件诊断（`-f`、`--exclude-from`、`grep_one_file`、
  路径解析失败）由 `: cannot open file` 改为 GNU 的
  `: No such file or directory`；`-s` 抑制、`-q` 命中后提前退出、`-L`
  保留文件循环等既有行为保持不变。

`scripts/shell-exec-selftest.rs`（11991 行，MD5 `8197015dedca0ece2148470d6cab3766`）：
6781 → 6804 checks（+23）。更新 3 处旧诊断断言；新增：`--fixed-regexp`
字面量不匹配/命中、`--fixed-r`、`--fixed-s`、`--fi` 歧义候选表与 rc2；
`-u`、`--unix-byte-offsets`、`--uni`、`-u --unix-byte-offsets` 双警告输出
与 rc0；缺失文件诊断 `grep602.missing` rc2、`-q` 先缺失后命中 rc0、`-q`
先命中后缺失 rc0 且不报错、`-s` 抑制后 rc2、`-L` 两缺失文件带
`grep: ` 前缀 rc2。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-602.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check602_grep_alias.py`：70 组（`--fixed-regexp/--fixed/
  --fixed-r/--fixed-s/-F` × 模式、`-u/--unix-byte-offsets/--uni/--unix`
  组合 × 命中/无命中/缺失/管道 stdin、`=1` 非法赋值、`--fi/--f` 歧义、
  缺失文件在 `-c/-L/-l/-s/-h/-H/-q/-f/--file/--exclude-from` 下）
  **64 组逐字节一致**；6 组差异全部只是 nsh 既有 usage 文案（rc 均 2）。
  缺失文件相关 13 组全部与 GNU 逐字节一致。
- 历史差分残留差异随诊断修正而减少：
  `check601_grep_abbrev_m0.py` 31→33/47（余 14 组为递归顺序、usage、
  `--=x` 候选表顺序/内容）；`check599_grep_dir_misc.py` 116→130/158；
  `check594_grep_boff_null_label.py` 155/156；`check598_grep_binary.py`
  196/198（余 usage 文案）；`check597_grep_initial_tab.py` 151/151；
  `check600_grep_binary_window.py` 25/26（余 1 组目录递归顺序）；
  `check592_grep_f.py` 60/60。
- 全套宿主机验证：`shell-exec-selftest.sh` **6804 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-602.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-602.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- `-P/--perl-regexp` 仍未支持：nsh 正则引擎不是 PCRE，不伪造该选项；
  `--=x` 候选表顺序沿用 nsh 既有顺序且仍缺 `--perl-regexp`。
- usage 仍为 nsh 既有小写格式；递归输出顺序仍按 nsh 目录顺序。
- 既有边界保持：二进制预扫描首 32 KiB（可 lseek 输入）、管道 4 KiB 分块、
  `-D` 仅校验兼容、`--help` 为 nsh 自有文本、模式文件 4096 字节/8 模式、
  include/exclude 32 条、exclude-dir 8 条、分组分隔符 256 字节、
  exclude-from 4096 字节、行缓冲 64 KiB、`-o` 带上下文忽略上下文。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
