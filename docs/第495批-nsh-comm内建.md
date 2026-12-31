# 第 495 批：nsh 新增 `comm` 内建

## 问题

nsh 没有 `comm`，常见的集合交集/差集管道 `comm -12 sorted1 sorted2`、`comm -23 a b` 直接报 `comm: command not found`（退出码 127）。本批新增 `comm` 内建。

## 实现

- 新增 `apps/src/shell/comm.rs`（641 行、18423 B），`mod.rs` 注册 `mod comm`，`cmds.rs` 引入 `cmd_comm` 并注册 `("comm", cmd_comm)`。
- 两路输入流式比较：按 `lseek` 定位、`fs::IO_MAX`（4096 字节）分块扫描行边界，比较时 64 字节分块逐字节比对，输出时按 4096 字节拷贝，因此单行长度不设固定缓冲区上限（测试覆盖 4096 字节行）。
- 三列语义：仅文件 1、仅文件 2、两者共有；`-1`/`-2`/`-3`（可合并写成 `-12`、`-123`）隐藏对应列。列前分隔符按 GNU comm 规则为每个仍显示的更早列各输出一份：默认 TAB，故第 3 列默认两个 TAB，`--output-delimiter=:` 时第 3 列前缀为 `::`；隐藏第 1 列后第 2 列不再缩进、第 3 列只缩进一份。
- `--output-delimiter=STR`（也接受下一个参数作为 STR）支持 `\n \t \\ \0 \b \f \r \v` 及其他字符转义，允许空串与多字节穿；`--total` 追加统计行，按 GNU 行为无论是否有列被隐藏都输出全部三列计数（每个计数后跟分隔符，再输出 `total`）。
- 默认检查输入有序性（`--check-order`），发现当前行排在前一行之前时打印 `comm: file N is not in sorted order` 并以 1 结束；`--nocheck-order` 关闭检查。行内容相同但缺少尾换行时按相同行处理（与 GNU comm 一致）。
- 支持 `-` 作为标准输入（左或右一路），两路都为 `-` 报错并返回 1；所有选项在操作数前后均可识别，`--` 保护以 `-` 开头的文件名，单独 `-` 在操作数位置表示 stdin。
- 错误处理：缺操作数/多余操作数/两路同为 stdin 返回 1，未知短/长选项、带参数的布尔长选项、`--output-delimiter` 缺参数返回 2，均带用法行；文件不存在、目录、坏路径逐项诊断并返回 1（打开第二个操作数失败时关闭第一个）。
- 最多接受两个文件操作数；实现无堆分配，与前序内建一致。

## 验证

- `scripts/shell-exec-selftest.rs::test_shell_posix_495` 新增 46 项检查（1 项建文件准备 + 45 项 comm 用例），覆盖三列/各列隐藏与簇、输出分隔符（`=`、独立参数、空串、多字符、转义 TAB、隐藏列）、`--total` 与隐藏列组合、空文件/相同/不相交、无尾换行匹配、乱序（文件 1、文件 2、显式 `--check-order`、`--nocheck-order`）、stdin 左/右/双 stdin 报错、操作数后的选项、`--` 与 `-` 文件名、4096 字节长行相等/不等、全部操作数与选项错误。
- 反向对照（保留测试、去掉 `("comm", cmd_comm)` 注册）：`2581 checks, 45 failures`（45 项 comm 用例全部失败，绝大多数为 `comm: command not found` rc=127，两个接入 `wc -c` 的管道用例把 24 字节错误文本计入输出；日志 `/tmp/sel495_before.out`）。
- 修后 `shell-exec`：`2581 checks, 0 failures`（`/tmp/sel495.out`）；`shell-scan`：`196 checks, 0 failures`（`/tmp/scan495.out`）。
- nsh release 构建：`BUILD_RC=0`，`comm.rs` 无新增警告（仅剩 5 条既有未读赋值警告，`/tmp/nsh495_build.log`）。
- 全套宿主机用例：`MK_RC=0`，`180 PASS / 0 FAIL`（`/tmp/checkhost495.log`）。
- 上游 `upstream/main...HEAD` 为 `0 54`，`upstream/main` 无新提交（仍为 `4fb1634...`）。

## 已知边界

- 乱序诊断在推进到违规行时立即中止（已比较出的先前行已输出），与 GNU comm 的完整输出前缀可能略有差异；错误文案 `comm: file N is not in sorted order` 与 GNU 一致。
- 未实现长选项缩写匹配与 `--help`/`--version`。
- 本批无 UI 改动、未做 QEMU 截图；云主机未产出 EFI/ISO，提交无 GPG 签名。
