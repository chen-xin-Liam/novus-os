# Novus OS 内存子系统与指针规则（MEMORY）

> 适用版本：当前工作树（`kernel/pmm.c`、`kernel/heap.c`、`kernel/mm.c`、`kernel/vm.c`、`kernel/vidmem.c`、`fs/novusfs/`）
> 配套文档：`DEBUG.md`（蓝屏停止码）、`ARCHITECTURE.md`（分层总览）
> 本文与源码常量一一对应；改动地址布局或分配接口时必须同步修改本文。

---

## 1. 地址空间总览

| 区间 | 名称 | 来源 | 说明 |
|---|---|---|---|
| `[0, ram_top)` | 物理内存 | `pmm_init()` 解析 UEFI 内存图 | 2 MiB 大页恒等映射到 `PHYSMAP_BASE + phys`（`PML4[256]`） |
| `PHYSMAP_BASE = 0xFFFF800000000000` | physmap | `kernel/mm.h:13` | 读回物理页的唯一安全途径：`phys_to_virt()` |
| `MM_HEAP_BASE = 0xFFFF810000000000` | 堆窗口 | `kernel/mm.h:17` | 256 MiB（`MM_HEAP_SIZE`），supervisor-only；`PML4[258] → g_heap_pdpt → g_heap_pd → g_heap_pt[]`，**所有 CR3 共享同一张页表** |
| `0x400000` | 用户镜像基址 | `kernel/nuc.c`、`kernel/pe32.c` | NUC/PE32 客户端代码与数据；用户栈在其上 |
| `0x40000000` / `0x42000000` / `0x50000000` / `0x60000000` / `0x60002000` / `0x70000000` | Win32 兼容区 | `kernel/win32.h:29` | HWND 表 / TEB（`MSR_FS_BASE`）/ PE 映像 / API thunk / TLS 数据 / 命令行 |
| vidmem 对象 | 显存对象 | `kernel/vidmem.c` | 帧缓冲与 3D 提交的独立分配，句柄访问 |

粒度常量：`MM_PAGE_SIZE = 4096`（`kernel/mm.h:16`）。内核所有页级分配都是 4 KiB 的整数倍。

---

## 2. 分层与所有权

| 层 | 粒度 | 分配 / 释放 | 持有者 | 是否线程安全 |
|---|---|---|---|---|
| PMM（物理页） | 4 KiB | `pmm_alloc_page()` / `pmm_free_page()` | 内核全局 | 是（关中断临界区，见 §5） |
| PMM（连续页） | 4 KiB × N | `pmm_alloc_contig()` / `pmm_free_contig()` | 内核全局 | 是 |
| 堆（虚拟块） | 4 KiB 向上取整 | `kmalloc()` / `kfree()`、`kfree_ptr()` | 调用方 | 是（关中断 + 自旋锁） |
| NovusFS 数据块 | 卷块 | `novusfs_balloc_alloc()` / `novusfs_balloc_free()` | `novusfs_fs_t` | 否（见 §4 规则 7） |
| NovusFS 共享缓冲 | 1 块 / WAL | `fs->scratch` `fs->blkbuf` `fs->walbuf` `fs->crcbuf` | `novusfs_fs_t`（**共用，不是独占**） | 否 |
| vidmem 对象 | 句柄 | `vidmem_alloc()` / `vidmem_free()` / `vidmem_get()` | 内核全局表 | 是 |
| 用户地址空间 | 4 KiB | `vm_user_map()` / `vm_space_free()` | 每个任务 | 每个空间独立 |

---

## 3. API 契约

### 3.1 堆（`kernel/heap.h`）

| 接口 | 返回 | 失败语义 | 必须做什么 |
|---|---|---|---|
| `void *kmalloc(UINT64 size)` | 页对齐、清零的块 | `size == 0`、超过 256 MiB、无物理页、分配表满 → 返回 `NULL` | **检查 NULL**；拥有该块直到释放 |
| `void kfree(void *ptr)` | — | 不是本堆发出的指针、或重复释放 → 打印 `[HEAP] ERROR ...` 并**不动堆** | 释放后不要再解引用 |
| `void kfree_ptr(void **pp)` | — | 同上 | **优先用这个**：释放并把调用者的指针置 `NULL` |
| `UINT32 kalloc_pages(const void *ptr)` | 块占用的页数 | 非本堆指针 → `0` | 用于核算与测试 |

堆的性质：

- **页粒度**：申请 1 字节也占 4 KiB；`size` 会被向上取整到页。
- **物理页不要求连续**：虚拟上连续，物理上散落。
- **清零**：`kmalloc()` 会把整块清零，调用方不需要再 `memset`。
- **无尺寸调整**：没有 `realloc`；需要变长就申请新块再拷贝并释放旧块。
- **分配表 256 条**：同时存活 256 个块以上会失败（`[HEAP] warning: allocation table full`）。

### 3.2 PMM（`kernel/pmm.h`）

| 接口 | 说明 |
|---|---|
| `void *pmm_alloc_page(void)` | 1 个物理页；耗尽返回 `NULL`。**不**保证清零 |
| `void *pmm_alloc_contig(UINT32 count)` | 连续物理页；不足返回 `NULL` |
| `void pmm_free_page(void *phys)` | 必须传页对齐的物理地址；重复释放会计数并告警 |
| `void pmm_free_contig(void *first, UINT32 count)` | 逐页释放 |
| `UINT64 pmm_free_count()` | 空闲页数（诊断/泄漏自检） |
| `UINT32 pmm_double_free_count()` | 重复释放次数 |

PMM 的保留区（`kernel/pmm.c` 头注释）：`0x0`（BIOS/IVT）、`0x8000`（AP 跳板）、`0x7E000-0x7FFFF`（共享内存 A/B 核）。位图 2 MiB 覆盖 64 GiB，更高地址的内存不可分配。

### 3.3 用户指针边界（`kernel/trap.c`）

内核只能通过 `user_copy(cr3, va, buf, len, to_user)` 访问用户内存：它逐页翻译、校验规范地址（`0x00007FFFFFFFFFFF` 以内）、检查可写权限。**任何把用户指针直接当内核指针用的地方都是缺陷**（见 `user_path()` 的用法）。

---

## 4. 指针规则

> 这十条是硬性要求。违反其中任何一条的后果都是"指针指向别人的内存"，而且往往在很久之后才暴露。

1. **释放后必须置 `NULL`**：用 `kfree_ptr(&p)`；`kfree(p)` 之后 `p` 仍是野指针。
2. **只能传回首地址**：块内指针（`p + 8`）不是本堆发出的，释放会被拒绝并打印错误——它可能属于相邻的块。
3. **不可重复释放**：堆会识别并计数（`heap_double_free_count()`），PMM 同样计数（`pmm_double_free_count()`）。
4. **不可释放非堆内存**：栈、静态区、映射区、用户指针都不可 `kfree()`。
5. **`kmalloc()` 的返回值必须检查**：内核里对 `NULL` 解引用会直接蓝屏（`0x00000050`）。
6. **DMA / 显存不要用 `kmalloc()`**：堆页不是物理连续、也不保证缓存属性；显存用 `vidmem_alloc()`，DMA 用 `pmm_alloc_contig()`。
7. **NovusFS 的共享缓冲不是独占的**：`novusfs_balloc_alloc()` 会覆盖 `fs->scratch`，数据路径会覆盖 `fs->blkbuf`，WAL 路径会覆盖 `fs->walbuf`/`fs->crcbuf`。需要跨调用保留内容时**先复制出来**。同理，`novusfs_readdir()` 的回调里不能递归进子目录——这正是安装器早期只复制出 `.novusfs` 一个目录的原因（见 `kernel/install.c` 的两阶段复制）。
8. **跨 CPU 的指针可见性**：堆映射变更后只在当前 CPU 做 `invlpg`；堆页表项不是 Global，其它 CPU 需要重载 CR3 才能看到。当前调度器只在 BSP 上运行任务，AP 处于停机态，因此实际不受影响——一旦把任务真正调度到 AP，必须补上跨核 TLB 刷新。
9. **释放后不得再解引用**：典型的 use-after-free 会以 `0x00000050` 蓝屏出现，`CR2` 就是那个地址。
10. **句柄不是指针**：`vidmem_get(handle)` 返回的是稳定指针，`NULL` 表示句柄失效或伪造；不要把句柄当地址用。

---

## 5. 并发规则

| 上下文 | 可以调用 | 禁止 |
|---|---|---|
| 任务上下文 | 全部 | 阻塞等待设备（会拖住调度） |
| 中断 / tick 上下文 | `kmalloc()`、`kfree()`、`pmm_*`、`user_copy()` | 任何会等待设备的调用（USB 枚举、磁盘刷盘、U 盘重试） |

内核有两类并发来源，处理方式不同：

- **中断抢占任务**：临界区用 `irq_save()` / `irq_restore()` 关中断。因为临界区里不会再有中断进来，所以不需要等待，不会死锁。
- **第二个 CPU**：`kernel/heap.c` 在关中断之外再加一把 `__sync_lock_test_and_set` 自旋锁。持锁者永远是另一个 CPU 上的**任务**（不是中断），所以等待一定会结束。

> 2026-12-04 修复：`pmm_alloc_page()` / `pmm_free_page()` 原先在"找位图"和"置位"之间是可被中断打断的——定时器中断里的图标加载与任务里的缓冲区申请可能拿到**同一个物理页**，两个持有者互相踩数据。现在搜索与置位在同一个关中断临界区内完成。

---

## 6. 诊断

### 6.1 启动自检清单

| 日志 | 含义 |
|---|---|
| `[PMM] selftest PASS (alloc/free regression)` | 物理页分配/释放回归 |
| `[HEAP] selftest PASS` | 堆：页数、重叠、`kfree_ptr` 置空、双重释放识别、泄漏 |
| `[VFS] selftest: PASS (NovusFS)` | 文件系统读写回归 |
| `[VIDMEM] selftest PASS` | 显存对象分配 |
| `[MM] physmap readback PASS` | 物理页回读一致 |

### 6.2 错误关键字

| 日志 | 含义 | 排查 |
|---|---|---|
| `[HEAP] ERROR double free of 0x…` | 同一块被释放两次 | 找到两个释放点；第一处才是根因 |
| `[HEAP] ERROR kfree of a pointer the heap never handed out: 0x…` | 释放了非堆指针（多半是块内指针或栈地址） | 传回首地址 |
| `[HEAP] warning: allocation table full, kmalloc failed` | 存活块超过 256 | 检查是否有泄漏 |
| `[HEAP] warning: out of memory, kmalloc failed` | 物理页不足 | 看 `[PMM] bitmap … free =` |
| `[PMM] WARN double free of 0x…` | 物理页重复释放 | 检查页表/地址空间释放路径 |
| `[MM] ERROR: heap mapping overlaps an allocation` | 分配器算出的区间与页表不一致 | 首次适配的区间记账有误；加锁后不可能再由并发写坏记录表引起 |
| `[MM] ERROR: translating unmapped heap address` | 访问已释放的堆地址 | use-after-free |
| `[MM] ERROR: invalid heap map/unmap range` | 越界的偏移 | 调用方算错了页数 |

### 6.3 计数接口

`heap_double_free_count()`、`heap_foreign_free_count()`、`pmm_double_free_count()`、`pmm_free_count()`、`pmm_usable_pages()`、`kalloc_pages(ptr)`。

### 6.4 与蓝屏的对应

见 `DEBUG.md`。内存类指针缺陷最常见的落点是：

| 停止码 | 典型内存原因 |
|---|---|
| `0x00000050` PAGE_FAULT_IN_NONPAGED_AREA | 释放后使用；空指针；`CR2` 就是出错的线性地址 |
| `0x0000001E` | 野指针写坏了内核数据（页表、分配表） |
| `0x000000C2` BAD_POOL_CALLER | 堆分配失败后继续使用返回值 |

### 6.5 排查流程

1. 串口日志（COM1）里搜 `HEAP` / `PMM` / `MM`，看第一个错误而不是最后一个。
2. 蓝屏时记下 `CR2` 与 `RIP`：`CR2` 落在堆窗口（`0xFFFF81…`）→ 堆指针问题；落在 `0x0` 附近 → 空指针；落在用户地址（`0x400000` 起）→ 用户指针没走 `user_copy()`。
3. 怀疑双重分配时，用 `pmm_free_count()` 前后对比：分配后计数应恰好减少请求页数。
4. 怀疑泄漏时，比较 `[HEAP] selftest` 前后的 `pmm_free_count()`。

---

## 7. 2026-12-04 的修复

| 缺陷 | 后果 | 修复 |
|---|---|---|
| PMM 分配/释放未原子化 | 同一物理页发给两个持有者 → 数据互相覆盖，且难以复现 | 搜索与置位合并到 `irq_save()` 临界区 |
| 堆的记录表与首次适配搜索无锁 | 两个分配拿到同一虚拟区间；释放与分配交错破坏表 | 关中断 + 自旋锁保护整段临界区 |
| `kfree()` 之后调用者的指针仍是野指针 | use-after-free | 新增 `kfree_ptr()`，释放并置 `NULL` |
| 重复释放与"非堆指针"混为一谈 | 排查时看不出是哪种错误 | 记录表加魔数校验；维护近期释放墓碑表，分别报 double free / foreign pointer |
| 释放后的地址被立即重新分配 | 旧持有者的指针与新块同址，误释放会踩掉新块 | 墓碑表同时是**隔离区**：其中记录的虚拟范围在移出墓碑前不会再次分配 |
| 无法查询块大小 | 核算与测试靠猜 | 新增 `kalloc_pages()` |
| 堆自检覆盖面窄 | 只测了写入读回 | 扩展为：页数、重叠、`kfree_ptr` 置空、双重释放识别、泄漏 |

---

## 8. 已知限制

- 堆是**页粒度**：1 字节申请也占 4 KiB；连续大块要一次申请。
- 堆窗口 256 MiB，分配表 256 条：没有更细的粒度，也没有可增长的记录表。
- PMM 位图 2 MiB，覆盖 64 GiB；超过部分内存不可分配（日志会提示 `upper RAM unallocatable`）。
- 堆没有 `realloc`，也没有尺寸查询（只能查页数）。
- 跨 CPU 的堆映射可见性依赖"任务只在 BSP 上运行"这一当前事实，见 §4 规则 8。
- 用户态没有堆：Rust 应用的内存由内核按镜像加载，分配走 `vm_user_map()`，不经过 `kmalloc()`。
