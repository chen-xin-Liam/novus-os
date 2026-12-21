# 第 426 批：NTFS 多记录索引目录可写（叶子路由 + 按记录改大小）

日期：2026-12-21
涉及文件：`fs/ntfs/ntfs_dir.c`、`scripts/ntfs-index-selftest.c`

## 现象

Windows 上的目录一旦超过一条 `INDX` 记录（一个 4 KiB 记录大约装十几到几十个名字，
几百个文件的目录必然如此），Novus OS 里对它**任何写操作都失败**：

- 新建文件/目录：失败，串口打 `[NTFS] directory index has N INDX records; write refused`
- 删除、改名：同样失败
- 文件写大之后 `ls` 显示的大小一直是创建时的长度（`[NTFS] size update: parent index has N INDX records; sizes left stale`）

读是正常的（`ntf_index_walk` 早就会把多条记录平铺着走），所以这个缺口长期表现为
"能看不能写"：`ls` 看得见，`cp`/`mkdir`/`rm` 全都报错。

## 根因

写路径只实现了两种形状：

1. 整个索引住在 `$INDEX_ROOT`（resident，单记录）；
2. `$INDEX_ALLOCATION` 里**只有一条**记录，于是可以直接整条重写。

`ntf_index_update()` 看到 `nrec != 1` 就直接 `return -1`，代码里留着一句
`/* the tree editor is not implemented */`。`ntf_index_set_size_x()` 同样在
`nrec != 1` 时返回 1（"sizes left stale"），并且只把记录 0 读进来改。

而 `ntf_indx_write()` 也只会写 `VCN 0`：`ntf_run_write(..., 0u, buf, rsize)`。哪怕
外面把目标记录算对了，写回去也只会落在第一条记录上。

## 修法

### 1. 记录能按 VCN 写

`ntf_indx_write(fs, dir, vcn, buf, rsize)` 现在按 `(UINT64)vcn * rsize` 定位，写的是
那一条记录，不再永远是第 0 条。原来的单记录路径传 `vcn = 0`，行为不变。

### 2. 一层多记录树按"分隔符区间"路由

NTFS 的索引根为每个子记录保留**一个带名字的分隔符**（`NTFS_IDX_HAS_CHILD` +
紧跟 key 的 8 字节子 VCN）。子记录里装着"排在该分隔符之前、排在前一个分隔符之后"
的名字。`ntf_leaf_route()` 就是把这个区间算出来：

- 名字 == 某个分隔符的名字 → 这条 entry 住在 `$INDEX_ROOT` 里，不在叶子里，**拒绝**
- 名字排在第一个比自己大的分隔符之前 → 落到该分隔符指向的记录，区间 = (前一个分隔符, 自己)
- 找不到这样的分隔符（排在最后一个分隔符之后）→ 没有记录拥有它，**拒绝**
- 分隔符没有名字（只有子 VCN）→ 无法判断区间，**拒绝**

路由到记录后还要过三道闸，任何一道不过都不写：

- 记录里出现 `NTFS_IDX_HAS_CHILD` → 树不止一层，`拒绝`（读路径本来就只平铺一层，
  写更不该猜）
- 记录里的名字不在它自己的分隔符区间内 → 树本身不一致，**拒绝**（重写会把不一致
  扩散成"写成功"）
- 删除时名字不在该记录里 → 路由与记录矛盾，**拒绝**（否则会"删除成功"但什么都没删）

最后才调 `ntf_index_block_update()` 重建这一条记录。叶子溢出（`nvlen > rsize - 0x18`）
照旧返回 −1 → 创建失败，不会溢出到相邻记录去破坏根的分隔符顺序。

### 3. 大小更新遍历所有在用记录

`ntf_index_set_size_x()` 不再只看记录 0：它按 `$BITMAP` 走遍所有在用的记录，找到
真正含这个 MFT 记录号的那一条，`ntf_index_patch_range()` 改完再按 VCN 写回。整圈都
没有这条 entry 才打 "sizes left stale"。

## 证据

### 用例（`scripts/ntfs-index-selftest.c`）

- 新增 `build_dir_n()`（可给多分隔符，每个分隔符指向自己的 VCN），`build_dir()` 变成
  单分隔符包装，老用例一行未改。
- 新增 `record_has_name()` / `record_has_u64()`：直接从镜像里按记录读原始字节，验证
  名字/大小**落在哪一条记录**，而不是只依赖 `ls` 的输出。
- 新增三段：

| 用例 | 内容 |
| --- | --- |
| 22 | 2 条 4 KiB 记录 + 分隔符 `m`/`z`。`c3` 落在记录 0、`x9` 落在记录 1（两边都反向断言"另一条记录里没有"）；`zz9`（排在最后分隔符之后）与 `m`（根里的分隔符）被拒；从两条记录各删一个名字成功；`ntfs_size_sync(made, 8192, 9000)` 返回 0 且 9000 出现在记录 1、不在记录 0 |
| 23 | 1 KiB 记录塞满 9 个 8 字符名（936/944 字节）。再建一个 `a0f00000` 必须失败，两条记录里都不许出现这个名字，列表仍是 18 个 |
| 24 | 记录 0 里放了 `p9`（大于分隔符 `m`）：树本身不一致，创建 `c0` 必须被拒且不落盘 |

- 正向：`[NTFS-INDEX-TEST] 283 checks, 0 failures`（上一批 267）。
- 反向 1：把 `ntf_index_leaf_update()` 关掉（等同于本批之前的 "not implemented"）→
  **15 failures**（c3/x9 创建、列表、两次 unlink、9000 大小）。
- 反向 2：`ntf_index_set_size_x()` 的遍历改回只走 `vcn < 1` → **1 failure**
  （`record_has_u64(...,1u,9000)` 失败），说明大小更新确实需要到达记录 1。
- 其余 NTFS 用例全绿：rename 147 / mkdir-dot 196 / append 71 / trunc 70 / free 61 /
  geometry 92 / name 90 / promote 102 / io 43 / durable 21，全部 0 failures。

### 构建与启动

- `build_sync.cmd` 末行 `exit=0`，镜像 72,988,672 B，md5 `4A4BB6E38BF69F2F590058C45A607E5B`。
- 全套宿主机用例 `162/162 pass`。
- QEMU（q35 + OVMF，光盘启动）：串口 `live root from RAM` / `mounts applied` /
  `fileman/taskman/settings up` / `Hello, Novus!` / `nxprobe: NX enforced` /
  `DWM double buffered`，`warn|error|fail` 计数 0；截图 1024×768 桌面正常
  （设置窗口「运行时间 0 分 27 秒」「7 个任务 · 3 个窗口」「41 / 2999 MB」，任务栏 21:44 / 2026/12/20）。
  本批是文件系统驱动改动，QEMU 只作回归证据：镜像里没有 NTFS 卷可供真机验证。

## 未做（如实说明）

- **不分裂记录**：目标叶子满了就失败（用例 23 就是这条）。真正的 B 树分裂要重写
  `$INDEX_ROOT` 的分隔符、可能要扩 `$INDEX_ALLOCATION` 的簇，属于下一步。
- **名字正好是根里的分隔符**时仍然拒绝（`$INDEX_ROOT` 里的 entry 要"用子记录里
  最大的名字顶上"才能删，涉及 resident 属性长度变化）。
- **两层以上的树**仍然拒绝：读路径本来就只平铺一层，写不可能比读更聪明。
- `$BITMAP` 读不出来的多记录目录：大小更新会返回 −1（不改），创建/删除仍按分隔符
  路由（读记录时统一校验 USA，torn 记录会被拒）。
