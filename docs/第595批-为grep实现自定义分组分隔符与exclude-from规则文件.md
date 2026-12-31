# 第 595 批：为 grep 实现自定义分组分隔符与 `--exclude-from` 规则文件

日期：2026-12-24

## 动机

1. 上批完成 `-b/-Z/--label` 后，继续补齐 GNU grep 上下文输出控制：
   `--group-separator=SEP` 与 `--no-group-separator` 让脚本能关闭或替换上下文
   分组之间的 `--` 分隔行，且后写选项覆盖先写选项。
2. 文件过滤目前只能逐条 `--exclude=PAT`，GNU 常用的 `--exclude-from=FILE`
   可以把规则清单放进文件（支持 `-` 从 stdin 读）；规则需按选项出现位置插入
   有序 include/exclude 规则表，继续保持上一批的「最后命中规则生效」语义。

## 修改

`apps/src/shell/search.rs`（2129 行，MD5 `ea57bd69b53fb67f275ba138f3b65d5f`）：

- `GrepFlags` 新增 `group_sep: u8`（0 默认 `--`、1 无分隔、2 自定义）。
- 新增 256 字节静态 `GREP_GSEP`（`GsepCell`/`GsepBuf`）与
  `grep_gsep_reset`/`grep_gsep_set`/`emit_group_separator`；解析
  `--group-separator=SEP` 与 `--group-separator SEP`（支持空 SEP）、
  `--no-group-separator`，两者按出现顺序覆盖（`--group-separator=XX
  --no-group-separator` 关闭，反向重新启用）；缺参数输出
  `grep: option '--group-separator' requires an argument` + usage 并 rc2；
  自定义分隔符超过 256 字节报错 rc2。`ctx_emit` 的分组分隔处改调
  `emit_group_separator`：默认/自定义分隔符在 `--color` 下整段青色
  （空自定义分隔符也输出一对青色转义 + 换行，与 GNU 一致）。
- 新增 4096 字节静态 `GREP_GLOB` 与 `grep_glob_reset`/`grep_load_exclude_from`：
  `--exclude-from=FILE` 与 `--exclude-from FILE` 每次读取文件（或 `-` 从 stdin，
  兼容带 fd 与纯内存两种 Stdin）按行追加 `include=false` 规则到当前位置，
  与已有 `--include`/`--exclude` 共享 32 条规则上限和 last-match 语义（例如
  `--exclude-from=txt.list --include='*.txt'` 保留 `.txt`，反向则全部排除）；
  文件缺失报 `grep: FILE: cannot open file` rc2、缺参数报
  `option '--exclude-from' requires an argument` + usage rc2、超过 4096 字节报
  `exclude file too large` rc2；空文件不添加规则，文件内空行产生空 glob。

`scripts/shell-exec-selftest.rs`（11683 行，MD5 `7e80af041611805e02e65e5318f62e2e`）：
6569 → 6596 checks（+27）：分组分隔符 15 条（默认、`=XX`、空格形式、空分隔、
`--no-group-separator`、两种顺序覆盖、彩色自定义/空/无分隔、`-Z` 组合、`-o`
忽略上下文、`-A0` 分组、缺参数诊断与 rc）；`--exclude-from` 12 条（显式文件、
递归、规则顺序两种方向与 rc、多规则文件合并与 rc、`-` 读 stdin、缺失文件诊断
与 rc、缺参数诊断与 rc）。

## 验证

- 构建：`cargo build --release --target x86_64-unknown-none --bin nsh`，
  `BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-595.log`）。
- 新增差分 `/tmp/check595_grep_gsep_exfrom.py`：178 组（48 组定向 + 80 组随机
  分组选项组合 + 50 组随机 exclude-from 规则组合）中 172 组与 GNU 8.32 逐字节
  一致；6 组差异均为已知边界：2 组 `-o` 带上下文 GNU 额外输出分组 `--`
  （nsh `-o` 忽略上下文，既有边界），2 组缺参数 usage 文案不同（均 rc=2），
  2 组缺失文件诊断文案不同（均 rc=2）。
- 回归差分：`fuzz589_grep` 280/0；`check589_grep2` 56/57（余非法 ERE 文案）；
  `check590_grep_r` 19/26；`check591_grepctx` 51/53；`fuzz591_ctx` 210/0、
  `fuzz591_ctx2` 500/0；`check592_grep_f` 57/60；`check593_grep_color_rules`
  55/56；`fuzz593_color` 139/140；`check594_grep_boff_null_label` 155/156；
  `fuzz585_cut` 400/0、`fuzz586_misc` 780/0。
- 全套宿主机验证：`shell-exec-selftest.sh` **6596 checks / 0 failures**（日志
  `/home/user/.novus-tools/shell-exec-595.log`）；`shell-scan-selftest.sh` 196/0；
  `make check-host` **180 PASS / 0 FAIL**（日志
  `/home/user/.novus-tools/check-host-595.log`，exit=0）；`check_memcalls` 13/13；
  `check_proccalls` 46/46。

## 边界

- 自定义分组分隔符上限 256 字节；`-o` 与上下文组合仍不输出 GNU 3.7 额外的 `--`
  分组行；规则文件上限 4096 字节，与 `--include/--exclude` 合计最多 32 条规则；
  缺失文件/缺参数 usage 文案与 GNU 不同（退出码一致）。
- 既有边界保持：模式文件 4096 字节/8 模式、exclude-dir 8 条、默认 GREP_COLORS
  不支持环境变量、递归遍历按 nsh 目录顺序、行长 64 KiB 上限、缺失文件诊断
  `cannot open file`。
- 本批无 UI 改动未做 QEMU 截图；Linux 云主机无 Windows junction/QEMU/EFI 工具链，
  不产出 EFI/ISO、EFI md5 与 GPG 签名。
