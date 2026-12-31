# 第 554 批：nsh `sed` 分组重复上限、`--follow-symlinks`、地址校验与 `n`/`N` 范围状态机

日期：2026-12-23
分支：`fix/nightly-bugfixes`
基线：`d4980f6aa3454f3eff2064ef5916936aea90016f`（第 553 批）
上游同步：`git fetch upstream main` 后 `git rev-list --left-right --count upstream/main...HEAD` = `0 114`，上游 `main` 无新提交（`upstream/main=96dc81bfd9076fa1250e268b41187e35958d48a0`）。

## 修改文件

- `apps/src/shell/sed.rs`：4998 行、170334 B，MD5 `c7ec1d602f5f6abfdb9a8bd992e7d443`。
- `scripts/shell-exec-selftest.rs`：9906 行、628211 B，MD5 `c57a7ccd2c1b976656e787481b875a03`。

## 修复项

1. **分组重复上限由 16 提升到 128**：`match_group_quant` 的 `MAX_REP` 从 16 改为 128（递归深度上限 256，为外层模式节点保留余量）。`\(a\)\{17\}`、`\{32\}`、`\{64\}`、`\{100\}`、`\{128\}` 以及 `\(a\)\{17,32\}` 现在与 GNU sed 4.8 一致，不再在 17 次以上静默不匹配；129 次以上仍受新上限约束。
2. **GNU 兼容 `--follow-symlinks` 选项**：长选项表加入 `follow-symlinks`，支持 `--follow-symlinks` 与唯一前缀 `--follow` 作为无操作（nsh VFS 无 symlink 语义）；`--follow-symlinks=x` 报 `sed: option '--follow-symlinks' doesn't allow an argument`（rc=1）；与 `-n`、`-i` 组合均正常。
3. **地址数量校验补全**：`:` 标签命令带地址时报 GNU 文案 `sed: : doesn't want any addresses`（`1:x`、`1,2:x`、`1!:x` 均 rc=1），仅带否定号而无地址的 `!:x`、`! :x` 保持合法；`q`/`Q` 带范围地址（如 `1,2q`、`1,2Q`、`1,2!q`）报 `sed: command only uses one address`，单个地址或仅否定号的 `1!q`、`q`、`Q` 保持合法。
4. **`n`/`N` 后的范围地址状态机修复**：
   - 数字起始地址在跳过行后仍可启动范围（例如 `n`/`N` 消费了起始行，或 `1,2n;p`、`1,3n;p`）：不再要求行号精确等于 a1，改为 `行号 >= a1`；当行号同时超过 a1 与数字终点 a2 时标记 `range_done`，避免范围结束后重新启动。
   - 反向数字范围 `3,2`、`1,0`、`2,0` 在起始行立即匹配并结束（`3,2c X`、`3,1p`、`1,0p` 等既有用例恢复通过）。
   - 活动中的数字范围若行号已超过 a2（例如 `1,2!p;n` 中 `n` 消费了第 2 行），命令不再匹配该行并结束范围；相对终点 `+N`、`~N` 与正则终点不在 `n`/`N` 内部提前关闭，而是按 GNU 行为在下一次执行到该命令时判定（`1,2!p;n`、`1,~2!p;n`、`1,+1!p;n`、`1N;1,/ab/p` 等对齐）。
   - 全部 `1,2n;p`、`1,3n;p`、`1,2!p;n`、`1N;1,2p`、`1N;1,/ab/p`、`1~2N;1,2P` 等 22 组定向用例与 GNU 一致。

## 验证

- 新增 `test_shell_posix_554`：47 条用例覆盖分组重复 17/32/64/100/128、重复区间、`--follow-symlinks`/`--follow`/`-i`、`:` 与 `q`/`Q` 地址诊断、以及 `n`/`N` 范围状态机；均与宿主 GNU sed 4.8（`LC_ALL=C`）逐项对照：成功用例 stdout 逐字节一致，失败用例双方均非 0 退出并校验 nsh 错误文案。
- 随机差分：最终代码对 1500 组随机 sed 脚本（含 `n`/`N`、数字/正则/相对/反向范围、取反与 `-n`）与 GNU sed 4.8 对照，0 处行为不一致。
- `shell-exec`：`[SHELL-EXEC-TEST] 5148 checks, 0 failures`（上批 5101，新增 47）。
- `shell-scan`：`[SHELL-SCAN-TEST] 196 checks, 0 failures`。
- nsh release 交叉构建：`BUILD_RC=0`（`/tmp/nsh_build_554.log`，仅既有 5 条 warning）。
- 宿主机全套：`CHECKHOST_RC=0`，`180 PASS / 0 FAIL`（`/tmp/checkhost_554.log`）。
- 宿主调用检查：`check_memcalls` 13/13、`check_proccalls` 46/46。

## 边界与未完成项

- 分组重复上限现为 `MAX_REP=128`（129 次以上不匹配）；可空重复捕获组选择（如 `\(a*\)\{2,3\}`、`\(a*\)\{0,2\}` 等）仍未完全对齐 GNU；`--posix`/`--debug`、多字节 collating locale、GNU 错误位置前缀、`--help`/`--version` 文本与 `nsh awk` 仍未实现。
- 本批无 UI 改动，未做 QEMU 截图；当前执行环境为 Linux 云主机，无法运行 Windows `build_sync.cmd`、未产出 EFI/ISO 镜像与 EFI md5、无 GPG 签名。
