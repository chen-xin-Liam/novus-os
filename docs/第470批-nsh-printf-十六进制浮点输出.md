# 第 470 批：nsh `printf` 支持 `%a`/`%A` 十六进制浮点输出

## 问题

第 469 批补齐了 `inf`/`nan` 与十六进制浮点**输入**，但 C99 的十六进制浮点**输出**转换 `%a`/`%A` 仍然落入默认分支，直接报 `printf: %a: invalid format character` 并返回 1：

```
nsh$ printf '%a\n' 1.5
printf: %a: invalid format character
```

`bash 5.3.20` 输出 `0x1.8p+0`，`%A` 输出 `0X1P+0`。这是 nsh 与 bash/POSIX 工具脚本之间最后一个常用的 `printf` 浮点转换缺口。

## 改法

全部改动在 `apps/src/shell/cmds.rs`（+336 行），继续只用整数运算，不引入 FPU：

1. **`pf_dec_to_bin(mant, exp10) -> (sig, exp2, overflow)`**
   - 把第 469 批解析出的 `mant * 10^exp10` 转成 x87 long double 的 64 位二进制有效数字：值 = `sig * 2^(exp2 - 63)`，`sig` 最高位为 1。
   - `exp10 >= 0`：循环乘 5；进位到 `u128` 上限前右移 1 位并记录 sticky，保留约 120 位精度，最终按 half-to-even 舍入到 64 位。
   - `exp10 < 0`：循环除 5；每次除前把商左移到至少 2^120 位以保住精度，余数记入 sticky，同样保留约 120 位后舍入。
   - 上溢到 `top_exp >= 16384` 返回 `overflow`（调用方输出 `inf`）；下溢到 `top_exp < -16500` 提前返回 0。
   - 次正规数（`top_exp < -16382`）按 long double 最小步长 `2^-16445` 量化后重新规格化，所以 `0x1p-16445` 输出 `0x1p-16445`、`1e-4950` 输出 `0x1.8p-16444`，与 bash 一致。
2. **`pf_hexfloat(...)`**
   - 复用 `pf_float_arg`：`inf`/`nan(...)` 走 `pf_nonfinite`（`%A` 输出大写 `INF`/`NAN`，忽略精度与零填充，保留符号/宽度/左对齐）；非法输入和尾随垃圾继续按原规则报 `invalid number` / `invalid hex number` 并置状态 1。
   - 默认精度：打印 64 位有效数字的 16 个十六进制小数位并剪掉尾随 0，`#` 强制保留小数点。
   - 显式精度：`p < 16` 时在对应十六进制位 half-to-even 舍入，舍入进位到 2 时按 glibc 形式输出 `0x2p+0` / `0x2.0p+3` 而不改指数；`p > 16` 时后面补 0。
   - 宽度/符号：`0` 填充放在 `0x` 之后、首位数字之前（`%012a 1.5` → `0x00001.8p+0`，`%+012a -1.5` → `-0x0001.8p+0`），`-` 左对齐优先，非有限值用空格补齐。
   - 格式主体按长度直接流式写出，不建大缓冲区，`%.20a` 甚至更大精度不会溢出固定数组。
3. **`printf_format`** 增加 `b'a' | b'A'` 分发分支。

## 用例与反向对照

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_470` **+103 条**（1730 → **1833**），全部以本机 msys bash 5.3.20（`LC_ALL=C`）探针 `prob470_a1.sh`~`prob470_a5.sh` 的实测输出为准：

- 默认 `%a`：0、-0、1、-1、2、3、0.5、1.5、0.1、10、100、0.25、0.125、1e10、1e-10、123.456、1e100、1e1000、1e4930、1e-100、1e-1000、1e-4930、15.9、0.3、π 近似、65535.999（26 条）
- `%A` 大写：0、1、-1、0.1、15.9、1e10（6 条）
- 十六进制输入与边界：`0x1.8p1`、`0x1p100`、`0x1.999999999999999ap-4`、`-0x0p0`、`-0x0p0` `%A`、`0x1p-16445`、`0x1p-16446`、`0x1p-16383`、`0x1p16383`、`0x1p16384`、`1e4933`、`-1e-5000`、`1e-4950`（13 条）
- 显式精度：`%.0a` 的 half-to-even/进位（1、1.4、1.5、1.75、2.5、3.9、0.5、0.4）、`%.1a`、`%.2a`、`%.3a`、`%.10a`、`%.16a`、`%.20a`、零与次正规数的显式精度（21 条）
- `#` 备用形式：1、-1、0、-0 的 `%#a` / `%#.0a`（6 条）
- 符号/宽度/零填充：`%+a`、`% a`、`%+a -1.5`、`%012a`、`%+012a -1.5`、`% 012a`、`%012a 0`、`%-12a`、`%15.2a`、`%-15.2a`、`%015.2a`（11 条）
- 非有限值与 `inf`/`nan` 宽度/精度（11 条）
- 缺参、尾随垃圾、空串、前后空格报错（6 条）
- `printf -v` 集成（3 条）

反向对照：`C:\msys64\tmp\rev470` 用 `git archive HEAD apps/src/shell`（HEAD=`a1a2fb1`，即第 469 批源码）加第 470 批新 selftest 编译；旧 `cmds.rs` 中 `pf_hexfloat`/`pf_dec_to_bin` 匹配 0，结果 `[SHELL-EXEC-TEST] 1833 checks, 103 failures`，全部 103 条新用例都因旧代码报 `printf: %a: invalid format character` 而失败（首条 `FAIL hexf470.zero`）。

## 验证证据

- 本机 exec：`[SHELL-EXEC-TEST] 1833 checks, 0 failures`（`C:\msys64\tmp\sel470_b.out`）
- 本机 scan：`[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan470.out`）
- 反向对照 exec：`1833 checks, 103 failures`（`C:\msys64\tmp\rev470_full.out`）
- 54 构建（上传 `cmds.rs` 281382 B、`scripts/shell-exec-selftest.rs` 231163 B）：
  - `BUILD_RC=0`；`/home/zcy/build.log` 260 行
  - 第 80 行 `apps: nsh 305960 bytes`（469 批 302288，+3672）
  - 第 259 行 `[54-build] EFI + ISO ok 2026-12-22T07:47:39+08:00`
  - 第 260 行 `exit=0`
  - `out/NOVUS.EFI` 6,243,519 B，md5 `0550a73c5cdb04572230b61e0776b413`（469 批 6,239,423 B / `4ef672e27f54b773f9d5482dca78b0a3`）
  - `out/novus-live-1.6.0.iso` 73,037,824 B，md5 `8549c631fca02fab8bf6100e28ce33de`（469 批 `5198b14d11d6e485a960ea5a4bcaa44d`）
  - `build.done` = `BUILD_RC=0`
- 54 全套 CI：
  - `CI_RC=0`；`/home/zcy/ci.log` 182 行，**180 PASS / 0 FAIL**
  - 第 179 行 `shell-scan-selftest.sh`（144/0）、第 180 行 `shell-exec-selftest.sh`（1833/0）、第 182 行 `CI_EXIT=0`
  - `ci.done` = `CI_RC=0`
- `git diff --stat HEAD`：2 文件 +505 行（cmds 336、selftest 169），0 删除；`git diff --check` 返回 0。

## 上游同步

`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 29`，**上游 main 无新提交**（仍 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并。

## 未做到 / 限制

- 越界操作数（如 `1e4933`、`1e-4950`）的值输出与 bash 一致（`inf` / `0x1.8p-16444`），但 bash 还会在 stderr 输出 `Numerical result out of range` 并返回 1，本实现没有模拟 `strtold` 的 `ERANGE` 诊断。
- 与 469 批一致，十进制解析只保留约 38 位有效数字，十六进制输入超过 32 位有效数字会报 `invalid hex number`；因此超长十进制输入转到 `%a` 的最后几位可能与 libc 不同。
- `%a` 模拟的是 64 位有效数字的 x87 long double（与 msys bash 5.3 实测一致），不是 128 位 `__float128`。
- 本轮无 UI 改动，未做 QEMU 截图。
- 待办清单 1) 8 MiB 系统卷 staging 空间 2) 浏览器其它 scheme/URL 缺口 3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 降级路径 4) 非理想设备宿主机用例 5) KI-13/KI-14 等 UI 缺陷 6) 长会话反复开关窗口后键盘失灵，本轮均未动。
- nsh 剩余待做：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` gettext、超出 38 位有效数字的大数精确格式化；本批已划掉 `%a`/`%A`。