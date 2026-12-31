# 第 590 批：实现 grep -r/-R 递归搜索，修正 cut 诊断优先级与 tr 操作数转义

日期：2026-12-24

## 动机

1. 第 589 批重写 grep 后仍不支持目录递归，`grep -r pattern dir` 会把目录当普通文件打开失败，
   脚本中常见的递归检索无法使用。
2. `cut` 在选项组合同时携带多个错误时，GNU 会先完成全部选项解析并按固定优先级报错：
   单列表类型（解析时立即）→ 分隔符必须单字符 → 必须指定列表 → 分隔符只能用于字段 →
   `-s` 只能用于字段 → 最后才校验列表值/范围。原实现边解析边校验列表，导致 400 组随机差分中
   19 组诊断与 GNU 不一致。
3. `tr` 的操作数诊断直接输出原始字节；GNU 使用 quotearg shell-escape 风格（反斜杠、单引号
   加反斜杠转义，控制字符输出 `\n` 等命名或三位八进制），导致 780 组杂项差分中 10 组文案不同。

## 修改

`apps/src/shell/search.rs`（1116 行，MD5 `9eec41890c010dd2ce875757eeec0b87`）：

- 新增 `recursive` 标志及 `-r`、`-R`、`--recursive`、`--dereference-recursive` 解析。
- 新增 `grep_one_file` 统一单文件搜索/输出/错误处理；`grep_walk_dir` 基于 `dir_entry_at`
  做深度优先目录遍历，任意时刻只占用一个目录描述符，跳过 `.` 与 `..`，路径超限时诊断并置
  错误状态。
- 递归时目录内文件默认带文件名前缀（`-h` 关闭、`-H` 强制）；单个显式文件操作数仍不显示
  文件名，多操作数显示；`-l/-L/-c/-n/-m/-q/-i/-w/-x/-o` 全部可在递归路径生效。
- 无文件操作数的 `grep -r` 隐式搜索当前目录，显示名不带 `./`（与 GNU 的裸 `grep -r` 对齐）；
  显式 `.` 保留 `./` 前缀。

`apps/src/shell/cut.rs`（787 行，MD5 `373fa1fa446bf36e58c15c6aac4577ae`）：

- 解析选项时只记录 `list_val` 与 `mode`，不再立即 `parse_list`；全部选项解析完后按
  “必须指定列表 → 分隔符仅字段 → `-s` 仅字段”检查，最后再调用 `parse_list` 并报告列表值/
  范围错误。分隔符长度检查仍在遇到 `-d` 时立即执行，多个列表类型冲突也在解析时立即报错，
  与 GNU 诊断优先级一致。

`apps/src/shell/tr.rs`（905 行，MD5 `71ac4cb0802d813d37ccaf32a8f8c6e2`）：

- 新增 `put_quoted`，按 GNU quotearg shell-escape 风格输出操作数：外层单引号，`\` 写成
  `\\`，`'` 写成 `\'`，命名控制字符 `\a\b\t\n\v\f\r`，其余非可打印/高位字节输出
  三位八进制；替换所有 `extra operand`、`missing operand after` 诊断中的裸 `putb`。

`scripts/shell-exec-selftest.rs`（11443 行，MD5 `ffc5a9bc8bd5668bcaad0dae6e546731`）：
6458 → 6480 checks（+22）：grep -r/-R 递归 14 条（-h/-l/-c/-n/-q/单文件/多文件/缺失路径），
cut 诊断优先级 6 条，tr 操作数转义 2 条。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-590.log`）。
- grep：第 589 批随机差分 `/tmp/fuzz589_grep.py` 280 组仍为 0 差异；定向边界
  `/tmp/check589_grep2.py` 57 组 56 组一致，余 1 组为非法 ERE 诊断文案。
- grep 递归差分 `/tmp/check590_grep_r.py` 26 组：19 组逐字节一致；7 组差异中 5 组仅
  文件遍历顺序（GNU ext4 hash 顺序与 nsh 创建顺序不同，输出集合与退出码一致），2 组仅缺失
  文件诊断文案（GNU `No such file or directory`，nsh `cannot open file`）。
- cut 随机差分 `/tmp/fuzz585_cut.py`：400 组 0 差异。
- tr 杂项随机差分 `/tmp/fuzz586_misc.py`：780 组 0 差异。
- `shell-exec-selftest.sh`：6480 checks，0 failures（日志
  `/home/user/.novus-tools/shell-exec-590.log`）。
- `shell-scan-selftest.sh`：196 checks，0 failures。
- `make check-host`：180 PASS / 0 FAIL。
- `check_memcalls.py`：13/13；`check_proccalls.py`：46/46。

## 边界

- grep 递归输出顺序按目录项创建/遍历顺序，GNU 受底层文件系统 hash 顺序影响，二者集合一致但
  多文件同时命中时顺序可能不同；缺失文件诊断文案仍为 nsh 格式；`--include/--exclude`、
  符号链接循环检测、`-A/-B/-C` 上下文、`--color`、`-P` 尚未实现。
- cut/tr 其余既有边界未变：`sed --debug`、`head/tail -f`、`xargs -P >1` 仍未实现。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无 Windows junction/QEMU
  工具链，未产出 EFI/ISO 与 EFI md5，无 GPG 签名。
