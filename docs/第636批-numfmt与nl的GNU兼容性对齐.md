# 第 636 批：`numfmt` GNU coreutils 兼容性对齐 + `nl --help` 原文同步

日期：2026-12-27

## 上游同步

开工执行 `git fetch upstream main`，`upstream/main` 从 `1f09352`（第 635 批记录的基线）前进到 `5bff4cb13060d5f7e6c8fd6549dc6dad1f27db85`，`git rev-list --left-right --count upstream/main...HEAD` 为 `10 198`。合入的 10 个提交包括：`Merge pull request #78`（acceptance-batch3）、`fix(kernel): provide installer stubs so trimmed builds link; close 30 checklist items`、`Merge pull request #77`（ref-drivers-wave2）、`Merge pull request #76`（drivers-contract-hygiene）、两批 `docs(acceptance)`（累计关闭 30+ 清单项）、`feat(ref-net)` e1000 网卡驱动、`feat(ref-bus-irq)` PCI + IO APIC 驱动、`fix(ci)` driver layout 契约、Issue/PR 模板。

`git merge --no-ff upstream/main` 仅一处冲突：`tests/unit/driver-layout.sh` 中 `-path 'drivers/reference'` 的引号写法差异，保留带引号版本解决，merge 提交 `b550075`（`merge upstream/main into fix/nightly-bugfixes (batch 636 sync)`）。合并后工作区干净。

## 本批方向

coreutils 命令覆盖已较完整（`ls/cat/wc/od/pr/sed/sort/join/sha*/base*/cal/dircolors/file/xxd/host/strings/shred/patch/sync/numfmt/...` 均已存在）。本轮不新增命令，而是**用探针矩阵对既有命令做 GNU 逐字节差分，修真实不符项**。

被否决的候选：`nproc/uptime/chmod/mkfifo` 需要新增内核 syscall（`SVC_OP_MAX`、`g_svc_ops`、`trap.c` 三处 + `scripts/check_svc_abi.py`），成本高、风险大；`ptx/hexdump/colrm` 本机无 GNU 参考二进制，无法差分。

## 修改内容

### 1. `apps/src/shell/numfmt.rs`（885 → 1149 行，MD5 `52cc2baa4d56b7e47688f60b8604bb93`）

以 GNU coreutils 8.32 `numfmt.c` 为参考逐项对齐，共 14 类真实差异（全部经差分确认 GNU 行为）：

1. **后缀诊断分类**：GNU 先校验后缀字符是否为合法单位（`valid_suffix`），再判断是否启用缩放。因此 `1x` 报 `invalid suffix in input: '1x'`，而 `1K`（未给 `--from`）才报 `rejecting suffix in input: '1K' (consider using --from)`。此前一律报后者。
2. **`NumErr` 诊断枚举重写**：`Invalid / RejectSuffix / Suffix / Trail(off) / MissingI / TooLarge`，`report_err` 逐分支输出 GNU 原文；`--from=iec` 遇 `1Ki` 报 `invalid suffix in input '1Ki': 'i'`（引号内不带冒号）、`--from=iec-i` 缺 `i` 报 `missing 'i' suffix in input: '1K' (e.g Ki/Mi/Gi)`、溢出报 `value too large to be converted: '<tok>'`。
3. **非法枚举值诊断**：`--from/--to/--round/--invalid` 非法值统一为 `invalid argument '<v>' for '--X'` + `Valid arguments are:` 列表 + `Try 'numfmt --help' for more information.`（`--from` 五项含 `auto`，`--to` 四项不含 `auto`，`--round` 五项，`--invalid` 四项）。
4. **`--from-unit/--to-unit` 单位后缀**：接受 `K/M/G/T/P/E/Z/Y`（`K`=1000、`Ki`=1024），裸后缀按 1 个单位（`--to-unit=K` = 1000）；非法报 `invalid unit size: '<v>'`。
5. **`--padding`/`--header`**：0 为非法；诊断带原值（`invalid padding value '0'` / `invalid header value '0'`）。
6. **`--field` 支持 cut(1) 风格区间**：`N`、`N-`、`N-M`、`-M`、`-`（全部字段），多区间逗号分隔；三种诊断 `invalid field value '<v>'`、`fields are numbered from 1`、`invalid decreasing range`，均带 `Try` 行。
7. **`--header` 只作用于 stdin 前 N 行**：此前 header 跳过逻辑错误地也作用在命令行操作数上（`numfmt --header 1K` 会原样输出），现在操作数照常转换并报错，与 GNU 一致。
8. **`--grouping` 在 C locale 不分组**：Novus 恒为 C locale，千分位分隔符为空，GNU 在 `LC_ALL=C` 下亦不插入逗号；选项保留接受以免脚本失效，实际输出不分组。
9. **空格分隔参数形式**：`--field/--from/--to/--round/--suffix/--padding/--invalid/--from-unit/--to-unit` 均支持 `--opt VALUE` 形式，缺参报 `option '--X' requires an argument` + `Try` 行。
10. **未知选项/非法短选项**补 `Try 'numfmt --help' for more information.`。
11. **`-d` 附加参数**：`-dX` 任意长度，非单字符报 `the delimiter must be a single character`（此前 `-d=:` 被当成未知短选项）。
12. **`-d ''` / `--delimiter=`** 接受空分隔符。
13. **`--to-unit` 无 `--to` 时**按原值输出不报错。
14. **选项循环整体重写**，`--` 终止、操作数上限（64）、`--help/--version` 优先级与 GNU 一致。

### 2. `apps/src/shell/nl.rs`（917 行，MD5 `f705dc61008cab975afe1efceb891d21`）

`NL_HELP` 常量替换为 GNU coreutils 8.32 `nl --help` 原文（argv0 为 `nl` 时 1909 字节），修正三处差异：缺失的 `Mandatory arguments to long options are mandatory for short options too.` 段、`-d` 说明应为 `use CC for logical page delimiters`、短选项说明列宽多一个空格；同时补齐末尾 `Default options are: ...`、`CC` 说明段、`STYLE`/`FORMAT` 列表与 GNU 链接四行。

### 3. `scripts/shell-exec-selftest.rs`（15931 → 16048 行，MD5 `45b0b132ea6442de7b90e3ac18a57771`）

新增 `test_shell_posix_636_numfmt_nl_gnu_parity`，**52 项** `numfmt.*` / `nl.*` 用例，全部期望值取自 GNU coreutils 实际输出并与 nsh 逐字节比对通过：

- `numfmt`（38 项）：单位缩放（`--to=si/iec/iec-i`、`--from=si/iec/iec-i/auto`）、`--from-unit`/`--to-unit`（含裸 `K`）、`--padding`、`--suffix`、`--grouping`、`--header`/`--header=`（含操作数与 stdin 两种作用域）、`--field`（`2`、`2-`、`-2`、`-d : --field=2-`）、`--invalid` 四模式、`--round` 各模式、非法参数诊断（`--from=bogus`、`--padding=0`、`--header=0`、`--field=0`、`--field=3-2`、`--from-unit=1kB`、`--bogus`、`-Q`）、stdin 三例（`--to=iec`、`--header=2`、`-z`、`-d : --field=2`）。
- `nl`（14 项）：`--help` 全文、`-ba/-bt/-bn/-bp[A-Z]`、`-nln/-nrn/-nrz`、`-w3`/`-w 4`、`-s ::`、`-v0 -i2`、`-l2`、`-p` 重置、以及 3 项 VFS 文件操作数（`nl FILE`、`nl -ba FILE`、`nl -bt -bn FILE`）。

同时修正第 619 批中 4 项按旧实现写下的期望值（现按 GNU 实测）：`--grouping` 在 C locale 不分组；未知长选项与非法短选项补 `Try` 行；`--padding=0` 诊断带原值 `'0'`。

## 验证

- 上游同步：`upstream/main=5bff4cb13060d5f7e6c8fd6549dc6dad1f27db85`，merge 提交 `b550075`，冲突仅 `tests/unit/driver-layout.sh` 一行引号写法。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`numfmt.rs`/`nl.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-636.log`）。
- GNU 差分矩阵（探针 `/home/user/.novus-tools/novus-probe`，参考侧 `LC_ALL=C`，stdout+stderr+rc 逐字节比较）：
  - 命令矩阵 t1：**168 项，0 项不符**（上一轮 6 项不符，其中 `nl --help` 2 项、numfmt 1 项为本批真差异）。
  - numfmt 选项矩阵 t2：**44 项，0 项不符**（修复前 17 项不符）。
  - 扩展矩阵 t3：**70 项中 67 项一致**；剩余 3 项为 `nl FILE` 用例——探针运行在 Novus MemFS 中，看不到宿主机路径，改由 selftest 内在 VFS 建文件后验证（见第 3 节 `nl.file_operand*`，3 项全部与 GNU 一致）。
- `bash scripts/shell-exec-selftest.sh`：**8810 → 8862 checks（+52），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动（含上游新增 pci/ioapic/e1000 用例）：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**（`test_bus_irq`、`test_net_e1000` 全 PASS）。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，180/180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch636.rc=0`，日志 `/home/user/.novus-tools/check-host-636.log`）。
- 本批无 UI 改动，未做 QEMU 截图。

## 已知边界

- `numfmt --format`（`%[0]['][-][N][.][N]f`）仍未实现，属本轮范围外，遇到时按未支持处理。
- `numfmt` 不支持长选项唯一前缀缩写（GNU 支持 `--grou`、`--head` 等），为已知差异。
- `--grouping` 在 Novus（恒 C locale）下不产生千分位，与 GNU `LC_ALL=C` 行为一致；如需分组需引入 locale 支持。
- `nl` 的 `-b pREGEX`、`-b pBRE` 依赖简化正则实现，语义与 GNU 完整 BRE 仍有边界差异（本轮未扩范围）。
- 无堆限制：`numfmt` 操作数上限 64、字段区间上限 `MAX_RANGES`，超出报 `too many operands` / 按非法字段处理；GNU 使用动态内存无此上限。
- `--version` 输出 nsh 品牌而非 GNU 版本串（有意差异，沿用既有约定）。
