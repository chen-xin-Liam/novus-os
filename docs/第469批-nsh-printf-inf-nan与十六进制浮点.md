# 第 469 批：nsh `printf` 支持 `inf`/`nan` 与十六进制浮点

## 一、问题（对照本机 msys bash 5.3 C.utf8 实测，`probe469_f1.sh`~`probe469_f5.sh`、`probe469_exp.sh`）

第 468 批把 `%f/%e/%g` 改成按 `strtod` 语义保留合法数字前缀后，仍有两类 C printf 合法输入被 nsh 当成非法数字：

- `printf '%f' inf`、`-inf`、`+inf`、`INF`、`infinity`、`nan`、`-nan`、`nan(1)` 全部报 `invalid number` 并输出 `0.000000`，状态 1；bash 输出 `inf`/`-inf`/`nan`/`-nan` 且状态 0。
- `printf '%f' 0x10`、`0X1.8p1`、`0x.8p0`、`0x1p-10` 等十六进制浮点被解析成 `0` + 尾随 `x...`，报 `invalid number` 并输出 `0.000000`；bash 分别得到 `16.000000`、`3.000000`、`0.500000`、`0.000977`。`%e 0x1p10` 应为 `1.024000e+03`，`%g 0x1p10` 应为 `1024`。

bash 5.3 实测的细节：

- **inf / infinity / nan**：大小写不敏感（`INF`、`NAN` 输出仍是小写，只有 `%F`/`%E`/`%G` 让输出变成 `INF`/`NAN`）；`infinity` 整词合法，`infx`/`infinityx` 仍按 `inf` 输出但报 `invalid number`、状态 1；`nan()`、`nan(1)`、`nan(abc)` 都合法，`nanx`、`nan(`、`nan(a)b` 输出 `nan` 并报 `invalid number`；`+nan` 默认输出 `nan`，`%+f nan` → `+nan`，`% f nan` → ` nan`，`-nan` → `-nan`；`+inf` 默认 `inf`，`%+f inf` → `+inf`，`% f inf` → ` inf`。
- **非有限值的宽度/精度**：`%10f inf` → 7 空格 + `inf`，`%-10f inf` → `inf` + 7 空格；`%010f inf` 仍是 7 空格 + `inf`（零填充忽略），`%010f -inf` → 6 空格 + `-inf`，`%+010f inf` → 6 空格 + `+inf`；`%10.2f inf/nan` 精度被忽略；`%#f inf` → `inf`。
- **十六进制浮点**：`0x10`、`0X1.8p1`、`0x1.8`（无 `p`）、`0x.8p0`（小数点前无数字）、`0x1.fp3`、`0x1.8P+1`、`0x1p-2`、`-0x0p0` → `-0.000000`；`0x1p100` → `1267650600228229401496703205376.000000`；`0x123456789abcdef` → `81985529216486895.000000`；`0x1.23456789abcdefp0` → `1.137778`；`0x1p16383` 的 `%e` → `5.948657e+4931`，`0x1p16384` → `inf`，`0x1p-16446` 的 `%e` → `0.000000e+00`。
- **悬空/非法十六进制**：`0x1p`、`0x1.8p`、`0x1p+`、`0x1p+x`、`0x1p1p1`、`0x1.2.3p1`、`0x1.8 p1`、`0x1.8p1 ` 都在合法前缀处停止并报 `invalid hex number`（如 `0x1p` 输出 `1.000000`，`0x1.2.3p1` 输出 `1.125000`）；`0x`、`0xg`、`0xp1`、`0x.p0` 输出 `0.000000` 并报 `invalid hex number`。
- **报错用词**：只有当原始操作数前两个字节就是小写 `0x` 时才说 `invalid hex number`；`0X1p`、`0Xg`、`-0x1p`、`+0x1p`、` 0x1p` 都报 `invalid number`（`0X1p` 值仍是 1.0，` 0x1p` 值仍是 1.0，`-0x1p` 值是 -1.0）。

## 二、改法

### `apps/src/shell/cmds.rs`

- **`PfFloat` 枚举**：`Num(bool, u128, i32)` 延续第 468 批的整数十进制表示（`(-1)^neg * mant * 10^exp10`）；新增 `Inf(bool)`、`Nan(bool)` 保留符号位。
- **`pf_float_parse`**（由 `pf_decimal` 扩展而来，签名改为返回 `(PfFloat, trailing)`）：
  - 跳过前导空白和可选 `+`/`-` 后，大小写不敏感地识别 `inf`，仅当后面完整跟着 `inity` 时一起消费；识别 `nan`，若紧跟 `(` 且存在配对的 `)` 则整段消费（无 `)` 时只消费 `nan`，把 `(` 留给 trailing 检查）。其余字节通过 `trailing` 报错，与 `strtod` 一致。
  - 识别 `0x`/`0X` 后至少有一个十六进制数字（小数点前后均可）的十六进制浮点：累加十六进制有效数字到 `u128`，统计小数位，`p`/`P` 指数只在可选符号后至少一位十进制数字时消费（悬空 `p`/`p+` 留给 trailing）。若没有任何十六进制数字则落回十进制路径，按 `strtod` 解析开头的 `0` 并把 `x...` 视为尾随垃圾。
  - 十六进制值先约掉尾随的 2 因子（`0x1.8p1` → 整数 3），再按二进制位移转换为 `mant * 10^exp10`：正位移逐位乘 2，负位移逐位乘 5、`exp10 -= 1`；当 `u128` 将要溢出时先对十进制尾数做一次四舍五入除以 10 并相应调整 `exp10`，保留约 38 位有效数字，足以保证 `%f/%e/%g`（精度上限 18）正确舍入。二进制指数达到 long double 上界（`>= 2^16384`）转 `Inf`，低于 `2^-16445` 下溢为 0。
  - 十进制路径保持第 468 批的前缀解析逻辑不变。
- **`pf_float_arg`**：返回 `PfFloat`；报错文案按原始参数是否以 `0x` 开头选择 `invalid hex number` / `invalid number`，`trailing` 与无数字前缀都把状态置 1，后者返回 `Num(false, 0, 0)`。
- **非有限值输出**：新增 `pf_nonfinite`，按 `nan`/`inf`（`upper` 时 `NAN`/`INF`）输出，符号交给 `pf_sign_prefix`，宽度/左对齐交给 `put_padded` 且强制 `zero = false`（C printf 对非有限值忽略精度与零填充）。`pf_scientific`、`pf_general`、`pf_fixed` 都在匹配到 `Inf`/`Nan` 时走该函数并返回；`pf_fixed` 增加 `upper` 参数，调用处传 `conv == b'F'`，因此 `%F inf` 输出 `INF`。

## 三、用例

`scripts/shell-exec-selftest.rs` 新增 `test_shell_posix_469` **+92 条**（1638 → **1730**，全部 `inf469.*` / `nan469.*` / `hex469.*`）：

- inf/nan 语义与转换 27 条：`inf`/`-inf`/`+inf`/`INF`/`infinity`/`+infinity`/`-infinity`/`infx`/`infinityx`/`in`，`nan`/`-nan`/`+nan`/`NAN`/`nan(1)`/`nan()`/`-nan(1)`/`nanx`/`nan(`/`nan(a)b`，`%F`/`%E`/`%G`/`%e`/`%g` 的大小写输出，以及一条 `inf` 与 `-nan` 同格式复用。
- 符号/标志/宽度/精度 20 条：`%+f`/`% f` 作用于 `inf`/`nan`/`-inf`/`-nan`，`%#f inf`，`%10f`/`%-10f`/`%010f`/`%+010f`/`% 010f`/`%8f`/`%10.2f`/`%-10f nan`/`%010E inf`，以及 `%5.1f` 混排。
- 十六进制浮点 23 条：`0x10`、`0X1.8p1`、`0x1.8`、`0x.8p0`、`0x1p-2`、`0x1.fp3`、`0x1.8P+1`、`-0x0p0`、`-0x1p2`、前导空格 `' 0x10'`、`0x1p100`、`0x123456789abcdef`、`0x1.23456789abcdefp0`、`0x1p-10`，`%e`/`%g` 的 `0x1p10`、`0x1p-10`、`0x1.23456789abcdefp0`、`0x1p128`、`0x1p16383`，以及 `0x1p16384` → `inf`、`0x1p-16446` → `0.000000e+00`。
- 畸形输入与报错用词 20 条：`0x10g`、`0x`、`0xg`、`0xp1`、`0x.p0`、`0x1p`、`0x1.8p`、`0x1p+`、`0x1p+x`、`0x1x`、`0x1.8 p1`、`0x1.8p1 `、`0x1.2.3p1`，`0X1p`、`0Xg`、`-0x1p`、` 0x1p`、`+0x1p` 的 `invalid number` 路径，以及 `%e`/`%g` 下 `0x1p` 的 `invalid hex number` 路径。
- 与 `-v` 集成 2 条：`printf -v v '%f' inf` 得到 `[inf] rc=0`；`printf -v v '%f' 0x10g` 报 invalid hex number、变量得到 `16.000000`、rc=1。

期望值取自本机 msys bash 5.3 C.utf8 `probe469_*.sh`；带前置字面量的错误用例按 nsh 合并捕获流的实际顺序断言为 `<printf: ...\n值>`。

## 四、证据

- 本机 rustc（`-O --edition 2021 -A warnings`）：exec `[SHELL-EXEC-TEST] 1730 checks, 0 failures`（1638 → 1730，+92，输出 `C:\msys64\tmp\sel469_b.out`）；scan `[SHELL-SCAN-TEST] 144 checks, 0 failures`（`C:\msys64\tmp\scan469.out`）。
- 反向对照 `C:\msys64\tmp\rev469`（从 `rev468` 复制后移走旧 shell，`git archive HEAD apps/src/shell` 取第 468 批源码 + 469 新 selftest；旧 `cmds.rs` 无 `PfFloat`/`pf_float_parse`/`pf_nonfinite`）：exec `[SHELL-EXEC-TEST] 1730 checks, 90 failures`（`C:\msys64\tmp\rev469_full.out`；首条 `FAIL inf469.lower` 旧代码报 `printf: inf: invalid number` 并输出 `0.000000`；仅 `inf469.partial` 与 `hex469.upperXg` 两条旧行为恰好相同）。
- 54（192.168.1.54）：上传 2 个文件——`apps/src/shell/cmds.rs`（271014 B）、`scripts/shell-exec-selftest.rs`（221461 B）。
- 54 后台构建：`BUILD_RC=0`，`/home/zcy/build.log`（242 行）第 242 行 `exit=0`，第 241 行 `[54-build] EFI + ISO ok 2026-12-22T07:34:16+08:00`，第 71 行 `apps: nsh 302288 bytes`（468 批 300008，+2280）；`out/NOVUS.EFI` 6,239,423 B md5 `4ef672e27f54b773f9d5482dca78b0a3`（468: 6,237,375 B `a815a83b2a041b74deab5deae0e82f5b`，+2048 B）；`out/novus-live-1.6.0.iso` 73,037,824 B md5 `5198b14d11d6e485a960ea5a4bcaa44d`（468: 73,021,440 B `4ba04c6abac6e3bb4575f494fd2bab6a`）。
- 54 全套 CI：`CI_RC=0`，`/home/zcy/ci.log`（182 行）**180 PASS / 0 FAIL**，第 182 行 `CI_EXIT=0`；第 179 行 `[PASS] shell-scan-selftest.sh`（日志 `[SHELL-SCAN-TEST] 144 checks, 0 failures`）、第 180 行 `[PASS] shell-exec-selftest.sh`（日志 `[SHELL-EXEC-TEST] 1730 checks, 0 failures`）。

## 五、本轮没做到的

- **`%a`/`%A` 十六进制浮点输出仍未实现**：`printf '%a' 1.5` 仍报 `printf: %a: invalid format character`。本批只补了十六进制浮点**输入**到 `%f/%e/%g`，以及 `inf`/`nan`；`%a` 需要按 binary64 位模式输出 `0x1.8p+0` 形式，留待后续。
- **超出 38 位有效十进制数字的十六进制尾数会丢低位**：`pf_float_parse` 在 `u128` 将要溢出时按十进制四舍五入丢弃个位，因此 `%e/%g` 的 6–18 位精度正确，但 `%f` 打印 `0x1p128` 这类超过 38 位十进制数字的整数时最后几位会与 bash 的 long double 精确输出不同（测试只断言到 `%e 0x1p128`）。同理，十进制路径原有的 `u128` 位数上限也未改动。
- **超过 `u128` 的十六进制数字串仍报 invalid**：31 位十六进制以内（如 `0x123456789abcdef`）可精确解析，超过 32 位十六进制有效数字会走溢出分支报 `invalid hex number` 并输出 0；未引入任意精度整数。
- 待办 1) 8 MiB 系统卷 staging 空间、2) 浏览器其它 scheme/URL 缺口、3) `kernel/sched.c`/`kernel/ahci.c`/`fs/novusfs`/`fs/ntfs`/`fs/ext4` 降级路径、4) 非理想设备宿主机用例、5) KI-13/KI-14 UI 缺陷、6) 长会话反复开关窗口键盘失灵 本轮均未动；本轮无 UI 改动，按 434–468 批口径未做 QEMU 截图。

## 六、上游同步与待办

- 开工 `git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 28`，**上游 main 无新提交**（仍为 `4fb1634079477109fba520e3d1046f7efa186d86`），未合并；开工 HEAD 为第 468 批 `e69132bfa9f596db7693fbcc39570c958ffdd4ca`，远端 fork `fix/nightly-bugfixes` 开工时同 SHA。
- 本批修复：`printf` 的 `%f`/`%F`/`%e`/`%E`/`%g`/`%G` 支持 `inf`/`infinity`/`nan`/`nan(...)`（含符号、大小写、宽度、左对齐与忽略零填充/精度）以及十六进制浮点输入（含小数、`p`/`P` 二进制指数、非法输入前缀输出与 `invalid hex number` 报错用词）。
- 提交后待办清单剩余：1) 8 MiB 系统卷写入 1 MiB 级 staging 后剩余空间偏紧；2) 浏览器其它 scheme/URL 缺口（`file://` 等）；3) `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs/*`、`fs/ntfs/*`、`fs/ext4/*` 降级路径；4) 宿主机用例补非理想设备（写缓存丢失、部分扇区写）；5) UI/交互层可截图缺陷（KI-13 最大化缩放手柄无效、KI-14 dock 点已开应用不抬起）；6) 长会话反复开关窗口后键盘失灵；nsh 侧剩余：`$( (cmd) )` 子 shell、`2>file` 真分离、`[[ ]]`、extglob、`read` 其余选项（`-t/-a/-p/-u/-e/-i`）、`test` 权限/链接/时间戳类、`${v@P}`、`~user`、`$"..."` 的 gettext 查找、`%a`/`%A`、以及超出 38 位有效数字的大数精确格式化。