# 第 620 批：新增 `column` 多列对齐命令并修正 `numfmt` 的 GNU 舍入/精度/自动填充

日期：2026-12-25

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 182`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（收尾前再次 fetch 确认仍为 `0 182`）。

## 新增功能

1. **`apps/src/shell/column.rs`**（521 行，MD5 `bd9e7d01e64cc09cf9be872d51c019a0`）
   - 表格模式 `-t/--table`：按各列最大字节宽度对齐字段，列间使用输出分隔串（默认两个空格），支持 `-s/--separator` 指定输入分隔字符集合（按字符集合切分并保留空字段，如 `a::b` 得到空字段）、`-o/--output-separator` 指定列间隔（默认两空格）。
   - 默认空白切分时忽略首尾空白并合并连续空白，与表格布局语义一致；支持 Tab 作为空白分隔；每行列数不同时按最大列数计算列宽。
   - 填充模式：`-c/--output-width`（默认 80）计算列数并先按列填入各行（column-major）；`-x/--fillrows` 改为按行填入（row-major）；`--output-separator` 同时作为填充间隔。
   - 参数解析：支持长选项 `--table`/`--fillrows`/`--separator`/`--output-separator`/`--output-width`（`=` 或空格传值）、短选项及短选项簇（如 `-tx`、`-xc12`、`-s:`、`-o,` 等 attached/separate 形式）、`--`、`--help`、`--version`；无操作数读标准输入，支持文件操作数与 `-` 标准输入。
   - 错误处理（均 rc=1）：非法短/长选项、缺少参数、空 separator、width=0 或非数字、未知长选项、文件不存在/是目录/无权限、超过静态缓冲上限；诊断统一 `column: ...` 前缀。
   - 无堆：32 KiB 静态输入 arena、1024 行、8192 字段、最多 64 列，保证嵌入式内核下不引入动态分配。

2. **`apps/src/shell/numfmt.rs`**（885 行，MD5 `3ff10d6ab16e8c6e21c277f819ced261`，+111/-76）——按 GNU `numfmt` 差分测试修正的 5 类真实缺陷
   - **缩放前不提前截断 + GNU 舍入算法**：改为对 `to_unit` 缩放后的精确有理数判断前缀与进位，`emit_converted` 重写为整数/十分位两级分支；修复 `9994 --to=si → 10K`、`999499 --to=si → 1.0M` 等进位与小数舍入问题，`999949`/`999950` 等边界与 GNU 一致。
   - **`--to=none` 保留输入书写精度**：不再裁掉末尾小数零，`1234.567890` 保持 6 位、`1.50` 保持 2 位、`0.50` 保持 2 位；同时按 GNU 语义，使用输入前缀（如 `--from=si` 的 `1.5K`）时结果折叠为整数并按 `--round` 模式舍入（`1.2345K` 默认 `from-zero → 1235`，`towards-zero → 1234`，`--from=iec 1.2345K` 默认 `1265`、`nearest → 1264`）。
   - **`--to=none --to-unit=N` 精度**：保持输入小数位并应用 `--round`（`1.5/1000 → 0.1`、`1500/1000 → 2`、`1500.0/1000 → 1.5`、`1.50K --from=si --to=none --to-unit=1000 → 2`），与 GNU 逐项一致。
   - **空白字段自动右对齐**：GNU 将选中字段前的空白视作该字段宽度的一部分；现在默认空白模式下，非行首（前面有空白）的选中字段按“前导空白 + token 宽度”右对齐到整段字段宽度（`' 999999' → '   1.0M'`、`'  -9994' → '   -10K'`、`x 999999 y --field=2 → x   1.0M y`），行首无空白不自动填充（`999999 x → 1.0M x`）；显式 `--padding` 优先，且非首字段保留一个分隔空格、行首前导空白被吸收（`x   1500 y --field=2 --padding=8 → x     1.5K y`、`--padding=-8 → x 1.5K     y`）。
   - **负零与舍入模式**：`idx0` 小于 10 时先舍入到十分位再半偶转整数，只有十分位舍入结果非零时才保留负号（`-0.4 → -0`、`-0.04` 默认/`down → -0`、`up`/`towards-zero`/`nearest → 0`）；`-1 --to=si --to-unit=1000 → -0`；输入前缀缩放舍入为 0 时输出 `0`（`-0.0001K --from=si --round=towards-zero → 0`）。
   - **差分验证**：在宿主机对 50 个正负数 × 18 组选项 × 3 种前导空白（共 2700 组）与 GNU `numfmt` 对比，数值、符号、宽度与 rc 逐字节一致（0 差异）；另对字段选择、header、from/from-unit/suffix 等 20 组场景复核，除诊断流向（nsh 单一 Sink 与 GNU stderr 分流不同）外输出一致。

3. **注册与接线**
   - `apps/src/shell/mod.rs`（1991 行，MD5 `fba28604fb72c0560de6ac7ab716af42`，+1）：声明 `mod column;`。
   - `apps/src/shell/cmds.rs`（13173 行，MD5 `694af05ca669486c6af9d6ac8b71b7ec`，+2）：引入 `cmd_column`，在 `BUILTINS` 注册 `("column", cmd_column)`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（13182 行，MD5 `22e177d2876b4791f16cff72741ed8f9`，+98 行）：新增 `column620.*` 24 项（表格对齐、显式/长选项分隔、空字段、输出分隔、空白折叠、Tab、变长行、填充宽度/列优先/行优先/选项簇、空输入、version/help、坏选项与参数错误）和 `numfmt620.*` 24 项（自动填充与无填充、显式 padding 左右与行首、负零各 round 模式、`--to=none` 精度、`--from=si/iec` 舍入、`--to-unit` 精度与进位）。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 182`（无新提交）。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（日志 `/home/user/.novus-tools/nsh-release-620.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7394 → 7442 checks（+48），0 failures**（日志 `/tmp/sel620c.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests passed**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，`/tmp/ch620.rc=0`，日志 `/home/user/.novus-tools/check-host-620.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `printf 'a b\nlonger x\n' | column -t` → `a       b` / `longer  x`；`printf 'a:b:c\nlonger:x:z\n' | column -t -s:` → `a       b  c` / `longer  x  z`；`printf '1\n2\n3\n4\n5\n' | column -c 12` → `1  3  5` / `2  4`；加 `-x` → `1  2  3  4` / `5`。
  - `printf '  -9994\n' | numfmt --to=si` → `   -10K`；`printf 'x 999999 y\n' | numfmt --to=si --field=2` → `x   1.0M y`；`printf '1234.567890\n' | numfmt --to=none` → `1234.567890`；`printf '1.2345K\n' | numfmt --from=si` → `1235`。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `column` 输入上限 32 KiB、1024 行、8192 字段、64 列，超出时报 `input too large` / `too many lines or fields`；不支持 `-N`（表头重复）、`-H`（隐藏表头）、`-R`（右对齐列）、`-D`/`--table-noheadings` 等 util-linux 扩展选项；宿主机未安装 GNU `column`，其行为按 util-linux 文档与项目既有约定设计，并由本批 24 项自测锁定。
- `column` 默认空白切分会合并连续空白并忽略首尾空白；需要保留空字段或精确切分时使用显式 `-s`（按字符集合切分）。
- `numfmt` 仍为 i128 六位小数定点，第六位之后的小数输入按截断/舍入规则处理（如 `1.0000000K` 精度上限为 6 位）；未实现 `--format`、`--debug`。空白模式下 nsh 保留原始 Tab 输出，而 GNU 会把部分字段分隔 Tab 规范化为空格（数值与列结果一致，仅空白字节不同）。
- `numfmt` 的 `--from` 对输入前缀按 GNU 语义输出整数并应用 `--round`；长选项后空格传值仍只覆盖 `--to`/`--from`/`--field`/`--delimiter`，其余用 `=` 形式。诊断仍与输出共用同一 Sink（GNU 为 stderr/stdout 分流）。