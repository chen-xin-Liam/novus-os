# 第 422 批：撕裂的 inode 表写会永久吃掉一个 inode

## 现象

设备（U 盘、SD 卡、虚拟机磁盘）对一次 4 KiB 写返回失败，但请求已经打到介质上、落了
一部分扇区才报错——也就是「撕裂的写」。这一批盯的是 NovusFS 的 inode 表：

- 失败的那次 `creat` 返回 0，`fs->alloc_err` 已经置 1，调用方会把它当设备错误报出来，
  这部分第 419 批已经修好。
- 但**介质上**那个被选中的 inode 槽，`mode` 已经是 `NOVUSFS_IFILE`/`NOVUSFS_IDIR`，
  而没有任何目录项、没有任何 inode 号指向它。
- `novusfs_inode_alloc()` 只把 `mode == NOVUSFS_IFREE` 的槽当作空闲。于是一个撕裂写
  永久吃掉一个 inode 槽：1024 个里少一个，重挂载、重启、fsck 都不会把它还回来
  （`novusfs_inode_free()` 需要一个 inode 号，而这里恰恰没有号）。
- 一块 inode 表 4 KiB 装 32 个槽。`creat` 总拿扫描顺序上的第一个空槽，所以同一次故障
  反复发生时吃掉的总是同一个（下一个）槽，速度是「每失败一次一个」。

第 419 批的结论里记的就是这条未修项：「inode 表写失败且介质留半截时，该槽 `mode`
已是已用，`novusfs_inode_alloc()` 之后永久跳过 → 每次漏一个 inode 槽；修需 4 KiB
备份缓冲（内核心栈放不下，得走 `novusfs_alloc`）」。

## 根因

`novusfs_inode_alloc()` 是「整块读、改一条 128 字节记录、整块写回」：

```
novusfs_read_block(fs, inode_tbl_start + b, fs->scratch);   /* 旧镜像 */
memcpy(fs->scratch + off, &in, sizeof(in));                 /* 打进新记录 */
novusfs_write_block(fs, inode_tbl_start + b, fs->scratch);  /* 整块写回 */
```

写失败时函数只置 `alloc_err` 并返回 0。此时 `fs->scratch` 里那份**旧镜像**是这张块在
内存里唯一的另一份拷贝——一返回就从调用栈上消失，之后再没有任何地方能重建它
（重新读盘读到的是撕裂后的内容）。

## 修法

只改 `fs/novusfs/inode.c` 的 `novusfs_inode_alloc()`：找到空槽后，先把旧镜像复制到
一块临时缓冲，再打补丁、再写；写失败就把旧镜像整块写回去。

- 缓冲从文件系统自己的分配器拿（`novusfs_alloc(NOVUSFS_BLOCK_SIZE)`），和 mount()
  拿 `scratch`/`blkbuf`/`walbuf` 的是同一个池。内核心栈放不下 4 KiB 帧，这条是唯一
  可行的来源。
- 分配失败（堆压力）时退回旧行为——不炸，只是仍然会漏一个槽，符合「尽力而为」。
- 回写本身也失败时打 `[NOVUSFS] inode table block left torn; a slot is lost`，
  不假装成功。
- 回写的是**整块**而不是单个扇区：一个槽 128 字节、8 个槽挤在一个 512 字节扇区里，
  只回写一个扇区会连带改掉同扇区的 7 个邻居，而旧镜像里那 7 个邻居本来是对的就该
  一起回去。

## 证据

新增用例在 `scripts/novusfs-partial-write-selftest.c`（第 419 批那个「写一半再报错」
的失败模型上扩展），三处改动：

1. 设备模型加一种残留形状 `frac_mode == 3`：整次写只有**最后一个扇区**没落。
   原来的 0（一字节不落）/1（半块）/2（半块+100 字节）都只覆盖块的前半部分，而
   `creat` 拿到的空槽在块 2 的偏移 3456（第 7 个扇区）——用前三种残留模型根本打不到
   那条记录，用例会「通过但什么也没证明」。
2. 新增 `count_used_inodes()`：直接从镜像里按 128 字节步长数 `mode != IFREE` 的槽，
   不经挂载实例——要证明的就是「以后的挂载（或取证工具）看到的是什么」。
3. 新增 `first_free_slot()`：找出分配器接下来要拿的那个槽和它在块内的偏移，并断言
   「这个偏移 + 一条记录 ≤ 本次撕裂残留能覆盖到的范围」，防止用例退化成空转。

断言链（`main()` 里 `saw_dev_err == 1u` 之后）：

- 先扫出 `creat` 里那一次 inode 表写是第几个设备写（只有它会置 `alloc_err`）；
- `used0` = 失败前的已用槽数；
- 用 `frac_mode = 3` 打这一枪：`creat` 返回 0、`alloc_err != 0`；
- `used1 == used0`（撕裂后释放回槽位）；
- 同一次挂载再 `creat` 成功，`used2 == used0 + 1`。

结果：

```
  inode slot 92 at offset 3456 of its block is the one the failed create picks
[PARTIAL] torn inode-table write at device write 1: inodes in use 91 -> 91 -> 92
[PARTIAL] 54 trials, 1148 flushes, 111 checks, 0 failures
[PARTIAL-TEST] 111 checks, 0 failures
```

（91 个已用槽不是 6 个文件：`novusfs_format()` 会种下 `/Novus` 系统树，根、`/d`、
`f0..f3` 加进去一共 91 条。）

反向验证：把回写条件临时改成 `if (0 && before != NULL && ...)`（即第 419 批的行为），
同一条用例立刻失败，且失败点正是行为断言：

```
FAIL line 725: used1 == used0
  torn inode-table write consumed 1 slot(s) (used0=91 used1=92, fail_at=1)
FAIL line 737: used2 == used0 + 1u
[PARTIAL] 54 trials, 1148 flushes, 111 checks, 2 failures
```

其余证据：`build_sync.cmd` 末行 `exit=0`，镜像 72,972,288 B，md5
`78659D43B13A3136D73071C22FC11A59`（与第 421 批 `13F0EFAC…` 不同）；全套
`ci_host.py` 160/160 pass。

本批虽未改 UI，但 inode 分配在开机（挂载系统卷并创建/打开文件）时会走，所以照样
在 QEMU 里放了一次新镜像：云主机侧 `n422.iso` 的 md5 与 Windows 侧一致
（`78659d43b13a3136d73071c22fc11a59`，72,972,288 B），q35 + OVMF 从光盘启动，
串口走到 `[info] [BOOT] mounts applied`、`fileman/taskman/settings up`、
`[USER] Hello, Novus!`、`nxprobe: NX enforced`，HMP `screendump` 截图桌面正常
（设置窗口「运行时间 0 分 6 秒」、「7 个任务 · 3 个窗口」、内存 41/2999 MB），
串口里 `warn|error|torn|NOVUSFS` 匹配行数为 0——本次新加的回写分支没有被触发，
新代码也没有把正常路径拖坏。

## 如实说明

- 回写是尽力而为：设备连回写也拒绝时只剩一行日志，那个槽仍然丢——和 ext4 第 420 批
  的处理同一档位。
- 一次分配多一次 4 KiB 临时分配（只在 `creat`/`mkdir` 路径上），堆紧张时退回旧行为。
- inode 表仍然每块 32 个 inode、仍没有独立的引用计数块；本次没有把 inode 分配搬进
  WAL（那会把一条 `creat` 的提交点提前，属于结构性改动）。
- 只覆盖 inode 表这一处「整块读改写」的元数据路径；数据块与目录块半截写的语义在第
  419 批的模型里已经覆盖。
