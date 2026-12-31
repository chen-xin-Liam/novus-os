# 物理机 XHCI USB 调试清单

面向 Novus OS 的 xHCI/USB HID 栈：QEMU 已跑通，下面是把它搬到真实主板时用的取证清单。所有日志字符串均取自当前源码中的 `kputs()` 调用；屏幕诊断页字段取自 `usb_banner()` / `usb_port_dump()`，二者不是同一个输出通道，不要混引。

## 1. 文档目的与适用范围

**覆盖**

- 真机首次启动到鼠标可用之间的排查顺序：固件/PCI 层 → 控制器层 → 端口层 → 设备枚举 → HID 报告。
- 串口日志（`kputs()` → VGA + COM1，见 `kernel/klog.h:2-6`）与启动诊断页（`usb_port_dump()`，`kernel/usb.c:5739`）的逐字段解读。
- QEMU 基线与真机日志的对照方法，以及失败模式到定位动作的映射。

**不覆盖**

- xHCI 协议本身的教学；只解释本驱动实际打印出来的事实。
- UHCI（`uhci_init()`，`kernel/usb.c:5448`）之外的 USB 1.1 控制器；EHCI 在本驱动中**明确不使用**（`kernel/usb.c:5118-5120`），只有 EHCI 的机器不受支持。
- 尚未实现或尚未在真机验证的能力，见第 7 节。本文不会把它们写成"已工作"。

**日志通道速查**

| 通道 | 产生位置 | 例子 |
| --- | --- | --- |
| 串口 / klog 环 | `kputs()`，`kernel/kmain.c:154`、`kernel/klog.h:6` | `[USB] caps hcs1=...` |
| 启动诊断页 | `usb_banner()` / `usb_port_dump()`，`kernel/usb.c:5697` / `5739` | `xh=1 p=8 ccs=...` |
| 落盘日志 | `usblog.c` 原始扇区（U 盘 LBA 51200/51201，或内盘 GPT 空隙 LBA 64/65），`kernel/usblog.c:1-20` | 串口内容的事后副本 |

`kputs_hex()` 输出 16 位大写十六进制、带 `0x` 前缀（`kernel/kmain.c:154-164`）；诊断页的 `rp_hex()` 输出小写定宽、无前缀（`kernel/usb.c:5724-5733`）。对照日志时这一点必须归一化。

## 2. 物理机排查清单

### 2.1 主板 xHCI 版本、固件与 ACPI

- [ ] 记录每颗控制器的 `HCCPARAMS1`/`HCCPARAMS2`、`HCSParams1/2`。串口行 `[USB] window ... caplen=... hcs1=... hcs2=... hcc=...`（`usb.c:5199-5209`）与 `[USB] caps hcs1=... hcc1=... hcc2=... dboff=... rtsoff=...`（`usb.c:2695-2705`）都要留档。`hcc1[31:16]` 是 xHCI 扩展能力链偏移；为 0 时 `[USB] no extended capabilities: nothing to hand over`（`usb.c:2637`）。
- [ ] Legacy Support 交接。若链上存在能力 ID 1，日志应为 `[USB] legacy sup=0x... -> 0x... (ownership taken)`；若尾部是 `(firmware still owns the ports)`（`usb.c:2651-2668`），固件仍持有端口，所有 `PORTSC.CCS` 都会读成 0，键盘在 UEFI 固件设置里能用而在 OS 里不可用。
- [ ] 固件隐藏端口。`usb_init()` 用 PCI class `0x0c/0x03`、prog-if `0x30` 过滤（`usb.c:5100-5123`），并信任 Supported Protocol 能力表给出的端口范围（`usb.c:5264-5304`）。诊断页 `fw=` 行来自 boot stage 记录的固件设备路径（`usb.c:5756-5773`），与 `sp=` 行对照：固件说有而 `sp=` 没有，说明控制器没有暴露该范围。
- [ ] `HCRST` 后的 CNR 等待。`[USB] xHCNR still set after HCRST`（`usb.c:2879`）表示 CONFIG/CRCR 写入可能被丢弃；`[USB] reset incomplete; leaving DMA rings untouched`（`usb.c:2821`）表示这次复位没有完成，后续 transfer 全都会失败。
- [ ] PCIe 配置空间是否可见。诊断页 `pci=` / `c03=`（`usb.c:5746-5749`）分别统计 PCI 扫描总数和 class 03 设备数；`xh=` 为 0 而 `c03>0` 说明过滤条件或 prog-if 不匹配（例如只有 EHCI）。

### 2.2 多控制器与端口路由

- [ ] PCH xHCI、Thunderbolt/第三方 xHCI 可能同时存在。诊断页每个控制器一行 `xhN b=<BDF> <id> cl=... h1=... mp=... pt=... hcc=... h2=... bar=...`（`usb.c:5775-5805`）。`mp=` 是 `HCSPARAMS1.MaxPorts`，`pt=` 是本驱动实际扫描端口数（可能被协议表放大，`usb.c:5281-5287`）。
- [ ] 关键陷阱：两个控制器映射到同一窗口会各自报告同一组端口。用 `bar=` 列确认 32 位 BDF 与 BAR 是否两两不同；`kernel/usb.c:5801-5805` 的注释明确记录了这个故障形状。
- [ ] 区分根端口与内置集线器。根端口的链接/复位走 `PORTSC`（`port_power()` `usb.c:2919`、`port_reset()` `usb.c:3006`）；内置 hub 下的设备走 `hub_walk()`（`usb.c:4850`）和 `hub_port_attach()`（`usb.c:4778`），不会经过根端口复位。
- [ ] 前置面板路由：把设备从后置板载口换到前置口，若只在某一类口失效，先查该口属于哪个协议范围（`sp=` 行的 `family@first+count`，`usb.c:5806-5808`）以及是否被 `port3mask` 标成 USB3（`usb.c:5294-5302`）。

### 2.3 内存与 DMA

- [ ] BAR 位置。64 位 BAR 高于 4 GiB 时 `bar[0]` 可能为 0，驱动改读 `bar64[0]`（`usb.c:5146-5148`）并用 `mm_map_phys(bar, 0x10000, MM_MAP_UC)` 映射（`usb.c:5186`）。映射失败打印 `[USB] xhci: the register window could not be mapped`（`usb.c:5189`）；读回不像 xHCI 则打印 `[USB] window at 0x... is not an xHCI controller`（`usb.c:5254-5256`），随后 `va=/l3=/l2=/raw` 页表转储（`usb.c:5229-5240`）。
- [ ] DMA 分配上限。**当前实现不支持 >4 GiB 的 USB DMA**：`dma_contig()` 在物理地址为零、跨 4 GiB 边界或超过 `mm_ram_top()` 时拒绝分配并打印 `[USB] DMA buffer out of range phys=0x... pages=0x...`（`usb.c:522-541`）。没有 bounce buffer，也没有为 USB 设置 DMA mask。
- [x] 缓存一致性：TRB 写入与事件环读取现在都在每次所有权交接处调用 `dma_flush_range()`（新加入的 `usb.c` DMA coherency 段，`clflush` 按 64 字节行取整 + `mfence`）；控制传输的 OUT 数据提交前、IN 数据读取前、HID 报告解码前同样 flush。BAR 仍是 `MM_MAP_UC`。真机需确认没有遗漏的交接点。
- [x] MSI/MSI-X 优先：`usb_irq_start()` 先调用 `xhci_msi_program()`，优先 MSI-X、其次 MSI，失败才退回 INTx，最后才是轮询。`irq_msi_register()` 用与 IOAPIC 相同的向量池（跳过 0x80），避免与 WOW32 冲突。新日志 `[USB] MSI-X controller=... vector=... apic=...`。
- [ ] scratchpad 数组。`[USB] scratchpad pages=0x... arr=0x... buf=0x...`（`usb.c:5383-5389`）；`arr=0` 会让控制器从物理 0 取数组并报 Host System Error。诊断页对应字段是 `spa=`/`n=`，见 `usb.c:5828-5831` 的 `spa=` 输出（`usb.c:5828`）。

### 2.4 中断

- [ ] 中断路径按优先级验证：新代码先尝试 MSI-X / MSI（日志 `[USB] MSI-X controller=... vector=... apic=...`），失败再退回 INTx（`[USB] irq: line ... -> interrupt driven`），再失败才是轮询（`staying polled`）。若只有 `CONFIG_NOVUS_IRQ=0` 的轮询构建能枚举，问题在中断路由（IOAPIC/LAPIC 或 MSI 消息），不在 USB 控制器。
- [ ] 三条可能日志：`[USB] irq: line 0x... -> interrupt driven`（成功，`usb.c:815-817`）；`[USB] irq: no usable line on controller 0x... , staying polled`（`usb.c:802-804`）；`[USB] irq: line 0x... not registered, staying polled`（`usb.c:808-810`）。运行期若 IF 打开但从未收到中断，会打印 `[USB] irq: line 0x... never fired, staying polled`（`usb.c:741-744`）并清 INTE 回落轮询。
- [ ] INTx 共享/丢失：多控制器可能共享同一 line；`irq_register` 失败即回落轮询，不需要改控制器状态。IOAPIC/LAPIC 路由依赖 `CONFIG_NOVUS_IRQ=1`（Kconfig `config NOVUS_IRQ`，`Kconfig:189-196`；Makefile 转成宏，`Makefile:335`）。
- [ ] 确认轮询生效：日志出现任一 `staying polled`，并且设备仍能完成 `[USB] hub scan done: ...`；事件泵在中断关闭时自己复制事件环（`usb.c:573-766` 的注释），不需要额外开关。

### 2.5 电源管理

- [ ] `PORTSC.PP`：`HCCPARAMS1.PPC` 置位时驱动先给端口上电再读 CCS（`usb.c:2919-2947`、`usb.c:3020-3035`）；QEMU 的 PPC=0，此路径在 QEMU 中是 no-op。
- [ ] USB3 链路：`port_wake()` 仅在 USB3 端口把 PLS 写回 RxDetect(5)（`usb.c:2974-3004`）；`port_reset()` 对 USB2 的 U3 端口写 PLS=U0 恢复（`usb.c:3109-3123`）。日志 `[USB] port 0x... was in U3, resumed` 和 `[USB] port 0x... reset left PLS=0x... PORTSC=0x...`（`usb.c:3121-3131`）。
- [ ] 远程唤醒与 S0ix/现代待机：**本驱动未实现**；没有 suspend/resume 路径，`PORTSC.WRC` 只在通用 change-bit 清理里被写 1（`usb.c:3145`）。真机从待机回来后的行为不在本文覆盖范围内。

### 2.6 鼠标兼容性

- [ ] 有线鼠标、2.4G 接收器、蓝牙接收器都表现为 HID 设备；接收器本身可能就是复合设备，注意 `[USB] composite HID: sharing EP0`（`usb.c:4546`）。
- [ ] 设备地址与速度：`[USB] port 0x... connected, speed=0x...`（`usb.c:5526-5530`），速度码直接来自 `PORTSC` bits 10:13（`usb.c:3142`）。
- [ ] HID 解析结果：`[USB] xhci HID addr=0x... port=0x... protocol=boot|report report=0x... kind=keyboard|mouse`（`usb.c:4243-4253`）。`protocol=boot` 表示 Set_Protocol(0) 成功；vendor-specific 接口对 SET_PROTOCOL STALL 时不作为中止条件（`usb.c:3169-3179`）。
- [ ] 其它可能行：`[USB] HID interface ready`（`usb.c:4586`）、`[USB] HID interface ignored (no pointer or keyboard)`（`usb.c:4209`）、`[USB] HID pointer: ... bits, absolute|relative, buttons ...`（`usb.c:3290-3296`）、`[USB] HID touch pad: contacts=... report=... bytes, id=...`（`usb.c:3278-3284`）、`[USB] HID keyboard application`（`usb.c:3303`）、`[USB] HID layout not understood: usage page 0x... usage 0x...`（`usb.c:3306-3310`）。
- [ ] 集线器后的设备：`[USB] hub slot=0x... rootport=0x... level=0x...`（`usb.c:4617-4623`）；三层上限，超出打印 `[USB] hub: nesting deeper than three tiers, not walked`（`usb.c:4860`）。

## 3. 启动日志逐项解读

按出现顺序，逐项对照。任一项缺失即在该层停止。

| 序号 | 日志字符串（源码位置） | 判断 |
| --- | --- | --- |
| 1 | `[USB] no usable BAR0 (bar0=... bar64=...)`（`usb.c:5159`） | PCI 没有给 BAR，驱动尝试重定位后仍失败 |
| 2 | `[USB] window 0x... caplen=... hcs1=... hcs2=... hcc=...`（`usb.c:5199`） | 寄存器窗口可读；`caplen` 低字节即 CAPLENGTH |
| 3 | `[USB] xhci: the register window could not be mapped`（`usb.c:5189`） | `mm_map_phys` 失败，通常是物理地址/尺寸问题 |
| 4 | `[USB] window at 0x... is not an xHCI controller`（`usb.c:5254`） | 读到别的设备；下一行起是 `va=/l3=/l2=/raw` 页表转储 |
| 5 | `[USB] legacy sup=... -> ... (ownership taken\|firmware still owns the ports)`（`usb.c:2651`） | 固件是否交出端口 |
| 6 | `[USB] no extended capabilities: nothing to hand over`（`usb.c:2637`） | 无 legacy 能力，无需交接 |
| 7 | `[USB] DMA buffer out of range phys=... pages=...`（`usb.c:531`） | DMA 超出 4 GiB/内存顶，控制器被丢弃 |
| 8 | `[USB] no DMA memory for xHCI`（`usb.c:5344`） | 连续页分配失败 |
| 9 | `[USB] scratchpad pages=... arr=... buf=...`（`usb.c:5383`） | scratchpad 数组已指向合法物理页 |
| 10 | `[USB] xhci slots=... erst=... event=...`（`usb.c:5422`） | ERST/事件环物理地址；`slots` 即 MaxSlotsEn |
| 11 | `[USB] caps hcs1=... hcc1=... hcc2=... dboff=... rtsoff=...`（`usb.c:2695`） | 控制器自述能力 |
| 12 | `[USB] proto rev=... ports=...+... speeds=...`（`usb.c:2721`） | 每个 Supported Protocol 段一行；`ports=<first>+<count>` |
| 13 | `[USB] xhci <bus>:<dev>.<fn> ports=<十进制>`（`usb.c:4355-4365`） | `usb_log_bdf()`；`ports` 是 MaxPorts 十进制值 |
| 14 | `[USB] xHCNR still set after HCRST`（`usb.c:2879`）或 `[USB] reset incomplete; leaving DMA rings untouched`（`usb.c:2821`） | 控制器复位未完成，后续全失败 |
| 15 | `[USB] irq: ...`（`usb.c:802/808/815/741`） | 中断或轮询路径，见 2.4 |
| 16 | `[USB] USBSTS.FATAL set before port 0x..., clearing`（`usb.c:5492`） | 之前有 sticky Host System Error，已清除 |
| 17 | `[USB] port 0x... was in U3, resumed` / `reset left PLS=... PORTSC=...`（`usb.c:3121/3125`） | USB2 链路恢复动作 |
| 18 | `[USB] port reset failed PORTSC=0x...`（`usb.c:3148`） | 复位后 CCS 或 PED 丢失 |
| 19 | `[USB] port 0x... connected, speed=0x...`（`usb.c:5526`） | 端口已链接，速度码就位 |
| 20 | `[USB] first xfer budget 3000 ms`（`usb.c:4136`） | 首次 GET_DESCRIPTOR 用了放宽预算 |
| 21 | `[USB] probe port 0x... speed=0x... step=0x... controller=0x... ok\|failed`（`usb.c:5542`） | **每行一个端口的结论**；`step` 是失败步骤 |
| 22 | `[USB] ev#0x... type=0x... slot=0x... ep=0x... code=0x... p2=0x...`（`usb.c:680-692`） | 前若干事件；`code` 是 TRB 完成码 |
| 23 | `[USB] xfer port=0x... step=0x... slot=0x... pass=0x... idx=0x... cy=0x... len=0x... req=0x...`（`usb.c:1529`）与 `[USB] xfer done ... ms=...`（`usb.c:1752`） | 控制传输进出；`req` 是 setup[1]（bRequest） |
| 24 | `[USB] ep0 rc 0x... code 0x... slot=0x... bmRequestType=0x... bRequest=0x... ms=0x... ep0_phys=0x... data_phys=0x...`（`usb.c:1678-1693`） | 失败的 EP0 请求的完整上下文 |
| 25 | `[USB] at failure: portsc=0x... port=0x... ep0deq=0x.../0x... usbsts=0x...`（`usb.c:1712-1722`） | 失败瞬间的端口与控制器状态 |
| 26 | `[USB] ep0 doorbell: bar_off=0x... slot=0x... deq=0x.../0x... -> 2ms 0x.../0x... (ring fetched\|ring NOT fetched)`（`usb.c:1639-1651`） | 判定门铃是否送达、环是否被取 |
| 27 | `[USB] xhci HID addr=... port=... protocol=... report=... kind=...`（`usb.c:4243`） | HID 接口已配置 |
| 28 | `[USB] hub scan done: ccs=0x... cn=0x... msd=0x...`（`usb.c:5631`） | 首轮端口遍历结束；`ccs>0 && cn=0` 是复位/电源问题 |
| 29 | `[USB] port pass continues in the input tick`（`usb.c:5647`） | 首轮超时，剩余端口在输入 tick 继续 |
| 30 | `[USB] hotplug: device on port 0x... attached` / `hotplug: port 0x... disconnected`（`usb.c:3852/3881`） | 热插拔路径已触发 |

**`step` 数值含义**（`g_att_step` 赋值点）：1 Enable Slot（`usb.c:4084`）、2 Address Device（`usb.c:4089`）、3 GET_DESCRIPTOR(Device, 8)（`usb.c:4119`）、4 GET_DESCRIPTOR(Config, 9)（`usb.c:4154`）、5 GET_DESCRIPTOR(Config, full)（`usb.c:4169`）、6 parse_config / SET_CONFIGURATION（`usb.c:4180`）、7 HID 接口未解析、8 中断端点未就绪、9 完成（诊断页注释 `usb.c:5867-5869`）。

**TRB 完成码**：以 `code=0x...` 的十六进制值为准。源码明确出现的语义有 `6` = STALL（`usb.c:3059`、`:558-560`）、`5` = TRB Error、`14` = Ring Underrun（`docs/真机验证卡-USB-U59.md` 的空环探针）；诊断页 `ec=` 中 `T` = 0xFF（无任何完成，`usb.c:5884`）、`o` = 0xFE（驱动自身拒绝描述符，`usb.c:5886`）。其余码值查 xHCI 规范 4.9.1，不要凭猜。

**诊断页字段**：`xh=/p=/ccs=/cn=/st=/msd=/mi=/ht=`（`usb_banner()`，`usb.c:5703-5718`）；`pci=/c03=/fw=`、`xhN b=... bar=...`、`sp=...`、`psc=...`、`pre=...`、`rs=...`、`at=...`、`ec=...`、`chk=... crq=...`、`ev=... sts=...`、`ev0=... sts0=...`、`evs=... hch=... hse=... try=...`、`tmb=... tm=...`、`td0=...`、`dc0=...`（`usb_port_dump()`，`usb.c:5746-6015`）。其中 `chk` 的四 bit 分别检查 HCH、CRCR、ERDP、MaxSlotsEn（`usb.c:5899-5927`）；`tmb=0` 表示时钟未校准，`tm=ffff` 表示等待跑到了迭代上限。

## 4. 分阶段调试步骤

**关于编译开关的准确说明**：Kconfig 里与本调试相关的只有 `CONFIG_NOVUS_IRQ`（`Kconfig:189-196`，默认 y，依赖 `CONFIG_NOVUS_SCHED`），Makefile 把它转成 `-DCONFIG_NOVUS_IRQ=1|0`（`Makefile:335`）。**代码中不存在 `CONFIG_NOVUS_USB` 或 `CONFIG_NOVUS_XHCI` 这两个符号**；不要按不存在的开关去改配置。`CONFIG_NOVUS_IRQ=0` 时 `usb_irq_start()` 的整个函数体被 `#if` 去掉（`usb.c:792-819`），xHCI 永远轮询，但控制器/枚举其余逻辑不变。轮询本身没有独立编译开关，由 `irq_ok` 和运行期的 `never fired` 判定自动生效。

1. **BIOS/固件设置**：打开 XHCI、关闭"USB 限制/USB 3.0 开关"之类的隐藏项；记录 UEFI 固件设置下键鼠是否工作。若主板有 Legacy USB 选项，记下开/关两种结果。目的是先判断 Legacy Support 交接（`usb.c:2632-2675`）。
2. **QEMU 基线**：`bash scripts/qemu-smoke.sh --scenario xhci` 使用 `-device qemu-xhci -device usb-kbd -device usb-mouse`（i440fx，`scripts/qemu-smoke.sh:81-82`、`:936-937`），检查 `out/qemu-smoke/serial-xhci.log` 的 usb.controller/usb.enumeration/usb.no-errors 三项（`scripts/qemu-smoke.sh:432-457`）。若你的基线用的是 `nec-usb-xhci`，单独保留那份日志，不要和脚本产物混用。`scripts/run.sh` 用 q35，但**没有显式挂 xHCI 设备**（`scripts/run.sh` 末尾的 `qemu-system-x86_64` 命令行），它只把 COM1 接到 stdio。
3. **首次真机启动 + 串口**：接 COM1 抓全量串口日志。优先用 `usblog`：内核把同一份 log 镜像到 VGA 与 COM1（`kernel/klog.h:2-6`），并可由 `usblog_retry()` / `usblog_flush(1)` 落到启动介质（`kernel/usblog.c:1-20`、`kernel/usblog.h:14-20`）。按第 3 节顺序逐项打勾，停在第一个缺失项。
4. **区分 MSI 与 INTx**：默认构建先看是否出现 `[USB] MSI-X controller=... vector=... apic=...` 或 `[USB] MSI controller=...`。若没有 MSI 行，说明能力链/向量池回退到了 INTx，检查 `-> interrupt driven` 是否出现。要强制走轮询路径，用 `CONFIG_NOVUS_IRQ=0` 重建一次，与默认构建对比：`=1` 时设备应完成枚举，`=0` 时完全没有 `irq:` / `MSI` 行但设备仍应枚举。若只有 `=0` 能枚举，问题在中断路由（MSI 消息、IOAPIC/LAPIC），不在 USB 控制器。
5. **强制轮询**：不需要改代码。出现 `no usable line`、`not registered` 或运行期 `never fired` 任一行即已回落（`usb.c:802-810`、`:741-744`）。确认 `[USB] hub scan done:` 仍出现且 `cn>0`。
6. **一次只接一个设备**：先从后置板载 USB2 口接一个有线鼠标。成功后再换 USB3 口、再换前置面板口。每步保存完整串口日志和诊断页文字。
7. **集线器测试**：接入一个不带外设的 hub，再逐级挂设备。观察 `[USB] hub ports=... char=... poweron=...`（`usb.c:4871`）、`[USB] hub port N device speed=...`（`usb.c:4811`）、`[USB] hub: no port power switching, ports left as they are`（`usb.c:4900`）。确认三层限制和 TT 分支（`usb.c:4819-4827`）。
8. **热插拔测试**：桌面起来后插拔设备，确认 `[USB] hotplug: device on port N attached` / `port N disconnected`（`usb.c:3852/3881`）；hub 下子设备看 `[USB] hotplug: hub port N connected speed=...`（`usb.c:5006-5010`）。

## 5. QEMU 与真机日志对比方法

1. 采集 QEMU：`make smoke` 生成 `out/ci/smoke/serial.log`（`scripts/ci_smoke.py:136`、`:160`）；xHCI 专项用 `bash scripts/qemu-smoke.sh --scenario xhci` 生成 `out/qemu-smoke/serial-xhci.log`。采集真机：COM1 重定向或 `usblog` 读回的原始文本。
2. 归一化：`kputs_hex()` 是 `0x` + 16 位大写（`kernel/kmain.c:154`），`usblog` 是同一文本；把 `0x[0-9A-F]+` 统一成 `<HEX>`，把 `[0-9]+ ms` 统一成 `<MS>`。只比较字段结构，不比较具体数值。
3. 抽取并并排：

```python
#!/usr/bin/env python3
# 从两份日志抽出 USB 行并归一化，输出可直接 diff 的两列文本
import re, sys

KEYS = ("caps ", "proto ", "window ", "xhci ", "irq: ", "scratchpad ",
        "port ", "probe port ", "hotplug", "hub ", "HID ", "xhci HID ",
        "ev#", "ep0 ", "xfer ", "cmd ", "transfer ", "hub scan done")

def norm(line):
    s = line[line.find("[USB]"):] if "[USB]" in line else ""
    if not s:
        return ""
    s = re.sub(r"0x[0-9A-Fa-f]+", "<HEX>", s)
    s = re.sub(r"\b\d+\s+ms\b", "<MS> ms", s)
    return s.rstrip()

def extract(path):
    out = []
    with open(path, "rb") as f:
        for raw in f:
            s = raw.decode("utf-8", "replace").rstrip("\r\n")
            if "[USB]" in s and any(k in s for k in KEYS):
                out.append(norm(s))
    return out

a, b = extract(sys.argv[1]), extract(sys.argv[2])
print("# QEMU\t# PHYSICAL")
for i in range(max(len(a), len(b))):
    print(f"{a[i] if i < len(a) else ''}\t{b[i] if i < len(b) else ''}")
```

4. 判定表：

| 字段 | 期望 | 说明 |
| --- | --- | --- |
| `caps hcs1/hcc1/hcc2/dboff/rtsoff` | 可不同 | 版本差异本身是排查对象，不是错误 |
| `proto ports=...+...`、`speed` 掩码 | 逐控制器对应 | 速度范围与 QEMU 单一范围不同属正常（`usb.c:2684` 注释） |
| 端口数 `ports=`/`pt=` | 可不同 | 真机端口更多，须 ≤ `USB_MAX_PORTS` |
| `step=` 序列、`code=` 完成码 | **应一致** | 同一设备在同一阶段失败，说明是代码路径问题 |
| `connected, speed=` 的速度码 | **应一致** | 同型号设备速度码不同 = 端口落在错误协议范围 |
| `hub level=`、`device speed=` | **应一致** | 拓扑语义应与 QEMU 一致 |
| BAR、VA/PA、DMA 物理地址 | 必然不同 | 只比较形态与合法区间 |
| `irq:` 行与中断路由 | 必然不同 | 真机可能 `staying polled` |
| `PORTSC` 数值 | 必然不同 | 只比较 PLS/PP/CCS 位 |

## 6. 常见失败模式 → 定位动作

| 失败模式 | 证据 | 定位动作 |
| --- | --- | --- |
| 找不到控制器 | `xh=0`、`c03>0` 或 `c03=0` | 查 prog-if 是否 0x30、`CONFIG_NOVUS_IRQ` 无关的 PCI 扫描上限（`usb.c:5084`）；确认没有 EHCI-only |
| BAR 读回全 F / 窗口错误 | `window at ... is not an xHCI controller` + `raw` 转储 | 查 Memory Space Enable、`MM_MAP_UC` 映射（`usb.c:5178-5186`）、BAR64 高位 |
| `HCRST` 卡住 / CNR 不清 | `xHCNR still set after HCRST`、`reset incomplete` | 查固件交接与供电；`chk=` 的 bit0/bit3；确认 CONFIG/CRCR 未被丢弃（`usb.c:2866-2881`） |
| 所有端口 `CCS=0` | `ccs=0` 但 `p>0` | 查 `(ownership taken)`、`PPC` 与 `port_power()`、`port3mask`；对照诊断页 `pre=` 与 `psc=`（`usb.c:5847`） |
| 端口复位被拒 | `port reset failed PORTSC=...` 或 `rs=` 位为 1/2 | 查 `port_reset()` 的 PLS 分支；USB2 不应写 RxDetect（`usb.c:3054-3061`） |
| 设备识别但 `SET_ADDRESS` STALL | `step=2`，`code=6` | 查 `PORTSC.PED` 与 `PR` 时序（`usb.c:3080-3096`）、TRSTRCY 是否执行（`usb.c:3157`） |
| `GET_DESCRIPTOR` 超时 | `step=3`，`code=0xff`、`ec=T` | 查 `[USB] ep0 doorbell ... (ring NOT fetched)`、`evs=` 的 transfer 计数、`hch=` |
| `first xfer` 就失败但 QEMU 正常 | `[USB] first xfer budget 3000 ms` 后 `step=3 failed` | 查 DMA 地址合法性、`USBSTS.FATAL` 清除、`mfence()` 后的环内容 |
| HID 在 QEMU 动、真机不动 | `protocol=report`、`kind=mouse` 但无事件 | 查 `[USB] HID layout not understood`、`HID pointer:` 的 absolute/relative、`hid_boot` 回退 |
| 复合设备第二个接口失败 | `composite HID: sharing EP0`、`no DMA for second HID iface` | 查 `parse_config()` 的接口循环与 DMA 余量（`usb.c:4546-4558`） |
| 中断永不触发 | `never fired, staying polled` | 查 IOAPIC/LAPIC 路由、`IRQ_LEVEL` 注册；用 `CONFIG_NOVUS_IRQ=0` 对照确认 |
| 事件环停滞 | `ev=` 索引不动、`evs=` 的 xfer 为 0、`hch=0` | 查 ERST/ERDP 是否被写进段内（`chk=` bit2）、`xhci_hc_reset()` 是否重编程（`usb.c:2790-2850`） |
| 热插拔检测不到 | 无 `hotplug: ... attached` | 查 CSC 是否被 `xhci_port_changes()` 提前清掉（`usb.c:838-857`）、`g_hub_done`（`usb.c:3795`） |
| hub 下子设备不枚举 | `hub port N device failed to enumerate` | 查 hub 描述符 `char=`/`poweron=`、三层限制、TT 槽位（`usb.c:4819-4827`） |
| hub 遍历中途停 | `hub walk stopped at port N after ... ms` | 查 `tmb=`/`tm=` 时钟，hub 是否 NAK 状态请求（`usb.c:4909-4919`） |
| DMA 地址越界 | `[USB] DMA buffer out of range phys=... pages=...` | 当前无 bounce buffer；换低地址内存/减少分配，见第 7 节 |
| USB3 链路停在非 U0 | `reset left PLS=... PORTSC=...` | 查 `port_is_usb3()` 的 `port3mask` 是否来自协议表；USB2 端口不应写 PLS=5 |
| 时钟未校准导致假超时 | `[USB] no calibrated clock, waits fall back to the iteration cap` 或 `tmb=0` | 查 `cpu_uptime_us()` 与 ACPI PM timer；本驱动的等待依赖毫秒预算（`usb.c:909-928`） |
| 控制器自行停机反复重启 | 诊断页 `ht=` 增长、`chk` bit0 清零 | 查 HCRST 后的全量重编程路径 `xhci_hc_reset()`（`usb.c:2784-2851`） |

## 7. 需要在真机上补充验证的开放问题

- **MSI/MSI-X**：已实现 MSI-X 优先、MSI 次之、INTx 再次、轮询兜底（`xhci_msi_program()` 与新增的 `irq_msi_register()`）。真机上的能力链、向量分配和 INTx 禁用位是否在所有芯片组上都按预期工作，未验证。
- **DMA 缓存一致性**：TRB、事件环、控制传输数据、HID 报告在每次所有权交接处新增 `dma_flush_range()`（`clflush` + `mfence`）。真机（尤其非一致 DMA 或 Thunderbolt 控制器）是否仍有遗漏交接点，未验证。
- **>4 GiB DMA**：`dma_contig()` 明确拒绝（`usb.c:529-539`），无 bounce buffer、无 DMA mask。固件把 xHCI BAR 放到 4 GiB 以上可映射（`usb.c:5146-5186`），但 DMA 缓冲不行；真机大内存布局下的实际影响未验证。
- **USB3 SS.Inactive 专门恢复**：`port_wake()` 新增 PLS=6 的独立日志与更长的 RxDetect 恢复等待，真机恢复成功率未验证。
- **控制传输重试**：`xhci_attach_port()` 有重试梯度和 `try=` 计数（`usb.c:4440-4508`、`usb.c:5976-5977`），但不同厂商对第二次 reset 的反应差异未做真机矩阵。
- **HID Push/Pop 解析**：`kernel/hid.c` 已加入 Push(0xA4)/Pop(0xB4) 处理与 `HID_MAX_PUSH=8`，并有 `scripts/hid-pushpop-selftest.*`。QEMU 自带描述符从不产生 Push/Pop，须以厂商复合设备描述符在真机上验证。
- **中断向量池与 MSI 注册**：`kernel/irq.c` / `kernel/irq.h` 的 IOAPIC 向量分配/回收与 `irq_msi_register()` 一起提交，静态/host 测试通过，真机中断行为未验证。
- **S0ix / 远程唤醒**：无实现，见 2.5。真机从现代待机返回后的端口状态未知。
- **`fw=` 设备路径**：由 boot stage 写入 shared memory（`usb.c:5750-5773`），只在 ExitBootServices 前可得。不同固件的路径编码格式未做交叉验证；`?:?` 表示固件给了无效值。
