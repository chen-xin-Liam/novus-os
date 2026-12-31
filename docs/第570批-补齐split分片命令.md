# 第 570 批：补齐 split 分片命令

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`72bc440169fed34a901b038ed150959226409bef`（第 569 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 131`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/split.rs`：新建 622 行，MD5 `e2fa0c6e174553d1d3f441a953e61e9d`。GNU split 兼容的文件分片命令。
- `apps/src/shell/mod.rs`：1852 行，MD5 `7b34fe40c43253616a0e6ce6d81bad40`；注册 `mod split;`。
- `apps/src/shell/cmds.rs`：9208 行，MD5 `7e1d045b25e281b3389d3128fc1a7e00`；注册 `split` 命令入口。
- `scripts/shell-exec-selftest.rs`：10819 行，MD5 `80569f4919749495313b91b65771b18d`；新增 44 条 `split.*` 用例，总数由 5865 增至 5909 checks。

## 功能点与修复

1. **`split` 基本分片**：支持 `-l/--lines=NUMBER`（默认 1000 行）、`-b/--bytes=SIZE`（含 `K/M/G/KB/KiB` 等 GNU 单位与溢出检测）、旧式 `-NUM` 行数写法、`-b2`/`-l2` 紧贴参数、`--` 与操作数后选项；FILE 缺省/`-` 读 stdin，`PREFIX` 缺省 `x`，FILE+PREFIX 与 stdin+`- PREFIX` 语法完整；输出文件通过 `O_WRONLY+O_CREAT+O_TRUNC` 写入，空输入不创建空文件；缺失文件/目录/额外操作数诊断与 rc 对齐 GNU。
2. **后缀生成**：`-a/--suffix-length`（含 `-a 0` 按默认 2、长度上限显式报错）、`-d`、`--numeric-suffixes[=FROM]`、`-x`、`--hex-suffixes[=FROM]`（FROM 按十六进制解析，与 GNU 的 `--hex-suffixes=15` → `x15..` 一致）、`--additional-suffix`、`--verbose`（`creating file 'xaa'`）；后缀耗尽输出 `split: output file suffixes exhausted` 并 rc1；起始值超宽在读取输入前报错。
3. **记录分隔符**：`-t/--separator=SEP` 支持单字节分隔符及 `\0` 的 NUL 分隔，空分隔符报 `empty record separator`，多字符报 `multi-character separator 'SEP'`；行模式流式按记录切分，保留无尾换行尾记录，多块读取时不丢跨块内容。
4. **诊断完善**：非法选项、选项缺参、0 行/0 字节、重复模式（`cannot split in more than one way`）、非法后缀长度、数字溢出（`: Value too large for defined data type`）、NUL/多字节分隔符、目录 `split: /: Is a directory` 等均按 GNU 8.32 文案与退出码输出；`--help/--version` 已提供。
5. **自测与差分**：新增 44 条 `split.*` 自测（含 20000 行大文件分片、stdin/文件/前缀、全部后缀模式、separator、verbose、错误路径）；`fuzz_split570.py` 以 281 组命令与 GNU coreutils 8.32 对比文件存在性、文件内容 cksum、verbose 输出与错误诊断，全部 0 差异。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-build-570.log`）。
- `shell-exec-selftest.sh`：**5909 checks, 0 failures**（上批 5865，+44；日志 `/home/user/.novus-tools/shell-exec-570.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-570.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-570.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46。
- `fuzz_split570.py`：**281 组 0 差异**（随机/固定输入、`-l/-b`、后缀长度/数字/十六进制/起始值/附加后缀、`,`/`-`/NUL 分隔、文件与 stdin、verbose、错误诊断；日志 `/home/user/.novus-tools/fuzz-split570.log`）。

## 边界与未完成项

- 未实现 `-n/--number`（按块数/轮询分片）、`-C/--line-bytes`、`--filter=COMMAND`，命中时明确报不支持并 rc1；`-u/-e` 作为兼容空操作接受。
- 后缀宽度上限 64（`-a` 超过时按 invalid suffix length 报错）；长选项歧义文案未列出 `possibilities:` 清单；GNU 8.32 在 `--hex-suffixes` 接近后缀空间上限时的个别异常命名不复刻；输出文件路径总长受 `PATH_MAX` 限制。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
