# 第 600 批：为 grep 将可寻址输入的二进制检测窗口提前到 32 KiB 首块

日期：2026-12-24

## 动机

1. 第 598 批实现二进制策略时留下一个已知边界：检测按 4 KiB 读块进行，
   NUL 若出现在第一个 4 KiB 读块之后，前面已经匹配并输出的文本行不会撤回，
   随后还会追加 `binary file matches` 摘要。
2. GNU grep 按首块（约 32 KiB）决定文本/二进制。实测一个 5 KiB 文件：
   首行 `foo`，之后是约 5 KiB 普通文本，末尾才出现 NUL；GNU 直接只输出
   `grep: m: binary file matches`，不输出首行 `foo`；nsh 旧实现会同时输出
   `foo` 和摘要，且 `-n/-m1` 等也会泄漏首行。
3. 对普通文件与重定向 stdin（可 `lseek` 的输入），可以在输出任何行之前预读
   首 32 KiB 判断 NUL，再回退文件偏移正常处理，从而完整对齐 GNU 首块窗口。

## 修改

`apps/src/shell/search.rs`（2491 行，MD5 `c33b3679c78270a2cfa88c7804f1ebee`）：

- `grep_fd` 在清零上下文/二进制状态后、主读循环前新增可寻址输入预扫描：
  仅当 `!flags.null_data && flags.binary_files != 1`（即未用 `-z`/`-a`）时，
  用 `fs::lseek(fd, 0, fs::SEEK_CUR)` 判断当前偏移是否可回退；可回退则复用
  现有 4 KiB 栈缓冲反复 `fs::read`，最多累计 32768 字节，检查其中是否含 NUL，
  完成后 `fs::lseek(fd, cur, fs::SEEK_SET)` 恢复原偏移。
- 预扫描命中 NUL 时：`-I/--binary-files=without-match` 直接返回 `(false, 0)`
  （`-L` 仍列文件名、`-c` 输出 0、`-l` 不输出、无摘要）；默认策略与
  `--binary-files=binary` 则提前调用 `grep_binary_set(1)`，使主循环从第一块起
  按二进制模式匹配计数并抑制所有行/上下文输出，最终只输出摘要。
- `-a/--text` 与 `-z/--null-data` 不做预扫描；管道 stdin 等不可寻址输入仍走
  逐块检测（`lseek` 失败自动跳过预扫描，行为保持原样）；预扫描读错误或回退
  失败返回 `Err(())`，沿用 `cannot read file`/退出码 2 路径。

`scripts/shell-exec-selftest.rs`（11912 行，MD5 `65f765d4c6d4529ba74114f274c6e774`）：
6732 → 6748 checks（+16）：5 KiB 延迟 NUL 文件的默认摘要、`-n`、`-m1`、`-s`
与 rc、`-c`、`-a -c`、`-a -n`、`-I` 空输出与 rc1、`-I -c` 0、`-I -L` 列名与
rc1、重定向 stdin 摘要、`-` 标准输入 `-I -L` 与 rc1。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-600.log`）。
- 新增差分 `/tmp/check600_grep_binary_window.py`：26 组（5 KiB 延迟 NUL 文件、
  小二进制文件、重定向 stdin、`-`、递归、`-I/-a/-n/-c/-m1/-s/-v/-o` 组合）
  **25 组逐字节一致**，余 1 组仅为递归遍历输出顺序差异（`./e` 与 `./m` 顺序，
  退出码一致）。
- 回归差分：`check598_grep_binary.py` 196/198（余 2 组为已知缺参数 usage 文案）、
  `check597_grep_initial_tab.py` 151/151、`check599_grep_dir_misc.py` 116/158
  逐字节一致且 158/158 退出码一致（42 组已知顺序/文案差异）。
- 全套宿主机验证：`shell-exec-selftest.sh` **6748 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-600.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-600.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 预扫描窗口固定首 32 KiB，且仅适用于可 `lseek` 的输入；管道 stdin 仍按 4 KiB
  读块检测。NUL 首次出现在 32 KiB 之后时，GNU 的「已输出行不撤回、后续命中是否
  附摘要」行为本身依赖其缓冲/跳过细节，本轮不强行模拟，仅在文档记录。
- 既有边界保持：二进制默认模式 NUL/换行均作记录分隔符、`-D` 仅校验兼容、
  `--help` 为 nsh 自有文本、递归按 nsh 目录顺序、缺失文件诊断文案不同、
  模式文件 4096 字节/8 模式、include/exclude 32 条、exclude-dir 8 条、分组
  分隔符 256 字节、exclude-from 4096 字节、行缓冲 64 KiB、`-o` 带上下文忽略
  上下文。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
