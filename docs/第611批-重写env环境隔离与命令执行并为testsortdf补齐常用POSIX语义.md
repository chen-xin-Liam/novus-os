# 第 611 批：重写 `env` 环境隔离与命令执行，并为 `test`/`sort`/`df` 补齐常用 POSIX 语义

日期：2026-12-24

## 动机

第 611 批选型探测发现 `env` 只打印环境、完全忽略参数：`env -i`、`env -u PATH`、
`env FOO=bar cmd`、`env -0` 都给出错误结果，脚本里常见的环境隔离与临时变量命令
无法使用。同一轮探测还发现 `test -r/-w/-x` 报 `unary operator expected`、`sort`
的旧式 `+POS -POS` 键语法被当成文件名、`df -h` 直接报 unsupported。上述都是
日常 shell 脚本会踩到的真实缺口，本轮一起补齐并做 GNU 差分验证。

## 修改

`apps/src/shell/mod.rs`（1984 行，MD5 `3fbe3d7ce070ed395e4eb0ab87537c99`，+45）：

- 新增 `Shell::run_env_command`：在独立子 Shell 中执行 `env` 重组出的命令，
  继承当前变量但隔离 cwd、alias、位置参数与 `exit` 状态；子命令退出返回其
  状态码而不结束外层 Shell，嵌套过深返回负值由调用方报错。

`apps/src/shell/cmds.rs`（11578 行，MD5 `28243c4662029f892e3d4463dc2fbcf0`，
+238/-7）：

1. **`env`（原 `cmd_env` 完全重写）**
   - 支持 `-i/--ignore-environment/-` 清空环境、`-u NAME`/`-uNAME`/
     `--unset=NAME`/`--unset NAME` 删除变量、`-0/--null` NUL 分隔输出、
     `--` 结束选项、连续 `NAME=VALUE` 赋值与 `COMMAND [ARG...]`。
   - 无命令时应用修改后输出环境（`-0` 用 NUL 分隔）；有命令时用
     `env_put_quoted` 把参数安全重组成命令行（普通路径/选项保持原样，含空格、
     引号或 shell 元字符的参数单引号包住，内嵌 `'` 用 `'\''` 拼接），临时
     应用变量后经 `run_env_command` 执行，执行完恢复原变量表。
   - 未知短选项/长选项、`-u`/`--unset` 缺参按 GNU 风格报错并返回 125；
     重组命令行上限 `ENV_LINE_MAX=1024` 字节，超长报 `env: command too long`。
   - `export` 无参仍复用 `env_print_vars`，已知未使用槽位打印空 `=` 行的旧问题
     保持修复。
2. **`test`/`[` 的一元谓词**
   - `test_is_unary` 与 `test_apply_unary` 增加 `-r`、`-w`、`-x`。
   - NovusFS 无权限位：可 stat 的条目即会话可读可写，因此 `-r`/`-w` 对存在条目
     为真；无执行位，只有目录支持穿越，故 `-x` 仅目录为真；不存在路径均为假。
3. **`df`**
   - 接受 `-h`/`--human-readable`（输出本来就是 K/M/G 人类可读单位）与 `--`；
     仅选项无操作数时仍输出挂载表，未知选项继续报 unsupported 并返回 2。
   - 显式操作数仍按既有流程逐个输出或报 `no space info`。

`apps/src/shell/sort.rs`（2577 行，MD5 `9200c2a016e77f1fa1922d5001ce51e6`，+57）：

- `parse_opts` 支持旧式 `+POS`/`-POS` 键语法：`+N` 转为 `-k` 起始字段
  `N+1`，紧随的 `-M` 转为结束字段 `M`；`+N` 与 `-M` 后可跟局部键标志
  （`r` 等，经 `parse_key_letters`），例如 `sort +1r`、`sort +1 -2r`。
- `+x` 这类非数字开头仍按文件名操作数处理；非法数字/多余字符报
  `invalid field specification` 并返回 2。

`scripts/shell-exec-selftest.rs`（12489 行，MD5 `7d40d7598cc0bd61b5fed53b093d00fe`，
+58）：

- 新增 `test_shell_posix_611_env_posix`（34 项）：`env` 的 `-i/-`/赋值/`-u`
  三种写法/嵌套/`--`/`-0`/引号参数/缺参/非法选项/变量恢复与子命令退出隔离；
  `test -r/-w/-x` 对文件、目录、不存在路径与 `!` 取反；`sort` 的 `+1`、
  `+1 -2`、`+1 -3`、`+1 -2r`、`+0 -1r`、`+1r`、`+0 -1n`；`df -h` 表头与
  未知选项。selftest 7054 → **7088 checks（+34）**。

## 验证与证据

- 上游 main：本轮开工已 `git fetch upstream main` 并比对，
  `git rev-list --left-right --count upstream/main...HEAD` = `0 172`，
  **上游 main 无新提交**（`upstream/main = 92986cc4bdecabefc9ac43c3802cf05a8ec7220`）。
- 构建：Linux 云主机在 `apps` 下构建 `x86_64-unknown-none --bin nsh` →
  **BUILD_RC=0**，日志 `/home/user/.novus-tools/nsh-release-611.log`（仅既有
  5 条 warning）。
- 宿主机用例：`bash scripts/shell-exec-selftest.sh` → **7088 checks, 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-611.log`）；`shell-scan-selftest.sh`
  → **196 checks, 0 failures**；`check_memcalls.py` → **13/13**；
  `check_proccalls.py` → **46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  日志 `/home/user/.novus-tools/check-host-611.log`，`/tmp/ch611.rc=0`）。
- GNU 差分（`/home/user/.novus-tools/novus-probe` 重建后）：
  - `/tmp/check611_env.py`：**15/15 逐字节一致**（`env -i`、赋值、`-u` 三种
    写法、嵌套 `env`、`--`、`-0 | od`、非法选项 rc=125 等）。
  - `/tmp/check611_more.py`：**20/20 逐字节一致**（`test -r/-w/-x` 文件/
    目录/不存在/取反，`sort +POS/-POS` 及局部 `r`/`n` 标志，`sort` 缺失文件
    诊断，`df` 相关不再误报不支持）。
  - 手工 probe：`env FOO=bar eval 'echo $FOO'; echo [$FOO]` => `bar` / `[]`；
    `env FOO=bar eval 'exit 7'; echo rc=$?; echo alive` => `rc=7` / `alive`；
    `env -i A=1 env FOO=bar eval 'echo $A $FOO'` => `1 bar`。
  - 回归：check610_ls 30/32（2 组既有 `ls -lF` 长格式精简边界）、
    check609_date 49/49、check609_find 23/23、check608 41/41、
    check607_cp_mv 24/24、check607_ls_r 4/6、check606_stat 29/45、
    check605_find 28/28、check604_ls 32/33、check603_cat 252/258。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `env` 的临时变量表在执行后整体恢复，不是 POSIX 导出栈的完整实现；`-u` 最多
  记录 16 个名字，重组命令行上限 1024 字节。
- `sort` 旧式键语法仅支持整数字段位置与局部标志，`+N.C` 字符偏移仍不支持。
- `test -r/-w/-x` 反映会话可访问性与目录穿越语义，不对应 NovusFS 不存在的
  POSIX 权限位；`df -h` 与默认输出相同，因默认已使用人类可读单位。
- `df` 对 `/tmp` 等未提供空间统计的挂载点仍报 `no space info`（VFS 既有边界）。
