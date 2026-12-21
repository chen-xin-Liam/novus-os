# 第 434 批：NTFS 卷「剩余空间」永远是未知（`statfs` 钩子从未挂上）

## 一、问题

`SYS_STATFS` → `fs/vfs_mount.c:vfs_space_path()` → `vfs_fs_t::statfs`
是 `df`、文件管理器状态行、以及任何「还有没有地方写」判断的唯一入口。
四条文件系统里有两条答得出来：

| 文件系统 | `statfs` | 结果 |
| --- | --- | --- |
| NovusFS | `fs/vfs.c:nv_statfs` | 正常 |
| ext4 | `fs/ext4/vfs_ext4.c:v_statfs` | 正常 |
| FAT / exFAT / ISO 9660 | 无 | 只读或只写调试路径，影响小 |
| **NTFS** | **无** | **可读写卷却答「未知」** |

`fs/ntfs/vfs_ntfs.c:ntfs_vfs_init()` 把 lookup/creat/mkdir/unlink/read/write/
stat/readdir/sync/trunc/rename 全部挂上，唯独没有 `statfs`；而 NTFS 是全系统
唯一被当作「和 Windows 共享的盘」使用的可写后端。于是同一块盘：Windows 上
`dir` 报 `xx bytes free`，Novus 上 `df` 只能说空间未知、文件管理器不显示余量，
写之前也没法先判断够不够（只能写到失败）。

根因不是「忘了转接」这么简单：NTFS **没有** ext4/NovusFS 那种超级块空闲计数，
唯一记录空闲的是 `$Bitmap`。所以要答这个问题必须真的去数位图，而数位图要处理
三件事：

1. `$Bitmap` 可能是 resident（小卷）或 non-resident（真实卷），
   `ntfs_attr_load()` 两条路都要走；
2. 位图末尾超过 `cluster_count` 的位不是卷的一部分（NTFS 把它们标记为占用，
   防止被分配出去），不能计入；
3. 位图读不出来时只能答「未知」，**不能答 0**——0 空闲等于告诉用户「盘满了」，
   调用方（文件管理器、将来的写前检查）可能据此拒绝写入甚至提示清理。

## 二、改法

`fs/ntfs/ntfs_core.c` 新增 `ntfs_statfs()`（约 60 行）：

- 入口闸门：`mounted == 0`、`cluster_size == 0`、`cluster_count == 0`、
  `bmp_n_runs == 0` 一律 `-1`（未知），不编数字；
- 复用挂载时缓存的 `fs->bmp_runs/fs->bmp_n_runs`，按 512 字节一块
  （4096 个簇一位）走 `ntf_run_read()`，逐位统计置位（已用）数量；
- 每块只数 `cluster_count` 以内、且是整字节边界的位；最后一块按剩余位数截断，
  末尾填充位不入账；
- 任何一块读失败立即 `-1`，不返回部分结果；
- 输出：`total = cluster_count * cluster_size`、
  `free = (cluster_count - used) * cluster_size`、`fstype = "ntfs"`，
  三个出参都可为 `NULL`。

`fs/ntfs/vfs_ntfs.c` 增加 `v_statfs()` 并在 `ntfs_vfs_init()` 里
`v->statfs = v_statfs;` —— 这是让 `vfs_space_path()` 真正能回答的那一行。

`fs/ntfs/ntfs.h` 增加 `ntfs_statfs()` 声明（含「无计数器、必须数位图」的注释）。

## 三、用例

新增 `scripts/ntfs-statfs-selftest.c` + `.sh`（登记进 `scripts/ci_host.py` 的
`OPTIONAL_SHELL`，紧接 `ntfs-mkdir-dot-selftest.sh` 之后）：8 MiB / 2048 簇
（4 KiB）内存卷，`ntfs_format()` + `ntfs_mount()` 后 **34 条断言**，判据不靠
被测代码自证：

1. **新卷**：`total == 8 MiB`、`free > 0 && free < total`、
   `free` 等于用例**自己逐字节走位图**数出来的空闲簇 × 簇大小；`fstype == "ntfs"`；
   三个出参传 `NULL` 的三种组合都返回 0；
2. **VFS 钩子**：`ntfs_vfs_init()` 后 `view.statfs != NULL` 且调用结果与
   直接调用 `ntfs_statfs()` 一致（这正是改前缺的那一环）；
3. **随写入/删除变化**：写入 64 KiB 文件 → `free` 下降且至少少 16 簇、
   仍与位图独立统计一致；卸载重挂（不重建卷）→ 数字不变（答案来自介质）；
   删除文件后 → 回升且再次与位图一致；
4. **答「未知」而不是 0**：把 `bmp_n_runs` 临时清零（模拟位图读不出来）
   → `-1`；恢复后重新答得出来；`mounted = 0` → `-1`；
   全零 `vfs_fs_t` 的 `statfs` 为 `NULL`（不会假装能答）。

## 四、证据

- **正向**：`[NTFS-STATFS] 34 checks, 0 failures`（rc=0）。
- **反向 1（钩子缺失＝改前的真实状态）**：把 `vfs_ntfs.c` 的
  `v->statfs = v_statfs;` 注释掉重编 → `FAIL line 130: vfs_space(&total,
  &freeb, &type) == 0`，`34 checks, 1 failures`。即改前 `SYS_STATFS` 在 NTFS
  上返回 -1。
- **反向 2（把「已用」当「空闲」）**：`free_clusters = used;` →
  4 条 FAIL（4 处位图对拍全部失败），`34 checks, 4 failures`。
- **构建**：`build_sync.cmd` 末行 `exit=0`；`out/novus-live.iso` 72,988,672 B
  md5 `F09A82E1B4F0B9085B9859BD97626F5F`；`out/NOVUS.EFI` 6,195,783 B。
- **镜像内证据**：`objdump -t out/NOVUS.EFI` 里
  `ntfs_statfs`（sec 1，`0xc7bd0`）与 `ntfs_vfs_init`（`0xcec70`）都在，
  说明新代码确实进了发布内核，不只是宿主机用例里存在。
- **全套宿主机用例**：`scripts/ci_host.py` 167 → **168 PASS / 0 FAIL**。

## 五、本轮没做到的

- FAT / exFAT 的 `statfs` 仍然没有：FAT 要扫 FAT 表、exFAT 要扫位图，
  实现容易但这两条都是只读（FAT 只有调试写路径），优先级低于 NTFS 这条可写卷；
- `$Volume` 属性里的「空闲簇」提示字段没有用（可能过期），本批一律以位图实测为准，
  代价是每次调用都要读一遍位图字节（8 MiB 卷 256 字节，100 GB 卷约 3 MB）；
- 文件管理器是否把 `SYS_STATFS` 的余量显示在状态行，取决于 Rust 侧的应用，
  本批只保证内核这一侧答得出来。

## 六、待办清单更新

- 待办第 3 条（扫 `fs/ntfs.c` 等处的降级路径）再落地一项：NTFS 空间查询从
  「不支持」变成实测 `$Bitmap`。
- 新增一条：FAT/exFAT 的 `statfs`（同类缺口，只读卷）。
