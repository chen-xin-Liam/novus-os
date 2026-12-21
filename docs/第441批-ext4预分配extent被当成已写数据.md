# 第 441 批：ext4 的「未写 extent」被当成已写数据读出来

## 一、问题

ext4 的 extent 记录里 `ee_len` 最高位（bit 15）是「未写」标记：这个 run 的块**已经属于这个文件**，但里面**没有写入过任何用户数据**，内容未定义。Linux 侧所有读路径都把它当零（`ext4_map_blocks()` 返回 unwritten 标志，读路径直接清零）。`fallocate()` 预分配、延迟分配在后台预读出去的区域，都会留下这种 extent。

本驱动在 `fs/ext4/inode.c:ext4_map_block()` 的叶子扫描里是这样处理的：

```c
if (len > 32768u) {
  len = len & 0x7FFFu; /* the high bit marks an unwritten extent */
}
if (lblk < first || lblk >= first + len) { continue; }
...
return 1;                    /* 当成普通已写 extent 返回物理块号 */
```

只把标志位抹掉就当普通数据映射了。于是 `ext4_read()` 走 `ext4_blk_read()` 把**介质上的残留字节**当文件内容交出去：

- 可能是这块盘上前一个文件的数据（删除后未清零），即**已删除内容的泄露**；
- 也可能是同一文件 resize 时留下的一半旧数据。

返回码是正常的字节数，日志没有任何输出，文件管理器/`cp`/浏览器预览都"成功"。文件长度对、内容全错，用户没有任何可判断的线索。

`fs/ext4/ext4.h` 里还有一个 `ext4_extent_t { block; len; uninit; }` 结构声称跟踪这件事——全仓 grep 只有定义、没有任何使用（死代码），它是这个缺陷一直没被发现的另一半原因：读代码的人以为"未写 extent 有处理"。

另外写路径也不对：`ext4_write()` 通过同一个 `ext4_map_block()` 拿到物理块，于是把数据**直接写进介质上还未写过的块**，但 extent 上的未写标志一个字都没改。结果是：在 Novus 里看着写进去了，Linux 侧读同一区域仍然是零（对被标记的块），两边永远不一致——而且磁盘上从未声明这块数据"已写"，任何一次 `e2fsck` 或内核预分配回收都可能把它清零。

## 二、改法

1. **读：未写 extent 当零。** 把原来的 `ext4_map_block()` 体重命名成 `static int map_walk(fs, ino, in, lblk, phys, int *unwritten)`，多一个出口参数；`ext4_map_block()` 保留原名与原语义（`unwritten == NULL`，未写 run 照样返回 `1` 和物理块号——目录遍历、写回滚收集器、几十个宿主机用例都依赖它定位块）。`ext4_read()` 改调 `map_walk(..., &unwritten)`，条件从 `if (rc == 0)` 改成 `if (rc == 0 || unwritten != 0)`，两种情形都 `memset` 补零。**只读不修介质**：读一个未写区域不应该把盘上的字节清掉（那是别人的数据，而且只读挂载也不能写）。
2. **写：明确拒绝。** `ext4_write()` 同样拿 `unwritten`，命中就打印一次 `[EXT4] write into an unwritten extent is not supported; refused` 并 `goto partial`（已落盘的前半段按既有 partial 语义返回其字节数，起始块就是未写块时返回 -1）。为什么不直接写：正确的写入要先把这个 run 拆成「未写前缀 + 这一块已写 + 未写后缀」、给从未写过的邻块补零、再清标志，本驱动没有这套叶子节点树手术；而"照旧写进去"正是上面那条两边永远不一致的路径。明确拒绝比静默产生一个只有本系统能看见的写更诚实。
3. **删掉死结构。** `fs/ext4/ext4.h` 移除从未被使用的 `ext4_extent_t`（含误导性的 `uninit` 字段），它让读者以为未写 extent 有独立的数据结构支撑。

## 三、用例

新增 `scripts/ext4-unwritten-selftest.c` / `.sh`（登记进 `scripts/ci_host.py`，`ext4-partial-meta-selftest.sh` 之后），链接真实的 `fs/ext4/inode.c`，在 RAM 盘上手工拼一个 inode：三段落 —— `lblk 0..1` 已写（介质填 `0xAA`）、`lblk 2..4` 未写（`ee_len = 3 | 0x8000`，介质填 `0xBB` 模拟残留）、`lblk 5` 已写（`0xCC`）。**36 条断言，8 组**：

- ① 整文件读：0..1 是 `0xAA`、2..4 **全零**、5 是 `0xCC`，返回长度正确；**读完之后介质上的 `0xBB` 一个字节没变**（证明是读时补零，不是"顺手修好"）。
- ② 从已写跨进未写的读（`off = 2*BS-8`, 32 字节）：前 8 字节 `0xAA`，后 24 字节零。
- ③ 未写 run 内部非对齐读（`3*BS+100`, 100 字节）：全零。
- ④ `ext4_map_block()` 对 `lblk 2/3/4` 仍返回 `1` 且物理块号 `40/41/42`——把"map 层不许变成 hole"这条契约钉住。
- ⑤ 往未写 run 写：返回 -1、日志含指定句式、分配计数为 0、`40/41/42` 仍是 `0xBB`、**inode 记录在介质上逐字节未变**（拒绝发生在任何发布之前）。
- ⑥ 往已写块写仍然成功（5 字节 `NOVUS` 落进块 50，其余仍是 `0xCC`，无分配，无日志）——证明拒绝不是"extent 文件一律不许写"。
- ⑦ 跨界写（`2*BS-8`, 16 字节）：前 8 字节落进块 31 末尾，随后被未写 run 拒绝，返回 8；块 40 仍是 `0xBB`，日志有那条句式。
- ⑧ 读到文件末尾之后仍返回 0（不是拒绝）。

## 四、证据

**正向（192.168.1.54）**：`ext4 unwritten extent: 36 checks, 0 failures`，rc=0（首跑即过）。

**反向验证（`/tmp/neg441.py`，三组各自从备份恢复后只改一处，结尾 `restored`）**：

```
no-read    rc=1  36 checks, 3 failures
           FAIL line 206: all_are(rd + 2u * BS, 3u * BS, 0x00)      ← 0xBB 泄露回来
           FAIL line 218: all_are(rd + 8u, 24u, 0x00)
           FAIL line 224: all_are(rd, 100u, 0x00)
no-wrgate  rc=1  36 checks, 6 failures
           FAIL line 244: rc == -1                                   ← 写被接受
           FAIL line 245: log_has("write into an unwritten extent ...")
           FAIL line 247: all_are(medium[40], BS, 0xBB)              ← 介质被改写
           FAIL line 271: rc == 8 / line 273 / line 274
map-hole   rc=1  36 checks, 3 failures
           FAIL line 235: ext4_map_block(&fs, INO, &in, 2u + i, &phys) == 1  （×3）
```

三组各自只打掉自己那一条守卫：`no-read` 只让读泄露回来，`no-wrgate` 只让写穿过去，`map-hole`（把未写 run 在 map 层直接报成 hole 的"过宽修复"）只打掉 ④——说明断言互不代办，也说明"map 层保持原语义"这条边界被钉住了。

**构建（在 192.168.1.54 上跑，本机不起 msys 窗口）**：`bash /home/zcy/run_build.sh` → `BUILD_RC=0`，`/home/zcy/build.log` 末行 `exit=0`，日志里有 `-c fs/ext4/inode.c` 编译行（真重编）。

**产物**：`out/NOVUS.EFI` md5 `2dcb380f8ffe673c2a27433296f2a5ad`（440 批 `c23abcbc…`，已变）；`out/novus-live-1.6.0.iso` 72,939,520 B md5 `2e4117fccb5b82411151c8f920ad6c7e`。镜像内证据：`objdump -t out/NOVUS.EFI` → `ext4_map_block 0xb6390`、`ext4_read 0xb6fa0`、`ext4_write 0xb7180`。

**全套用例（54）**：**174 PASS / 0 FAIL / `CI_EXIT=0`**（440 批 173 + 本轮新增 1），其中 `[PASS] ext4-unwritten-selftest.sh`。

## 五、本轮没做到的

- **没有实现"往未写 extent 写"**：正确做法要把 run 拆成三段、给未写邻块补零、清标志（叶子节点树手术），本批只做到明确拒绝并写进 KI-27。
- 没有 QEMU 截图：本批不动 UI，按 434/435/438/439/440 的口径处理。
- 未在真实 Linux 做过 `fallocate` 出来的 ext4 镜像端到端验证（宿主机用例是 RAM 盘 + 手工 inode，能证明驱动行为，不能证明与真实卷的字节级一致）；也未验证 `e2fsck` 对该卷的结论（本批不写未写 extent，理论上不产生新风险）。
- 未处理 `EXT4_EXTENTS_FL` 与 `ee_len == 0x8000`（长度 32768 恰好等于阈值）这一边界：`len > 32768u` 的判断意味着 `raw == 32768` 被当作"长度 32768 的已写 extent"，而真实语义里最大已写长度是 32767，`0x8000` 只可能出现在未写标记里。这条与 Linux `ext4_ext_is_unwritten()` 的 `ee_len > EXT_INIT_MAX_LEN` 判定一致，故本轮未改。

## 六、待办清单更新

- 3) `fs/ext4/*` 的降级路径：未写 extent 的**读**已修好（这是本轮的真 bug）；**写**仍是拒绝（KI-27，要树手术）。
- 1)、2)、4)、5)、6) 本轮未动。
