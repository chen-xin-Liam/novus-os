# 第 576 批：为 head/tail 实现 -z/--zero-terminated 零字节记录分隔

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`3d3e3fcc964475e89a137f9ba3abaa9bb8f836f8`（第 575 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 137`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/cmds.rs`：9349 行，MD5 `271fa1536f4b606a3e5976bf531051cc`。为 `head`/`tail` 新增 `-z`/`--zero-terminated`：选项解析返回分隔字节（默认 `\n`，`-z` 置为 NUL），长选项表新增 `zero-terminated`，短选项簇支持 `-zn2`/`-zq`/`-zvn1`，帮助正文补行。全部行记录扫描改为按传入 `delim` 字节计数：`tail_start`/`line_start`/`tail_start_fd`/`line_start_fd`/`head_file`/`head_stream`/`tail_fd`/`tail_file`/`tail_stream`/`head_run`/`tail_run`；字节模式（`-c`）不受分隔字节影响。
- `scripts/shell-exec-selftest.rs`：11165 行，MD5 `18b3ce73fead46f289a6dcb4ec18f87d`；总数由 6209 增至 **6234 checks（+25）**。

## 功能点与修复

1. **真实功能缺口**：GNU coreutils 的 `head`/`tail` 支持 `-z/--zero-terminated` 将行分隔符改为 NUL，用于与 `find -print0`、`xargs -0`、`sort -z` 等管道配合。旧 nsh 的所有行路径（文件 seek、流式切片、`head -n -N` 尾部回退、`tail -n +N` 起始定位、管道缓冲区扫描）都硬编码 `b'\n'`，且选项表没有 `zero-terminated`，`head -z`/`tail -z` 直接报非法选项。
2. **统一分隔字节参数**：`head_tail_opts` 返回 `(mask, header, delim)`，`-z` 将 `delim` 设为 `0`。`head_file`/`head_stream`/`head_run` 与 `tail_file`/`tail_fd`/`tail_stream`/`tail_run` 均透传 `delim`；`tail_start`/`tail_start_fd`/`line_start`/`line_start_fd` 的「尾字节是否结束符」「向前数第 N 个分隔符」比较全部改为 `delim`。`head -z -n -N`（all-but-last）与 `tail -z -n +N`（from-N）因此共享同一套零字节记录边界逻辑；无尾随 NUL 的末记录、连续 NUL 空记录、空文件等边界与 GNU 一致。
3. **多文件头与字节模式**：`hdr_emit` 的头部分隔保持换行（与 GNU 相同，头部不是记录）；`head -z -c N`/`tail -z -c N` 按字节计数不受 `-z` 影响（GNU 同样接受该组合）。
4. **差分与回归**：新增 `fuzz_576_z.py` 共 61 组，覆盖有/无尾随 NUL、空文件、全 NUL、混合换行、`-n N`/`-n -N`/`-n +N`/`-n 0`、`-c` 正负偏移、短选项簇、长选项及唯一前缀、多文件头、文件与管道 stdin 两条路径；结果 **61 组 0 差异**。重跑上批 `fuzz_575_ht.py` 仍为 63 组 1 差异（既有 `head --v | head -n 1` stderr 共管道截断，无新增回归）。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-release-576.log`）。
- `shell-exec-selftest.sh`：**6234 checks, 0 failures**（上批 6209，+25；日志 `/home/user/.novus-tools/shell-exec-576.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-576.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-576.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46（日志 `/home/user/.novus-tools/mem-576.log`、`proc-576.log`）。
- `fuzz_576_z.py`：**61 组 0 差异**（日志 `/home/user/.novus-tools/fuzz-576-z.log`）；`fuzz_575_ht.py` 回归：63 组 1 差异（既有架构差异；日志 `/home/user/.novus-tools/fuzz-576-ht-regress.log`）。

## 边界与未完成项

- `head`/`tail` 仍未实现 `tail -f/-F/--retry/--pid` follow、`--presume-input-pipe` 等选项；`--help` 为精简正文，版本为自有 `(Novus OS nsh) 1.0`。
- `wc` 对含空白/控制字符文件名的 GNU `shell-escape` 引用差异仍在；nsh stderr 与 stdout 共用 sink（管道中错误行截断）属既有架构限制。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
