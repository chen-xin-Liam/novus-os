# 第715批：USB 设备分类识别与存储/串口/HID 适配

> 日期：2027-01-02
> 目标：完善 USB 设备识别，支持 USB 存储、串口、HID 设备分类识别与适配
> 分支：`feat/usb-classify`（基于 `main` `f7374916d9f9f5c8e719df53c25658ddfd61bda5`）

## 1. 背景

原 USB 枚举只在配置描述符里寻找 Mass Storage、HID、Hub 三类接口：识别不到 HID/存储时直接返回失败；xhci 的挂接路径把所有非 HID/非 Hub 设备都当成移动磁盘去发 BOT 命令，CDC 串口、音频、视频、打印机、厂商自定义设备既没有分类，也会被误探测成坏盘。设备管理器与硬件 ID 也只有固定的 `USB\VID_0000&PID_0000`，看不到真实的 VID/PID 与类别。

本批新增纯逻辑、可宿主测试的共享分类模块 `include/novus/usb_class.h`，并接入 xHCI、EHCI、UHCI 三条控制器路径与设备管理器。

## 2. 实现

### 2.1 新增共享分类模块 `include/novus/usb_class.h`

- **USB 类代码与规范类别**：定义 Audio/CDC/HID/Physical/Image/Printer/Mass Storage/Hub/CDC Data/Smart Card/Video/Wireless/Misc/Application/Vendor 等接口类码；归一化为 `USB_CAT_UNKNOWN/STORAGE/SERIAL/HID/HUB/AUDIO/VIDEO/PRINTER/NETWORK/WIRELESS/COMPOSITE/IMAGE/VENDOR/OTHER`。
- **18 字节设备描述符解析**：读取 VID/PID/bcdDevice 与 `bDeviceClass/SubClass/Protocol`；短缓冲（≥8 字节）按可用长度容错。
- **配置描述符遍历**：按 `bLength` 安全检查（长度 0/越界立即终止），只采纳 alternate setting 0 的接口与端点；解析：
  - Mass Storage（0x08）：记录接口号与 bulk IN/OUT 端点/mps；
  - CDC ACM（0x02/0x02/0x01 通信接口 + 0x0A 数据接口）：记录通信接口、interrupt IN 通知端点、数据 bulk IN/OUT 端点、mps 与 interval；缺少 bulk 数据端点时不认作可用串口；
  - 常见 USB-UART 桥：FTDI（`0403:6001/6010/6011/6014/6015/8372`）、CP210x（`10C4:EA60/EA70/EA71/EA63`）、CH340（`1A86:7523/5523/55D3/55D4`）、PL2303（`067B:2303/23A3/23C3/23D3`），从 vendor-specific（0xFF）接口提取 bulk 端点对；
  - HID（0x03）：统计带 interrupt IN 的 HID 接口数量，记录首个接口的 subclass/protocol/端点/mps/interval；不以 boot protocol 缺失为由丢弃；
  - Hub（0x09）、多接口同类的音频/视频等被动类别；多个不同功能类归为 composite；Misc 设备类归 composite；无类归 unknown。
- **统一查询接口**：`usb_class_parse_device`、`usb_class_parse_config`、`usb_class_bridge_kind`、`usb_class_name`、`usb_serial_kind_name`，供驱动与测试共用。

### 2.2 `include/novus/usb.h` 扩展

- 新增 `USB_INFO_HUB/SERIAL/HID/AUDIO/VIDEO/PRINTER/NETWORK/WIRELESS/IMAGE/COMPOSITE/VENDOR/OTHER`（保留既有 `STORAGE/KEYBOARD/MOUSE` 编号）。
- 新增通用 HID 子类 `USB_HID_OTHER/TOUCH/GAMEPAD/CONSUMER/TABLET`。
- `usb_info_t` 末尾追加（只增不改旧字段顺序）：`category`、`dev_class/subclass/protocol`、`iface_class/subclass/protocol`、`hid_kind`、`serial_kind`、`vendor/product`。

### 2.3 xHCI 驱动（`drivers/usb/xhci/usb.c`）

- 枚举设备时在读取前 8 字节、更新 EP0 MPS 后再读取完整 18 字节设备描述符，保存 VID/PID/bcdDevice/类三元组；第二次请求失败回退前 8 字节，不阻断枚举。
- `parse_config` 改用共享分类器：
  - 存储：沿用 BOT bulk IN/OUT 端点与 `msc_iface`，行为不变；
  - 串口：支持 CDC ACM 与 FTDI/CP210x/CH340/PL2303 桥，新增 `USB_KIND_SERIAL`，配置 bulk 数据端点并发布；CDC ACM 额外发送 `SET_LINE_CODING`（115200 8N1）与 `SET_CONTROL_LINE_STATE`（DTR+RTS）；桥接芯片仅配置通用 bulk 端点；
  - HID：键盘/鼠标/触摸板继续走原输入路径；根据 HID 报告描述符应用用途识别 gamepad、consumer、tablet 及其他 HID，设置 `USB_HID_*` 并发布为 `USB_INFO_HID`，不错误武装无消费者的输入端点；
  - Hub：沿用 Hub 遍历；
  - 其余已识别类（audio/video/printer/network/wireless/image/composite/vendor/other）以及缺少可用端点的设备以 `USB_KIND_OTHER` 发布并打印类别、VID/PID、类码，**不再进入 Mass Storage 路径当磁盘探测**。
- `xhci_dev_release`/热插拔/复用槽位逻辑保持兼容；复合 HID 子接口继承属主设备的 VID/PID/设备类字段。
- `usb_device_info` 按真实类别映射 `USB_INFO_*` 并回填全部新增字段；`usb_hid_poll` 只轮询键盘/鼠标/触摸板。

### 2.4 EHCI / UHCI 驱动

- **EHCI**（`drivers/usb/ehci/ehci.c`）：`ehci_parse_config` 改用共享分类器，使用 18 字节设备描述符；仍按原路径挂接 boot HID 与 Bulk-Only 存储；串口与其它类别能打印真实类名/VID/PID；`ehci_dev_t`、`ehci_device_info` 回填 category/接口类/VID/PID/设备类。
- **UHCI**（`drivers/usb/xhci/uhci.c`）：SET_ADDRESS 后读取完整 18 字节设备描述符；用共享分类器判断 Hub、HID 与串口/存储/被动类别；HID 挂接记录设备类、接口类、VID/PID；串口/存储等不再只报 "has no boot-protocol HID interface"，而是打印识别出的类别与 VID/PID（UHCI 仍只驱动 boot HID）。

### 2.5 设备管理器（`kernel/devtab.c`）

- USB 设备列表新增：通用 HID（Gamepad/Consumer Control/Tablet/Touch/Input Device）、USB Serial Device（按 CDC ACM/FTDI/CP210x/CH340/PL2303 命名）、USB Hub、Audio/Video/Printing/Network/Wireless/Imaging/Composite/Vendor/Device；存储仍归入磁盘驱动器。
- 硬件 ID 使用真实值：`USB\VID_xxxx&PID_xxxx&CLASS_xx`，串口附加 `&SER_xx`，HID 附加 `&HID_xx`；位置描述附带归一化类别名。

### 2.6 测试接入

- 新增 `scripts/usb-class-selftest.c` / `.sh`：75 项核心断言，覆盖设备描述符、MSC、CDC ACM、仅有通信接口的 CDC 不误判、HID 多接口/无 boot protocol、alternate setting 隔离、Hub、五类 USB-UART 桥 VID/PID、无 bulk 端点的桥不误判、Audio/Video/Printer/Wireless/Composite/Vendor 被动类别、空/截断/畸形描述符与名称表。
- 扩展 `scripts/xhci-composite-selftest.c`：通过真实 xHCI `parse_config` 覆盖 MSC、CDC ACM、FTDI 桥与 Audio 归类。
- `scripts/ci_host.py` 的 `OPTIONAL_SHELL` 加入 `usb-class-selftest.sh`。

## 3. 构建与宿主回归

- 完整构建 `make all -j4`：**exit=0**；新增/修改文件无编译警告（既有 `kernel/apps.c` 初始化警告保持原样）；生成 `out/NOVUS.EFI` **13,775,796 字节**（MD5 `30150EAD431CB7A43ACBB59A80090CDF`）。
- 宿主回归实测：
  - `bash scripts/usb-class-selftest.sh`：**75 checks, 0 failures**；
  - `bash scripts/xhci-composite-selftest.sh`：**passed**（含新增分类解析断言）；
  - `bash scripts/usb-defer-selftest.sh`：**28 checks, 0 failures**；
  - `bash scripts/xhci-fields-selftest.sh`：**passed**；
  - `bash scripts/xhci-physical-selftest.sh`：**28 checks, 0 failures**；
  - `python3 scripts/ci_host.py --timeout 900`：**200 PASS / 0 FAIL，CI_EXIT=0**（含新增 `usb-class-selftest.sh` PASS）。

## 4. 验证边界

- 本机环境无 `qemu-system-x86_64`，**未做真实 U 盘/串口/HID 设备插拔、QEMU 启动与界面截图验证**；分类逻辑通过构造真实形态描述符的宿主测试覆盖，EHCI/UHCI 改动仅经过完整编译验证。
- **串口适配不包含 tty/COM 字符设备层**：xHCI 下 CDC ACM 配置了数据端点并设置 115200 8N1、DTR+RTS，桥接芯片配置了通用 bulk 端点并列入设备管理器，但尚未接入 shell/终端读写流；FTDI/CP210x/CH340/PL2303 的厂商专有波特率/流控寄存器未配置。EHCI/UHCI 仅识别并记录串口类别，不承担串口数据传输。
- 通用 HID（gamepad/consumer/tablet/other）已识别、发布并显示在设备管理器，但没有对应输入事件解码/消费者；键盘、鼠标、触摸板路径保持原样。
- 桥接芯片表只覆盖常用 VID/PID；未列出的厂商自定义串口芯片归为 `vendor`，需补充表项后才能按串口适配。
- CDC 串口仅识别 ACM（02/02/01）；CDC ECM/NCM 等网络类不归为串口。
- EHCI 的被动类别设备只在日志中报告，不进入设备管理器列表（EHCI 设备表只保存已挂接的 HID/存储）；UHCI 仍只驱动 boot HID。
- `usb_info_t` 结构体尺寸因末尾追加字段而变化，所有内核内提供者（xHCI/UHCI/EHCI）已同步更新；不涉及用户态导出 ABI。
- HID 报告描述符沿用既有 255 字节读取上限。
