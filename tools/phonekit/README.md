# phonekit — 手机安装介质生成器（线刷包 / 卡刷包）

`phonekit.py` 是 Novus OS 的宿主端打包工具，用于把 **目标手机专用的 ARM64 内核 / DTB / ramdisk / 系统镜像** 打成：

- **线刷包** `*-fastboot.zip`：`images/*.img` + `flash_all.sh` + `flash_all.bat` + `verify_sha256.ps1` + `SHA256SUMS` + `manifest.json`
- **卡刷包** `*-recovery.zip`：`META-INF/com/google/android/update-binary`（shell 脚本）、`updater-script`、`payload/*.img`、`manifest.json`

内置设备 profile：`huawei`、`honor`、`oppo`、`oneplus`、`realme`、`xiaomi`、`generic`（`list-profiles` 可查看）。卡刷包的 `update-binary` 会校验厂商/品牌、可选 `codename`、整包 CRC、逐分区 SHA-256 以及目标分区是否存在，全部通过后才开始写入，避免写一半失败。

## 用法

```bash
# 列出 profile
python3 tools/phonekit/phonekit.py list-profiles

# 1) 由内核/ramdisk/dtb 生成 Android boot.img（支持 header v0 / v2）
python3 tools/phonekit/phonekit.py mkboot \
  --kernel Image --ramdisk ramdisk.cpio.gz --dtb board.dtb \
  --cmdline "console=ttyMSM0,115200n8" --board myboard \
  --format v2 --output boot.img

# 2) 打包华为线刷包 + 卡刷包（boot.img 也可直接 --image boot=boot.img）
python3 tools/phonekit/phonekit.py build \
  --profile huawei --name novus --version 0.0.2 --codename hwtarget \
  --kernel Image --ramdisk ramdisk.cpio.gz --dtb board.dtb \
  --image system=system.img --image vendor=vendor.img \
  --output-dir out/phone

# OPPO 同理
python3 tools/phonekit/phonekit.py build --profile oppo --codename oppotarget \
  --image boot=boot.img --image system=system.img --output-dir out/phone
```

默认输出可复现（固定 ZIP 时间戳，可用 `SOURCE_DATE_EPOCH` 覆盖）。

## 限制

- 只负责打包与安装脚本生成，**不会解锁 bootloader，也不会绕过华为/OPPO 的官方签名校验**。
- 不生成华为 `UPDATE.APP` 或 OPPO `.ozip` 等需要厂商私钥的官方格式；线刷包在已解锁 fastboot 的设备上使用，卡刷包在 TWRP 等第三方 recovery 中使用。
- 必须提供针对具体机型编译的 ARM64 内核、DTB、ramdisk 和系统镜像；当前仓库的 x86_64 UEFI 镜像不能直接作为手机内核启动。
- 真机量产前需在对应解锁设备上验证分区表、slot/A-B、动态分区（super）与 fastboot/recovery 兼容性。
