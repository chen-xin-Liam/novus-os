# 第 607 批：为 cp/mv 补齐 `-n/--no-clobber`、`-v/--verbose` 与缺失源诊断，为 ls 增加 `-r/--reverse`

日期：2026-12-24

## 动机

第 606 批探测及日常脚本复核发现：

- `cp` 只认 `-r/-R/-f`，`cp -n`、`cp -v` 直接报 `invalid option`；没有一个
  “目标已存在就跳过”的开关，覆盖已有备份无法避免。
- `mv` 只认 `-f`，`mv -n`/`mv -v` 同样报错；源文件不存在时只输出
  `mv: cannot move 'x'`，不带 GNU 的 `cannot stat 'x': No such file or
  directory`，脚本无法从报错看出是源缺失还是重命名失败。
- 目录复制到一个已存在的普通文件上时，`copy_recursive` 把“目标已存在”一律
  视为可合并目录，继续往该文件下面拼子路径，报出误导性的创建失败。
- `ls` 只支持字典序，没有 `-r/--reverse`，倒序列表要去管道到 `sort -r`，
  而 `ls -R` 的目录头无法通过管道倒序。

## 修改

`apps/src/shell/cmds.rs`（10396 行，MD5 `ff8ed137e0bb4ad8073037cfab6a5183`）：

1. **cp 选项与复制核心**
   - 新增 `CopyOpts { noclobber, verbose }`；`cp` 支持
     `-n/--no-clobber`、`-v/--verbose`（含组合 `-nv`/`-rv` 等）。
   - `copy_file` 在打开源文件后检查 `-n`：目标已存在则关闭源描述符直接成功
     返回（`cp -n a a` 也成功、不改文件）；源缺失仍先报读源错误，与 GNU 的
     “先确认源存在，再跳过已有目标”一致。成功写入后 `-v` 输出
     `'src' -> 'dst'`；跳过或失败不输出箭头。
   - `copy_recursive` 接受并下传 `CopyOpts`：新建目录成功时 `-v` 输出
     `'src' -> 'dst'`，已存在目录合并时不重复打印；文件逐个交给
     `copy_file`（因此递归下同样遵守 `-n` 跳过、`-v` 打印）。目标已存在且
     不是目录（普通文件）时，报 GNU 风格
     `cannot overwrite non-directory 'dst' with directory 'src'` 并 rc1，
     不再假装合并。

2. **mv 选项、诊断与 verbose**
   - `mv` 支持 `-n/--no-clobber`、`-v/--verbose`；`-n` 时目标已存在且源存在
     就跳过并返回 0（源缺失仍进入错误路径）。
   - 源不存在时输出 `mv: cannot stat 'src': No such file or directory` rc1
     （空路径仍走既有专门用例的 `mv: cannot move ''` 文案）。
   - 重命名成功（以及跨挂载 copy+unlink 回退成功）后 `-v` 输出
     `renamed 'src' -> 'dst'`；目标为目录且源带路径时显示按操作数拼出的
     `d/name`，不是绝对路径。

3. **ls 倒序**
   - `cmd_ls` 增加 `-r`/`--reverse`；`ls_list` 每轮改为选字典序最大的下一项，
     `ls_walk` 递归子目录也按倒序访问，`-R` 目录头与子项顺序一致；`-1/-l/-a`
     等组合沿用。

`scripts/shell-exec-selftest.rs`（12210 行，MD5 `c34911546fae715587b4e5cb37761e26`）：
6920 → 6952 checks（+32）。新增 `test_shell_posix_607_cp_mv_ls`，覆盖
`cp -n/-nv/-v/--no-clobber/--verbose` 的新建、跳过、同文件、目录内复制、
递归新建/合并/跳过、目录复制到普通文件冲突；`mv -n/-nv/-v/--no-clobber/
--verbose` 的跳过、重命名、同文件、目录内移动、缺失源诊断；`ls -1r`、
`--reverse -1`、`-1Rr`、`-1ar` 的倒序与递归。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-607.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check607_cp_mv.py`：24 组 **24/24 逐字节一致**、退出码一致
  （含 `cp -nv` 递归合并与跳过、`mv -nv` 目标目录和缺失源）。
- 新增差分 `/tmp/check607_ls_r.py`：6 组中 4 组逐字节一致；2 组差异均为既有
  行为不是本批引入：多操作数时 GNU 会先按名称排序操作数而 nsh 按给出顺序
  列举（`ls -1r a c`），以及缺失路径诊断文案/退出码沿用 nsh 既有约定。
- 回归：`check606_stat.py` 29/45（其余 16 组为既有边界）、`check605_find.py`
  28/28、`check604_ls.py` 32/33、`check603_cat.py` 252/258。
- 全套宿主机验证：`shell-exec-selftest.sh` **6952 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-607.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-607.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- `cp -p` 仍未支持：NovusFS 只暴露类型与大小，没有权限位、时间戳、属主可
  保留，接受 `-p` 却什么都不做会误导；`-i` 交互确认同理不实现。
- `mv -f` 保持既有“重命名即覆盖”的空操作；`mv -i` 不实现。
- `ls -r` 只反转每个目录内的名称顺序（含 `-R` 各层），不改变多个操作数的
  给出顺序；默认多列与精简 `-l` 输出格式沿用 nsh 既有设计。
- 本批无 UI 改动未做 QEMU 截图；当前 Linux 云主机无 Windows junction/QEMU/EFI
  工具链，不产出 EFI/ISO、EFI md5 与 GPG 签名。
