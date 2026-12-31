# 第 623 批：新增 `sum`、`link`、`unlink` 三个 POSIX/GNU 内建命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 185`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 185`）。

## 背景

为响应“多做点”，先对既有 shell 文本/文件工具做了一轮 GNU 差分抽检（`fold`/`expand`/`unexpand`/`paste`/`uniq`/`cut`/`tr`/`nl`/`rev`/`tac`/`comm` 共 67 例，除 nsh 诊断走 stdout 的预期差异外无行为不一致），随后补齐了 GNU coreutils/POSIX 尚缺的三个常用命令：`sum`、`link`、`unlink`。

## 新增内容

1. **`apps/src/shell/sum.rs`**（317 行，MD5 `694ca6b2a0c7ea09d6117af055026b73`）——GNU `sum` 兼容的无堆实现
   - **算法**：默认 BSD 算法（16 位右旋校验：`s = (s >> 1) + ((s & 1) << 15); s += byte`），`-s/--sysv` 为 SysV 算法（32 位累加后两次折叠为 16 位）；块大小 BSD 为 1024 字节、SysV 为 512 字节，均按块数向上取整（空文件 0 块、1..1024 字节 1 块、1025 字节 2 块）。
   - **输出格式**：BSD 算法校验值宽度 5、块数宽度 1（`%05u %5lu` 风格）；SysV 为十进制校验加块数；BSD 仅在多于一个操作数时打印文件名，SysV 对显式操作数（含 `-`）总打印文件名，纯 stdin 不打印。
   - **选项与操作数**：支持 `-r`、`-s`、`--sysv`、短选项簇（`-rs`/`-sr`）、长选项唯一前缀（如 `--sy`）、`--`、`--help`、`--version`；无操作数或 `-` 读 stdin；多文件逐个输出并继续处理后续文件，出错 rc=1。
   - **诊断**：缺失文件、目录、非法选项、缺失操作数等输出 GNU 风格 `sum: ...` 文本（目录/打开失败含 `No such file or directory`、`Is a directory`、`cannot open ...` 等 strerror 文案）。
   - **无堆边界**：4 KiB 静态读缓冲，不依赖堆分配。

2. **`apps/src/shell/fslink.rs`**（329 行，MD5 `0c70b2c43ffe2109ebff15ebedf5b018`）——`link` 与 `unlink` 两个内建命令
   - **`link FILE1 FILE2`**：调用底层硬链接服务创建 `FILE2` 指向 `FILE1`；成功无输出且两路径同 inode；支持 `--help`、`--version`、`--`。
   - **`unlink FILE`**：调用底层删除服务移除单个文件；成功无输出；支持 `--help`、`--version`、`--`。
   - **诊断**：对齐 GNU 的缺失操作数（`link: missing operand`、`link: missing operand after 'a'`）、多余操作数、非法选项及 `link: cannot create link 'DST' to 'SRC': <strerror>`、`unlink: cannot unlink 'FILE': <strerror>`；对目录、已存在目标、尾斜杠路径（`a/`、`dd/`、`nf/`）、父目录缺失/非目录、缺失源等做预检并映射 GNU 一致的 errno 文本。
   - **无堆实现**：静态路径/消息缓冲。

3. **注册**
   - `apps/src/shell/mod.rs`（1994 行，MD5 `37224cae5da0c900a08a189a39b6b5e5`，+2）：新增 `mod sum;`、`mod fslink;`。
   - `apps/src/shell/cmds.rs`（13180 行，MD5 `bed4a1a9c5d97be98fd09a7b06d0aedb`，+5）：导入并注册 `sum`、`link`、`unlink` 三个命令入口。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13480 行，MD5 `034d5e14d82829fe195617e9839658b6`，+126 行）：新增 `test_shell_posix_623_sum_link_unlink` 共 58 项：
     - `sum623.*` 24 项：stdin/文件 BSD 与 SysV、文件名打印规则、`-` 显式操作数、短选项簇与顺序、1023/1024/1025 字节块边界（用 `printf '%01023d' 0` 等生成，避开 probe 单命令长度上限）、多文件、缺失/目录错误、`--help`、`--sy` 长选项前缀、`--version`；
     - `link623.*` 18 项：`--help`/`--version`、缺失/单个/多余操作数、坏选项、硬链接创建与持久性、目标已存在、链接自身、目录源/目标、尾斜杠、父目录缺失/为文件；
     - `unlink623.*` 16 项：`--help`/`--version`、缺失/多余操作数、坏选项、删除文件、删目录、尾斜杠、`./` 路径、父目录错误。
     - 每条文件系统相关用例命令统一带 `rm -rf /tmp/t623; mkdir -p /tmp/t623; cd /tmp/t623; ` 前缀，避免 selftest 共享 VFS 状态互相污染。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 185`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（日志 `/home/user/.novus-tools/nsh-release-623.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7521 → 7579 checks（+58），0 failures**（日志 `/tmp/sel623.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**（日志 `/tmp/scan623.log`）。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（日志 `/tmp/ref623.log`）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch623.rc=0`，日志 `/home/user/.novus-tools/check-host-623.log`）。
- GNU 8.32 差分（宿主机 coreutils，`LC_ALL=C`，probe 重建后逐命令执行，比较 rc 与 stdout 字节）：
  - `sum`：93 个 stdin/文件用例中 90 个直接比对一致；`b1023`/`b1024`/`b1025` 因 probe 单条命令约 255 字节上限无法内嵌 1023 个字符未在 probe 中执行（非代码差异），已改由 selftest 的 `printf '%01023d' 0` 等用例验证通过；sum 诊断 15 例与 GNU 文本逐字一致；
  - `link` / `unlink`：37 个含状态变化与错误场景的组合，输出与 rc 全部与 GNU `2>&1` 一致（仅 `--version` 首行按 nsh 品牌格式比较时跳过）；
  - 新增 58 项 selftest 期望均由 GNU 实测输出生成，并用 probe 预验一致。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- 三个命令的诊断与标准输出共用 nsh 单一 Sink（与项目其他内建命令一致），与 GNU 比较时需 `2>&1` 合流。
- `link`/`unlink` 的错误文案按 nsh 服务层错误码映射 GNU strerror 文本；底层服务不支持创建符号链接或跨文件系统硬链接等场景仍按现有服务能力返回错误。
- `sum` 按字节计数，不处理多字节字符宽度问题（校验算法本身与字节流一致）。