# 第 500 批：nsh 新增 `sha256sum` 内建

## 开工检查

- `git status` 干净，HEAD 为第 499 批 `219c492`；`git fetch upstream main` 后 `upstream/main` 仍在 `96dc81bfd9076fa1250e268b41187e35958d48a0`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 60`，**上游 main 无新提交**，无需合并。
- 待办 3) 上一轮已扫过 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c`、`fs/ext4/*.c`，显式 TODO 只剩一条历史说明注释，本轮继续补 nsh 常用校验工具缺口。

## 问题

nsh 只有 `md5sum` 而没有 `sha256sum`：执行 `sha256sum FILE` 报 `sha256sum: command not found`（rc=127），系统镜像、发行包和常见 SHA-256 校验清单无法在 shell 内校验。shell crate 已有 FIPS 180-4 的 `Sha256` 流式实现（`lib/novuslib-rs/src/crypto/sha256.rs`，更新校验签名时已在使用），不需要再写一套摘要算法。

## 实现：`apps/src/shell/sha256sum.rs`

- 新增 `apps/src/shell/sha256sum.rs`（753 行、21264 B，MD5 `c08a64f682e4d3712485d366683ef6f7`）；`cmd_sha256sum` 位于行 692；`mod.rs` 注册 `mod sha256sum`，`cmds.rs` 引入并注册 `("sha256sum", cmd_sha256sum)`。
- 摘要：复用 `shell::crypto::sha256::Sha256`，按 `fs::IO_MAX`（4 KiB）分块读取文件或 stdin，不依赖堆；支持多文件、stdin 默认与 `-`，缺失/目录逐项诊断并继续后续操作数，返回 1。
- 输出格式：
  - 默认 `<64 hex>  <name>\n`；`-b/--binary` 用 `*` 标记；`-t/--text` 可覆盖之前的 `-b`；`--tag` 输出 `SHA256 (<name>) = <hex>`。
  - `-z/--zero` 输出以 NUL 结尾并关闭文件名转义；`--tag -z` 与 `-bz` 组合同 GNU 实测一致。
  - 文件名含反斜杠或换行时，与 GNU 一样在整行前加 `\` 并把名字里的 `\` / 换行写成 `\\` / `\n`；`-z` 下原样输出。
  - 支持短选项组合、`--`、操作数前后选项、`--binary/--text/--tag/--zero/--quiet/--status/--warn/--strict/--ignore-missing/--check`；未知选项、布尔长选项带 `=` 返回 2 并打印 usage。
- 校验模式 `-c/--check`：
  - 接受 GNU 经典行（`hex  name` / `hex *name`，大小写十六进制均可）与 BSD 标签行（`SHA256 (name) = hex`）；接受 CRLF 结尾与带前导 `\` 的转义行，校验前按 GNU 规则还原 `\\` / `\n` 文件名。
  - 支持清单来自文件、`-` 或默认 stdin；`--quiet` 隐藏逐项 `OK`，`--status` 静默但仍保留 `no properly formatted` 诊断，`--ignore-missing` 跳过不存在的被校验文件，`--warn` 逐行报告坏行，`--strict` 让坏行导致失败。
  - 与 GNU coreutils 8.32 一致按清单逐个统计并输出总结：每个清单结束立即输出 mismatch / unreadable / malformed 警告（`--status` 下静默），统计在清单之间重置；`--tag -c` 报 `the --tag option is meaningless when verifying checksums`，`-z -c` 报 `the --zero option is not supported when verifying checksums`，均返回 1。
  - 清单没有任何合法条目时（包括空文件与空 stdin）报 `<list>: no properly formatted SHA256 checksum lines found`（stdin 显示 `'standard input'`）并返回 1，即使给了 `--quiet`/`--status` 也输出该诊断；此类清单中的坏行不并入通用 malformed 警告，与 GNU 实测一致。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_500`（行 6282；文件 6383 行、362635 B，MD5 `876096b80a21c55facc3bb61c91b6af0`）新增 78 项检查（1 项准备 + 77 项 `sha.*` 用例）：
  - 向量：空串、`a`、`abc`、`message digest`、`x`、`123456789`、stdin、`-`、多文件、`--` 保护 `-b` 文件名、操作数后选项。
  - 格式：`-b`/`--binary`、`-t`、`-bt`/`-tb` 顺序、`--tag`、stdin 标签、`-z`/`--zero`、`--tag -z`、`-bz`、stdin `-z`、反斜杠文件名的普通/标签/零结尾输出及 `-c` 校验。
  - 大文件：`seq 1 3000`（跨 4 KiB 多次读取）文件与管道摘要、标签摘要、清单回读校验。
  - `-c`：文件/`--check`/stdin/`-` 清单、`--quiet`/`--status`、标签清单、二进制清单、CRLF、大写十六进制、相对路径、多清单；不匹配（单项/多项/quiet/status）、缺失文件（普通/ignore-missing/混合）、坏行清单（普通/strict/quiet/status/warn/空文件/空 stdin/标准输入坏行）、好坏行混合（普通/warn/strict）、两个坏清单、坏清单加好清单、缺清单、目录清单、选项错误、`--tag -c`/`-z -c` 冲突。
  - 上述格式、汇总文字与退出码逐项用 GNU coreutils 8.32 `sha256sum` 实测核对（路径错误文字沿用本仓库 `no such file` / `is a directory` 统一诊断）。
- 反向对照（保留新测试，临时去掉 `use super::sha256sum::cmd_sha256sum` 与 `("sha256sum", cmd_sha256sum)` 注册）：`2910 checks, 77 failures`（`sha.setup` 不含 sha256sum 仍通过，其余 77 项全部 `command not found` rc=127），日志 `/tmp/sel500_old.out`；恢复注册后 `2910 checks, 0 failures`，日志 `/tmp/sel500_final.out`。
- nsh release 构建：`BUILD_RC=0`（`/tmp/nsh500_build.log`），警告 6 行（5 条既有未读赋值警告 + 汇总），无新增警告。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan500.out`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost500.log`）；其中 `shell-exec-selftest.sh.log` 末行 `2910 checks, 0 failures`，`shell-scan-selftest.sh.log` 末行 `196 checks, 0 failures`。
- 上游独立门禁：`python3 scripts/check_memcalls.py` `13/13 checks passed`（`/tmp/mem500.log`）；`python3 scripts/check_proccalls.py` `46/46 checks passed`（`/tmp/proc500.log`）。

## 已知边界

- 未提供 GNU 的 `--help`/`--version`（与现有 `md5sum` 等内建一致）；校验清单单行最长 2048 字节，超出按 malformed 处理。
- `-z` 校验模式按 GNU 8.32 行为拒绝（该版本尚不支持 `-z -c`）；错误文字使用仓库统一的 VFS 诊断而非 GNU 的 `No such file or directory`。
- 本批无 UI 改动、未做 QEMU 截图；云主机缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出 EFI/ISO，无 EFI md5；提交无 GPG 签名。
