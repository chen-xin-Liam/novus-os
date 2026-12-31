# 第 615 批：为 `ls` 补齐 `-m`/`-Q`/`--color`/`-U`，并扩展 `test` 文件类型判断

日期：2026-12-24

## 动机

常见脚本会传 `ls --color=never`/`--color=auto`、`ls -Q`、`ls -m`、`ls -U`
等常用选项，之前这些都会以 `unrecognized option`/`invalid option` 退出 1；
`test -L/-h/-b/-c/-p/-S` 也会被当成语法错误（`unary operator expected`，rc=2），
导致原本只是询问“是不是符号链接/设备”的 `[ -L ... ]` 直接中止脚本。本轮
补齐这些常用 `ls` 选项，并让 `test` 对 NovusFS 不存在的对象类型如实返回假。

## 修改

`apps/src/shell/cmds.rs`（12808 行，MD5 `2b99c9a15b636d6f07f858d42d11f440`，
+142/-16）：

1. **`ls -U` / `--sort=none`**
   - `LsOpts` 新增 `sort_none`；`ls_list` 与 `ls_walk` 在选择扫描中记录可见条目
     序号 `prev_ord`：`sort_none` 时每趟直接取下一个 readdir 顺序条目，不再按
     名字/大小/扩展名重排；递归 `-R` 的子目录也按 readdir 顺序访问。
   - `-S`/`-X`/`--sort=size`/`--sort=extension` 会清除 `sort_none`；`-U` 会
     清除前两者。
2. **`ls -m`（逗号分隔）**
   - `LsOpts` 新增 `comma`，非长/非单列输出条目之间用 `, ` 分隔（末尾仍换行）；
     与 `-Q`/`-i`/`-F` 组合均可，排序和其他选项保持原语义。
   - 修复显式操作数分支绕过 `ls_put_name` 的问题：`ls -dF/-Q/--color=always
     dir` 现在同样应用分类斜杠、C 引号与颜色（此前仅目录列表分支生效）。
3. **`ls -Q` / `--quoting-style=c|literal`、`-N`**
   - `LsOpts` 新增 `quote_c`；`ls_put_name` 对 C 风格名称加双引号，转义 `"`、
     `\`，不可打印字节输出 `\ooo` 八进制；`-N` 恢复 literal；`--quoting-style=c`
     等价 `-Q`，`literal` 等价不引用，非法值报错 rc=1。
4. **`ls --color[=never|auto|always]`、`-` 单独无参数**
   - `LsOpts` 新增 `color: u8`（0=never/auto，2=always）；`--color` 不带值
     等同 always；`auto` 在当前非 tty 判定下不输出颜色；`always` 在
     `ls_put_name` 中把目录名包成 `\x1b[34m...\x1b[0m`，`-F` 斜杠放在颜色
     重置之后；非法 WHEN 报 `ls: invalid argument '...' for '--color'` rc=1。
   - 新增短选项 `-m`/`-Q`/`-N`/`-U`，`--sort=none`、`--quoting-style=` 长选项。
5. **`test`（`[`）文件类型一元判断**
   - `test_is_unary` 增加 `-L`/`-h`（符号链接）、`-b`/`-c`（块/字符设备）、
     `-p`（FIFO）、`-S`（套接字）；`test_apply_unary` 对这些类型返回 false，
     因为 NovusFS 没有这些对象类型。对存在和不存在路径均返回 rc=1 而不是
     语法错误 rc=2，`-e/-f/-d/-r/-w/-x` 原语义不变。

`scripts/shell-exec-selftest.rs`（12726 行，MD5 `ce08dcd7fc63d6862c2c301bd55d986d`，
+39 行）：

- 新增 `test_shell_posix_615_ls_more_test_unary`（19 项）：覆盖 `-U1` 与
  `--sort=none` 的 readdir 顺序、`-m` 逗号输出、`-mQ`、`-1Q`、显式路径 `-Q`、
  `--quoting-style=c/literal`、`-QN`、`--color=never/auto/always`（always 用
  `od -tx1` 断言 `1b 5b 33 34 6d ... 1b 5b 30 6d 2f`）、color/quoting-style
  非法值报错，以及 `test -L/-h/-b/-c/-p/-S`、`[ -L ]` 与既有 `-f/-d` 回归。

## 验证

- 上游同步：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 176`，
  上游 `main` 无新提交（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。
- nsh 构建：`BUILD_RC=0`（仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-615.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7199 → 7218 checks（+19），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-615.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch615.rc=0`，日志 `/home/user/.novus-tools/check-host-615.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `cd /tmp/l; ls -U` 输出 `zdir  adir  b  a  sp ace  q  f`（readdir 顺序，
    非字母序）；`ls -m` 输出 `a, adir, b, f, q, sp ace, zdir`；
    `ls -Q` 输出 `"a"  "adir" ...`；`ls --quoting-style=c -1` 每行带双引号。
  - `ls --color=always -Fd zdir | od -An -tx1` → ` 1b 5b 33 34 6d 7a 64 69 72
    1b 5b 30 6d 2f 0a`；`--color=bad`/`--quoting-style=bad` 报错 rc=1。
  - `test -L/-h/-b/-c/-p/-S /tmp/l/a` 均返回 rc=1 且无语法错误；
    `[ -L /tmp/l/a ] || echo no-link` → `no-link`。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `ls --color=always` 仅给目录名上蓝色（ANSI SGR 34），不区分文件权限/链接/
  设备（VFS 无相应属性）；`--color=auto` 在非 tty 输出下不发色，当前 shell
  没有 tty 探测，始终按非 tty 处理。
- `ls --quoting-style=` 只支持 `c` 与 `literal`，未支持 `shell`/`shell-always`/
  `escape`/`clocale` 等风格；`-Q` 的八进制转义不区分 locale。
- `ls -U` 与 `-r` 同时使用时当前保持 readdir 顺序（不反向），与 GNU 的
  `-Ur` 反转目录顺序不同；`-U` 与 `-S`/`-X` 同时以最后出现的排序选项为准。
- `test -L/-h/-b/-c/-p/-S` 恒假是因为 NovusFS 目前没有符号链接、设备节点、
  FIFO 与套接字；未来 VFS 增加这些类型后需要改为真实 `stat` 模式判断。
