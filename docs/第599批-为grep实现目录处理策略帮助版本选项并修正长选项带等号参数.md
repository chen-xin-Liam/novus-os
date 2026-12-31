# 第 599 批：为 grep 实现目录处理策略、`-y/--no-ignore-case`、帮助/版本选项，并修正无参数长选项带 `=` 被误接受

日期：2026-12-24

## 动机

1. nsh 的 grep 遇到显式目录参数（未加 `-r`）时报 `cannot open file`，而 GNU
   默认按「读目录」处理并报 `Is a directory`（rc2），还支持
   `-d/--directories=read|recurse|skip` 与 `-D/--devices=read|skip`，以及
   `-d skip` 与 `-r` 按出现顺序互相覆盖。
2. GNU grep 还支持 `-y`（`-i` 的旧别名）、`--no-ignore-case`（覆盖之前的
   `-i`）、无副作用的 `--line-buffered`、`--help`/`-V/--version`。
3. 扫描参数解析时发现：nsh 的无参数长选项会静默接受 `--count=1`、
   `--recursive=1` 这类 GNU 明确拒绝的写法；`--help --bogus` 等也应在完整
   解析选项后再决定是否输出帮助/版本，非法选项仍然报错 rc2，版本优先于帮助。

## 修改

`apps/src/shell/search.rs`（2457 行，MD5 `98ca9029aa63a456a2e0955c4ad951ae`）：

- `GrepFlags` 新增 `directories: u8`（0 read/1 skip/2 recurse，默认 read）；
  `-r/-R` 设为 recurse，`-d/--directories` 设对应值并在解析完成后统一导出
  `flags.recursive = directories == 2`，使 `-d skip -r`、`-r -d skip`、
  `-d read --directories=recurse` 都按最后出现的选项生效；`-d recurse` 无文件
  参数时同样隐式搜索 `.`。
- 目录处理：`-d skip` 静默跳过目录（不计错误，无匹配时 rc1）；`-d recurse` 走
  递归遍历并尊重 `--exclude-dir`；默认/`-d read` / `-D read` 报
  `grep: 路径: Is a directory` 并置错误 rc2，且按 GNU 实测行为仍对「零选中行」
  输出 `-L` 文件名或 `-c` 计数 `0`（含 `-H` 标签、`-Z` NUL、颜色、`-L -c` 时
  `-L` 优先、`-q/-s` 抑制）。
- `-D/--devices=read|skip` 校验参数（非法报 `grep: unknown devices method` rc2），
  缺失参数报诊断+usage rc2；`-y` 等价 `-i`；`--no-ignore-case` 清除忽略大小写
  状态，与 `-i/-y` 的顺序覆盖一致。
- `--line-buffered` 接受为无操作；新增 `GREP_HELP` 帮助文本与 `--help`、
  `-V/--version`（版本输出 `grep (Novus OS nsh) 1.0`），在选项解析完成后、
  模式/文件校验之前统一处理，因此 `--help`/`-V` 无模式也 rc0，
  `--help --version` 版本优先，`--version --bogus` 仍报非法选项 rc2。
- 所有长选项统一校验 `=`：仅允许带参数的选项（`regexp/file/max-count/
  after-context/before-context/context/group-separator/exclude-from/label/
  include/exclude/exclude-dir/binary-files/directories/devices/color/colour`），
  其余无参数长选项带 `=` 时输出
  `grep: option '--NAME' doesn't allow an argument` + usage，rc2。
- `-d` 非法值按 GNU 输出三行 Valid arguments（read/recurse/skip）并返回 rc1
  （与 GNU 3.7 实测退出码一致），缺失参数诊断与 usage 文案沿用 nsh 既有格式。

`scripts/shell-exec-selftest.rs`（11889 行，MD5 `7ecf26da42d8990fbc1931dc4756c4d8`）：
6673 → 6732 checks（+59）：默认目录 Is a directory 与 rc、`-d skip` 输出与 rc、
`-d read -s`、`-d skip` 文件混查、长选项/空格/短选项粘连、`-d recurse` 与
`--directories=recurse`、`-d skip -d recurse`、`-d skip -r`、`-r -d skip`、
`-d recurse` 无参数、目录 `-d read` 的 `-L`/`-c`/`-H -c`/`-Z -L`/`-L -c`、
非法目录参数两向与 rc、缺失参数两向；`-D skip/read/空格/粘连`、非法设备参数与
缺失参数 rc；`-y`、`-i --no-ignore-case` 两向及与 `-y` 组合；`--line-buffered`；
`--help` 首两行与 rc、`-V`/`--version`/`--help --version`/`--version --bogus`；
`--help=1`、`--count=1`、`--line-buffered=1`、`--recursive=1` 拒绝等号参数。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-599.log`）。
- 新增差分 `/tmp/check599_grep_dir_misc.py`：158 组（58 组定向 + 100 组随机
  `-d skip/read/recurse/-r/--directories/ -y/-i/--no-ignore-case/--line-buffered/
  -n/-c/-l/-L/-H/-s/-q` × 目录/文件/缺失路径组合）：**116 组逐字节一致**，
  42 组差异全部属于已知类别（递归遍历顺序按 nsh 目录顺序、缺失文件诊断文案、
  usage/help/version 文案），**158/158 退出码一致**，无功能语义差异。
- 回归差分：`check597_grep_initial_tab.py` 151/151；`check598_grep_binary.py`
  196/198（余 2 组为已知缺参数 usage 文案）；`fuzz585_cut.py` 400/0；
  `fuzz586_misc.py` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6732 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-599.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-599.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- `--help` 为 nsh 自有帮助文本（不逐字复制 GNU 版权/作者段落），选项说明与
  GNU 一致；usage 提示仍用 nsh 既有小写格式。
- `-D/--devices` 仅做参数校验与兼容接受，不改变当前 VFS 对设备/FIFO 的处理。
- 递归遍历顺序仍按 nsh 目录顺序；缺失文件诊断仍为 `cannot open file`。
- 既有边界保持：二进制检测按 4 KiB 读块、模式文件 4096 字节/8 模式、
  include/exclude 合计 32 条规则、exclude-dir 8 条、分组分隔符 256 字节、
  exclude-from 4096 字节、行缓冲 64 KiB、`-o` 带上下文忽略上下文。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
