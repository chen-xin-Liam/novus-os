# 第 618 批：同步上游驱动拆分，修复上游测试缺口，新增 `tsort` 与 `fmt`

日期：2026-12-25

## 上游同步

开工 `git fetch upstream main` 发现上游新增 12 个提交（`92986cc..1f09352`），
包含 `drivers/` 目录拆分、参考驱动（`drivers/reference/`）与 2.7.4 时间调用
验收。已执行 `git merge --no-ff upstream/main`，合并提交 `2b12118adcc91e63a22cd08c68f80cf7fefe8652`，无冲突。

合并后重跑全套宿主机用例发现两处**上游自身引入的回归**，本批一并修复：

1. **`tests/unit/driver-layout.sh` 与 `drivers/reference` 定位矛盾**
   - 新用例要求 `find drivers -name '*.c'` 的每个文件都出现在 `Makefile` 的
     `SRC` 中，但 `drivers/reference/README.md`、`ARCHITECTURE.md` 明确规定参考
     驱动**不链接进镜像、不进 Makefile SRC**，导致 18 项 FAIL、`check-host`
     直接 exit=2。
   - 将扫描改为 `find drivers -path 'drivers/reference' -prune -o -name '*.c' -print`，
     保留对真实内核驱动源码的登记检查，参考驱动由 `make check-reference` 验收。
2. **三个 NTFS 宿主用例脚本缺少 `-Iinclude`**
   - `kernel/blkdev.h` 迁到 `include/novus/block.h` 后，
     `scripts/ntfs-vdl-selftest.sh`、`ntfs-time-selftest.sh`、
     `ntfs-dir-time-selftest.sh` 仍只传 `-Ikernel`，编译报
     `fatal error: novus/block.h: No such file or directory`（3 个 check-host 项失败）。
   - 三个脚本补上 `-Iinclude` 后分别恢复 **40/0、52/0、43/0** checks。

## 新增功能

1. **`apps/src/shell/tsort.rs`**（385 行，MD5
   `b3e2db9f793664ceb7bd1ca5ff6f2b5d`）
   - 读取成对的空白分隔 token 作为偏序边 `A B`（A 在 B 前），支持文件、
     `-` 与无参数读标准输入；空白行忽略；奇数 token 报
     `tsort: NAME: input contains an odd number of tokens` rc=1。
   - 采用 256 节点、8 KiB 名字 arena 与邻接位图（无堆）；Kahn 拓扑排序按插入
     顺序选择入度为 0 的节点（`a b` / `c d` 输出 `a c b d`）。
   - 重边去重；自环/多节点环输出
     `tsort: NAME: input contains a loop:` 与每个剩余节点前缀诊断，同时输出已
     得顺序与剩余节点，rc=1。支持 `--`、`--help`、`--version`，缺文件/多操作数/
     未知选项诊断 rc=1。
2. **`apps/src/shell/fmt.rs`**（622 行，MD5
   `eb0dd8729887ee903093ed582131d0e6`）
   - 段落重排：连续同缩进非空行合为一段，按 `-w/--width`（默认 75）贪心填词，
     保留首行缩进并在续行复用；长词不拆分；空行原样保留。缓冲使用 64 KiB 段落
     arena + 两个 4 KiB 行缓冲（静态、无堆）。
   - 支持 `-s/--split-only`（逐行折行不合并）、`-u/--uniform-spacing`（词间单
     空格，与默认折行一致）、`-p/--prefix=STRING`（仅重排带前缀行，换行后重加
     前缀；其他行原样透传并结束当前段）、`-WIDTH` 缩写、`--`、`--help`、
     `--version`。
   - 支持多文件与 `-` 标准输入；非法 width/goal、未知选项、缺文件/目录诊断 rc=1。

3. **注册与接线**
   - `apps/src/shell/mod.rs`（1988 行，MD5
     `8a808f1ce2586c9ecb1dba2e8e65b218`，+2）：声明 `mod fmt;`、`mod tsort;`。
   - `apps/src/shell/cmds.rs`（13167 行，MD5
     `92c56408061ff161f852169ca40934ed`，+4）：引入 `cmd_fmt`/`cmd_tsort`，在
     `BUILTINS` 注册 `("fmt", cmd_fmt)`、`("tsort", cmd_tsort)`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（12945 行，MD5
     `c8dd761554b081bcfeb7f5a3e12ca6db`，+76）：新增
     `test_shell_posix_618_tsort_fmt`（29 项），覆盖 tsort 链/并列/重边/2 环/
     3 环/奇数 token/空输入/文件/stdin `-`/缺文件/坏选项/help，以及 fmt 的
     10 列折行、段落合并、`-s`、长词、缩进、前缀透传、`-WIDTH`、默认 75、
     `-u`、空输入、非法宽度/坏选项/缺文件/help。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count
  upstream/main...HEAD` 合并前为 `12 179`；合并提交 `2b12118adcc91e63a22cd08c68f80cf7fefe8652`，工作区无冲突。
- nsh 构建：`BUILD_RC=0`（仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-618.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7292 → 7321 checks（+29），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-618.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch618.rc=0`，日志 `/home/user/.novus-tools/check-host-618.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `printf 'a b\nc d\n' | tsort` → `a c b d` rc=0；
    `printf 'a b\nb a\n' | tsort` → loop 诊断 + `a b` rc=1；
    `printf 'a b c\n' | tsort` → odd 诊断 rc=1。
  - `printf 'one two three four five six seven eight nine ten\n' | fmt -w 10`
    → `one two / three four / five six / seven / eight nine / ten`；
    `fmt -p '> ' -w 10` 对前缀段落输出 `> a b c d` / `> e f g h`，非前缀行
    原样透传；`fmt -w 4` 不拆分 `abcdefghij`。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `fmt` 按贪心填词（GNU fmt 会用 goal 做全局平衡，故折行位置可能不同）；
  默认折叠词间多余空格为单个空格（`-u` 语义在默认行为中已成立，不额外插入
  句末双空格）；单行最大 4095 字节，段落超过 64 KiB 报 `paragraph too long`。
- `tsort` 最多 256 个不同节点、单个 token 最长 64 字节；环诊断列出所有剩余
  （入度非 0）节点，而不是只列出 DFS 找到的具体环。
