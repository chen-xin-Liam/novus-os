# 第 605 批：修复 find 相对起始路径被改写成绝对路径的输出错误

日期：2026-12-24

## 动机

第 603 批差分探测发现：在 `/tmp/m603` 下执行 `find a`，GNU find 输出
`a`、`a/b`、`a/b/c`，而 nsh 输出 `/tmp/m603/a`、`/tmp/m603/a/b`、
`/tmp/m603/a/b/c`。原因是 `cmd_find` 先用 `shell.abs_path(start)` 求出
绝对路径后，把同一个绝对路径既当作 VFS 访问路径又当作输出路径传给
`find_dir`，用户输入的相对写法（`d`、`./d`、`d/`、`.`）在输出中全部丢失。
这会让脚本里 `find . -name '*.c'` 得到无法直接使用的绝对前缀，也与
POSIX/GNU 行为不符。绝对路径起始（`find /dir`）此前正常，所以既有
用例没有暴露该问题。

## 修改

`apps/src/shell/search.rs`（2602 行，MD5 `05d244e600311c43335746f0491e04c9`）：

- `find_dir` 新增 `disp` 参数，与实际访问用的 `path` 解耦：
  - `opts.emit(disp, ...)` 输出用户视角路径；
  - 递归时为每个子项同时构造绝对访问路径 `child` 与显示路径 `cdisp`；
    显示路径直接按父显示路径拼接，父路径以 `/` 结尾时不重复加 `/`
    （`d/` 的子项是 `d/a`，`d//` 的子项是 `d//a`，`.` 的子项是 `./d`），
    与 GNU find 保留操作数原始拼写一致；
  - 显示路径同样做 `PATH_MAX` 越界检查，超长时按显示路径报
    `find: path too long under ...` 并继续其余条目；
  - 目录项的过滤/模式匹配仍使用条目的基名 `name`，`-maxdepth`、
    `-type`、`-name`/`-iname`、`-model` 逻辑不变。
- `cmd_find`：目录起始传 `find_dir(path, start, name, ...)`；
  普通文件起始改为 `opts.emit(start, ...)`，输出保持用户输入的相对/
  绝对写法（`find d/a` → `d/a`，`find ./d/a` → `./d/a`）。
- 未改动 VFS 访问、退出码与错误诊断格式。

`scripts/shell-exec-selftest.rs`（12112 行，MD5 `c832ef9c225908c641479613686c2cc1`）：
6866 → 6883 checks（+17）。新增 `test_shell_posix_605_find`（在 `/f605`
下 `cd` 后执行，结果经 `sort` 消除遍历顺序差异）：`find d`、`find d/`、
`find ./d`、`find .`、`find d//`、相对文件 `find d/a` / `find ./d/a`、
`-maxdepth 0`（`d` 与 `d/`）、`./d -name '*.md'`、`d/ -type d`、
`./d -type f`、`d/sub -maxdepth 1`、`find -- d`，以及绝对起始
`find /f605/d` 回归保持不变。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-605.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check605_find.py`：28 组（相对/带斜杠/双斜杠/dot/dot-dot
  起始、相对与绝对文件起始、`-name/-iname/-type/-maxdepth/-print/--` 组合，
  逐行排序后比较）**28/28 逐字节一致、退出码全部一致**（修复前相对起始
  全部输出绝对路径）。
- 回归：`check604_ls.py` 32/33（余 1 组为默认多列输出设计差异）、
  `check603_cat.py` 252/258（余 6 组仅既有错误文案，rc 全同）。
- 全套宿主机验证：`shell-exec-selftest.sh` **6883 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-605.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-605.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- 起始路径不存在等错误诊断仍打印解析后的绝对路径（GNU 打印带引号的原始
  操作数），本批只修正正常输出路径，未改错误文案以免影响既有用例。
- 遍历顺序仍按 nsh 目录条目顺序（GNU 按文件系统目录顺序），本批不改变；
  单起始路径限制等既有 find 边界保持。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
