# 第 656 批：truncate 对齐 GNU coreutils 8.32 帮助、SIZE 解析、溢出与路径诊断

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 655 批提交 `fae5c66c8e146be1ade572afea003c19a7fb40cd`，工作树干净。

## 本批方向

本机 `/usr/bin/truncate` 属于 GNU coreutils 8.32。既有 `truncate` 的设置/增减/取整/引用文件与 `-c`/`-o` 基础逻辑可用，但选项层与 GNU 仍有明显差异：帮助缺少 GNU 完整说明与页脚；长选项未按 GNU 声明顺序收集，空前缀 `--=`/`--=x` 歧义处理错误；SIZE 校验顺序晚于“缺失文件操作数”，`--reference` 与绝对 `--size` 冲突晚于引用文件 `stat`；数值仅接受空格/TAB 前导，且 `+` 加法按 `u64` 溢出而不是 `off_t`/`INT64_MAX` 溢出；打开、`stat`、溢出诊断未使用 GNU `quoteaf()` 引用；路径经 `Shell::abs_path`/`path::normalize` 归一化，导致尾斜杠、`.`/`..` 与非目录父路径的错误分类和 GNU 不一致。本批按 GNU coreutils 8.32 逐项对齐。

## 修改内容

### `apps/src/shell/truncate.rs`（428 → 695 行，MD5 `b61ba8c127ae048ba3afb60e9390f283`）

- **完整 GNU 帮助与长选项**：
  - `TRUNC_HELP` 替换为完整 GNU 帮助（规范化 `/usr/bin/truncate`→`truncate`、`LC_ALL=C` 后 1390 字节，MD5 `88e050eb26628dfc36834d89744a5ed2`，逐字节一致），补齐 Mandatory arguments、`--io-blocks`/`--no-create`/`--reference`/`--size` 说明、在线帮助、翻译报告与 info 页脚。
  - `TRUNC_LONG` 按 GNU 声明顺序排列 `no-create, io-blocks, reference, size, help, version`；空前缀 `--=` 与 `--=x` 输出完整歧义候选 `'--no-create' '--io-blocks' '--reference' '--size' '--help' '--version'`；未知长选项保留原始参数体（含 `=值`）；`--help=1`、`--no-create=1` 正确报“不接受参数”；`--size`/`--reference` 缺参文案对齐 GNU。
- **诊断引用**：
  - 新增 `invalid_number`、`overflow_number`，复用 `super::cut::quote_to` 实现 GNU `quote()`：`truncate: Invalid number: '...'`，控制字符与换行按 GNU 单引号转义。
  - 文件名诊断（`cannot open ... for writing`、`cannot stat`、`overflow extending size of file`、`failed to truncate ... at N bytes`）统一使用 `super::cut::put_filename_always` 实现 GNU `quoteaf()` 始终引用：安全名 `'f'`，单引号路径 `"ap'f"`，换行/控制字符分段 `'a'$'\n''b'`、`'ct'$'\001''f'`。
  - `errno_text` 扩展 `EACCES`/`EFBIG`/`ENAMETOOLONG`/`ENOSPC`/`EROFS`/`EOVERFLOW`/`EIO` 等文案。
- **SIZE 解析与算术上限**：
  - `parse_size` 前导空白及运算符后空白改为完整 C `isspace` 集合（空格与 `\t`/`\n`/`\v`/`\f`/`\r`）；保留原有后缀校验优先于数字溢出的顺序；`/0`、`%0` 在解析阶段报 `truncate: division by zero`。
  - 正数/加法上限为 `INT64_MAX`；`Mode::Sub` 允许 `2^63`（`-9223372036854775808` 合法并按饱和减降至 0）；`9223372036854775808`、`+9223372036854775808`、`-9223372036854775809` 均报 `Value too large for defined data type`。`-o` 乘 4096 后同样做上限检查。
  - 修复验证中发现的溢出漏判：`apply_size` 的 `Mode::Add` 与 `Mode::RoundUp` 原先只检查 `u64` 溢出，`cur=5 + INT64_MAX` 仍在 `u64` 范围内而进入 `ftruncate`，在宿主探针触发 `Vec::resize` capacity overflow；现显式 `.filter(|&v| v <= i64::MAX as u64)`，超限返回 `ApplyErr::Overflow`，输出 `truncate: overflow extending size of file <quoteaf>` 且 rc=1、文件保持原大小。
- **校验顺序**：
  - 顺序调整为：无 `--size` 且无 `--reference` → 解析 SIZE（含非法数字/除零/上限）→ `--reference` 与绝对（非相对）`--size` 冲突 → 缺失文件操作数 → 引用文件路径与 `stat` → 逐文件打开处理。
  - 修复 `truncate --size=` 无文件时先报 `Invalid number: ''`、`-s /0` 先报除零、`-r /nope -s 3` 先报相对 size 冲突、`-c -r /nope f` 仍检查引用文件等顺序行为。
- **逐文件语义与路径错误分类**：
  - 新增 `abs_trunc_path`：空操作数返回 `ENOENT`；不展开 `~`/`HOME`、不调用 `path::normalize`，保留原始路径的尾斜杠与 `.`/`..`（相对路径拼接 `shell.cwd`，首字节 `~` 按字面文件名处理）。
  - 新增 `lexical_path_error(path, mode)`：按路径分量逐级 `fs::stat` 前缀；中间普通组件缺失报 `No such file or directory`、非目录报 `Not a directory`；尾斜杠对普通文件在创建模式报 `Is a directory`，在 `-c`/引用模式报 `Not a directory`，缺失目标尾斜杠在创建模式报 `Is a directory`、`-c`/引用模式报 `No such file or directory`；`f/.`、`f/..` 经非目录父组件检测为 `Not a directory`。
  - 逐文件流程：`abs_trunc_path` → `lexical_path_error` → `openat`（`-c` 仅 `O_WRONLY`，不加 `O_CREAT`；`ENOENT` 静默跳过；其它 errno 输出 `cannot open ... for writing: ...` 并 rc=1；默认 `O_WRONLY | O_CREAT`）→ `fs::fstat` 取当前大小 → 按 reference/绝对/相对 size 计算目标 → `ftruncate`，失败输出 `truncate: failed to truncate <quoteaf> at <target> bytes: <errno>`。

### `scripts/shell-exec-selftest.rs`（19947 → 20141 行，MD5 `1974e355ef79db027519df14c279392f`）

- 调用处新增 `test_shell_posix_656_truncate_gnu_parity(&mut h);`。
- 文件末尾新增 `test_shell_posix_656_truncate_gnu_parity`（61 条 `expect_out` 断言含 setup，总计比基线多 61 checks），覆盖：帮助 MD5/1390 字节/尾行/翻译报告行/`--hel` 缩写/操作数后 `--help`；`--v`/`--version` 品牌串；`--=`/`--=x` 歧义候选顺序；`--bogus=1`、`--help=1`、`--no-create=1`；`-s`/`--size` 缺参；`--size=` 空值；`/0`、`%0` 除零；正负边界 `+2^63`/`2^63`/`-2^63-1` 拒绝与 `-2^63` 接受；相对 size 冲突、引用缺失（含 `-c`）；三种 `+INT64_MAX` 加法溢出（普通/引用/跳过缺失文件）；完整 C `isspace` 前导（TAB/CR/VT/FF/换行加号）；换行非法数字引用；长选项 `--no-create --size`、`--size`、`--io-blocks`、`--reference`；尾斜杠普通文件/缺失目标在创建与 `-c` 模式的差异；`f/.`、`f/..`、普通父文件、缺失父目录、空操作数、`-c` 静默跳过；换行/单引号/控制字符的 `cannot open`、`cannot stat`、`overflow extending size` 引用；字面 `~` 创建与作为 `--reference` 读取。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分（探针对照本机 `/usr/bin/truncate` GNU coreutils 8.32，`LC_ALL=C`、清空 `LANGUAGE`，stderr 合并 stdout，检查 `RC`、文件存在性、字节数与 `cksum`）：
  - 数值矩阵 236 项：`num total 236 diffs 0`。
  - 路径/引用矩阵 59 项：`paths total 59 diffs 0`。
  - 选项矩阵 80 项：`opts total 80 diffs 2`，仅剩 `--v` 与 `--ve` 两项版本品牌横幅差异（nsh 统一品牌串 vs GNU coreutils 长版权横幅），属已知边界；此前 3 项 `+INT64_MAX` 宿主探针 capacity overflow 已修复并一致。
- `scripts/shell-exec-selftest.sh`：10427 checks，0 failures（基线 10366）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`dot`/`ifs_len`/`in_word`/`item_len`/`on`），日志 `/tmp/nsh_build_656.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `truncate --version`（及 `--v` 等唯一前缀）保留 nsh 品牌串 `truncate (Novus OS nsh) 1.0`（项目统一约定），不复制 GNU coreutils 长版权横幅。
- `--reference` 指向目录时，nsh VFS 目录 `st_size=0`，而宿主 overlay 文件系统对目录的 `stat`/`truncate` 呈现环境相关元数据（`/tmp` 与 `/home/user/work` 行为不同）；该目录引用场景已从路径差分矩阵排除，非本批目标。
- nsh VFS 不暴露完整 `errno`，除已分类的缺失/非目录/目录/权限/超长/空间不足/只读/溢出/EIO 外无法进一步细分；路径解析仍由 VFS 层完成，符号链接等宿主差异不在本批覆盖范围。
- nsh shell 对带引号的 `~` 重定向/部分内建仍会展开 HOME，测试字面 `~` 文件以 `./~` 检查；`truncate` 自身路径解析已按字面处理。
- 单参数长度受 nsh shell 层 255 字节上限约束，超长路径 `File name too long` 分支主要作为代码路径保留。