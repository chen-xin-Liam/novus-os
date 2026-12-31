# 第 568 批：补齐 sha1sum、rev 与 cksum 命令

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`368148eb1a61417fd78e018e18bc25ac97f4e29b`（第 567 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 129`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/sha1sum.rs`：新建 947 行，MD5 `e6679c660e0e860fd3415c94f141c4cc`。FIPS 180-4 SHA-1 实现与 `sha1sum` 命令。
- `apps/src/shell/rev.rs`：新建 256 行，MD5 `2aae11f74dddf6f631c6b67d0ceba61e`。util-linux 兼容的行反转命令 `rev`。
- `apps/src/shell/cksum.rs`：新建 252 行，MD5 `65bf7d812be5600351d6fceaf486c3b5`。POSIX CRC-32 校验与字节数命令 `cksum`。
- `apps/src/shell/mod.rs`：1849 行，MD5 `2a9c1ecf0a051f46198e9b88e0b98f71`；注册 `mod sha1sum; mod rev; mod cksum;`。
- `apps/src/shell/cmds.rs`：9202 行，MD5 `dabf3f8437f9cdca2cb8933138d5fc06`；注册 `sha1sum`/`rev`/`cksum` 三个命令入口。
- `scripts/shell-exec-selftest.rs`：10697 行，MD5 `9582178f71f81cbbcf7d7243940da740`；新增 `sha1sum.*` 约 21 条、`rev.*` 约 20 条、`cksum.*` 18 条用例；`shell-exec` 由 5734 增至 5793 checks。

## 功能点与修复

1. **`sha1sum`**：新增内嵌 FIPS 180-4 SHA-1（`new/update/compress/finish`，20 字节摘要、40 位十六进制），支持经典/`-b`/`--tag`/`-z` 输出、stdin、多文件、反斜杠/换行转义文件名、`-c/--check`（`--quiet/--status/--strict/--warn/--ignore-missing`）、多清单与 GNU 一致退出码；选项错误为 `Try 'sha1sum --help' for more information.` + rc1。验证向量：空串 `da39a3ee...80709`、`abc` `a9993e36...0d89d`、`seq 1 3000` `eabd06e5...adedac` 均与 GNU 一致。
2. **`rev`**：实现 util-linux 风格的逐行字节反转：无操作数读 stdin，`-` 为字面文件名，多文件各自在 EOF 冲刷无换行尾行并重新开行，CR 保留在行内（`a\r\n` → `\ra\n`），缺失文件/目录诊断 `rev: cannot open <name>: No such file or directory` / `rev: <name>: 0: Is a directory`，支持 `-h/--help`、`-V/--version`、唯一长选项前缀、`--` 及选项位于操作数后。**修复的真实 bug**：差分测试发现多文件无换行尾行会被错误拼接成同一行（例如三文件 `a`/`de`/`qy` 错误输出 `qyx\n`），修复为每文件 EOF 冲刷后再输出下个文件，正确输出 `cba\nfed\nyxq\n`。
3. **`cksum`**：实现 POSIX/BSD CRC-32（多项式 `0x04C11DB7`、MSB-first、初值 0、长度字节按小端追加、最终取反）与字节计数；无操作数时读 stdin 且不打印文件名，`-` 操作数打印 `-`，多文件逐一输出/诊断（缺失 `cksum: <name>: No such file or directory`、目录 `cksum: <name>: Is a directory`，rc1），支持 `--`、`--help/--version`、唯一长选项前缀和 GNU 风格选项错误诊断（`Try 'cksum --help'` + rc1）。向量：空输入 `4294967295 0`、`abc` `1219131554 3`、`123456789` `930766865 9`、`seq 1 3000` `682271793 13893` 均与 GNU 8.32 一致。流式读取 `fs::IO_MAX` 块、无堆分配。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-build-568b.log`）。
- `shell-exec-selftest.sh`：**5793 checks, 0 failures**（上批 5734，+59；日志 `/home/user/.novus-tools/shell-exec-568b.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-568.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-568.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46。
- 与 GNU coreutils 8.32 / util-linux 差分（`LC_ALL=C`，经 `/home/user/.novus-tools/novus-probe`）：
  - `fuzz_sha1sum568.py`：**96 组 0 差异**（随机输入/空输入/多块大输入/文件/stdin/BSD/tag/zero/校验/诊断；日志 `/home/user/.novus-tools/fuzz-sha1sum568.log`）。
  - `fuzz_rev568.py`：**72 组 0 差异**（随机行、空行、CRLF、无换行尾行、多文件边界与路径错误；日志 `/home/user/.novus-tools/fuzz-rev568.log`）。
  - `fuzz_cksum568.py`：**120 组 0 差异**（随机 stdin 长度 0–180、空/单字节/大文件、无操作数/dash/`-- -`/多文件、缺失/目录与选项诊断；日志 `/home/user/.novus-tools/fuzz-cksum568.log`）。

## 边界与未完成项

- `sha1sum` 的 stdout/stderr 共用 nsh 单一 Sink，`-c` 混合成功行与格式错误行时交错顺序仍与 GNU 双流缓冲不同；`--help/--version` 为自有文本。
- `rev` 行缓冲上限 64 KiB，超长行报 `rev: input line too long (limit 65536 bytes)`；未模拟 util-linux 对含 NUL 行的 C 字符串截断行为。
- `cksum` 仅实现 GNU 8.32 的基础 POSIX 用法（该版本 `--help` 也只列 `--help/--version`，不支持 `-a` 算法选择）；`--help/--version` 为自有文本。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
