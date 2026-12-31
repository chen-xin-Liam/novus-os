# 第 610 批：为 `ls` 补齐 `-F`、`-S`、`-X`、`-A`、`--group-directories-first`、`--hide` 与 `--ignore`

日期：2026-12-24

## 动机

第 609 批选型探测发现 `ls` 仍缺少脚本与交互里常用的条目过滤/排序选项：`-F`
分类后缀、`-S` 按大小排序、`-X` 按扩展名排序、`-A` 隐藏 `.`/`..` 但保留其他
点文件、`--group-directories-first` 目录优先、`--hide=PATTERN` 与
`--ignore=PATTERN`（含可重复指定与以空格分隔的参数）。这些选项此前全部落入
`invalid option` 或 `unrecognized option`，`ls -S` / `ls -F` 等常见写法直接失败。

## 修改

`apps/src/shell/cmds.rs`（11354 行，MD5 `0ff2dc63311f6cf28acbbf0806eac1c3`，+271/-54 行）：

1. **统一选项结构 `LsOpts` 与排序比较 `ls_cmp`**
   - 新增 `LsOpts` 汇聚 `all/almost_all/long/human/one/reverse/classify/
     dirs_first/sort_size/sort_ext` 以及最多各 16 条 `hide`/`ignore` 模式；
     新增 `ls_item_size` 按需 `stat` 取大小，`ls_put_name` 输出条目并在
     `-F` 下给目录追加 `/`（NovusFS 无执行位与符号链接，普通文件不加后缀）。
   - `ls_cmp` 定义完整顺序：`--group-directories-first` 先按目录/非目录分组
     且不受 `-r` 影响；组内 `-S` 按大小降序、同大小按名字升序，`-X` 按最后
     一个 `.` 之后的扩展名升序（前导点也视为扩展名分隔，无点或尾随点为空
     扩展名）、同扩展名按名字升序，否则按名字升序；`-r` 反转组内顺序，
     与 GNU 一致（`-r --group-directories-first` 目录仍在文件之前）。
   - `ls_list` 改为按上述全序做多趟扫描选择（保持无固定条目表、最多一个目录
     描述符），`ls_walk` 递归目录选择复用同一顺序与过滤，`--ignore`/`--hide`
     同样作用于递归下的子目录。
   - `--hide` 在 `-a`/`-A` 下被覆盖，`--ignore` 在 `-a`/`-A` 下仍生效，匹配
     GNU 语义；`--hide=PAT` / `--hide PAT` 与 `--ignore=PAT` / `--ignore PAT`
     均支持且可重复，缺少参数时报
     `ls: option '--hide' requires an argument` + `Try 'ls --help'` 并返回 2。
   - `-A`/`--almost-all` 隐藏 `.`/`..` 但显示其他点文件；`-a` 行为不变。
   - `-F/--classify` 在单列、多列、`-l` 长格式、`-d` 操作数与显式 `-dF`
     目录中均输出 `/` 后缀；显式操作数不受 `--hide` 过滤。
   - 解析 `--sort=size` / `--sort=extension`，`-S` 与 `-X` 互相覆盖（后者生效）；
     原有 `-l/-a/-h/-R/-1/-r/-d` 与未知选项诊断保持不变。

`scripts/shell-exec-selftest.rs`（12431 行，MD5 `795b85b1611e8fbcc5a12868f55d0b58`）：

- 新增 `test_shell_posix_610_ls`（27 项）：`-F/--classify` 与 `-lF`、`-dF`、
  `-S/-Sr/--sort=size`、`--group-directories-first`（含 `-r`）、`--hide` 单条/
  多条/空格参数/被 `-A` 覆盖/显式操作数、`--ignore` 单条/空格参数/递归、
  `-A`、`-a`、`-X/-Xr/--sort=extension/-AX` 与 `--hide` 缺参。selftest
  7027 → **7054 checks（+27）**。

## 验证与证据

- 上游 main：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 171`，
  **上游 main 无新提交**（`upstream/main = 92986cc4bdecabefc9ac43c3802cf05a8ec7220`）。
- 构建：Linux 云主机按既有方式在 `apps` 下构建 `x86_64-unknown-none --bin nsh`
  → **BUILD_RC=0**，日志 `/home/user/.novus-tools/nsh-release-610.log`，
  仅既有 5 条 warning。
- 宿主机用例：`bash scripts/shell-exec-selftest.sh` → **7054 checks, 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-610.log`）；`shell-scan-selftest.sh`
  → **196 checks, 0 failures**；`check_memcalls.py` → **13/13**；
  `check_proccalls.py` → **46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  日志 `/home/user/.novus-tools/check-host-610.log`，`/tmp/ch610.rc=0`）。
- 差分（`/home/user/.novus-tools/novus-probe` 重建后）：
  - `/tmp/check610_ls.py`：**32 组 30 组逐字节一致**；仅 2 组 `ls -lF`
    （直接输出及 `| sort`）为既有长格式设计边界——GNU 输出权限/属主/时间/
    `total`，nsh 保持 `- 5 big` / `d 0 dirA/` 精简列，`-F` 目录 `/` 后缀
    在 nsh 中正确。其余 30 组覆盖 `-F`、`-S/-Sr`、`-X/-Xr`、`-A/-a`、
    `--group-directories-first`（含 `-r`）、`--hide`/`--ignore`（含重复、空格
    参数、递归、覆盖语义）与 `--sort=` 均逐字节一致。
  - 回归：check609_date 49/49、check609_find 23/23、check608 41/41、
    check607_cp_mv 24/24、check607_ls_r 4/6（既有 2 组边界）、
    check606_stat 29/45（既有 16 组边界）、check605_find 28/28、
    check604_ls 32/33、check603_cat 252/258。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `ls -l` 仍为精简格式（无权限位、属主、时间、`total`），`-F` 仅能标记目录。
- 不支持 `-t`、`--color`、`-i`、`--sort=none`、`--time-style` 等需要时间戳/
  颜色/原始目录序的功能；`--hide`/`--ignore` 最多各记录 16 条模式。
