# 第 609 批：为 date 实现 GNU 格式化输出与日期解析，为 find 补齐 `-mindepth`、`-path`、`-empty`、`-print0` 与 `-not`

日期：2026-12-24

## 动机

第 609 批选型探测（`/tmp/probe609.py`，96 组、59 组与 GNU 存在差异）发现两处高频脚本缺口：

- `date` 之前完全忽略所有参数与格式串：`date +%s`、`date -u`、`date -d @0`、
  `date --iso-8601=seconds` 都只输出固定默认行 `YYYY-MM-DD HH:MM:SS UTC+08:00`，
  脚本无法取时间戳、UTC 时间或把 epoch 转成可读日期。
- `find` 只支持 `-name/-iname`、`-type f|d`、`-maxdepth`，缺少脚本里常用的
  `-mindepth`、`-path/-ipath`、`-empty`、`-print0`（配合 `xargs -0`）以及
  `-not`/`!` 取反。

## 修改

`apps/src/shell/cmds.rs`（11137 行，MD5 `4bde5e3a38d6f2343710892a60ba762a`，+515/-13 行）：

1. **`date` 参数解析与日期运算**
   - 新增纯用户态 Proleptic Gregorian 日历算法 `date_days_from_civil` /
     `date_civil_from_days`（Howard Hinnant 算法），配合 `div_euclid` 处理
     1970 年前负 epoch，不依赖 libc `timegm`/`mktime`，也不依赖时区数据库。
   - 支持 `-u`/`--utc`/`--universal`、`-d DATE`/`-dDATE`/`--date=DATE`/
     `--date DATE`、`-R`/`--rfc-email`、`-I[FMT]`/`--iso-8601[=FMT]`
     （`date`/`hours`/`minutes`/`seconds`/`ns`）、`--rfc-3339=date|seconds|ns`、
     `--`、`+FORMAT`、`--help`、`--version`；非法选项、缺参、非法日期、
     额外操作数输出 GNU 风格诊断与 `Try 'date --help'`，非法 `--iso-8601` /
     `--rfc-3339` 参数同样报错。
   - `-d` 支持 `@EPOCH`（含负数与可选正负号）、`now`/`today`、`yesterday`/
     `last day`、`tomorrow`/`next day`、`YYYY-MM-DD` 与
     `YYYY-MM-DD[ T]HH:MM:SS`（校验月/日/闰年与时分秒范围）；ISO 输入按本地
     墙钟时间解释，`-u` 下按 UTC 解释。
   - 新增 `DateValue` 与 `date_from_epoch`，由 epoch 与时区偏移换算年月日、
     时分秒、星期（1970-01-01 为周四）、年内序号与 ISO 周。
   - 新增 `date_format` 支持常用 strftime 指令：`%Y %y %C %m %d %e %H %I %k %l
     %M %S %j %a %A %b %B %h %p %P %u %w %U %W %V %G %g %q %s %N %z %:z %Z
     %n %t %%`，以及复合指令 `%F %T %R %r %D %x %X %c`；支持 `-` 去前导零、
     `_` 空格填充、`0` 补零。
   - 无参数时保留既有默认输出逐字节不变（`2026-12-21 21:30:05 UTC+08:00`），
     宿主机 mock 下 `date +%s` = `1797859805`。

`apps/src/shell/search.rs`（2704 行，MD5 `b7f8a03f82d673b07f28d1099e57be47`）：

2. **`find` 扩展谓词**
   - `FindOpts` 改为可选 `-name`、可选 `-path`、可选 `-type`、可选
     `-mindepth`/`-maxdepth`、`-empty`、`-print0`，每类谓词各带独立取反标记；
     新增 `find_is_empty` 对普通文件看 `st_size == 0`、对目录用
     `dir_entry_at` 逐项遍历跳过 `.`/`..` 判断是否为空。
   - 支持 `-mindepth N`、`-path PATTERN` / `-ipath PATTERN`（复用 shell glob
     匹配显示路径，保留相对起始路径拼写）、`-empty`、`-print0`（NUL 分隔输出）、
     `-not` 与 `!`（可置于任一谓词前，`!` 在选项解析前单独识别，避免被当成
     第二起始路径）。
   - 起始路径为普通文件时同样经过过滤；参数校验沿用缺参/非法值/未知谓词
     诊断，更新 usage 文案。

`scripts/shell-exec-selftest.rs`（12376 行，MD5 `aa84e6680f7e6a5b3a2e25581c180574`）：

- 新增 `test_shell_posix_609_date_find`（36 项）：date 默认行/epoch/UTC/本地
  偏移/负 epoch/闰日/补零与空格标志/ISO/rfc3339/R-mail/非法日期/非法选项/
  额外操作数；find 的 mindepth/minmax/path/ipath/empty/not/`!`/print0 与文件
  起始过滤。selftest 6991 → **7027 checks（+36）**。

## 验证与证据

- 上游 main：`git fetch upstream main` 后
  `git rev-list --left-right --count upstream/main...HEAD` = `0 170`，
  **上游 main 无新提交**（`upstream/main = 92986cc4bdecabefc9ac43c3802cf05a8ec7220`）。
- 构建：`build` in `apps`（`CARGO_TARGET_DIR=/home/user/work/novus-os/build/rust-apps`,
  `x86_64-unknown-none --bin nsh`）**BUILD_RC=0**，日志
  `/home/user/.novus-tools/nsh-release-609.log`，仅既有 5 条 warning。
- 宿主机用例：`bash scripts/shell-exec-selftest.sh` → **7027 checks, 0 failures**
  （日志 `/home/user/.novus-tools/shell-exec-609.log`）；`shell-scan-selftest.sh`
  → **196 checks, 0 failures**；`check_memcalls.py` → **13/13**；
  `check_proccalls.py` → **46/46**。
- 全套宿主机用例：`make HOSTCC=/home/user/.novus-tools/ccwrapbin/cc check-host`
  → **exit=0，180 PASS / 0 FAIL**（`out/ci/host/report.json` `ok=true`，
  日志 `/home/user/.novus-tools/check-host-609.log`，`/tmp/ch609.rc=0`）。
- 差分（`/home/user/.novus-tools/novus-probe` 重新编译后）：
  - `/tmp/check609_date.py`：**49/49 逐字节一致**（UTC/本地 epoch、负 epoch、
    闰日、ISO/--rfc-3339/-R、非法参数诊断等；本地 `%Z` 未纳入对比，nsh 保持
    `UTC+08:00` 既有样式，GNU 为 `CST`）。
  - `/tmp/check609_find.py`：**23/23 逐字节一致**（mindepth/path/ipath/empty/
    not/`!`/print0/`wc -c`/文件起始等）。
  - 回归：check608 41/41、check607_cp_mv 24/24、check607_ls_r 4/6（既有 2 组
    边界）、check606_stat 29/45（既有 16 组边界）、check605_find 28/28、
    check604_ls 32/33、check603_cat 252/258。
- 无 UI 改动，未做 QEMU 截图；本轮未产出 EFI/ISO/GPG 签名。

## 已知边界

- `date` 尚不支持 `-f FILE`、`--set`、纳秒精度真实小数 epoch、相对日期
  完整语法（`2 days ago`、`next monday` 等）、`%Z` 本地时区缩写（沿用
  `UTC+08:00`）；`%N` 固定 9 个 0。
- `find` 仍只支持单个起始路径；不支持 `-prune`、`-exec`、`-size`、`-inum`、
  `-newer`、`-printf`、完整 `-o`/`-a`/括号逻辑；多个同类谓词以最后一个为准。
