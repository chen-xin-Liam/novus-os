# 第 491 批：nsh 新增 `tr` 内建

## 问题

nsh 已有 `cut`/`uniq`/`wc`/`grep` 等文本工具，但没有 `tr`：常见的
`echo hello | tr a-z A-Z`、`tr -d 0-9`、`tr -s '[:space:]'` 直接得到
`tr: command not found`（rc=127），无法做字节删除、压缩或字符集映射。

## 改法

新增 `apps/src/shell/tr.rs`（542 行，16128 B），`apps/src/shell/mod.rs` 注册
`mod tr;`，`apps/src/shell/cmds.rs` 引入 `cmd_tr` 并在 `BUILTINS` 注册
`("tr", cmd_tr)`。实现面向 POSIX C locale 的单字节域，无分配器并流式读写：

- 选项：`-c/--complement`、`-d/--delete`、`-s/--squeeze-repeats`、
  `-t/--truncate-set1`，支持短选项簇（`-cds`/`-cs`/`-dt`）与 `--`。
- SET 语法：普通字节、转义（`\a\b\f\n\r\t\v\\` 与 1–3 位八进制 `\ooo`）、
  区间 `a-z`（逆序报 GNU 风格错误）、字符类 `[:alpha:]`/`[:alnum:]`/`[:digit:]`/
  `[:lower:]`/`[:upper:]`/`[:space:]`/`[:blank:]`/`[:punct:]`/`[:cntrl:]`/
  `[:graph:]`/`[:print:]`/`[:xdigit:]`、等价类 `[=c=]`、重复构造
  `[c*]`/`[c*N]`（仅允许出现在 SET2，`[c*]` 在 SET2 按 SET1 长度展开）。
- 翻译：SET1 按序映射到 SET2，SET2 较短时默认用最后字节补齐；`-t` 截断 SET1
  到 SET2 长度，多出的 SET1 字节保持不变；`-c` 先对 SET1 取补集并按 0..255
  升序构造映射序列；SET2 为空时报错。
- 删除与压缩：`-d SET1` 删除 SET1（`-c` 时删除补集）；`-s SET1` 单操作数时
  压缩 SET1（`-c` 时压缩补集）中连续重复的同一字节；两操作数翻译时 `-s` 按
  SET2 压缩输出；`-ds SET1 SET2` 删除 SET1 后压缩 SET2（`-c` 只作用于 SET1）。
  压缩仅合并相邻相同字节，符合 GNU “repeated character in the last SET” 语义。
- 输入按 4 KiB 分块读取、输出按 4 KiB 分块写出，支持 NUL 字节与任意大输入；
  `-d` 与 `-t` 组合、缺操作数、多余操作数和未知选项均有诊断与 usage。
- 错误约定：选项错误 rc=2；操作数/集合/范围错误 rc=1；诊断写入输出 sink。

## 用例（`scripts/shell-exec-selftest.rs`，+71 行，5605 行，299966 B）

新增 `test_shell_posix_491` 共 52 组：大小写映射、SET2 补齐末字节、`-t` 截断、
长选项 `--truncate-set1`、`-d`/`--delete`/区间删除、单操作数 `-s` 与长选项
`--squeeze-repeats`、翻译加压缩、补集压缩/删除/翻译、`-ds`、`-cds`、字符类
lower/upper/digit/alnum/space/punct/xdigit、八进制区间与 `\n`/`\\`/`\t` 转义、
NUL 翻译与删除、`[x*]`/`[x*2]` 重复、`[=a=]` 等价类、`-- -` 字面短横线、空行、
逆序区间、字符类作为区间端点、非法字符类、SET1 中出现 `[c*]`、空 SET2、
缺操作数（`tr`/`tr -s`/`tr abc`/`tr -ds abc`）、多余操作数、`-d` 多余操作数、
未知短/长选项、`-d` 与 `-t` 冲突。

## 证据

- 反向对照（保留新测试，移除 `mod.rs`/`cmds.rs` 的 `tr` 注册）：
  `[SHELL-EXEC-TEST] 2387 checks, 52 failures`，新增用例全部为
  `tr: command not found`（rc=127），日志 `/tmp/sel491_before.out`。
- 修后：`[SHELL-EXEC-TEST] 2387 checks, 0 failures`（`/tmp/sel491.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan491.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`，本批新增代码
  无编译警告（`/tmp/nsh491_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，
  **180 PASS / 0 FAIL**（`/tmp/checkhost491.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 50`，上游
  main 无新提交（`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- 未实现平移表（squash 多对一）等 GNU 高级扩展；重复构造仅允许在 SET2；
  字符域按单字节处理，不做 UTF-8 多字节字符映射。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，
  无 EFI md5；提交无 GPG 签名。
- 待办清单 1)、2)、3)、5)、6) 本批未动。
