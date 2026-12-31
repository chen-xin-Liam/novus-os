# 第 497 批：nsh 新增 `md5sum` 内建 + 同步上游 main

## 上游同步

- 开工 `git fetch upstream main` 发现 3 个新提交（PR #71 `feat(proc,mem): close 2.7.2 and 2.7.3 call acceptance`）：`73c151c` 进程/线程调用验收、`0c05fbd` 内存调用验收、`96dc81b` 合并提交。
- 已 `git merge --no-ff upstream/main` 同步到 `fix/nightly-bugfixes`，合并提交 `faf72d8`；合并后 `check-memcalls` 13/13、`check-proccalls` 46/46 通过。
- 合并后重跑基线：nsh release `BUILD_RC=0`；`shell-exec` 2675 checks / 0 failures；`shell-scan` 196 / 0；`make check-host` `MK_RC=0`、180 PASS / 0 FAIL。

## 问题

nsh 没有 `md5sum`：`md5sum FILE`、`cmd | md5sum`、`md5sum -c list` 全部报 `command not found`（退出码 127），shell 内无法校验文件完整性。

## 实现：`apps/src/shell/md5sum.rs`

- 新增 `apps/src/shell/md5sum.rs`（732 行、21003 B，MD5 `5363751ad57630534cb6380077e017f2`），`mod.rs` 注册 `mod md5sum`，`cmds.rs` 引入 `cmd_md5sum` 并注册 `("md5sum", cmd_md5sum)`。
- 内置无堆 RFC 1321 MD5 增量实现（`Md5::update` / `finish`），输入按 `fs::IO_MAX`（4096 字节）分块读取，跨块缓冲与长度按 64 位比特计数，支持远超固定缓冲区的大文件（测试覆盖 13893 字节 seq 文件与管道）。
- 输出格式：默认 GNU `<32位小写hex>  <文件名>`；`-b/--binary` 输出 ` *<文件名>`；`-t/--text` 恢复双空格；`--tag` 输出 BSD `MD5 (<文件名>) = <hex>`；无操作数或 `-` 读标准输入并以 `-` 作为名字；多文件逐项输出。
- 校验模式 `-c/--check`：按行流式读取校验清单（每行缓冲上限 2048 字节，超长行记为格式错误），支持从文件、`-` 或管道标准输入读取；同时接受 GNU 经典行（`hex  name` 与 `hex *name`，十六进制大小写均可）和 BSD 标签行（`MD5 (name) = hex`），行尾 CRLF 容错；文件名按 shell 当前目录解析，支持相对路径。
- 校验选项：`--quiet` 隐藏 `OK` 但仍输出 `FAILED` 与警告；`--status` 静默且只用退出码表示结果；`-w/--warn` 输出每个格式错误行的清单文件与行号；`--strict` 格式错误行导致返回 1；`--ignore-missing` 跳过清单中不存在的文件且不计失败；不匹配、不可读、格式错误分别汇总为 GNU 英文警告（单复数区分）。
- 错误与退出码：文件不存在/目录/打开或读取失败逐项诊断并继续后续操作数，返回 1；校验清单缺失/目录同样诊断返回 1；未知短/长选项、布尔长选项带参数返回 2 并带用法行；选项可位于操作数前后，`--` 保护 `-` 开头的文件名。
- 测试、反向对照、构建与全套用例覆盖见下方验证；本批未处理待办清单 1)-6)。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_497` 新增 57 项检查（`md5.setup` + 56 项用例），覆盖 RFC 1321 已知向量（空、`a`、`abc`、`message digest`）、stdin/`-`、`-b/-t/-bt/-tb`、`--tag`、多文件、操作数后选项、`--`、13893 字节文件与管道、缺文件/目录继续处理、全部选项错误，以及 `-c` 正常/管道清单/`-`/静默/状态/标签清单/二进制清单/CRLF/大写 hex/相对路径/篡改/多条不匹配/缺失与 `--ignore-missing`/格式错误与 `--warn`/`-w`/`--strict`/混合行/清单缺失与目录。
- 反向对照（保留测试、去掉 `use super::md5sum::cmd_md5sum` 与 `("md5sum", cmd_md5sum)` 注册）：`2732 checks, 56 failures`（除 `md5.setup` 外的 56 项全部 `md5sum: command not found` rc=127，日志 `/tmp/sel497_before.out`）；恢复注册后 `2732 checks, 0 failures`（`/tmp/sel497_final.out`）。
- nsh release 构建：`BUILD_RC=0`，`md5sum.rs` 无新增警告（仍仅 5 条既有未读赋值警告，`/tmp/nsh497_build.log`）。
- `shell-scan`：`196 checks, 0 failures`（`/tmp/scan497.out`）。
- 全套宿主机用例：`make check-host` `MK_RC=0`、`180 PASS / 0 FAIL`（`/tmp/checkhost497b.log`；其 `shell-exec-selftest.sh.log` 末行为 `2732 checks, 0 failures`）。

## 已知边界

- 未实现 `-z/--zero`、`--help`、`--version` 以及反斜杠转义/带换行文件名的清单语法；校验清单中的 `-` 不会被当作待校验标准输入。
- `--ignore-missing` 仅在 `-c` 模式生效；校验模式对目标文件读取失败统一记为 `FAILED open or read`。
- 本批无 UI 改动、未做 QEMU 截图；云主机无法产出 EFI/ISO，提交无 GPG 签名。
