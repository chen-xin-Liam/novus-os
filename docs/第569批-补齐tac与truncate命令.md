# 第 569 批：补齐 tac 与 truncate 命令

日期：2026-12-24
分支：`fix/nightly-bugfixes`
基线：`d5d5a13a03594d3ba0a8ae2fdabea4772e8ed5f9`（第 568 批，已推送）
上游同步：`git fetch upstream main` 后 `upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`，`git rev-list --left-right --count upstream/main...HEAD` = `0 130`，**上游 main 无新提交**，无需合并。

## 修改文件

- `apps/src/shell/tac.rs`：新建 382 行，MD5 `3297f26f1a6a1e60bb0c5c4851611ef9`。GNU tac 兼容的逆序输出命令。
- `apps/src/shell/truncate.rs`：新建 377 行，MD5 `83c17bc0f1bdce8c30bfd9358fa7766f`。GNU truncate 兼容的文件截断/扩展命令。
- `apps/src/shell/mod.rs`：1851 行，MD5 `06784512cabdabf851bc37e60e375aad`；注册 `mod tac;`、`mod truncate;`。
- `apps/src/shell/cmds.rs`：9206 行，MD5 `aa1d5040d220e062a81d3db12771cdbd`；注册 `tac`、`truncate` 两个命令入口。
- `scripts/shell-exec-selftest.rs`：10773 行，MD5 `eab4e8880b34f6409d0e9b0449913581`；新增 `tac.*` 33 条与 `truncate.*` 39 条用例，总数由 5793 增至 5865 checks。

## 功能点与修复

1. **`tac`**：词法记录逆序输出。默认把分隔符附在上一条记录末尾，`-b/--before` 附在下一条开头；支持 `-s/--separator`（短选项紧贴/分开、`--separator=STRING`）、空分隔符（原样输出）、多字节分隔符、多个文件依次处理与 `-` 标准输入；选项可在操作数后、`--` 结束解析、长选项唯一前缀（`--bef`/`--sep=`）。常规文件用 `pread` 反向扫描，支持大于 64 KiB 的文件无需堆分配（自测 15000 行逆序）；stdin 用固定 256 KiB 缓冲。缺失/目录诊断与 GNU 一致。
2. **`truncate`**：支持 `-c/--no-create`、`-o/--io-blocks`（按 4096 字节块）、`-r/--reference=RFILE`、`-s/--size=SIZE`；覆盖 GNU 尺寸语法：`+ - < > / %` 修饰符（含 `<+5` 报 multiple relative modifiers、`+<5` 报 Invalid number 的差异行为）、单位 `K/k/M/m/...`（1024）与 `KB/MB/...`（1000）、`KiB/MiB/...`（1024）、溢出与非法数字、除零诊断；`-r` 与相对 `-s` 可组合（以参考文件大小为基准，如 `-r ref -s +2`），与绝对尺寸组合报 GNU 同文案错误。新文件通过 `O_WRONLY|O_CREAT` 创建后 `ftruncate`，目录/缺父目录/缺失参考文件诊断与 GNU 对齐，rc 正确传播。
3. **自测扩展**：新增 72 条 `tac.*`/`truncate.*` 用例，覆盖 stdin/files、空/CRLF/无尾换行、前后置分隔符、多字节/空分隔符、大文件、全部尺寸修饰符与单位、引用文件组合、no-create、创建零填充、错误选项与诊断。

## 验证证据

- nsh release 交叉构建：`BUILD_RC=0`，仅既有 5 条 warning（日志 `/home/user/.novus-tools/nsh-build-569.log`）。
- `shell-exec-selftest.sh`：**5865 checks, 0 failures**（上批 5793，+72；日志 `/home/user/.novus-tools/shell-exec-569.log`）。
- `shell-scan-selftest.sh`：**196 checks, 0 failures**（日志 `/home/user/.novus-tools/shell-scan-569.log`）。
- `check-host`：返回 0，**180 PASS / 0 FAIL**（日志 `/home/user/.novus-tools/check-host-569.log`）。
- `check_memcalls`：13/13；`check_proccalls`：46/46。
- 与 GNU coreutils 8.32 差分（`LC_ALL=C`，经 `/home/user/.novus-tools/novus-probe`）：
  - `fuzz_tac569.py`：**76 组 0 差异**（随机 stdin/文件、空行、无尾换行、CRLF、多字节与空分隔符、`-b`、多文件、缺失/目录与选项错误；日志 `/home/user/.novus-tools/fuzz-tac569.log`）。
  - `fuzz_truncate569.py`：**209 组 0 差异**（初始长度 0–50 字节 × 29 种尺寸表达式、新建零扩展、no-create、reference 与相对尺寸、io-blocks、长/合并选项、错误与诊断；日志 `/home/user/.novus-tools/fuzz-truncate569.log`）。

## 边界与未完成项

- `tac -r/--regex` 未实现正则分隔符，明确报 `tac: regular expression separators (-r) are not supported` rc1；stdin 输入上限 256 KiB，分隔符长度上限 4095 字节；常规文件反向扫描无上限。
- `truncate -o` 固定按 4096 字节 IO 块计算（nsh 文件系统/环境实际块大小）；未逐字复制 GNU 对重复 `-s` 选项的内部叠加异常行为；`--help/--version` 为自有文本。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows `build_sync.cmd`、QEMU、EFI/ISO 工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
