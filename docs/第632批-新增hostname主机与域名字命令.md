# 第 632 批：新增 `hostname` 系列主机与域名字命令

日期：2026-12-26

## 上游同步

开工执行 `git fetch upstream main`，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 194`，上游 `chen-xin-Liam/novus-os` 的 `main` 最新提交仍为 `1f09352`，本批无新提交需要合并（HEAD 前序为 `0093648be34bf2f794de6a83addc8a6f1deb6c64`）。

## 新增内容

1. **`apps/src/shell/host.rs`**（391 行，MD5 `3f6cd6b6f7d876b1e4606034649086dc`）——GNU hostname 3.23 的 `hostname`/`domainname`/`dnsdomainname`/`nisdomainname`/`ypdomainname` 常用子集无堆实现
   - **固定主机身份**：与 `uname -n`/`whoami` 一致，节点名为 `novus`，无 DNS 域、无别名、无 NIS 域；`-i/-I` 返回回环地址 `127.0.0.1`。不读取 `/etc/hosts` 或外部 DNS，也不修改内核或环境状态。
   - **显示模式（最后一个显示选项生效）**：
     - `hostname` 默认输出节点名 `novus`；`-s/--short`、`-f/--fqdn/--long`、`-A/--all-fqdns` 输出 `novus`；`-d/--domain` 输出空（不输出换行，与 GNU 对空 DNS 域一致）；`-a/--alias` 输出单个换行（无别名）；`-i/--ip-address`、`-I/--all-ip-addresses` 输出 `127.0.0.1`；`-y/--yp/--nis` 报 `<prog>: Local domain name not set` 并 rc=1。
     - `domainname` 无选项输出 `(none)`（复刻 GNU domainname 的默认显示），显式 `-y` 报 `domainname: Local domain name not set` rc=1，其它显示选项同 hostname；`dnsdomainname` 默认输出空，`-y` 报 `dnsdomainname: Local domain name not set` rc=1；`nisdomainname`/`ypdomainname` 默认与 `-y` 均报各自前缀的 `Local domain name not set` rc=1。`-s/-f/-d/-a/-A/-i/-I` 在所有 applet 下均可覆盖默认模式并遵循最后生效规则。
     - `-b/--boot` 接受为无操作开关（节点名始终存在）；`-b` 与显示选项组合时显示选项生效，`-b` 单独仍显示各 applet 默认结果。
   - **选项解析（GNU getopt_long 风格）**：短选项可簇（`-sd`、`-ds`、`-sV`、`-sx`），`-F file` 支持紧贴（`-Ffile`）或分离参数；长选项支持唯一前缀（`--short`、`--ver`/`--vers`、`--he`、`--all-f`、`--all-i`），歧义前缀报 `option '--X' is ambiguous; possibilities: ...` 并按 GNU 顺序列出候选（`--a` 为 all-fqdns、alias、all-ip-addresses；`--f` 为 file、fqdn）；未知长/短选项、给无参选项赋值（`--short=1`、`--ver=1`）、缺参分别输出 GNU 对应诊断并 rc=255。支持 `--` 结束选项及操作数后继续识别选项（getopt 置换）。
   - **帮助/版本/退出码**：`-h/--help` 输出完整 GNU hostname 3.23 帮助（1488 字节）并 rc=255；`-V/--version` 输出 `hostname (Novus OS nsh) 1.0` 并 rc=0（所有 applet 共用 hostname 品牌，与 GNU 共用 `hostname 3.23` 的结构一致）。用法错误（多余操作数、显示模式与操作数同用、`dnsdomainname` 带操作数）输出帮助 rc=255；显示成功 rc=0；NIS 域未设置 rc=1。
   - **修改主机名/NIS 域显式拒绝**：`hostname NAME`、`-b NAME`、`-F FILE`、`--file=...` 以及 `domainname`/`nisdomainname`/`ypdomainname` 的设置调用均返回 rc=1，并输出 `hostname: setting the host name is not supported by nsh hostname` 或 `<prog>: setting the NIS domain name is not supported by nsh <prog>`；因为内核没有 sethostname 接口且 `uname -n` 为静态值，不伪报设置成功。`-F` 仍完整校验参数缺失（GNU 缺参诊断 + 帮助 rc=255）和组合用法；不读取文件内容。
   - **无堆实现**：全部状态存于栈上，不分配内存，不调用新系统调用。

2. **注册**
   - `apps/src/shell/mod.rs`（2007 → 2008 行，+1 行，MD5 `dbc3db59afca08d8eb15458be46bdb43`）：声明 `mod host;`。
   - `apps/src/shell/cmds.rs`（13209 → 13215 行，+6 行，MD5 `6c4ac1373b378f8b865bb43dd0cfed21`）：导入 5 个命令函数，并在 `BUILTINS` 注册 `hostname`、`domainname`、`dnsdomainname`、`nisdomainname`、`ypdomainname`。

3. **回归用例**
   - `scripts/shell-exec-selftest.rs`（14910 → 15150 行，+240 行，MD5 `757cb37937fb15b809786028c95b034f`）：新增 120 项 `nhost.*` 用例，覆盖五个 applet 的默认显示与全部短/长显示选项、唯一前缀与歧义前缀、短选项簇、`--`、操作数后选项、最后显示选项生效、`-b` 组合、帮助/版本及品牌、未知/缺参/赋值错误与 rc=255、额外操作数、显示模式带操作数、`-F` 缺参与紧贴/分离参数、设置主机名与 NIS 域明确拒绝，以及 domainname/dnsdomainname/nisdomainname/ypdomainname 各自默认行为与错误前缀。

## 验证

- 上游同步：`upstream/main=1f09352`，`git rev-list --left-right --count upstream/main...HEAD` = `0 194`。
- nsh 构建：`BUILD_RC=0`，仅既有 5 warning（`cmds.rs` 的 `dot`/`ifs_len`、`parse.rs` 的 `in_word`/`item_len`/`on`；`host.rs` 零 warning，日志 `/home/user/.novus-tools/nsh-release-632.log`）。
- `bash scripts/shell-exec-selftest.sh`：**8312 → 8432 checks（+120），0 failures**。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`python3 scripts/check_proccalls.py`：**46/46**。
- 参考驱动：`bash drivers/reference/tests/run-all.sh` → **all driver tests pass**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host` → **exit=0，`out/ci/host/report.json` `ok=true`，180 PASS / 0 FAIL**（`/home/user/.novus-tools/ch632.rc=0`，日志 `/home/user/.novus-tools/check-host-632.log`）。
- GNU 差分（宿主机 `/usr/bin/hostname` 3.23 及四个 domainname applet，probe 重建后逐命令比较退出码与 stdout+stderr 合流输出）：
  - 119 项选项/模式/applet 用例退出码全部一致（119/119）；其中 61 项输出逐字节一致，涵盖帮助页全文、错参/歧义/缺参/用法诊断、`domainname` 默认 `(none)`、`dnsdomainname` 空域、NIS 域未设置错误、空域/别名空行、`-b`/组合/最后选项规则以及 `--` 处理。
  - 58 项为预期差异：节点名相关输出为 nsh 固定 `novus`（GNU 显示所在宿主机节点名及其解析 FQDN/别名）；`-i` 为单一 `127.0.0.1`（GNU 为 `127.0.0.1 ::1`）、`-I` 仅回环地址（GNU 列出宿主机全部地址）；版本行为 nsh 品牌（GNU `hostname 3.23`）；主机名/NIS 域设置调用返回明确的 nsh 不支持诊断（GNU 为权限不足或文件缺失/无效主机名错误，退出码同为 1）。

## 已知边界

- 节点名固定为 `novus`，无 DNS 域/别名/NIS 域，`-i/-I` 固定返回 `127.0.0.1`；不读取 `/etc/hosts`、DNS 或系统主机名，因此 `-A` 不列出外部解析域名，`-I` 不列出网卡地址。
- 修改主机名和 NIS 域不支持并明确报错 rc=1（未读取 `-F` 文件内容、不调用 sethostname）；`-F` 缺参仍按 GNU 报用法错误。
- 帮助文本与 GNU 3.23 一致，版本输出为 `hostname (Novus OS nsh) 1.0`；诊断与 stdout 共用单一 Sink，重定向时随 stdout 写入目标。
- 无 UI 改动，未做 QEMU 截图。
