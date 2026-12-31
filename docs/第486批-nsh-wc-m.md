# 第 486 批：nsh `wc -m` UTF-8 字符计数

## 问题

nsh 的 `wc` 只接受 `-l`/`-w`/`-c`。`wc -m file`（按字符数统计）被当作未知选项拒绝：

```
wc: invalid option -- 'm'
usage: wc [-l] [-w] [-c] [file...]
```

rc=2，脚本里常用的“按字符而不是字节统计”不可用。

## 改法

`apps/src/shell/cmds.rs`（+66 −4 行，284637 B）：

- `WcSel`、`parse_wc_flags` 增加 `m` → `chars` 选择位；`--` 之后仍按文件名处理；usage 更新为
  `usage: wc [-l] [-w] [-m] [-c] [file...]`。默认（未指定选项）仍是行/词/字节三项，不额外输出字符数。
- `WcCount` 新增 `chars` 与 UTF-8 流式状态（`utf8_rem`/`utf8_cp`/`utf8_min`）。
  `parse_wc_flags`/`WcCount::feed` 逐块喂字节：跨 4 KiB 读取边界拆开的多字节序列仍算一个字符；
  过短编码、代理区、超范围码点、孤立续字节、截断序列都不计数（与 UTF-8 locale 下 GNU `wc -m` 一致）。
- `print_wc_line` 按 GNU 列序输出 行/词/字符/字节；文件模式、`-` 标准输入模式与多文件 `total`
  的汇总都累加 `chars`。

## 用例（`scripts/shell-exec-selftest.rs`，+27 行，281588 B）

新增 `test_shell_posix_486`（9 组）：

1. UTF-8 文件 `printf '中a\n' > /wcm1; wc -m /wcm1` → `3 /wcm1`；
2. 管道 `printf '你好世界\n' | wc -m` → `5`；
3. 组合 `wc -cm /wcm1` → `3 5 /wcm1`（字符在字节前）；
4. 组合 `wc -mw /wcm1` → `1 3 /wcm1`（词在字符前）；
5. 默认 `wc /wcm1` → `1 1 5 /wcm1`（仍不输出字符数）；
6. 多文件 `wc -m /wcm2 /wcm3` → 各自字符数 + `4 total`；
7. `printf 'éé' | wc -m -` → `2 -`；
8. 非法字节 `printf 'a\377b' | wc -m` → `2`；
9. 未知选项 `wc -q /wcm1` rc=2 且 usage 含 `[-m]`。

## 证据

- 反向对照（保留新测试、换回修前 `cmds.rs`）：`[SHELL-EXEC-TEST] 2223 checks, 8 failures`
  （7 组 `-m` 用例收到 `invalid option -- 'm'` + 1 组 usage 旧文案），日志 `/tmp/sel486_before.out`。
- 修后：`[SHELL-EXEC-TEST] 2223 checks, 0 failures`（`/tmp/sel486.out`）。
- `scripts/shell-scan-selftest.sh`：`196 checks, 0 failures`（`/tmp/scan486.out`）。
- nsh release 构建（`x86_64-unknown-none`，bin nsh）：`BUILD_RC=0`（`/tmp/nsh486_build.log`）。
- 全套宿主机用例：`make HOSTCC=/tmp/ccwrapbin/cc check-host` → `MK_RC=0`，**180 PASS / 0 FAIL**
  （`/tmp/checkhost486.log`）。
- 上游同步：`git fetch upstream main` 后 `upstream/main...HEAD` = `0 45`，上游 main 无新提交
  （`4fb1634079477109fba520e3d1046f7efa186d86`）。

## 说明与限制

- 本批只改 nsh 用户态，不涉及 UI，未做 QEMU 截图。
- 云主机仍缺 `x86_64-w64-mingw32-g++`/clang 兼容工具链，未产出完整 EFI/ISO，无 EFI md5。
- 待办清单 1)、2)、3)、5)、6) 及 `wc -L` 等其它选项本批未动。
