# 第695批：NovusDefender 变异病毒实时防护、在线查杀与内核强制沙盒

日期：2027-01-01
分支：`feat/novusd-protection`
范围：`user/novusd`（C 核心 + Rust daemon/CLI/平台层）、`kernel/`、`apps/src/`、`scripts/check_svc_abi.py`

## 背景与缺口

原有内置杀毒 NovusDefender 仅能对已知特征做静态扫描，存在四类实际缺口：

1. **变异病毒检测很弱**：模糊检测只比较旧的 32 字节 digest 且大量零填充，短文件之间相似度虚高，单字节替换的真实样本难以稳定命中；内置规则库只有 EICAR，变异指纹库为空。
2. **实时监控不防护**：monitor 收到文件事件只写日志，不调用扫描器，也不会隔离；事件数据只带短文件名，无法定位被改文件。
3. **没有在线查杀**：不能把可疑文件哈希、大小和启发式分数提交到云端服务，也没有云端响应解析与离线回退。
4. **沙盒没有强制力**：旧实现只是 `sysinfo spawn + timeout`，子进程仍可随意写文件、联网、执行其他程序，且记录的是父进程 PID。

## 本批实现

### 1. 内核强制沙盒（`SYS_SANDBOX=84`）

- 新增 syscall 84 `SYS_SANDBOX`（transport），`SVC_OP_MAX` 同步为 84，`scripts/check_svc_abi.py` 的 ABI 断言更新并通过。
- `task_t` 增加 `sandbox_flags`：`fork/clone` 继承、`execve` 保留；策略位 `SANDBOX_DENY_WRITE=0x01`、`SANDBOX_DENY_NET=0x02`、`SANDBOX_DENY_EXEC=0x04`，进入沙盒后只允许继续加位、不能清位。
- `svc_sandbox_denies()` 同时接入 `svc_handle` 与 trap 分派：写文件、网络、执行相关服务以及 transport op 会被拒绝；`open/openat/fs_do_io` 对写权限增加额外检查。
- Rust 应用层 `apps/src/sys.rs` 导出 `SANDBOX_DENY_*` 与 `sandbox_enter()`；shell 的 `novusd` 命令路径解析白名单加入 `online`。

### 2. 变异检测核心（C 与 Rust）

- `hash.c/h` 新增流式 SHA-256（`nd_sha256_init/update/final`，上下文 112 字节），Rust FFI 暴露对应 `Sha256` 封装。
- `heuristic.c` 扩充可疑 API/脚本关键字、MZ/ELF/`#!` 基础分、distinct/printable 评分、多命中组合、打包特征和重复字节特征。
- `fuzzy.c` 重写 digest：改为 32 个局部 2 字节重叠采样（短文件 1 字节特化），消除零尾导致的短文件虚高相似度，同时单字节替换仍保持约 93% 以上相似度。
- 新增 `nd-core/src/builtin.rs`：生成 6 条内置规则（EICAR、`cmd.exe /c powershell`、`powershell -enc`、`powershell*DownloadString`、`CreateRemoteThread`、`VirtualAlloc`）和 4 个内置变异家族指纹（ID 9001–9004，包含 EICAR 与合成脚本/PE 风格样本）。
- `detection.rs` 在模糊相似度 ≥90 或（≥80 且启发式 ≥40）时升级为 `Malicious` 并保留签名规则号；`scanner.rs` 头部样本扩大到 2048 字节。

### 3. 在线查杀

- 新增 `nd-core/src/online.rs`：查询 URL 拼接、URL 解析、`key=value` / JSON / HTTP 响应解析。
- 协议：`GET <endpoint>?sha256=<64hex>&size=<n>&h=<heuristic>&v=<db_version>`，仅接受 HTTP 200/201/202；失败返回 `-1`。
- 平台层 `Hal::http_get` 默认返回 `-18`；`nd-platform-linux` 用 `TcpStream` 实现 HTTP GET（HTTPS 返回 `-18`）；`nd-platform-novus` 新增 `http.rs`，通过 `SYS_HTTPS`（26）与 532 字节 `HttpsReq` 发起 TLS（HTTP_FLAG_H3）。
- Novus 端新增 `/ProgramData/Security/NovusDefender/online.cfg` 配置与命令：
  - `novusd online-config <url>` 保存云端端点；
  - `novusd online <path> [--url URL] [--quarantine]` 执行本地扫描 + 流式 SHA-256 + 启发式 + 云端查询，网络失败时回退本地检测结果，可选隔离。
- 宿主 CLI `nd-cli` 同步使用内置规则/变异库，新增 `online <path> --url URL [--quarantine]`（也读取 `NOVUSD_ONLINE_URL`）。

### 4. 实时监控与自动隔离

- `events.rs` 扩展到 8 个 watch、160 字节路径、快照携带 watch 索引；事件 `data[0]` 为操作码、`data[1..]` 为完整路径（≤63 字节，超长回退文件名）。
- daemon 启动时加载内置变异库，监控 `/temp`、`/Users/alice/Downloads|Desktop|Documents`、`SEC_DIR`、`QDIR`。
- monitor 收到 created/modified 且路径不在 SEC/QDIR 时调用 `scan_file`；结果非 Clean（含 Suspicious）会写告警日志并自动隔离。
- `status` 增加 variants/online/realtime 计数；`selftest` 改用内置 EICAR。

### 5. 真沙盒执行与命令

- `nd-platform-novus/src/lib.rs` 的 `proc_start` 改为 `sys::fork()`：子进程先 `sandbox_enter(flags)` 再 `sys::execve(path)`；父进程记录真实子 PID。`proc_kill` 优先使用 `sys::kill + wait`，`sysinfo kill` 作为回退；新增 `CAP_SANDBOX`。
- `sandbox <app>` 接受内置名（规范化为 `/Novus/bin/<app>.nuc`）或绝对 NUC 路径，策略为禁写/禁网/禁执行 + 1500ms 超时，并展示内核策略。
- `sandbox.rs` 增加 `kernel_flags()` 与 `SANDBOX_DENY_*` 常量。

## 修改文件

- 内核：`kernel/svc.h`、`kernel/svc.c`、`kernel/sched.h`、`kernel/sched.c`、`kernel/trap.c`
- 应用层：`apps/src/sys.rs`、`apps/src/shell/cmds.rs`
- 脚本：`scripts/check_svc_abi.py`
- C 核心：`user/novusd/c/core/include/nd_hash.h`、`src/hash.c`、`src/heuristic.c`、`src/fuzzy.c`、`tests/test_hash.c`、`tests/test_fuzzy.c`
- Rust 核心：`nd-core/src/{builtin.rs,online.rs,detection.rs,scanner.rs,ffi.rs,lib.rs,util/sha256.rs}`
- 平台层：`nd-platform-api/src/lib.rs`、`nd-platform-linux/src/lib.rs`、`nd-platform-novus/src/{http.rs,sandbox.rs,lib.rs,events.rs,app.rs}`
- CLI/测试：`nd-cli/src/main.rs`、`nd-tests/tests/online_mutation.rs`

## 验证记录

1. **Windows MSYS2 完整构建**：`make all -j4` exit=0；生成 `out/NOVUS.EFI` 13,330,557 字节、`out/apps/novusd.bin` 84,248 字节（≤128 KiB 限制）、`out/novus.img` 8,388,608 字节。
2. **ABI / 组件检查**：`python3 scripts/check_svc_abi.py` 17/17 PASS；`python3 scripts/check_components.py` 23/23 PASS。
3. **C 核心测试**：MSYS2 gcc 编译运行 17/17 PASS（含新增流式 SHA-256 和单字节突变模糊测试）。
4. **Rust 宿主测试（Linux vm）**：`cargo test -p nd-tests -- --test-threads=1` 全部通过：detection 5/5、dropped_eicar 1/1、e2e 1/1、online_mutation 4/4（变异 EICAR 家族命中、混淆脚本启发式、流式 SHA、在线协议往返）、quarantine 1/1、update 2/2，共 14 项 0 失败。测试前需确保宿主 `/var/quarantine` 与 `/var/lib/novus` 目录对当前用户可写（沿用既有测试对绝对路径的前提）。
5. **QEMU 实机**：vm 上用本次新构建的 `NOVUS.EFI` + `novus.img` 经 OVMF/OVMF_VARS、q35/TGC 启动到 Desktop，串口日志无 panic/异常，DWM、fileman、taskman、settings 正常上屏（截图 `/home/user/av-qemu/novusd-boot.png`）。这验证了新增 `SYS_SANDBOX` 的 ABI/中断表改动不会阻止内核完成启动、调度与桌面初始化。

## 未验证项与边界

- **未在 QEMU 中完成交互式 CLI 端到端验收**：受无头 QEMU 键鼠注入限制，没有实际在桌面终端里执行 `novusd status / selftest / online / online-config / sandbox` 并截图；`online` 真实云端查询与 `fork+execve` 沙盒的内核拦截行为未在 QEMU 内逐条实测，目前由宿主 Rust 单元测试、C 测试和启动冒烟覆盖。
- **实时监控自动隔离**只在代码路径上接入，未在 QEMU 内创建 EICAR 文件验证隔离落地；且事件路径上限 63 字节、快照读取上限 8192 字节，较大的被改文件无法完整隔离。
- **在线查询限制**：URL 总长上限 191 字节；Linux 宿主平台 HTTPS 返回 `-18`（仅 HTTP）；Novus 端新增的 `SYS_HTTPS`/H3 路径未做真实 TLS 联调。
- **沙盒限制**：策略编码仍为固定 6 字节，超时固定 1500ms，未实现可配置超时；策略位只能叠加不可清除；仅覆盖当前接入的写/网络/执行服务面，不构成完整系统调用隔离。
- **检测口径**：启发式单独高分仍只到 Suspicious，但实时监控会将 Suspicious 也自动隔离，这是有意收紧防护的策略，需在产品文档中持续说明。宿主 `cargo test --workspace --all-targets` 曾出现卡在 `nd-platform-novus` 测试构建产物的现象，根因未定位；`cargo test -p nd-tests` 可稳定通过。
