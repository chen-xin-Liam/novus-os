# 第 419 批：写失败留下的残字节，与「没有空闲 inode」的谎报

## 一、为什么补这个用例

宿主机上已有的持久性用例只模拟两种设备：

- `novusfs-crash-selftest` / `ext4-durable-selftest`：写**成功**进缓存，断电后按「最后一次 flush 之前的内容」重建镜像，还模拟了 flush 自身被切断（含半扇区）；
- `novusfs-commit-fail-selftest` / `ext4-*-fail-selftest`：某个写**干净地**返回 -1，介质一个字节都没动。

真实闪存可以两者都不是：一个页编程到一半时控制器报错，USB 盘丢掉一次传输的最后一段再回错误码。驱动只知道「这次写失败」，不知道介质上现在有多少字节是新的。而且这时候**机器不会重启**——shell 还在跑，文件系统带着内存状态继续干下一件事。这个组合此前没有用例覆盖，待办清单第 4 条要的就是它。

## 二、新用例：`scripts/novusfs-partial-write-selftest.c`

`blkdev_write` 在命中故障点时先把请求的**前缀**落到介质上，再返回 -1。前缀有三种：

| 模式 | 落盘内容 |
|---|---|
| 0 | 一个字节都不落（就是旧用例的模型，作为对照） |
| 1 | 请求长度的一半，截到扇区边界 |
| 2 | 一半再加 100 字节，停在扇区内部（扇区里新旧内容混合） |

基线卷：512 块（2 MiB），格式化后建 `/d`，放 4 个单块文件（`f0..f3`），快照成 `base`。随后对三种操作逐个试：

- `creat("g")` + 写满一块；
- `unlink("f1")`；
- `truncate(f2)`。

每个操作先空跑一次数清它发多少设备写（create+write 26 次、unlink 14 次、truncate 11 次），然后第 k 次写失败、三种残留模式各来一遍，共 54 个镜像。

每个镜像的验收标准，都是在**同一个挂载**上继续做事，再重新挂载后检查：

1. 失败之后卷还能用：立刻 `creat("probe")` 并写满一块必须成功（失败不该把卷弄死）；
2. 重新挂载成功，`/d` 还在；
3. 每个文件要么 0 字节、要么整块且内容逐字节正确——不允许半个文件；
4. **记账精确**：`free == 基线 free - (活 inode 现在占的块 - 基线占的块)`，并且每个被 inode 指到的块在位图里都是「已用」；
5. 探测文件读回来内容正确。

结果：**54 个镜像全部干净**，`100 checks, 0 failures`。也就是说 NovusFS 的 WAL 回滚在这条路上是站得住的——写失败了、介质上留了半截，它既没有把半截当成功，也没有在下一次提交里把半截当旧内容。

## 三、顺带抓到的谎报：「no free inode」

把故障点打在 `creat` 的第 1 次写（正好是 `novusfs_inode_alloc()` 往 inode 表里写新 inode 的那一次），串口打出：

```
[NOVS] creat: no free inode
```

而这块卷的 inode 表有 1024 个 inode、当时只用了 92 个。真相是：`novusfs_inode_alloc()` 用 `0` 同时表示两件完全不同的事——

```c
if (novusfs_read_block(fs, fs->sb.inode_tbl_start + b, fs->scratch) != 0) {
  return 0;                     /* 介质读失败 */
}
...
if (novusfs_write_block(fs, fs->sb.inode_tbl_start + b, fs->scratch) != 0) {
  return 0;                     /* 介质写失败 */
}
...
return 0;                       /* inode 表真的满了 */
```

而 `creat()` / `mkdir()` 只看到 0，就统一打印「no free inode」。用户看到的是「盘满了」，实际上盘是好的、设备刚刚报过错——这是最没法行动的一种错误信息。

修法（`fs/novusfs/inode.c`、`fs/novusfs/novusfs.c`、`fs/novusfs/novusfs.h`）：

- `novusfs_fs_t` 增加 `alloc_err`，语义与既有的 `lookup_err` 一致：只在「介质出错」时置 1，函数入口清零；
- 读表失败、写表失败两处置 1，表真的扫完没有空位时保持 0；
- `creat`/`mkdir` 的 `ino == 0` 分支按 `alloc_err` 分叉打印 `inode table write failed (device error)` 或 `no free inode`。

用例里加了定向断言：在 `creat` 的前 8 次写里逐个制造失败，恰好有一次会命中 inode 表写，此时必须 `creat` 返回 0 且 `fs.alloc_err == 1`，紧接着在同一个挂载上重试必须成功、`alloc_err` 回到 0；其余各次失败必须 `alloc_err == 0`。

## 四、证据

- 新用例：`[PARTIAL-TEST] 100 checks, 0 failures`（54 个镜像、1144 次 flush）。
- 反向验证：把 `inode.c` 里写失败那行的 `fs->alloc_err = 1u;` 换成注释，同一份用例立刻报 `98 checks, 1 failures`（`saw_dev_err == 1` 不成立）；恢复后回到 100/0。
- 构建：`cmd /c C:\msys64\tmp\build_sync.cmd` 末行 `exit=0`，镜像 72,972,288 B，md5 `3B56A0ED76E88B30BFFD3C4796DBA4AC`。
- 全套宿主机用例：**159/159 pass**（`out/ci/host/report.json` 的 `ok=true`，`results` 159 条无 `status != pass`），其中 `novusfs-partial-write-selftest.sh.log` 就是上面的 100/0。新用例已加进 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`，从下一个 158 变成 159。
- QEMU 实跑：镜像里 NovusFS 是系统卷，改动必须过开机。`n420.iso`（vm 侧 `md5sum` = `3b56a0ed76e88b30bffd3c4796dba4ac`，与 Windows 侧一致）在 `q35 + OVMF + 1024×768` 启动到桌面，串口有 `[info] [BOOT] mounts applied` / `[USER] Hello, Novus!`，截图里任务管理器与设置正常（7 个任务、3 个窗口）。

## 五、如实说明

- 新用例没有发现 `fs/novusfs` 的记账错误，它证明的是「这条路上没有缺陷」，不是「修掉了一个缺陷」；本轮真正修掉的缺陷是三节那条谎报（`alloc_err`）。
- **未覆盖的残留风险**：如果 inode 表那一块写失败且介质上留了半截，那个槽里的 `mode` 已经是「已用」，`novusfs_inode_alloc()` 之后会永久跳过它——每个这样的失败漏掉一个 inode 槽（1024 个，且不会影响块记账）。本轮没有修：要修得给 `inode_alloc` 加一块 4 KiB 备份缓冲（内核栈放不下，得从 `novusfs_alloc` 拿）或把 inode 分配走 WAL，属于结构性改动，本地用例也验证不了「介质上真有半写 inode」之外的东西。已记录，留给后续批次。
- 用例只覆盖 NovusFS；ext4 侧的同类模型（写失败带残留）还没补。
