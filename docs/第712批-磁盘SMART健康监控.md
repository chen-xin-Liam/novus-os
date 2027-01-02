# 第712批：磁盘 SMART 健康监控（健康状态、温度与坏扇区预警）

> 日期：2027-01-02
> 目标：完善磁盘 SMART 监控——读取 ATA/IDE/NVMe 硬盘健康状态、温度、通电时长、寿命与坏扇区计数，在 sysinfo 与磁盘管理应用中提供实时健康监控与预警
> 分支：`feat/disk-smart`（基于 `upstream/main` `1fab6af62`；710/711 批次位于并行待合并 PR，本批沿用 712 编号与 sysinfo `0x0335/0x0336`）

## 1. 背景

原有块设备层 `blkdev_t` 只提供容量、读写、刷盘和电源管理，没有健康信息接口：
- AHCI / IDE 驱动只发 IDENTIFY/读写命令，没有读取 ATA SMART 属性表与阈值；
- NVMe 驱动只创建 I/O 队列，没有读取 Admin Get Log Page 的 SMART/Health Information 日志；
- sysinfo 没有磁盘健康协议，Rust 应用无法获得温度、坏扇区或阈值告警；
- 磁盘管理应用只显示卷和设备列表，看不到硬盘健康、温度或坏扇区预警。

本批新增纯解析模块与可选块设备 `smart` 钩子，把底层读取结果统一成 `blk_smart_t`，通过 sysinfo 暴露给 Rust 客户端和 `diskmgmt` 监控卡片。硬件能力表 316「SMART」同步由「缺失」改为「支持」。

## 2. 实现

### 2.1 SMART 数据模型与纯解析模块

- `include/novus/block.h`：新增 `blk_smart_t`（类型 ATA/NVMe、健康状态 UNKNOWN/GOOD/WARNING/FAILING、温度、信息有效位 flags、通电时长/次数、重映射扇区、待定扇区、不可修正扇区、CRC 错误、磨损百分比、介质错误、critical warning、warning flags、型号/序列号）与 `BLK_SMART_*` 常量；`blkdev_t` 增加可选 `smart` 钩子，新增 inline `blkdev_smart()` 分发（无钩子/空设备安全返回不支持）。
- 新增 `drivers/storage/smart.h` / `drivers/storage/smart.c`（无内核调用，可宿主机直接编译）：
  - **ATA 解析**：`smart_parse_ata_identify` 解析 IDENTIFY DEVICE 的型号/序列号（按 ATA 字序交换字节并去首尾空格/NUL）；`smart_parse_ata_thresholds` 建立属性阈值表；`smart_parse_ata_data` 按 30 个 12 字节属性项解析，提取 attr 5 重分配扇区、197 待定扇区、198/187 不可修正扇区、199 CRC 错误、194/190/231 温度、177/230/233 寿命；prefailure 属性 normalized 值 ≤ 阈值判定阈值超限；坏扇区/重映射/待定不可修正/CRC、温度 ≥ 60°C、寿命 ≥ 90% 生成告警，温度 ≥ 70°C 升级为故障。
  - **ATA RETURN STATUS 折叠**：`smart_apply_ata_return_status` 把 RETURN STATUS 的阈值超限设为 FAILING，或把 UNKNOWN 升级为 GOOD。
  - **NVMe 解析**：`smart_parse_nvme_identify` 解析型号/序列号（20/40 字节字段截断并由调用方 NUL 终止）；`smart_parse_nvme_log` 解析 512 字节 SMART/Health log（critical warning byte0、Composite Temperature Kelvin→°C、spare/threshold bytes 11/12、percentage used byte13、power cycles `le64+96`、power on hours `le64+112`、media/data integrity errors `le64+144`）；critical warning 0x04/0x08/0x20 或温度 ≥ 70°C 判定 FAILING，其余 critical warning、备用块低阈值或告警位判定 WARNING；32 位大计数钳位。
- 温度阈值常量：`SMART_TEMP_WARN_C=60`、`SMART_TEMP_FAIL_C=70`。

### 2.2 AHCI / IDE SMART 读取

- `drivers/storage/ahci/ahci.c`：
  - 将原 `ahci_issue()` 重构为通用 `ahci_issue_fis(p, fis_in, command, bytes, write, result_fis, quiet)`，原 `ahci_issue()` 构造 CFIS 后转调；命令 silent 标志用于 SMART 轮询不刷错误日志。
  - 新增 `ahci_build_smart_fis()`：H2D FIS byte0=0x27、byte1=0x80、byte2=0xB0、byte3=Features(SMART 子命令)、byte4/5/6=LBA Low/Mid/High、byte7=0xA0、byte12=Sector Count。READ DATA/READ THRESHOLDS 使用 Sector Count=1、Sector Number=1、Cylinder Low/High=0x4F/0xC2；RETURN STATUS 使用 Count=0、Sector Number=0、Cylinder=0x4F/0xC2。
  - 新增 `ahci_smart_read_sector` 与 `ahci_smart_return_status`；从接收 FIS 区偏移 `AHCI_FIS_D2H_OFFSET=0x40` 取 D2H Register FIS，检查 LBA Mid/High：`F4 2C` 为 threshold exceeded，`4F C2` 为健康；RETURN STATUS 设置了 ERR 时仍保留 D2H 寄存器供判定。
  - `ahci_identify()` 解析型号/序列号，并按 IDENTIFY word 82/85/87 bit0 标记 SMART 能力；`ahci_blk_smart()` 在 `irq_save`+`ahci_lock` 下依次读取阈值与数据属性、解析并折叠 RETURN STATUS，驱动初始化注册 `dev.smart = ahci_blk_smart`。
- `drivers/storage/ahci/ide.c`：
  - PIO 路径新增 `ide_smart_read_data()`（等待 BSY 清零、Device/Head=0xA0|drive<<4、Features、Count=1、Sector Number=1、LBA Mid/High=4F/C2、命令 0xB0、DRQ 读取 256 words）与 `ide_smart_return_status()`（Features=0xDA、Count/Sector=0；读取 Cylinder Low/High 判定 4F C2 / F4 2C，并允许驱动器同时置 ERR）。
  - `ide_identify()` 解析型号/序列号与 SMART 能力字；`ide_blk_smart()` 在 `ide_lock` 下读取阈值映射与属性数据，解析后折叠 RETURN STATUS；注册 `idv->dev.smart = ide_blk_smart`。
- `drivers/storage/nvme/nvme.c`：
  - 新增 `NVME_ADMIN_GET_LOG=0x02`、`NVME_LOG_SMART=0x02`；controller identify 后调用 `smart_parse_nvme_identify` 保存型号/序列号。
  - 新增 `nvme_get_smart_log()`：清零 512B 数据缓冲，Admin Get Log Page（nsid=0xFFFFFFFF、PRP1=data_phys、cdw10=(0x02<<16)|127）；`nvme_blk_smart()` 在 `nvme_lock` 下读取日志并解析，namespace 初始化注册 `ns->dev.smart = nvme_blk_smart`。

### 2.3 sysinfo SMART 协议与 Rust 客户端

- `kernel/sysinfo.h`：新增 `SYSINFO_REQ_DISK_SMART=0x0335`、`SYSINFO_RSP_DISK_SMART=0x0336`，状态/类型/健康/信息有效位/告警位宏；`sysinfo_smart_req_t{index,flags}`（8 字节）与 `sysinfo_smart_rsp_t`（120 字节：17 个 UINT32 + `name[12]` + `model[24]` + `serial[16]`），并以 `_Static_assert` 固定大小及告警位与块层一致。
- `kernel/sysinfo.c`：新增 `req_disk_smart()`，按块设备表索引枚举，分区自动通过 `blkdev_partition_parent()` 查询父盘；对不支持 SMART 的真实盘仍回填类型/型号/序列号供 UI 展示；越界返回 INVALID，UNSUPPORTED/ERROR 状态如实返回。
- `apps/src/sinfo.rs`：新增 `0x0335/0x0336` 常量、状态/类型/健康/告警/信息有效位常量、`SmartReq`、120 字节 `DiskSmart` 结构与 `disk_smart(port,index)`；`name()/model()/serial()` 自动 trim 空白，提供 `temp_valid()`。

### 2.4 磁盘管理 SMART 卡片 UI

- `apps/src/bin/diskmgmt/main.rs`：窗口扩展为 600×640；状态新增最多 4 块真实磁盘的 `DiskSmart` 缓存与 `smart_total`。
  - 启动即查询 SMART，每 `SMART_REFRESH_TICKS=1000`（约 10 秒）自动刷新，`F5` 强制同时刷新设备表与 SMART；跳过 UNKNOWN 类型的虚拟/内存设备，保留真实 ATA/NVMe（含 ERROR/UNSUPPORTED）最多 4 块。
  - 布局：卷卡片、设备卡片之后新增 SMART 健康监控卡片；每盘显示名称+型号+健康状态（良好/警告/故障/未知）、温度（无效显示 `--`，≥60°C 变警告色）、通电时长、寿命与 CRC；第三行显示坏扇区预警（重映射/待定/不可修正计数，危险色），无坏扇区计数时展示阈值超限/温度/磨损/CRC 提示或「坏扇区：无预警」绿色提示；UNSUPPORTED/ERROR 给出对应说明。
  - 文案均通过 `ui::l` 提供中英双语。

### 2.5 硬件能力表与构建/测试登记

- `scripts/gen_hwcap.py`、`kernel/hwcap.c`、`docs/硬件适配矩阵.md`：316 SMART 条目由「缺失 / No SMART passthrough.」更新为「支持」，运行时规则 `ANY blk_ahci,blk_nvme,blk_ide 3`；`scripts/check_hw_matrix.py` 通过。
- `Makefile`：内核 SRC 加入 `drivers/storage/smart.c`。
- 新增 `scripts/smart-selftest.c/.sh`，覆盖健康 ATA、坏扇区/温度告警、阈值失败、advisory 属性不失败、70°C 升级失败、寿命属性 177/233、空数据、RETURN STATUS 折叠、ATA/NVMe IDENTIFY 截断、NVMe 健康/降级/备用块/寿命/非法 Kelvin/大计数器钳位、`blkdev_smart` 钩子分发（NULL/无钩子/成功/unsupported/MEDIA_GONE）等：**105 checks passed**，已登记到 `scripts/ci_host.py`。
- `scripts/ahci-cfis-selftest.c/.sh` 增加 SMART FIS 字段与 D2H FIS 偏移 `0x40` 检查，并链接 `smart.c`：**238 checks passed**；`scripts/nvme-queue-selftest.sh` 链接 `smart.c`：**32 checks passed**。

## 3. 构建与验证

- `make all -j4`：**exit=0**，新增/修改文件无 warning；生成 `out/NOVUS.EFI` **16,330,800 B**、`out/apps/diskmgmt.bin` **65,076 B**。
- `scripts/smart-selftest.sh`：**105 checks passed**。
- `scripts/ahci-cfis-selftest.sh`：**238 checks passed**；`scripts/nvme-queue-selftest.sh`：**32 checks passed**。
- `scripts/check_svc_abi.py`：**17/17 passed**；`scripts/check_hw_matrix.py`：**12 项 PASS**（含 153 项数量/唯一 ID/文档同步）。
- `HOSTCC=... CC=... python3 scripts/ci_host.py --timeout 900`：**206 PASS / 0 FAIL，`CI_EXIT=0`**（含新增 `smart-selftest.sh`、`ahci-cfis-selftest.sh`、`nvme-queue-selftest.sh` PASS）。

## 4. 验证边界

- 本机没有 `qemu-system-x86_64`，也没有可直通的真实 ATA/NVMe 硬盘，**未做 QEMU/实机 SMART 读取、真实盘温度/坏扇区采样与 `diskmgmt` UI 截图验证**；ATA/NVMe 命令帧、解析、告警分类与钩子分发由宿主机自测覆盖，真实硬盘联调仍需在真机验证。
- SMART 读取走 AHCI/IDE 原生 ATA 与 NVMe Admin 队列，**不支持 USB 桥接盘的 SAT SMART passthrough**；USB 移动硬盘/转接盒上的 SMART 将显示不支持。
- 本批不执行驱动器自检（SMART EXECUTE OFFLINE/自检日志）、不读取 NVMe Error Information/Device Self-test 日志、不做后台定时轮询或主动弹窗通知；`diskmgmt` 仅在窗口运行期间每约 10 秒刷新一次。
- 阈值判定依赖盘内属性阈值表与常见属性编号（5/187/194/197/198/199/231 等），各厂商私有属性不保证识别；NVMe 枚举了 Composite Temperature（不解析分传感器温度组合），超大 64 位计数器按 32 位饱和截断。
- 本批在独立分支 `feat/disk-smart` 完成，未混入并行待合并批次的文档与代码；批次编号沿用并行约定为第 712 批，sysinfo 使用 `0x0335/0x0336`。
