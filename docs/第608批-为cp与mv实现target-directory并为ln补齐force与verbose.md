# 第 608 批：为 cp/mv 实现 `-t/--target-directory`，为 ln 补齐 `-f/--force`、`-v/--verbose` 与目录目标

日期：2026-12-24

## 动机

第 607 批之后继续核对 POSIX/GNU 常用脚本写法，发现三处缺口：

- `cp -t DIR src...` / `mv -t DIR src...`（以及 `--target-directory`）是脚本
  搬移一批文件、配合 `xargs` 的常见形式；此前 `-t` 被当成非法选项直接失败，
  或把目录名误当源文件。
- `ln` 不解析任何选项：`ln -f a b` 被拒绝，已有目标无法覆盖；`ln -v` 不
  支持；目标为已有目录时不会像 GNU 一样在目录内创建同名条目；源不存在只
  输出无信息量的 `ln: error`。
- 宿主机自测模拟 VFS 的硬链接系统调用（nr 54）直接返回 `-18`，且 `Node`
  数据为每名字独立 `Vec<u8>`，无法模拟同一 inode 的多目录项共享内容，导致
  `ln` 的成功路径在宿主机用例里根本无法验证。

## 修改

`apps/src/shell/cmds.rs`（10635 行，MD5 `4bcd711d9a61fdc7b65a2a9ae45d8d02`）：

1. **cp `-t/--target-directory`**
   - 支持 `-t DIR`、`-tDIR`、`--target-directory=DIR`、`--target-directory DIR`；
     缺参输出 GNU 风格 `option requires an argument -- 't'` /
     `option '--target-directory' requires an argument` 与 `Try '...'`。
   - 使用 `-t` 时所有操作数为源；没有源报 `missing file operand` +
     `Try 'cp --help'`。目标目录必须已存在且为目录，否则报
     `failed to access 'DIR': No such file or directory` 或
     `target 'DIR' is not a directory`，不会退化成“把目录名当普通目标文件”。
   - 校验通过后把目标目录作为最后一个“目标”交给既有复制循环，沿用
     `-r/-n/-v` 与递归复制语义。

2. **mv `-t/--target-directory`**
   - 同样支持四种写法与缺参/无操作数/目标缺失/目标非目录诊断；校验后把目标
     目录接在源列表末尾进入既有重命名循环，沿用 `-n/-v`/跨挂载回退。
   - `mv -t DIR missing` 仍通过源缺失路径输出
     `mv: cannot stat 'missing': No such file or directory`。

3. **ln `-f/--force`、`-v/--verbose`、目录目标与诊断**
   - 参数解析支持 `-f/-v/-fv`、`--force`、`--verbose`、`--` 与操作数混排；
     未知选项给出 GNU 风格 `invalid option -- 'q'` + `Try 'ln --help'`。
   - 支持一个或两个操作数：`ln a` 等价在当前目录建立 `./a` 链接（已存在时
     报 `failed to create hard link './a': File exists`）；目标为已存在目录时
     在目录内建立与源同名的链接。
   - 源不存在先报 `ln: failed to access 'src': No such file or directory`；
     目标已存在且未加 `-f` 报 `failed to create hard link 'dst': File exists`；
     `-f` 先删除已有普通文件再链接；`ln -f a a` 报
     `'a' and 'a' are the same file`；成功且 `-v` 时输出 `'dst' => 'src'`
     （目录目标显示 `'d/leaf' => 'src'`）。
   - 空操作数仍保留既有 `ln: error` 文案。

`scripts/shell-exec-selftest.rs`（12303 行，MD5 `3ae9eca6324efe8a0b5692e4e7fabf51`）：

- 宿主机模拟 VFS 的 `Node.data` 改为 `Rc<RefCell<Vec<u8>>>`，硬链接条目共享
  同一数据缓冲（读、写、追加、截断、`put_file`/`get_file` 同步适配）；
  系统调用 54 从固定 `-18` 改为真实的链接创建（解析源、检查目录/父目录、
  目标已存在返回 `-12`、共享数据 `Rc` 追加节点）。
- 新增 `test_shell_posix_608_target_ln`，selftest 6952 → **6991 checks（+39）**：
  `cp -t` 多源/跳过/verbose/长选项/递归/目标缺失/非目录/缺参/无源；
  `mv -t` 单源/多源/跳过/verbose/长选项/目标缺失/非目录/缺参/无源/缺失源；
  `ln` 基本链接/`-v`/`--verbose`/已存在失败/`-f` 覆盖/`-fv`/同文件拒绝/
  目录目标/目录 verbose/目录 force/源缺失/非法选项/单操作数；以及通过一个
  名字覆盖或追加后另一个名字读到相同内容（验证 inode 数据共享）。

## 验证

- 构建：`BUILD_RC=0`，仅既有 5 条 warning（日志
  `/home/user/.novus-tools/nsh-release-608.log`）；`rebuild_probe.sh` exit=0。
- 新增差分 `/tmp/check608_target_ln.py`：41 组 **41/41 逐字节一致**、退出码
  一致（cp/mv `-t` 与 `--target-directory` 各种形态、ln `-f/-v/--force/
  --verbose`、目录目标、单操作数与错误路径）。
- 回归：`check607_cp_mv.py` 24/24；`check607_ls_r.py` 4/6（2 组既有边界）；
  `check606_stat.py` 29/45（16 组既有边界）；`check605_find.py` 28/28；
  `check604_ls.py` 32/33；`check603_cat.py` 252/258。
- 全套宿主机验证：`shell-exec-selftest.sh` **6991 checks / 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-608.log`）；
  `shell-scan-selftest.sh` 196/0；`make check-host` **180 PASS / 0 FAIL**
  （日志 `/home/user/.novus-tools/check-host-608.log`，exit=0）；
  `check_memcalls` 13/13；`check_proccalls` 46/46。

## 边界

- `ln -s/--symbolic` 仍未支持：NovusFS 没有符号链接类型，伪造普通硬链接会
  改变语义，继续拒绝。
- `cp/mv -i` 交互确认未实现；`cp -p` 因 VFS 无权限位/时间戳/属主继续不实现。
- 宿主机模拟 VFS 的硬链接只共享文件内容，不统计链接数（`stat` 未暴露 nlink）。
- 本批无 UI 改动未做 QEMU 截图；当前 Linux 云主机无 Windows junction/QEMU/EFI
  工具链，不产出 EFI/ISO、EFI md5 与 GPG 签名。
