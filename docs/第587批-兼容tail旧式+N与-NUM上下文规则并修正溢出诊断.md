# 第 587 批：兼容 tail 旧式 `+N` 与 `-NUM` 上下文规则并修正溢出诊断

日期：2026-12-24

## 动机

GNU coreutils 的 `tail` 保留了两条 POSIX 早期语法的兼容行为：

1. 旧式 `tail +N [FILE]`（如 `tail +2 f`、`tail +2`、`tail +2 -- f`）等价于
   `tail -n +N`，但它只在命令行没有其他选项、最多一个操作数时生效；带选项、
   多文件等形态下 `+N` 必须当作普通文件名。nsh 之前把 `tail +2 f` 当作文件
   `+2` 打开失败。
2. 旧式 `tail -NUM` 仅允许作为唯一选项并最多带一个操作数使用；一旦还出现
   其他正确选项（如 `-q`、`-n 3`）、多个操作数或排在操作数之后，GNU 会直接
   报 `tail: option used in invalid context -- <首位数字>` 并 rc=1。nsh 之前
   在多文件/带选项场景仍照常处理，既输出内容又返回 0。

另外，计数溢出的诊断文案中 GNU 只剥掉前导 `-`、保留 `+`（如
`tail -c +99999999999999999999 f`），nsh 之前把 `+` 也剥掉了。

## 修改

`apps/src/shell/cmds.rs`（9679 行，MD5 `2cea1c2098baf74bcc0ad42c834eb8e1`）：

- `tail_legacy_plus`：识别 argv[1] 为 `+` 加纯数字（含裸 `+`）；校验其后
  仅允许可选 `--`（必须紧跟 argv[1]）后最多一个操作数且没有其他选项。
  校验通过才把模式设为 `LinesFrom(N)`（裸 `+` 为 `Lines(0)`），否则返回
  `None` 走普通解析，`+N` 被当作文件名；64 位溢出输出 GNU 文案
  `tail: invalid number: '+...': Numerical result out of range` 并 rc=1；
  `18446744073709551615` 仍合法。
- `tail_obsolete_context`：扫描旧式 `-NUM` 选项，`-n`/`-c` 及其长选项
  会消费下一个参数（避免把 `tail -n -2 f` 中的 `-2` 误判为旧式选项）；
  只要 `-NUM` 不是 argv[1] 唯一选项、带其他选项、超过一个操作数或排在
  操作数后，就输出 `tail: option used in invalid context -- <首位数字>`；
  上下文错误优先于数字解析（`tail -999... -q f` 报 `-- 9`）。
- 旧式 `-NUM` 合法但数字溢出时输出 GNU 文案
  `tail: invalid number: '-...': Numerical result out of range`。
- `ht_set_count` 溢出分支：只剥前导 `-`，保留 `+`，使
  `head -n +...`、`tail -n +...`、`tail -c +...` 的诊断与 GNU 一致。

`scripts/shell-exec-selftest.rs`（11365 行，MD5 `797f71d68c34cffe135695ad36d9f83f`）：
6404 → 6422 checks（+18）：旧式 `+N` 针对文件/标准输入/`--`/裸 `+`/64 位
边界/溢出/非法上下文，旧式 `-NUM` 其它选项/多文件/操作数之后/首位数字/
`-n -2` 不误判/溢出，以及 `+` 号保留的溢出诊断。

## 验证

- 差分：`/tmp/check587_tail.py` 26 组针对 `+N` 的用例，除缺失文件诊断
  文案差异外功能输出与 GNU coreutils 8.32 一致；`/tmp/check587_tail2.py`
  18 组 `-NUM`/计数溢出用例，除 `tail -2 -- -q` 的缺失文件文案外全部
  逐字节一致（含退出码与 rc 回显）。附带扫描 uniq 320 组 0 差异；
  comm+nl 520 组仅余 nl 非法选项/缺失 `Try 'nl --help'` 的既有诊断差异。
- `BUILD_RC=0`（`cargo build --release --target x86_64-unknown-none --bin nsh`，
  仅既有 5 条 warning）。
- `shell-exec-selftest.sh`：6422 checks，0 failures。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `make check-host`：180 PASS / 0 FAIL。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。

## 边界

- `head`/`tail` 缺失文件诊断仍为 `tail: NAME: no such file`，与 GNU
  `cannot open 'NAME' for reading: No such file or directory` 文案不同（本次
  只修正功能判定与上下文/溢出文案）。
- `head/tail -f/-F/--retry/--pid`、`sed --debug`、`xargs -P >1` 仍未实现。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows
  junction/QEMU 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
