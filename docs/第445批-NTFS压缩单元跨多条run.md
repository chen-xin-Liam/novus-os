# 第 445 批：压缩单元被拆到多条 run 的 NTFS 压缩文件整条读不出来

## 1. 问题

第 444 批给 NTFS 补了 LZNT1 解码器，压缩文件从「一律拒绝」变成「能读」。但那条实现里有一处过强的假设：`ntf_data_read_lznt1()` 读出单元负载时，只从 run 表里挑出**起点 VCN 正好等于单元首簇**的那一条 run，然后要求它的 `count` 不小于本单元的已分配簇数：

```c
if (cover == NTFS_MAX_RUNS || at->runs[cover].sparse != 0u ||
    at->runs[cover].vcn != vcn0 ||
    at->runs[cover].count < allocated) {
  ntf_data_lznt1_bad(rec);   /* is LZNT1-compressed and a compression unit does not decode */
  goto fail;
}
if (ntf_read_clusters(fs, at->runs[cover].lcn, allocated, raw) != 0) { ... }
```

NTFS 从来没有承诺「一个压缩单元一定落在一个 extent 里」。Windows 在碎片化卷上压缩文件时，一个单元的 16 个簇（缺省 `comp_exp=4`）完全可能分成两三条 run；先压缩、后来又被追加过的文件也是这种形态。这些文件在 444 批里不是解码失败，而是**卡在拼负载这一步**——解码器本身一点问题没有，却把整个流按「损坏」拒绝，用户看到一个能列出、永远打不开的文件。

## 2. 改法

`fs/ntfs/ntfs_core.c` 的压缩分支改成按 VCN 顺序把落在单元内的各条 run 接起来：

```c
      UINT32 got = 0u;
      UINT64 expect = vcn0; /* next VCN the payload still has to cover */
      UINT64 end = vcn0 + allocated;
      int    tiled = 1;

      for (i = 0u; i < at->n_runs && expect < end; i++) {
        UINT64 r0 = at->runs[i].vcn;
        UINT64 r1 = r0 + at->runs[i].count;

        if (r1 <= expect) {
          continue; /* entirely before the payload */
        }
        if (r0 > expect || at->runs[i].sparse != 0u) {
          tiled = 0; /* hole inside the payload */
          break;
        }
        expect = (r1 < end) ? r1 : end;
      }
      if (tiled == 0 || expect != end) {
        ntf_data_lznt1_bad(rec);
        goto fail;
      }
      if (ntf_run_read(fs, at->runs, at->n_runs, ustart, raw,
                       (UINT32)(allocated * fs->cluster_size)) != 0) {
        goto fail;
      }
```

要点：

- 单条 run 覆盖整个单元的老布局仍然走同一条路径（`expect` 一次跳到 `end`），行为与 444 批完全一致；
- 多条 run 时要求它们**从单元首簇开始无缝铺满**已分配簇。负载中间出现洞（`r0 > expect`）或稀疏段，字节位置就会整体前移，解码出来的内容是错的，因此仍然判畸形并拒绝整条流——宁可拒绝，也不交出一份「长度对、内容错」的副本；
- 读负载改用 `ntf_run_read()`，与 raw 单元走同一个函数，不再有「一条 run 直接 `ntf_read_clusters`」的特殊路径，也就不再有第二个假设：单元尾部未分配的簇不会被读（只读 `allocated * cluster_size`），尾部补零仍由解码后的 `got < unit_bytes` 分支负责。

`cover` 变量随之删除。

## 3. 用例

`scripts/ntfs-compressed-selftest.c` 从 151 条断言扩到 **168 条**，新增 §N。

要让一个单元真的跨簇，负载必须大于 4096 字节：LZNT1 的单个 chunk 负载上限就是 4096 字节（12 位长度字段），所以「短于一个簇的负载」根本到不了第二个 extent。§N 因此造了两个**纯字面量** chunk（每组 8 个 token 全是字面量 → 每组 9 字节：1 字节 flags + 8 字节字面量），每 chunk 300 组 = 2700 字节负载、2400 字节输出：

- 文件 4800 字节（两个 chunk 的输出），`ntfs_create_with_data()` 分配 2 个簇；
- 手工编码 5404 字节的流：chunk0 头在 0，chunk1 头在 2702，chunk1 一直写到 5404 —— **跨过 4096 字节的簇边界**；
- 新加的 `set_data_runs(rec, vcns, lcns, counts, n)` 重写 `$DATA` 的 runlist（顺带按 run 长度重算 `0x28` 分配大小，稀疏 run 用 `~(UINT64)0` 表示），把布局改成「vcn0 1 簇 @lcn0 + vcn1 1 簇 @lcn1」，`lcn1` 取自另一个文件 `spare.bin` 的簇，负载分两段写进这两个不相邻的簇；
- 断言：`ntfs_data_read(..., 4800u)` 返回 4800 且逐字节等于原文；
- 负例：把第二条 run 换成同样长度的稀疏段（负载中间有洞）→ 返回 -1，且调用方缓冲首尾都还是 `0xEE`（一个字节都没被写）。

`set_data_runs()` 的偏移字节数按有符号范围挑（1–7 字节），长度按实际值挑，写完检查不越过属性末尾，所以 fixture 自己出错会打印 `fixture: ...` 而不是悄悄写坏记录。

## 4. 证据

- 正向：本机 msys gcc（`-Wall -Wextra -Werror`，`HOSTCC=gcc`）
  - `scripts/ntfs-compressed-selftest.sh` → `ntfs compressed/encrypted selftest: 168 checks, 0 failures`
  - `scripts/lznt1-selftest.sh` → `28 checks, 0 failures`（解码器未改动，确认没被带坏）
- 反向：把 444 批的单 run 规则放回压缩分支（进循环前置 `tiled = 0`），同一用例变成
  `FAIL line 651: ntfs_data_read(&fs, zrec2, 0u, got, 4800u) == 4800`、
  `FAIL line 652: memcmp(got, want, 4800u) == 0`、`168 checks, 2 failures`；
  改回复跑 168/0。这两条正是 §N 的正向断言，说明用例确实咬住了「拼负载」这一步。
- 构建（内网 192.168.1.54）：`/home/zcy/build.log` 末行 `exit=0`
  （`[54-build] EFI + ISO ok 2026-12-21T19:36:52+08:00`），`out/NOVUS.EFI` md5
  `6e16ead6b2a3ee93a51b427e18663518`（444 批 `8022a67c…`，变了），
  `out/novus-live-1.6.0.iso` 72,955,904 B md5 `cb3a2acaaabe687cba8d743459671b84`。
- 全套宿主机用例（54）：`ci_host.py` **175 PASS / 0 FAIL / `CI_EXIT=0`**。
- 本轮无 UI 改动，未做 QEMU 截图。

## 5. 本轮没做到的

- 压缩文件的**写与 truncate** 仍然拒绝（不会重新编码）；EFS 仍然没有解码器。这两条与 444 批一致，是有意保留的边界。
- 单元内负载有洞的情况仍判畸形——在真实卷上这该由 `chkdsk` 修，本驱动不去猜「洞里的字节原本是什么」。
- 用例里的分片布局是手工构造的：`set_data_runs()` 直接改写记录里的 runlist，没有经过分配器。真实 Windows 压缩卷上的端到端验证仍然缺一个带压缩目录的 NTFS 镜像。
- 只覆盖了 `comp_exp = 4`（16 簇单元）下的分片；`2..6` 其它指数的分片没有单独造例（同一段代码，路径一致）。

## 6. 待办更新

- 原待办 2（浏览器其它 scheme/URL 缺口：`file://`、IPv6 字面量）仍未动；KI-19 / KI-10 保持。
- 原待办 3（继续扫 `kernel/sched.c`、`kernel/ahci.c`、`fs/novusfs.c`、`fs/ntfs.c`、`fs/ext4.c` 的 TODO 与降级路径）本批取的是 `fs/ntfs` 的上一批遗留边界，下一轮可继续。
- 原待办 4（宿主机用例补非理想设备）：NovusFS 已有 `novusfs-crash-selftest.sh` 覆盖「写缓存丢失 + 撕裂写」两种模型，ext4/NTFS 侧仍只有单点写失败桩（`g_fail_blk`），没有扇区级撕裂。
- 原待办 5/6（UI 可截图缺陷 KI-13/KI-14、长会话键盘彻底不来）未动，仍是最有价值的两条开放问题。
