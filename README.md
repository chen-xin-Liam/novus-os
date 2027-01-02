# Novus OS

[安装与系统需求](docs/%E5%AE%89%E8%A3%85%E6%8C%87%E5%8D%97.md) · [使用手册](docs/%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C.md) · [软件安装与移除](docs/%E8%BD%AF%E4%BB%B6%E5%AE%89%E8%A3%85%E4%B8%8E%E5%8D%B8%E8%BD%BD%E6%8C%87%E5%8D%97.md) · [更新与恢复](docs/%E7%B3%BB%E7%BB%9F%E6%9B%B4%E6%96%B0%E6%8C%87%E5%8D%97.md) · [已知问题](docs/%E5%B7%B2%E7%9F%A5%E9%97%AE%E9%A2%98.md)

[首发验收报告](docs/%E9%A6%96%E6%AC%A1%E6%AD%A3%E5%BC%8F%E5%8F%91%E8%A1%8C%E9%AA%8C%E6%94%B6%E6%8A%A5%E5%91%8A.md) · [发行与校验](docs/%E5%8F%91%E5%B8%83%E6%B5%81%E7%A8%8B%E8%AF%B4%E6%98%8E.md) · [应用交付](docs/%E5%BA%94%E7%94%A8%E4%BA%A4%E4%BB%98%E6%8C%87%E5%8D%97.md) · [参与项目](CONTRIBUTING.md)

如果遇到蓝屏停止画面，请记下停止码以及最后一步执行的操作。重启后可以在终端输入 `help bsod`，或是在内置浏览器按下 F1 查看离线说明。另请参阅[停止码与故障排查](docs/%E6%95%85%E9%9A%9C%E6%8E%92%E6%9F%A5.md)、[问题反馈](https://github.com/chen-xin-Liam/novus-os/issues/new/choose)以及[安全问题私密上报](SECURITY.md)。

**一套从零自研的 x86_64 UEFI 桌面操作系统。**

内核、文件系统、图形栈、窗口管理器、可执行格式、模块签名、更新体系——全部自研。外部引入的代码与数据统一放在 `third_party/` 目录（参见该目录下的 README）。采用 GPLv2 开源协议。

| [中文](README.md) | [English](docs/en/README.md) |
| --- | --- |
| **当前版本** | 点击切换 |

[全部英文文档索引](docs/en/INDEX.md)

> 
> 当前版本：**0.0.2（V0.0.2，开发中；已发布 0.0.1）** · 开发阶段：M0–M12 规划已铺开，部分功能仍在迭代完善
> 最低内存 2 GiB（推荐 4–8 GiB） · 可在 QEMU/OVMF 中运行 · 详细开发进度参见 [ROADMAP.md](ROADMAP.md)

---

## 为什么关注 Novus OS

| 亮点 | 说明 |
| --- | --- |
| **从内核态到用户态完全自研** | C 语言编写内核 + Rust `no_std` 内置应用；抢占式调度、每个进程拥有独立页表、系统调用 ABI 已冻结 |
| **自研文件系统** | NovusFS：预写日志（WAL）、Merkle 完整性校验、双超级块、fsck 分级修复策略 |
| **自研图形栈** | NovusDisplay：支持 UEFI GOP 多输出、离屏合成、完整 Unicode 字形、中文拼音输入法、Fluent 主题 |
| **自研窗口协议** | Novus-WM 2.0：窗口管理、IPC 消息通信、Mini-DWM 表面重定向与零拷贝画面翻转 |
| **自研可执行格式** | NUC：将 x86_64 原生机器码直接映射到 ring 3 运行，无虚拟机、不解释字节码 |
| **签名与更新体系** | NKM 内核模块 Ed25519 签名 + novu 分级增量更新（全量包 / 热修复 / NPA / 应用补丁） |
| **兼容层原型** | Win32 PE32+ 加载器 + 141 条 API + 模拟注册表，能够运行独立打包的 Windows 示例程序 |
| **对开发者友好** | 三套扩展模板（GUI 应用 / shell 命令 / Nuomi 脚本），仅需修改 2–4 处代码即可接入系统 |

---

## 运行截图

| 引导界面 | 桌面 |
| --- | --- |
| ![引导](docs/pic/image-20261024193249509.png) | ![桌面](docs/pic/image-20261024192858114.png) |

| 设置 | 网络管理器 |
| --- | --- |
| ![设置](docs/pic/image-20261024193146582.png) | ![网络管理器](docs/pic/image-20261024193225826.png) |

| 文件管理器 |
| --- |
| ![文件管理器](docs/pic/image-20261024193441675.png) |

---

## 快速上手

```
# 依赖（Ubuntu/Debian）
sudo apt install -y build-essential gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 \
  binutils-mingw-w64-x86-64 gcc-mingw-w64-i686 clang \
  mingw-w64 qemu-system-x86 ovmf python3
rustup target add x86_64-pc-windows-msvc
rustup target add x86_64-unknown-none

# 构建并启动（Linux 主机也可以直接运行 scripts/build-linux.sh，脚本会先校验上面这些依赖）
make
make run
```

看到 `[ND] demo desktop painted` 和 `[HALT] entering the scheduler` 就代表系统启动成功。
完整环境配置、构建目标列表与故障排查参见 [BUILD.md](BUILD.md)。

---

## 文档地图（按需求查阅）

| 我想要… | 查阅位置 |
| --- | --- |
| 了解系统分层结构、数据流转方式 | [ARCHITECTURE.md](ARCHITECTURE.md) |
| 查看已完成功能、待开发计划 | [ROADMAP.md](ROADMAP.md) |
| 查询术语、缩写、模块定义 | [GLOSSARY.md](GLOSSARY.md) |
| 查阅已实现的 ABI（系统调用、NUC、NKM、IPC） | [ABI.md](ABI.md) |
| 查看硬件/格式/语言兼容矩阵 | [COMPATIBILITY.md](COMPATIBILITY.md) |
| 编写闭源专有设备驱动 | [DRIVER-LICENSE.md](DRIVER-LICENSE.md) |
| 查看版本变更记录以及 **ABI 破坏性变更高亮** | [CHANGELOG.md](CHANGELOG.md) |
| 学习构建、打包、运行与校验流程 | [BUILD.md](BUILD.md) |
| 开始贡献代码 | [CONTRIBUTING.md](CONTRIBUTING.md) |
| 查阅 C/Rust 代码规范 | [CODESTYLE.md](CODESTYLE.md) |
| 了解社区行为准则 | [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) |
| 上报安全问题 / 了解安全边界 | [SECURITY.md](SECURITY.md) |
| 查阅冻结格式规范（NUC/NKM/NUP/INS/IPC/更新协议） | [docs/](docs/) |

> 
> **给新参与者**：推荐阅读顺序：[GLOSSARY.md](GLOSSARY.md) → [ARCHITECTURE.md](ARCHITECTURE.md) → [BUILD.md](BUILD.md) → [CONTRIBUTING.md](CONTRIBUTING.md)。

---

## 当前总览

| 里程碑 | 主题 | 状态 |
| --- | --- | --- |
| M0–M6 | 引导、内存、文件系统、Merkle 校验、调度、图形、IPC/窗口管理器 | 已完成 |
| M7 | cppcc C++ 子集编译器 | 基础版本完成，C++11 核心特性持续补全 |
| M8 | 内置系统应用（文件管理器 / 任务管理器 / 设置 / 网络 / 会话 / 终端） | 已完成 |
| M9 | Win32 兼容层原型 + Win11 风格中文桌面 | 原型完成，能力边界详见文档 |
| M10 | Fluent 主题 + 图形化安装向导 | 已实现 |
| M11 | 多语言支持、会话分流、USB/显示输入输出 | 第一阶段完成 |
| M12 | 设备管理器 + Mini-DWM | 已实现 |

**重要限制说明**（详见 [ROADMAP.md §4](ROADMAP.md) 与 [SECURITY.md §5](SECURITY.md)）：

- 不等同于 Secure Boot；最小权限 CAP、端口强身份校验、硬件真随机数生成器仍属于规范目标，尚未全部落地。
- 仅支持单 TCP 会话、DNS 单事务；无线网络仅可识别，暂不支持连接；无硬件 2D 加速、无垂直同步中断。
- 通用 `./app.nuc` 执行尚未实现，目前仅引导阶段可以加载固定演示程序。

---

## 架构简示

```
flowchart TB
    APP["用户态（ring 3）<br/>内置应用 · nsh · Nuomi · cppcc · novusd"]
    ABI["syscall ABI · IPC 端口"]
    KERN["内核（ring 0）<br/>调度 · 内存 · NovusFS/VFS · 网络 · 图形 · Win32"]
    FW["UEFI 固件<br/>GOP / 块设备 I/O / 内存表"]
    HW["x86_64 硬件"]
    APP --> ABI --> KERN --> HW
    FW --> KERN
```

完整分层、启动流程、数据流与镜像结构见 [ARCHITECTURE.md](ARCHITECTURE.md)。

---

## 设计原则

1. **核心全部自研**：不引入外部操作系统内核与基础库；Nuomi C 参考实现、Noto 字体、Unifont 衍生字形这类外部资源统一放在 `third_party/` 登记隔离。
2. **单向依赖**：模块解耦，禁止循环依赖；驱动与协议分层清晰。
3. **ABI 冻结**：NUC/NKM/NUP/INS/IPC 等格式字段与版本固定，同一主版本保证向下兼容。
4. **故障降级**：用户程序崩溃不会拖垮内核；轻微错误输出警告后继续运行，不轻易触发内核 panic。
5. **如实记录**：未完成功能、已知限制、文档与代码不一致的地方都明确标注，不把规划目标宣传为已实现能力。

---

## 目录结构速览

```
arch/x86_64/   UEFI 入口、引导阶段、AP 跳板、汇编桩代码
kernel/        调度、系统调用、内存管理、驱动、网络、Win32/PE、安装程序
fs/            VFS、NovusFS、FAT、ISO9660、ext4
security/      NKM 签名、TLS、更新包校验、证书根集合
graphics/      NovusDisplay、控件库、桌面、字体、主题、输入法
wm/novus-wm/   窗口管理器与协议服务端
apps/          Rust no_std 内置应用、nsh、Nuomi
user/          cppcc、win32 兼容层、novusd
third_party/   外部来源代码与数据（Nuomi C 参考实现、Noto 字体）
tools/         主机端镜像/打包/签名/生成工具
scripts/       自检脚本、QEMU 测试、镜像校验、本地 CI
docs/          设计文档与冻结格式规范
```

根目录不存在 `system/`、`user/shell/`——这是早期规划；硬件驱动已经拆分到 `drivers/`，公共头文件放在 `include/novus/`，最终目录结构以 [CONTRIBUTING.md §1.2](CONTRIBUTING.md) 为准。

---

## 参与贡献

- 先阅读 [CONTRIBUTING.md](CONTRIBUTING.md)：开发环境、验证矩阵、PR 提交规范。
- 新手可以从 [templates/](templates/) 的三条扩展路线入手，不需要先吃透内核。
- 代码规范参考 [CODESTYLE.md](CODESTYLE.md)；社区规范参考 [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)。
- 安全漏洞请**不要**在公开渠道贴细节，按 [SECURITY.md](SECURITY.md) 的方式私下上报。

---

## 许可协议

GPLv2。提交者保留自身版权，所有修改后的源码依照项目条款开源。详见 [LICENSE](LICENSE) 与 [COPYING](COPYING)。

第三方可以**闭源分发设备驱动**：项目依据 GPLv2 第 10 条提供额外许可权限，约束条件和边界见 [DRIVER-LICENSE.md](DRIVER-LICENSE.md)（驱动仍要求签名，并且只能使用已经冻结的 ABI）。
