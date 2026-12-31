# 第 614 批：新增 `sleep` 命令并为 `find` 补齐 `-printf`

日期：2026-12-24

## 动机

脚本与终端常用命令里 `sleep` 仍不存在（`command not found`），`find` 也只有
动作谓词 `-print`/`-exec`，缺少脚本生成清单时常用的 `-printf FORMAT`。本轮补
齐 `sleep` 与 `find -printf`，同时把 find 的动作执行改成有序动作表，使
`-print`/`-print0`/`-printf`/`-exec` 能严格按命令行顺序交错。

## 修改

`apps/src/shell/cmds.rs`（12698 行，MD5 `6c2f3394f8925818b42f21abd4f4aa6e`，
+114 行）：

1. **`sleep`**（新内建，注册到命令表）
   - 新增 `sleep_parse_ms`：解析十进制秒数（整数/小数/前导 `.`/`+`，最多
     6 位小数，多余位截断），支持 `s`/`m`/`h`/`d` 后缀；多个操作数按毫秒
     累加，溢出/非法/负数/空操作数报 GNU 风格诊断并返回 1。
   - 选项处理：`--` 结束选项，`--help` 输出版本行；未结束选项前 `-x`/`-1`
     按非法选项报错；`-- -1` 按非法时间间隔报错；无参数报 missing operand。
   - 调用 `sys::sleep_ticks`（100 Hz，10 ms/tick），不足 1 tick 的间隔向上
     取整为 1 tick；单次内核 `SYS_SLEEP` 上限 6000 ticks（60 s），更长间隔
     循环分块休眠，避免被内核截断成 60 s 后提前返回。
2. **`find` 动作表**（见 search.rs，cmd_find 的解析变量调整）
   - 原本的 `print_explicit`/`print_early` 改为 `actions: [u8; 16]` +
     `action_len`：1=`-print`（换行）、4=`-print0`（NUL）、2=`-printf`、
     3=`-exec`；无动作时仍默认打印路径换行。
   - `-print`、`-print0`、`-printf`、`-exec` 按出现顺序入表，超 16 个动作
     报 `find: too many actions`；`-print0` 与 `-print` 混用时各自使用正确
     终止符，不再共用全局标志。

`apps/src/shell/search.rs`（3196 行，MD5 `ce3a56d0aa7348da88f48e6df7f28243`，
+214/-32）：

3. **`find -printf FORMAT`**
   - 新增 `find_printf`：支持 `%p`（遍历显示路径）、`%f`（basename）、`%h`
     （父目录）、`%H`（起始路径）、`%P`（相对起始路径）、`%s`（字节大小，
     目录按 VFS 口径 0）、`%y`（`f`/`d`）、`%d`（深度）、`%%`；转义支持
     `\n` `\t` `\0` `\\` `\a` `\b` `\f` `\r` `\v` `\c`（`\c` 立即结束该
     匹配项的格式化输出）；未知指令原样输出。
   - 新增 `find_basename` 从显示路径计算 `%f`：修正 `find . -maxdepth 0`
     时 `%f` 误用绝对路径 basename（`u614`）而非 `.` 的问题；递归子项、
     绝对起始路径、`/` 与尾斜杠路径均按 GNU 语义处理。
   - `-printf` 缺参数报 `find: missing argument to '-printf'` 并打印 usage
     返回 2；usage 行加入 `[-printf FORMAT]`。
   - `emit` 按动作表顺序执行：`-printf ... -print` / `-print ... -printf`
     / `-printf ... -exec` 的输出顺序与 GNU 一致，`-printf`/`-print` 一样
     抑制默认路径打印。

`scripts/shell-exec-selftest.rs`（12687 行，MD5 `86a8586c8a5c5a8ca8a711ea8c150522`，
+53/-1）：

- 新增 `test_shell_posix_614_sleep_printf`（24 项）：覆盖 sleep 的 0/小数/
  s/m/h 后缀/多操作数/前导 + 与 ./`--`/missing operand/非法选项/负数/非法
  后缀/`--help`；find -printf 的 `%f:%s:%y:%d`、`%P/%H/%h/%p/%%`、
  `maxdepth 0` 的 `%f`、NUL 终止、`\c` 截断、`\t` 转义、`-printf -print`、
  `-print -printf`、`-printf -exec` 顺序与缺参数 usage。
- 同步更新第 612 批 `find612.bad` 的 usage 期望（加入 `-printf FORMAT`）。

## 验证

- 上游同步：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 175`，
  上游 `main` 无新提交（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。
- nsh 构建：`BUILD_RC=0`（仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-614.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7175 → 7199 checks（+24），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-614.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch614.rc=0`，日志 `/home/user/.novus-tools/check-host-614.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `find /tmp/p -type f -printf '%f:%s:%y:%d\n'` 输出 `a.txt:5:f:1`、
    `c d.txt:2:f:2`、`z:0:f:2`；`find /tmp/p -name a.txt -printf
    'P=%P H=/tmp/p h=/tmp/p p=/tmp/p/a.txt%\n'` 输出一致；
    `find /tmp/f -maxdepth 0 -printf '[%P][%f][%h][%d]\n'` → `[][f][/tmp][0]`；
    `-printf '%p\n' -exec echo E {} \;` 输出路径与 E 行。
  - `sleep inf` → `sleep: invalid time interval 'inf'` rc=1；
    `sleep 0.01; echo rc=$?` → `rc=0`（宿主机桩不实际等待；内核路径走
    `SYS_SLEEP`，probe 与用例均确认解析/诊断/退出码）。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `sleep` 不支持 GNU 的 `inf`/`infinity`（避免无作业控制的 shell 无法中断），
  小数超过 6 位截断；时间按 10 ms tick 向上取整，实际睡眠精度受内核 100 Hz
  与调度影响；`sleep` 不可被信号提前唤醒（当前 shell 无信号处理）。
- `find -printf` 只实现上述无宽度/精度修饰的指令子集，不支持 `%m/%u/%g/%t/
  %b/%i` 等依赖权限/属主/mtime/块/inode 的字段，也不支持 `%10p` 等宽度标志；
  未知指令原样输出，不报错。
- VFS 目录 `st_size=0`，因此 `%s` 对目录恒为 0；`find -printf` 的 `%y` 只有
  `f`/`d` 两类。
