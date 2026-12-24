# 驱动兼容性矩阵（docs/compatibility.md）

> 全系统兼容性口径见根目录 [COMPATIBILITY.md](../COMPATIBILITY.md) §3；
> 固定硬件能力 ID 与状态定义见 [硬件适配矩阵](硬件适配矩阵.md)。
> 本表只按分离后的 `drivers/` 目录汇总驱动兼容性，状态不高于上述两份文档。

## 状态定义

| 状态 | 含义 |
|---|---|
| 支持 | 有可用驱动路径，并在回归中有证据 |
| 部分 | 仅覆盖基础路径或子集，高级功能未完成 |
| 仅检测 | 只枚举到设备，无可用功能驱动 |
| 缺失 / 未评估 | 无实现 / 无可靠信息来源，不推断为支持 |

## 按驱动类汇总

| 驱动类 | 目录 | 覆盖设备与状态 | 验证入口 |
|---|---|---|---|
| USB xHCI | `drivers/usb/xhci/` | xHCI（部分）：控制器、BOT 存储与 boot HID 可用；hub、USB 3 streams 有限；UHCI（部分）；EHCI 仅检测；USB4 缺失 | [真机验证卡-USB-U54](真机验证卡-USB-U54.md)、[真机验证卡-USB-U59](真机验证卡-USB-U59.md)、[物理机 XHCI USB 调试清单](物理机%20XHCI%20USB%20调试清单.md) |
| USB HID | `drivers/usb/hid/` | USB 键盘 / 鼠标（部分）：boot 协议与报告解析；I2C HID 部分 | `scripts/hid-boot-selftest.sh`、`scripts/hid-pushpop-selftest.sh`、`scripts/xhci-composite-selftest.sh` |
| AHCI / IDE | `drivers/storage/ahci/` | AHCI（部分）：SATA SSD / HDD 块设备；IDE(PIO) 作为回退；旋转介质与休眠策略未区分 | `scripts/ahci-cfis-selftest.sh`、`tests/qemu/driver-boot.sh`、[存储驱动与 HDD 休眠](存储驱动与HDD休眠-2026-11-18.md) |
| NVMe | `drivers/storage/nvme/` | NVMe（支持）：命名空间、admin 与 I/O 队列；M.2 形态由控制器推断 | `scripts/nvme-queue-selftest.sh`、`tests/qemu/driver-boot.sh` |
| 网络 | `drivers/net/` | 快速/千兆以太网（支持）：e1000 / e1000e / rtl8139 / igb / virtio-net；DHCP、DNS、TCP、UDP、NTP、HTTP、NCSI、WiFi 为部分实现 | `scripts/arp-selftest.sh`、`scripts/dhcp-selftest.sh`、`scripts/dns-selftest.sh`、`scripts/net-tcp-selftest.sh`、`scripts/udp-selftest.sh` |
| GPU / DRM | `drivers/gpu/drm/` | Intel UHD / Iris（部分）：PCI 识别 + GOP 帧缓冲可用；AMD / NVIDIA / Arc 仅检测；2D blit 部分；硬件 3D 加速未完成 | `scripts/display-selftest.sh`、`scripts/nd-liquid-selftest.sh`、[GPU 硬件加速路线图](GPU%20硬件加速路线图.md) |
| 音频 | `drivers/audio/` | 板载 HDA（部分）：编解码器枚举与单路播放流；插孔路由有限；USB Audio 缺失 | `NOVUS_HDA_SELFTEST=1`、[HDA 音频驱动交接提示词](HDA%20音频驱动交接提示词.md) |

## 兼容性边界

- 驱动分离不改变 ABI：公共头 `include/novus/{block,usb,drm}.h` 保持原有结构与函数名，
  上层文件系统、VFS 与用户态接口不变。
- 分层契约由 `bash tests/unit/driver-layout.sh` 固定在宿主侧；
  真机验收按 [tests/hardware/driver-checklist.md](../tests/hardware/driver-checklist.md)
  逐类登记，QEMU 结果不得外推为物理硬件支持。
- 冻结格式与版本基线仍以 [COMPATIBILITY.md](../COMPATIBILITY.md) §2 为准；
  兼容性变更多同步更新本表与 `docs/硬件适配矩阵.md`。
