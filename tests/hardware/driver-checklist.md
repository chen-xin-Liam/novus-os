# 硬件驱动真机验证清单（tests/hardware）

QEMU 只能证明驱动在虚拟 PCI/USB 设备上能跑；真机验收按 `drivers/<class>/<device>/`
逐类记录证据。每条结论须附串口日志、`nsh hwinfo`（SYS_HWCAP）输出或现场照片，
不得由 QEMU 结果外推。

| 驱动类 | 目录 | 真机检查项 | 证据入口 |
|---|---|---|---|
| USB xHCI / HID | `drivers/usb/xhci/`、`drivers/usb/hid/` | 控制器 BAR0、端口连接与速度、USB 键鼠枚举；U54/U59 卡逐项勾掉 | [真机验证卡-USB-U54](../../docs/真机验证卡-USB-U54.md)、[真机验证卡-USB-U59](../../docs/真机验证卡-USB-U59.md)、[物理机 XHCI USB 调试清单](../../docs/物理机 XHCI USB 调试清单.md)、[启动诊断与鼠标真机交接提示词](../../docs/启动诊断与鼠标真机交接提示词.md) |
| 存储 AHCI / NVMe | `drivers/storage/ahci/`、`drivers/storage/nvme/` | 控制器识别、`[MOUNT]` 根卷挂载、HDD 休眠与热插拔边界 | [存储驱动与 HDD 休眠](../../docs/存储驱动与HDD休眠-2026-11-18.md) |
| 网络 | `drivers/net/` | PCI NIC 枚举、DHCP/DNS、TCP/HTTP；记录未识别的网卡型号 | [硬件适配矩阵](../../docs/硬件适配矩阵.md) |
| GPU / DRM | `drivers/gpu/drm/` | GOP 帧缓冲与 PCI GPU 名称、`nsh hwinfo` 的 GPU 条目 | [硬件适配矩阵](../../docs/硬件适配矩阵.md)、[GPU 硬件加速路线图](../../docs/GPU 硬件加速路线图.md) |
| 音频 | `drivers/audio/` | HDA 控制器探测与自检（`NOVUS_HDA_SELFTEST=1`） | [HDA 音频驱动交接提示词](../../docs/HDA 音频驱动交接提示词.md) |

## 回归顺序

1. `make check-hw` 校验固定硬件能力 ID 与 `docs/硬件适配矩阵.md` 一致；
2. `bash tests/unit/driver-layout.sh` 校验分层契约；
3. `bash tests/qemu/driver-boot.sh` 在没有真机时先覆盖四类存储控制器；
4. 真机跑 `make` / `make iso` 后按上表逐类记录，未测项写「未评估」，不要写「支持」。

驱动兼容性总表见 [`docs/compatibility.md`](../../docs/compatibility.md)，
全系统兼容性口径见 [`COMPATIBILITY.md`](../../COMPATIBILITY.md) §3。
