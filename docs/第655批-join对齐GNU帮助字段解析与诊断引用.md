# 第 655 批：join 对齐 GNU coreutils 8.32 帮助、长选项、字段号解析与诊断引用

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 654 批提交 `7d7763267965f15d38cd7d06093fecd20813e34a`，工作树干净。

## 本批方向

本机 `/usr/bin/join` 属于 GNU coreutils 8.32。既有 `join` 的基础连接逻辑已可处理常见等值连接，但与 GNU 的选项层、字段号解析、`-o auto` 组合、诊断引用和路径处理存在差异：帮助缺少 GNU 帮助页脚；长选项未按 GNU 声明顺序排列，缩写歧义候选顺序不一致；字段号不接受前导空白、`+`、前导零与小数溢出饱和；缺少重复 `-1`/`-2` 冲突诊断；`-o auto` 不能与显式字段混用；非法字段号、缺失操作数、额外操作数以及文件打开失败的引用方式与 GNU 不一致；空文件名、字面 `~` 路径和父路径错误分类不准确。本批按 GNU coreutils 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/join.rs`（1433 → 1512 行，MD5 `4f43f21302baffb5dce1ba5d6183b996`）

- **完整 GNU 帮助页脚**：`JOIN_HELP_USAGE` 末尾补齐空行及 C locale 帮助页脚：`GNU coreutils online help: <https://www.gnu.org/software/coreutils/>`、`Report any translation bugs to <https://translationproject.org/team/>`、`Full documentation <https://www.gnu.org/software/coreutils/join>`、`or available locally via: info '(coreutils) join invocation'`。规范化（GNU 去掉 `/usr/bin/` 前缀、`LC_ALL=C`）后帮助 2436 字节、MD5 `4fca002c6d5087eb1e9baff57b61f69b`，逐字节一致。
- **长选项声明顺序**：`JOIN_LONG_OPTS` 重排为 GNU 顺序 `ignore-case, check-order, nocheck-order, zero-terminated, header, help, version`，并更新分发分支；修复 `--=` 与 `--=x` 歧义候选顺序（`--h`/`--he=1` 为 `'--header' '--help'`）。
- **字段号解析对齐 `strtoumax`**：`parse_field_num` 接受前导 C 空白（空格/TAB/换行/VT/FF/CR）和可选 `+`，接受前导零，拒绝 `-`/负号/`++`/`0x`/尾随空白/零值；十进制溢出饱和到 `usize::MAX`（GNU 对 `-j 18446744073709551616` 接受并按超大字段处理，`join -j huge u v` 输出 ` a 1 a x\n`；`join -1 huge u v` 无输出 rc0；`-o 1.huge` 输出空字段换行）。`-1`/`-2`/`-j`/`-a`/`-v` 全部复用该解析；`-a`/`-v` 现接受 `+1`、`' 1'`、`$'\n1'`、`01`，超大值仍报无效字段号。
- **重复 `-1`/`-2` 冲突检测**：重复 `-1` 或 `-2` 且值不同时报告 `join: incompatible join fields old, new`（相同值允许）；与 `-j` 的冲突检查保持并发消息顺序一致。
- **`-o auto` 混合语义**：GNU 接受 `-o auto` 与显式字段列表任意混用，显式字段优先；重复 `-o auto` 允许；`-o auto,1.2` 仍报 `invalid file number in field spec: 'auto'`。实现为 `parse_format_arg` 对单独 `auto` 只置 `auto_fmt=true`，`cmd_join` 仅在 `auto_fmt && nspecs == 0` 时调用 `build_auto`，否则清除 `auto_fmt` 并保留显式 specs。
- **诊断引用规则**：
  - 新增/复用 GNU `quote()` 风格 `put_quoted`：用于 `invalid field number`、`invalid file number in field spec`、`invalid field specifier`、`missing operand after`（均输出单引号并转义 `\n`/`\t`/`\\`/`\'`/控制字节 `\ooo`）。
  - 额外操作数 `extra operand` 改用 `super::cut::put_filename_always`（GNU `quoteaf` 始终 shell-escape）：安全名 `'x'`，换行 `'a'$'\n''b'`，单引号 `"a'b"`，控制字符 `'a'$'\001''b'`。
  - 文件缺失/打开诊断改用 `super::cut::put_filename`（GNU `quotef`）：安全名裸写，换行/制表/控制字符 `$''` 分段，单引号双引号形式，冒号/`~` 等特殊字符引用与 GNU 一致。
- **文件路径与打开诊断**：
  - 新增 `file_diag`、`abs_join_path`、`open_parent_error`。
  - 空文件操作数改为 `join: '': No such file or directory`（修复此前误报 `Is a directory`）；带引号的 `'~'`/`'~/x'` 不再被 `Shell::abs_path` 展开为 HOME，而是按字面相对路径处理（`abs_join_path` 对首字节 `~` 加 `./` 前缀），存在字面 `~/x` 时正常比较输出 `a 9 1`，缺失时报 `join: '~/missing': No such file or directory`。
  - 缺失目标按父路径分类：父路径是普通文件时报 `Not a directory`，父路径缺失时报 `No such file or directory`；权限打开失败仍报 `Permission denied` 并使用 `quotef`；目录仍报 `join: read error: Is a directory`。
  - `abs_join_path` 返回 0 时报告 `File name too long`（shell 参数超过 255 字节会先在 shell 层报 `nsh: argument too long (max 255 bytes)`，长路径错误主要作为代码路径保留）。

### `scripts/shell-exec-selftest.rs`（19696 → 19947 行，MD5 `f7c900b49a8496a3e6d62c5fedc6d8d0`）

- 调用处新增 `test_shell_posix_655_join_gnu_parity(&mut h);`。
- 文件末尾新增 `test_shell_posix_655_join_gnu_parity`（80 条 `expect_out` 断言，含 setup），覆盖：帮助 MD5/2436 字节/尾行/翻译报告行/`--hel` 缩写/操作数后 `--help`；`--h`/`--he=1`/`--=`/`--=x` 歧义候选顺序；`--v`/`--version` 品牌串；`+1`/空白/TAB/换行加号/前导零/负数/`++1`/尾随空白/0x/空字段号；`-j` 与 `-1` 溢出饱和、`-o 1.+2`、`-o 1.溢出`；`-a`/`-v` 接受 `+1`/空白/换行/01 且超大值拒绝；重复 `-1`/`-2` 冲突与相同值、`-1 2 -j 2` 兼容及冲突顺序；`-o auto` 重复/前后混合/其他字段/`auto,1.2`；特殊字符字段号/`-o`/缺失操作数/额外操作数/缺失文件 quoting；空文件操作数；父路径普通文件/缺失；目录；字面 `~/x` 成功与 `~/missing` 失败。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/join` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，stderr 合并 stdout）：
  - 702 组数据/选项矩阵：`data total 702 diffs 0`，逐字节一致。
  - 700 组随机数据/选项 fuzz：`rand total 700 diffs 0`，逐字节一致。
  - 68 项选项/帮助/源诊断矩阵：`newopts total 68 diffs 0`，逐字节一致。
  - 28 项路径/引用/打开错误矩阵：`paths total 28 diffs 0`，逐字节一致。
- `scripts/shell-exec-selftest.sh`：10366 checks，0 failures（基线 10286，新增 80）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/build655.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `join --version` 保留 nsh 品牌串 `join (Novus OS nsh) 1.0`（项目统一约定），未复制 GNU coreutils 版权长横幅。
- nsh VFS 的 `path::normalize` 会折叠尾斜杠、`.` 与 `..`：`join /tmp/j1/ /tmp/j1` 当前成功，而 GNU 报 `join: /tmp/j1/: Not a directory`；该归一化边界与第 650 批 `fmt` 同类，未纳入本批修复。
- 文件打开诊断按父路径区分 `No such file or directory`、`Not a directory` 与 `Permission denied`；VFS 不暴露其余 errno，无法进一步细分。
- 单参数长度受 nsh shell 层 255 字节上限约束，超长路径的 `File name too long` 分支主要保留为代码路径。