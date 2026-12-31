# 第 612 批：新增 `uname`/`id`/`realpath`/`readlink`/`mktemp`，并为 `find` 补齐 `-size`

日期：2026-12-24

## 动机

第 612 批选型探测对 94 组常用命令/选项做了 GNU 差分，发现终端里一批脚本常用
命令完全不存在：`uname`、`id`、`realpath`、`readlink`、`mktemp`，`find` 也缺少
按大小筛选的 `-size`。这些缺失会让配置脚本、构建脚本与临时文件工作流直接报
`command not found` 或 `unknown predicate`。本轮一次补齐 5 个命令与 `find -size`，
并保持 NovusFS 的真实边界（无符号链接、无权限位、目录 st_size=0）。

## 修改

`apps/src/shell/cmds.rs`（12309 行，MD5 `8b42619942e794bbf8b3093d65c929c1`，
+731 行）：

1. **`uname`**（新内建）
   - 支持 `-a/--all`、`-s/--kernel-name`、`-n/--nodename`、
     `-r/--kernel-release`、`-v/--kernel-version`、`-m/--machine`、
     `-p/--processor`、`-i/--hardware-platform`、`-o/--operating-system`，
     短选项可合并；无参数默认 `-s`。
   - 身份取自系统常量：`NovusOS`、`novus`、`1.6.0`、`V1.6-FinalSpec`、
     `x86_64`（machine/processor/hardware-platform）、`NovusOS`（OS）；
     `-a` 按 GNU 顺序输出 8 个字段。未知选项/额外操作数报 GNU 风格诊断并返回 1。
2. **`id`**（新内建）
   - 与 `whoami`/`$USER` 对齐：唯一用户 `user`，uid/gid/groups 均为 1000；
     完整输出 `uid=1000(user) gid=1000(user) groups=1000(user)`。
   - 支持 `-u/--user`、`-g/--group`、`-G/--groups`、`-n/--name`、
     `-r/--real`、`-e/--effective`、`-Z`；组合如 `-un`/`-Gn`；同时指定多个
     互斥输出（如 `id -u -g`）按 GNU 报 `cannot print "only" of more than one
     choice` 返回 1；接受操作数 `user`，其他用户报 no such user。
3. **`realpath`**（新内建）
   - 支持 `-e/--canonicalize-existing`（全路径必须存在）、
     `-m/--canonicalize-missing`（允许缺失）、默认（父目录必须存在、最后一项可
     缺失）、`-q/--quiet`/`-s`/`--silent`、`-z/--zero`、
     `--relative-to=DIR` 与 `--relative-to DIR`；多操作数逐个输出。
   - 路径规范化复用 `Shell::abs_path`（词法折叠 `.`/`..`，不越根），相对路径
     计算用 `rp_components`/`rp_relative` 求公共前缀后补 `..` 与余下分量；
     缺失父目录按 GNU 报 `realpath: <arg>: No such file or directory` 并返回 1。
4. **`readlink`**（新内建）
   - 支持 `-f/--canonicalize`、`-e/--canonicalize-existing`、
     `-m/--canonicalize-missing`、`-n/--no-newline`、`-q/--quiet`/`-s/--silent`、
     `-v/--verbose`、`-z/--zero`。
   - NovusFS 没有符号链接：普通 `readlink file` 与 GNU 一样静默返回 1，仅
     `-v` 时打印 `Invalid argument`；规范化模式按 `-f/-e/-m` 检查存在性并输出
     规范路径，失败时仅 `-v` 解释原因（匹配 GNU 的静默约定）。
5. **`mktemp`**（新内建）
   - 支持 `-d/--directory`、`-u/--dry-run`、`-q/--quiet`、
     `-p DIR`/`-pDIR`、`-t`、`--tmpdir[=DIR]`、`--suffix=SUF`/`--suffix SUF`、
     模板参数；默认模板 `tmp.XXXXXXXXXX`，要求最后一个连续 `X` 段至少 3 个，
     替换为等长字母数字串，支持模板前后缀（如 `preXXXXXX.txt`）。
   - 创建文件用 `fs::openat` 的 `O_WRONLY|O_CREAT|O_EXCL`，创建目录用
     `fs::mkdir`，冲突自动重试最多 128 次，绝不覆盖已有路径；`-u` 只检查目标
     不存在并打印名称，不要求父目录存在（与 GNU 一致）。
   - 随机源为内核态静态 xorshift64 状态逐字节推进（非加密用途）；默认临时目录
     先读 `$TMPDIR`（`-t`/`--tmpdir` 时），否则按本系统既有 spill 约定依次选
     存在的 `/temp`、`/tmp`、`/`（Novus 镜像根节点使用 `/temp`）。
   - 模板 X 不足报 `mktemp: too few X's in template '...'`；创建失败 `-q` 静默、
     否则报错并返回 1。

`apps/src/shell/search.rs`（2791 行，MD5 `24124d472d6d75ffca6d331a73865dc7`，
+89/-1）：

6. **`find -size`**
   - 新增 `parse_find_size`：支持 `[+|-]N[cwbkMG]`，无后缀默认 512 字节块
     （按文件向上取整），`c` 字节、`b` 512、`w` 2、`k` 1024、`M`/`G`；
     `+` 大于、`-` 小于、无前缀等于；可与 `-not`/`!` 取反组合。
   - `FindOpts` 新增 `size_set/size_n/size_unit/size_cmp/size_invert`，在 `emit`
     中按 `fs::stat` 的 `size` 判断（目录按 VFS 既有口径 st_size=0）；usage 行
     同步列出新谓词；无效/缺参沿用本 find 既有诊断风格返回 2。

`scripts/shell-exec-selftest.rs`（12577 行，MD5 `ed9696b40324677b9e4549af3e273f76`，
+88 行）：

- 新增 `test_shell_posix_612_coreutils_find_size`（58 项）：覆盖 `uname` 各短/
  长/组合选项与错误、`id` 全部输出形态与互斥/未知用户、`realpath` 默认/-e/-m/
  -q/--relative-to=与空格参数/相对同一路径/`-z`/无参、`readlink` -f/-e/-m/-n/
  -q/-v/普通非链接/无参、`mktemp` 唯一名/文件/目录/-p/默认模板/后缀/`--tmpdir`/
  X 不足/静默失败，以及 `find -size` 字节/块/比较/取反/非法参数。
  selftest 7088 → **7146 checks（+58）**。

## 验证与证据

- 上游 main：开工 `git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 173`，
  **上游 main 无新提交**（`upstream/main = 92986cc4bdecabefc9ac43c3802cf05a8ec7220`）。
- 构建：Linux 云主机在 `apps` 下构建 `x86_64-unknown-none --bin nsh` →
  **BUILD_RC=0**，日志 `/home/user/.novus-tools/nsh-release-612.log`（仅既有 5 条
  warning）。
- 宿主机用例：`bash scripts/shell-exec-selftest.sh` → **7146 checks, 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-612.log`）；`shell-scan-selftest.sh`
  → **196 checks, 0 failures**；`check_memcalls.py` → **13/13**；
  `check_proccalls.py` → **46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  日志 `/home/user/.novus-tools/check-host-612.log`，`/tmp/ch612.rc=0`）。
- GNU 差分（`/home/user/.novus-tools/novus-probe` 重建后）：
  - `/tmp/check612_new.py`：**32/34 一致**。34 组中 31 组 `realpath`/`readlink`/
    `find -size` 和 18 组自定义 `uname`/`id` 断言全部符合预期；仅 2 组
    `find -size` 错误诊断差异：GNU 为 `invalid -size type` / `missing argument`
    并返回 1，nsh 沿用既有 `find: invalid argument to ...` + usage 返回 2，
    属本项目 find 的统一诊断风格边界，功能路径（字节/块/比较/取反/文件类型
    过滤）均与 GNU 一致。
  - `/tmp/check612_mktemp.py`：**12/12 逐字节一致**（唯一名格式、默认模板、
    文件/目录创建、`--suffix`、`--tmpdir`、`TMPDIR`、`-t`、X 不足报错、`-q`
    静默失败、模板前后缀）。
  - `uname`/`id` 为 Novus 身份值，无法与宿主 Linux 直接差分，已通过 probe 逐项
    核对输出与错误诊断（见上）。
  - 回归：check611_env 15/15、check611_more 20/20、check610_ls 30/32
    （2 组既有 `ls -lF` 长格式精简边界）、check609_date 49/49、
    check609_find 23/23、check608 41/41、check607_cp_mv 24/24、
    check607_ls_r 4/6、check606_stat 29/45、check605_find 28/28、
    check604_ls 32/33、check603_cat 252/258。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `realpath`/`readlink` 为纯词法规范化（VFS 无符号链接），不会解析链接目标。
- `find -size` 依据 `fs::Stat.size`；VFS 目录 st_size=0，与 ext4 目录占 4 KiB
  的分配元数据不同；不支持 `-perm`/`-newer`（VFS 无权限位与 mtime）。
- `id`/`whoami` 只有固定单用户 `user`（uid/gid 1000），无 `/etc/passwd` 查询。
- `mktemp` 随机后缀来自静态 xorshift 而非内核熵，不适合安全用途；默认目录按
  Novus 根树优先 `/temp`，与 GNU 固定 `/tmp` 不同（`-p`/`-t` 可显式指定）。
