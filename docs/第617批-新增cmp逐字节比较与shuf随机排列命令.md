# 第 617 批：新增 `cmp` 逐字节比较与 `shuf` 随机排列命令

日期：2026-12-24

## 动机

脚本里常用 `cmp -s a b` 判断文件是否相同、用 `cmp -l` 找差异字节，用
`shuf -n 1 -e ...` 或 `shuf -i 1-10 -n 3` 抽取随机样本；此前 shell 没有这两个
命令，执行会得到 `command not found`。本批新增内置 `cmp` 与 `shuf`。

## 修改

1. **新增 `apps/src/shell/cmp.rs`**（609 行，MD5
   `f539e3fb373cb930758b66b2177cf1e8`）
   - 逐字节比较两个输入流（4 KiB 缓冲，无固定文件大小上限、无堆），支持
     `-s/--quiet/--silent`、`-l/--verbose`、`-b/--print-bytes`、
     `-n/--bytes=LIMIT`、`-i/--ignore-initial=SKIP1[:SKIP2]`、位置参数
     `SKIP1`/`SKIP2`、`--`、`--help`、`--version`。
   - 默认在首个不同字节输出 `<f1> <f2> differ: byte N, line L`，`-b` 追加两个
     字节的三位八进制与描述（`^A`/`^?`/`M-^?` 等）；`-l` 逐条输出每个差异
     `offset oct1 oct2`，与 `-b` 连用时追加字节描述；`-s` 静默只看退出码。
   - 提前 EOF 输出 `cmp: EOF on NAME after byte N, in line L`（`-l` 省略行号，
     跳过后无剩余字节输出 `which is empty`）；文件缺失/目录/无权限输出诊断
     rc=2；比较相同路径（含 `- -`）快速返回 0，但不存在路径仍报错 rc=2。
   - 支持 `-` 表示标准输入。`LIMIT` 支持十进制与 `kB/K/MB/M/GB/G/TB/T/KiB/MiB/GiB/TiB`
     后缀并做溢出检查；`-i` 与位置 SKIP 互斥，非法值报诊断 rc=2。

2. **新增 `apps/src/shell/shuf.rs`**（632 行，MD5
   `31af2d9a3eb9205e7b7c3c08920b9623`）
   - 支持 `-e/--echo`（参数作为输入行）、`-i/--input-range=LO-HI`（含端点）、
     `-n/--head-count=COUNT`、`-z/--zero-terminated`、`-r/--repeat`（需配合
     `-n`）、`--random-source=FILE`、`--`、`--help`、`--version`。
   - 输入缓冲固定在 64 KiB 静态 arena（最多 4096 行，无堆），按 `\n`（或 `-z`
     的 NUL）分行，文件/标准输入均支持；末尾无换行也作为一行；尾部单个换行不
     产生空行。输出每条后补分隔符。
   - 用 xorshift64* 做 Fisher-Yates 洗牌；未指定种子时混入本地时间与 pid；
     `--random-source=FILE` 读取最多 64 字节并从固定初态混入，保证同一 seed
     跨进程产生相同排列。
   - 错误：非法范围、非法行数、未知选项、缺失文件均诊断 rc=1；`-e` 空参数列表
     无输出 rc=0；`-r` 无 `-n` 明确报不支持无限输出。

3. **注册与接线**
   - `apps/src/shell/mod.rs`（1986 行，MD5
     `d9ff49ea4b936329359b5c34936e7608`，+2）：声明 `mod cmp;`、`mod shuf;`。
   - `apps/src/shell/cmds.rs`（13163 行，MD5
     `9b43ac5211344ba192798e1c4d422084`，+4）：引入 `cmd_cmp`/`cmd_shuf`，在
     `BUILTINS` 注册 `("cmp", cmd_cmp)` 与 `("shuf", cmd_shuf)`。

4. **回归用例**
   - `scripts/shell-exec-selftest.rs`（12869 行，MD5
     `df793d3ff3675ad31d047fa8295cde02`，+88）：新增
     `test_shell_posix_617_cmp_shuf`（36 项），覆盖 cmp 的 diff/EOF/quiet/
     equal/list/bytes/list_oct3/list_bytes/limit/stdin/skip 与错误诊断，
     以及 shuf 的 echo/range/head-count/zero-count/zero-terminated/file/
     stdin 无尾换行/固定种子排列与可复现性/repeat 次数/诊断/help。

## 验证

- 上游同步：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 178`，
  上游 `main` 无新提交（`upstream/main=92986ccf4bdecabefc9ac43c3802cf05a8ec7220`）。
- nsh 构建：`BUILD_RC=0`（恢复仅既有 5 warning，日志
  `/home/user/.novus-tools/nsh-release-617.log`）。
- `bash scripts/shell-exec-selftest.sh`：**7256 → 7292 checks（+36），0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-617.log`）。
- `bash scripts/shell-scan-selftest.sh`：**196 checks / 0 failures**。
- `python3 scripts/check_memcalls.py`：**13/13**；`check_proccalls.py`：**46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  `/tmp/ch617.rc=0`，日志 `/home/user/.novus-tools/check-host-617.log`）。
- probe 手工验证（`/home/user/.novus-tools/novus-probe` 已重建）：
  - `cmp /tmp/c617/a /tmp/c617/b` → `... differ: byte 3, line 1` rc=1；
    `cmp -l` → `3 143 144`；`cmp -l` 高位/控制字节 → `2 377   7`；
    `cmp -i 3 a e` → `cmp: EOF on /tmp/c617/e which is empty` rc=1。
  - `shuf -e a b c | sort` → `a b c`；`shuf -i 2-4 | sort` → `2 3 4`；
    `shuf -z -e a b | od` → `62 00 61 00`；`shuf -r -n 3 -e only | wc -l` → `3`。
  - 同一 `--random-source=seed` 在两个独立 probe 进程中均输出 `a b d c`，跨进程
    可复现。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `cmp` 的 `-b`/`-bl` 字节描述采用紧凑单空格分隔（与 GNU diffutils 的列宽
  空白略有差异，字段顺序一致）；`-i` 与位置 SKIP 不能同时使用。
- `shuf` 受 64 KiB/4096 行静态 arena 限制，超出报 `shuf: too much input`；
  `-r` 必须显式 `-n` 避免无限输出；未实现 `-o/--output`。
