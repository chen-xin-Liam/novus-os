# 第 571 批：补齐 base32 并修复 fold 流边界与 base64 诊断

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`f75223ace58e06ff950ccb2b21cbea60b0b708f4`（第 570 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 132`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/base32.rs`：新建 561 行，MD5 `206c99bfcedcfe893635c4b4fd1d4d02`。GNU base32 兼容编解码命令。
- `apps/src/shell/fold.rs`：501 行，MD5 `8ebf4f34dc2168afc07cbec288d77094`。修复多文件未换行流串接、选项诊断/退出码与长选项/帮助/版本。
- `apps/src/shell/base64.rs`：557 行，MD5 `44f3ce9b5f6af445e1360db4bf99267f`。选项诊断、退出码与 `-w` 解析对齐 GNU。
- `apps/src/shell/mod.rs`：1853 行，MD5 `c3707fc73a156f1820568eed22244bb8`；注册 `mod base32;`。
- `apps/src/shell/cmds.rs`：9210 行，MD5 `3636ea3bbf6b8035c3616cc2023560e3`；注册 `base32` 命令入口。
- `scripts/shell-exec-selftest.rs`：10917 行，MD5 `38e220a7e6b9420b6768c7ec239d16d2`；总数由 5909 增至 5989 checks（+80）。

## 功能点与修复

1. **新增 `base32`（RFC 4648）**：流式编码/解码，标准 `A-Z2-7` 字母与 `=` 填充，默认 76 列换行、`-w/--wrap=COLS`（0 关闭换行、支持 `+4`/前导空白、溢出报 Value too large）、`-d/--decode`、`-i/--ignore-garbage`、长选项唯一前缀、`--help/--version`、文件/stdin/`-`/`--` 与选项后置；1 至 5 字节末组填充与多块流式拼接正确；解码按 GNU：2/4/5/7 数据符号的填充块校验、允许填充块后继续新的数据块、在非法字符/坏填充处先输出已确定字节再报 `invalid input`、EOF 残缺块不输出；空输入无输出 rc0。
2. **修复 `fold` 多文件流串接 bug**：原来前一个文件末尾没有换行时，残余字节会带入下一个文件（如 `ab` + `cd\n` 在 `-w3` 下错误输出 `abc\nd\n`）；现在每个文件/stdin `-` 视为独立输入流，EOF 先以无换行方式 flush 并重置列/缓冲，输出 `abcd\n`，与 GNU 一致。
3. **修复 `fold` 选项兼容性**：非法短/长选项、标志带参数、缺参统一 GNU 文案与 rc1（原 rc2 + usage）；新增 `--help`/`--version`（含唯一前缀 `--h`/`--v`/`--w` 等）；`-w` 接受前导空白与 `+N`；`-w0` 报 `Numerical result out of range`，超 u64 报 `Value too large for defined data type`，尾随文本报 invalid。
4. **对齐 `base64` 选项诊断**：非法选项/缺参/标志带参数/额外操作数改为 GNU 的 rc1 + `Try 'base64 --help' for more information.`；`-w` 取消纯数字限制，支持 `+N`/前导空白，溢出输出 `: Value too large for defined data type`；编解码逻辑不变（与 GNU 差分 280 组 0 差异）。
5. **自测与差分**：`shell-exec-selftest.rs` 增加 63 条 `base32.*`、3 条 `base64` 新 wrap 用例，并扩充/修正 `fold.*` 用例（含多文件无换行、stdin 边界、长选项前缀、帮助/版本、宽度诊断）；`fuzz_571.py` 以 514 组输入对比 GNU coreutils 8.32（fold 随机列/字节/空格模式 180 组、宽度 7 组、多文件 20 组；base32 编码 120 组、随机变异解码 140 组、解码边界 24 组、错误诊断 23 组）全部 0 差异；`fuzz_b64_571.py` 280 组 0 差异。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-build-571.log`）。
- `shell-exec-selftest.sh`：**5989 checks, 0 failures**（上批 5909，+80；日志 `/home/user/.novus-tools/shell-exec-571.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-571.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-571.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46。
- `fuzz_571.py`：**514 组 0 差异**（日志 `/home/user/.novus-tools/fuzz-571.log`）；`fuzz_b64_571.py`：**280 组 0 差异**（日志 `/home/user/.novus-tools/fuzz-b64-571.log`）。

## 边界与未完成项

- `fold` 单行段缓冲上限仍为 16384 列（宽度超过 16384 时按 invalid number of columns 拒绝，GNU 可接受更大宽度但需要更大缓冲）；`fold` 文件错误文案沿用 nsh 既有小写风格（`no such file` / `is a directory`）。
- `base32` 长帮助正文为 GNU 帮助的精简版（首行/选项/说明齐全）；文件/目录错误同样沿用 nsh 小写风格；输入流为 4 KiB 分块，无全量缓冲。
- `base64` 编解码行为本批未改动；仅选项/诊断与 GNU 对齐，文件错误文案保持 nsh 既有风格。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
