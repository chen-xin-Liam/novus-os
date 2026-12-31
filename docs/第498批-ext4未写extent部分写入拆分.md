# 第 498 批：ext4 未写 extent 支持部分写入拆分

## 上游同步

- 开工 `git fetch upstream main`：上游 main **无新提交**，`git rev-list --left-right --count upstream/main...HEAD` 为 `0 58`（`upstream/main` 仍在 `96dc81b`）。
- 工作区干净，HEAD 为第 497 批 `9bfb504`，无未推送半成品。

## 问题

ext4 的「未写 extent」（preallocated / unwritten，`ee_len` bit 15 置 1）在第 442 批只支持**整段写入**：一次写入必须覆盖整条 run（首块到末块都在本次写入范围内）才把未写位清掉；只覆盖 run 一部分的写入（例如往 `fallocate` 预分配文件的中间改几个字节、或跑一次分块/追加写）会打印 `[EXT4] write into an unwritten extent is not supported; refused` 并 `goto partial`，返回 -1 或前半段已写字节数，目标块写不进去。这是 KI-27 里剩下的半边限制。

## 实现：`fs/ext4/inode.c`

- 新增 `ext_split_append()`（行 1562）与 `ext_unwritten_split_block()`（行 1602，约 270 行改动）：
  - 定位 `lblk` 所在的未写 run（depth 0 根、depth 1/2 叶块都走同一套遍历，叶块复用现有 `ext4_blk_read` + `ext4_csum_extent_block_ok` 校验）。
  - 把该 run 拆成「未写前缀（若有）+ 1 块已写 extent + 未写后缀（若有）」，写块号与物理块号按 `lblk - first` 偏移；`ext_split_append` 在重建叶节点时按逻辑块顺序合并相邻且物理连续、未写标志相同的 extent（顺序写一个 run 的多个块最终仍合回一条已写 extent，不把树撑大）。
  - 节点容量检查：根节点 4 项、叶块按 `(block_size - 12) / 12`；先 `apply=0` 干跑构建整棵新叶到 `g_blk3`，满项时返回 1 且不改任何介质或 inode。干跑通过后才写数据块；写成功再 `apply=1` 提交：depth-0 写回 `in->i_block`（随 `ext4_inode_write` 落盘），depth-1/2 重算叶块校验和并 `ext4_blk_write`，写失败把 `g_blk` 里未动的旧叶块写回并返回 -1。
- `ext4_write()` 改动（行 1847 起）：
  - `ext_flag_run()` 返回 0（整段覆盖）保持原路径；返回 1（只覆盖一部分）不再直接拒绝，先 `ext_unwritten_split_block(...,0)` 干跑，满项时打印 `[EXT4] unwritten extent leaf full; write refused` 并 `goto partial`（此块数据尚未写，介质与 inode 逐字节不变）。
  - 干跑通过置 `partial_unwritten=1`；构造块内容时 `lblk < zero_run_end || unwritten != 0` 分支 `memset(g_blk,0,block_size)`，所以写没覆盖的块内字节仍是零（不会把介质残留 `0xBB` 拉进文件）。
  - `ext4_blk_write` 成功后调用 `ext_unwritten_split_block(...,1)` 拆块；失败打印 `[EXT4] write: unwritten extent split failed; refused` 并 `goto partial`（旧叶已回写，块仍保持未写、读出零）。
- 更新 `docs/已知问题.md` KI-27：记录部分写已支持、满叶仍拒绝的边界。

## 测试：`scripts/ext4-unwritten-selftest.c`（74 → 135 条断言）

- 保留并强化原有 §1–§4、§8、§9–§13 与 §13 整段写失败回滚。
- §5 写入未写 run 首块 16 B：`rc=16`、无日志、`allocs=0`、块 40 前 16 B `0xDD` 其余 `0x00`、块 41/42 仍 `0xBB` 且读回零；根 3 项拆成 4 项（`[0..1]已写/[2]已写/[3..4]未写/[5]已写`）。
- §7 已写块跨入未写 run 16 B：`rc=16`、块 31 尾部 8 B `0xEE` 保留原前缀 `0xAA`、块 40 前半 8 B `0xEE` 后半零、41/42 仍 `0xBB`。
- §11 顺序写块 2–3（两轮拆分）：两次拆块合并成一条 `lblk=2 len=2` 已写 extent，总项数仍 4，块 42 保持未写并读零。
- §14 两根因 extent 中间块拆分：`build_inode_two_runs()` 2 项根拆 4 项（`[2]未写/[3]已写/[4]未写`），块 40/42 介质 `0xBB` 且读零、块 41 写入。
- §15 满根拒绝：3 项根中间块拆分需 5 项 > 4，干跑拒绝、无数据写、根与块 40/41/42 逐字节不变。
- §16 depth-1 叶块：根索引指向块 60，拆分后重写叶块（entries 4，`[2]已写/[3..4]未写`），根仍 depth 1，读回 `NOVUS-SPLIT`+零填充。
- §17 depth-1 叶块写失败：`g_fail_blk=60` 时返回 -1、打印 `unwritten extent split failed; refused`、旧叶块回写为 entries 3 且未写 run 完整、读回全零。

## 验证

- 正向：`HOSTCC=/tmp/ccwrapbin/cc bash scripts/ext4-unwritten-selftest.sh` → **`ext4 unwritten extent: 135 checks, 0 failures`（RC=0）**。
- 反向对照：用 `git show HEAD:fs/ext4/inode.c`（旧实现）链接同一份新测试，构建 RC=0、运行 **`135 checks, 40 failures`（rc=1）**（日志 `/tmp/old498_run.out`），失败集中在 §5/§7/§11/§14/§15/§16/§17 等部分写入断言及旧拒绝文案，证明新测试确实钉住本次改动。
- nsh release：`BUILD_RC=0`（仍仅 5 条既有未读赋值警告 + 汇总，`/tmp/nsh498_build.log`）。
- 全套宿主机用例：`make check-host` **`MK_RC=0`、180 PASS / 0 FAIL**（`/tmp/checkhost498.log`）；其中 `shell-exec-selftest.sh` `2732 checks, 0 failures`、`shell-scan-selftest.sh` `196 checks, 0 failures`、`ext4-unwritten-selftest.sh` `[PASS]`。
- 上游独立门禁：`check-memcalls` 13/13、`check-proccalls` 46/46。

## 已知边界

- 不会扩树：根 4 项或叶块满时无法新增拆分项，仍拒绝并打印 `unwritten extent leaf full; write refused`；要支持需向父索引插入新叶节点，本批未做。
- 本批无 UI 改动、未做 QEMU 截图；云主机未产出 EFI/ISO、无 EFI md5；提交无 GPG 签名；待办清单 1)、2)、4)、5)、6) 未动。
