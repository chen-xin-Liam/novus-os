# 第 603 批：为 cat 实现 GNU 行号、显示控制字符与空行压缩选项

日期：2026-12-24

## 动机

对 shell 常用命令做一轮 GNU 8.32 差分探测（145 组：cat/head/tail/wc/cut/tr/seq/
uniq/paste/comm/fold/rev/truncate/ln/rm/ls/test 等）时发现：`cat -n / -b / -s /
-E / -T / -v / -A / -e / -t` 全部被当作文件名，返回
`cat: -n: no such file` 后仍然输出内容、rc=1。行号与不可见字符显示是脚本、
配置文件和日志排障最常用的 cat 功能，nsh 的选项解析此前完全缺失；同时
`cat -`、选项与操作数混合、`--`、跨文件连续编号等也没有实现。

## 修改

`apps/src/shell/cmds.rs`（9961 行，MD5 `0733790088a0593c0f71e052d15c671b`）：

- 重写 `cmd_cat` 的参数解析与输出管线：
  - 短选项 `-A`（=-vET）、`-b`、`-e`（=-vE）、`-E`、`-n`、`-s`、`-t`（=-vT）、
    `-T`、`-u`（忽略）、`-v`；支持选项簇（`-nT`、`-bE`、`-ns` 等）、
    操作数后继续识别选项、`--` 结束选项、`-` 操作数读取 stdin。
  - GNU 长选项及唯一前缀：`--show-all`、`--number-nonblank`、`--show-ends`、
    `--number`、`--squeeze-blank`、`--show-tabs`、`--show-nonprinting`、
    `--help`、`--version`；歧义前缀按 GNU 候选顺序输出
    `cat: option '--nu' is ambiguous; possibilities: ...` rc1；未知选项、
    带 `=值` 报 `unrecognized option` / `doesn't allow an argument` + 提示 rc1。
  - `-b` 无论出现在 `-n` 之前还是之后都覆盖 `-n`（GNU 语义）；`-n` 给每个
    输出行（含空行）加 `%6d\t` 前缀并连续编号，`-b` 只给非空行编号且不递增
    空行计数；`-s` 把连续空行压成一行且被压缩的空行不占编号；`-E` 在换行前
    输出 `$`（未以换行结尾的末行不加）；`-T` 内容中的 TAB 显示为 `^I`
    （行号前缀的 TAB 保持原样）；`-v` 按 GNU `^X`/`M-...` 规则显示
    控制字符与 `0x80-0xff` 高位字节；`-A`/`-e`/`-t` 组合正确。
  - 编号、空行压缩和"行首/末行未换行"状态跨操作数连续（`cat -n a b`
    不重置行号，`cat -s a b` 跨文件压缩连续空行）；前一文件无换行结尾时后一
    文件内容续在同一行。
  - 使用 1 KiB 栈上输出缓冲 `CatBuf` 批量写入 Sink，避免处理大文件时逐字节
    调用 Sink；保留原有目录/缺失/读错误诊断与 rc 约定；文件读取仍走 4 KiB
    流式分块，不整文件载入。

`scripts/shell-exec-selftest.rs`（12049 行，MD5 `87322fe4bb2b0c2245c4bc1e364b536c`）：
6804 → 6845 checks（+41）。新增 `test_shell_posix_603_cat`：`-n/--number`、
`--nu` 歧义、`-b`/`-b -n`/`-n -b`/`--number-nonblank`、`-s`/`--squeeze-blank`、
`-ns`、`-bs`、`-E`/`--show-ends`、`-T`、`-A`/`--show-all`、`-v`/
`--show-nonprinting`（含 0x01/0x08/0x0b/0x0d/0x1f/0x7f/0x80/0x9f/0xa0/0xff 全量
映射）、`-e`、`-t`、`-A` 控制字符、`-nT` 前缀 TAB 不转义、`-u`、仅选项读
stdin、`-` 位于操作数中间、跨文件拼接与缺失文件后编号继续、`/` 目录诊断、
`-- --number`、非法短/长选项、带值长选项、`--help`/`--h`、
`--version`。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-603.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check603_cat.py`：258 组（23 种短选项/组合 × 9 种文件组合、
  5 种选项下 stdin `-` 单用/混用/重定向、8 个长选项、前缀/歧义/非法/`--`/
  缺失/目录/空路径）**252 组逐字节一致**，**258/258 退出码一致**；6 组差异
  全部是 nsh 既有小写/简体错误文案（`cat: missing: no such file` 对比 GNU
  `No such file or directory`、`is a directory` 对比 `Is a directory`、
  空路径引号），变换输出无任何差异。
- 全套宿主机验证：`shell-exec-selftest.sh` **6845 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-603.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-603.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- 错误文案沿用 nsh 既有 `no such file` / `is a directory`（与 GNU 仅大小写和
  措辞不同，退出码一致），未在本批统一以免影响既有用例。
- `cat` 没有 `--output`、`-v` 之外的编码感知（按字节处理，与 `LC_ALL=C`
  GNU 一致；UTF-8 模式 GNU `cat -v` 仍逐字节 `M-...`）。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
