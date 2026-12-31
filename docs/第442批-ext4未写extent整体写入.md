# 第 442 批：ext4 预分配（未写 extent）区域的整体写入

## 一、问题

441 批把「未写 extent」（`ee_len` bit 15 = 1，`fallocate()` 预分配出来的块）的读取改对了：读出来是零，不再是介质上的残留字节。但写路径当时一刀切拒绝了：

```
[EXT4] write into an unwritten extent is not supported; refused
```

理由是「正确做法要先把 run 拆成未写前缀 + 这一块已写 + 未写后缀，再给从未写过的邻块补零」，这套叶子树手术本驱动没有。

这条拒绝的代价比看上去大：一个 Linux 上用 `fallocate()` 预分配过、或者被延迟分配在后台预读出一大段的文件，在 Novus 里**完全写不进去**——`cp` 往里复制必然失败，文本编辑器保存也必然失败。而「把整段预分配区域一次写满」恰恰是最常见的那种写法：复制一个文件、把缓冲区整块写下去，写的就是 run 的每一个块。

也就是说，缺的不是「任意位置插入」这种高级能力，而是「整段写入」这个基本能力。

## 二、改法

关键观察：**覆盖整个 run 的写入不需要任何树手术**。run 的起点、长度、物理位置都不变，唯一要改的是 `ee_len` 里那一位未写标记。只有「只覆盖一部分」的情形才需要拆分。

`fs/ext4/inode.c` 新增 `static int ext_flag_run(fs, ino, in, lblk, last, mode, run_first, run_len)`：

- `mode 0`（释放）：沿 extent 树走到叶子，找到覆盖 `lblk` 且带未写标记的那一条。要求 `first >= lblk` 且 `first + len - 1 <= last`（本次写入的最后一个块），即**整条 run 都被这次写入覆盖**，否则返回 1（不动介质）；满足则把 `ee_len` 改成 `len & 0x7FFF`。
  - 记录在 inode 自带的根（depth 0，60 字节 `i_block`）里：只改内存里的 `in`，由 `ext4_write()` 末尾那次带校验和的 inode 写发布。
  - 记录在叶块里：改完调 `ext4_csum_extent_block()` 重算校验和，再 `ext4_blk_write()` 写回。写回前先 `wr_snap_extent_leaf()` 快照，沿用既有的 `wr_rollback()` 回滚路径。
- `mode 1`（还原）：按 `first`/`len` 找回同一条，把 bit 15 写回去。用于「标志已清、但某个块没写成功」的收尾。

`ext4_write()` 的改动：

- 命中未写块时先 `ext_flag_run(..., 0, ...)`。返回非 0（只覆盖了一部分 / 介质拒绝）→ 仍然打印原来那句话并 `goto partial`，行为与 441 批完全一致。
- 释放成功则记下 `zero_run_end = run_first + run_len`，并置 `changed = 1`。后续每个落在 `lblk < zero_run_end` 的块**不再从介质读**，而是 `memset(g_blk, 0, block_size)` 后再 memcpy：这些字节在此之前对任何读者都是零，写进去的那部分之外必须继续是零，不能把 `0xBB` 那种残留拉进文件。
- `partial:` 标签处统一收尾：若本次调用释放过 run 却没写全，把 bit 15 写回去，并把 `done` 退回到 run 的首字节偏移。理由很直白——块已经落盘但调用方没被计入的那些块不能因此变得可见；退回之后「已写字节数」和「map 上可见的字节」仍然一致。

这样三个方向都成立：整体覆盖 → 写成功；部分覆盖 → 拒绝且介质一字未动；写到一半失败 → 标志回滚、计数退回、没有半截数据变得可见。

## 三、用例

`scripts/ext4-unwritten-selftest.c` 从 36 条断言扩到 **74 条**（新 §9–§13，另加一个 `g_fail_blk` 让介质对指定块写失败）：

- §9 整段覆盖（`off=2*BS, len=3*BS`）：返回 12288、介质 `40/41/42` 全是 `0xEE`、分配计数 0、无日志；inode 记录里 `ee_len` 变成 3 且 bit 15 清零；`ext4_read()` 读回来就是刚写的数据（不再读成零）；邻块 `30`（`0xAA`）与 `50`（`0xCC`）未受影响。
- §10 从 run 中间起写（`off=2*BS+100, len=3*BS-100`，仍覆盖块 2..4 全部）：允许；块 40 前 100 字节在介质上和读回时都是 **零**（不是残留 `0xBB`），其余是数据。
- §11 只覆盖 run 的一部分（块 2..3，缺块 4）：仍然 `-1`、日志含原句式、`40/41/42` 仍 `0xBB`、inode 记录逐字节未变（`memcmp` 快照）。
- §12 从已写块起写、一直覆盖到 run 末尾（`off=1*BS+100, len=4*BS-100`）：允许；块 31 前 100 字节保留 `0xAA`（读改写，不清零已写数据）。
- §13 释放后第二个块写失败（`g_fail_blk=41`）：`-1`、`ee_len` 的 bit 15 回到 1、`ext4_read()` 该段全长读回**全零**（块 40 的 `0xEE` 已在介质上但不可见）、且没有打印「unwritten run flag not restored」。

## 四、证据

**正向（192.168.1.54）**：`bash scripts/ext4-unwritten-selftest.sh` → `ext4 unwritten extent: 74 checks, 0 failures`，rc=0。本机 msys gcc（`-Wall -Wextra -Werror`）同样 0 failures。

**反向验证**（`C:\msys64\tmp\neg442\`，两版各自只改一处）：

- `A_inode.c`：把释放调用换成 `fr = 1;`（即 441 批「一律拒绝」的行为）→ rc=1，**18 处失败**，覆盖 §9/§10/§12/§13 全部正向路径：
  `FAIL line 299 rc == 3u * BS`、`line 301 g_log_n == 0u`、`line 302/303/304 all_are(medium[40|41|42], BS, 0xEE)`、`line 308 (medium[INO_BLK][0x45] & 0x80u) == 0u`、`line 311 all_are(rd, 3u * BS, 0xEE)`、`line 324 rc == 3u*BS-100`、`line 325 all_are(medium[40], 100u, 0x00)`、`line 326`、`line 327/328`、`line 332`、`line 360`、`line 363/364/365`、`line 366`。
- `B_inode.c`：保留释放，但去掉零填充分支（`else if (lblk < zero_run_end)` → `else if (0)`）→ rc=1，**2 处失败**：`FAIL line 325 all_are(medium[40], 100u, 0x00)`、`FAIL line 331 all_are(rd, 100u, 0x00)`——正是残留 `0xBB` 被拉进文件的那一条。两版互不代办。

**构建（54 上跑，本机不起 msys 窗口）**：`bash /home/zcy/run_build.sh` → `/home/zcy/build.log` 末行 `exit=0`（`[54-build] EFI + ISO ok 2026-12-21T18:21:15+08:00`）。
`out/NOVUS.EFI` md5 `e3402dfbcfb93c7fd417187edf10c82d`（441 批 `2dcb380f…`，变了）；`out/novus-live-1.6.0.iso` 72,955,904 B md5 `33de2b634024679048a912c1950ca00e`。
`objdump -t out/NOVUS.EFI`：`ext4_map_block 0xb6800`、`ext4_read 0xb7410`、`ext4_write 0xb75f0`（441 批 `0xb6390 / 0xb6fa0 / 0xb7180`，整体后移，说明 inode.c 真重编）。

**54 上全套 `ci_host.py`**：**174 PASS / 0 FAIL / `CI_EXIT=0`**（`grep -c '^\[PASS\]'` = 174，`'^\[FAIL\]'` = 0），`[PASS] ext4-unwritten-selftest.sh - 0.564s` 在列。

## 五、本轮没做到的

- **只覆盖 run 一部分的写入仍然被拒绝**。要支持它得把 run 拆成「未写前缀 + 这一块已写 + 未写后缀」，并把两个邻居块补零（新拆出来的未写 run 只能用一个新 extent 表示，还要处理叶子满了要分裂的情况）。这套树手术没做，所以「往预分配区域中间插一个字节」还是失败。
- **跨 run 的分段写入不会一次释放多条 run**：一次调用里可以释放多条（循环逐个处理），但每条都要求被这一整次调用覆盖，跨 run 只有第一段被覆盖时后面的 run 还是拒绝。
- ext4 无 journal 回放的限制不变（KI-05）：释放标志先写叶块、后写数据，中间掉电会留下「标志已清、数据还是旧的」的窗口。这与本驱动既有的「先数据后 inode」顺序不完全一致，属于 ext4 无日志支持本身的老问题，本批没有引入新的写顺序保证。

## 六、待办清单更新

- 待办 3（继续扫降级路径）里「ext4 未写 extent 的写入」这条从「完全拒绝」推进到「整段覆盖可写，部分覆盖仍拒绝」，KI-27 已按新状态改写。
- 待办 1（8 MiB 卷空间偏紧）维持 KI-08「非缺陷」结论；待办 2/5/6 未动。
