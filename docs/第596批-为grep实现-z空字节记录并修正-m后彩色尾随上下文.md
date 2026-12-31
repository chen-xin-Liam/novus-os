# 第 596 批：为 grep 实现 `-z/--null-data` 空字节记录并修正 `-m` 后彩色尾随上下文

日期：2026-12-24

## 动机

1. 脚本常把 `find -print0`、`xargs -0` 与 grep 组合，需要 GNU 的
   `-z/--null-data`：输入记录以 NUL 分隔，输出匹配行也以 NUL 终止。
2. 差分测试 `-z -C1 -m1 --color=always` 时发现既有缺陷：`-m` 达到上限后
   打印的尾随上下文仍被高亮；而 GNU 在普通模式下不为其着色、`-v` 模式下
   仍会着色。顺带修正该交互行为。

## 修改

`apps/src/shell/search.rs`（2138 行，MD5 `ae8e31b51b746b59eb15b6ca437dc4fa`）：

- `GrepFlags` 新增 `null_data: bool`；解析短选项 `-z` 与长选项
  `--null-data`。
- `grep_bytes` 的记录分隔符改为 `if flags.null_data { 0 } else { b'\n' }`，
  行缓冲、跨 4 KiB 读块、`-b` 字节偏移累加（`len + 1`）与 EOF 无结尾记录
  逻辑自动沿用；记录内部可以包含换行等任意字节。
- 输出终止符统一按模式选择：`emit_span`（`-o`）、`emit_full_line`、
  `ctx_emit`（匹配行与上下文行）在 `-z` 下写 NUL，否则写换行；分组分隔行
  `--`/自定义分隔符仍以换行结束（与 GNU 一致），`-l/-L/-c` 输出仍以换行
  结束，`-Z` 文件名 NUL 与 `-z` 正交。
- `-m` 尾随上下文：`grep_line` 的 `stop_after_ctx` 分支在普通模式下传入空
  模式表抑制高亮，`-v` 模式仍传入 `pats` 保留对上下文中匹配片段的高亮，
  与 GNU 8.32 行为一致。

`scripts/shell-exec-selftest.rs`（11734 行，MD5 `93a5b3022d2fc3af54b3e1cd94d09556`）：
6596 → 6624 checks（+28）：`-z` 25 条（基础/长选项/`-n -H`/`-b` 偏移/上下文/
自定义与禁用分组分隔符/`-Z`/`-o`/彩色前缀/彩色上下文/`-c`/`-l`/`-L` 与 rc/
`-v`/记录内含换行/`-A1` 前缀/EOF 无结尾/标准输入/`-m1`/`-f` 模式文件/`-w`/
`-E`/`--label`）；`-m` 彩色尾随上下文 3 条（普通模式不匹配高亮、纯文本一致、
`-v` 模式仍高亮）。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-596.log`）。
- 新增差分 `/tmp/check596_grep_null_data.py`：170 组（50 组定向 + 120 组随机
  选项组合）中 168 组与 GNU 8.32 逐字节一致（含 NUL/换行/ANSI/退出码）；余 2
  组仅为缺失文件诊断文案差异（GNU `No such file or directory` vs nsh
  `cannot open file`，均 rc=2）。
- 额外 60 组彩色上下文矩阵（`-m0/-m1/-m2` × `-A1/-A2/-B1/-C1/-C2` × 普通/`-v`
  × 单/双文件）60/60 逐字节一致。
- 回归差分：`fuzz589_grep` 280/0；`check589_grep2` 56/57；`check590_grep_r`
  19/26；`check591_grepctx` 51/53；`fuzz591_ctx` 210/0、`fuzz591_ctx2` 500/0；
  `check592_grep_f` 57/60；`check593_grep_color_rules` 55/56；`fuzz593_color`
  139/140；`check594_grep_boff_null_label` 155/156；`check595_grep_gsep_exfrom`
  172/178；`fuzz585_cut` 400/0、`fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6624 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-596.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-596.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- `-z` 单条记录仍受 64 KiB 行缓冲上限；`-z` 不改变 `-f` 模式文件按换行拆分的
  行为；分组分隔行固定换行；缺失文件诊断文案与 GNU 不同（退出码一致）。
- `-m` 尾随上下文只在普通模式抑制高亮、`-v` 模式保持高亮，与 GNU 8.32 实测
  一致；`-o` 带上下文仍忽略上下文。
- 既有边界保持：模式文件 4096 字节/8 模式、include/exclude 合计 32 条规则、
  exclude-dir 8 条、分组分隔符 256 字节、`exclude-from` 4096 字节、默认
  GREP_COLORS 不支持环境变量、递归遍历按 nsh 目录顺序。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
