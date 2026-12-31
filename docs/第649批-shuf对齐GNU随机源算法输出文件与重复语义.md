# 第 649 批：shuf 对齐 GNU 完整帮助、随机源算法、输出文件与重复语义

## 上游同步

- 开工执行 `git fetch upstream main`，`upstream/main=ba89a0142e645b816d8af1c289f6a46c106ee544`，`git rev-list --count HEAD..upstream/main` 为 `0`，无需合并。
- 起点 HEAD 为第 648 批提交 `6be3cd75508869b49e00bf60709886ffdcc01cd2`，工作树干净。

## 本批方向

上一批完成 `pr` 的 GNU 8.32 对齐后，本批选取同属 coreutils 文本工具的 `shuf`：原实现虽支持 `-e/-i/-n/-z/-r/--random-source`，但缺少 GNU 的 `-o/--output`，帮助仍是简化版，随机源仅把前 64 字节混入 xorshift 状态，且用逆向 Fisher-Yates 与取模，导致固定 `--random-source` 无法复现 GNU 排列，重复/计数/范围解析的诊断也有偏差。对照源码为 GNU coreutils 8.32 的 `shuf.c`、`randint.c`、`randperm.c`、`randread.c`，并逐项与系统 `/usr/bin/shuf`（`LC_ALL=C`）差分验证。

## 修改内容

### `apps/src/shell/shuf.rs`（632 → 1155 行，MD5 `c5266c0fb038a2fe25eac44e88b3815a`）

- **完整 GNU 帮助**：`SHUF_HELP` 替换为 GNU 8.32 原文帮助（1101 字节，MD5 `31b2f6486b9325f2861043b69ba3f384`），包含 `-o/--output`、`-r/--repeat`、stdin/必选参数提示和 GNU 页脚。
- **随机源算法对齐 GNU**：
  - 移植 `randread` 的按字节顺序读取：命名随机源不再只取前 64 字节，而是按需流式读取，支持任意长度 seed 文件；读到 EOF 输出 GNU 风格 `shuf: '<file>': end of file`，读取失败输出 `shuf: '<file>': read error`。
  - 移植 `randint_genmax` / `randint_choose`：保留 `randnum/randmax` 缓冲，按 GNU 的拒绝采样、回填和拼接字节逻辑生成 `0..choices-1`。
  - 移植 `randperm_new` 的排列方式：`PERM` 置 `0..n-1` 后按 `j = i + choose(n-i); swap(i,j)` 前向 Fisher-Yates，只生成前 `ahead_lines` 项；`-r` 重复抽样直接逐次 `choose(range/count)`，与 GNU 消耗随机字节的顺序一致。
  - 没有命名随机源时，用本地 xorshift64* 字节流喂给同一套算法，保持 nsh 无 `/dev/urandom` 依赖。
  - 随机源打开时机对齐 GNU：`-r` 即使 `-n 0` 也验证命名随机源；非重复且 `ahead==0` 时跳过打开（如空 `-e`、`-i 3-2`、`-n 0` 不因缺失 `--random-source` 报错）。
- **新增 `-o/--output=FILE`**：支持短选项贴写/分写与长选项 `=`/分写，写入后关闭并检查写入状态；重复相同输出名允许、不同输出名报 `shuf: multiple output files specified`；先按 GNU 时机打开/截断目标文件，目录、父目录不存在、空路径等错误带 GNU 风格诊断。
- **重复与计数选项对齐**：
  - `-r` 与 `-n` 组合按 GNU `write_random_lines` / `write_random_numbers` 语义采样（含 `-z` 分隔符）；`-r -n 0` 不读取输入、不计算随机数，仍创建/截断 `-o` 文件；无输入且 `-n > 0` 报 `shuf: no lines to repeat`。
  - 重复 `-n` 取最小值（GNU `MIN(head_lines, argval)`）；`-n` 接受前导空白与 `+` 号；溢出值按 GNU `xstrtoumax` 的 `LONGINT_OVERFLOW` 行为静默忽略。
  - `-n 0` 在输入准备阶段直接跳过文件打开（`shuf -n 0 /nonexistent` 返回 0），但仍校验选项和创建 `-o` 输出。
- **范围解析与诊断对齐**：
  - 按 GNU `strchr(optarg,'-')` 取首个连字符并分别解析两端，`-i 5-2/1-/1-2-3/` 等报错引用对应片段；数值溢出追加 `: Value too large for defined data type`。
  - 使用 GNU 的无符号回绕计数判定：`(lo <= hi) == (count == 0)`；因此 `-i 3-2` 被接受且输出为空，`-i 0-18446744073709551615` 报非法范围。
  - 多次 `-i` 报 `shuf: multiple -i options specified`；`-e` 与 `-i` 互斥报 `cannot combine -e and -i options` 并附 `Try` 行；`-i` 带操作数与非 `-e` 多操作数统一报 GNU 风格 `extra operand '<arg>'`。
  - `-i` 非重复模式改存排列下标而非数字文本，`PERM` 容量提高到 65536（`RANGE_CAP`），`-i 1-5000 -n 3` 等无需把 5000 个数值塞进 64 KiB 行文本区；`-r` 范围模式完全按下标偏移计算结果，不受数组容量限制（如 `-i 100-1000000 -r -n 2`）。
- **其他修正**：`-o`/`--input-range` 缺失参数诊断优先于重复 `-i` 检查；空路径输入/输出不再被规范化成当前目录而误报 `Is a directory`，改为 GNU 的 `'': No such file or directory`；错误消息中的文件名按 GNU `quotef`/`quote` 规则选择裸写、单引号或双引号。

### `scripts/shell-exec-selftest.rs`（19019 → 19127 行，MD5 `5bf11c3f3df8ed4cd9eda2d531d8523b`）

- 更新第 617 批 `shuf617.seed_exact` 的期望为 GNU 8.32 新算法结果 `b a c d`。
- 新增 `test_shell_posix_649_shuf_gnu_parity`（53 条断言），覆盖：1101 字节帮助与页脚、固定种子下的 echo/range/file/partial/-n/重复 -n/计数溢出、one-byte 种子、`-r` 行与范围采样、超大范围重复采样与 EOF、`-i 1-5000 -n 3`、`-z`、范围回绕空集、随机源缺失/EOF/引号诊断、范围非法/溢出/多 `-i`/缺参/互斥/多余操作数、无行可重复、`-r -n 0` 随机源校验、`-o` 文件输出/贴写/长选项/截断/重复同名/多输出/目录/父目录缺失/空路径、`-n 0` 跳过不存在输入并创建空输出文件、空 `-e` 缺随机源仍成功、`--output` 缺参。

## 验证

- 探针重建：`bash /home/user/.novus-tools/rebuild_probe.sh`，exit=0。
- GNU 差分：
  - 150 组随机种子/模式/选项组合（seed 8–120 字节、echo/range/file、`-n/-r/-z`）与系统 `/usr/bin/shuf` 逐字节比较：150/150 一致。
  - 85 项选项与诊断边界矩阵：除 `--version`（有意保留 nsh 品牌串）及未指定 seed 的随机排列不可逐字比较外全部一致；范围解析、重复 `-n`、溢出、`-o`、空集、EOF 引用、缺失参数顺序等均与 GNU 相同。
  - 20 项 `-o` 文件内容/截断/长选项/大范围重复采样检查：文件内容和返回码与 GNU 一致（nsh 单一 sink 下 stderr 与 stdout 顺序与 bash 分离流不同，属既有管线模型差异）。
- `scripts/shell-exec-selftest.sh`：10019 checks，0 failures（基线 9966，新增 53）。
- `scripts/shell-scan-selftest.sh`：196 checks，0 failures。
- `nsh` release 构建：exit=0，仅既有 5 条 lib warning（`cmds.rs`/`parse.rs`），日志 `/tmp/build649.log`。
- `make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`：exit=0，`out/ci/host/report.json` `ok=true`，181/181 PASS。
- `python3 scripts/check_memcalls.py`：13/13；`python3 scripts/check_proccalls.py`：46/46。
- 本批无 UI 改动，无需 QEMU 截图；Linux 云主机不具备 Windows 构建脚本、EFI/ISO、EFI md5 与 GPG 签名验证条件，未做对应验证。

## 已知边界

- `shuf --version` 仍输出 nsh 品牌串 `shuf (Novus OS nsh) 1.0`（保留项目统一约定）。
- `shuf -r` 未指定 `-n` 时 GNU 会无限输出，nsh 同步 sink 无法安全处理无界输出，仍明确报 `--repeat requires --head-count on Novus nsh`；带 `-n` 的 `-r` 已与 GNU 对齐。
- 行输入仍受 64 KiB 静态 arena、4096 行上限约束；`-i` 非重复模式的排列表上限为 65536 个索引（`-r` 范围模式无此上限），无堆分配。
- 目录作为普通输入或命名随机源时，nsh 目前报 `<name>: Is a directory`，未逐字复刻 GNU 的 `read error: Is a directory`（含引号格式）；普通文件缺失、权限、EOF、写错误诊断已对齐。
- nsh 管线 stdout/stderr 同为单一 sink，管道中错误诊断会与标准输出合流，与 GNU 分离流的呈现顺序不同。