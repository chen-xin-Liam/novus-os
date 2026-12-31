# 第 619 批：新增 `factor` 质因数分解与 `numfmt` 数值格式化命令

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 181`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 181`）。

## 新增功能

1. **`apps/src/shell/factor.rs`**（477 行，MD5 `cce585ac15e82433efe96d46702111fc`）
   - 输出格式与 GNU 对齐：`12: 2 2 3`；`0:` 与 `1:` 输出空因子表 rc=0；多操作数按行输出；无操作数或 `--` 后从标准输入读取空白分隔的 token；前导 0 接受；空输入 rc=0 无输出。
   - 64 位素性判定采用确定性 Miller-Rabin 7 个基（2/325/9375/28178/450775/9780504/1795265022），合数分解采用 u128 模乘的 Brent Pollard rho 与确定性多项式常数，不依赖试除，因此能快速处理 `18446744073709551615`、`9223372036854775783` 与大素数半乘积 `1000000007 * 1000000009 = 1000000016000000063`。
   - 错误处理：非法 token 输出 `factor: 'abc' is not a valid positive integer`，继续处理其余数字并最终 rc=1；超 u64 值报同类诊断；`-1` 被当作短选项报 `invalid option -- '1'`，`-- -1` 报非法正整数；非法长选项报 `unrecognized option` 并附 `Try 'factor --help'`；支持 `--help`/`--version`。
   - 诊断先于因子输出（与 GNU 在 stderr/stdout 分流时的可见顺序一致）：先校验全部 token，再按顺序输出合法数字的因子，诊断顺序与 GNU 观测一致。
   - 无堆：待处理数字使用 4096 项静态数组；因子数组 64 项（u64 最多含 63 个质因子）；stdin token 缓冲 128 字节。

2. **`apps/src/shell/numfmt.rs`**（850 行，MD5 `4b3be40ea5da835a242b1857ff273e1c`）
   - 数值核心：i128 六位小数定点，避免浮点漂移；支持 `--to=none|si|iec|iec-i`、`--from=none|si|iec|iec-i|auto`、`--from-unit=N`、`--to-unit=N`、`--round=up|down|from-zero|towards-zero|nearest`、`--suffix=S`（输入可选、输出追加）、`--padding=N`（正右对齐/负左对齐）、`--grouping`、`--header[=N]`、`--invalid=abort|fail|warn|ignore`、`--field=LIST`（支持逗号与 `a-b` 区间）、`-d`/`--delimiter=X`、`-z`/`--zero-terminated`、`--`、`--help`、`--version`。
   - GNU 对齐的缩放与舍入细节：
     - 无缩放后缀（`--to` 下数值不足 1 个前缀）时按半偶舍入并输出整数（`1.234→1`、`1.5→2`、`2.5→2`、`3.5→4`）；
     - 有缩放后缀时默认 `from-zero` 为远离零方向取整（`1024→1.1K`、`1234→1.3K`）；显式 `up`/`down`/`towards-zero`/`nearest` 按数轴方向或最近舍入；负值方向与 GNU 一致；
     - 缩放值绝对值达到 10 后输出整数（`9994→10K`、`15400→16K`、`15000→15K`）；舍入进位到 1000/1024 时自动升级前缀（`999949→1.0M`、`999999→1.0M`）；支持到 Y/Yi 前缀；
     - `--to=none --to-unit=N` 按输入小数位数输出并应用 `--round`（`3/2→2`、`1.5/2→0.8`、`0.5/2→0.3`）。
   - 字段处理：默认空白字段保留原始间隔；`-d X` 单字节分隔符保留空字段与尾分隔符；越界字段保持原样；空行/纯空白行在选择第 1 字段时按空数值报错，若未选择第 1 字段则原样透传（与 GNU 行为对齐）。
   - 错误处理：非法数字/非法后缀/溢出分别诊断，`abort` 立即 rc=2、`fail` 保留原字段继续 rc=2、`warn` 打诊断并继续 rc=0、`ignore` 静默继续 rc=0；非法选项、非法 delimiter、padding=0、header=0、grouping 与 --to 连用均为 rc=1。
   - 无堆：输入行使用 8192 字节静态缓冲；操作数最多 64 个（shell 单条命令 MAX_ARGS=40）。

3. **注册与接线**
   - `apps/src/shell/mod.rs`（1990 行，MD5 `ced437a2f746c14779eb398088e40ff5`，+2）：声明 `mod factor;`、`mod numfmt;`。
   - `apps/src/shell/cmds.rs`（13171 行，MD5 `12bc6ae868eca89eda5b0a71d2187783`，+4）：引入 `cmd_factor`/`cmd_numfmt`，在 `BUILTINS` 注册 `("factor", cmd_factor)`、`("numfmt", cmd_numfmt)`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13084 行，MD5 `895a7cb719aa56eb5d679f57b9721ff7`，+139 行）：新增 `test_shell_posix_619_factor`（21 项）与 `test_shell_posix_619_numfmt`（52 项），覆盖质因数分解/0/1/多参数/stdin/前导 0/2^32/大合数/大素数/半素数/非法参数与 stdin/溢出/负数/`--`/help/version，以及 numfmt 的 SI/IEC/IEC-i 缩放、大数前缀升级、半偶与各 round 模式、正负值、操作数与 `--`、无尾换行/空输入、空白/多字段/区间字段、`-d`/长分隔符、padding 左右对齐、from/to 单位、suffix、grouping、header、NUL 行结束、invalid 四种模式、空行、坏选项/坏分隔符/坏 padding/help/version。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 181`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（日志 `/home/user/.novus-tools/nsh-release-619.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7321 → 7394 checks（+73），0 failures**（日志 `/tmp/sel619b.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch619.rc=0`，日志 `/home/user/.novus-tools/check-host-619.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `factor 12` → `12: 2 2 3`；`factor 0`/`factor 1` → `0:`/`1:`；`factor 18446744073709551615` → `3 5 17 257 641 65537 6700417`；`factor 1000000016000000063` → `1000000007 1000000009`；`factor 12 abc 15` → 诊断在前 + 两行因子 rc=1。
  - `printf '1500\n' | numfmt --to=si` → `1.5K`；`printf '999\n1000\n999999\n1000000\n' | numfmt --to=si` → `999 / 1.0K / 1.0M / 1.0M`；`printf '1234\n-1234\n' | numfmt --to=si --round=up` → `1.3K/-1.2K`；`printf 'a:1500:b\n' | numfmt --to=si -d: --field=2` → `a:1.5K:b`；`printf 'abc\n1500\n' | numfmt --to=si --invalid=ignore` → 原样 `abc` + `1.5K` rc=0。
  - 已逐项与宿主机 GNU factor/numfmt 比对常见输入、舍入、字段、前后缀与诊断场景；诊断引号沿用本项目 ASCII 单引号约定。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `factor` 仅支持无符号 64 位整数（GNU factor 支持任意精度）；`18446744073709551616` 及以上按非法正整数报 rc=1；单次命令待分解数字上限 4096 个，stdin 单个 token 最长 128 字节（超长按非法 token 报错并截断显示）。
- `factor` 与 GNU 在 stderr 文本引号（GNU 使用弯引号）与超 u64 行为上不同；`factor -1` 按短选项报错、`-- -1` 按非法正整数报错，与 GNU 一致。
- `numfmt` 数值为 i128 六位小数定点（GNU 为任意精度），超过约 1e32 或第六位以后的小数会饱和/截断；不支持 `--format`、`--debug` 与长选项后空格传值（如 `--padding 8`），支持 `--padding=8` 及 `--to`/`--from`/`--field`/`--delimiter` 的分隔传值。
- `numfmt` 在 nsh 中诊断与输出共用同一 Sink，故 `abort/fail/warn` 的诊断会出现在输出流中；GNU 的 stderr/stdout 分流在管道 capture 下表现为 stderr 单独可见。
- `numfmt` 行缓冲上限 8192 字节（超长行按 8192 字节分块处理）；`--from=iec-i` 缺少 `i` 后缀时本项目统一报 `invalid suffix in input`，而 GNU 报专用 `missing 'i' suffix` 诊断。
