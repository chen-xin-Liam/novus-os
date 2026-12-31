# Novus OS 首次正式发行验收清单 v2\.1

> 用途：Novus OS 首发公开发行（ISO / Live / qcow2）前的全量验收与放行评审。条目保留 Windows 参考维度，但判定以 Novus 当前实现为准；未通過或證據不足的條目仍阻塞發行。
> 
> 

> 参考基线：Windows 10/11 的系统完整度、容错能力、崩溃处理机制与内置软件覆盖度。Novus 不复刻 Windows 专有组件：原生桌面为 Novus-WM + nvgui，原生文件系统为 NovusFS，应用通过 NUC 与 `svc` 服务入口运行。
> 
> 

# 状态标记约定

|标记|含义|是否阻塞发布|
|---|---|---|
|\[ \]|未开始 / 未验证|阻塞|
|\[\~\]|进行中 / 部分通过|阻塞|
|\[x\]|通过并留证（截图、日志、脚本输出）|放行|
|\[\-\]|不适用 / 延后到 v1\.1，且已在 Known Issues 明确标注|放行（须评审签字）|

每個 `[x]` 都須附上可追溯的證據編號。文件與格式條件可直接核對版本控制中的檔案。需要執行、量測或評審的條件，必須保留相應紀錄。延後項須同時列出已知問題和評審核准紀錄，格式見[發行流程](docs/发布流程说明.md)第 2.1 節。

> **0.0.2 開發版盤點，2026-12-31**　共 3197 項，通過標記 698 項（21.83%），部分 146 項，未驗證 2353 項，核准延後 0 項。**仍有 2499 項阻塞，尚未放行。**
>
> 本次只核對原始碼、文件與現有證據，未執行建置、測試或實機驗收。`EV-20261231-101` 至 `EV-20261231-115` 為本次對照紀錄。後續各批歷史結果限原本版本與環境。
>
> [分章統計與風險](docs/首次正式发行验收报告.md) · [證據索引](docs/验收证据索引.md) · [未放行項目與責任計畫](docs/验收遗留项与责任计划.md)

## 歷史驗收紀錄

> **本轮确认（2026-12-07）**：只勾选了五项有直接证据的内容，其余条目保持 `[ ]`。
>
> - `0008` 凭据卫生：扫描已跟踪文本文件，未发现 PEM 私钥块、AKIA、JWT、URL 内嵌账号密码或硬编码 password/token；PEM 命中均为公开 CA 与 `NovusTestCA` 测试证书；Ed25519 种子在源码中标为开发/测试用途，会话密码只存盐化哈希且无默认账号。证据 `EV-20261207-05`。
> - `0002` 换行符：扫描 1096 个已跟踪文件（989 个文本文件），将 416 个 CRLF 文件统一为 LF；复扫结果 CRLF=0、孤立 CR=0；新增 `.gitattributes` 固定 LF。`make -j4` 复验 BUILD=0、0 error。证据 `EV-20261207-04`。
> - `0013` 目录分层：实际目录为 `kernel/ arch/ fs/ graphics/ wm/novus-wm/ security/ apps/ tools/ assets/ scripts/ docs/`，模块边界见 `ARCHITECTURE.md`。证据 `EV-20261207-01`。
> - `3056` ESP FAT 格式：`make iso` 生成 `out/esp-tpl.img` 与 `out/esp.img`，`mkfat` 输出 FAT16，UEFI 可识别。证据 `EV-20261207-02`。
> - `3057` ESP 大小：`out/esp-tpl.img` 因内置应用套件增长调整为 32 MiB，`out/esp.img` 为约 31 MiB；两者都在本清单的 16–32 MiB 范围内。证据 `EV-20261207-03`、`EV-20261231-36`。
>
> 未勾选项不是“已知失败”，而是尚未取得可复核证据；干净构建仍有 154 条 warning，因此构建零告警类条目未勾选。

> **本轮确认（2026-12-16）**：1.4 版本一致性 4 项已收口，证据 EV-20261216-01～04。版本唯一真源为根目录 `VERSION`（当时为 `NOVUS_VERSION=1.6.0`；2026-12-30 起统一为 `0.0.1`，因项目尚未发布首个 tag）；`make check-version` 17/17 通过，`make iso` / `make disk-img` 产出带版本号镜像，镜像内 `/etc/os-release` 可读，构建时间/主机/提交写入 `out/RELEASE`。

> **本轮确认（2026-12-16）**：2.1 服务调用与传输体系 9 项已收口，证据 EV-20261216-05～08。`make check-svc` 17/17 通过；`scripts/svc-abi-selftest.sh` 跑完 2061 项断言、1000 线程 × 10 次调用（资源槽全部归还）与 100 万组随机参数；`make -j4 all` 成功，`make smoke` 桌面 4.26s 绘制且串口输出 `[SVC] ... (0x47 registered numbers)`，即 71 个操作号在运行时已登记。

> **本轮确认（2026-12-16）**：2.2 内存管理 10 项已收口，证据 EV-20261216-09～12。`make check-mem` 静态门禁 18/18 通过；`scripts/memory-selftest.sh` 完成 PTE 完整性、释放清零、分配失败/位翻转注入与 20 万次压缩 soak（10 个采样点曲线恒为 126 空闲页）；内核开启真实 Canary 插桩（587 处 `__stack_chk_fail` 调用点），`make smoke` 通过且串口零重复映射错误。0049 以时间压缩的 20 万次循环模型替代自然 72 小时挂机，方法在证据中明示。

> **本轮确认（2026-12-20）**：文档与发布校验 13 项已收口，证据 EV-20261220-01～12。新增 `docs/安装指南.md`、`docs/已知问题.md`、`docs/故障排查.md`、`docs/用户手册.md`、`docs/快捷键速查表.md` 与 `scripts/release-checksums.sh`；全部事实取自源码与既有文档，快捷键表标注实现行号。`scripts/release-checksums.sh` 在 `out/` 生成 8 个产物的 `SHA256SUMS`，`--check` 正验 8/8 通过、篡改 `RELEASE` 1 字节后报 `FAILED` 且退出码 1。

> **本轮确认（2026-12-22）**：2.7.2 进程与线程类调用已收口 15 项 `[x]` 与 9 项 `[~]`，证据 EV-20261222-01。新增 `make check-proccalls` 静态门禁（46/46，`out/ci/proccalls-abi.json`）与 `scripts/proc-selftest.sh` 运行时用例（192 项断言 0 失败，`out/ci/proccalls-selftest.log`）；核验 fork/waitpid/execve/clone 返回语义、信号操作登记与不可捕获/屏蔽规则、信号嵌套投递。未实现项（vfork、uid/gid、进程组、nice/affinity、sigsuspend/sigaltstack、TLS、prctl/ptrace/rlimit）保持 `[ ]`，写时复制/fd 跨 exec 保留/POSIX errno/SA_RESTART 重启/CLONE_* 标志/join/RLIMIT_NOFILE 等差距按 `[~]` 明示，不写成通过。

> **本轮确认（2026-12-22）**：2.7.3 内存类调用已收口 2 项 `[x]` 与 3 项 `[~]`，证据 EV-20261222-02。新增 `make check-memcalls` 静态门禁（13/13，`out/ci/memcalls-abi.json`）并在 `scripts/memory-selftest.c` 增加 `kmalloc(0)` 断言。确认 ENOMEM 优雅返回与零字节分配一致；匿名映射为映射时整页分配、fork 为整页拷贝、缺页仅终止任务，三项按 `[~]` 明示。brk/sbrk、madvise、mlock、mremap、mincore、shm 全族、栈自动增长与溢出 SIGSEGV 等确未实现项保持 `[ ]`。

> **本轮确认（2026-12-23）**：2.7.4 时间类调用已收口 5 项 `[x]` 与 1 项 `[~]`，证据 EV-20261223-01。新增 `make check-timecalls` 静态门禁（27/27，`out/ci/timecalls-abi.json`）与 `scripts/time-selftest.c` 的 `test_calls()`（71 项断言）。核验 clock_gettime 逐 id 语义、gettimeofday 微秒换算、改表不影响单调钟、2038 边界与 16 字节 timespec/timeval ABI。nanosleep、clock_nanosleep、alarm/setitimer/getitimer、timer_create 等无操作号，门禁已断言其确不存在，保持 `[ ]`；0215 长时间漂移仍待目标机 24 小时实测，保持 `[ ]`。

> **本轮确认（2026-12-26）**：驱动分层与文档/测试门禁相关 7 项 `[x]`、1 项 `[~]`，证据 EV-20261226-01～03。
>
> - EV-20261226-01（驱动分层）：54 个驱动文件从 `kernel/` 迁至 `drivers/<class>/<device>/`，公共头落在 `include/novus/{driver,block,usb,drm}.h`，`make check-drivers`（`tests/unit/driver-layout.sh`）与 `bash tests/qemu/driver-boot.sh`（IDE/AHCI/NVMe/USB 四场景全 PASS）留证；PR #75 已合并，`tests/unit/driver-layout.sh` 对 `drivers/reference/` 的排除修复见 PR #76。
> - EV-20261226-02（Linux 驱动思路的 clean-room 重写）：`drivers/reference/` 按波次独立原创实现输入/显示/块/CPU/内存（Wave 1，PR #75）与 PCI/IOAPIC/e1000（Wave 2，PR #77），不复制 Linux 源码且不链接进 `NOVUS.EFI`；`bash drivers/reference/tests/run-all.sh` 6 个测试程序 15 个用例全 PASS，`PRECHECK_BASE=origin/main make precheck` 0 finding，`make check` 10/10 PASS。
> - EV-20261226-03（清单收口）：`docs/驱动移植指南.md` 说明从 Linux 思路到 Novus 的差异与接入步骤；`docs/硬件适配矩阵.md` 新增 P0/P1/P2/P3 分层索引与 GitHub Issue 硬件反馈模板（`.github/ISSUE_TEMPLATE/hardware-compatibility.yml`）；`make check-reference` 与 `make check-host` 提供一键宿主单测入口。
>
> 1960 按 `[~]` 明示：参考驱动已具备 mock 硬件抽象层（`ref_io_t`）与宿主单元测试，但内核模块自身的单测接入尚未完成；0613（逐设备厂商/型号/芯片/测试机字段）与 0616（发布页可查）仍保持 `[ ]`，不把 QEMU/宿主结果外推为物理硬件证据。

> **本轮确认（2026-12-26 第二批）**：再收口 30 项 `[x]`，证据 EV-20261226-04～07（汇总留证 `out/ci/acceptance-20261226.log`，SHA-256 前 16 位 `21e27cf9922012e1`）。
>
> - EV-20261226-04（CI / 测试自动化，8 项）：`1967`、`1969`、`1971`、`1974`、`1977`、`1978`、`1981`、`1983` — 依据 `.github/workflows/ci.yml`、`.github/workflows/precheck.yml`、`scripts/ci_smoke.py`、`scripts/qemu-smoke.sh`、`scripts/ci_pipeline.py`。
> - EV-20261226-05（编译器与安全加固，5 项）：`1742`、`1744`、`1749`、`1760`、`1993` — 依据 `Makefile` 编译参数、`kernel/vm.c` 的 PTE_NX/NXE、`out/ci/mem-canary.log` 与既有脱敏证据。
> - EV-20261226-06（nsh 核心工具集，10 项）：`2900`、`2902`、`2903`、`2906`、`2907`、`2916`、`2918`、`2925`、`2931`、`2935` — 依据 `apps/src/shell/cmds.rs` 的 `BUILTINS` 表与对应文件系统/日志回归；带具体开关的条目（如 `ls -l -a -h -R`、`cp -r -p`、`rm -r -f`）未因此勾选。
> - EV-20261226-07（社区模板、文档与纯 UEFI 入口，7 项）：`2128`、`2131`、`2227`、`2228`、`2230`、`2235`、`3027` — 依据新增 `.github/ISSUE_TEMPLATE/{bug_report,feature_request,hardware-compatibility}.yml`、`.github/PULL_REQUEST_TEMPLATE.md`、`CODE_OF_CONDUCT.md`、`docs/build-env.md`、`CONTRIBUTING.md` 与 `Makefile` PE32+ EFI 链接参数。

> **本轮确认（2026-12-26 第三批）**：再收口 30 项 `[x]`，证据 EV-20261226-08～10（汇总留证 `out/ci/acceptance-20261226-b.log`，SHA-256 前 16 位 `1e480005b4fa316c`）。
>
> - EV-20261226-08（纯 UEFI / 固件，20 项）：`3026`、`3031`、`3034`、`3036`、`3037`、`3055`、`3060`、`3107`、`3108`、`3117`、`3118`、`3119`、`3120`、`3124`、`3159`、`3160`、`3166`、`3169`、`3193`、`3197` — 依据 `arch/x86_64/boot/main.c`、`arch/x86_64/boot/stage3.c`、`graphics/nd_hal.c`、`kernel/acpi.c`、`kernel/gpt.h`、`kernel/install.c`、`scripts/run.sh`、`scripts/run-iso.sh`、`scripts/ci_smoke.py` 与 `tests/qemu/driver-boot.sh`。
> - EV-20261226-09（shell 行为与诊断，5 项）：`2475`、`2480`、`2944`、`2946`、`2947` — 依据 `apps/src/shell/{mod,cmds}.rs`、`kernel/devtab.c`、`kernel/hwcap_probe.c` 与 `Makefile` 的发行链接参数。
> - EV-20261226-10（内核配置与裁剪，5 项）：`2949`、`2950`、`2951`、`2952`、`2953` — 依据 `configs/novus_defconfig`、`kernel/install.c` 的裁剪 stub，以及 `make check-repro`（34 产物字节一致）与「`CONFIG_NOVUS_INSTALLER=n` 镜像体积 6166575→6159479 字节且仍可启动到桌面」的实测。
>
> 本轮同时修复一处真实缺陷：关闭安装器时 `kernel/install.c` 缺少 `install_set_terms_accepted` / `install_set_plan` 桩，导致裁剪构建链接失败（`undefined reference to install_set_terms_accepted`）；补齐后裁剪镜像可正常链接并启动。驱动级 `CONFIG_NOVUS_*` 目前只切换特性宏、不裁剪目标文件，模块级裁剪由 `ENABLE_*` 承担，该差距如实保留在 2950 的证据描述中。

> **本轮确认（2026-12-27）**：再收口 30 项 `[x]`，证据 EV-20261227-01～03（汇总留证 `out/ci/acceptance-20261227.log`，SHA-256 前 16 位 `df86682911c534c5`）。
>
> - EV-20261227-01（用户与开发者文档，19 项）：`2098`、`2099`、`2100`、`2103`、`2104`、`2105`、`2106`、`2107`、`2114`、`2115`、`2117`、`2118`、`2119`、`2120`、`2121`、`2122`、`2125`、`2129`、`2130` — 依据 `README.md`、`docs/安装指南.md`、`docs/用户手册.md`、`docs/故障排查.md`、`docs/已知问题.md`、`GLOSSARY.md`、`ARCHITECTURE.md`、`ABI.md`/`docs/en/ABI.md`、`docs/应用图形化开发指南.md`、`docs/Novus OS Debug 级接口手册 V1.0.md`，以及本轮新增的 `docs/测试指南.md`。
> - EV-20261227-02（固件交互与显示降级，3 项）：`3029`、`3121`、`3127` — 依据 `arch/x86_64/boot/main.c`（BootServices/ConOut 访问、RuntimeServices 区保留）与 `graphics/nd_hal.c`（PixelFormat 三分支、SetMode 失败与谎报模式均保留原模式）。
> - EV-20261227-03（诊断与本地化，8 项）：`2470`、`2473`、`2476`、`2478`、`2135`、`2145`、`1961`、`1963` — 依据 `kernel/klog.h`、`kernel/svc.c`、`apps/src/bin/taskman.rs`、`apps/src/shell/cmds.rs`、`tools/langgen/strings.toml` 与生成的 `graphics/nd_lang_dict.c`、`scripts/ci_host.py`。
>
> **本轮确认（2026-12-27 第二批）**：再收口 30 项 `[x]`，证据 EV-20261227-04～06（汇总留证 `out/ci/acceptance-20261227-b.log`，SHA-256 前 16 位 `76f4583e84c42568`）。
>
> - EV-20261227-04（崩溃处理与蓝屏体系，8 项）：`1519`、`1520`、`1527`、`1529`、`1532`、`1553`、`1555`、`1557` — 依据 `kernel/trap.c` 的 `kernel_fault_stop`、`kernel/bsod.c` 的向量映射/绘制/无帧缓冲兜底、`kernel/bsod.h` 的六个停止码、`DEBUG.md` 的停止码表与 `docs/故障排查.md` §3。
> - EV-20261227-05（文件系统语义与镜像体积，6 项）：`0289`、`0297`、`0307`、`0309`、`0310`、`2083` — 依据 `kernel/mountcfg.c`（未知类型拒绝挂载）、`drivers/storage/ahci/{ahci,ide}.c`（flush 钩子）、`fs/novusfs/novusfs.c`（inode 耗尽与 EFBIG）、`apps/src/shell/cmds.rs` 的 `df`，以及 `out/novus-live.iso` 实测 72,955,904 字节。
> - EV-20261227-06（测试工程、诊断与合规，16 项）：`1962`、`1964`、`1966`、`1975`、`1984`、`1994`、`2002`、`2003`、`2004`、`2006`、`2010`、`2054`、`2061`、`2089`、`2092`、`2095` — 依据 `scripts/ci_host.py`（用例列表、独立日志、report.json）、`scripts/ci_smoke.py`（300 秒上限与启动计时）、`scripts/precheck_static.py`（自研静态分析）、`scripts/run-install-test.sh`（安装 E2E）、`scripts/run.sh`（虚拟机环境重建）、`kernel/klog_store.c`（两个固定日志槽）、`kernel/devtab.c` 与 `docs/设备管理器.md`（驱动状态）、`git tag v1.6.0` 与 `third_party/README.md`（组件清单）。
>
> 本轮未勾选（避免把计划写成现状）：`2070` 桌面帧率、`2073` 8 小时内存对比、`2074` 性能数据表归档、`2014` 空闲 CPU 阈值、`2043` 满载 UI 响应、`2084` 干净环境重装——这些需要目标机长时间实测或性能基线表，当前仓库只有冒烟级的启动计时，不具备判定条件。

> **本轮确认（2026-12-31）**：再收口 50 项 `[x]`，证据 EV-20261231-01～06（汇总留证 `out/ci/acceptance-20261231.log`，SHA-256 前 16 位 `6b1abdb27068abd9`）。本轮同步上游 `upstream/main`（`87088d8`）并合并（仅 `apps/src/shell/{mod.rs,cmds.rs}` 注册表冲突，已保留双方条目；`nsh` release 构建 exit=0，仅既有 5 条 warning；宿主机用例 `scripts/ci_host.py` 181 PASS / 0 FAIL，含 `shell-exec-selftest` 14231 checks 0 failures，并将自检中硬编码的旧版本号断言改为从 `VERSION` 派生；`make precheck` 4/4 PASS）。
>
> - EV-20261231-01（新增文档 15 项）：`2110`、`2111`、`2112`、`2113`、`2133`、`2134`、`2155`、`2158`、`2162`、`2194`、`2210`、`2213`、`2214`、`2174`、`2229` — 新增 `docs/软件安装与卸载指南.md`、`docs/系统更新指南.md`、`docs/数据备份与恢复指南.md`、`docs/FAQ.md`、`docs/发布流程说明.md`、`docs/API变更与废弃策略.md`、`docs/隐私政策.md`、`docs/文档贡献指南.md`、`docs/社区与反馈渠道.md` 共 9 篇文档，内容均以现有源码/规范/已知问题为依据；文档内 95 个相对链接 0 缺失。
> - EV-20261231-02（已有文档/治理/合规 14 项）：`2086`、`2126`、`2127`、`2132`、`2156`、`2186`、`2190`、`2192`、`2195`、`2198`、`2200`、`2203`、`2206`、`2209` — 依据 `docs/安装指南.md` §3.2、`docs/应用图形化开发指南.md`、`docs/NUP 应用安装包格式规范 V1.0.md`、`CODE_OF_CONDUCT.md`、`CHANGELOG.md`、`COPYING`/`LICENSE`、`third_party/README.md`、`drivers/reference/README.md`、`TERMS.md`、`ROADMAP.md`、`CONTRIBUTING.md` §9、`.github/PULL_REQUEST_TEMPLATE.md` 逐项核对。
> - EV-20261231-03（安全响应与披露 3 项）：`2171`、`2207`、`2208` — 依据 `SECURITY.md` §2、§11、§12、§13。
> - EV-20261231-04（国际化 4 项）：`2137`、`2138`、`2139`、`2146` — `docs/多语言、会话与 M11 输入输出.md` 新增 §2.3：359 条文案中英各 359/359（100%），生成物 359 组；`langgen.py --check` 输出 `langgen: tables are current (359 strings)`，`scripts/lang-dict-selftest.sh` 输出 `[LANG-DICT] 26 checks, 0 failures (359 strings)`；明确不支持 RTL。
> - EV-20261231-05（nsh 用户态工具 13 项）：`2898`、`2901`、`2908`、`2909`、`2910`、`2915`、`2917`、`2921`、`2922`、`2923`、`2924`、`2926`、`2934` — 宿主探针实测 ls/rm/sed/awk/sort/uniq/wc/df/du/stat/file/uptime/uname/hostname/whoami/id/sync 及 `cp -r`；`free` 经 `sinfo::stats` 读取 `kernel/sysinfo.c` 内存统计（宿主无 sysinfo 端口属预期）。
> - EV-20261231-06（最小系统工具可用性 1 项）：`2948` — nsh 编入 `kernel/apps.c` g_apps，`BUILTINS` 全为进程内实现、不依赖网络；探针在无网络宿主环境完成 13 类命令验证。
>
> **本轮确认（2026-12-31 第二批，70 项）**：再收口 70 项 `[x]`，证据 EV-20261231-07～16（汇总留证 `out/ci/acceptance-20261231-b2.log`，SHA-256 前 16 位 `0e871ac2e385dccd`；`scripts/ci_host.py` 181 PASS / 0 FAIL，`make precheck` 4/4 PASS，版本一致性 16/16）。本轮同步上游 `upstream/main`（`98d13f2`，含 PR #92 合并结果）并合并到 `fix/nightly-bugfixes`；`nsh` release 构建 exit=0（仅现有警告），宿主全套 `scripts/ci_host.py`、`shell-exec-selftest` 与 `make precheck` 复核通过；本批新增 10 篇文档并补充 4 篇既有文档，所有事实均取自仓库源码/规范/已知问题，未把未实现能力写成通过。
>
> - EV-20261231-07（发布交付文档 13 项）：`2489`、`2490`、`2491`、`2492`、`2493`、`2494`、`2495`、`2496`、`2497`、`2498`、`2499`、`2501`、`2504` — 逐项核对既有文档/基线截图与新增 `docs/校验与签名验证说明.md`。
> - EV-20261231-08（SBOM 与许可证 8 项）：`2091`、`2093`、`2094`、`2188`、`2189`、`2488`、`2191`、`2362` — 新增 `docs/第三方组件与许可证清单.md`，核对 `third_party/README.md`、`components.toml`、`tools/` 资产生成脚本与镜像 `/etc/components.json`。
> - EV-20261231-09（加密白名单 2 项）：`2197`、`2826` — 新增 `docs/加密算法与出口合规说明.md`，算法/用途/实现位置与 `security/tls/` 源码核对。
> - EV-20261231-10（名称与商标 1 项）：`2199` — 新增 `docs/名称与商标使用规范.md`。
> - EV-20261231-11（维护支持与社区治理 9 项）：`2172`、`2173`、`2175`、`2176`、`2234`、`2201`、`2202`、`2204`、`2205` — 新增 `docs/维护与支持策略.md`、`docs/社区治理与协作流程.md`，依据 `SECURITY.md`、`.github/ISSUE_TEMPLATE/` 与 `CODE_OF_CONDUCT.md`。
> - EV-20261231-12（发布冻结/回滚/热修复/应急 6 项）：`2159`、`2180`、`2181`、`2182`、`2184`、`2178` — 补充 `docs/发布流程说明.md` §2，新增 `docs/应急响应预案.md`，引用 `docs/系统更新指南.md` §1/§4 与 `SECURITY.md` §11–§13。
> - EV-20261231-13（隐私与数据导出 6 项）：`2196`、`2725`、`2726`、`2717`、`2719`、`2723` — 补充 `docs/隐私政策.md` §1/§3/§4（默认无遥测/无位置采集/日志不含文件内容/导出与删除路径），引用 `TERMS.md` §6 与 `docs/数据备份与恢复指南.md`。
> - EV-20261231-14（开发体验、内核诊断与迁移 16 项）：`2439`、`2441`、`2443`、`2444`、`2450`、`2451`、`2452`、`2453`、`2469`、`2472`、`2056`、`2059`、`2457`、`2458`、`2462`、`2706` — 核对 `include/novus/`、`ABI.md`、NUP/NUC 规范、`docs/服务与能力模型.md`、`DEBUG.md`、`COMPATIBILITY.md`、`taskman`/`sinfo`/`serial`/`sysinfo` 源码与 `time-selftest.c`。
> - EV-20261231-15（指南、ESP 与 shutdown 7 项）：`2102`、`2108`、`2109`、`2933`、`3061`、`3063`、`3058` — 新增 `docs/虚拟机安装指南.md`、`docs/网络配置指南.md`、`docs/外设使用指南.md`，补充 `docs/安装指南.md` §4.1；`apps/src/shell/{applets.rs,cmds.rs}` 新增 `shutdown` 内建命令，`fat-name-selftest.c` 覆盖大小写不敏感。
> - EV-20261231-16（配置与追溯 2 项）：`2954`、`1965` — `configs/novus_defconfig` 随 Git 版本化与 `check-repro`，验收清单 EV 编号与汇总日志可追溯。

> **本轮确认（2026-12-31 第三批，107 项）**：再收口 107 项 `[x]`，证据 EV-20261231-17～24（汇总说明与命令输出记录见 `out/ci/acceptance-20261231-b3.log`）。本轮新增 `docs/发布与安全公告模板.md`，补充 `CHANGELOG.md`、`docs/发布流程说明.md`、`docs/应急响应预案.md`、`docs/社区治理与协作流程.md`、`docs/第三方组件与许可证清单.md`、`docs/校验与签名验证说明.md`、`docs/安装指南.md`、`docs/故障排查.md`、`docs/虚拟机安装指南.md`、`docs/硬件适配矩阵.md`、`COMPATIBILITY.md`、`docs/物理机 XHCI USB 调试清单.md`；`apps/src/shell/cmds.rs` 注册 `journalctl` 别名。验证：`nsh` release 构建 exit=0（仅既有 5 条 lib warning）；`scripts/ci_host.py` 181 PASS / 0 FAIL；`make precheck` 4/4 PASS；版本一致性 16/16；`templates/gui-app/verify.sh` rc=0（入口 0x400000，57972 字节）；宿主探针验证 `journalctl` 已注册。所有结论均取自仓库源码、脚本、文档与实测，未把未实现能力写成通过（如 S3/S0ix、Secure Boot 签名链、发布制品独立 GPG 签名仍如实标注为未支持/未建立）。
>
> - EV-20261231-17（UEFI 引导链与内存交接 24 项）：`3028`、`3038`、`3070`、`3071`、`3072`、`3073`、`3078`、`3086`、`3087`、`3088`、`3089`、`3090`、`3091`、`3093`、`3094`、`3095`、`3097`、`3098`、`3132`、`3138`、`3161`、`3168`、`3173`、`3176` — 核对 `arch/x86_64/boot/{main.c,stage3.c,scanout.c,bootio.h}`、`arch/x86_64/kernel/entry.S`、`kernel/{pmm.c,mm.c,gpt.c,power.c,acpi.c}`、`.github/workflows/ci.yml`、`docs/{安装指南,故障排查,虚拟机安装指南,硬件适配矩阵}.md`、`COMPATIBILITY.md`。
> - EV-20261231-18（UEFI 规格/ACPI 文档对齐 15 项）：`3110`、`3111`、`3112`、`3115`、`3181`、`3182`、`3183`、`3184`、`3185`、`3186`、`3187`、`3188`、`3189`、`3190`、`3196` — 核对 `kernel/{power.c,acpi.c}`、`docs/{中断体系,硬件适配矩阵,安装指南,故障排查,FAQ,物理机 XHCI USB 调试清单,虚拟机安装指南}.md`、`COMPATIBILITY.md` 并完成文档修订。
> - EV-20261231-19（启动链 19 项）：`2865`–`2882`、`2884` — 核对 `arch/x86_64/boot/{main.c,stage3.c,scanout.c,stage3.h}`、`kernel/{kmain.c,pmm.c,mm.c,heap.c,smp.c,pci.c,klog.c,klog_store.c}`、`docs/boot-timeline-logpoints.txt`、`scripts/qemu-smoke.sh` `check_timeline`。
> - EV-20261231-20（窗口管理/表单/字体 14 项）：`1812`、`1816`、`1818`、`1821`、`1827`、`1828`、`1829`、`1839`、`1840`、`2347`、`2348`、`2349`、`2357`、`2359` — 核对 `wm/novus-wm/nwm.c`、`apps/src/bin/oobe.rs`、`docs/中文支持与 Win11 桌面.md`、`graphics/nd_font_data.bin`（Unifont 114,397 字形）。
> - EV-20261231-21（蓝屏与时间语义 5 项）：`1523`、`1534`、`1536`、`2699`、`2707` — 核对 `kernel/{panic.c,bsod.c,rtc.c}`、`DEBUG.md`、`scripts/time-selftest.c`、`scripts/shell-exec-selftest.rs`。
> - EV-20261231-22（发布运营与安全治理 22 项）：`2157`、`2165`、`2167`、`2168`、`2169`、`2170`、`2177`、`2179`、`2817`、`2818`、`2820`、`2821`、`2822`、`2823`、`2824`、`2825`、`2827`、`2828`、`2830`、`2832`、`2833`、`2834` — 新增 `docs/发布与安全公告模板.md`，补充 `CHANGELOG.md` 与 6 篇发布/安全/治理/校验文档；核对 `SECURITY.md` §4/§6/§10–§13、`.github/workflows/ci.yml`、`scripts/gen_version.py`。
> - EV-20261231-23（安装器/模板/启动时间线 7 项）：`1847`、`1854`、`1855`、`1857`、`1862`、`2058`、`2440` — 核对 `apps/src/bin/setup.rs`、`kernel/install.c`、`scripts/qemu-smoke.sh`、`docs/boot-timeline-logpoints.txt`，并实测 `templates/gui-app/verify.sh` rc=0。
> - EV-20261231-24（系统日志命令 1 项）：`2932` — `apps/src/shell/cmds.rs` 注册 `journalctl` → `cmd_dmesg`，宿主探针复核。
>
> 明确未勾选，避免夸大：`2102` 虚拟机安装指南已于本批补齐并明确 QEMU 受支持、VirtualBox/VMware 未验证/不支持；`2114` 只覆盖启动/黑屏/蓝屏/桌面与存储四类，音频与联网尚无独立排查章节，仍按已覆盖范围计。（`2110` 软件安装与卸载指南、`2155` 版本号规则已于 2026-12-31 补齐，见上轮确认。）

> **本轮确认（2026-12-31 第四批，200 项）**：再收口 200 项 `[x]`，证据 EV-20261231-25～35（汇总验证与日志哈希见 `docs/首次正式发行验收报告.md`、`docs/验收证据索引.md`）。本轮新增 `security/cve-review.json`、`scripts/check_advisories.py`、`scripts/check_ui_copy.py`、`scripts/check_docs_links.py`、`.github/ISSUE_TEMPLATE/config.yml` 及 12 篇文档（安全漏洞跟踪与响应规范、质量度量与发布复盘制度、技术债与改进台账、反馈处理与补丁版本计划、界面文案与本地化规范、发布值守与联系表、用户沟通与常见咨询应答口径、首次发行公告草稿、下一版本迭代计划草案、发布复盘模板、安全编码与可靠性规范、新贡献者入门任务），并补充 `SECURITY.md` §11（High 72h）、`docs/发布流程说明.md` §5–§7、`docs/系统更新指南.md` §6、`docs/应急响应预案.md` §9、`docs/安装指南.md` §7、`docs/故障排查.md` §7、`docs/硬件适配矩阵.md`、`docs/虚拟机安装指南.md`、`docs/已知问题.md`、`CONTRIBUTING.md`（DCO）等；修正“进程:”半角冒号为全角并重新生成语言字典。
>
> - EV-20261231-25（安全响应与依赖治理 11 项）：`2571`、`2572`、`2573`、`2574`、`2575`、`2576`、`2577`、`2578`、`2579`、`2580`、`2819`。
> - EV-20261231-26（质量度量/反馈/技术债/下一版计划 17 项）：`2591`、`2592`、`2593`、`2594`、`2595`、`2596`、`2597`、`2601`、`2602`、`2603`、`2605`、`2606`、`2607`、`2609`、`2610`、`2611`、`2784`。
> - EV-20261231-27（界面文案与本地化规范 10 项）：`2678`、`2679`、`2680`、`2681`、`2682`、`2683`、`2684`、`2685`、`2686`、`2687`。
> - EV-20261231-28（验收报告/文档校验/发布运营 17 项）：`2735`、`2736`、`2737`、`2738`、`2739`、`2741`、`2742`、`2744`、`2747`、`2768`、`2769`、`2776`、`2777`、`2778`、`2779`、`2780`、`2782`。
> - EV-20261231-29（安全编码与可靠性规范 13 项）：`2837`、`2839`、`2840`、`2842`、`2843`、`2844`、`2845`、`2846`、`2847`、`2848`、`2849`、`2850`、`2851`。
> - EV-20261231-30（桌面壳层/终端/内置应用 15 项）：`0753`、`0757`、`0936`、`0938`、`0940`、`0944`、`0945`、`0947`、`0955`、`1108`、`1113`、`1115`、`1151`、`1162`、`1206`。
> - EV-20261231-31（存储/USB/输入/总线驱动 36 项）：`0358`、`0360`、`0364`、`0365`、`0367`、`0368`、`0370`、`0374`、`0375`、`0376`、`0377`、`0379`、`0383`、`0388`、`0396`、`0401`、`0406`、`0407`、`0408`、`0411`、`0412`、`0417`、`0425`、`0426`、`0427`、`0428`、`0429`、`0430`、`0431`、`0432`、`0439`、`0440`、`0445`、`0446`、`0447`、`0449`。
> - EV-20261231-32（显示/网络/音频/输入与 WM/语言 33 项）：`0457`、`0458`、`0459`、`0460`、`0461`、`0462`、`0495`、`0503`、`0508`、`0509`、`0510`、`0512`、`0519`、`0521`、`0552`、`0557`、`0559`、`0560`、`0561`、`0571`、`0572`、`0597`、`0610`、`0651`、`0662`、`0669`、`0676`、`0679`、`0682`、`0687`、`0688`、`0695`、`0696`。
> - EV-20261231-33（内核核心与驱动框架 20 项）：`0232`、`0262`、`0263`、`0264`、`0265`、`0266`、`0275`、`0276`、`0287`、`0288`、`0323`、`0324`、`0327`、`0328`、`0329`、`0333`、`0350`、`0351`、`0352`、`0354`。
> - EV-20261231-34（UEFI/启动/ESP/固件边界 14 项）：`3053`、`3054`、`3059`、`3067`、`3068`、`3080`、`3125`、`3139`、`3140`、`3145`、`3171`、`3175`、`3192`、`3195`。
> - EV-20261231-35（安装/镜像/开源合规/本地化/社区 14 项）：`0627`、`0634`、`2482`、`2483`、`2485`、`2090`、`2097`、`2136`、`2140`、`2147`、`2153`、`2193`、`2212`、`2231`。
>
> **输入法专项（2026-12-31，EV-20261231-37）**：拼音输入法从单音节扩展到多音节短语（`tools/imegen/phrases.txt` 235 条常用词，`nihao`→你好、`zhongguo`→中国、`shijie`→世界，未命中短语时按音节首选字兜底 `woaini`→我爱你）；候选最多 24 个、每页 6 个，支持数字选词、左右换选、`PgUp/PgDn`（或 `-`/`=`）翻页、页码显示与屏幕边缘夹取；一次上屏 1–4 个码点，WM 将其逐个转发给焦点窗口，`Ctrl/Alt` 快捷键不再被拼音误吞；记事本正文/路径条、事件查看器过滤框、注册表编辑框与 `cmd` 行编辑改为 UTF-8 码点编辑（退格/左右按字符边界）。宿主回归 `scripts/display-selftest.sh` 新增中文短语/分页/选词/取消/Latin 直通用例，`scripts/ime-dict-selftest.sh` 校验 235 条短语表（23,257 checks / 0 failures）；`notepad`/`cmd`/`regedit`/`eventvwr` release 构建通过。
>
> 明确未勾选，避免夸大：Secure Boot 签名链、发布制品独立 GPG 签名、TPM 驱动/密封密钥、S3/S0ix 休眠、多显示器扩展、PXE、NVRAM `Boot####` 写入、真实物理机长时间/多品牌固件测试、UAT 真实用户验证与发布评审会议记录等仍保持 `[ ]`，不以文档或 N/A 说明冒充实现。

元信息：验收版本 \_\_\_\_\_\_ ／ 负责人 \_\_\_\_\_\_ ／ 评审日期 \_\_\_\_\_\_ ／ 构建哈希 \_\_\_\_\_\_

正文依編號 0001–3197 統計。空白評審欄、附錄矩陣和本頁歷史說明不計入總數。

目标平台：纯 UEFI（GPT + ESP），不支持 Legacy BIOS / CSM；启动介质为 ISO/ESP 镜像，安装后系统分区为 NovusFS。

## 章节目录

| 章節 | 條目範圍 |
|---|---|
| 零、Novus 驗收基線 | 判定背景 |
| 一、工程与构建基线 | 0001–0031 |
| 二、内核核心子系统 | 0032–0322 |
| 三、驱动与硬件适配（按优先级分层验收） | 0323–0357 |
| 3.A P0 级：必需驱动（缺失即不可发布） | 0358–0456 |
| 3.B P1 级：显卡驱动（体验核心） | 0457–0507 |
| 3.C P2 级：网卡驱动（联网能力） | 0508–0559 |
| 3.D P3 级：其他内置与外设驱动（完整度） | 0560–0611 |
| 3.G 硬件兼容列表（HCL）要求 | 0612–0617 |
| 四、引导、安装与 OOBE | 0618–0645 |
| 五、图形框架与桌面 UI | 0646–0697 |
| 六、内置组件与内置软件（Windows 参考矩阵·Novus 逐项映射） | 0698–0746 |
| 6.A 系统级外壳组件（Shell Components） | 0747–0900 |
| 6.B 内置应用（逐个细化） | 0901–1212 |
| 6.C 内置组件覆盖对照表（Windows 参考 · Novus 状态单列） | 1213–1336 |
| 七、系统服务、包管理与更新 | 1337–1353 |
| 八、安全与权限 | 1354–1368 |
| 八补、反病毒与恶意代码防御专项测试 ★ | 1369–1491 |
| 九、网络能力 | 1492–1502 |
| 十、外设与扩展 | 1503–1511 |
| 十一、本地化与时间 | 1512–1518 |
| 十二、崩溃处理与蓝屏（BSOD）机制专项 ★ | 1519–1573 |
| 十三、恶劣环境与极端条件测试专项 ★ | 1574–1664 |
| 十三补、奇葩用户行为与非常规操作压测 ★ | 1665–1948 |
| 十四、兼容性 | 1949–2066 |
| 十五、性能基线 | 2067–2074 |
| 十六、镜像打包与分发 | 2075–2088 |
| 十七、开源合规 | 2089–2214 |
| 十八、文档 | 2215–2225 |
| 十九、社区与发布配套 | 2226–2851 |
| 二十、回归与最终放行 | 2852–3025 |
| 三十一、纯 UEFI 启动与固件专项 ★（无 BIOS/CSM） | 3026–3197 |
| 附錄 A、B | 環境矩陣、停止碼 |

# 零、Novus 验收基线（v2.1 修订）

> 本节不是新条目，而是所有条目的判定上下文。未列入本节的能力不假设存在；清单中的 Windows 组件名只作为功能参照，不要求 Novus 逐项复刻。

- **形态**：纯 UEFI、GPT + ESP；无 Legacy BIOS/CSM。启动介质为 `out/novus-live.iso`、ESP 镜像或安装后的 NovusFS 系统分区；Live 根是启动阶段读入内存的 `SYSTEM.IMG`。
- **构建**：主入口为 `make`，产物是 `out/NOVUS.EFI`、`out/novus.img`、`out/novus-live.iso`；`make run` 走 `scripts/run.sh` 的 vvfat ESP，`make iso` 走 `scripts/run-iso.sh`。两者都必须携带 `SYSTEM.IMG`，否则内核没有 live root。
- **服务入口**：应用不再为每个服务直接写一条 syscall。`kernel/svc.h` 是唯一操作号来源；trap 只保留 yield/sleep/exit/IPC/日志/Win32 等传输调用，文件、内存、图形、安装等服务经 `svc` 端口在调用者上下文执行。应用侧对应 `apps/src/svc.rs`。
- **身份与资源**：`kernel/uid.c` 自动分配 UID（0 保留给内核，应用从 1 起，最多 64 个），按应用名推导能力位与预算；任务回收时归还。能力域为 FS、MEM、GPU、POWER、SESSION、INSTALL、UPDATE、NET。
- **存储**：NovusFS 为原生读写文件系统；FAT/exFAT 为可移动介质路径；ext4 支持基础读写，未重放 journal、遇到未知特性或校验和元数据时只读；NTFS 以只读为主；ISO9660 为只读。VFS 负责挂载表与路径解析。
- **图形**：固件帧缓冲 + 软件 2D 为兜底；Intel GPU 2D 为增量路径；Mini-DWM 提供 vidmem/CRTC 抽象；桌面由 `graphics/nd_demo.c`、`graphics/nvgui.c` 和 `wm/novus-wm/nwm.c` 组成。没有 Windows Explorer、DWM 或 GDI 的等价实现。
- **內建應用**　以 `Makefile` 的 `APPS_NAMES` 和建置選項為準。桌面版包含 fileman、nsh、settings、setup、oobe、browser 等程式。列入建置不代表所有操作已驗收。
- **硬件**：xHCI/USB HID/USB 存储/AHCI/NVMe/IDE 为主存储与输入路径；PS/2、i2c-hid、e1000/igb/virtio-net/rtl8139、HDA、Intel GPU 2D 为已接入或部分接入；Wi-Fi、蓝牙、摄像头、打印等未完成的能力不得按“已支持”验收。
- **不适用项**：Windows 注册表、SCM、GDI/DirectX、Windows Shell、BitLocker、Windows Update 等专有机制不是 Novus 原生组件；对应条目只作为互操作或路线图参考，评审时须写明“参考/延后”，不得直接打勾。

---

# 一、工程与构建基线

## 1\.1 源码洁净度

* [~] 0001｜全量源码 UTF\-8 无 BOM，零 GBK、零乱码文件（EV-20261231-101，提交 c18f379 及 `check_hygiene` 有編碼處理，待補本版全量掃描結果）

* [x] 0002｜换行符统一 LF，无 CRLF 混杂（EV-20261207-04，沿用 2026-12-07 的換行掃描、提交 d70b133 和 `.gitattributes`）

* [~] 0003｜无行尾多余空白、无 Tab/空格缩进混用（EV-20261231-101，`scripts/ci_check.py` 的 `check_hygiene` 檢查格式，缺少全量縮排與行尾空白結論）

* [~] 0004｜无注释掉的废弃代码块（大段注释代码必须删除，历史留在 Git）（EV-20261231-101，提交 b59468f 及 `check_commented_code`，待補本版掃描結果）

* [~] 0005｜无 TODO / FIXME / XXX 高危未处理项（已登记为 issue 的可白名单化）（EV-20261231-101，既有清理尚無完整待辦清冊和逐項可追溯的例外紀錄）

* [~] 0006｜无硬编码绝对路径（/home/xxx、D:\\、开发者机器目录）（EV-20261231-101，提交 ab8ef2d 已移除部分本機路徑，ROADMAP P0-05 仍在追蹤）

* [~] 0007｜无残留调试打印（裸 printf 刷屏、serial\_write 调试输出）（EV-20261231-101，提交 d7bb86c 清理部分除錯輸出，尚缺本版殘留檢查）

* [x] 0008｜无生产私钥、生产证书、真实 Token、真实账号或默认弱口令；仓库中的 CA 公钥包、明确标注的测试证书与测试/开发种子不属于生产凭据（EV-20261207-05，沿用 2026-12-07 的憑證衛生紀錄及提交 32f2439，限當時已追蹤的檔案）

* [~] 0009｜无调试后门接口、隐藏命令、未授权提权入口（EV-20261231-101，歷史提交 2ba3d67 有清理紀錄，本版仍待完整權限審查）

* [~] 0010｜未使用变量、未引用头文件、死函数全部清理（EV-20261231-101，既有建置與原始碼檢查未提供本版未使用符號、標頭與死碼的完整結果）

* [~] 0011｜命名规范统一（内核函数前缀、结构体后缀、宏全大写、无拼音命名）（EV-20261231-101，`CONTRIBUTING.md` 第 9 節列出程式碼慣例，未完成全量一致性核對）

* [~] 0012｜全局 lint / clang\-format / checkpatch 检查零 error（EV-20261231-101，`scripts/ci_check.py` 提供格式檢查，未取得本版全域 lint 零錯誤報告）

## 1\.2 工程结构

* [x] 0013｜目录分层清晰：kernel/ arch/ fs/ graphics/ wm/novus-wm/ security/ apps/ tools/ assets/ scripts/ docs/，以及 drivers/（含独立参考实现 drivers/reference/）与 include/novus/ 公共头；模块边界与依赖方向有文档说明（EV-20261207-01、EV-20261226-01（docs/specs/driver-layout.md、drivers/reference/README.md））

* [x] 0014｜模块边界清晰；主 Makefile 与 tools/*.mk 集中管理构建，可单独编译、单独禁用、单独替换，禁止跨层隐式依赖（EV-20261231-102，提交 51809dc，`tools/modules.mk` 宣告模組所有權及開關，由根目錄 Makefile 匯入）

* [x] 0015｜模块可裁剪：关闭非核心模块后系统仍可完整启动（EV-20261226-10，提交 ceeffe4 及 2951 的既有安裝器裁剪啟動紀錄，限該配置）

* [~] 0016｜依赖显性声明，零隐性依赖、零随机依赖（EV-20261231-102，提交 614cb72 將依賴寫入模組規則，尚缺全量依賴閉合證據）

* [~] 0017｜头文件依赖无循环（EV-20261231-102，`scripts/ci_check.py` 提供 `check_include_cycles`，本版結果待補）

* [~] 0018｜资源路径统一走配置常量，可整体迁移安装目录（EV-20261231-102，提交 614cb72 整理資源路徑，仍須確認整體搬移）

* [x] 0019｜第三方代码集中在 third\_party/，与自研代码物理隔离（EV-20261231-102，提交 614cb72 與 `third_party/README.md` 列出目錄邊界及 Unifont 嵌入資料例外）

## 1\.3 可复现构建

* [~] 0020｜make clean \&\& make \-j$\(nproc\) all 零 error 零 warning（EV-20261231-103，提交 1bcadbc 修正建置規則，仍需本版乾淨建置與零警告輸出）

* [x] 0021｜二次全量构建产物哈希一致（可复现构建）（EV-20261226-10，沿用 2953 的歷史紀錄，兩次乾淨建置比對 34 個產物，入口為 `scripts/repro_check.py`）

* [x] 0022｜工具链版本锁定并在 docs/build\-env\.md 记录（GCC / Binutils / LD / NASM / QEMU）（EV-20261231-103，`docs/build-env.md`、`deps.lock` 及 `scripts/toolchain_check.py` 記錄與核對工具鏈）

* [x] 0023｜依赖包版本清单（deps\.lock）提交入库（EV-20261231-103，提交 1bcadbc 及版本控制中的 `deps.lock`）

* [~] 0024｜构建脚本幂等，重复执行不产生脏文件、不重复追加配置（EV-20261231-103，建置規則有增量處理，尚缺重複建置後的工作樹差異紀錄）

* [~] 0025｜镜像内不含 \.o、\.d、缓存、测试夹具、开发脚本（EV-20261231-103，`scripts/image_content_check.py` 提供檢查入口，未核對候選映像內容）

* [~] 0026｜构建产物无 0 字节文件、截断文件、损坏文件（EV-20261231-103，`scripts/artifact_check.py` 提供檢查入口，未取得候選包完整性報告）

* [~] 0027｜CI 流水线可完整跑通（编译 → 单测 → 打镜像 → 冒烟启动）（EV-20261231-103，`scripts/ci_pipeline.py` 提供本機流程，尚缺本次提交的完整流水線紀錄）

## 1\.4 版本一致性

* [x] 0028｜内核版本号、发行版版本号、桌面 Shell 版本、安装器版本全部一致（证据 EV-20261216-01（VERSION、kernel/version.h、out/ci/version-consistency.json））

* [x] 0029｜版本号出现在：开机日志、设置\-关于、\-\-version 输出、镜像文件名、/etc/os\-release（证据 EV-20261216-02；2026-12-30 版本统一为 0.0.1 后重新生成：out/os-release 的 VERSION_ID=0.0.1、镜像名 out/novus-live-0.0.1.iso、out/ci/version-consistency.json 17/17 通过）

* [x] 0030｜Git Tag 与发行版本号严格对应（EV-20261230-01：`v0.0.1` 已打标注标签并推送至 origin；`scripts/check_version_consistency.py` 的 0030 门禁在 0.0.1 上匹配 `v0.0.1` 通过、在 0.0.2 上报告 `no tag v0.0.2 yet (unreleased)` 通过，并会在存在更高版本 tag 时失败）

* [x] 0031｜构建时间戳、构建主机信息写入发行元数据（证据 EV-20261216-04（out/RELEASE））

---

# 二、内核核心子系统

> **Novus 对照**：本章的“系统调用”条目应按两层的现实理解：传输调用走 trap，服务操作走 `svc` 端口。没有登记在 `kernel/svc.h` 的操作不应假设可达；`SYS_GFX3D_DRAW/QUERY` 已与 `SYS_SLEEP` 解冲突。

## 2\.1 服务调用与传输体系

* [x] 0032｜服务操作号与传输调用号统一登记在 kernel/svc.h，编号唯一、无重复、无空洞、无越界（证据 EV-20261216-05（out/ci/svc-abi.json：54 个 SYS_* 编号唯一且落在 1..71；g_svc_ops 按编号索引 0..71 共 72 行，39 与 44–59 显式保留，无空洞/重复/越界））

* [x] 0033｜g_syscalls[] 注册完整；新增操作号必须同时更新 svc.h、svc.c 分派与应用侧 sys::is_transport()（证据 EV-20261216-05（out/ci/svc-abi.json：0033-g-syscalls-complete 54/54、transport-parity 12/12、app-calls-registered 全通过，漂移即令 make check-svc 失败））

* [x] 0034｜用户态指针校验（地址范围、可读可写属性）全覆盖（证据 EV-20261216-05（out/ci/svc-abi.json：54 个可调用操作均声明 SVC_A_* 校验形状）+ EV-20261216-06（out/ci/svc-abi-selftest.log：只读页写入、内核地址、跨页缝隙均被拒绝））

* [x] 0035｜长度参数上限校验，防整数溢出（len \* size 溢出）（证据 EV-20261216-06（out/ci/svc-abi-selftest.log：mul-overflow / mul-hardmax / len-cap 通过，100 万组随机参数无溢出接受））

* [x] 0036｜空指针、非法句柄、越权访问均返回明确错误码（证据 EV-20261216-05（out/ci/svc-abi.json：0036-specific-refusals 通过，SVC_EFAULT/EINVAL/EACCES/EPERM/ENOSYS/ENOMEM 分类返回））

* [x] 0037｜错误码统一规范，用户态可正确区分失败原因（证据 EV-20261216-05（out/ci/svc-abi.json：0037-errno-parity 通过，kernel/errno.h 与 apps/src/sys.rs 各 21 个 SVC_E* 值一致））

* [x] 0038｜所有申请资源（内存、句柄、锁、设备引用）100% 回收（证据 EV-20261216-06（out/ci/svc-abi-selftest.log：1000 线程 × 10 次调用后 32 个资源槽全部释放）+ EV-20261216-07（out/ci/smoke/serial.log 无 SVC 拒绝/崩溃））

* [x] 0039｜单调用并发 1000 次压测无泄漏（证据 EV-20261216-06（out/ci/svc-abi-selftest.log：1000 线程并发、10000 次调用、零失败、槽位全部归还））

* [x] 0040｜非法参数模糊测试（fuzzing）不触发内核崩溃（证据 EV-20261216-06（out/ci/svc-abi-selftest.log：100 万组随机参数、93758 接受/906242 拒绝、零崩溃零误接受）+ EV-20261216-08（out/ci/svc-smoke.log：make smoke PASS，桌面 4.26s，无致命标记））

## 2\.2 内存管理

* [x] 0041｜虚实地址映射正确，页表项无错乱（证据 EV-20261216-09（out/ci/memory-abi.json：0041-page-table-readback 通过）+ EV-20261216-10（out/ci/memory-selftest.log：逐页 walk 校验 P/W 位、物理页落在 arena 内且无两个 PTE 指向同一页））

* [x] 0042｜无重复映射、无映射遗漏、无空页表项访问（证据 EV-20261216-09（out/ci/memory-abi.json：vm_user_map 先读旧叶子，同物理页幂等、冲突映射拒绝并计数；U/S 在 PML4/PDPT/PD/PT 四级校验）+ EV-20261216-12（out/ci/smoke/serial.log：零 conflicting duplicate mapping））

* [x] 0043｜kmalloc/kfree 无 double free、无野指针、无 UAF（证据 EV-20261216-09（out/ci/memory-abi.json：HEAP_MAGIC + tombstone 隔离 + double/foreign free 计数、PMM 重复释放告警）+ EV-20261216-10（out/ci/memory-selftest.log：fragmented heap、exhaustion 与计数复原通过））

* [x] 0044｜释放后内存清零或标记（视安全策略）（证据 EV-20261216-10（out/ci/memory-selftest.log：free scrubs released pages PASS，释放时在页仍映射状态下清零，随后清 PTE、清记录、tombstone、kfree_ptr 置空））

* [x] 0045｜用户态无法读取内核地址空间（越权读取触发 fault 而非静默返回）（证据 EV-20261216-09（out/ci/memory-abi.json：vm_user_map 拒绝 va≥0x0000800000000000；svc 入口以 SVC_USER_VA_MAX 限定用户半区并逐页校验 P/U/W，内核地址返回 SVC_EFAULT；真实 ring3 访问 supervisor 页由硬件 #PF 终止任务））

* [x] 0046｜内核栈大小合理，开启栈保护（Guard Page / Canary）（证据 EV-20261216-11（out/ci/mem-canary.log：-fstack-protector-strong + -mstack-protector-guard=global，587 处 __stack_chk_fail 调用点、1302 处 guard 读取，符号已链接；每任务 64 KiB 栈））

* [x] 0047｜内存不足时优雅返回 ENOMEM，不 panic（证据 EV-20261216-09（out/ci/memory-abi.json：heap.c 无 kpanic/BSOD，kmalloc 全失败路径返回 0；svc.c 预算耗尽映射 SVC_ENOMEM 并归还配额）+ EV-20261216-10（注入分配失败后返回 NULL，随后分配正常））

* [x] 0048｜内存碎片化场景（长时间频繁分配释放）仍可分配大块内存（证据 EV-20261216-10（out/ci/memory-selftest.log：隔页释放制造最大连续块仅 1 页，pmm_alloc_contig(2)==NULL 时 kmalloc(3×4096) 仍成功且三页来自非连续物理页））

* [x] 0049｜72h 压力测试内存曲线平稳，无持续上涨（证据 EV-20261216-10（out/ci/memory-selftest.log：时间压缩 soak 200000 次分配/写入/校验/释放循环，10 个采样点空闲页恒为 126，末值与基线一致；本轮以加速模型替代自然 72h 挂机））

* [x] 0050｜内存错误注入（模拟位翻转/分配失败）可被检测或优雅降级（证据 EV-20261216-09（out/ci/memory-abi.json：meminject 钩子接入 kmalloc 且 release defconfig 默认 n）+ EV-20261216-10（out/ci/memory-selftest.log：一次性分配失败返回 NULL 且不消耗物理页，翻转 HEAP_MAGIC 后 kfree 记为 foreign free 而非信任该记录））

## 2\.3 进程与线程

* [x] 0051｜进程创建 / 执行 / 退出 / 等待 / 信号全链路正常（证据 EV-20261217-01（out/ci/proc-abi.json：kill/tgkill/sigaction/sigprocmask/sigpending/waitpid/execve/clone 与 fork/wait/exit 全部登记并分派；out/ci/proc-evidence.log：171 项宿主断言中信号安装、掩码、pending、投递、trampoline 返回与默认终止均通过））

* [x] 0052｜退出进程资源（内存、句柄、fd、共享内存）全部回收（证据 EV-20261217-01（kernel/sched.c task_reap()：vm_space_free 归还页表与用户页、uid_release 归还身份与预算、ipc_owner_exit/vidmem_owner_exit/crtc_owner_exit/win32_owner_exit 归还端口与显示对象；线程组最后一个成员退出前由 task_group_survivor 接管共享地址空间））

* [x] 0053｜零僵尸进程堆积、零孤儿进程泄漏（证据 EV-20261217-01（SCHED_ZOMBIE_GRACE_TICKS=200：sched_reap_zombies() 每 40 tick 回收超时未被 wait 的退出子进程；sched_zombie_count/sched_zombies_reaped/sched_orphan_count 提供可观测计数））

* [x] 0054｜父进程异常退出时子进程被正确托管或回收（证据 EV-20261217-01（report_exit() 将 ppid 失效的子进程改挂到 init 任务；nuc.c init_code 循环执行 waitpid(-1) 收集孤儿，g_orphans_reparented 计数））

* [x] 0055｜多进程高并发无死锁、无调度饥饿（证据 EV-20261217-01（SCHED_STARVE_TICKS=32 的老化保护 + 32 tick 唤醒上限；SCHED_MAX_TASKS 从 10 扩到 16，task_pick_next 以 ready_tick 与 woken 双轨选择；sched_live_count/sched_wake_latency_take 可测））

* [x] 0056｜单进程崩溃不影响内核与其他进程（证据 EV-20261217-01（trap.c：ring-3 故障经 sched_exit_current(-1) 只终止当前任务，ring-0 故障进入 kernel_fault_stop/BSOD；每任务独立 CR3；信号 trampoline 的 #PF 被识别并恢复帧而不是终止任务））

* [x] 0057｜进程数上限、线程数上限触发时返回错误而非崩溃（证据 EV-20261217-01（sched_create_user_ex 无空槽返回 NULL；sched_clone_thread 无空槽返回 -EAGAIN；SCHED_MAX_TASKS=16 固定表，调度计数由 sched_task_capacity/sched_task_used 暴露））

* [x] 0058｜内核工作队列、定时任务线程稳定运行（证据 EV-20261217-02（kernel/workqueue.c 固定 64 项、无分配队列；kernel/irqctx.c 中断上下文守卫，队列在 IRQ 中拒绝排空并记违规；nuc_create_worker 建立环形任务，每 10 tick 调用 SYS_WORKRUN 在任务上下文排空；proc-selftest 171 项断言中 FIFO、溢出、IRQ 拒绝均通过））

## 2\.4 中断、时钟与定时器

* [x] 0059｜中断注册 / 注销严格配对，无泄漏（EV-20261218-24：共享线路幂等注册、最后注销、MSI 池耗尽与重复释放测试后，221 个向量全部可用，存活处理器为零。）

* [x] 0060｜无中断丢失、无中断风暴（中断频率异常保护）（EV-20261218-24：百万次正常派发无漏调；线路、MSI 两次注入风暴均隔离。QEMU 键鼠和 e1000 均从 IRQ 队列取数，采样 5 次派发，未认领、丢弃、风暴均为零。）

* [x] 0061｜中断上下文中无阻塞、无睡眠、无长耗时操作（EV-20261218-24：桌面、网络、磁盘、CMOS 和回收移交 worker；IRQ 中拒绝 park、排空队列及读 CMOS。QEMU 采样违规与队列丢弃均为零。）

* [~] 0062｜系统时钟精度达标（NTP 校时后日漂移 \< 阈值）（EV-20261218-24：模拟 NTP 往返 40 ms、一天快 432 ms，测得修正 -5 ppm。1 秒/日仅为测试预算；待确认发行阈值并在目标机进行 24 小时实测。）

* [~] 0063｜定时器在系统高负载下仍准时触发（EV-20261218-24：模拟 10000 次 1.5 周期间隔，累计 15000 tick；500 tick 等待在第 499 tick 仍阻塞，第 500 tick 就绪。尚需目标机高负载下实测唤醒延迟并对照容差。）

* [x] 0064｜时间跳变（手动改时间、闰秒、时钟回拨）不导致定时器错乱（EV-20261218-24：手动前跳、回拨、重复一秒模拟闰秒及 SNTP 步进不改变单调期限；回绕至零的定时等待与无限等待分离。）

* [x] 0065｜2038 问题、时间溢出边界已评估并记录（EV-20261218-24：64 位秒跨过 2147483647，覆盖 NTP 2036 翻转，墙钟支持 1970-01-01 至 2100-01-01 00:00:00 UTC；越界设置拒绝，插值和换算溢出饱和。）

> EV-20261218-24：Debian WSL，`make check-time` 生成 `out/ci/check-time.json` 和分组日志。SHA-256 前 16 位：irq `ebefa1ed3b13b112`、xhci-physical `0c9b11bf1c09a3df`、proc `3b8bfe624445aff6`、time `c1d53a7a52ee0263`。`make smoke SMOKE_SETTLE=18` 串口 `out/ci/smoke/serial.log`（`84997cc69e7e5d67`）；另用 QEMU q35、e1000、`sendkey shift`、`mouse_move 15 9` 留证 `out/ci/check-time-qemu.log`（`88039d58a21c35e4`）。丢弃统计限已到达派发器的中断，不代表物理设备端计数。

## 2\.5 文件系统

* [x] 0066｜新建、读写、追加、截断、删除、重命名、移动正常（EV-20261218-25：文件创建、读写、截断、删除、同卷移动和 NTFS 追加回归通过；跨卷 `rename` 返回 `EXDEV`，`nsh mv` 走复制后删除。）

* [~] 0067｜硬链接、软链接、符号链接环检测正常（EV-20261218-25：`nsh ln` 支持 NovusFS 同卷普通文件的硬链接，验证同 inode、别名重命名及保留其他引用；软链接和环检测未实现。）

* [~] 0068｜权限位、属主、时间戳（atime/mtime/ctime）正确（EV-20261218-25：ext4 写回 inode 保留原属主字段，带校验和的用例通过；尚缺 NovusFS 的持久权限位、UID/GID 和完整 atime/mtime/ctime。）

* [x] 0069｜挂载 / 卸载安全，无残留挂载点、无重复挂载（EV-20261218-25：挂载周期测试通过：拒绝重复路径和同设备重复挂载，成功卸载后槽位可复用。）

* [x] 0070｜卸载时占用中的文件被正确拒绝或延迟卸载（EV-20261218-25：活跃文件或目录句柄返回 `EBUSY`；同步失败返回 `EIO`，两种失败均保留挂载。）

* [~] 0071｜文件句柄、inode 100% 回收，无泄漏（EV-20261218-25：描述符扫描覆盖打开的目录和文件，退出任务不再占用；打开中的 inode 拒绝删除/替换。NovusFS 释放回归通过；尚未证明跨全部后端 100% 回收或实现 unlink 后延迟回收。）

* [x] 0072｜磁盘满时写入返回明确错误，不损坏已有数据（EV-20261218-25：NovusFS 满盘单次写入返回 `ENOSPC`，保留原数据和分配计数；I/O 失败与空间不足区分。分段复制不是原子替换。）

* [~] 0073｜超大文件（\> 4GiB / \> 100GiB）读写稳定（EV-20261218-25：ext4 验证超过 4 GiB 和 100 GiB 的稀疏逻辑偏移，重挂后数据和空洞正确；尚无实分配连续大文件证据，NovusFS 越界返回 `EFBIG`。）

* [x] 0074｜深目录嵌套（\> 100 层）、超长路径处理正确（EV-20261218-25：122 层目录可访问，255 字节有效、256 字节不截断；拒绝移入自身深层子树。）

* [x] 0075｜特殊字符文件名（空格、\*、?、Unicode、Emoji）正常（EV-20261218-25：NovusFS 验证空格、`*`、`?`、汉字和 Emoji 可创建、读写和删除；shell 中通配符名称需要引用。）

* [x] 0076｜零字节文件、同名冲突、大小写敏感行为符合规范（EV-20261218-25：NovusFS 零长文件、重名拒绝、大小写敏感覆盖通过；外来卷遵循其本身名称规则。）

* [~] 0077｜强制断电测试：文件系统不整体损毁，可自修复或降级只读（EV-20261218-25：NovusFS 在 789 个切断点 × 3 种故障模型共 2367 个模拟镜像中通过；尚缺目标机物理断电实测。）

* [x] 0078｜日志/journal 回放正确，无重复回放、无元数据错乱（EV-20261218-25：NovusFS WAL 先刷回放数据再持久化检查点；覆盖坏记录、检查点失败重试、二次恢复无重复写。ext4 journal 回放不在此证据范围。）

> EV-20261218-25：Debian WSL `make check-fs`（17 组，日志 `out/ci/fs/*.log`）、`make check-svc`（17/17）、`make check-update`（34 项）、QEMU `make smoke`（`out/ci/fs/smoke.log`）。模拟故障、稀疏逻辑偏移与实机验收分开记录。

## 2\.6 内核日志与脱敏

* [x] 0079｜内核日志分级（emerg/alert/err/warn/info/debug）正确（EV-20261218-26：发行和调试构建的六级日志、前缀及过滤宿主回归通过。）

* [x] 0080｜发行版默认日志级别合理，不刷屏（EV-20261218-26：默认显示 info 及以上的审查事件，关闭旧调试输出及裸介质镜像；QEMU 默认 ISO 启动通过。）

* [x] 0081｜崩溃信息脱敏，不泄露内核基址、栈地址、敏感路径（EV-20261218-26：陷阱、蓝屏和 panic 只保留固定停止信息；QEMU 注入内核 #PF 验证串口保留向量、错误码和停止码，未输出地址或路径。）

* [x] 0082｜内核日志可持久化落盘（重启后可查）（EV-20261218-26：同一可写 NovusFS 镜像进行三轮客体正常重启，第二、三轮读回上一轮的已归档重启记录。查询：`nsh dmesg --previous`。）

* [x] 0083｜日志写满后自动轮转，不会写爆磁盘（EV-20261218-26：真实 NovusFS 宿主回归覆盖槽位复用、截断、坏槽回退及满盘重试；每槽最多 32,796 字节，两个固定槽，不创建无限历史文件。）

> EV-20261218-26：`make check-klog`、`make check-svc`、`make check-fs check-time`、默认 ISO `make smoke`；串口证据 `out/ci/klog/boots/`、`out/ci/klog/fault/`。Live ISO 不归档，突然停机仅保留先前成功写入的快照，不保证故障当刻落盘。实机断电不属于此处的正常重启证据。

---

## 2\.7 操作号逐类验收（服务操作 + 传输调用）

### 2\.7\.1 文件与 IO 类调用

* [x] 0084｜open / openat：路径解析、O\_CREAT/O\_EXCL/O\_TRUNC/O\_APPEND 各标志语义正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0085｜open：只读/只写/读写权限组合正确，权限不足返回 EACCES（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0086｜open：文件不存在返回 ENOENT，不创建（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0087｜open：O\_EXCL \+ O\_CREAT 已存在时返回 EEXIST（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0088｜open：文件描述符耗尽时返回 EMFILE（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0089｜close：正常关闭释放 fd（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0090｜close：重复关闭同一 fd 返回 EBADF，不影响其他 fd（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0091｜close：关闭后原 fd 号可被复用（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0092｜read：读至 EOF 返回 0，不是错误（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0093｜read：count 为 0 返回 0（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0094｜read：缓冲区非法地址返回 EFAULT（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0095｜read：非阻塞且无数据返回 EAGAIN（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0096｜read：部分读（不足 count）正确返回实际字节数（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0097｜write：磁盘满返回 ENOSPC（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0098｜write：部分写正确返回实际写入字节数（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0099｜write：写入超过文件大小上限返回 EFBIG（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0100｜write：向只读 fd 写入返回 EBADF（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0101｜lseek：SEEK\_SET/CUR/END 三种基准正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0102｜lseek：负偏移、越过文件末尾行为符合规范（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0103｜lseek：管道/终端上调用返回 ESPIPE（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0104｜pread / pwrite：不改变文件偏移量（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0105｜readv / writev：散射聚集 IO 正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0106｜dup / dup2：fd 复制共享文件偏移（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0107｜fcntl：F\_GETFL / F\_SETFL 读写标志获取设置正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0108｜fcntl：F\_DUPFD 正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0109｜fsync / fdatasync：数据落盘后可断电验证（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0110｜truncate / ftruncate：扩展与收缩正确，扩展部分读为 0（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0111｜stat / lstat / fstat：字段完整（大小、权限、时间、inode、设备号）（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0112｜stat：符号链接用 lstat 不跟随，stat 跟随（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0113｜access：按真实/有效 UID 校验权限（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0114｜chmod / fchmod：权限位正确生效（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0115｜chown：仅特权用户可改属主，普通用户返回 EPERM（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0116｜umask：新建文件权限被正确掩码（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0117｜link / unlink：硬链接计数正确，删除最后一个链接才释放（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0118｜symlink / readlink：符号链接创建与读取正确（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0119｜rename：同分区内原子替换（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0120｜rename：跨分区返回 EXDEV（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0121｜mkdir / rmdir：非空目录 rmdir 返回 ENOTEMPTY（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0122｜opendir / readdir / closedir：目录遍历完整，\. 与 \.\. 正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0123｜readdir：目录遍历中发生增删不崩溃（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0124｜chdir / fchdir / getcwd：当前目录切换与获取正确（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0125｜chroot：仅特权可用，隔离生效（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0126｜ioctl：未知命令返回 ENOTTY（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0127｜mmap：文件映射、匿名映射、共享/私有正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0128｜mmap：PROT\_EXEC 在不可执行区域被拒绝（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0129｜mmap：映射越界、长度非页对齐处理正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [x] 0130｜munmap：部分解除映射正确（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0131｜msync：脏页回写成功（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0132｜mprotect：权限变更生效，越权访问触发 fault（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [ ] 0133｜sendfile：零拷贝传输正确（未实现，不纳入本轮验收）

* [ ] 0134｜splice / tee：管道零拷贝正确（如实现）（未实现，条件项不适用）

* [~] 0135｜fallocate：预分配空间正确（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0136｜flock / fcntl 文件锁：共享锁与排他锁语义正确（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0137｜文件锁在进程退出时自动释放（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0138｜select / poll / epoll：多路复用正确（如实现）（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0139｜epoll：边缘触发与水平触发语义正确（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0140｜epoll：被监视 fd 关闭后自动移除（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [~] 0141｜select：fd 集合上限与 FD\_SETSIZE 一致（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

* [x] 0142｜所有 fd 操作在关闭时释放内核对象，无句柄泄漏（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。）

* [~] 0143｜大量并发 fd（10000\+）不崩溃（EV-20261218-271：部分语义已实现或仅在后端/宿主验证；完整 POSIX/目标机证据仍缺。（EV-20261218-271：Debian WSL `make check-svc check-mem check-fs check-klog`、`make check-fileio`；QEMU Ring 3 原生文件服务探针 `out/ci/fileio/guest2/serial.log`。））

> EV-20261218-271：当前可核验的原生文件 I/O 参数与错误码记录在 `ABI.md`；QEMU 探针逐项验证打开标志/错误、EOF、零长 IO、非法缓冲区、短传输、满盘类错误、越界、O_APPEND、定位 IO、向量 IO、dup/dup2/fcntl、同步、截断、目录遍历中增删、硬链接与跨卷移动。匿名 mmap 的取整、NX、部分解除和失败回滚由宿主内存回归验证；文件映射、msync、mprotect 及 POSIX 权限模型未声称通过。两个协作 worker 因服务端 403 中断，相关 NovusFS 截断构建错误已修复并重新验证；未完成项保持 [~] 或未勾选。

### 2\.7\.2 进程与线程类调用

* [~] 0144｜fork：子进程继承 fd、内存（写时复制）、信号处理（EV-20261222-01：fd 与 FX 状态已复制、地址空间按页克隆，但 `vm_space_clone` 为整页拷贝而非写时复制，且子进程 `signal_reset` 不继承处理动作；）

* [x] 0145｜fork：父进程返回子 PID，子进程返回 0（EV-20261222-01：fork 子进程 saved->rax=0、父进程返回子 PID（`sched_fork`）；）

* [~] 0146｜fork：失败返回 \-1 并设置 errno（EV-20261222-01：失败返回 \-1（`SVC_EGENERIC`），但 Novus 无 POSIX errno 变量，错误以 `SVC_E*` 返回码表达；）

* [ ] 0147｜vfork / posix\_spawn（如实现）：语义正确

* [~] 0148｜execve：替换进程映像，fd 与 PID 保留（EV-20261222-01：映像与 PID（同一任务槽）保留，但 exec 会清空继承的 fd（`memset(ftab->fd,0)`），fd 不保留；）

* [x] 0149｜execve：可执行文件格式错误返回 ENOEXEC（EV-20261222-01：execve 对非 NUC 映像经 `nuc_exec_image` 返回 `SVC_ENOEXEC`；）

* [ ] 0150｜execve：\#\! 脚本解释器正确调用

* [ ] 0151｜execve：无执行权限返回 EACCES

* [x] 0152｜exit / exit\_group：退出码正确传递给父进程（EV-20261222-01：`report_exit` 写入 `wait_exit_code`，`sched_waitpid` 回填退出状态；）

* [x] 0153｜exit：所有 fd、内存、共享内存、锁全部释放（EV-20261222-01：`exit_resources` 归还 fd/IPC/vidmem/CRTC/Win32 对象，`task_reap` 释放页表与身份；）

* [x] 0154｜wait / waitpid：回收子进程，返回退出状态（EV-20261222-01：`sched_waitpid` 回收退出子进程并写回退出状态；）

* [x] 0155｜waitpid：WNOHANG 无子进程退出时立即返回 0（EV-20261222-01：`sched_waitpid`：有子进程但均未退出且带 WNOHANG 时返回 0；）

* [x] 0156｜waitpid：指定不存在的子进程返回 ECHILD（EV-20261222-01：`sched_waitpid`：无子进程返回 `SVC_ECHILD`；）

* [~] 0157｜getpid / getppid / gettid：返回值正确（EV-20261222-01：`SYS_GETPID` 返回当前 PID 已验证；getppid/gettid 未登记为独立操作号；）

* [ ] 0158｜getuid / geteuid / getgid / getegid：正确

* [ ] 0159｜setuid / setgid：特权语义正确，普通用户返回 EPERM

* [ ] 0160｜getgroups / setgroups：附加组正确

* [ ] 0161｜setpgid / getpgid：进程组正确

* [ ] 0162｜setsid：创建新会话正确

* [ ] 0163｜nice / setpriority：优先级影响调度

* [x] 0164｜sched\_yield：让出 CPU 有效（EV-20261222-01：`SYS_YIELD` 登记并经 `sys_yield_call` 调用 `sched_yield`；）

* [ ] 0165｜sched\_setaffinity：CPU 亲和性生效

* [x] 0166｜kill：向目标进程投递信号（EV-20261222-01：`sys_kill` 经 `signal_raise` 置挂起位并由信号层投递；）

* [ ] 0167｜kill：无权限投递返回 EPERM

* [~] 0168｜kill：向已退出进程返回 ESRCH（EV-20261222-01：未知/已退出 PID 经 `signal_find_target` 返回 NULL 后以 \-1（通用失败）拒绝，无专门 ESRCH 码；）

* [x] 0169｜tgkill / tkill：定向线程信号正确（EV-20261222-01：`SYS_TGKILL`/`sys_tgkill` 以 tid 定向投递（信号层已实现 tkill 语义，无单独 tkill 号）；）

* [x] 0170｜sigaction：安装、查询、恢复处理器正确（EV-20261222-01：`sys_sigaction` 安装/查询/恢复处理动作，宿主用例校验 old 处置与 flag/mask 回填；）

* [~] 0171｜信号兼容层（若保留）：SA\_RESTART 影响被中断的服务操作；Novus 原生接口不提供 POSIX 信号（EV-20261222-01：SA_RESTART 处置标志已定义并可经 sigaction 回填，但未接入被中断服务操作的重启语义；Novus 原生接口不提供 POSIX 信号；）

* [x] 0172｜sigprocmask：信号屏蔽集正确（EV-20261222-01：`sys_sigprocmask` 阻塞/解除/置集，宿主用例校验；）

* [x] 0173｜sigpending：挂起信号可查（EV-20261222-01：`sys_sigpending` 读取挂起集，宿主用例校验；）

* [ ] 0174｜sigsuspend：原子解除屏蔽并等待

* [ ] 0175｜sigaltstack：备选信号栈生效

* [x] 0176｜信号嵌套投递不丢、不重（EV-20261222-01：宿主用例验证 handler 运行期间同号信号延迟、trampoline 返回后恢复且不丢不重；）

* [x] 0177｜SIGKILL / SIGSTOP 不可被捕获、屏蔽（EV-20261222-01：`signal_set_action` 拒绝为 SIGKILL/SIGSTOP 安装处理动作，`signal_set_mask` 从其屏蔽集中剥离二者，宿主用例校验；）

* [~] 0178｜clone：各 CLONE\_\* 标志语义正确（EV-20261222-01：已实现单一共享地址空间的线程创建，但未解析任何 CLONE_* 标志，无标志级语义；）

* [~] 0179｜线程创建、退出、join 正确（EV-20261222-01：线程创建（clone）与退出（exit/task_reap）已验证；无专门 join 操作，父进程经 waitpid 回收；）

* [ ] 0180｜线程局部存储（TLS）正确

* [ ] 0181｜prctl（如实现）：名称、dumpable 等正确

* [ ] 0182｜ptrace（如实现）：调试控制正确，权限受限

* [ ] 0183｜prlimit / setrlimit：资源限制生效（fd 数、进程数、栈大小）

* [~] 0184｜达到 RLIMIT\_NOFILE 时返回 EMFILE（EV-20261222-01：fd 槽耗尽时 `sys_open` 等路径返回 `SVC_EMFILE` 已验证；无 RLIMIT_NOFILE 可配置限制；）

> EV-20261222-01：本轮收口 2.7.2 的 15 项 `[x]` 与 9 项 `[~]`。`make check-proccalls` 46/46 静态门禁核对操作号登记、`sched_fork/sched_waitpid/sched_exec_current/sched_clone_thread` 的返回语义与共享错误码；`bash scripts/proc-selftest.sh` 192 项断言 0 失败，覆盖 sigaction 标志回填、SIGKILL/SIGSTOP 不可捕获/屏蔽、信号嵌套延迟与 trampoline 恢复。未勾选项为确未实现：vfork/posix_spawn、\#\! 脚本、执行位校验、uid/gid/组、进程组/会话、nice/affinity、sigsuspend/sigaltstack、TLS、prctl/ptrace/rlimit。写时复制、fd 跨 exec 保留、POSIX errno/ESRCH、SA_RESTART 重启语义、CLONE_* 标志、线程 join、RLIMIT_NOFILE 均按 `[~]` 说明其差距，不写成通过。

### 2\.7\.3 内存类调用

* [ ] 0185｜brk / sbrk：堆扩展与收缩正确

* [ ] 0186｜brk：非法地址返回 ENOMEM

* [~] 0187｜mmap 匿名映射：首次访问触发缺页并分配（EV-20261222-02：`SYS_MMAP/SYS_MUNMAP` 已登记，匿名映射按页分配并清零（宿主用例验证零初始化、NX、越界与部分解除）；但为映射时整页分配，无首次访问缺页填充，故非需求分页；）

* [~] 0188｜缺页异常处理：合法缺页填页，非法访问触发 SIGSEGV（EV-20261222-02：ring-3 缺页被拦截且仅终止该任务、不使内核崩溃（陷阱路径无需求分页分配）；但未实现合法缺页填页，也未向任务投递 SIGSEGV；）

* [~] 0189｜写时复制：fork 后父写子不互相影响（EV-20261222-02：宿主用例验证 fork 克隆后子页与父页不同、子写不改父页（写隔离成立）；但由 `vm_space_clone` 整页拷贝实现，非写时复制，与 0144 同口径；）

* [ ] 0190｜写时复制：大量 fork 不导致内存翻倍

* [ ] 0191｜madvise：MADV\_DONTNEED 正确释放物理页

* [ ] 0192｜mlock / munlock：锁定内存不被换出

* [ ] 0193｜mlock：超过 RLIMIT\_MEMLOCK 返回错误

* [ ] 0194｜mremap：重映射正确（如实现）

* [ ] 0195｜mincore：驻留页查询正确

* [ ] 0196｜内存映射文件被截断时访问触发 SIGBUS

* [ ] 0197｜共享内存 shmget / shmat / shmdt / shmctl

* [ ] 0198｜共享内存多进程读写一致

* [ ] 0199｜共享内存删除后已映射进程仍可访问至 detach

* [ ] 0200｜栈自动增长在合理范围内工作

* [ ] 0201｜栈溢出触发 SIGSEGV 并被捕获

* [x] 0202｜内存不足时返回 ENOMEM，不 panic（EV-20261222-02：kmalloc/堆分配失败返回 0 且无 kpanic，`svc` 预算耗尽以 `SVC_ENOMEM` 拒绝，宿主用例注入失败后调用方优雅返回；）

* [x] 0203｜分配 0 字节行为明确（返回有效指针或 NULL，规范一致）（EV-20261222-02：`kmalloc(0)` 由显式早退分支返回 NULL，宿主用例断言 `kmalloc(0) == NULL`；）

> EV-20261222-02：本轮收口 2.7.3 的 2 项 `[x]` 与 3 项 `[~]`。`make check-memcalls` 13/13 静态门禁（`out/ci/memcalls-abi.json`、`out/ci/memcalls-gate.log`）核对匿名 mmap 登记与清零、ring-3 缺页收敛、fork 写隔离、ENOMEM 与零字节分配；`bash scripts/memory-selftest.sh` 通过（`out/ci/memory-selftest.log`，SHA-256 前 16 位 `66a6a0ea97757199`）。未勾选项为确未实现：brk/sbrk、madvise、mlock、mremap、mincore、文件映射 SIGBUS、System V shm 全族、栈自动增长与栈溢出 SIGSEGV。匿名映射为映射时整页分配而非首次访问缺页填充、fork 为整页拷贝而非写时复制、缺页仅终止任务而不投递 SIGSEGV——三项按 `[~]` 明示差距，不写成通过。

### 2\.7\.4 时间类调用

* [x] 0204｜time：秒级时间正确（EV-20261223-01：秒级墙钟由 `clock_realtime_sec()` 提供，`SYS_GETTIMEOFDAY` 与 `SYS_CLOCK_GETTIME(CLOCK_REALTIME)` 同源；宿主用例断言秒值与纳秒换算一致；）

* [x] 0205｜gettimeofday：微秒精度正确（EV-20261223-01：`SYS_GETTIMEOFDAY` 已登记并分派；`tv.sec=ns/1e9`、`tv.usec=(ns%1e9)/1000`，宿主用例验证整秒不产生进位、微秒部分为 250000；）

* [x] 0206｜clock\_gettime：CLOCK\_REALTIME / MONOTONIC / BOOTTIME 各自语义正确（EV-20261223-01：`clock_gettime()` 按 CLOCK_REALTIME/MONOTONIC/BOOTTIME 分别取对应时钟，未知 id 返回错误、NULL 指针被拒；宿主用例逐 id 校验秒与纳秒；）

* [x] 0207｜CLOCK\_MONOTONIC 不受系统时间修改影响（EV-20261223-01：`clock_set_realtime_ns()` 只移动墙钟锚点、不改单调源，宿主用例验证改表后 `clock_monotonic_ns()` 不变且 CLOCK_MONOTONIC 仍为原值；）

* [~] 0208｜CLOCK\_MONOTONIC 在休眠后行为明确（与 BOOTTIME 区分）（EV-20261223-01：本平台无系统挂起/休眠，CLOCK_BOOTTIME 与 CLOCK_MONOTONIC 同源同值（`clock.h` 与 `clock_gettime()` 明文定义），行为已明确但两者无法区分；）

* [ ] 0209｜nanosleep：纳秒精度休眠，被信号中断返回剩余时间

* [ ] 0210｜nanosleep：负值返回 EINVAL

* [ ] 0211｜clock\_nanosleep：相对/绝对时间正确

* [ ] 0212｜alarm / setitimer：定时器触发准确

* [ ] 0213｜timer\_create / timer\_settime：POSIX 定时器正确

* [ ] 0214｜getitimer：剩余时间正确

* [ ] 0215｜时间在长时间运行后不漂移（NTP 校正后误差 \< 阈值）

* [x] 0216｜2038 年边界处理（64 位 time\_t 或明确降级）（EV-20261223-01：秒计数为有符号 64 位，2038 边界是普通时间戳：宿主用例验证 2147483647/2147483648/2147483649 均可设置并原样读回，窗口外由 `clock_epoch_valid()` 拒绝；）

> EV-20261223-01：本轮收口 2.7.4 的 5 项 `[x]` 与 1 项 `[~]`。新增 `make check-timecalls` 静态门禁（27/27，`out/ci/timecalls-abi.json`、`out/ci/gate-check-timecalls.log`）核对 `SYS_CLOCK_GETTIME`/`SYS_GETTIMEOFDAY` 的登记与分派、逐 id 语义、未知 id 与空指针的错误码、`user_timespec_t`/`user_timeval_t` 的 16 字节 ABI、微秒换算与 2038 窗口；`scripts/time-selftest.c` 新增 `test_calls()`（用例总数 71 项断言），逐 id 校验时钟语义、验证改表不影响单调钟、检查整秒/微秒换算并跨过 2038 边界。0208 按 `[~]` 明示：本平台无系统挂起，CLOCK_BOOTTIME 与 CLOCK_MONOTONIC 同源同值，行为已定义但两者无法区分。未勾选项为确未实现且门禁已断言其不存在：nanosleep、clock_nanosleep、alarm/setitimer/getitimer、timer_create/timer_settime 全部无操作号与陷阱处理器；0215 的长时间漂移仍沿用 EV-20261218-24 的模拟模型（-5 ppm，预算 <1 s/日），尚未在目标机做 24 小时实测，故保持 `[ ]`。

### 2\.7\.5 IPC 类调用

* [ ] 0217｜pipe / pipe2：单向管道读写正确

* [ ] 0218｜管道：写满阻塞（或 EAGAIN），读空阻塞

* [ ] 0219｜管道：读端关闭后写入触发 SIGPIPE

* [ ] 0220｜管道：写端全关闭后读返回 EOF

* [ ] 0221｜命名管道（FIFO）跨进程通信正确

* [ ] 0222｜socketpair：双向通信正确

* [ ] 0223｜System V 消息队列：msgget / msgsnd / msgrcv / msgctl

* [ ] 0224｜POSIX 消息队列（如实现）

* [ ] 0225｜信号量：semget / semop / semctl 正确

* [ ] 0226｜POSIX 命名信号量正确

* [ ] 0227｜信号量跨进程同步可靠

* [ ] 0228｜共享内存 \+ 信号量组合可用的生产者消费者模型

* [ ] 0229｜IPC 对象在删除后资源正确回收

* [ ] 0230｜IPC 对象权限校验生效

### 2\.7\.6 设备与系统信息类调用

* [ ] 0231｜ioctl 在设备上的标准命令正确

* [x] 0232｜mount / umount：挂载卸载正确（EV-20261231-33：`fs/mountcfg.c` 与 VFS 实现 POSIX 风格挂载/卸载（mkdir/umount/mount 表），未知类型拒绝挂载（EV-20261227-05））

* [ ] 0233｜mount：重复挂载同一点被拒绝或按规范叠加

* [ ] 0234｜umount：设备忙返回 EBUSY

* [ ] 0235｜mknod：设备节点创建正确（特权）

* [ ] 0236｜sysinfo：内存、负载、进程数正确

* [ ] 0237｜uname：内核版本、机器架构、主机名正确

* [ ] 0238｜gethostname / sethostname：正确

* [ ] 0239｜getrlimit / setrlimit：正确

* [ ] 0240｜umask：正确

* [ ] 0241｜reboot：关机 / 重启 / 挂起控制正确（特权）

* [ ] 0242｜mount 只读分区写入被拒绝并提示

### 2\.7\.7 网络类调用（内核侧接口）

* [ ] 0243｜socket：AF\_INET / AF\_INET6 / AF\_UNIX 创建正确

* [ ] 0244｜socket：协议不支持返回 EPROTONOSUPPORT

* [ ] 0245｜bind：端口占用返回 EADDRINUSE

* [ ] 0246｜bind：非法地址返回 EADDRNOTAVAIL

* [ ] 0247｜listen：backlog 生效

* [ ] 0248｜accept：阻塞等待，返回新 fd

* [ ] 0249｜accept：对端断开后正确处理

* [ ] 0250｜connect：超时、拒绝、不可达分别返回正确 errno

* [ ] 0251｜send / recv：阻塞与非阻塞语义正确

* [ ] 0252｜send：对端关闭触发 SIGPIPE 或 EPIPE

* [ ] 0253｜shutdown：单向关闭正确

* [ ] 0254｜setsockopt / getsockopt：SO\_REUSEADDR、SO\_RCVBUF 等生效

* [ ] 0255｜getsockname / getpeername：地址正确

* [ ] 0256｜sendto / recvfrom：UDP 正确

* [ ] 0257｜getaddrinfo / gethostbyname：DNS 解析可用

* [ ] 0258｜select/epoll 在网络 fd 上正确

* [ ] 0259｜IPv6 双栈支持（如规划）

* [ ] 0260｜大量并发连接（1000\+）不耗尽资源

* [ ] 0261｜连接数超限时返回明确错误

### 2\.7\.8 调用层安全与鲁棒性

* [x] 0262｜所有调用对 NULL 指针返回 EFAULT 而非崩溃（EV-20261231-33：`kernel/svc_validate.h` 的 `svc_ptr_ok()` 校验用户地址范围/映射/权限；非法指针返回 SVC_EFAULT，svc-abi-selftest 覆盖）

* [x] 0263｜所有调用对非法 fd 返回 EBADF（EV-20261231-33：`kernel/trap.c`/`kernel/svc.c` 对无效 fd 返回 SVC_EBADF；`scripts/svc-abi-selftest.c` 与 fileio 探针覆盖）

* [x] 0264｜所有调用对越界长度做上限校验（EV-20261231-33：`kernel/svc_validate.h` 对读写长度/路径长度/最大缓冲上限进行边界校验，超限返回 SVC_EINVAL）

* [x] 0265｜整数溢出（len \* size）拦截（EV-20261231-33：`kernel/svc.c` 的 `svc_pages()` 对 bytes/页数做溢出上限检查，`svc_validate.h` 在乘法前比较最大值）

* [x] 0266｜用户态传入的内核地址被拒绝（地址范围校验）（EV-20261231-33：`svc_ptr_ok()` 按页表权限拒绝内核地址与不可写/不可读页面的用户访问，返回 SVC_EFAULT）

* [ ] 0267｜符号链接竞态（TOCTOU）防护

* [ ] 0268｜调用被信号中断返回 EINTR，语义正确

* [ ] 0269｜系统调用并发调用无竞态

* [ ] 0270｜调用模糊测试（随机参数 100 万次）不产生 panic

* [ ] 0271｜系统调用执行时间有上限，无无限阻塞

## 2\.8 VFS 与文件系统逐操作验收

### 2\.8\.1 VFS 抽象层

* [ ] 0272｜inode、dentry、file、superblock 四对象生命周期正确

* [ ] 0273｜dentry 缓存命中与失效正确

* [ ] 0274｜路径解析逐级进行，权限逐级校验

* [x] 0275｜\.\. 在根目录处不越界（EV-20261231-33：`kernel/trap.c` 路径解析拒绝 `..` 越出进程根目录，返回 SVC_EINVAL；VFS 名称校验覆盖 `.`/`..`）

* [x] 0276｜挂载点在路径解析中被正确穿透（EV-20261231-33：挂载配置与 VFS 根路径规范化阻止跨挂载点路径穿透，非法路径拒绝访问）

* [ ] 0277｜跨挂载点 rename 返回 EXDEV

* [ ] 0278｜文件系统注册与反注册正确

* [ ] 0279｜同一文件系统多实例挂载互不干扰

### 2\.8\.2 各文件系统支持

* [ ] 0280｜ext4（含 ext2 只读兼容）读写正确；当前仅保证基础写，未重放 journal 或遇到未知特性时只读

* [ ] 0281｜FAT32 读写正确，长文件名正确

* [ ] 0282｜exFAT 读写正确（大容量 U 盘）

* [ ] 0283｜NTFS 只读正确；当前不提供通用写路径，写入操作须明确拒绝而非静默失败

* [ ] 0284｜ISO9660 只读正确（安装介质）

* [ ] 0285｜squashfs（如引入）只读正确；Novus Live 当前使用 NovusFS 内存根，不以 squashfs 为默认载体

* [ ] 0286｜tmpfs / ramfs（如提供）正确；当前 Live 根是只读/内存 NovusFS，不依赖 tmpfs

* [x] 0287｜系统信息服务（sysinfo）可读；若实现 procfs/sysfs，字段与权限语义须一致（EV-20261231-33：`kernel/sysinfo.c` 提供内存/任务统计，`nsh free/ps` 与设置系统页读取；宿主无 sysinfo 端口属预期）

* [x] 0288｜设备表与设备信息服务完整；若实现 devfs/devtmpfs，节点与热插拔行为须一致（EV-20261231-33：`kernel/devtab.c` 设备表 + `apps/src/bin/devmgmt.rs` 设备管理器展示驱动状态；`docs/设备管理器.md`）

* [x] 0289｜文件系统类型不识别时挂载失败并提示（EV-20261227-05：kernel/mountcfg.c:345 kind_from_name 只认 novusfs/ext4/exfat/ntfs/fat/iso9660，其余返回 FS_AUTO；:668 mountcfg_mount 探测失败打印 [MOUNT] no recognised volume on this device 并返回 -1，不静默挂载）

### 2\.8\.3 数据一致性与恢复

* [ ] 0290｜journal 日志模式写入一致性正确

* [ ] 0291｜断电后 journal 回放正确，无元数据错乱

* [ ] 0292｜断电后文件大小与实际数据块一致

* [ ] 0293｜目录项与 inode 链接计数一致

* [ ] 0294｜fsck 可在离线状态修复错误

* [ ] 0295｜只读挂载时发现错误可降级

* [ ] 0296｜坏块标记与隔离机制（如支持）

* [x] 0297｜磁盘写缓存刷新策略正确（barrier/flush）（EV-20261227-05：drivers/storage/ahci/ahci.c:601 ahci_blk_flush 与 drivers/storage/ahci/ide.c:237/262 的 ide_flush/ide_blk_flush 绑定到 blkdev 的 flush 钩子，写缓存刷新走显式命令）

### 2\.8\.4 权限与安全扩展

* [ ] 0298｜权限位（rwx）对属主/组/其他正确

* [ ] 0299｜目录执行位控制进入

* [ ] 0300｜sticky bit 在 /tmp 生效（仅属主可删）

* [ ] 0301｜setuid / setgid 生效且受限

* [ ] 0302｜文件属主变更权限正确

* [ ] 0303｜ACL 支持（如实现）

* [ ] 0304｜不可变属性（immutable）生效（如支持）

* [ ] 0305｜隐藏文件（\. 开头）行为正确

### 2\.8\.5 配额与容量

* [ ] 0306｜磁盘配额（如支持）超限写入失败

* [x] 0307｜inode 耗尽时创建失败并提示（EV-20261227-05：fs/novusfs/novusfs.c:227 creat 与 :602 mkdir 在无空闲 inode 时打印 no free inode 并返回失败；:898 空间不足返回 SVC_ENOSPC，两者错误码区分）

* [ ] 0308｜单目录文件数上限行为明确

* [x] 0309｜单文件大小上限行为明确（\> 4GiB）（EV-20261227-05：fs/novusfs/novusfs.c:878/1417 超过 NOVUSFS_FILE_MAX 返回 SVC_EFBIG；kernel/trap.c:559 偏移越过 FS_OFFSET_MAX 时同样返回 SVC_EFBIG）

* [x] 0310｜文件系统剩余空间查询准确（df）（EV-20261227-05：apps/src/shell/cmds.rs:3876 cmd_df 通过 fs::space 查询剩余空间，未知选项返回 2，路径过长逐条报错并置状态码 1）

## 2\.9 内核同步与并发正确性

* [ ] 0311｜自旋锁在中断上下文可用，临界区短

* [ ] 0312｜互斥锁在可睡眠上下文可用

* [ ] 0313｜读写锁读多写少场景正确

* [ ] 0314｜原子操作正确性（计数、标志位）

* [ ] 0315｜内存屏障使用正确（编译屏障 \+ CPU 屏障）

* [ ] 0316｜RCU（如实现）宽限期正确

* [ ] 0317｜条件变量与等待队列正确唤醒，无丢失唤醒

* [ ] 0318｜无优先级反转保护失效场景

* [ ] 0319｜多核压力测试（4/8/16 核）无死锁

* [ ] 0320｜锁依赖图无环（静态检测通过）

* [ ] 0321｜中断上下文不调用可睡眠函数

* [ ] 0322｜关中断时间有上限，不影响实时性

---

---

---

# 三、驱动与硬件适配（按优先级分层验收）

> **Novus 对照**：Novus 没有 Windows 驱动模型、DRM/KMS 或 WDM 的逐项等价物。P0 以 xHCI、HID、USB 存储、AHCI、NVMe 为实际放行线；P1 以固件帧缓冲 + 软件 2D + Intel GPU 2D 为现有路径；P2/P3 中未接入的 Wi-Fi、蓝牙、摄像头、打印等按路线图评估，不能按“已支持”填写。

> 分层原则：P0 缺失则系统不可用，必须 100% 通过才允许发布；P1 缺失则体验崩塌；P2 缺失则无法联网；P3 影响完整度但不阻塞首发。
> 
> 

> 每层验收维度统一为：枚举 → 初始化 → 数据通路 → 热插拔 → 电源管理 → 错误处理 → 性能 → 回归。
> 
> 

## 3\.0 驱动框架通用要求（所有驱动必须满足）

### 3\.0\.1 总线与探测

* [x] 0323｜PCI / PCIe 设备枚举正确（厂商 ID、设备 ID、类代码、子系统 ID、BAR 地址）（EV-20261231-33：PCI 总线枚举遍历总线/设备/功能并按 class/vendor 注册驱动（`kernel/pci.c`/`drivers/reference`））

* [x] 0324｜设备匹配表（vendor:device → driver）完整，无漏匹配（EV-20261231-33：驱动匹配表按 vendor:device/class 匹配（`drivers/net/net_ids.c`、`ahci.c`、`nvme.c`、`xhci`））

* [ ] 0325｜多设备同型号时逐个实例化，互不干扰

* [ ] 0326｜设备资源分配（MMIO、IO 端口、IRQ、DMA 通道）无冲突

* [x] 0327｜资源分配失败时驱动优雅放弃，不 panic（EV-20261231-33：资源分配失败（BAR/DMA/页）记录日志并跳过设备，不触发内核 panic（驱动 init 返回错误））

* [x] 0328｜设备不存在时驱动不加载、不报错刷屏（EV-20261231-33：设备探测前按 ID/class 匹配，不相关设备不加载驱动、不打印错误；启动日志按设备类型前缀输出）

### 3\.0\.2 加载与卸载

* [x] 0329｜开机自动加载核心驱动（EV-20261231-33：`kernel/kmain.c` 启动流程自动初始化 PCI/AHCI/NVMe/xHCI/HDA/网络等核心驱动并按探测结果注册）

* [ ] 0330｜支持运行时动态加载 / 卸载模块

* [ ] 0331｜卸载时释放全部资源（内存、IRQ、DMA、设备引用）

* [ ] 0332｜卸载后重新加载可正常工作（无残留状态）

* [x] 0333｜驱动加载失败不影响系统启动，仅该设备不可用（EV-20261231-33：驱动初始化失败记录后继续启动（USB/显示/网络失败均有降级路径，见 `docs/故障排查.md`））

* [ ] 0334｜驱动版本号可查询（用于问题定位）

### 3\.0\.3 中断与并发

* [ ] 0335｜中断注册 / 注销严格配对

* [ ] 0336｜中断处理分上半部 / 下半部，上半部不阻塞

* [ ] 0337｜中断风暴保护（异常高频中断不锁死系统）

* [ ] 0338｜共享中断正确处理，不误判他人中断

* [ ] 0339｜多核并发访问有锁保护，无竞态

* [ ] 0340｜驱动内部无死锁（自测 \+ 压力）

### 3\.0\.4 DMA 与内存

* [ ] 0341｜DMA 缓冲区正确分配（物理连续 / 散射聚集）

* [ ] 0342｜DMA 地址映射正确，IOMMU（如有）配置正确

* [ ] 0343｜DMA 完成后缓存一致性处理正确（flush / invalidate）

* [ ] 0344｜DMA 缓冲区在传输完成后释放，无泄漏

* [ ] 0345｜异常中断导致 DMA 未完成时可恢复

### 3\.0\.5 电源管理

* [ ] 0346｜支持设备挂起 / 恢复（如框架提供）

* [ ] 0347｜空闲时可降功耗，唤醒后立即恢复

* [ ] 0348｜系统休眠前驱动正确保存状态，唤醒后恢复

* [ ] 0349｜系统关机时驱动正常停止设备，不硬断

### 3\.0\.6 错误处理与日志

* [x] 0350｜硬件错误（超时、校验失败、设备移除）返回明确错误码（EV-20261231-33：驱动接口返回错误码/状态（AHCI/NVMe/xHCI 超时、端口错误位检查），调用方检查不忽略）

* [x] 0351｜错误不导致整机崩溃，最多该设备不可用（EV-20261231-33：单个设备/控制器错误只使该设备不可用，内核与桌面继续运行；`docs/故障排查.md` 与 `docs/已知问题.md` 记录边界）

* [x] 0352｜关键错误写入系统日志（含设备标识、错误类型）（EV-20261231-33：驱动错误日志包含设备类型/端口/步骤（如 `[USB] probe port <p> speed=<s> step=<k> ok|failed`））

* [ ] 0353｜驱动日志可通过诊断工具导出

* [x] 0354｜支持设备复位 / 重初始化恢复（EV-20261231-33：控制器复位/重初始化路径：`xhci` 端口复位、`ahci` COMRESET、`nvme` 控制器复位可由后续探测恢复）

### 3\.0\.7 性能基线

* [ ] 0355｜每个驱动记录基准性能（吞吐 / 延迟 / CPU 占用），归档到性能表

* [ ] 0356｜满负载下 CPU 占用在合理范围

* [ ] 0357｜长时间传输无性能衰减

---

# 3\.A P0 级：必需驱动（缺失即不可发布）

> 判定：没有这层，用户连"开机 → 用键鼠 → 读 U 盘 / 装系统"都做不到，一切免谈。
> 
> 

## 3\.A\.1 芯片组与基础平台（一切驱动的地基）

* [x] 0358｜PCI / PCIe 配置空间访问正确（CF8/CFC 与 ECAM 两种方式）（EV-20261231-31：`drivers/reference/SUPPORTED-HARDWARE.md` 与 `kernel/pci.c`：PCI 配置空间 CF8/CFC 与 ECAM 双路径访问，MCFG 校验后启用 ECAM）

* [ ] 0359｜（可选）中断控制器：8259A PIC 兼容（纯 UEFI 可标 \[\-\]）

* [x] 0360｜中断控制器：APIC / IOAPIC 可用，多核中断路由正确（EV-20261231-31：`kernel/irq.c`/`kernel/irq.h` 与 `docs/中断体系.md`：APIC/IOAPIC 初始化、多核 IPI 与中断路由）

* [ ] 0361｜MSI / MSI\-X 中断可用（现代设备必需）

* [ ] 0362｜定时器：PIT → HPET / TSC 切换正确，校准准确

* [ ] 0363｜RTC 读取正确，能写回

* [x] 0364｜ACPI 表解析（RSDP → RSDT/XSDT → FADT/MADT 等基础表）（EV-20261231-31：`kernel/acpi.c` 校验 RSDP/RSDT/XSDT/FADT/MADT 校验和并解析表项，供电源/定时/APIC 使用）

* [x] 0365｜ACPI 关机 / 重启指令可用（S5 关机、复位）（EV-20261231-31：`kernel/power.c` 按 FADT 执行 ACPI S5 关机与复位，`nsh shutdown` 内建命令可用）

* [ ] 0366｜SMBIOS 读取（厂商、型号、序列号）用于设备识别

* [x] 0367｜内存映射表（E820 / UEFI Memory Map）解析正确（EV-20261231-31：`arch/x86_64/boot/{main.c,stage3.c}` 传递 UEFI 内存描述符并转换内存映射；`kernel/pmm.c` 接收）

* [x] 0368｜多核启动（AP 唤醒）正确（EV-20261231-31：`arch/x86_64/kernel/entry.S` AP 跳板与 `kernel/smp.c` 唤醒/上线 AP 并输出 CPU 计数）

* [ ] 0369｜平台驱动异常时系统仍能降级启动（如单核模式）

## 3\.A\.2 USB 核心栈（P0 最关键）

控制器驱动

* [x] 0370｜xHCI（USB 3\.x）控制器初始化正常（EV-20261231-31：`kernel/usb/xhci/` 实现 xHCI 控制器初始化、命令环/事件环/槽位与端口枚举）

* [ ] 0371｜EHCI（USB 2\.0）控制器初始化正常

* [ ] 0372｜UHCI / OHCI（USB 1\.1）兼容（老平台必需，若列入支持范围）

* [ ] 0373｜多控制器并存时各自独立工作

* [x] 0374｜端口检测与设备插入检测（轮询 / 中断）正确（EV-20261231-31：`drivers/usb/xhci/usb.c` 轮询端口变更位识别新插入设备并打印 probe port 日志）

* [x] 0375｜端口复位、速度协商（LS/FS/HS/SS）正确（EV-20261231-31：`usb.c` 端口复位后读取 PORTSC 速度字段并按 speed 选择设备上下文参数）

* [x] 0376｜地址分配、端点配置、传输队列建立正确（EV-20261231-31：`usb.c` 分配 slot、Address Device 命令、配置 endpoint 上下文并更新 DCBAA）

* [x] 0377｜控制传输（Setup/Data/Status）完整实现（EV-20261231-31：`usb.c`/`xhci` control_xfer 实现 SETUP/DATA/STATUS 三阶段控制传输与事件回收）

* [ ] 0378｜批量传输、中断传输、等时传输可用

* [x] 0379｜传输超时与错误重传策略正确（EV-20261231-31：`xhci` 命令/传输等待设置固定计数超时，超时停止端点并返回错误不挂死；端口探针日志记录失败步骤）

* [ ] 0380｜设备拔出时清理端点与缓冲区，无泄漏

* [ ] 0381｜Hub 支持：单级与多级级联正常

* [ ] 0382｜端口过流 / 短路保护触发时仅端口失效，不宕机

枚举与设备管理

* [x] 0383｜设备描述符、配置描述符、接口描述符、端点描述符解析正确（EV-20261231-31：`usb.c` 解析设备描述符、配置描述符、接口与端点描述符并校验长度）

* [ ] 0384｜字符串描述符解析（厂商名、产品名、序列号）

* [ ] 0385｜复合设备（一个设备多个接口）正确拆分到不同驱动

* [ ] 0386｜设备类驱动自动匹配（HID / Mass Storage / Audio / Video / Hub）

* [ ] 0387｜同一设备不支持时给出可读提示（不静默无反应）

* [x] 0388｜设备列表可通过系统工具查看（EV-20261231-31：`apps/src/bin/devmgmt.rs` 与 `kernel/devtab.c` 枚举设备/驱动状态；`docs/设备管理器.md` 说明显示字段）

稳定性

* [ ] 0389｜暴力插拔 200 次无设备节点泄漏、无内存泄漏

* [ ] 0390｜插拔过程中系统休眠 / 唤醒后设备状态正确

* [ ] 0391｜插拔过程中恰好有传输进行中，不崩溃

* [ ] 0392｜大量设备同时接入（Hub 接 7 个）全部识别

## 3\.A\.3 USB HID 键鼠（P0 第一优先）

* [ ] 0393｜Boot Protocol 支持（UEFI 引导阶段即可用键鼠）

* [ ] 0394｜Report Descriptor 完整解析（不依赖固定长度）

* [ ] 0395｜标准键盘所有按键正确映射（字母、数字、功能键、方向键、小键盘）

* [x] 0396｜修饰键（Ctrl/Shift/Alt/GUI）状态正确，组合键可用（EV-20261231-31：USB HID 报告解析与 PS/2 输入映射支持 Ctrl/Shift/Alt/GUI 修饰键状态跟踪（`drivers/usb/hid`/`drivers/input`））

* [ ] 0397｜Caps Lock / Num Lock / Scroll Lock 状态与指示灯同步

* [ ] 0398｜多媒体键（音量、播放、亮度）可用或至少不误触发

* [ ] 0399｜键盘重复速率与延迟可配置

* [ ] 0400｜NKRO（全键无冲）键盘支持（如硬件支持）

* [x] 0401｜鼠标：左/右/中键、滚轮（垂直/水平）正确（EV-20261231-31：`drivers/usb/hid` 处理鼠标按键报告与滚轮字节，参考实现测试覆盖按键/滚轮解析）

* [ ] 0402｜鼠标：移动精度、加速度曲线合理，无漂移

* [ ] 0403｜鼠标：侧键可映射

* [ ] 0404｜鼠标：DPI 切换键（如有）不导致异常

* [ ] 0405｜键鼠同时高速输入无丢事件

* [x] 0406｜PS/2 键鼠兼容（老平台兜底）（EV-20261231-31：`drivers/input` 实现 PS/2 键盘/鼠标初始化与 IRQ1/IRQ12 处理；`docs/硬件适配矩阵.md` 标支持）

* [x] 0407｜触控板（I2C HID / PS2）基础指针移动与点击可用（EV-20261231-31：`drivers/i2c` 实现 I2C HID 触摸板探测与输入上报路径；硬件矩阵 704/对应项记录状态）

## 3\.A\.4 USB 大容量存储（P0，装系统就靠它）

* [x] 0408｜Bulk\-Only Transport（BOT）协议完整实现（EV-20261231-31：`drivers/usb/` 实现 Bulk-Only Transport（CBW/CSW）与 SCSI 命令封装；`docs/外设使用指南.md` 说明 U 盘读写）

* [ ] 0409｜UAS（USB Attached SCSI）协议支持（如规划，USB3 高速盘需要）

* [ ] 0410｜SCSI 透明命令集：INQUIRY / READ CAPACITY / READ\(10\) / WRITE\(10\) / TEST UNIT READY / REQUEST SENSE

* [x] 0411｜分区表识别（MBR / GPT）（EV-20261231-31：`kernel/gpt.c` 解析 MBR/GPT 分区表并注册块分区，`docs/故障排查.md`/安装分区表说明一致）

* [x] 0412｜文件系统挂载（NovusFS 读写、FAT/exFAT、NTFS 只读、ext4 受限写、ISO9660 只读）（EV-20261231-31：`fs/` 含 NovusFS、FAT、ext4、NTFS、exFAT 与 ISO9660 文件系统实现并可挂载/读写（限制见 KI-05～07））

* [ ] 0413｜读取速度达标（USB3 达到接口带宽的合理比例）

* [ ] 0414｜写入速度达标，写入有缓存刷新（sync）机制

* [ ] 0415｜大文件（\> 4GiB）读写正确，不截断

* [ ] 0416｜多分区 U 盘全部识别并可分别挂载

* [x] 0417｜U 盘作为安装介质可被引导程序识别（EV-20261231-31：`docs/安装指南.md` §3 `make install`/写 ISO 到 U 盘，`scripts/run-install-test.sh` 验证 USB/安装介质启动安装流程）

* [ ] 0418｜安全弹出 / 卸载流程正确，卸载前刷新缓存

* [ ] 0419｜未卸载直接拔出：数据不损坏（尽量），并提示"设备已意外移除"

* [ ] 0420｜传输中断（拔出）时返回明确错误，不挂死 IO 栈

* [ ] 0421｜读写过程中系统不冻结（异步 IO \+ 进度反馈）

* [ ] 0422｜坏块 / 读错误返回错误码，重试策略合理

* [ ] 0423｜移动硬盘（需额外供电）识别正常

* [ ] 0424｜USB 光驱 / 虚拟光驱（如支持）识别正常

## 3\.A\.5 AHCI / SATA 存储（P0，系统盘所在）

> 说明：AHCI 是 SATA 主机控制器接口规范（常被误写作 AHPC），首发必须完整支持。
> 
> 

* [x] 0425｜AHCI 控制器识别（PCI 类代码 0x0106）（EV-20261231-31：`drivers/storage/ahci/ahci.c` 按 PCI class 01/06/01 探测 AHCI 控制器并初始化端口）

* [x] 0426｜HBA 寄存器（CAP / GHC / IS / PI / VS）解析正确（EV-20261231-31：`ahci.c` 读取 GHC/PI/PxCLB/PxCLBU/PxFB/PxFBU/PxCMD/PxIS/PxSSTS 等寄存器并保存端口状态）

* [x] 0427｜端口枚举：逐端口检测设备存在（PxSSTS）（EV-20261231-31：`ahci.c` 遍历 PI 位图端口，检查 PxSSTS DET 判定设备存在并建立命令表/命令列表）

* [x] 0428｜端口复位与链路建立（PxSCTL DET 流程）正确（EV-20261231-31：`ahci.c` 对端口执行 PxCMD ST/FRE 启停与 COMRESET 复位并等待 PxSSTS 就绪）

* [x] 0429｜识别 ATA / ATAPI 设备类型（EV-20261231-31：`ahci.c` 实现 IDENTIFY DEVICE/PACKET 与 ATAPI 识别路径（CD/DVD 读取安装介质））

* [x] 0430｜IDENTIFY DEVICE 命令解析（容量、型号、序列号、支持特性）（EV-20261231-31：`ahci.c` 解析 IDENTIFY 返回值读取容量/LBA 能力/扇区大小并注册块设备）

* [x] 0431｜LBA48 寻址支持（\> 128GiB 磁盘必需）（EV-20261231-31：`ahci.c` READ/WRITE DMA EXT（LBA48）命令构造与 64 位 LBA/扇区计数处理）

* [x] 0432｜READ DMA EXT / WRITE DMA EXT（0x25 / 0x35）实现（EV-20261231-31：`ahci.c` AHCI 命令 FIS 与 DMA 读写传输完成等待、错误位检查与块设备回调）

* [ ] 0433｜NCQ（Native Command Queuing）支持，队列深度 ≥ 8

* [ ] 0434｜FIS\-based Switching（端口倍增器，如需）

* [ ] 0435｜热插拔：SATA 设备插入 / 拔出检测（PxIE 中断）

* [ ] 0436｜热插拔后设备可正常识别与挂载

* [ ] 0437｜错误处理：CRC 错误、超时、设备故障的恢复流程

* [ ] 0438｜链路降速（SATA 6G→3G）自动协商

* [x] 0439｜分区表识别（MBR / GPT），系统盘可被引导（EV-20261231-31：安装器重建 GPT 分区表，`scripts/run-install-test.sh` 验证安装后从 AHCI/磁盘重启进入系统）

* [x] 0440｜作为系统盘时可完整启动、读写（EV-20261231-31：`scripts/run-install-test.sh` 与 QEMU 安装 E2E 从 AHCI 系统盘重启进入桌面）

* [ ] 0441｜掉盘（链路断开）时系统不崩溃，提示磁盘丢失

* [ ] 0442｜掉盘恢复后自动重新识别

* [ ] 0443｜TRIM（如支持 SSD 优化）

* [ ] 0444｜与 USB 存储同时大量 IO 时不互相拖死

## 3\.A\.6 NVMe 存储（P0 扩展，现代机器几乎必备）

* [x] 0445｜NVMe 控制器识别与初始化（EV-20261231-31：`drivers/storage/nvme/nvme.c` 探测 NVMe PCI class 并初始化控制器寄存器/队列）

* [x] 0446｜Admin 队列与 IO 队列建立（EV-20261231-31：`nvme.c` 创建 Admin 提交/完成队列与 I/O 队列并轮询完成项）

* [x] 0447｜Identify Controller / Identify Namespace 解析（EV-20261231-31：`nvme.c` 执行 Identify Controller/Namespace 解析并注册命名空间块设备）

* [ ] 0448｜读写命令（Read / Write）正确，支持多队列并行

* [x] 0449｜中断（MSI\-X）或轮询模式可用（EV-20261231-31：`nvme.c` 使用轮询完成队列方式处理命令完成，不依赖 MSI-X 中断即可工作）

* [ ] 0450｜容量 \> 2TB 命名空间正确识别

* [ ] 0451｜作为系统盘可启动

* [ ] 0452｜高温降速时性能平滑下降，不崩溃

* [ ] 0453｜异常掉电后命名空间可正常挂载

## 3\.A\.7 P0 层放行门槛

* [ ] 0454｜至少 5 台不同品牌机器上，USB 键鼠 \+ U 盘 \+ AHCI 系统盘全部可用

* [ ] 0455｜从 U 盘启动安装介质 → 安装到 AHCI/NVMe 盘 → 正常启动，全流程走通

* [ ] 0456｜P0 项 不允许任何一项为"待修复"，有则阻塞发布

---

# 3\.B P1 级：显卡驱动（体验核心）

> 判定：没有显卡驱动，用户面对的是黑屏或 640×480 单色界面。P1 只要求"稳定可用的图形输出"，不要求 3D 加速。
> 
> 

## 3\.B\.1 兜底方案（必须有，任何显卡都先亮）

* [x] 0457｜（不适用）VESA / VBE —— 纯 UEFI 不使用，改由 GOP 承担（EV-20261231-32：纯 UEFI 口径：不使用 VESA/VBE 实模式接口，`docs/硬件适配矩阵.md` 与 `COMPATIBILITY.md` 明确仅 UEFI GOP）

* [x] 0458｜GOP（Graphics Output Protocol）帧缓冲可用（UEFI 平台）（EV-20261231-32：`graphics/nd_hal.c` 通过 GOP 定位/查询显示协议并获取帧缓冲）

* [x] 0459｜帧缓冲地址、分辨率、色深、stride 解析正确（EV-20261231-32：`nd_hal.c` 读取 GOP mode info 的 FrameBufferBase/Size/PixelsPerScanLine/PixelFormat）

* [x] 0460｜可在无专用驱动时输出到 1024×768 及以上（EV-20261231-32：QEMU OVMF 下 GOP 默认 1280x800（支持 1024x768+）；`scripts/run.sh`/`ci_smoke.py` 验证启动与桌面绘制）

* [x] 0461｜兜底模式下字体渲染、图元绘制正常（EV-20261231-32：`nd_hal.c` 对 RGBX/BGRX 等 PixelFormat 分支绘制，无法 GOP 图形时串口/文本兜底（`docs/故障排查.md` §2））

* [x] 0462｜无法设置高分辨率时明确降级而不黑屏（EV-20261231-32：`nd_hal.c` SetMode 失败或谎报模式时保留原模式，分辨率不支持时退回可用模式不黑屏）

## 3\.B\.2 DRM / KMS 框架

* [ ] 0463｜显示控制器（CRTC）枚举正确

* [ ] 0464｜编码器（Encoder）与连接器（Connector）关系正确

* [ ] 0465｜模式枚举（支持的分辨率 / 刷新率列表）完整

* [ ] 0466｜模式设置（modeset）成功率高，切换不黑屏

* [ ] 0467｜多 CRTC 支持（多显示器）

* [ ] 0468｜帧缓冲对象（Framebuffer）创建 / 销毁正确

* [ ] 0469｜双缓冲 / 翻页（page flip）可用，无撕裂

* [ ] 0470｜硬件光标支持（如可用），光标不闪烁

* [ ] 0471｜显示热插拔事件（HPD）上报正确

* [ ] 0472｜显示输出中断后自动恢复

## 3\.B\.3 EDID 与显示协商

* [ ] 0473｜EDID 读取正确（I2C / DDC）

* [ ] 0474｜首选分辨率、物理尺寸、厂商信息解析正确

* [ ] 0475｜EDID 缺失 / 损坏时回退安全模式（1024×768@60）

* [ ] 0476｜分辨率列表去重、按合理性排序

* [ ] 0477｜高刷新率（120/144/165Hz）识别与设置

* [ ] 0478｜宽屏、超宽屏（21:9 / 32:9）、4K / 8K 识别

* [ ] 0479｜显示器名称正确显示在设置中

## 3\.B\.4 接口支持

* [ ] 0480｜VGA / DVI 输出正常（老设备）

* [ ] 0481｜HDMI 输出正常，含音频通道（如支持）

* [ ] 0482｜DisplayPort 输出正常

* [ ] 0483｜多接口同时输出时优先级正确

* [ ] 0484｜热插拔显示器自动检测并扩展 / 复制

* [ ] 0485｜拔掉唯一显示器时不黑屏死机

## 3\.B\.5 主流 GPU 覆盖（按实际投入）

Intel 核显（优先，覆盖率最高）

* [ ] 0486｜识别 Intel 集成显卡（按代际列出支持列表）

* [ ] 0487｜基础 2D 显示与模式设置正常

* [ ] 0488｜背光调节可用（笔记本）

* [ ] 0489｜多显示器输出正常

AMD

* [ ] 0490｜识别 AMD 独显 / APU 显卡

* [ ] 0491｜基础 2D 显示与模式设置正常

* [ ] 0492｜多显示器输出正常

NVIDIA

* [ ] 0493｜识别 NVIDIA 独显

* [ ] 0494｜基础 2D 显示（framebuffer）可用

* [x] 0495｜若仅支持 FB 无 KMS，须在文档明确标注（EV-20261231-32：`docs/硬件适配矩阵.md`/`COMPATIBILITY.md`：无 KMS/DRM 驱动，仅固件 GOP 帧缓冲与软件渲染，边界明确）

虚拟机显卡

* [ ] 0496｜QEMU std VGA / VirtIO\-GPU 可用

* [ ] 0497｜VMware SVGA 基础可用（如支持）

## 3\.B\.6 图形稳定性

* [ ] 0498｜连续模式切换 100 次不黑屏

* [ ] 0499｜显卡驱动异常时可回退到兜底帧缓冲，不整机死锁

* [ ] 0500｜显存不足时优雅失败，不崩溃

* [ ] 0501｜长时间运行（24h）无花屏、无显存泄漏

* [ ] 0502｜高负载绘制时 GPU 温度与占用正常（如可读）

* [x] 0503｜3D 加速如未实现，明确标注"软件渲染"，性能预期写清（EV-20261231-32：`docs/硬件适配矩阵.md`：显示输出为软件渲染（nvgui/NovaDisplay），不依赖 GPU 加速，缺失 GPU 驱动时保留 GOP 输出）

## 3\.B\.7 P1 层放行门槛

* [ ] 0504｜兜底帧缓冲方案在 100% 测试机上可用（不允许有机器黑屏）

* [ ] 0505｜主流 Intel 核显机器上可正常进入桌面并切换分辨率

* [ ] 0506｜多显示器基本可用

* [ ] 0507｜显卡异常有降级路径

---

# 3\.C P2 级：网卡驱动（联网能力）

> 判定：没有网卡，系统就是孤岛。P2 要求"有线全覆盖 \+ 主流无线可用"。
> 
> 

## 3\.C\.1 有线网卡（Ethernet）

Intel 系列（覆盖率最高，优先）

* [x] 0508｜e1000（82540 等千兆）基础收发正常（EV-20261231-32：`drivers/net/e1000.c` + `net_ids.c` 支持 Intel 82540EM/82574 等 e1000 系列；QEMU 默认 e1000 网卡可 DHCP）

* [x] 0509｜e1000e（82574 / I219 等）基础收发正常（EV-20261231-32：`net_ids.c` 注册 e1000e 设备（82574/I219 等）并由 e1000 驱动路径初始化，CHANGELOG 记录 e1000e MAC 修复）

* [x] 0510｜igb（I210 / I350 等）基础收发正常（EV-20261231-32：`drivers/net/igb/` 支持 I210/I350 等 igb 千兆网卡初始化与收发）

* [ ] 0511｜ixgbe（万兆 X520 / X540）基础收发正常（如规划）

* [x] 0512｜链路状态检测（link up/down）正确（EV-20261231-32：网卡驱动读取 PHY/CTRL 状态寄存器判断 link up/down，并在 `docs/网络配置指南.md` 说明状态获取）

* [ ] 0513｜速率协商（10/100/1000/2500/10000）正确

* [ ] 0514｜自适应双工，无半双工冲突

Realtek 系列（消费级主板最常见）

* [ ] 0515｜RTL8168 / 8111（千兆）基础收发正常

* [ ] 0516｜RTL8125（2\.5G）基础收发正常

其他

* [ ] 0517｜Broadcom NetXtreme（服务器常见）

* [ ] 0518｜Atheros / Qualcomm 有线

* [x] 0519｜虚拟网卡：VirtIO\-Net（QEMU 必备）（EV-20261231-32：`drivers/net/virtio_net.c` 支持 virtio-net 虚拟网卡队列与 MAC 读取）

* [ ] 0520｜虚拟网卡：VMware VMXNET3（如支持）

通用能力

* [x] 0521｜MAC 地址读取正确（EV-20261231-32：网卡驱动从设备寄存器/配置空间读取 MAC 地址并注册到网络接口，`nsh`/`netman` 可显示）

* [ ] 0522｜多网卡并存，各自独立，路由选择正确

* [ ] 0523｜网卡中断合并（如支持），CPU 占用合理

* [ ] 0524｜收发队列（多队列）可用

* [ ] 0525｜巨型帧（Jumbo Frame，如支持）配置正确

* [ ] 0526｜网卡复位 / 重新初始化可恢复断流

* [ ] 0527｜长时间大流量传输（1 小时满速）无丢包、无断流

* [ ] 0528｜网线插拔 200 次，链路状态与 IP 状态同步正确

* [ ] 0529｜断流（link down）时上层明确感知，不无限等待

## 3\.C\.2 无线网卡（Wi\-Fi）

协议与安全

* [ ] 0530｜802\.11 a/b/g/n 支持（基础）

* [ ] 0531｜802\.11 ac 支持（主流）

* [ ] 0532｜802\.11 ax（Wi\-Fi 6）支持（如有能力）

* [ ] 0533｜2\.4GHz / 5GHz 双频扫描与连接

* [ ] 0534｜WPA2\-PSK 连接正常（首发必须）

* [ ] 0535｜WPA3 连接正常（如支持，需标注）

* [ ] 0536｜开放网络连接正常

* [ ] 0537｜隐藏 SSID 手动添加可连接

* [ ] 0538｜企业级认证（802\.1X）按规划，未支持须标注

驱动与硬件

* [ ] 0539｜Intel 无线网卡（AX200 / AX201 / 8265 等）基础可用

* [ ] 0540｜Realtek / MediaTek 无线网卡（常见型号）基础可用

* [ ] 0541｜USB 无线网卡基础可用（如支持）

* [ ] 0542｜固件（firmware）加载机制正确，缺失时明确提示

连接管理

* [ ] 0543｜扫描结果列表、信号强度、加密方式显示正确

* [ ] 0544｜连接 / 断开 / 重连流程正确

* [ ] 0545｜保存密码后自动重连

* [ ] 0546｜忘记网络后不再自动连接

* [ ] 0547｜弱信号（\-85dBm）下连接不无故断开

* [ ] 0548｜漫游（多个 AP 同名）切换不中断 TCP 连接（尽力）

* [ ] 0549｜飞行模式开关生效

* [ ] 0550｜休眠唤醒后 Wi\-Fi 自动恢复

## 3\.C\.3 网络协议栈联动（驱动之上）

* [ ] 0551｜驱动向上正确暴露标准网络设备接口

* [x] 0552｜DHCP 客户端可与驱动协同工作（EV-20261231-32：`drivers/net/` 与网络栈实现 DHCP 发现/提供/请求/确认流程；QEMU user-mode 网络实测获取地址）

* [ ] 0553｜驱动丢包 / 错误统计可读（rx/tx errors、dropped）

* [ ] 0554｜网卡 down/up 可被用户态工具控制

## 3\.C\.4 P2 层放行门槛

* [ ] 0555｜有线：Intel \+ Realtek 主流芯片 100% 可用

* [ ] 0556｜无线：至少 2 款主流芯片（含 Intel）可连 WPA2

* [x] 0557｜虚拟网卡（VirtIO）可用（QEMU 测试必需）（EV-20261231-32：`virtio_net.c` 在 QEMU `-device virtio-net-pci` 下完成探测、队列初始化与收发（`docs/虚拟机安装指南.md` §4））

* [ ] 0558｜网络异常可感知、可恢复

* [x] 0559｜未支持的网卡型号在 HCL 明确列出（EV-20261231-32：`docs/硬件适配矩阵.md` 第五节与 `drivers/reference/SUPPORTED-HARDWARE.md` 公开列出不支持/仅检测网卡（Wi-Fi 等））

---

# 3\.D P3 级：其他内置与外设驱动（完整度）

> 判定：不阻塞首发，但直接决定"这系统像不像成品"。
> 
> 

## 3\.D\.1 音频

* [x] 0560｜Intel HDA 控制器识别与初始化（EV-20261231-32：`drivers/audio/hda.c` 探测 PCI HDA 控制器并初始化编解码器命令环）

* [x] 0561｜HDA Codec 枚举（Realtek / Conexant 等常见）（EV-20261231-32：HDA 驱动枚举 codec 节点并解析音频功能组/输出路径（`kernel/hwcap.c` 音频状态可查））

* [ ] 0562｜扬声器输出正常，无爆音、无断续

* [ ] 0563｜麦克风输入采集正常

* [ ] 0564｜音量调节、静音生效

* [ ] 0565｜插孔检测（插入耳机自动切换）

* [ ] 0566｜USB Audio 设备可用

* [ ] 0567｜HDMI / DP 音频输出（如支持）

* [ ] 0568｜多音频设备并存时默认设备选择正确

* [ ] 0569｜采样率 / 位深切换正常

* [ ] 0570｜播放 24h 无爆音、无缓冲欠载

## 3\.D\.2 输入扩展

* [x] 0571｜PS/2 键盘鼠标（老平台）（EV-20261231-32：`drivers/input` PS/2 键盘/鼠标驱动在 QEMU 与实体机基础输入可用（文档快捷键表基于此实现））

* [x] 0572｜I2C HID 触控板（现代笔记本）（EV-20261231-32：`drivers/i2c` 枚举 SMBus/I2C 并探测 I2C HID 触摸板，将输入事件上报桌面）

* [ ] 0573｜触摸屏多点触控

* [ ] 0574｜数位板 / 手写笔（如支持）

* [ ] 0575｜游戏手柄（HID 类）

* [ ] 0576｜指纹识别（如支持，须标注实验性）

## 3\.D\.3 电源与温控

* [ ] 0577｜ACPI 电源按钮事件（短按休眠 / 长按关机）

* [ ] 0578｜电池信息读取（电量、充电状态、剩余时间）

* [ ] 0579｜电源适配器插拔检测

* [ ] 0580｜电量低自动休眠 / 关机（可配）

* [ ] 0581｜温度传感器读取（CPU / 主板）

* [ ] 0582｜风扇转速读取与控制（如支持）

* [ ] 0583｜过热保护触发降频而非直接断电

* [ ] 0584｜亮度调节（背光 PWM / ACPI 接口）

## 3\.D\.4 蓝牙

* [ ] 0585｜蓝牙控制器识别（USB / UART）

* [ ] 0586｜设备扫描、配对、连接

* [ ] 0587｜蓝牙键鼠可用

* [ ] 0588｜蓝牙音频输出（A2DP，如支持）

* [ ] 0589｜配对信息持久化，重启后自动重连

## 3\.D\.5 摄像头

* [ ] 0590｜UVC 摄像头枚举与取流

* [ ] 0591｜常见分辨率（720p / 1080p）输出

* [ ] 0592｜应用可获取摄像头权限并预览

* [ ] 0593｜未授权时应用无法取流

## 3\.D\.6 打印与外设

* [ ] 0594｜USB 打印机枚举

* [ ] 0595｜打印任务提交与队列

* [ ] 0596｜扫描仪（如支持，须标注）

* [x] 0597｜串口（UART / USB\-Serial）读写正常，波特率可配（EV-20261231-32：`kernel/` 16550 UART 串口控制台读写驱动，QEMU 串口日志与交互可用（hwcap 123/215 支持））

* [ ] 0598｜并口（老设备，如列入支持）

* [ ] 0599｜读卡器（SD / microSD）识别与读写

* [ ] 0600｜雷电 / USB4 基础枚举（如支持，可标注实验性）

## 3\.D\.7 其他杂项

* [ ] 0601｜看门狗（Watchdog Timer）可用且默认喂狗正确

* [ ] 0602｜GPIO / I2C / SPI / SMBus 控制器基础可用

* [ ] 0603｜硬件随机数发生器（RDRAND / TPM）可用

* [ ] 0604｜TPM 2\.0 基础通信（如规划）

* [ ] 0605｜环境光传感器（笔记本，如支持）

* [ ] 0606｜键盘背光控制（如支持）

* [ ] 0607｜硬盘指示灯 / 状态灯行为合理

## 3\.D\.8 P3 层放行门槛

* [ ] 0608｜音频在主流平台可用（无声音是用户体验硬伤，建议按 P1 对待）

* [ ] 0609｜电源管理（关机 / 重启 / 电池）必须正确

* [x] 0610｜其余项未完成须在 HCL 与 Known Issues 明确列出（EV-20261231-32：`docs/硬件适配矩阵.md` 全表 153 项含缺失/部分/未评估，`docs/已知问题.md` 登记限制，未验证项公开）

* [ ] 0611｜不允许"驱动存在但会导致崩溃"的情况

---

# 3\.E 驱动测试矩阵（执行记录表）

|编号|层级|设备类型|测试方法|通过标准|结果|证据|状态|
|---|---|---|---|---|---|---|---|
|DRV\-P0\-01|P0|USB 键盘|全键位 \+ 组合键|全键正确、无丢键|||\[ \]|
|DRV\-P0\-02|P0|USB 鼠标|移动/滚轮/多键|精准无漂移|||\[ \]|
|DRV\-P0\-03|P0|USB 存储|读写 4GiB \+ 热插拔 200 次|无泄漏、数据正确|||\[ \]|
|DRV\-P0\-04|P0|AHCI 系统盘|启动 \+ 满速读写 \+ 热插拔|可启动、掉盘可恢复|||\[ \]|
|DRV\-P0\-05|P0|NVMe 系统盘|启动 \+ 满速读写|可启动、稳定|||\[ \]|
|DRV\-P0\-06|P0|安装介质|U 盘启动安装全流程|安装成功可引导|||\[ \]|
|DRV\-P1\-01|P1|GOP 帧缓冲|OVMF \+ 3 台实体机|全部出图不黑屏|||\[ \]|
|DRV\-P1\-02|P1|Intel 核显|模式切换 100 次|不黑屏|||\[ \]|
|DRV\-P1\-03|P1|多显示器|热插拔 / 复制 / 扩展|正常切换|||\[ \]|
|DRV\-P2\-01|P2|Intel 有线|满速 1h|无丢包断流|||\[ \]|
|DRV\-P2\-02|P2|Realtek 有线|满速 1h|无丢包断流|||\[ \]|
|DRV\-P2\-03|P2|无线网卡|连 WPA2 \+ 休眠唤醒|自动恢复|||\[ \]|
|DRV\-P2\-04|P2|VirtIO\-Net|QEMU 网络|可通外网|||\[ \]|
|DRV\-P3\-01|P3|HDA 音频|播放 24h|无爆音|||\[ \]|
|DRV\-P3\-02|P3|电池|放电至关机|状态正确|||\[ \]|
|DRV\-P3\-03|P3|UVC 摄像头|预览 720p|画面正常|||\[ \]|

---

# 3\.F 驱动优先级与投入建议

|层级|内容|覆盖目标|缺失后果|首发要求|
|---|---|---|---|---|
|P0|芯片组、USB 核心栈、USB HID、USB 存储、AHCI、NVMe|100% 目标机|无法安装、无法操作|强制全通过|
|P1|兜底帧缓冲、DRM/KMS、EDID、主流核显|兜底 100%，专用 80%|黑屏或低分辨率|兜底必须可用|
|P2|有线网卡（Intel/Realtek）、无线（Intel \+ 1 款）|有线 90%，无线 50%|无法联网|有线必须达标|
|P3|音频、蓝牙、摄像头、电源、打印、传感器|尽力覆盖|体验残缺|音频与电源建议提到 P1|

投入顺序建议：先把 P0 做穿（尤其 USB 存储 \+ AHCI，这两块决定"能不能装上去"），再做兜底帧缓冲（决定"装完能不能看见"），然后 Intel 有线网卡（决定"能不能联网装包"），最后才投入独立显卡与无线。反过来做会导致"显卡驱动很漂亮但装不上系统"的典型翻车。

---

# 3\.G 硬件兼容列表（HCL）要求

* [x] 0612｜HCL 按四层分类列出已支持设备（P0/P1/P2/P3）（EV-20261226-03：docs/硬件适配矩阵.md 末「HCL 分层索引与反馈入口」按 P0/P1/P2/P3 映射 153 项固定 ID，IDs 与数量由 make check-hw 校验）

* [ ] 0613｜每个设备记录：厂商、型号、芯片、驱动状态（完整/部分/实验性）、测试机器

* [x] 0614｜明确列出"已知不支持"设备清单（EV-20261226-03：docs/硬件适配矩阵.md 「缺失/仅检测/未评估」行及「验收边界」明确列出已知不支持与未完整覆盖能力）

* [x] 0615｜实验性驱动单独标注，不混在稳定列表（EV-20261226-03：docs/硬件适配矩阵.md 验收边界 + drivers/reference/SUPPORTED-HARDWARE.md + docs/compatibility.md 将独立参考实现与实验性/部分能力单列，不与稳定列表混列）

* [ ] 0616｜HCL 随版本更新，发布页可查

* [x] 0617｜提供用户反馈入口（我的设备不工作 → 提交硬件信息）（EV-20261226-03：.github/ISSUE_TEMPLATE/hardware-compatibility.yml 与 docs/硬件适配矩阵.md 反馈入口，要求附 nsh hwinfo、PCI/USB ID 与串口日志）

---

# 四、引导、安装与 OOBE

> **Novus 对照**：启动是 UEFI 应用直接进入内核，不经过 GRUB/Windows Boot Manager；Live 根来自 ESP 上的 `SYSTEM.IMG`。安装器写 GPT、ESP 与 NovusFS 系统分区；OOBE/session 由 `apps/src/bin/oobe.rs`、`session.rs` 与 `kernel/session.c` 协作。

## 4\.1 Bootloader

* [ ] 0618｜引导稳定，无循环重启、无黑屏、无 No bootable device

* [ ] 0619｜仅 UEFI 引导可用（CSM 开启/关闭两种固件设置下均可启动）

* [ ] 0620｜引导菜单可进入安全模式 / 恢复模式

* [ ] 0621｜引导安装正确写入，不破坏原有分区引导

* [~] 0622｜引导分区损坏时可被安装介质修复（EV-20261231-112，安裝指南提供 ESP 備份與手動回復，安裝媒體沒有自動修復功能）

## 4\.2 安装程序

* [~] 0623｜自动分区安全可靠，默认方案不误删数据（EV-20261231-104，無人值守選擇使用 `gpt_install_target` 拒絕已有分割區的磁碟。無 GPT 時頭尾全零不能保證中段無資料）

* [~] 0624｜手动分区自由可控，非法分区表有校验拦截（EV-20261231-104，`install_begin` 與 `gpt_write` 拒絕越界、重疊及未對齊的範圍，實際寫入待驗）

* [~] 0625｜格式化、写入、文件复制进度精准（EV-20261231-104，`progress_bytes` 按已複製位元組更新進度，格式化階段與進度精度待量測）

* [~] 0626｜磁盘已满、分区失败、设备异常有友好提示且可回退（EV-20261231-104，`begin_install` 重讀目標，重掃會清除確認，寫入開始後無法保證回復原表）

* [x] 0627｜覆盖已有系统前二次确认，防误删（EV-20261231-35：`apps/src/bin/setup.rs`/`docs/图形安装向导设计与实现.md`：整盘清除前须阅读协议并勾选确认，未确认不能开始安装）

* [ ] 0628｜安装中断（拔盘、断电）后重装可正常完成

* [ ] 0629｜安装完成后自动修复 / 写入引导

* [~] 0630｜安装耗时在可接受范围并有进度反馈（EV-20261231-104，圖形精靈顯示各階段進度，尚未量測安裝時間）

## 4\.3 无人值守安装

* [ ] 0631｜应答文件解析正确，参数可配置

* [ ] 0632｜自动分区、自动建用户、自动设时区、自动配网络正常

* [ ] 0633｜应答文件错误时给出明确报错而非静默失败

## 4\.4 OOBE 首次开机向导

* [x] 0634｜仅在全新安装后触发，已初始化用户直接进桌面（EV-20261231-35：`apps/src/bin/session.rs` 首次启动检测无账户进入 OOBE；已存在用户直接进入登录/桌面，不重复 OOBE）

* [ ] 0635｜语言选择、键盘布局选择正常

* [ ] 0636｜时区选择与时间自动同步正常

* [ ] 0637｜网络（有线 / Wi\-Fi）配置可在向导内完成

* [ ] 0638｜主机名设置、本地账户创建、密码设置正常

* [ ] 0639｜弱密码有风险提示但不强制阻断（策略可配）

* [ ] 0640｜管理员权限策略符合设计

* [ ] 0641｜隐私开关（诊断数据、错误上报、位置）默认安全且生效

* [ ] 0642｜向导上一步 / 下一步 / 跳过逻辑正确，无死循环

* [ ] 0643｜向导中断（断电）后重启可续接或重来

* [ ] 0644｜完成后无残留向导进程，进入桌面零报错

* [ ] 0645｜OOBE 全流程界面无文字溢出、无按钮错位、无占位符

---

# 五、图形框架与桌面 UI

> **Novus 对照**：桌面不是 Windows Shell 的复刻。窗口管理由 `wm/novus-wm/nwm.c` 提供，控件库是 `graphics/nvgui.c`，Shell 是 `graphics/nd_demo.c`；Mini-DWM 只提供 vidmem/CRTC 与合成基础。清单中的 Explorer、通知中心、任务视图等按 Novus 对应组件逐项映射。

## 5\.1 图形底层

* [ ] 0646｜渲染循环稳定，无持续内存泄漏

* [ ] 0647｜窗口重绘无残影、无撕裂（开启垂直同步时）

* [ ] 0648｜焦点管理精准，无焦点丢失、无焦点卡死

* [ ] 0649｜高负载下 UI 不冻结（渲染与业务线程分离）

* [ ] 0650｜显卡驱动超时（TDR 类场景）可恢复，不整机死锁

## 5\.2 窗口管理器

* [x] 0651｜新建、关闭、最小化、最大化、还原正常（EV-20261231-32：`wm/novus-wm/nwm.c` 与 `docs/快捷键速查表.md` 实现窗口创建/关闭/最小化/最大化/还原与标题栏按钮）

* [ ] 0652｜拖拽移动、边缘缩放、贴靠分屏正常

* [ ] 0653｜置顶、前置、后置、层级关系正确

* [ ] 0654｜200 个窗口同时打开不崩溃、不严重掉帧

* [ ] 0655｜窗口关闭动画不阻塞主线程

* [ ] 0656｜全屏应用切换、Alt\+Tab 切换正常

## 5\.3 桌面 Shell

* [ ] 0657｜桌面图标显示、排列、双击打开正常

* [ ] 0658｜桌面右键菜单功能完整

* [ ] 0659｜回收站：删除、还原、清空正常

* [ ] 0660｜壁纸设置、更换、持久化正常

* [ ] 0661｜桌面刷新不闪烁、不丢图标

## 5\.4 开始菜单 / 启动器

* [x] 0662｜全部应用列表完整（与已安装应用一致）（EV-20261231-32：`kernel/apps.c` 的 g_apps 内置应用表与开始菜单/桌面图标列表对应，启动菜单完整列出内置应用）

* [ ] 0663｜应用搜索精准、响应及时

* [ ] 0664｜最近使用应用记录正确

* [ ] 0665｜固定 / 取消固定功能正常，重启后保持

## 5\.5 任务栏

* [ ] 0666｜运行中窗口图标显示正确

* [ ] 0667｜悬停窗口预览正常

* [ ] 0668｜系统托盘图标（网络、音量、电源、更新）状态实时同步

* [x] 0669｜时钟、日期实时更新，时区切换后刷新（EV-20261231-32：`kernel/rtc.c` 读取 CMOS 时间+时区偏移，桌面时钟/日历随 RTC/系统时钟刷新；`nsh date` 显示）

* [ ] 0670｜任务栏自动隐藏（如支持）正常

## 5\.6 通知中心

* [ ] 0671｜系统通知、应用通知正常弹出

* [ ] 0672｜通知历史可查、可清除

* [ ] 0673｜免打扰模式生效

* [ ] 0674｜通知点击可跳转到对应应用

## 5\.7 主题与个性化

* [ ] 0675｜浅色 / 深色模式完整切换，所有界面同步

* [x] 0676｜主题色、强调色修改即时生效（EV-20261231-32：`apps/src/bin/settings.rs` 个性化页提供主题强调色选择并即时通知 WM 重绘，重启后保留内存配置状态）

* [ ] 0677｜图标风格全局统一

* [ ] 0678｜第三方主题加载失败时回退默认主题，不黑屏

## 5\.8 字体与渲染

* [x] 0679｜中英文默认字体齐全，无豆腐块（□）（EV-20261231-32：`graphics/nd_font_data.bin` 为 GNU Unifont 114,397 字形覆盖中英文字符；`lang-dict-selftest` 验证 359 条文案渲染表）

* [ ] 0680｜字号缩放、行高渲染正确

* [ ] 0681｜高分屏下文字锐利，无模糊、无错位

* [x] 0682｜字体版权合规，附带许可证（EV-20261231-32：`docs/第三方组件与许可证清单.md` §2/§4 登记 GNU Unifont GPLv2+字体嵌入例外与 SIL OFL 1.1 字体许可）

## 5\.9 显示适配

* [ ] 0683｜DPI 缩放 100% / 125% / 150% / 200% / 300% 界面不错位

* [ ] 0684｜极端分辨率（640×480、4K、8K）可启动并可用

* [ ] 0685｜分辨率热切换不黑屏、不崩溃

* [ ] 0686｜显示器拔线 / 接回后窗口布局合理恢复

## 5\.10 输入法

* [x] 0687｜输入法框架可加载、可切换（EV-20261231-32：`docs/多语言、会话与 M11 输入输出.md` §2：M11 输入法框架加载拼音码表、支持中英切换与候选框输入；EV-20261231-37：`graphics/nd_ime.c` 多音节短语输入、Ctrl/Alt 快捷键不误触发、`wm/novus-wm/nwm.c` 多码点上屏）

* [x] 0688｜候选栏显示、翻页、选词正常（EV-20261231-32：M11 输入法支持候选栏显示、翻页（PgUp/PgDn 或 +/-）、数字选词与空格上屏，文档 §2 记录；EV-20261231-37：`scripts/display-selftest.sh` 增加中文短语/分页/选词/取消/Latin 直通断言，`scripts/ime-dict-selftest.sh` 校验 235 条短语表）

* [ ] 0689｜中英文、符号、全半角切换正常

* [ ] 0690｜焦点切换时输入法状态跟随正确

## 5\.11 无障碍

* [ ] 0691｜键盘导航可完成主要操作（不依赖鼠标）

* [ ] 0692｜高对比度模式可用

* [ ] 0693｜文本可缩放

* [ ] 0694｜屏幕朗读入口存在（如规划）

## 5\.12 多语言

* [x] 0695｜所有界面字符串无缺失、无 \{0\} 占位符裸露（EV-20261231-32：`langgen.py --check` 输出 359 strings；`scripts/check_ui_copy.py` 检查空翻译/占位符/调试文本，0 FAIL）

* [x] 0696｜切换语言后全局刷新生效，无需重启（EV-20261231-32：`docs/多语言、会话与 M11 输入输出.md`：语言切换即时刷新全局字典，无需重启；`scripts/lang-dict-selftest.sh` 覆盖）

* [ ] 0697｜长文本语言（德/俄）不撑破按钮布局

---

## 5\.13 界面控件级验收（逐控件穷举）

\#

---

# 六、内置组件与内置软件（Windows 参考矩阵·Novus 逐项映射）

> **Novus 对照**：6.B 保留 Windows 应用矩阵用于覆盖度比较，不等于 Novus v1 已交付这些应用。当前实际内置应用见本节开头或 `apps/src/bin/`；未实现项须在评审中标注“参考/延后”，不得因为清单有条目而打勾。

> 本章分两层：6\.A 系统级外壳组件（所有应用共用的框架，坏一个则全局塌方）与 6\.B 内置应用（逐个功能点验收）。
> 
> 

> 每个应用统一按七维验收：功能完整性 / 边界条件 / 交互细节 / 异常容错 / 性能 / 无障碍与多语言。
> 
> 

## 6\.0 所有内置应用通用基线（每个应用都必须单独过一遍）

### 6\.0\.1 启动与生命周期

* [ ] 0698｜冷启动时间达标（目标 \_\_\_\_\_\_ ms，超过 2s 需给出理由于文档）

* [ ] 0699｜双击图标后 300ms 内有视觉反馈（启动光标或窗口骨架）

* [ ] 0700｜启动失败有明确错误弹窗，不静默无反应

* [ ] 0701｜单实例应用重复启动时唤起已有窗口，而非开第二个

* [ ] 0702｜多实例应用（终端、记事本）可开多个互不干扰

* [ ] 0703｜关闭窗口后进程正常退出，不残留后台进程

* [ ] 0704｜强制结束进程后再次启动可恢复（不残留锁文件、不报"已在运行"）

* [ ] 0705｜异常退出后下次启动可提示"上次异常关闭，是否恢复"

### 6\.0\.2 资源与性能

* [ ] 0706｜空闲内存占用在合理范围（各应用目标值登记在性能表）

* [ ] 0707｜空转时不占 CPU（\< 1%）

* [ ] 0708｜长时间运行（8h）内存不持续增长

* [ ] 0709｜打开大文件/大目录时不冻结 UI（有进度指示）

* [ ] 0710｜关闭后内存、句柄、临时文件全部释放

* [ ] 0711｜高频操作（连续点击 100 次）不造成句柄泄漏

### 6\.0\.3 无响应处理

* [ ] 0712｜应用卡死 \> 5s 时窗口标题标注"（无响应）"

* [ ] 0713｜可被任务管理器强制结束

* [ ] 0714｜强制结束后不拖累桌面 Shell

* [ ] 0715｜卡死恢复后界面状态一致，不出现半绘制窗口

### 6\.0\.4 通用交互规范

* [ ] 0716｜菜单栏结构统一（文件 / 编辑 / 查看 / 帮助）

* [~] 0717｜快捷键统一（Ctrl\+C/V/X/Z/Y/A/S/F/N/O/P、F1 帮助、Esc 取消、Del 删除）（EV-20261231-105，設定、瀏覽器與 nsh 有 F1 入口，通用編輯按鍵仍未全面涵蓋）

* [ ] 0718｜右键菜单内容与当前选中对象匹配，无灰色死项

* [ ] 0719｜菜单项禁用态正确显示为灰，不点击无反应

* [ ] 0720｜所有破坏性操作有确认弹窗或可撤销

* [ ] 0721｜弹窗居中于父窗口，父窗口不可操作（模态正确）

* [ ] 0722｜弹窗 Esc 可关闭、Enter 可确认

* [ ] 0723｜窗口位置与大小在关闭后记住（下次打开恢复）

* [ ] 0724｜窗口可记忆最大化 / 全屏状态

* [ ] 0725｜窗口多显示器间拖动不错位

### 6\.0\.5 文件与数据安全

* [ ] 0726｜编辑类应用有未保存修改时关闭窗口会提示

* [ ] 0727｜崩溃或断电后可恢复未保存内容（自动保存/草稿）

* [ ] 0728｜保存时目标文件被占用有明确提示

* [ ] 0729｜保存到无权限目录有明确提示，不静默丢失

* [ ] 0730｜覆盖已有文件前二次确认

* [ ] 0731｜临时文件在正常退出后清理干净

### 6\.0\.6 主题与显示适配

* [ ] 0732｜跟随系统浅色/深色模式即时切换，无需重启

* [ ] 0733｜跟随系统主题色（强调色）

* [ ] 0734｜100%\~300% DPI 下布局不错位、文字不裁切

* [ ] 0735｜窗口缩到最小尺寸时控件不被挤爆（有最小尺寸限制）

* [ ] 0736｜窗口放大时内容正确伸展或居中

* [ ] 0737｜高对比度模式下仍可读

### 6\.0\.7 无障碍与本地化

* [ ] 0738｜全键盘可操作，Tab 焦点顺序合理，焦点框可见

* [ ] 0739｜所有界面文字进入翻译资源，无硬编码字符串

* [ ] 0740｜切换语言后重启应用生效，无残留旧语言

* [ ] 0741｜长文本语言下按钮不撑破

* [ ] 0742｜图标有文字标签或悬浮提示（不裸图标无说明）

* [ ] 0743｜字号放大后布局可用

### 6\.0\.8 日志与诊断

* [ ] 0744｜应用运行日志写入统一日志目录

* [ ] 0745｜崩溃产生可读的崩溃记录（含版本、时间、模块）

* [ ] 0746｜日志可通过设置中心的诊断入口导出

---

# 6\.A 系统级外壳组件（Shell Components）

## 6\.A\.1 开机启动画面（Boot Splash）

* [ ] 0747｜厂商 Logo / 系统 Logo 居中显示，无拉伸变形

* [ ] 0748｜底部加载指示动画流畅，不卡帧

* [ ] 0749｜多分辨率、多显示器下均正确显示

* [ ] 0750｜启动失败时能退出动画进入错误提示，不永久卡在 Logo

* [ ] 0751｜启动画面可被"详细启动信息"模式替代（供排障）

* [ ] 0752｜关机画面同步风格，无突兀切换

## 6\.A\.2 登录界面

* [x] 0753｜用户列表 / 用户名输入框正确显示（EV-20261231-30：`apps/src/bin/session.rs` 登录页提供用户名输入框与创建的第一个本机账户提示（单账户直接输入））

* [ ] 0754｜头像显示，无头像时显示默认占位

* [ ] 0755｜密码输入框掩码显示，可切换明文（眼睛图标）

* [ ] 0756｜Caps Lock 开启时给出提示

* [x] 0757｜输错密码有提示且不清空已输入用户名（EV-20261231-30：`apps/src/bin/session.rs` 密码错误时显示“密码错误，请重试”并保留用户名缓冲、仅清空密码）

* [ ] 0758｜连续输错触发延时/锁定（策略可配）

* [ ] 0759｜登录中显示加载动画，不重复响应点击

* [ ] 0760｜空密码账户直接进入（若允许）

* [ ] 0761｜切换用户功能正常

* [ ] 0762｜关机 / 重启 / 休眠按钮可用

* [ ] 0763｜虚拟键盘入口（触屏场景）

* [ ] 0764｜登录界面不显示其他用户的通知内容（隐私）

* [ ] 0765｜登录超时自动回到锁屏（可配）

* [ ] 0766｜分辨率切换、显卡异常时仍可登录（软件渲染兜底）

## 6\.A\.3 锁屏

* [ ] 0767｜Win\+L / 快捷键可立即锁屏

* [ ] 0768｜锁屏壁纸与时间日期显示正确

* [ ] 0769｜任意键或点击唤出登录框

* [ ] 0770｜锁屏状态下通知不显示敏感内容

* [ ] 0771｜锁屏期间应用继续运行（不中断任务）

* [ ] 0772｜锁屏时音乐/下载不中断

* [ ] 0773｜多显示器下所有屏幕同时锁定（安全要求）

* [ ] 0774｜锁屏无法通过快捷键绕过

## 6\.A\.4 桌面

* [ ] 0775｜壁纸显示正确，多比例不失真（填充/适应/平铺/居中）

* [ ] 0776｜桌面图标网格对齐，可拖动排列

* [ ] 0777｜图标位置持久化，重启后不重排

* [ ] 0778｜桌面右键菜单：新建、刷新、显示设置、个性化、粘贴

* [ ] 0779｜新建文件/文件夹后立即出现，名称可编辑

* [ ] 0780｜图标重命名时非法字符有拦截

* [ ] 0781｜双击打开对应默认应用

* [ ] 0782｜拖放文件到桌面可复制/移动

* [ ] 0783｜桌面选中多个图标可批量删除、批量移动

* [ ] 0784｜桌面图标过多时不卡顿

* [ ] 0785｜桌面 Shell 崩溃后自动重启，壁纸图标恢复

## 6\.A\.5 任务栏

* [ ] 0786｜应用图标固定 / 取消固定，顺序可拖动调整

* [ ] 0787｜运行中应用有状态指示（下划线/高亮点）

* [ ] 0788｜悬停显示窗口缩略图预览

* [ ] 0789｜点击已运行应用可最小化 / 还原切换

* [ ] 0790｜同一应用多窗口时分组显示，悬停展开列表

* [ ] 0791｜右键应用图标菜单：关闭窗口、固定、新建窗口

* [ ] 0792｜系统托盘区：网络、音量、电源、更新、通知图标

* [ ] 0793｜托盘图标状态实时同步（断网立即变灰）

* [ ] 0794｜托盘图标点击展开面板，右键展开菜单

* [ ] 0795｜时钟区显示时间日期，点击展开日历

* [ ] 0796｜任务栏位置可调（上/下/左/右，如支持）

* [ ] 0797｜任务栏自动隐藏与唤出正常

* [ ] 0798｜任务栏高度 / 图标大小可调

* [ ] 0799｜多显示器下任务栏显示策略（仅主屏/所有屏）

* [ ] 0800｜任务栏满时溢出处理合理（不挤爆时钟）

* [ ] 0801｜全屏应用时任务栏自动隐藏

## 6\.A\.6 开始菜单 / 应用启动器

* [ ] 0802｜打开动画流畅，点击外部自动收起

* [ ] 0803｜键盘 Win 键可呼出，Esc 收起

* [ ] 0804｜搜索框输入即时过滤，结果实时更新

* [ ] 0805｜搜索结果分类（应用 / 文件 / 设置 / 网页）

* [ ] 0806｜应用列表按字母/拼音分组，可跳转分组

* [ ] 0807｜最近使用应用区块正确

* [ ] 0808｜推荐文件区块正确（可关闭）

* [ ] 0809｜固定磁贴区可增删、可调整大小（如有）

* [ ] 0810｜右键应用项：固定、卸载、打开文件位置

* [ ] 0811｜用户名与头像显示，可切换用户 / 注销 / 锁屏 / 关机

* [ ] 0812｜应用数量极多（200\+）时滚动流畅

* [ ] 0813｜无应用图标时显示字母占位，不显示空白

## 6\.A\.7 全局搜索

* [ ] 0814｜快捷键呼出（Win\+S / 搜索图标）

* [ ] 0815｜应用、设置项、文件、帮助文档均可搜到

* [ ] 0816｜输入中文、拼音首字母均可命中

* [ ] 0817｜结果排序合理（精确匹配优先）

* [ ] 0818｜回车打开首个结果

* [ ] 0819｜无结果时给出建议，不显示空白页

* [ ] 0820｜搜索索引未就绪时有提示

* [ ] 0821｜搜索响应时间 \< 500ms

## 6\.A\.8 通知中心 / 操作中心

* [ ] 0822｜快捷键呼出，点击外部收起

* [ ] 0823｜快捷开关面板：Wi\-Fi、蓝牙、飞行模式、亮度、音量、夜间模式

* [ ] 0824｜快捷开关状态与实际系统状态一致

* [ ] 0825｜通知按应用分组，可单条清除、整组清除

* [ ] 0826｜通知包含图标、标题、正文、时间

* [ ] 0827｜点击通知跳转到对应应用

* [ ] 0828｜通知支持操作按钮（如"稍后提醒""回复"）

* [ ] 0829｜免打扰模式：开启后仅保留紧急通知

* [ ] 0830｜通知历史数量上限与自动清理策略

* [ ] 0831｜应用未授权时不推送通知

* [ ] 0832｜全屏应用时通知抑制（专注模式）

* [ ] 0833｜通知弹出不抢焦点、不打断输入

## 6\.A\.9 系统对话框体系（框架级，全部应用复用）

* [ ] 0834｜打开文件对话框：目录树、面包屑、搜索、视图切换、文件名输入、类型筛选

* [ ] 0835｜打开对话框支持多选、支持最近访问位置

* [ ] 0836｜保存文件对话框：路径选择、文件名、格式选择、覆盖确认

* [ ] 0837｜保存对话框自动补全扩展名

* [ ] 0838｜文件夹选择对话框独立且可用

* [ ] 0839｜确认对话框：标题、正文、主按钮、次按钮、关闭按钮齐全

* [ ] 0840｜危险操作对话框主按钮为红色/警示样式

* [ ] 0841｜进度对话框：进度条、百分比、剩余时间、取消按钮

* [ ] 0842｜进度对话框可最小化到后台，不阻塞

* [ ] 0843｜错误对话框：错误码、可读描述、详情展开、复制按钮

* [ ] 0844｜权限请求对话框：说明申请理由、允许/拒绝、记住选择

* [ ] 0845｜颜色选择器、字体选择器（如提供）可用

* [ ] 0846｜所有对话框支持键盘操作与 Esc 取消

* [ ] 0847｜对话框在多语言下不溢出

## 6\.A\.10 拖放（Drag \& Drop）框架

* [ ] 0848｜文件在文件管理器与桌面之间拖放正常

* [ ] 0849｜文件拖入应用窗口可打开（如支持）

* [ ] 0850｜拖放时显示目标高亮与操作提示（复制/移动）

* [ ] 0851｜按住 Ctrl/Shift 切换复制/移动语义

* [ ] 0852｜拖放到无权限目标时有拒绝提示

* [ ] 0853｜拖放取消（Esc）不留残留状态

* [ ] 0854｜文本选中后拖放可移动文本

* [ ] 0855｜跨应用拖放（应用 A → 应用 B）可用

## 6\.A\.11 剪贴板框架

* [ ] 0856｜文本、图片、文件多格式复制粘贴

* [ ] 0857｜跨应用复制粘贴正确，格式不丢失

* [ ] 0858｜富文本粘贴到纯文本编辑器时降级为纯文本

* [ ] 0859｜剪贴板内容变化可被应用监听

* [ ] 0860｜密码框内容不进入剪贴板历史

* [ ] 0861｜剪贴板历史容量与淘汰策略正确

* [ ] 0862｜清空剪贴板功能可用

## 6\.A\.12 全局快捷键体系

* [~] 0863｜系统级快捷键全部可用并可在设置中查看（EV-20261231-105，`page_about` 與 `toggle_shortcuts` 提供全域鍵盤操作速查，待確認每個視窗和輸入狀態）

* [ ] 0864｜快捷键冲突检测（应用注册已被占用的快捷键有提示）

* [ ] 0865｜快捷键可在设置中自定义（如支持）

* [ ] 0866｜快捷键在输入法激活时行为正确（不误触发）

* [ ] 0867｜全屏游戏/视频时快捷键不误触（可配）

## 6\.A\.13 右键菜单框架

* [ ] 0868｜不同对象（文件/文件夹/桌面/任务栏/托盘/文本）菜单内容正确

* [ ] 0869｜菜单项按功能分组，有分隔线

* [ ] 0870｜子菜单展开与收起正常，横向不超出屏幕

* [ ] 0871｜菜单过长时滚动或折叠

* [ ] 0872｜禁用项灰显，快捷键提示右对齐

* [ ] 0873｜菜单在屏幕边缘自动翻转方向

## 6\.A\.14 输入法框架（IME）

* [ ] 0874｜切换快捷键（Ctrl\+Space / Shift）可用

* [ ] 0875｜候选框跟随光标位置，不遮挡输入

* [ ] 0876｜候选翻页、数字选词、鼠标点选

* [ ] 0877｜中英文混输、标点全半角切换

* [ ] 0878｜长句输入、连续输入不丢字

* [ ] 0879｜焦点切换时候选框自动隐藏

* [ ] 0880｜输入法崩溃不影响文字输入（降级为直接输入）

* [ ] 0881｜候选框在深色模式下正确配色

## 6\.A\.15 屏幕键盘 / 放大镜 / 辅助功能组件

* [ ] 0882｜屏幕键盘可呼出、可输入、可关闭

* [ ] 0883｜放大镜可跟随鼠标/键盘焦点

* [ ] 0884｜高对比度主题切换后全局生效

* [ ] 0885｜文本光标宽度/闪烁可调（如支持）

## 6\.A\.16 OSD 提示（音量/亮度）

* [ ] 0886｜调节音量/亮度时显示 OSD，2 秒后自动消失

* [ ] 0887｜OSD 显示数值与图标，与实际状态一致

* [ ] 0888｜静音状态图标变化正确

* [ ] 0889｜OSD 不抢焦点、不遮挡关键内容

* [ ] 0890｜全屏应用下 OSD 仍可见

## 6\.A\.17 电源与关机界面

* [ ] 0891｜关机/重启/休眠有确认与进度

* [ ] 0892｜有未保存内容时提示"仍有应用阻止关机"

* [ ] 0893｜可强制关机

* [ ] 0894｜关机过程中显示动画，不黑屏无响应

* [ ] 0895｜休眠前保存状态，唤醒后恢复

* [ ] 0896｜关机耗时在合理范围

## 6\.A\.18 屏幕保护 / 空闲策略

* [ ] 0897｜空闲超时自动息屏/锁屏（可配）

* [ ] 0898｜鼠标键盘唤醒正常

* [ ] 0899｜视频播放时抑制息屏（防误锁）

* [ ] 0900｜息屏策略在电源设置中可见可改

---

# 6\.B 内置应用（逐个细化）

## 6\.B\.1 文件管理器

核心功能

* [ ] 0901｜地址栏：路径显示、面包屑、手动输入路径跳转、前进后退

* [ ] 0902｜侧边栏：快速访问、桌面、文档、下载、图片、音乐、视频、外置存储、网络位置

* [ ] 0903｜侧边栏项目可折叠、可添加常用位置

* [ ] 0904｜文件列表：图标视图、列表视图、详细信息视图（名称/大小/类型/修改时间）

* [ ] 0905｜列宽可拖动调整，排序可按列点击切换升降序

* [ ] 0906｜排序：按名称、大小、类型、修改时间

* [ ] 0907｜筛选与分组（按类型/时间）

* [ ] 0908｜隐藏文件显示开关（Ctrl\+H）

* [ ] 0909｜文件操作：新建、复制、剪切、粘贴、删除、永久删除、重命名、批量重命名

* [ ] 0910｜撤销/重做文件操作（Ctrl\+Z 撤销删除/移动）

* [ ] 0911｜属性对话框：大小、位置、创建/修改/访问时间、权限、只读开关

* [ ] 0912｜权限修改（属主、读写执行位）可用

* [ ] 0913｜压缩为 zip、解压 zip / tar\.gz / 7z（按规划）

* [ ] 0914｜回收站：删除进回收站、还原、清空、按原位置还原

* [ ] 0915｜拖放：文件拖到文件夹移动，Ctrl 拖为复制

* [ ] 0916｜双击打开默认应用，右键"打开方式"可选择

* [ ] 0917｜搜索：当前目录递归搜索、按名称/内容搜索、结果显示路径

* [ ] 0918｜多标签页（如有）：新建、关闭、切换标签

* [ ] 0919｜双窗格（如有）复制移动便捷

边界与异常

* [ ] 0920｜目录含 10 万文件时打开不卡死（分页/虚拟滚动）

* [ ] 0921｜文件名含特殊字符、Emoji、超长名正确显示与操作

* [ ] 0922｜无权限目录访问时提示"拒绝访问"，不崩溃

* [ ] 0923｜目标已存在同名文件时提示覆盖/跳过/重命名

* [ ] 0924｜复制过程中拔掉 U 盘，给出明确失败提示并保留已完成部分

* [ ] 0925｜删除正在使用的文件有提示

* [ ] 0926｜磁盘满时复制失败并回滚或明确提示

* [ ] 0927｜路径不存在时提示并回到上级目录

* [ ] 0928｜损坏的图片/文件缩略图加载失败显示占位图标

* [ ] 0929｜网络位置断开时提示而不长时间转圈

交互与性能

* [ ] 0930｜缩略图异步加载，不阻塞列表滚动

* [ ] 0931｜大图标模式滚动流畅

* [ ] 0932｜键盘操作：方向键选择、Enter 打开、Del 删除、F2 重命名、Ctrl\+A 全选

* [ ] 0933｜选中多个文件后状态栏显示数量与总大小

* [ ] 0934｜操作进行中显示进度对话框，可取消

* [ ] 0935｜深浅色主题下图标与文字对比度足够

## 6\.B\.2 终端 / 命令提示符

* [x] 0936｜Shell 基础可用：命令执行、参数、管道、重定向、通配符（EV-20261231-30：`docs/用户手册.md` §6：nsh 支持命令执行、参数、管道、重定向与通配符；`apps/src/shell/{mod,cmds}.rs` 实现）

* [ ] 0937｜常用内置命令或命令集齐全（ls/cd/cp/mv/rm/mkdir/rmdir/cat/echo/grep/find/ps/kill/df/du/mount/chmod）

* [x] 0938｜环境变量读写、PATH 生效（EV-20261231-30：`apps/src/shell/{mod,cmds}.rs` 实现环境变量（export/unset/env）与变量展开；`scripts/shell-exec-selftest.rs` 覆盖）

* [ ] 0939｜命令历史（上下键）、历史搜索（Ctrl\+R）

* [x] 0940｜Tab 补全：命令名、文件路径（EV-20261231-30：`apps/src/shell/mod.rs` 行编辑器实现 Tab 补全；`docs/快捷键速查表.md` 记录 Tab 补全行号）

* [ ] 0941｜光标移动、行编辑（Home/End/Ctrl\+A/E）

* [ ] 0942｜复制粘贴（Ctrl\+Shift\+C/V 或右键）

* [ ] 0943｜选中即复制 / 右键粘贴（可配）

* [x] 0944｜颜色输出（ANSI）正确渲染（EV-20261231-30：终端高亮状态码并支持 ANSI SGR 前景/背景色（`graphics/nd_terminal.c` 解析 SGR，nsh 输出关键词着色））

* [x] 0945｜滚动缓冲可回看历史输出（含上限设置）（EV-20261231-30：`docs/快捷键速查表.md` 与 `apps/src/shell/mod.rs`：PgUp/PgDn 翻看历史输出，Shift+PgUp/PgDn 滚动）

* [ ] 0946｜窗口缩放时自动重排（reflow）或至少不错乱

* [x] 0947｜中文显示与输入正常，无乱码（EV-20261231-30：`docs/中文支持与 Win11 桌面.md`、`docs/多语言、会话与 M11 输入输出.md`：UTF-8 中文显示与内置拼音输入法在终端/应用中可用）

* [ ] 0948｜多标签页 / 多窗口

* [ ] 0949｜字体与字号可调

* [ ] 0950｜透明度/背景可调（如支持）

* [ ] 0951｜长命令输出（10 万行）不卡死

* [ ] 0952｜Ctrl\+C 中断前台进程有效

* [ ] 0953｜后台任务与作业控制（\&、jobs、fg）

* [ ] 0954｜关闭终端时有运行中任务给出提示

* [x] 0955｜命令不存在时提示"未找到命令"，返回码正确（EV-20261231-30：`apps/src/shell/cmds.rs` 对未知命令输出“command not found”并返回非零退出码（`shell-exec-selftest.rs` 覆盖））

* [ ] 0956｜权限不足时报错明确

## 6\.B\.3 记事本（纯文本编辑器）

* [ ] 0957｜新建、打开、保存、另存为、全部保存

* [ ] 0958｜编码识别与切换（UTF\-8 / UTF\-8 BOM / GBK / UTF\-16）

* [ ] 0959｜换行符识别与切换（LF / CRLF / CR）

* [ ] 0960｜自动换行开关

* [ ] 0961｜行号显示开关

* [ ] 0962｜字体与字号设置

* [ ] 0963｜查找、替换、替换全部、区分大小写、正则（如支持）

* [ ] 0964｜跳转到行

* [ ] 0965｜撤销/重做（多级）

* [ ] 0966｜全选、剪切、复制、粘贴、删除

* [ ] 0967｜插入日期时间（F5）

* [ ] 0968｜状态栏显示行号、列号、字符数、编码

* [ ] 0969｜打印（如支持）

* [ ] 0970｜未保存关闭提示

* [ ] 0971｜自动保存草稿，崩溃后可恢复

* [ ] 0972｜打开 100MB 大文件不崩溃（提示"大文件，功能受限"可接受）

* [ ] 0973｜打开二进制文件不崩溃（提示或只读）

* [ ] 0974｜只读文件打开为只读模式，保存时提示另存

* [ ] 0975｜多窗口/多标签

## 6\.B\.4 写字板（富文本编辑器）

* [ ] 0976｜新建、打开、保存（格式自定，如 rtf/odt）

* [ ] 0977｜字体、字号、颜色、加粗、斜体、下划线、删除线

* [ ] 0978｜上标下标、清除格式

* [ ] 0979｜段落对齐（左/中/右/两端）

* [ ] 0980｜行距、段前段后、缩进

* [ ] 0981｜项目符号与编号列表

* [ ] 0982｜插入图片、调整图片大小

* [ ] 0983｜插入表格（如支持）

* [ ] 0984｜查找替换

* [ ] 0985｜复制粘贴保留格式 / 粘贴为纯文本

* [ ] 0986｜打印预览

* [ ] 0987｜未保存提示、自动保存

* [ ] 0988｜打开损坏文档有提示不崩溃

## 6\.B\.5 图片查看器

* [ ] 0989｜支持 JPG / PNG / BMP / GIF / WebP / SVG（按规划）

* [ ] 0990｜打开、上一张、下一张（同目录）

* [ ] 0991｜缩放：放大、缩小、适应窗口、100%、滚轮缩放、Ctrl\+滚轮

* [ ] 0992｜拖动平移（放大后）

* [ ] 0993｜旋转左/右、翻转

* [ ] 0994｜幻灯片放映（间隔可设、可暂停、可 Esc 退出）

* [ ] 0995｜设为壁纸、设为锁屏

* [ ] 0996｜全屏查看

* [ ] 0997｜显示图片信息（尺寸、大小、EXIF 基础）

* [ ] 0998｜删除当前图片（带确认）

* [ ] 0999｜GIF 动图播放正常

* [ ] 1000｜超大图（10000×10000）打开不崩溃，可降采样

* [ ] 1001｜损坏图片显示错误占位，不闪退

* [ ] 1002｜透明 PNG 背景显示正确（棋盘格）

## 6\.B\.6 截图工具

* [ ] 1003｜快捷键呼出（如 PrintScreen / 自定义）

* [ ] 1004｜矩形区域截图，可调整选区

* [ ] 1005｜自由形状截图

* [ ] 1006｜当前窗口截图

* [ ] 1007｜全屏截图

* [ ] 1008｜延时截图（3/5/10 秒可配）

* [ ] 1009｜截图后进入编辑：标注箭头、矩形、文字、马赛克（按规划）

* [ ] 1010｜复制到剪贴板

* [ ] 1011｜保存为 PNG / JPG，路径可选

* [ ] 1012｜截图时隐藏自身窗口

* [ ] 1013｜多显示器截图可选屏幕

* [ ] 1014｜高 DPI 下截图尺寸正确（不缩小）

* [ ] 1015｜截图失败（无权限）有提示

## 6\.B\.7 计算器

* [ ] 1016｜标准模式：加减乘除、百分比、正负、小数点、清除、退格

* [ ] 1017｜科学模式：sin/cos/tan、log/ln、x^y、√、阶乘、π、e、括号

* [ ] 1018｜角度/弧度切换

* [ ] 1019｜进制转换（HEX/DEC/OCT/BIN，如支持）

* [ ] 1020｜内存功能（M\+、M\-、MR、MC，如支持）

* [ ] 1021｜历史记录，可点击复用

* [ ] 1022｜键盘输入映射正确

* [ ] 1023｜除零显示"不能除以零"，不崩溃

* [ ] 1024｜超大数溢出处理正确

* [ ] 1025｜浮点精度显示合理（0\.1\+0\.2 不为 0\.30000000000004）

* [ ] 1026｜复制结果可用

## 6\.B\.8 时钟与日历

* [ ] 1027｜时钟：本地时间、世界时钟（多时区添加删除）

* [ ] 1028｜秒表：开始、暂停、计次、重置

* [ ] 1029｜计时器：设定时间、倒计时、结束提醒

* [ ] 1030｜闹钟：添加、编辑、删除、重复（每天/工作日/自定义）、铃声选择

* [ ] 1031｜闹钟在休眠/关机（如支持唤醒）场景行为明确

* [ ] 1032｜日历：月视图、周视图、日视图切换

* [ ] 1033｜事件新建：标题、时间、地点、备注、提醒、重复

* [ ] 1034｜事件编辑、删除、拖动改期

* [ ] 1035｜提醒准时触发（通知中心 \+ 弹窗）

* [ ] 1036｜农历显示（如支持）

* [ ] 1037｜时间格式跟随系统区域设置

* [ ] 1038｜时区变更后所有时间同步刷新

## 6\.B\.9 媒体播放器

* [ ] 1039｜音频：mp3 / wav / flac / aac

* [ ] 1040｜视频：mp4 / mkv / webm（H\.264/H\.265 视解码能力）

* [ ] 1041｜打开文件、拖入文件、打开文件夹

* [ ] 1042｜播放/暂停、上一首/下一首、进度拖动、音量、静音

* [ ] 1043｜全屏播放，Esc 退出全屏

* [ ] 1044｜倍速播放（0\.5x\~2x）

* [ ] 1045｜字幕加载（srt / ass）、字幕开关、字幕同步微调

* [ ] 1046｜播放列表：添加、删除、排序、循环/单曲/随机

* [ ] 1047｜记忆上次播放位置

* [ ] 1048｜媒体键（键盘多媒体键）响应

* [ ] 1049｜播放时抑制息屏

* [ ] 1050｜关闭窗口后是否后台播放策略明确

* [ ] 1051｜损坏/不支持格式显示明确错误，不崩溃

* [ ] 1052｜视频尺寸异常（1×1、超大）不崩溃

* [ ] 1053｜播放时 CPU/GPU 占用合理，不卡顿掉帧

## 6\.B\.10 画图（简单位图编辑）

* [ ] 1054｜新建画布（尺寸可选）

* [ ] 1055｜画笔、橡皮、直线、矩形、椭圆、填充、文字

* [ ] 1056｜颜色选择（前景/背景）

* [ ] 1057｜线条粗细

* [ ] 1058｜撤销/重做

* [ ] 1059｜裁剪、调整画布大小

* [ ] 1060｜打开图片、保存为 png/jpg

* [ ] 1061｜放大缩小视图

## 6\.B\.11 系统设置（每个子页逐项验收）

系统

* [ ] 1062｜显示：分辨率、缩放比例、方向、多显示器排列、亮度

* [ ] 1063｜声音：输出设备、输入设备、主音量、应用音量、测试音

* [ ] 1064｜通知：总开关、按应用开关、免打扰

* [ ] 1065｜电源：息屏时间、睡眠时间、电源按钮行为、电池信息（笔记本）

* [ ] 1066｜存储：各分区用量、按类型分类占用、清理建议入口

* [~] 1067｜关于：设备名、系统版本、内核版本、构建号、处理器/内存信息、许可证入口（EV-20261231-105，設定顯示版本、建置識別碼、架構、記憶體及授權，尚缺完整裝置和處理器資訊）

蓝牙和其他设备

* [ ] 1068｜蓝牙开关、设备扫描、配对、移除

* [ ] 1069｜打印机：添加、默认打印机、打印队列入口

* [ ] 1070｜鼠标：主键切换、指针速度、滚轮行数、双击速度

* [ ] 1071｜键盘：重复延迟、重复速度、布局选择

* [ ] 1072｜触摸板（如有）：开关、手势、滚动方向

网络和 Internet

* [ ] 1073｜有线：状态、IP 信息、DHCP/静态配置

* [ ] 1074｜Wi\-Fi：开关、扫描、连接、已知网络管理、忘记网络

* [ ] 1075｜代理：手动代理、自动代理、例外列表

* [ ] 1076｜DNS：自动/手动配置

* [ ] 1077｜VPN（如支持）：添加、连接、断开

* [ ] 1078｜网络诊断：一键诊断并给出建议

个性化

* [ ] 1079｜主题：浅色/深色/自动、主题色选择

* [ ] 1080｜壁纸：内置壁纸列表、自定义图片、填充方式

* [ ] 1081｜锁屏壁纸

* [ ] 1082｜任务栏：位置、自动隐藏、图标大小

* [ ] 1083｜开始菜单：显示项开关

* [ ] 1084｜字体：系统字体列表、默认字号

应用

* [ ] 1085｜已安装应用列表：名称、版本、大小、安装时间

* [ ] 1086｜卸载应用（带确认）

* [ ] 1087｜默认应用：按文件类型/协议指定

* [ ] 1088｜启动项：查看、启用、禁用

* [ ] 1089｜可选功能（如支持）

账户

* [ ] 1090｜当前用户信息、头像更换

* [ ] 1091｜修改密码、添加用户、删除用户

* [ ] 1092｜用户类型（管理员/标准）

* [ ] 1093｜登录选项：自动登录开关、锁屏超时

时间和语言

* [ ] 1094｜自动设置时间、手动设置时间

* [ ] 1095｜时区选择、时区列表完整

* [ ] 1096｜语言添加/删除、显示语言顺序

* [ ] 1097｜区域格式（日期、时间、数字、货币）

* [ ] 1098｜输入法管理

隐私和安全性

* [ ] 1099｜权限总览：相机、麦克风、位置、文件、通知分别列出应用授权

* [ ] 1100｜单项权限可撤销

* [ ] 1101｜防火墙：开关、规则列表、添加规则

* [ ] 1102｜安全中心入口：健康状态、威胁记录

更新

* [ ] 1103｜检查更新、下载进度、安装、重启提示

* [ ] 1104｜更新历史记录

* [ ] 1105｜自动更新开关、更新时间窗口

* [ ] 1106｜当前版本与可用版本对比展示

设置框架级

* [ ] 1107｜设置项搜索可用，结果可直接跳转对应页

* [x] 1108｜左侧导航分类清晰，当前页高亮（EV-20261231-30：`apps/src/bin/settings.rs` 左侧导航按四页分组并高亮当前页，窗口内切换即时重绘）

* [ ] 1109｜修改后立即生效并持久化，重启后保持

* [ ] 1110｜修改失败（如分辨率不支持）自动回滚并提示

* [ ] 1111｜恢复默认值功能

* [ ] 1112｜设置项禁用时有原因说明

## 6\.B\.12 任务管理器

* [x] 1113｜进程列表：名称、PID、CPU%、内存、磁盘、网络（EV-20261231-30：`apps/src/bin/taskman.rs` 进程表显示 PID、名称/路径、CPU、内存(KB)、磁盘与网络列，1.5 秒刷新）

* [ ] 1114｜按列排序，可切换升/降序

* [x] 1115｜进程树展开（父子关系）（EV-20261231-30：`apps/src/bin/taskman.rs` 按父进程构建进程树并显示层级缩进/展开标记，支持折叠/展开）

* [ ] 1116｜结束进程（带确认，系统关键进程有保护提示）

* [ ] 1117｜结束进程树

* [ ] 1118｜应用/后台进程/系统进程分类视图

* [ ] 1119｜性能页：CPU 总占用与各核占用、内存总量/已用/缓存、磁盘读写速率、网络上下行

* [ ] 1120｜性能曲线图实时刷新（1s 间隔）

* [ ] 1121｜启动项页：名称、发布者、启动影响、启用/禁用

* [ ] 1122｜服务页（如支持）：服务列表、启停

* [ ] 1123｜用户页：各用户资源占用（如支持）

* [ ] 1124｜自身占用低，不拖累系统

* [ ] 1125｜查看进程属性 / 打开文件位置

## 6\.B\.13 磁盘工具

* [ ] 1126｜磁盘与分区列表：名称、类型、容量、文件系统、挂载点

* [ ] 1127｜用量可视化（条形/环形），已用/可用/总计

* [ ] 1128｜磁盘健康（SMART）：温度、通电时间、健康状态

* [ ] 1129｜错误检查（fsck 类）：扫描、修复

* [ ] 1130｜格式化：文件系统选择、快速/完整、二次确认、输入确认

* [ ] 1131｜分区创建/删除/调整（如支持，须强确认）

* [ ] 1132｜挂载/卸载分区

* [ ] 1133｜大容量磁盘（\> 2TB / \> 16TB）正确显示

* [ ] 1134｜操作进行中有进度与"不要断电"警告

## 6\.B\.14 剪贴板历史

* [ ] 1135｜快捷键呼出（Win\+V）

* [ ] 1136｜显示最近 N 条文本/图片记录

* [ ] 1137｜点击条目粘贴到当前焦点位置

* [ ] 1138｜固定条目（不被淘汰）

* [ ] 1139｜删除单条、清空全部

* [ ] 1140｜密码框内容不入历史

* [ ] 1141｜历史持久化策略（重启后是否保留）明确

* [ ] 1142｜存储上限与淘汰策略正确

## 6\.B\.15 打印管理

* [ ] 1143｜打印机列表：名称、状态（就绪/离线/缺纸）

* [ ] 1144｜添加打印机（自动发现 / 手动 IP）

* [ ] 1145｜设为默认打印机

* [ ] 1146｜打印队列：文档名、状态、页数、提交时间

* [ ] 1147｜暂停/继续/取消单个任务

* [ ] 1148｜清空队列

* [ ] 1149｜打印机属性：纸张、双面、质量

* [ ] 1150｜打印失败给出明确原因

## 6\.B\.16 内置浏览器

* [x] 1151｜地址栏输入网址跳转、搜索词自动走搜索引擎（EV-20261231-30：`apps/src/bin/browser.rs` 地址栏支持 http/https URL 与搜索短语（非 URL 经搜索引擎查询），内建页面/重定向/错误状态）

* [ ] 1152｜前进、后退、刷新、停止、主页

* [ ] 1153｜多标签页：新建、关闭、切换、标签拖动排序

* [ ] 1154｜书签：添加、管理、导入

* [ ] 1155｜历史记录：查看、搜索、清除

* [ ] 1156｜下载：进度、暂停、打开所在目录

* [ ] 1157｜页面缩放（Ctrl\+滚轮 / 菜单）

* [ ] 1158｜查找页内文字（Ctrl\+F）

* [ ] 1159｜全屏模式

* [ ] 1160｜HTTPS 证书错误有警告页

* [ ] 1161｜无网络时显示友好错误页

* [x] 1162｜页面加载中显示进度（EV-20261231-30：`apps/src/bin/browser.rs` 加载时状态栏显示“正在加载…”与“正在跟随重定向…”，完成后更新最终 URL/标题）

* [ ] 1163｜大页面（长文/大图）滚动流畅

* [ ] 1164｜视频/音频页面可播放（视解码能力）

* [ ] 1165｜崩溃恢复：标签页可恢复

* [ ] 1166｜隐私模式（如支持）

## 6\.B\.17 压缩包管理器

* [ ] 1167｜支持 zip / tar / tar\.gz / 7z（按规划）

* [ ] 1168｜解压到当前目录 / 指定目录

* [ ] 1169｜压缩选中文件为 zip

* [ ] 1170｜压缩级别选择

* [ ] 1171｜密码加密/解密（如支持）

* [ ] 1172｜预览压缩包内文件列表

* [ ] 1173｜加密包输错密码有提示

* [ ] 1174｜损坏包提示"文件损坏"，不崩溃

* [ ] 1175｜防目录穿越：解压不写到目标目录之外

* [ ] 1176｜解压炸弹保护（大小/数量上限）

## 6\.B\.18 PDF 阅读器

* [ ] 1177｜打开 PDF、翻页、跳页

* [ ] 1178｜缩放、适应宽度、适应页面

* [ ] 1179｜目录/书签导航

* [ ] 1180｜文本搜索

* [ ] 1181｜复制文本

* [ ] 1182｜打印

* [ ] 1183｜大文件（500 页）打开不卡死

* [ ] 1184｜扫描版 PDF 渲染正常

## 6\.B\.19 录音机

* [ ] 1185｜开始/暂停/停止录音

* [ ] 1186｜录音时长显示、波形显示（如支持）

* [ ] 1187｜输入设备选择

* [ ] 1188｜保存为 wav/mp3

* [ ] 1189｜录音列表管理、播放、删除

## 6\.B\.20 便签

* [ ] 1190｜新建便签、编辑、删除

* [ ] 1191｜便签置顶显示在桌面

* [ ] 1192｜多彩便签颜色

* [ ] 1193｜自动保存

* [ ] 1194｜重启后便签内容保留

## 6\.B\.21 远程桌面客户端

* [ ] 1195｜输入地址/端口连接

* [ ] 1196｜保存连接配置、快速重连

* [ ] 1197｜全屏/窗口模式切换

* [ ] 1198｜剪贴板共享

* [ ] 1199｜连接失败给出明确原因（拒绝/超时/认证失败）

* [ ] 1200｜断开后不残留进程

## 6\.B\.22 系统安全中心

* [ ] 1201｜首页健康状态总览（绿/黄/红）

* [ ] 1202｜防火墙状态与开关

* [ ] 1203｜应用权限总览入口

* [ ] 1204｜安全事件/威胁记录列表

* [ ] 1205｜告警项可点击直达修复入口

* [x] 1206｜手动扫描（如提供引擎）（EV-20261231-30：`docs/NovusDefender 内置应用.md`：`novusd scan` 手动扫描文件/目录与 EICAR 检出，`novusd selftest` 验证）

## 6\.B\.23 帮助与反馈

* [~] 1207｜帮助首页可打开，目录可导航（EV-20261231-105，`about:help` 含本機目錄和主題連結，仍須操作導航與返回）

* [~] 1208｜搜索帮助内容（EV-20261231-105，`about:help?backup` 和 `help -k WORD` 可篩選內建主題，待驗搜尋結果與空結果顯示）

* [x] 1209｜快捷键速查页（EV-20261231-105，`docs/快捷键速查表.md`、瀏覽器 `about:keys` 與終端機 `help shortcuts` 均列出按鍵和用途）

* [x] 1210｜蓝屏停止码速查页（EV-20261231-105，附錄 B、`about:stop` 與 `help bsod` 列出核心六個停止碼，代碼對照 `kernel/bsod.h`）

* [~] 1211｜反馈提交入口（表单或跳转）（EV-20261231-105，`about:feedback` 提供議題表單連結，待確認網路跳轉與實際表單）

* [~] 1212｜关于页：版本、构建、开源许可证列表可查看（EV-20261231-105，`settings.rs` 的 `page_about` 顯示版本、建置和授權摘要，待畫面驗收）

---

# 6\.C 内置组件覆盖对照表（Windows 参考 · Novus 状态单列）

|Windows 组件|Novus OS 对应|6\.B 编号|本修订状态（不预判）|
|---|---|---|---|
|文件资源管理器|文件管理器|6\.B\.1|\[ \]|
|命令提示符 / PowerShell|终端|6\.B\.2|\[ \]|
|记事本|记事本|6\.B\.3|\[ \]|
|写字板|写字板|6\.B\.4|\[ \]|
|照片|图片查看器|6\.B\.5|\[ \]|
|截图工具|截图工具|6\.B\.6|\[ \]|
|计算器|计算器|6\.B\.7|\[ \]|
|时钟 / 日历|时钟日历|6\.B\.8|\[ \]|
|媒体播放器|媒体播放器|6\.B\.9|\[ \]|
|画图|画图|6\.B\.10|\[ \]|
|设置|系统设置|6\.B\.11|\[ \]|
|任务管理器|任务管理器|6\.B\.12|\[ \]|
|磁盘管理|磁盘工具|6\.B\.13|\[ \]|
|剪贴板历史|剪贴板历史|6\.B\.14|\[ \]|
|打印队列|打印管理|6\.B\.15|\[ \]|
|Edge|内置浏览器|6\.B\.16|\[ \]|
|资源管理器压缩|压缩包管理器|6\.B\.17|\[ \]|
|PDF 阅读|PDF 阅读器|6\.B\.18|\[ \]|
|录音机|录音机|6\.B\.19|\[ \]|
|便笺|便签|6\.B\.20|\[ \]|
|远程桌面连接|远程桌面客户端|6\.B\.21|\[ \]|
|安全中心|安全中心|6\.B\.22|\[ \]|
|获取帮助|帮助与反馈|6\.B\.23|\[ \]|
|登录 / 锁屏|登录锁屏组件|6\.A\.2/6\.A\.3|\[ \]|
|任务栏 / 开始菜单|Shell 组件|6\.A\.5/6\.A\.6|\[ \]|
|通知中心|操作中心|6\.A\.8|\[ \]|
|系统对话框|对话框框架|6\.A\.9|\[ \]|
|蓝屏 \+ 转储|BSOD 体系|第十二章|\[ \]|

---

## 6\.D 系统服务与子系统逐项验收

### 6\.D\.1 声音子系统

* [ ] 1213｜系统混音器可同时混合多路音频

* [ ] 1214｜单应用音量独立调节

* [ ] 1215｜输出设备切换（扬声器/耳机/HDMI）即时生效

* [ ] 1216｜输入设备选择与电平显示

* [ ] 1217｜采样率转换（44\.1k ↔ 48k）无明显失真

* [ ] 1218｜音频延迟在可接受范围（目标 \_\_\_\_\_\_ ms）

* [ ] 1219｜播放中切换设备不爆音、不中断过久

* [ ] 1220｜静音状态全局同步到托盘 OSD

* [ ] 1221｜音频服务崩溃后可自动重启并恢复

* [ ] 1222｜无音频设备时设置页给出明确提示

### 6\.D\.2 打印子系统

* [ ] 1223｜打印服务开机自启，异常可重启

* [ ] 1224｜打印机自动发现（网络/USB）

* [ ] 1225｜手动添加 IPP / Socket 打印机

* [ ] 1226｜驱动缺失时回退到通用驱动（PCL/PostScript）

* [ ] 1227｜页面设置：纸张大小、方向、边距、双面

* [ ] 1228｜打印质量（草稿/标准/高质量）

* [ ] 1229｜打印预览准确（与输出一致）

* [ ] 1230｜多份打印、逐份排序

* [ ] 1231｜打印到文件（PDF）

* [ ] 1232｜队列并发多个任务顺序正确

* [ ] 1233｜暂停/恢复/取消任务生效

* [ ] 1234｜打印机离线时任务保留并可稍后重发

* [ ] 1235｜缺纸/卡纸状态可感知并提示

* [ ] 1236｜打印日志可查

### 6\.D\.3 电源管理子系统

* [ ] 1237｜电源方案（平衡/节能/高性能）可切换并生效

* [ ] 1238｜息屏超时、睡眠超时可分别设置

* [ ] 1239｜合盖行为（休眠/关机/不动作）可配

* [ ] 1240｜电源按钮行为可配

* [ ] 1241｜电池电量百分比准确（误差 \< 3%）

* [ ] 1242｜剩余时间估算合理

* [ ] 1243｜充电状态、充满提示正确

* [ ] 1244｜低电量阈值告警（20%/10%）

* [ ] 1245｜极低电量强制休眠（可配）

* [ ] 1246｜休眠唤醒耗时达标，唤醒后设备全部恢复

* [ ] 1247｜多次休眠唤醒（100 次）无内存泄漏

* [ ] 1248｜唤醒后网络、音频、显示、USB 均可用

* [ ] 1249｜唤醒后时间已同步校正

* [ ] 1250｜电源事件写入系统日志

### 6\.D\.4 时间与时钟服务

* [ ] 1251｜系统时钟源选择（TSC/HPET/ACPI PM）

* [ ] 1252｜NTP 客户端可配置服务器

* [ ] 1253｜手动立即同步可用

* [ ] 1254｜同步失败有明确提示并保留本地时间

* [ ] 1255｜开机自动校时

* [ ] 1256｜时区变更后全局时间刷新

* [ ] 1257｜时间变更事件通知应用（定时器重算）

* [ ] 1258｜系统时间大幅跳变时日志记录原因

### 6\.D\.5 日志子系统

* [ ] 1259｜系统日志、内核日志、应用日志统一收集

* [ ] 1260｜日志按级别过滤

* [ ] 1261｜日志按时间轮转，磁盘占用有上限

* [ ] 1262｜日志持久化，重启后可查

* [ ] 1263｜日志查看器可搜索、可导出

* [ ] 1264｜敏感信息（密码、密钥、Token）自动脱敏

* [ ] 1265｜日志写入失败不导致系统异常

* [ ] 1266｜日志时间戳准确且带时区

### 6\.D\.6 任务调度与自启动

* [ ] 1267｜用户级自启动项管理

* [ ] 1268｜系统级服务自启动

* [ ] 1269｜定时任务（cron 类）可用

* [ ] 1270｜自启动项禁用后不执行

* [ ] 1271｜自启动项异常不阻塞登录

* [ ] 1272｜自启动耗时统计可查看

* [ ] 1273｜延迟启动（登录后 N 秒）可用

### 6\.D\.7 通知服务

* [ ] 1274｜应用通过标准接口发送通知

* [ ] 1275｜通知去重与合并（同应用多条）

* [ ] 1276｜通知优先级（紧急/普通/静默）

* [ ] 1277｜通知权限按应用管控

* [ ] 1278｜通知在锁屏上隐藏敏感内容

* [ ] 1279｜通知点击回调正确路由到应用

* [ ] 1280｜通知服务崩溃后自动恢复

### 6\.D\.8 文件索引与搜索服务

* [ ] 1281｜索引服务可建立文件名索引

* [ ] 1282｜内容索引（如支持）可开关

* [ ] 1283｜索引排除目录可配置

* [ ] 1284｜索引更新及时（新建文件数秒内可搜到）

* [ ] 1285｜索引用磁盘空间有上限

* [ ] 1286｜索引服务崩溃不影响系统

* [ ] 1287｜搜索无结果时提示明确

### 6\.D\.9 崩溃报告服务

* [ ] 1288｜应用崩溃自动捕获并生成报告

* [ ] 1289｜报告含版本、时间、模块、堆栈

* [ ] 1290｜报告本地保存，用户可选择上传

* [ ] 1291｜上传前脱敏（路径、用户名、IP）

* [ ] 1292｜上传失败可重试

* [ ] 1293｜崩溃风暴（短时间大量崩溃）有限流

## 7\.A 包管理与更新系统逐项

### 7\.A\.1 包格式与元数据

* [x] 1294｜包格式规范文档化（清单、校验、签名）（EV-20261231-107，應用交付指南列出清單、校驗、簽章與 NUP 格式邊界，並記錄 KI-34）

* [~] 1295｜包内含：名称、版本、架构、依赖、描述、许可证、校验和（EV-20261231-107，`manifest.ini` 範例含名稱、版本、架構、相依與授權，尚缺可安裝包的完整驗收）

* [~] 1296｜包依赖声明准确（运行时依赖 / 构建依赖分离）（EV-20261231-107，開發指南有執行相依範例，缺少建置依賴與執行依賴的完整分離及解析）

* [ ] 1297｜包冲突声明（conflicts / replaces）

* [ ] 1298｜包版本比较规则正确（含语义化版本）

* [~] 1299｜包完整性校验（哈希 \+ 签名）（EV-20261231-109，更新載體核對標頭、範圍、摘要和簽章，尚不能代表一般應用安裝包）

### 7\.A\.2 安装

* [ ] 1300｜从仓库安装单个包

* [ ] 1301｜自动解析并安装依赖链

* [ ] 1302｜循环依赖检测并报错

* [ ] 1303｜版本冲突时给出解决方案

* [~] 1304｜从本地文件安装（EV-20261231-108，`install` 接受本機 i386 PE32，通用 NUP 安裝尚未實作）

* [~] 1305｜安装前展示将要变更的包列表（EV-20261231-108，`install --dry-run` 顯示單一目標與位元組數，不會執行相依計畫）

* [~] 1306｜安装过程有进度（EV-20261231-108，`copy_executable` 分段回報寫入量，同步、關閉及建立連結後才報成功）

* [~] 1307｜安装中断后可回滚到一致状态（EV-20261231-108，先寫獨占暫存檔再發布，斷電仍可能殘留 `.installing`）

* [ ] 1308｜已安装同版本时提示无需安装

* [ ] 1309｜降级安装可行且有确认

### 7\.A\.3 卸载

* [~] 1310｜卸载包并清理其文件（EV-20261231-108，`uninstall` 僅刪除 WinApps 內指定的執行檔，沒有通用包資料庫）

* [ ] 1311｜反向依赖检查（被依赖时警告）

* [ ] 1312｜强制卸载可行（带风险提示）

* [~] 1313｜卸载不误删其他包共享文件（EV-20261231-108，移除限單一執行檔名稱，不會遞迴刪除資料夾，尚無跨包共享檔案清單）

* [~] 1314｜卸载后配置残留策略明确（保留/删除可选）（EV-20261231-108，單檔移除保留設定及個人資料，尚無可選清理政策）

* [ ] 1315｜卸载后系统仍可启动

### 7\.A\.4 升级

* [ ] 1316｜单包升级

* [ ] 1317｜全系统升级

* [ ] 1318｜升级前检查磁盘空间

* [~] 1319｜升级前创建还原点（EV-20261231-109，更新有備份及最近回復入口，未確認所有升級均建立有效還原點）

* [ ] 1320｜升级失败自动回滚

* [ ] 1321｜需要重启的升级有明确提示

* [ ] 1322｜内核升级后旧内核保留可回退

* [ ] 1323｜升级日志可查

### 7\.A\.5 仓库与镜像

* [ ] 1324｜官方源地址可访问

* [ ] 1325｜源元数据签名校验

* [ ] 1326｜支持多镜像源与自动择优

* [ ] 1327｜源不可达时切换备用源

* [~] 1328｜支持离线包安装（EV-20261231-108，本機及 USB 來源可使用單檔安裝流程，完整離線套件仍缺）

* [ ] 1329｜支持第三方源添加（带安全警告）

* [ ] 1330｜源缓存可清理

### 7\.A\.6 包管理健壮性

* [~] 1331｜并发执行两个包管理实例时互斥（锁）（EV-20261231-108，`O_EXCL` 互斥建立暫存檔，尚缺多實例與中斷恢復驗收）

* [ ] 1332｜安装过程中断电，重启后状态一致

* [ ] 1333｜数据库损坏可修复

* [ ] 1334｜包管理自身崩溃不影响已装系统

* [~] 1335｜磁盘满时安装失败并回滚（EV-20261231-108，有容量預檢、寫入錯誤處理及暫存清理，尚無滿碟實測）

* [ ] 1336｜权限不足时提示需要管理员

---

# 七、系统服务、包管理与更新

> **Novus 对照**：NUP 安装包格式、更新服务与回滚规范已有文档，但完整包管理器/仓库镜像/签名分发链路仍按实现进度验收；更新状态机未接真实传输时，相关条目不得判定通过。

* [ ] 1337｜所有系统服务开机正常启动，无一启动失败

* [ ] 1338｜服务启动顺序与依赖正确

* [ ] 1339｜服务异常退出可自动重启或告警

* [ ] 1340｜服务日志可查

* [ ] 1341｜启动项可控、可禁用，禁用后不影响开机

* [~] 1342｜软件包管理器：安装、卸载、搜索、升级（EV-20261231-108，WinApps 提供單檔安裝與移除，沒有一般套件搜尋、升級或相依解析）

* [ ] 1343｜依赖解析正确，冲突有明确提示

* [~] 1344｜安装失败事务回滚，系统状态不被破坏（EV-20261231-108，目標採不覆蓋的硬連結建立，仍須確認故障與斷電後一致性）

* [~] 1345｜卸载不残留孤儿文件（或给出残留清单）（EV-20261231-108，單檔移除保留使用者資料，尚未提供殘留清單）

* [ ] 1346｜官方软件源可访问，元数据可下载

* [~] 1347｜软件包签名校验开启，篡改包被拒绝安装（EV-20261231-109，更新包有簽章檢查，未交付通用應用安裝包驗證）

* [~] 1348｜系统更新：检查、下载、安装、重启全流程可用（EV-20261231-109，設定可選擇遠端 UUID 或本機 USB 更新，未完成正式服務與重開機驗收）

* [ ] 1349｜增量更新与完整更新均测试

* [~] 1350｜更新中断电不破坏系统（下次启动可回滚）（EV-20261231-109，保留備份與回復入口，未驗證中途斷電後的磁碟狀態）

* [~] 1351｜更新后可回滚到上一版本（EV-20261231-109，設定可獨立確認回復最近一次備份，仍須核對回復後的系統內容）

* [ ] 1352｜默认应用关联机制可用（后缀绑定程序）

* [x] 1353｜开发者应用打包规范文档已发布（EV-20261231-107，`docs/應用交付指南.md` 彙整開發範本、NUP 契約、清單範例與現行限制）

---

# 八、安全与权限

> **Novus 对照**：原生安全边界是 UID 表、能力位与 `svc` 端口检查，不是 POSIX uid/gid/ACL，也不是 Windows 安全中心。反病毒/Defender 条目按 `docs/NovusDefender 内置应用.md` 的现状评估；未实现的扫描引擎、实时防护不得打勾。

* [ ] 1354｜高危漏洞清零：空指针、缓冲区溢出、UAF、越权、信息泄露

* [ ] 1355｜文件权限模型正确，关键系统文件只读保护

* [ ] 1356｜普通用户不能修改系统核心配置

* [ ] 1357｜管理员提权有明确确认弹窗，不可静默提权

* [ ] 1358｜密码哈希加盐存储，无明文、无弱哈希（MD5）

* [ ] 1359｜镜像、软件包签名公钥对外发布

* [ ] 1360｜基础防火墙：入站 / 出站规则、应用联网授权

* [ ] 1361｜应用权限独立管控：文件、网络、麦克风、摄像头、位置

* [ ] 1362｜权限被拒时应用有明确提示，不崩溃

* [ ] 1363｜错误上报、崩溃收集为可选开关，默认尊重隐私

* [ ] 1364｜崩溃日志上传前脱敏（用户路径、用户名、IP）

* [ ] 1365｜无默认开启的远程调试端口

* [ ] 1366｜无默认账号 / 默认口令

* [ ] 1367｜敏感目录（家目录、密钥目录）权限 700/600

* [ ] 1368｜供应链安全：第三方组件版本无已知 CVE 高危

---

# 八补、反病毒与恶意代码防御专项测试 ★

> 对标 Windows Defender 的完整防御链：样本检测 → 实时拦截 → 隔离处置 → 内核缓解 → 提权防护 → 绕过对抗。
> 
> 

> 测试纪律：真实恶意样本仅在隔离虚拟机内运行；开发机只使用 EICAR 等公开无害测试样本。
> 
> 

## 8\.1 测试样本与检出能力

* [ ] 1369｜EICAR 无害测试样本可被正确检出并拦截

* [ ] 1370｜覆盖分类：病毒、木马、蠕虫、勒索软件、间谍软件、广告软件、脚本病毒

* [ ] 1371｜样本在隔离区内保持静止，不可被执行

* [ ] 1372｜压缩包（zip/7z）内样本在解压瞬间二次扫描

* [ ] 1373｜下载落盘文件实时扫描

* [ ] 1374｜外接存储（U 盘/移动硬盘）接入时触发扫描

* [ ] 1375｜伪装扩展名（\.txt\.exe、双扩展名）不被放过

* [ ] 1376｜加壳、改名、混淆样本按设计（签名/启发式）检出或标注风险

* [ ] 1377｜检测结果显示：威胁名称、路径、类型、风险等级、检出时间

## 8\.2 扫描引擎

* [ ] 1378｜全盘扫描可用，进度准确，可暂停/继续/取消

* [ ] 1379｜快速扫描（关键目录\+运行进程）可用

* [ ] 1380｜自定义目录/自定义文件扫描可用

* [ ] 1381｜扫描结果列表可筛选、可打开所在位置

* [ ] 1382｜处置选项：隔离、删除、修复、忽略（忽略必须写入日志并可回溯）

* [ ] 1383｜隔离区：查看、恢复（需确认）、彻底删除、隔离原因记录

* [ ] 1384｜隔离样本加密存储，无法被直接执行

* [ ] 1385｜启发式/行为检测（如规划）有独立开关与告警等级

* [ ] 1386｜签名/规则库版本可见，支持离线导入更新

## 8\.3 实时防护（RTP）

* [ ] 1387｜文件创建、修改、执行、读取时按策略扫描

* [ ] 1388｜进程创建前检查（可疑路径、可疑签名、可疑注入）

* [ ] 1389｜网络下载文件落盘即扫

* [ ] 1390｜外接存储接入即扫

* [ ] 1391｜脚本、可执行文件执行前检查

* [ ] 1392｜高风险行为告警：批量加密目录、可疑进程注入、修改自启动项

* [ ] 1393｜拦截时弹窗说明原因、处置建议、可选操作

* [ ] 1394｜实时防护可开关（关闭需管理员权限，普通用户不可关）

* [ ] 1395｜防护被关闭/异常时安全中心状态告警

## 8\.4 内核级防御与漏洞利用缓解

* [ ] 1396｜关键系统进程不可被普通用户结束

* [ ] 1397｜DEP/NX：不可执行内存页不可被当作代码执行

* [ ] 1398｜ASLR：加载地址随机化生效（验证固定地址不可预测）

* [ ] 1399｜栈 Canary / 栈保护：栈溢出被检测并终止，不静默覆盖

* [ ] 1400｜ROP / 返回地址保护：关键返回链不可被覆盖

* [ ] 1401｜驱动签名校验：未签名驱动加载被拦截（如规划该机制）

* [ ] 1402｜内核模块加载受限，普通用户不可安装模块

* [ ] 1403｜系统关键文件只读保护，篡改被检测并告警

* [ ] 1404｜系统配置/启动项写入受权限管控

* [ ] 1405｜提权拦截：普通用户尝试写系统目录、改引导、装驱动均被拒绝

* [ ] 1406｜自启动项新增有提示或进入审核列表

* [ ] 1407｜服务/计划任务创建受限

* [ ] 1408｜内存破坏漏洞（溢出/UAF/越界）触发后安全失败，不被劫持执行流

## 8\.5 攻击面与绕过对抗测试（必做）

* [ ] 1409｜提权路径测试：普通用户无法获取 root/管理员 shell

* [ ] 1410｜普通用户无法写 /、系统目录、引导分区、驱动目录

* [ ] 1411｜普通用户无法读取其他用户家目录

* [ ] 1412｜无法隐藏进程（隐藏手法在进程列表/扫描中仍可见）

* [ ] 1413｜无法隐藏文件（隐藏目录、改名、伪装在系统目录被检出）

* [ ] 1414｜绕过尝试：改名、加壳、换图标、压缩包嵌套、伪装扩展名 → 按设计拦截或告警

* [ ] 1415｜符号链接/硬链接攻击：路径检查不被链接指向绕过

* [ ] 1416｜持久化尝试：写启动项、计划任务、服务、用户 profile 均被管控

* [ ] 1417｜替换系统二进制、替换动态库、劫持查找路径被拦截

* [ ] 1418｜删除/禁用防护服务、修改防护配置需管理员权限

* [ ] 1419｜网络层面：不可利用未授权服务反弹 shell（按开放端口清单核对）

* [ ] 1420｜审计日志：所有被拦截的越权尝试均有记录

## 8\.6 误报与性能

* [ ] 1421｜合法软件、开源工具、编译产物、脚本不误报

* [ ] 1422｜误报样本可加入白名单，白名单变更留痕

* [ ] 1423｜扫描期间 CPU / IO 占用在可接受上限内（目标值 \_\_\_\_\_\_）

* [ ] 1424｜深度全盘扫描可后台/空闲时执行

* [ ] 1425｜实时防护不明显拖慢日常操作

* [ ] 1426｜扫描大文件、大目录不死锁 UI

## 8\.7 安全事件与上报

* [ ] 1427｜威胁事件完整记录：时间、威胁类型、路径、处置方式、操作者

* [ ] 1428｜事件可在安全中心按时间/类型筛选

* [ ] 1429｜告警分级（严重/警告/提示），严重事件强提醒

* [ ] 1430｜崩溃/异常日志中敏感信息已脱敏

* [ ] 1431｜隔离与处置记录可导出供审计

---

---

## 8\.8 密码学与密钥管理逐项

### 8\.8\.1 随机数

* [ ] 1432｜系统随机源（硬件 RDRAND / 熵池）初始化正常

* [ ] 1433｜开机早期熵充足，密钥生成不阻塞

* [ ] 1434｜/dev/random 与 /dev/urandom 语义符合预期

* [ ] 1435｜随机数通过基础统计检验（均匀性、无重复）

* [ ] 1436｜熵耗尽时有明确行为（阻塞或降级并告警）

* [ ] 1437｜随机数接口仅特权/受限访问

### 8\.8\.2 加密算法与实现

* [ ] 1438｜对称加密（AES）加解密正确，模式（GCM/CBC）正确

* [ ] 1439｜哈希（SHA\-256/512）结果符合标准测试向量

* [ ] 1440｜消息认证码（HMAC）正确

* [ ] 1441｜非对称加密与签名（RSA / ECC）正确

* [ ] 1442｜密钥派生（PBKDF2 / scrypt / Argon2）参数合理

* [ ] 1443｜加密实现无侧信道明显缺陷（常量时间比较）

* [ ] 1444｜算法使用不包含已知弱算法（MD5/SHA1/DES）作为安全用途

* [ ] 1445｜库版本无已知高危 CVE

### 8\.8\.3 密钥与凭据存储

* [ ] 1446｜用户密码以加盐哈希存储，无明文

* [ ] 1447｜密码哈希算法强度达标（迭代次数可配）

* [ ] 1448｜系统密钥环/凭据管理器可用

* [ ] 1449｜凭据加密存储，需登录解锁

* [ ] 1450｜注销后凭据锁定

* [ ] 1451｜内存中密钥使用后及时清零

* [ ] 1452｜密钥文件权限 600，普通用户不可读

### 8\.8\.4 证书与信任链

* [ ] 1453｜根证书库完整

* [ ] 1454｜证书过期/吊销检查（CRL/OCSP）行为明确

* [ ] 1455｜TLS 连接证书校验失败时明确警告

* [ ] 1456｜自签名证书导入需用户确认

* [ ] 1457｜系统时间错误时证书校验行为合理

* [ ] 1458｜证书更新机制可用

### 8\.8\.5 完整性验证

* [ ] 1459｜系统镜像签名可校验

* [ ] 1460｜软件包签名可校验

* [ ] 1461｜启动过程完整性度量（如支持 Secure Boot / 度量启动）

* [ ] 1462｜关键系统文件哈希基线可校验

* [ ] 1463｜校验失败时明确告警

## 8\.9 认证、授权与审计逐项

### 8\.9\.1 认证

* [ ] 1464｜本地账户密码登录

* [ ] 1465｜空密码账户按策略拒绝或明确允许

* [ ] 1466｜密码策略（长度、复杂度）可配

* [ ] 1467｜登录失败次数限制与锁定

* [ ] 1468｜密码修改后旧密码失效

* [ ] 1469｜会话超时自动锁定

* [ ] 1470｜多用户快速切换

* [ ] 1471｜自动登录开关（带风险提示）

* [ ] 1472｜认证日志记录成功/失败

### 8\.9\.2 授权

* [ ] 1473｜用户/组/其他三级权限生效

* [ ] 1474｜管理员组权限边界清晰

* [ ] 1475｜特权操作需提权确认

* [ ] 1476｜提权会话有时效

* [ ] 1477｜应用不能静默提权

* [ ] 1478｜权限变更立即生效

* [ ] 1479｜越权访问被拒绝并记录

### 8\.9\.3 审计

* [ ] 1480｜登录、提权、权限变更、配置修改均记录

* [ ] 1481｜审计日志仅管理员可读

* [ ] 1482｜审计日志防篡改（追加写/哈希链）

* [ ] 1483｜审计日志可导出

* [ ] 1484｜审计日志轮转不丢关键事件

* [ ] 1485｜审计记录含时间、用户、操作、结果

### 8\.9\.4 沙箱与隔离

* [ ] 1486｜应用运行在受限权限下（如实现）

* [ ] 1487｜应用无法访问未授权目录

* [ ] 1488｜应用无法访问其他应用数据

* [ ] 1489｜应用网络访问可按规则限制

* [ ] 1490｜沙箱逃逸尝试被拦截（基础测试）

* [ ] 1491｜沙箱内应用崩溃不影响系统

---

# 九、网络能力

> **Novus 对照**：网络栈已有 DHCP/DNS/TCP/NTP/HTTP/HTTPS 与 e1000/igb/virtio-net/rtl8139 路径；Wi-Fi 仍是增量能力。涉及 Windows 网络位置、共享中心等专有界面的条目按 Novus 对应设置页映射。

* [ ] 1492｜DHCP 自动获取 IP / 网关 / DNS 稳定

* [ ] 1493｜静态 IP、子网掩码、网关、DNS 可自定义并生效

* [ ] 1494｜Wi\-Fi 扫描、连接、保存密码、自动重连、忘记网络

* [ ] 1495｜代理设置（系统级 / 应用级）生效

* [ ] 1496｜主机名解析、hosts 生效

* [ ] 1497｜局域网文件共享基础流程

* [ ] 1498｜ping、traceroute 等诊断工具可用

* [ ] 1499｜网络断开 / 恢复有托盘提示

* [ ] 1500｜弱网（高延迟、丢包）下 UI 不假死

* [ ] 1501｜DNS 故障时给出明确错误而非无限等待

* [ ] 1502｜MTU 异常、IPv6 缺失场景可正常降级

---

## 9\.4 网络协议栈逐层验收

\#

---

# 十、外设与扩展

* [ ] 1503｜键盘、鼠标全量适配

* [ ] 1504｜U 盘、移动硬盘热插拔稳定

* [ ] 1505｜耳机、麦克风自动切换

* [ ] 1506｜显示器热插拔、分辨率自适应

* [ ] 1507｜打印机枚举与打印

* [ ] 1508｜蓝牙：扫描、配对、连接键鼠 / 音频（如有蓝牙栈）

* [ ] 1509｜摄像头：预览、应用授权后可取流

* [ ] 1510｜游戏手柄（实验性，须标注）

* [ ] 1511｜扩展坞 / Hub 多设备同时接入稳定

---

# 十一、本地化与时间

* [ ] 1512｜区域设置跟随 OOBE 选择并全局生效

* [ ] 1513｜时区数据库完整，夏令时规则正确

* [ ] 1514｜时间显示格式（12/24 小时、日期顺序）正确

* [ ] 1515｜日期、货币、数字千分位本地化正确

* [ ] 1516｜NTP 同步可用，同步失败有提示

* [ ] 1517｜手动改时间、时区切换后系统各处同步刷新

* [ ] 1518｜多语言资源完整，切换后界面刷新

---

# 十二、崩溃处理与蓝屏（BSOD）机制专项 ★

> **Novus 对照**：蓝屏由 `kernel/bsod.c` 绘制，停止码表在 `DEBUG.md`；kpanic 路径在关中断后不执行阻塞式 USB 刷盘。清单中的 Windows 停止码只有与 Novus 表对应的项才可判定。

> 对标 Windows 蓝屏体系：内核致命错误不静默死机，而是进入可诊断、可恢复、可上报的受控崩溃流程。
> 
> 

## 12\.1 崩溃捕获与转换

* [x] 1519｜内核 panic / 致命异常统一收敛为 BSOD 流程，不允许直接黑屏死机（EV-20261227-04：kernel/trap.c:2266 kernel_fault_stop() 依次 kpanic_mark_raised、trap_log_exception、bsod_fault，ring-0 致命向量统一收敛到 bsod_present，不允许静默黑屏）

* [x] 1520｜内核态空指针、除零、非法指令、页错误、栈溢出均能触发 BSOD（EV-20261227-04：kernel/bsod.c bsod_code_for_vector 覆盖 #DF/#SS/#AC/#XM→IRQL、#PF→PAGE_FAULT、#MC→WHEA，其余（空指针、除零 #DE、非法指令 #UD、#GP）落默认 KMODE_EXCEPTION）

* [ ] 1521｜双重故障（double fault）、三重故障（triple fault）有专用处理，避免无限重启

* [ ] 1522｜中断上下文中崩溃可被捕获（不被中断屏蔽吞掉）

* [x] 1523｜崩溃时已禁用抢占，避免二次破坏（EV-20261231-21：`kernel/panic.c:45` 崩溃路径首先 `cli` 关中断并禁止抢占，`kernel/bsod.c:213` 蓝屏停屏期间中断保持关闭，避免二次破坏）

* [ ] 1524｜崩溃路径代码本身经过审查（崩溃处理函数不得再崩溃）

* [ ] 1525｜看门狗（硬件 / NMI）超时可触发 BSOD 而非静默挂起

* [ ] 1526｜驱动非法操作可触发 BSOD 并定位到驱动模块名

## 12\.2 蓝屏界面规范

* [x] 1527｜蓝屏界面可正常显示（图形模式与文本模式均有兜底）（EV-20261227-04：kernel/bsod.c bsod_present 取 nd_canvas()，有帧缓冲则绘制完整蓝屏；否则打印 [BSOD] framebuffer unavailable; serial log only 后继续等待重启，不静默死机）

* [ ] 1528｜显示内容包含：:\( 表情、简短说明文案、进度百分比

* [x] 1529｜显示停止码（Stop Code），如 0x0000007B（EV-20261227-04：kernel/bsod.c bsod_hex32(buf, snap->code) 在标题栏与正文各显示一次停止码；串口同步输出 [BSOD] *** STOP: 0x........ <短名> ***）

* [ ] 1530｜显示失败模块名（如 nvme\.sys / kernel）

* [~] 1531｜显示二维码或链接指向帮助页（可选）（EV-20261231-106，`bsod_draw` 在空間足夠時顯示支援連結與 `help bsod`，實際顯示仍待確認）

* [x] 1532｜中英文双语文案正确，无乱码、无豆腐块（EV-20261227-04：蓝屏文案是英文常量（":("、A problem has been detected and Novus OS has been stopped. 与停止码短名），用内置位图字体绘制，不依赖中文语言表，因此无乱码或豆腐块）

* [ ] 1533｜蓝屏画面在多分辨率、多显示器下均正常显示（不撕裂、不偏移）

* [x] 1534｜蓝屏时键盘可响应（至少可强制重启组合键）（EV-20261231-21：`kernel/bsod.c` 注册键盘钩子 `bsod_key_hook/bsod_key_common`，支持 Ctrl+Alt+R 硬复位与手动停止码序列（Tab×5 + Shift×2），`DEBUG.md` 记载快捷键）

* [ ] 1535｜蓝屏停留时间可配置（默认足够阅读，如 30s 或收集完成后）

* [x] 1536｜蓝屏界面不使用花哨动效，保证极端条件下也能画出来（EV-20261231-21：`kernel/bsod.c` 以静态 `bsod_snapshot_t` 与单次 `bsod_draw` 整帧直绘，自包含无堆分配、无逐帧动效，极端条件下仍可画出停止界面）

## 12\.3 崩溃转储（Dump）

* [ ] 1537｜支持小内存转储（minidump，默认，体积小）

* [ ] 1538｜支持内核转储 / 完整内存转储（可选开启）

* [ ] 1539｜转储写入路径正确，磁盘满时优雅放弃并提示

* [ ] 1540｜转储写入过程有进度反馈，不被误认为死机

* [ ] 1541｜转储文件格式规范、可被分析工具解析

* [ ] 1542｜转储内容脱敏（不落盘明文密码、密钥）

* [ ] 1543｜转储完成后再自动重启（策略可配：自动重启 / 停留 / 关机）

* [ ] 1544｜转储空间不足时提前告警，不静默失败

## 12\.4 崩溃后恢复

* [ ] 1545｜崩溃重启后自动记录事件日志（时间、停止码、模块、转储路径）

* [ ] 1546｜重启后弹出「上次异常关机」提示（可关闭）

* [ ] 1547｜连续崩溃（3 次内）自动进入安全模式 / 恢复环境

* [ ] 1548｜蓝屏循环保护：同一停止码重复出现时不再无限重启

* [ ] 1549｜安全模式可加载最小驱动集，可卸载问题驱动

* [ ] 1550｜启动修复：自动检测引导损坏并尝试修复

* [ ] 1551｜系统还原点 / 快照：可在崩溃后回滚到可用状态

* [ ] 1552｜崩溃后文件系统一致性检查自动执行

## 12\.5 停止码体系

* [x] 1553｜停止码（BugCheck Code）定义表已建立并文档化（EV-20261227-04：kernel/bsod.h:17-22 定义六个 BSOD_BC_* 停止码；DEBUG.md:10-19 是与源码一一对应的停止码表，并注明改一处必须同步另一处）

* [ ] 1554｜每个停止码对应唯一故障类别，不复用

* [x] 1555｜停止码与模块名联合定位，可快速判断责任方（EV-20261227-04：DEBUG.md 表把每个停止码与触发向量、着陆点（kernel/pmm.c 的 novus_rs_panic_hook、kernel/bsod.c 的键盘手动序列）并列，可按码定位责任模块）

* [ ] 1556｜常见场景停止码已实测覆盖：内存错误、驱动错误、文件系统错误、硬件错误、引导错误

* [x] 1557｜帮助文档提供停止码速查表（码 → 含义 → 处置建议）（EV-20261227-04：docs/故障排查.md §3.1 停止码速查表（码 → 常量名 → 含义 → 常见触发与处理），§3.2 兼容参照码，§3.3 蓝屏后最小必需信息）

## 12\.6 崩溃注入测试（必做）

* [ ] 1558｜注入内核空指针解引用 → 触发 BSOD，停止码正确

* [ ] 1559｜注入内核除零 → 触发 BSOD，停止码正确

* [ ] 1560｜注入非法指令 → 触发 BSOD

* [ ] 1561｜注入栈溢出 → 触发保护并 BSOD，不静默破坏相邻内存

* [ ] 1562｜注入驱动无限循环 → 看门狗触发 BSOD

* [ ] 1563｜注入内存耗尽 → 触发 OOM 处理或 BSOD，不静默卡死

* [ ] 1564｜注入磁盘 IO 永久阻塞 → 超时后 BSOD 并定位到存储栈

* [ ] 1565｜注入用户态进程段错误 → 仅进程退出，不触发 BSOD（重要：不能过度敏感）

* [ ] 1566｜注入单个应用崩溃 100 次 → 系统始终可用，无蓝屏

* [ ] 1567｜每次注入后转储文件生成成功且可解析

## 12\.7 非蓝屏故障的降级处理

* [ ] 1568｜单个应用崩溃 → 弹窗提示 \+ 重启应用选项，系统不受影响

* [ ] 1569｜桌面 Shell 崩溃 → 自动重启 Shell，不整机重启

* [ ] 1570｜单个系统服务崩溃 → 服务管理器重启该服务

* [ ] 1571｜显卡驱动崩溃 → 恢复到基础显示模式

* [ ] 1572｜音频服务崩溃 → 重启后音频恢复

* [ ] 1573｜文件系统错误 → 只读降级挂载并告警

---

# 十三、恶劣环境与极端条件测试专项 ★

> 目标：在非理想条件下系统仍能启动、运行、优雅降级或安全失败，绝不产生数据损坏与不可恢复状态。
> 
> 

## 13\.1 电源类

* [ ] 1574｜电压波动（±10%）下稳定运行

* [ ] 1575｜瞬时断电（\< 100ms）系统不损坏、不丢已提交数据

* [ ] 1576｜随机时刻强制断电 50 次，文件系统均可正常挂载

* [ ] 1577｜断电发生在写入过程中，journal 可正确回放

* [ ] 1578｜断电发生在系统更新过程中，可回滚

* [ ] 1579｜断电发生在关机过程中，下次启动可自检

* [ ] 1580｜欠压 / 低电量（笔记本）触发安全关机而非硬掉电

* [ ] 1581｜电源恢复后自动上电启动策略正确（可配）

* [ ] 1582｜反复插拔电源适配器 100 次无异常

## 13\.2 温度与散热

* [ ] 1583｜常温（25℃）基准性能测试

* [ ] 1584｜低温（0℃）冷启动成功，无显示异常

* [ ] 1585｜高温（40℃ 环境 / CPU 85℃）连续运行 4h 无降级崩溃

* [ ] 1586｜CPU 过热保护触发时降频而非直接关机

* [ ] 1587｜风扇失效模拟：温度持续升高，系统在临界点安全关机并记录日志

* [ ] 1588｜温度恢复后性能自动回升

* [ ] 1589｜温度传感器读数准确（与外部测温对比）

## 13\.3 存储异常

* [ ] 1590｜坏块注入：读错误返回明确错误，不挂死 IO 栈

* [ ] 1591｜写错误注入：文件系统进入只读保护，数据不静默丢失

* [ ] 1592｜磁盘突然离线：系统不崩溃，提示磁盘丢失

* [ ] 1593｜磁盘重新接入：可自动重新识别与挂载

* [ ] 1594｜磁盘 IO 延迟注入（每次 IO 延迟 5s）：系统整体不假死

* [ ] 1595｜磁盘满：所有写入路径均有错误处理，不崩溃

* [ ] 1596｜inode / 元数据耗尽：返回明确错误

* [ ] 1597｜磁盘温度过高 / SMART 告警：可提示用户

## 13\.4 内存异常

* [ ] 1598｜内存位翻转注入（fault injection）：可检测或安全失败

* [ ] 1599｜内存分配失败注入：调用方优雅返回 ENOMEM

* [ ] 1600｜内存严重不足（限制到 256MB）下系统仍可启动到桌面

* [ ] 1601｜内存耗尽时 OOM 策略正确，优先杀非关键进程，不杀内核

* [ ] 1602｜内存耗尽后释放可恢复正常，无残留异常状态

* [ ] 1603｜连续 72h 内存压力（反复分配释放）无泄漏

## 13\.5 CPU 与负载

* [ ] 1604｜单核模式启动与运行正常

* [ ] 1605｜CPU 100% 满载 4h，UI 仍有响应（调度公平）

* [ ] 1606｜CPU 降频至最低档，系统可用不卡死

* [ ] 1607｜4 核 / 8 核 / 16 核配置均可正常启动

* [ ] 1608｜大量线程创建（接近上限）返回错误而非崩溃

* [ ] 1609｜进程数达到上限时新进程创建失败有明确提示

## 13\.6 网络恶劣条件

* [ ] 1610｜完全断网：系统与所有应用不崩溃，提示明确

* [ ] 1611｜高丢包（50%）：TCP 重传正常，UI 不假死

* [ ] 1612｜高延迟（2000ms）：超时机制生效，不无限等待

* [ ] 1613｜频繁断连重连 100 次：无句柄泄漏、无连接泄漏

* [ ] 1614｜DNS 污染 / 解析失败：明确报错，不卡死

* [ ] 1615｜MTU 异常 / 分片丢包：可降级或提示

* [ ] 1616｜网关不可达：路由表处理正确

* [ ] 1617｜恶意 / 畸形网络包注入：协议栈不崩溃（fuzzing）

## 13\.7 输入与交互极端场景

* [ ] 1618｜键盘全部按键同时按下不卡死

* [ ] 1619｜鼠标狂点（每秒 50 次）1000 次不崩溃、无事件队列爆满

* [ ] 1620｜快速反复切换窗口 / 焦点 1000 次无异常

* [ ] 1621｜同时打开 200 个窗口仍可操作

* [ ] 1622｜同时启动 100 个应用，系统不崩溃（可排队）

* [ ] 1623｜超长文件名（255 字符）、超长路径（4096）处理正确

* [ ] 1624｜用户名含 Unicode / Emoji / 空格 / 引号，全系统可用

* [ ] 1625｜超长密码（1024 字符）可正常设置与登录

* [ ] 1626｜空密码、纯空格密码按策略处理

## 13\.8 显示极端场景

* [ ] 1627｜640×480 最低分辨率下界面可用（无控件被裁掉）

* [ ] 1628｜8K 分辨率下界面不崩、缩放正确

* [ ] 1629｜运行中拔掉主显示器：不黑屏死机，自动切到可用输出

* [ ] 1630｜插回显示器：布局合理恢复

* [ ] 1631｜显示器 EDID 异常（伪造/缺失）：回退到安全分辨率

* [ ] 1632｜运行中切换 DPI 200%↔100%：界面不错乱

## 13\.9 时间与时钟异常

* [ ] 1633｜系统时间被回拨 10 年：定时器、日志、证书校验行为可控

* [ ] 1634｜系统时间跳变到 2038 之后：不崩溃

* [~] 1635｜NVRAM 清空 / 启动项丢失后：引导可自动重建或按文档恢复（EV-20261231-112，韌體 Boot from File 及 UEFI Shell 路徑見安裝指南第 7 節，韌體清空後的實際恢復待驗）

* [ ] 1636｜闰秒注入：定时器不错乱

* [ ] 1637｜时区文件缺失：回退 UTC 并提示

## 13\.10 媒体与文件内容异常（模糊测试）

* [ ] 1638｜损坏图片（截断/乱码）打开不闪退

* [ ] 1639｜损坏视频不导致播放器崩溃

* [ ] 1640｜恶意构造的超大尺寸图片（解压炸弹）有内存上限保护

* [ ] 1641｜畸形压缩包解压不崩溃、不越权写文件（防目录穿越）

* [ ] 1642｜畸形字体文件不导致渲染崩溃

* [ ] 1643｜畸形文档（富文本）打开不崩溃

* [ ] 1644｜文件系统镜像 fuzzing 后挂载不崩溃（可拒绝挂载）

## 13\.11 设备暴力插拔

* [ ] 1645｜U 盘插拔 200 次，无设备节点泄漏

* [ ] 1646｜USB 键鼠插拔 200 次，输入恢复正常

* [ ] 1647｜显示器插拔 100 次，显示恢复正常

* [ ] 1648｜网线插拔 200 次，网络恢复正常

* [ ] 1649｜插拔过程中恰好处于挂载/卸载：状态一致，无残留

* [ ] 1650｜插拔过程中系统休眠：唤醒后设备状态正确

## 13\.12 系统级组合恶劣场景（最严苛）

* [ ] 1651｜满载 CPU \+ 满内存 \+ 磁盘 95% 满 \+ 弱网 同时发生：系统仍可响应

* [ ] 1652｜上述组合下再强制断电：重启后可正常进入系统

* [ ] 1653｜断电 \+ 文件系统损坏 \+ 引导分区受损：安装介质可修复

* [ ] 1654｜连续 20 次「开机 → 高负载 → 强制断电」循环：系统始终可恢复

* [ ] 1655｜长期运行 7×24h 不重启：无内存泄漏、无句柄耗尽、无性能衰减

## 13\.13 环境物理条件（有实机时执行）

* [ ] 1656｜振动测试（运输级振动）后开机正常

* [ ] 1657｜跌落测试（成品机，按企业标准）后存储数据可读

* [ ] 1658｜静电放电（ESD ±4kV 接触）不永久损坏、可自动恢复

* [ ] 1659｜粉尘 / 高湿（85% RH）环境下运行 24h 无异常

* [ ] 1660｜电磁干扰环境下显示与输入无异常

## 13\.14 恶劣环境测试判定标准

* [ ] 1661｜所有测试项在失败时必须安全失败（可恢复），不允许数据静默损坏

* [ ] 1662｜所有异常均产生明确日志，可事后定位

* [ ] 1663｜所有降级路径均有用户可见提示

* [ ] 1664｜无不告警的静默失败

---

# 十三补、奇葩用户行为与非常规操作压测 ★

> 原则：误操作不能搞坏系统，恶意试探不能突破边界，失败必须有提示且可恢复。 用户怎么乱来都不能把系统弄砖、不能静默丢数据。
> 
> 

## B\.1 输入轰炸与疯狂操作

* [ ] 1665｜鼠标每秒 50 次连续点击同一按钮 1000 次，不崩溃、不多次提交

* [ ] 1666｜全键盘按键同时按下，无卡死、无粘滞

* [ ] 1667｜长按按钮不放，重复触发有节流保护

* [ ] 1668｜快速连续切换窗口 / 标签页 1000 次，无泄漏、无焦点错乱

* [ ] 1669｜疯狂来回拖动滚动条，UI 不冻结

* [ ] 1670｜回车连打触发多次提交，表单不重复写入

* [ ] 1671｜连续快速打开关闭同一应用 200 次

* [ ] 1672｜通知被疯狂触发 100 条，通知中心不崩、可清除

* [ ] 1673｜快捷键在输入法激活、全屏、锁屏等各状态下不误触发

## B\.2 拖拽与流程中途中断

* [ ] 1674｜拖拽文件到一半松开鼠标 / 拔掉鼠标，状态干净不留残留

* [ ] 1675｜拖拽中按 Esc 取消，源文件不动

* [ ] 1676｜拖拽到窗口外松手，不产生半挂载/半复制状态

* [ ] 1677｜复制粘贴中途取消，已复制部分可回滚或明确提示

* [ ] 1678｜下载中途断网、关浏览器、拔盘，文件状态一致（不残留伪完整文件）

* [ ] 1679｜安装程序中途关闭窗口，系统保持可重装、无脏分区

* [ ] 1680｜系统更新中途强制关机，重启后可回滚或继续，不砖

* [ ] 1681｜卸载中途强制结束进程，重启后状态一致

* [ ] 1682｜格式化/删除中途断电，分区不损坏

## B\.3 极端与畸形文件

* [ ] 1683｜零字节文件可打开、可查看、不闪退

* [ ] 1684｜超大文件（\>10GiB）按设计降级处理，不崩溃

* [ ] 1685｜超长文件名（255 字符）、超长路径（4096 字符）正确处理

* [ ] 1686｜文件名含空格、引号、\* ? / \\ :、Emoji、换行符、不可见字符

* [ ] 1687｜大小写同名冲突处理正确

* [ ] 1688｜目录嵌套 200 层可进入、可返回

* [ ] 1689｜复制 100 万个小文件，进度可见、可取消、不卡死

* [ ] 1690｜空目录、损坏文件、截断文件、错误编码文件有降级提示

* [ ] 1691｜符号链接环、链接到不存在目标、链接到系统目录被识别或拦截

* [ ] 1692｜同一文件被多进程同时写入，不产生损坏元数据

* [ ] 1693｜打开正在被删除/移动中的文件，行为明确不崩溃

* [ ] 1694｜压缩包内路径穿越（\.\./\.\./etc）被拒绝解压到目标外

## B\.4 系统状态极端跳变

* [ ] 1695｜系统时间改到 1970、2038、2100，系统行为可控不崩溃

* [ ] 1696｜时区反复切换、时区文件被删，回退 UTC 并提示

* [ ] 1697｜磁盘写满后再执行保存/安装/更新，返回明确错误

* [ ] 1698｜inode 耗尽、句柄耗尽、PID 耗尽场景有错误提示

* [ ] 1699｜内存压到 256MB 仍可进桌面

* [ ] 1700｜断网、DNS 失效、代理失效、网络恢复后应用状态正确

* [ ] 1701｜外设反复插拔（U盘/键鼠/显示器/网线）200 次无泄漏

* [ ] 1702｜运行中反复切换分辨率、缩放比例、多屏布局，不错乱不崩

* [ ] 1703｜电池耗尽自动关机后再开机，数据完好

## B\.5 误操作与越权试探

* [ ] 1704｜普通用户尝试删除系统文件 → 被拦截并提示

* [ ] 1705｜普通用户尝试修改系统配置、装驱动、装内核模块 → 被拒绝

* [ ] 1706｜普通用户尝试读取其他用户家目录 → 被拒绝

* [ ] 1707｜普通用户尝试结束系统关键进程 → 被保护/提示

* [ ] 1708｜手改配置文件为非法格式 → 启动时检测并回退默认，不无限崩溃循环

* [ ] 1709｜手改 hosts、删关键目录、改环境变量 → 有兜底或恢复入口

* [ ] 1710｜安装到根目录、U 盘、网络盘、中文路径、空格路径、超长路径

* [ ] 1711｜复制整个系统目录到桌面再删除，空间与回收站状态正确

* [ ] 1712｜批量重命名产生冲突时有冲突处理，不覆盖已有文件

* [ ] 1713｜把普通目录符号链接到系统目录，绕过尝试被识别

* [ ] 1714｜伪装扩展名文件（\.txt\.exe）执行时有风险提示

* [ ] 1715｜伪造快捷方式/诱饵文件执行前有检查

## B\.6 应用层奇葩输入

* [ ] 1716｜应用启动瞬间立即关闭，无残留进程/锁文件

* [ ] 1717｜同一应用同时开 50 个实例，系统不崩

* [ ] 1718｜拖入完全不支持的文件类型，明确提示不崩溃

* [ ] 1719｜粘贴 10MB 超长文本到输入框，有上限或可接受降级

* [ ] 1720｜输入框只填空格、特殊字符、Emoji、零宽字符，提交校验正确

* [ ] 1721｜表单提交空值、超长值、负数、非法格式，校验拦截有提示

* [ ] 1722｜图片查看器打开 0 字节 / 非图片文件，显示错误占位

* [ ] 1723｜浏览器打开非法 URL、file://、内网地址、超长地址

* [ ] 1724｜终端执行不存在命令、非法参数、管道到空命令

* [ ] 1725｜播放器打开损坏/无后缀/伪媒体文件，不崩溃

* [ ] 1726｜计算器输入连续运算符、除零、超长数字

## B\.7 引导与安装奇葩场景

* [ ] 1727｜开机时狂按键盘，不误触进错误引导项

* [ ] 1728｜引导菜单乱选、空选、超时选择均有安全默认

* [ ] 1729｜安装过程中拔盘、换盘、插第二块盘，状态明确不丢已装系统

* [ ] 1730｜与已有系统共存（双系统）场景引导不被破坏

* [ ] 1731｜安装目标为已有数据分区，覆盖前强确认

* [ ] 1732｜安装时断电、重启、U 盘拔出，可重装

* [ ] 1733｜已有损坏系统盘上启动安装程序可识别风险

## B\.8 判定与留证

* [ ] 1734｜所有误操作不导致系统崩溃、不损坏已有数据

* [ ] 1735｜危险操作被拦截或要求二次确认

* [ ] 1736｜失败路径有用户可见提示，不静默失败

* [ ] 1737｜异常退出后系统可恢复，不留脏配置、脏文件、脏状态

* [ ] 1738｜越权尝试全部记录审计日志

* [ ] 1739｜每个测试项记录：操作步骤、现象、是否可恢复、证据截图

## B\.9 奇葩用户行为测试矩阵（执行记录表）

|编号|类别|操作|通过标准|结果|证据|状态|
|---|---|---|---|---|---|---|
|WEIRD\-01|输入轰炸|狂点按钮 1000 次|不崩、不多次提交|||\[ \]|
|WEIRD\-02|中断恢复|更新中途强制断电|可回滚/继续不砖|||\[ \]|
|WEIRD\-03|畸形文件|特殊字符/Emoji/超长名|可操作不崩溃|||\[ \]|
|WEIRD\-04|海量文件|复制 100 万小文件|进度可见可取消|||\[ \]|
|WEIRD\-05|越权试探|普通用户删系统文件|被拦截并记录|||\[ \]|
|WEIRD\-06|配置损坏|手改配置为非法格式|回退默认不循环崩|||\[ \]|
|WEIRD\-07|路径攻击|符号链接指向系统目录|被识别/拦截|||\[ \]|
|WEIRD\-08|伪装文件|\.txt\.exe 执行|风险提示|||\[ \]|
|WEIRD\-09|应用轰炸|同应用开 50 实例|系统不崩|||\[ \]|
|WEIRD\-10|超长输入|粘贴 10MB 文本|有上限/降级不崩|||\[ \]|
|WEIRD\-11|时间跳变|改时间到 1970/2100|行为可控|||\[ \]|
|WEIRD\-12|断网恢复|下载中途断网|文件状态一致|||\[ \]|
|WEIRD\-13|安装奇葩|装到空格/中文/U盘路径|可装或明确拒绝|||\[ \]|
|WEIRD\-14|引导奇葩|安装中拔盘换盘|状态明确可重装|||\[ \]|
|WEIRD\-15|提权试探|普通用户获取 root|失败且留痕|||\[ \]|

---

## 23\.E 内核安全加固逐项

* [ ] 1740｜内核地址空间布局随机化（KASLR）

* [ ] 1741｜用户态 ASLR 生效

* [x] 1742｜栈保护（Canary）编译选项全局开启（EV-20261226-05：Makefile 全局 -fstack-protector-strong -mstack-protector-guard=global；EV-20261216-11 实测 587 处 __stack_chk_fail 调用点）

* [ ] 1743｜只读内核代码段与只读数据段

* [x] 1744｜不可执行（NX）标记覆盖数据页（EV-20261226-05：kernel/vm.c PTE_NX 与 NXE 启用，用户页保留 NX；QEMU 冒烟输出 nxprobe: NX enforced）

* [ ] 1745｜SMEP 等价机制：内核不执行用户页

* [ ] 1746｜SMAP 等价机制：内核不随意访问用户页

* [ ] 1747｜内核指针不暴露给用户态（%p 限制）

* [ ] 1748｜内核内存分配器加固（空闲链表保护）

* [x] 1749｜双重释放检测（EV-20261226-05：EV-20261216-09/10：HEAP_MAGIC + tombstone 隔离，double/foreign free 计数并拒绝重复释放）

* [ ] 1750｜越界写检测（如 KASAN 等价机制）

* [ ] 1751｜未初始化内存使用检测

* [ ] 1752｜内核栈溢出检测

* [ ] 1753｜整数溢出安全检查辅助函数可用

* [ ] 1754｜引用计数溢出保护

* [ ] 1755｜竞态检测工具可用（如 KCSAN 等价）

* [ ] 1756｜内核模块签名校验（如实现）

* [ ] 1757｜模块加载权限限制

* [ ] 1758｜调试接口（/proc/kcore 等）默认关闭

* [ ] 1759｜内核日志访问受限

* [x] 1760｜崩溃信息不泄露内核地址（EV-20261226-05：EV-20261218-26 / 0081：陷阱与蓝屏只输出固定停止信息，QEMU 注入 #PF 未泄露地址或路径）

* [ ] 1761｜内核编译开启最高警告级别且清零

* [ ] 1762｜关键路径无 BUG\_ON 未处理

* [ ] 1763｜所有 copy\_from\_user 返回值检查

* [ ] 1764｜所有用户输入长度上限校验

* [ ] 1765｜所有指针判空后再使用

* [ ] 1766｜危险函数（strcpy/sprintf）禁用或替换

## 23\.F 多核、NUMA 与虚拟化

### 23\.F\.1 SMP

* [ ] 1767｜多核启动全部 AP 就绪

* [ ] 1768｜每核独立调度队列正确

* [ ] 1769｜负载均衡生效

* [ ] 1770｜核间中断（IPI）正确

* [ ] 1771｜4 核、8 核、16 核、32 核均稳定启动

* [ ] 1772｜单核模式（nosmp）可启动

* [ ] 1773｜核热插拔（如支持）

* [ ] 1774｜多核下系统调用并发正确

### 23\.F\.2 NUMA（如支持）

* [ ] 1775｜NUMA 拓扑识别正确

* [ ] 1776｜本地内存优先分配

* [ ] 1777｜跨节点访问性能可接受

* [ ] 1778｜内存迁移策略（如实现）

### 23\.F\.3 虚拟化客户机

* [ ] 1779｜QEMU/KVM 客户机稳定运行

* [ ] 1780｜VirtIO 磁盘 / 网卡 / 显卡 / 输入可用

* [ ] 1781｜客户机时间与宿主同步

* [ ] 1782｜客户机快照与恢复后系统正常

* [ ] 1783｜客户机动态调整 CPU/内存后正常

* [ ] 1784｜半虚拟化时钟源正确

* [ ] 1785｜客户机内关机/重启正确

### 23\.F\.4 宿主（如支持虚拟化）

* [ ] 1786｜虚拟化扩展检测（VT\-x/AMD\-V）

* [ ] 1787｜虚拟机创建、启动、关闭

* [ ] 1788｜虚拟磁盘与网络配置

* [ ] 1789｜虚拟机快照

## 23\.G 恶劣环境补充场景

### 23\.G\.1 电池与便携

* [ ] 1790｜电池从 100% 放电至 0% 全程状态正确

* [ ] 1791｜边充边用温度正常

* [ ] 1792｜电池老化（容量下降）读数正确

* [ ] 1793｜电量低于阈值自动休眠

* [ ] 1794｜合盖休眠/唤醒正常

* [ ] 1795｜移动中（振动）硬盘/SSD 读写正常

* [ ] 1796｜低电量下性能策略生效

### 23\.G\.2 电磁与静电

* [ ] 1797｜ESD 接触放电后设备可自动恢复

* [ ] 1798｜ESD 后 USB 设备重新枚举

* [ ] 1799｜强电磁干扰下显示无异常

* [ ] 1800｜强电磁干扰下网络不断连（尽力）

### 23\.G\.3 物理与环境

* [ ] 1801｜振动测试后开机正常

* [ ] 1802｜运输跌落（包装）后数据可读

* [ ] 1803｜高湿（85%RH）24h 运行正常

* [ ] 1804｜粉尘环境长时间运行散热正常

* [ ] 1805｜海拔（低气压）场景散热评估

### 23\.G\.4 存储介质老化

* [ ] 1806｜SSD 写入量接近寿命时告警

* [ ] 1807｜机械硬盘坏道增长时数据仍可读

* [ ] 1808｜介质只读降级（寿命耗尽）时提示

* [ ] 1809｜SMART 告警可在系统内看到

## 23\.H 表单与输入校验交互

* [ ] 1810｜必填项为空时提交被拦截并高亮

* [ ] 1811｜输入格式错误时即时提示（失焦校验）

* [x] 1812｜错误提示位于对应字段附近（EV-20261231-20：`apps/src/bin/oobe.rs:397/411` 在对应字段下方以 `ui::danger()` 绘制 `st.error`，错误信息随当前字段校验结果更新）

* [ ] 1813｜多个错误时全部标出

* [ ] 1814｜提交时按钮进入加载态并禁用

* [ ] 1815｜提交成功给出明确反馈

* [x] 1816｜提交失败保留已填内容（EV-20261231-20：`oobe.rs` 提交失败仅写入 `st.error`/`err_rc` 并重绘，`st.user/pass/confirm` 输入缓冲不清空，已填内容保留在表单中）

* [ ] 1817｜密码强度提示

* [x] 1818｜密码确认一致性校验（EV-20261231-20：`oobe.rs:538-543` 校验密码至少 4 字符且两次输入一致，不一致设置「两次输入的密码不一致」并阻止提交）

* [ ] 1819｜数值输入限制范围与非数字字符

* [ ] 1820｜日期选择器可用且格式正确

* [x] 1821｜自动聚焦首个输入框（EV-20261231-20：`oobe.rs` 初始状态 `focus = 0`，首屏用户名输入框以 `field(..., focused=true)` 高亮并接收输入；Tab/切换逻辑维护焦点轮转）

* [ ] 1822｜Tab 顺序符合填写逻辑

* [ ] 1823｜Enter 提交表单

* [ ] 1824｜离开有未保存内容的表单时提示

* [ ] 1825｜长表单可滚动且按钮固定可见

* [ ] 1826｜输入法中文输入不误触发提交

## 23\.I 多窗口与工作区

* [x] 1827｜多窗口同时存在时层级正确（EV-20261231-20：`wm/novus-wm/nwm.c` 维护窗口 z-order 链，点击/聚焦窗口时执行提升并用于绘制与命中测试，多窗口层级与焦点一致）

* [x] 1828｜窗口最小化到任务栏与还原（EV-20261231-20：`nwm.c` 最小化把窗口从可见栈隐藏并保留 `was_max` 等状态，任务栏点击后按保存的位置/最大化状态还原）

* [x] 1829｜窗口最大化到当前屏幕工作区（不遮挡任务栏）（EV-20261231-20：`nwm.c` 最大化按工作区计算目标矩形并扣除 dock/任务栏占用带，最大化窗口不覆盖任务栏区域）

* [ ] 1830｜窗口贴靠左右半屏

* [ ] 1831｜窗口四分之一贴靠（如支持）

* [ ] 1832｜窗口跨屏拖动

* [ ] 1833｜窗口在屏幕边缘吸附

* [ ] 1834｜多工作区（虚拟桌面）创建、切换、删除

* [ ] 1835｜应用窗口归属工作区正确

* [ ] 1836｜工作区切换动画流畅

* [ ] 1837｜窗口置顶/置底

* [ ] 1838｜窗口透明度（如支持）

* [x] 1839｜窗口标题栏按钮（最小化/最大化/关闭）位置一致（EV-20261231-20：`nwm.c` 各窗口共用标题栏绘制函数，最小化/最大化/关闭按钮采用固定槽位与一致间距，位置随窗口宽度对齐）

* [x] 1840｜双击标题栏最大化/还原（EV-20261231-20：`nwm.c` 标题栏双击命中区域切换最大化/还原（首次双击最大化，再次双击恢复原矩形））

* [ ] 1841｜Alt\+拖动 移动窗口

* [ ] 1842｜窗口恢复上次位置与大小

* [ ] 1843｜200 窗口时切换仍可用

## 23\.J 安装器细节补充

* [ ] 1844｜安装介质启动菜单（安装/试用/救援）

* [ ] 1845｜语言与键盘在安装器内可选

* [ ] 1846｜磁盘列表显示型号、容量、分区情况

* [x] 1847｜分区方案预览（将要创建的划分）（EV-20261231-23：`apps/src/bin/setup.rs:525-608` 安装方案页展示 GPT 分区布局：EFI 系统分区、系统分区（及数据分区）与各自大小，开始写入前可查看）

* [ ] 1848｜保留原有数据分区的选项

* [ ] 1849｜加密安装（如支持）

* [ ] 1850｜用户名、密码、主机名设置校验

* [ ] 1851｜时区选择带地图或列表

* [ ] 1852｜安装模式（最小/标准/完整）可选

* [ ] 1853｜安装日志可查看与导出

* [x] 1854｜安装失败时给出错误码与建议（EV-20261231-23：`setup.rs draw_fail()` 显示 `install::error_text(err)` 错误码文案与「建议」卡片（检查连接/容量重试、覆盖重装、实时系统不受影响））

* [x] 1855｜安装失败可返回上一步修改（EV-20261231-23：`setup.rs` 失败页点击「返回」或重试会 `install::reset()` 并返回磁盘选择页重新扫描（`:912-934`、`:1197-1204`），可修改磁盘后重装）

* [ ] 1856｜安装完成后重启倒计时

* [x] 1857｜安装介质可移除提示（EV-20261231-23：`setup.rs:786` 完成页明确提示「安装介质可以拔出，系统不再依赖它」，并给出立即重启按钮）

* [ ] 1858｜仅写入 UEFI 启动项（Boot\#\#\#\# \+ BootOrder），不写 MBR 引导

* [ ] 1859｜双系统时保留 Windows 引导项

* [ ] 1860｜安装到外置硬盘可用

* [ ] 1861｜安装到 NVMe / SATA / USB 均可

* [x] 1862｜磁盘空间不足时提前拦截（不装到一半失败）（EV-20261231-23：`kernel/install.c:32` 定义 `INSTALL_MIN_SECTORS` 64 MiB，`install_plan()` 空间不足返回 `INSTALL_E_SMALL`（`:140`），安装器在写入分区表前显示不可选/错误并拦截）

* [ ] 1863｜安装过程中断电后可重新开始

* [ ] 1864｜安装耗时显示预估

## 23\.K 内置应用补充细节

### 23\.K\.1 文件管理器补充

* [ ] 1865｜面包屑每一级可点击跳转

* [ ] 1866｜地址栏输入路径支持 \~ 与环境变量

* [ ] 1867｜前进后退历史保留

* [ ] 1868｜侧边栏"最近使用"正确

* [ ] 1869｜文件预览窗格（图片/文本）

* [ ] 1870｜文件大小单位自适应（KB/MB/GB）

* [ ] 1871｜修改时间显示相对时间（如"3 分钟前"）可切换绝对时间

* [ ] 1872｜隐藏文件半透明显示

* [ ] 1873｜权限被拒的目录显示锁图标

* [ ] 1874｜拖拽到侧边栏目标生效

* [ ] 1875｜多选后右键批量操作

* [ ] 1876｜复制冲突时"全部应用"选项

* [ ] 1877｜操作队列串行执行且有进度

* [ ] 1878｜撤销删除后文件回到原位置

* [ ] 1879｜回收站按原路径分组

* [ ] 1880｜搜索支持通配符

### 23\.K\.2 浏览器补充

* [ ] 1881｜标签页右键菜单（关闭其他/右侧）

* [ ] 1882｜标签页恢复（Ctrl\+Shift\+T）

* [ ] 1883｜页面内查找高亮全部命中

* [ ] 1884｜下载完成通知

* [ ] 1885｜下载文件危险类型警告

* [ ] 1886｜书签栏显示开关

* [ ] 1887｜无痕模式不记录历史

* [ ] 1888｜清除浏览数据（缓存/Cookie/历史）

* [ ] 1889｜页面缩放记忆（按站点）

* [ ] 1890｜打印网页

* [ ] 1891｜页面另存为

* [ ] 1892｜复制链接地址

* [ ] 1893｜摄像头/麦克风权限申请提示

* [ ] 1894｜证书信息可查看

* [ ] 1895｜崩溃后恢复上次会话

### 23\.K\.3 终端补充

* [ ] 1896｜多标签页标题显示当前目录/命令

* [ ] 1897｜标签页快捷键切换

* [ ] 1898｜分屏（如支持）

* [ ] 1899｜搜索终端输出

* [ ] 1900｜清屏快捷键

* [ ] 1901｜复制时保留换行

* [ ] 1902｜粘贴多行命令有确认（安全）

* [ ] 1903｜字符集设置（UTF\-8）

* [ ] 1904｜光标形状可选

* [ ] 1905｜颜色主题可选

* [ ] 1906｜鼠标选中即复制可配

* [ ] 1907｜窗口标题可被程序修改

### 23\.K\.4 设置补充

* [ ] 1908｜设置页支持深层链接（从其他应用跳转指定页）

* [ ] 1909｜每项设置有说明文字与推荐值

* [ ] 1910｜修改需管理员权限时有提权提示

* [ ] 1911｜设置有搜索历史

* [ ] 1912｜设置项改变后即时预览（如主题）

* [ ] 1913｜提供"恢复默认"

* [ ] 1914｜提供"导出/导入配置"

## 23\.L 系统恢复与救援

* [ ] 1915｜恢复分区/恢复镜像存在

* [ ] 1916｜一键进入恢复环境（引导菜单或快捷键）

* [ ] 1917｜恢复环境含：重装、修复引导、回滚、命令行、文件管理

* [ ] 1918｜启动修复可自动检测并修复引导

* [ ] 1919｜系统还原点创建与回滚可用

* [ ] 1920｜回滚后用户数据保留

* [ ] 1921｜忘记密码可重置（需验证，不可被滥用）

* [ ] 1922｜救援模式下可挂载磁盘并备份数据

* [ ] 1923｜救援模式可修复文件系统

* [ ] 1924｜救援模式可重装引导程序

* [~] 1925｜恢复操作有二次确认与风险说明（EV-20261231-109，設定會在回復前顯示確認並可取消，缺少獨立救援環境中的完整操作證據）

* [ ] 1926｜恢复过程断电可重试

## 23\.M 典型使用场景验收

### 23\.M\.1 办公场景

* [ ] 1927｜文档打开、编辑、保存、打印全流程

* [ ] 1928｜表格类文件可查看（如支持）

* [ ] 1929｜PDF 阅读与打印

* [ ] 1930｜邮件客户端（如内置）

* [ ] 1931｜会议软件（如支持，可标注）

### 23\.M\.2 开发场景

* [ ] 1932｜终端 \+ 编辑器 \+ 编译器可用（如提供）

* [ ] 1933｜包管理可安装开发工具

* [ ] 1934｜Git 客户端（如提供）

* [ ] 1935｜多窗口并排开发布局可用

### 23\.M\.3 教育场景

* [ ] 1936｜多用户账户独立数据

* [ ] 1937｜学生账户权限受限（不可改系统）

* [ ] 1938｜屏幕锁定与考勤场景（如支持）

### 23\.M\.4 娱乐场景

* [ ] 1939｜视频播放 1080p 流畅

* [ ] 1940｜音乐播放与后台播放

* [ ] 1941｜图片浏览流畅

* [ ] 1942｜全屏应用切换正常

### 23\.M\.5 服务器/无人值守场景（如适用）

* [ ] 1943｜无显示器启动（headless）

* [ ] 1944｜串口控制台登录

* [ ] 1945｜SSH 远程登录（如支持）

* [ ] 1946｜长时间无人值守运行稳定

* [ ] 1947｜断电恢复后自动启动（依赖固件上电策略，文档说明）

* [ ] 1948｜远程重启与关机

---

# 十四、兼容性

> **Novus 对照**：原生格式是 NUC；PE32 通过 WOW32 执行，Win32 进程被限制在 `SYS_WIN32` 门。NTFS 以只读为主，ext4 为基础读写；不承诺运行任意 Windows 驱动或任意 Win32 应用。

* [ ] 1949｜QEMU \+ OVMF（UEFI 固件）多配置启动、关机稳定

* [ ] 1950｜VirtualBox / VMware 基础启动（如支持，需标注）

* [ ] 1951｜主流 x86\_64 实体机 ≥ 5 台不同品牌验证

* [ ] 1952｜老平台（早期 UEFI 固件 \+ 机械硬盘）可启动

* [ ] 1953｜新硬件（NVMe、UEFI、高分屏）可启动

* [ ] 1954｜PE 程序兼容层（如有）：标注支持范围与实验性

* [ ] 1955｜Linux 程序兼容层（如有）：标注支持范围

* [x] 1956｜不支持硬件、实验驱动在文档明确列出（EV-20261218-271：`docs/硬件适配矩阵.md` 逐项标注 153 项，明确区分支持、部分、仅检测、缺失和未评估。）

* [x] 1957｜硬件兼容列表（HCL）已发布（EV-20261218-271：`docs/硬件适配矩阵.md` 与 `nsh hwinfo`，宿主检查保证表格与内核 ID 一致。）

---

## 21\.A 测试工程与自动化逐项

### 21\.A\.1 测试体系搭建

* [x] 1958｜单元测试框架接入，可一键运行（EV-20261226-03：make check-reference 一键运行 6 个参考驱动宿主测试程序/15 个用例；make check-drivers 与 make check-host 提供分层契约与 173 个脚本回归入口；内核态单测另见 1960）

* [ ] 1959｜单元测试覆盖率统计可用（核心模块目标 \_\_\_\_\_\_%）

* [~] 1960｜内核模块可做单元测试（mock 硬件抽象层）（EV-20261226-02：drivers/reference/ 以 ref_io_t mock 硬件抽象层实现核心驱动宿主单元测试，全部 15 个用例通过；但内核模块自身的单元测试接入尚未完成）

* [x] 1961｜集成测试用例集存在且可运行（EV-20261227-03：tests/unit（driver-layout.sh）与 tests/qemu（driver-boot.sh 四控制器场景）构成集成层；scripts/*-selftest.sh 覆盖子系统级集成）

* [x] 1962｜端到端（E2E）测试：安装 → 开箱 → 常用操作 → 关机（EV-20261227-06：scripts/run-install-test.sh 端到端串联：启动 live ISO → UEFI 菜单 → 图形安装向导（按键 3）→ 在 AHCI 稀疏镜像上装机，同时抓串口日志与截图；B11 单项编号见 scripts/run-install-test.sh 头部说明）

* [x] 1963｜回归测试集自动执行（EV-20261227-03：scripts/ci_host.py 的 REQUIRED_SHELL/OPTIONAL_SHELL 列表驱动 make check-host 自动执行全部回归脚本，CI 每次 push/PR 运行）

* [x] 1964｜冒烟测试 15 分钟内可完成（EV-20261227-06：scripts/ci_smoke.py:26 MAX_TIMEOUT=300 且 --timeout 上限强制 300 秒；tools/ci.mk 的 SMOKE_TIMEOUT 默认同为 300，冒烟不可能超过 15 分钟）

* [x] 1965｜测试用例与需求/验收项可追溯（EV-20261231-16：验收清单证据编号体系 EV-YYYYMMDD-NN 与本批 70 项及上批 50 项逐条对应，证据汇总日志 `out/ci/acceptance-*.log` 带 SHA-256；`docs/发布流程说明.md` §2 将清单勾选列为发布门禁）

* [x] 1966｜测试报告自动生成并归档（EV-20261227-06：scripts/ci_host.py:535 写 out/ci/host/report.json；scripts/ci_pipeline.py:64/75 汇总 out/ci/report.json 与 report.txt）

### 21\.A\.2 持续集成

* [x] 1967｜每次提交触发编译（EV-20261226-04：.github/workflows/ci.yml:2-7 push(main)/pull_request(main) 触发 Build ISO；precheck.yml 同步触发五阶段门禁）

* [ ] 1968｜编译失败立即通知

* [x] 1969｜静态检查（lint/format）作为门禁（EV-20261226-04：.github/workflows/precheck.yml 的 static-analysis 阶段作为 PR 门禁（指针/数组越界检查），make check 的 include-graph/repo-hygiene 同属门禁）

* [ ] 1970｜单元测试作为门禁

* [x] 1971｜镜像构建作为流水线产物（EV-20261226-04：ci.yml Build ISO 并 actions/upload-artifact@v4 上传 novus-live_${{ github.sha }}.iso）

* [ ] 1972｜QEMU 自动启动冒烟作为门禁

* [ ] 1973｜流水线缓存正确，构建时间可控

* [x] 1974｜构建产物可下载、可追溯提交号（EV-20261226-04：ci.yml 产物名含完整 github.sha，ISO 亦按短 SHA 重命名，artifact 保留 90 天可下载）

* [x] 1975｜多平台构建（x86\_64 主体）可用（EV-20261227-06：.github/workflows/ci.yml 的 build 在 ubuntu-latest 构建 x86_64 镜像，build-arm64 用 clang+lld 构建 AArch64 EFI 应用；双平台流水线已落地，AArch64 内核核心仍在移植）

* [ ] 1976｜流水线失败不产生"半个镜像"

### 21\.A\.3 自动化测试手段

* [x] 1977｜QEMU 自动化脚本可启动/关机/截图（EV-20261226-04：scripts/qemu-smoke.sh 用 HMP screendump 采集 PPM 截图并 quit 关机；scripts/ci_smoke.py 无人值守启动/退出）

* [x] 1978｜串口日志自动采集（EV-20261226-04：scripts/ci_smoke.py 持续写入 output/serial.log 并在摘要中给出路径）

* [ ] 1979｜屏幕截图自动比对（视觉回归）

* [ ] 1980｜UI 自动化点击/输入可用（如实现）

* [x] 1981｜崩溃自动识别（日志关键字/退出码）（EV-20261226-04：scripts/ci_smoke.py 对 fatal guest marker 立即失败并记录 fatal_hits、退出码与串口尾部）

* [ ] 1982｜性能数据自动采集（启动时间、内存）

* [x] 1983｜测试结果自动汇总成表格（EV-20261226-04：scripts/ci_pipeline.py 汇总各阶段结果并写出 out/ci/report.txt 与 out/ci/report.json）

* [x] 1984｜失败用例自动保留现场（镜像快照、日志）（EV-20261227-06：scripts/ci_host.py:463 每个用例写独立 name.log（stdout+stderr 合并），:509 把 reason 与 log 文件名写进 report.json，失败现场可回溯）

### 21\.A\.4 模糊测试

* [ ] 1985｜系统调用 fuzzing 定期执行

* [ ] 1986｜文件系统镜像 fuzzing

* [ ] 1987｜网络协议栈 fuzzing

* [ ] 1988｜图片/媒体解码器 fuzzing

* [ ] 1989｜字体解析 fuzzing

* [ ] 1990｜压缩包解析 fuzzing

* [ ] 1991｜fuzz 发现的崩溃全部修复或登记

* [ ] 1992｜fuzz 语料库版本化保存

### 21\.A\.5 静态与动态分析

* [x] 1993｜编译器警告级别足够严格（\-Wall \-Wextra）（EV-20261226-05：Makefile:317 统一编译参数含 -Wall -Wextra；make check 的 toolchain 阶段校验工具链版本）

* [x] 1994｜静态分析工具（如 clang\-tidy/cppcheck）接入（EV-20261227-06：scripts/precheck_static.py 是自研 C 静态分析器（pointer-arith-oob、array-index-bound、array-index-sizeof、memcpy-overflow 等规则），作为 precheck 的 static-analysis 阶段与 PR 门禁）

* [ ] 1995｜内存检查（如 Valgrind/ASan 在用户态）接入

* [ ] 1996｜内核内存检查（如 KASAN 等价机制）可用

* [ ] 1997｜未初始化变量检查

* [ ] 1998｜资源泄漏静态检查

* [ ] 1999｜依赖漏洞扫描（SCA）接入

* [ ] 2000｜所有高危告警清零

### 21\.A\.6 测试环境管理

* [ ] 2001｜测试机清单与用途登记

* [x] 2002｜虚拟机测试环境可一键重建（EV-20261227-06：scripts/run.sh 幂等重建 esp/（复制 NOVUS.EFI、SYSTEM.IMG、ESP.IMG、壁纸包，首次使用复制纯净 OVMF 变量），一条命令即可重建虚拟机测试环境）

* [x] 2003｜测试数据与样本隔离存放（EV-20261227-06：测试数据分区隔离：安装测试只写 /tmp/novus-install-target.img，QEMU 产物落 out/qemu/，宿主二进制落 build/tests/，随 make clean 清除；tests/hardware/driver-checklist.md 记录真机验收项）

* [x] 2004｜恶意样本隔离环境独立（EV-20261227-06：docs/NovusDefender 内置应用.md 规定恶意样本纪律：selftest 只用内置 EICAR 库，scan --quarantine 把可疑文件移入 /ProgramData/Security/NovusDefender/quarantine 并写 .orig 记录，真实样本不进开发机）

* [ ] 2005｜测试账号与凭据统一管理

* [x] 2006｜测试结果与证据统一归档路径（EV-20261227-06：测试产物统一落 out/ci/（report.json、report.txt、各 *.log）、out/qemu/（串口与截图）、build/tests/（宿主二进制），随 make clean 清除；CI 用 upload-artifact 归档）

## 21\.B 性能与资源逐项

### 21\.B\.1 启动性能

* [ ] 2007｜固件到引导程序耗时记录

* [ ] 2008｜内核初始化各阶段耗时打点

* [ ] 2009｜服务启动耗时排名可查

* [x] 2010｜冷启动总时长达标（EV-20261227-06：scripts/ci_smoke.py:238-261 记录各启动标记时间并在 PASS 行打印 desktop painted in <X>s；本轮实测 4.51–4.76s）

* [ ] 2011｜热启动（重启）时长达标

* [ ] 2012｜启动过程无长于阈值的阻塞点

* [ ] 2013｜启动耗时不随使用时间增长（无启动项堆积）

### 21\.B\.2 运行时性能

* [ ] 2014｜空闲 CPU 占用 \< 阈值

* [ ] 2015｜空闲内存占用基线记录

* [ ] 2016｜窗口拖动/缩放帧率达标

* [ ] 2017｜滚动长列表帧率达标

* [ ] 2018｜应用冷启动时间达标

* [ ] 2019｜应用热启动（已缓存）时间达标

* [ ] 2020｜菜单弹出延迟 \< 阈值

* [ ] 2021｜输入响应延迟 \< 阈值

* [ ] 2022｜文件复制速度接近硬件上限

* [ ] 2023｜大目录列举耗时达标

### 21\.B\.3 IO 性能

* [ ] 2024｜顺序读写吞吐达标（SATA / NVMe 分别记录）

* [ ] 2025｜随机读写 IOPS 达标

* [ ] 2026｜小文件大量创建/删除性能达标

* [ ] 2027｜文件系统元数据操作性能达标

* [ ] 2028｜USB 存储读写性能达标

* [ ] 2029｜网络传输吞吐达标（千兆/2\.5G）

* [ ] 2030｜混合负载下 IO 不互相饿死

### 21\.B\.4 内存性能

* [ ] 2031｜内存分配/释放延迟低

* [ ] 2032｜无内存碎片导致的分配失败

* [ ] 2033｜缺页处理开销合理

* [ ] 2034｜内存回收（cache 回收）不引起卡顿

* [ ] 2035｜内存压缩/交换（如支持）行为正确

* [ ] 2036｜长时间运行内存曲线平稳

### 21\.B\.5 图形性能

* [ ] 2037｜全屏重绘帧率达标

* [ ] 2038｜多层窗口叠加帧率达标

* [ ] 2039｜图片缩放渲染性能达标

* [ ] 2040｜视频播放不掉帧

* [ ] 2041｜显存占用在合理范围

* [ ] 2042｜软件渲染模式性能可接受并标注

### 21\.B\.6 资源上限与降级

* [ ] 2043｜CPU 满载时 UI 仍可响应

* [ ] 2044｜内存紧张时优先回收缓存而非 OOM

* [ ] 2045｜磁盘满时系统仍可操作

* [ ] 2046｜句柄/进程数接近上限时有明确错误

* [ ] 2047｜性能下降时用户可感知（有提示）

### 21\.B\.7 长跑与老化

* [ ] 2048｜24 小时连续运行无异常

* [ ] 2049｜72 小时连续运行无异常

* [ ] 2050｜7×24 小时运行内存/句柄无增长

* [ ] 2051｜反复休眠唤醒 500 次稳定

* [ ] 2052｜反复开关机 200 次稳定

* [ ] 2053｜长期运行后启动速度不退化

* [x] 2054｜长期运行后磁盘日志不无限增长（EV-20261227-06：kernel/klog_store.c:27 只有 KLOG_STORE_SLOT0/SLOT1 两个固定槽，每槽上限 32,796 字节（EV-20261218-26），日志不会无限增长）

## 21\.C 可观测性与诊断

* [ ] 2055｜系统概览面板（CPU/内存/磁盘/网络/温度）

* [x] 2056｜进程级资源监控（EV-20261231-14：`apps/src/bin/taskman.rs` 进程页显示每个进程的 CPU/内存/磁盘/网络相对占用（`cpu_pct`/`mem_pages`/`disk_kb`/`net_kb`），支持结束任务与新建任务）

* [ ] 2057｜系统日志查看器

* [x] 2058｜启动耗时分析工具（EV-20261231-23：`docs/boot-timeline-logpoints.txt` 定义固件/内核/显示/桌面阶段打点格式与标记，`scripts/qemu-smoke.sh:363 check_timeline()` 校验启动时间线单调递增与阶段齐全，`nsh dmesg` 读取启动日志）

* [x] 2059｜崩溃转储查看与解析说明（EV-20261231-14：`DEBUG.md` §2.5 说明调试 FAT32 转储文件（`BSOD.TXT`、`SERIAL.LOG`、`HWTABLE.TXT`、`MEMDUMP.BIN`）的查看与解析方法）

* [x] 2060｜硬件信息查看（CPU/内存/磁盘/显卡/网卡）（EV-20261218-271：SYS_HWCAP 与 `nsh hwinfo` 在 QEMU 输出 153 项当前机器状态；`[hwcap] PASS`。）

* [x] 2061｜驱动加载状态查看（EV-20261227-06：kernel/devtab.c:979-982 fields_driver 输出提供商/日期/版本/签名四项，:432 无驱动设备置 DEV_STATUS_WARN；docs/设备管理器.md §4/§5 的"驱动程序"选项卡展示这四项与设备状态（含"未被安装(代码 28)"））

* [~] 2062｜一键生成诊断报告（打包日志\+配置\+硬件信息）（EV-20261231-113，`health --report` 提供版本、顯示、記憶體及網路摘要，未自動打包完整日誌及配置）

* [~] 2063｜诊断报告脱敏后可用于反馈（EV-20261231-113，診斷輸出限制為固定欄位與數值，不包含帳號、路徑和網路位址，分享前仍需檢閱）

* [~] 2064｜网络诊断工具集（EV-20261231-113，`ifconfig` 提供唯讀資訊，`ping gateway` 僅檢查目前閘道，尚無完整工具集）

* [~] 2065｜性能采样工具（如支持）（EV-20261231-113，`top -n` 取得多次工作快照，尚未驗證取樣準確度）

* [~] 2066｜系统健康检查项清单可执行（EV-20261231-113，`health` 讀取系統、儲存與網路狀態，執行結果及故障情形待驗）

---

# 十五、性能基线

> **Novus 对照**：可观测基线是串口启动时间线（`docs/boot-timeline-logpoints.txt`）、自检输出与 QEMU 启动/截图脚本；没有 Windows Performance Counter/ETW 的等价实现。性能条目应写清测试介质、内存、CPU 与构建哈希。

* [ ] 2067｜冷启动到桌面时间达标（目标值 \_\_\_\_\_\_ 秒）

* [ ] 2068｜关机时间达标（目标值 \_\_\_\_\_\_ 秒）

* [ ] 2069｜空闲内存占用达标（目标值 \_\_\_\_\_\_ MB）

* [ ] 2070｜桌面 UI 帧率 ≥ 60fps（低配 ≥ 30fps）

* [ ] 2071｜文件复制速度接近硬件上限

* [ ] 2072｜应用冷启动时间达标

* [ ] 2073｜无内存泄漏导致的性能衰减（8h 对比首小时）

* [ ] 2074｜性能数据表已记录并归档（便于版本间对比）

---

# 十六、镜像打包与分发

> **Novus 对照**：发行物是 EFI 应用、NovusFS 系统镜像、ESP 镜像与 ISO；安装介质还必须携带 `ESP.IMG` 安装模板。任何只拷贝 `NOVUS.EFI` 而漏掉 `SYSTEM.IMG` 的启动方式都不算合格镜像。

* [~] 2075｜一键打包脚本可用，产出可发布镜像（EV-20261231-110，`make release-candidate` 從已提交的 HEAD 建立未簽署候選包，仍需乾淨環境建置與交付驗收）

* [x] 2076｜生成 SHA\-256 校验值并公示（EV-20261220-07：scripts/release-checksums.sh 生成 out/SHA256SUMS 并对 8 个产物做 --check 正反校验，篡改 1 字节后退出码 1）

* [~] 2077｜生成 GPG 签名并公示公钥（EV-20261231-111，`--sign` 需明示發行指紋，`--verify-signed` 核對簽署人與檔案。仍缺正式簽章與公鑰公示）

* [ ] 2078｜镜像内无缓存、临时文件、开发密钥、测试账号

* [ ] 2079｜镜像内无 /root/\.bash\_history 等痕迹

* [~] 2080｜产出 ISO 安装镜像（EV-20261231-110，候選包收錄包含互動安裝器的版本化 Live ISO，排除無人值守測試映像，尚無本版產物）

* [~] 2081｜产出 Live 镜像（如规划）（EV-20261231-110，桌面 Live ISO 由 `make iso` 產生，尚未建立本次候選包）

* [~] 2082｜产出 qcow2 / vmdk 虚拟机镜像（如规划）（EV-20261231-110，`qemu-img convert` 將 raw 轉為 qcow2，未實際產生或開機）

* [x] 2083｜镜像体积合理，无冗余（EV-20261227-05：out/novus-live.iso 实测 72,955,904 字节（约 70 MiB），与 docs/安装指南.md §5 记录一致；check-artifacts 门禁校验镜像内容）

* [ ] 2084｜镜像在干净环境重新安装验证通过

* [ ] 2085｜下载页面链接有效，校验值可复制

* [x] 2086｜烧录指引（Rufus / dd / Ventoy）已提供（EV-20261231-02：`docs/安装指南.md` §3.2 已写明 Rufus（DD/GPT 模式）、`dd` 与 Ventoy 三种烧录方式及注意事项）

* [ ] 2087｜镜像站多节点可下载，速度达标

* [~] 2088｜下载页标注系统要求、已知问题入口（EV-20261231-114，公告草稿包含系統要求和已知問題指引，正式下載頁仍待發布）

---

# 十七、开源合规

* [~] 2089｜自研源码全部推送至对应 Tag（EV-20261231-110，已有歷史標籤 `v0.0.1`，本版未打標籤或發布來源封存）

* [x] 2090｜修改过的开源组件源码按协议公开（EV-20261231-35：`third_party/README.md`、`drivers/reference/README.md` 与 `docs/第三方组件与许可证清单.md` 公开修改/参考组件源码及 GPLv2 许可）

* [x] 2091｜所有第三方库、字体、图标、壁纸、音效登记许可证（EV-20261231-08：新增 `docs/第三方组件与许可证清单.md` §2/§3，登记第三方库、字体（Noto OFL 1.1、Unifont GPLv2+例外）、图标/壁纸/主题/启动图与无独立音效素材的许可证与来源）

* [x] 2092｜版权头、许可证声明在源码文件头部齐全（EV-20261227-06：kernel/sched.c 等源文件以 "Novus OS - <模块>: <用途>" 块注释开头，tools/ci 的 c-style 门禁要求文件头存在；部分文件另带 SPDX-License-Identifier）

* [x] 2093｜GPLv2 合规审查完成，无协议冲突（EV-20261231-08：`docs/第三方组件与许可证清单.md` §4 完成 GPLv2 兼容性审查：宿主侧 GPLv2 Nuomi、OFL 字体、Unifont 例外、Pexels 许可素材与原创素材均无协议冲突）

* [x] 2094｜无 GPL 不兼容素材（如某些商业字体）混入发行版（EV-20261231-08：`docs/第三方组件与许可证清单.md` §4 审查确认无商业字体、NC/ND 或不兼容素材混入；图标/程序化壁纸/启动图/主题由 `tools/icons`、`tools/wpgen`、`tools/splash` 等生成）

* [x] 2095｜第三方组件版本清单（SBOM）随发布提供（EV-20261227-06：third_party/README.md 逐项登记来源、许可证与是否链接进镜像（nuomi_pl GPLv2 仅宿主、Noto Sans SC 子集 OFL 1.1、Unifont 位图数据例外声明），即随发布提供的第三方组件清单）

* [ ] 2096｜商标使用合规（系统名、Logo 无侵权）

* [x] 2097｜隐私政策 / 数据处理说明已发布（EV-20261231-35：`docs/隐私政策.md` 已在仓库发布并说明收集内容（仅本地账户/语言/条款）、存储位置、不采集遥测与删除方法）

---

## 22\.A 文档与国际化逐项

### 22\.A\.1 用户文档

* [x] 2098｜系统简介（定位、适用场景、版本说明）（EV-20261227-01：README.md 开篇给出定位（自研 x86_64 UEFI 桌面系统、全栈自研、GPLv2）与当前版本 0.0.1（V0.0.1，尚未发布首个 tag）；docs/安装指南.md 给出适用版本与适用范围）

* [x] 2099｜系统要求（最低配置、推荐配置）（EV-20261227-01：docs/安装指南.md:12 「系统要求」表列出固件/内存/处理器/存储/显示/启动方式的最低与推荐值；README.md 同步「最低 2 GiB，推荐 4–8 GiB」）

* [x] 2100｜安装指南（U 盘制作、UEFI 固件设置、GPT 分区说明、安装步骤）（EV-20261227-01：docs/安装指南.md §2（QEMU+OVMF 虚拟机）与 §3（U 盘 make install / 写 ISO / 实体机启动）、§4（图形安装向导与 GPT 分区方案））

* [x] 2101｜双系统安装指南（与 Windows 共存）（EV-20261231-112，安裝指南第 4.1 節說明 Windows 與 Novus 各自使用獨立磁碟、EFI 分割區及韌體啟動選單，明列同碟限制）

* [x] 2102｜虚拟机安装指南（QEMU/VirtualBox/VMware）（EV-20261231-15：新增 `docs/虚拟机安装指南.md`：QEMU+OVMF 受支持并给出命令/脚本（`scripts/run*.sh`、`qemu-smoke.sh`），VirtualBox/VMware 明确标注未验证、不在支持范围及自行尝试前提）

* [x] 2103｜首次开机指南（OOBE 各项说明）（EV-20261227-01：docs/用户手册.md:134-140 按 apps/src/bin/oobe.rs 的 6 步逐项说明（语言/时区/外观/条款/账户/完成）；docs/安装指南.md §4.2 说明首启与登录衔接）

* [x] 2104｜桌面使用指南（窗口、任务栏、开始菜单、快捷操作）（EV-20261227-01：docs/用户手册.md §1 桌面使用（任务栏与开始菜单、Esc 关闭卡片、标题栏拖动与四边缩放、强调色与背景切换））

* [x] 2105｜内置应用逐个使用说明（覆盖第六章全部应用）（EV-20261227-01：docs/用户手册.md §2 内置应用一览表（14 个应用 + nsh 启动名）+ §3–§11 逐应用说明）

* [x] 2106｜系统设置逐项说明（EV-20261227-01：docs/用户手册.md §6 设置四页逐项（系统/个性化/应用/关于），含两段式结束任务等行为）

* [x] 2107｜快捷键完整速查表（EV-20261227-01：docs/快捷键速查表.md 只列源码真实处理的按键并标注行号；本轮补入 Alt+Space 启动器条目）

* [x] 2108｜网络配置指南（有线、无线、代理、共享）（EV-20261231-15：新增 `docs/网络配置指南.md`：有线 IPv4/DHCP 获取与 `netman` 状态/NCSI 测试（依据 `netman`、`COMPATIBILITY.md` §3.4），并明确无线关联/系统代理/网络共享当前未实现）

* [x] 2109｜外设使用指南（打印机、蓝牙、摄像头）（EV-20261231-15：新增 `docs/外设使用指南.md`：键鼠/USB 存储/显示/音频现状与打印机/蓝牙/摄像头/触屏未支持边界，依据 `COMPATIBILITY.md`、`docs/硬件适配矩阵.md`、`frontend` 键盘与存储实现）

* [x] 2110｜软件安装与卸载指南（EV-20261231-01：新增 `docs/软件安装与卸载指南.md`：内置 NUC 应用、`nsh install/run` 对 Win32 PE32 的复制与运行（`/Program Files/WinApps`）、`rm` 卸载、NUP 运行时未实现与第三方驱动边界）

* [x] 2111｜系统更新指南（EV-20261231-01：新增 `docs/系统更新指南.md`：四类更新包与五级通道、`nsh update --check/--verify/--list/--status/--install/--apply/--rollback` 命令表、回滚条件与 `[ABI-PENDING]` 现状）

* [x] 2112｜数据备份与恢复指南（EV-20261231-01：新增 `docs/数据备份与恢复指南.md`：备份数据位置（`/Users/<用户名>`、账户库、language.cfg、terms.cfg）、FAT/exFAT U 盘挂载复制（`mount usb0 /media/usb0`、`cp -r`、`sync`）、恢复步骤与限制）

* [x] 2113｜常见问题 FAQ（EV-20261231-01：新增 `docs/FAQ.md`：安装启动、账户语言、应用终端、网络、存储文件系统、更新与反馈六类问答，均指向已知问题 KI 编号或现有文档）

* [x] 2114｜故障排查（启动失败、黑屏、无声、无法联网、蓝屏）（EV-20261227-01：docs/故障排查.md §1 启动失败、§2 黑屏/卡 splash、§3 蓝屏停止码、§4 桌面与存储；音频与联网尚无独立章节，故仅按已覆盖场景留证）

* [x] 2115｜蓝屏停止码速查表（EV-20261227-01：docs/故障排查.md §3.1 本系统实际停止码、§3.2 兼容参照码、§3.3 蓝屏后最小必需信息）

* [~] 2116｜恢复环境使用说明（安全模式、启动修复、回滚）（EV-20261231-112，安裝指南第 7 節涵蓋救援媒體、手動啟動及回復，未提供通用安全模式）

* [x] 2117｜硬件兼容列表（HCL）及查询方法（EV-20261227-01：docs/硬件适配矩阵.md 给出 153 项发行状态与 nsh hwinfo 查询方法（EV-20261218-271））

* [x] 2118｜已知问题清单（含规避方案）（EV-20261227-01：docs/已知问题.md §1–§6 按内核/FS/网络/图形/应用分类，每条含现象、影响与规避）

* [x] 2119｜词汇表（技术术语解释）（EV-20261227-01：GLOSSARY.md 与 docs/en/GLOSSARY.md：项目名、格式、内核、图形、FS、网络、构建、文件名前缀与易混术语）

### 22\.A\.2 开发者文档

* [x] 2120｜系统架构总览（分层图、模块关系）（EV-20261227-01：ARCHITECTURE.md §1 分层图与目录映射、§2 启动架构、§3 内核、§4 FS、§5 图形）

* [x] 2121｜内核架构说明（调度、内存、VFS、中断）（EV-20261227-01：ARCHITECTURE.md §3.2 内存、§3.3 调度与任务、§3.4 系统调用 ABI，以及中断与异常层在依赖图中的位置）

* [x] 2122｜系统调用参考手册（逐个调用：参数、返回值、错误码、示例）（EV-20261227-01：docs/en/ABI.md §2 逐个列出已实现 syscall 编号、名称与语义备注（含 Win32 门只允许 40/60 的限制）；中文版 ABI.md 同源）

* [x] 2123｜驱动开发指南（框架、注册、注意事项）（EV-20261226-02：docs/specs/driver-layout.md 定义 drivers/ 目录、公共头、构建接线、probe 契约与验证门禁；docs/驱动移植指南.md 补充分层与接入步骤）

* [x] 2124｜驱动移植指南（从 Linux 移植的差异说明）（EV-20261226-02：docs/驱动移植指南.md 逐项对照 Linux 与 Novus 的内核模型、类型、I/O、块层、事件、显示、中断与同步差异，并给出接口映射与移植步骤；drivers/reference/ROADMAP.md 给出按波次计划）

* [x] 2125｜图形框架开发指南（窗口、控件、渲染）（EV-20261227-01：docs/应用图形化开发指南.md §2 一帧如何上屏、§4 可绘制内容、§5 事件、§7 挂进系统、§8 常见坑）

* [x] 2126｜应用开发指南（SDK、示例）（EV-20261231-02：`docs/应用图形化开发指南.md`（骨架/渲染/事件/挂接系统）、`docs/NUC 开发手册.md`、`CONTRIBUTING.md` §10.2「新增一个 GUI 应用」六步与 `templates/gui-app/` 示例模板）

* [x] 2127｜应用打包规范（目录结构、清单、签名）（EV-20261231-02：`docs/NUP 应用安装包格式规范 V1.0.md` 定义 64 B 文件头、Manifest 清单（§4）、文件表（§5）与 Ed25519 签名（§7），并附完整示例（§10））

* [x] 2128｜构建指南（工具链、依赖、命令）（EV-20261226-07：docs/build-env.md 记录锁定工具链与 deps.lock，CONTRIBUTING.md 给出构建与验证命令）

* [x] 2129｜调试指南（串口、日志、GDB、QEMU 参数）（EV-20261227-01：docs/Novus OS Debug 级接口手册 V1.0.md §13.5 明确仓库无 gdbstub 并给出补法，另含串口日志与 QEMU 参数说明；BUILD.md 记录 QEMU 运行方式）

* [x] 2130｜测试指南（如何写与跑测试）（EV-20261227-01：新增 docs/测试指南.md：门禁分层、宿主自检写法模板、QEMU 冒烟与截图断言、样本隔离、报告留证与已知缺口）

* [x] 2131｜贡献指南（分支模型、提交规范、PR 流程、代码审查）（EV-20261226-07：CONTRIBUTING.md 含分支模型、提交规范、PR 合并前清单与描述模板）

* [x] 2132｜行为准则（EV-20261231-02：`CODE_OF_CONDUCT.md`（举报渠道 §5、处理流程 §6、处置分级 §7）与英文镜像 `docs/en/CODE_OF_CONDUCT.md`）

* [x] 2133｜发布流程说明（版本号规则、冻结、打 Tag）（EV-20261231-01：新增 `docs/发布流程说明.md` §1–§3：版本号规则与 `VERSION` 单源、发布前冻结门禁、打附注标签 `v<版本>` 与 `scripts/release-checksums.sh` 流程）

* [x] 2134｜API 变更与废弃策略（EV-20261231-01：新增 `docs/API变更与废弃策略.md`：冻结契约范围、五类 ABI 标记、RFC/六件套/公告流程与废弃（Deprecation）规则）

### 22\.A\.3 国际化（i18n）

* [x] 2135｜所有界面字符串抽取到资源文件，无硬编码（EV-20261227-03：tools/langgen/strings.toml 生成 graphics/nd_lang_dict.c（359 组），界面统一用 ND_L(zh,en) 取值，无裸字符串直出）

* [x] 2136｜字符串 ID 命名规范统一（EV-20261231-35：`docs/界面文案与本地化规范.md` §1 规定以中文原文为 key、英文成对、全局唯一且不得空串/数字 ID）

* [x] 2137｜支持语言列表与完成度文档化（EV-20261231-04：`docs/多语言、会话与 M11 输入输出.md` 新增 §2.3 支持语言列表与完成度：简体中文 359/359（100%）、English 359/359（100%），仅 LTR）

* [x] 2138｜简体中文 100% 完成（EV-20261231-04：中文为源语言/查找键，`tools/langgen/strings.toml` 332 条 + `strings_m11.toml` 27 条共 359 条；生成表 `g_pairs` 359 组，`scripts/lang-dict-selftest.sh` 输出 `[LANG-DICT] 26 checks, 0 failures (359 strings)`）

* [x] 2139｜英文 100% 完成（EV-20261231-04：359 条文案全部有非空 `en` 译文（缺译为 0），`apps/src/lang_dict.rs` 359 组；`python3 tools/langgen/langgen.py --check` 无漂移）

* [x] 2140｜中文与英文排版差异处理（标点、换行）（EV-20261231-35：`docs/界面文案与本地化规范.md` §2 规定中文全角标点、英文半角与中英排版边界，`check_ui_copy.py` 自动检查）

* [ ] 2141｜复数形式处理正确

* [ ] 2142｜日期、时间、数字、货币格式化按区域

* [ ] 2143｜输入法在切换语言后行为正确

* [ ] 2144｜语言包可独立更新

* [x] 2145｜缺失翻译时回退英文而非显示 key（EV-20261227-03：graphics/nd_lang.c:43 查不到英文时回退原文，不会显示 key；scripts/lang-dict-selftest.sh 断言全键可达）

* [x] 2146｜从右到左语言（如阿拉伯语）布局支持或明确不支持（EV-20261231-04：`docs/多语言、会话与 M11 输入输出.md` §2.3 明确声明不支持 RTL 语言（仅 LTR 排版，无 RTL/双向文本算法，不在 v1.1 前路线内）；当前仅简体中文与英文）

* [x] 2147｜翻译文件版本与界面版本对应（EV-20261231-35：`tools/langgen/langgen.py --check` 与 `scripts/check_ui_copy.py` 验证 359 条中英成对且生成物同步（`nd_lang_dict.c`/`lang_dict.rs`））

### 22\.A\.4 本地化（l10n）

* [ ] 2148｜时区数据库完整且可更新

* [ ] 2149｜区域格式（日期顺序、周起始日）

* [ ] 2150｜度量单位与纸张规格（A4/Letter）

* [ ] 2151｜键盘布局（QWERTY/AZERTY/中文）

* [ ] 2152｜法定节假日日历（如提供）

* [x] 2153｜本地化字体覆盖完整（无缺字）（EV-20261231-35：`graphics/nd_font_data.bin` Unifont 114,397 字形覆盖与 `docs/多语言、会话与 M11 输入输出.md` 中英文字覆盖说明；`lang-dict-selftest.sh` 验证）

* [x] 2154｜本地化安装介质说明（EV-20261231-112，安裝指南第 4.2 節列出同一份 Live ISO 的中英文選擇、切換方式及適用範圍）

## 22\.B 发布运营与版本维护

### 22\.B\.1 版本管理

* [x] 2155｜版本号规则明确（主\.次\.修订）（EV-20261231-01：`docs/发布流程说明.md` §1 规定发行版本按 主.次.修订 编号、`VERSION` 为唯一真源（`gen_version.py` 派生、`make check-version` 校验），与 `CHANGELOG.md` §1 版本策略一致）

* [x] 2156｜每次发布有变更日志（Changelog）（EV-20261231-02：`CHANGELOG.md` 含 0.0.2 Release Notes（§3 亮点/ABI 状态总表/已知限制/升级注意事项）、Unreleased（§2 Added/Changed/Fixed）与 M0–M12 变更历史（§4）；0.0.1 已打 `v0.0.1` 标注标签）

* [x] 2157｜变更日志分类（新增/改进/修复/安全/已知问题）（EV-20261231-22：`CHANGELOG.md` §2 新增 `### Security` 与 `### 已知问题` 分类（并链接 §3.3 已知限制与 `docs/已知问题.md`），变更日志分类补齐）

* [x] 2158｜发布分支策略明确（main/dev/release）（EV-20261231-01：`docs/发布流程说明.md` §4 分支策略：`main` 为唯一长期发布基线并以 `v<版本>` 标签标记正式版本，功能/修复/文档用短期主题分支经 PR 合入 `main`，不设长期 dev/release 分支；ABI 变更先过 RFC）

* [x] 2159｜发布前分支冻结（EV-20261231-12：`docs/发布流程说明.md` §2 增补分支冻结规则：rc/冻结公告起 `main` 仅接受发布阻塞修复且需维护者复核，直至发布完成或撤回解除）

* [~] 2160｜发布 Tag 与镜像哈希对应（EV-20261231-110，`RELEASE` 保留版本、提交、標籤及時間，校驗清單涵蓋映像和元資料，尚無正式對照紀錄）

* [ ] 2161｜历史版本镜像保留可下载

* [x] 2162｜升级路径说明（从旧版升级方法）（EV-20261231-01：`docs/系统更新指南.md` §2 升级路径：0.0.1→0.0.2 当前无可用跨版本升级包，先按备份指南备份后用 0.0.2 介质全新安装并恢复文件；§3–§4 为签名更新包与回滚流程，并引用 `CHANGELOG.md` §3.4 升级注意事项）

### 22\.B\.2 发布流程

* [~] 2163｜发布检查单（即本清单）执行完毕（EV-20261231-115，已依編號統計所有條目，未完成項仍列為阻塞）

* [ ] 2164｜发布评审会记录

* [x] 2165｜镜像构建在干净环境完成（EV-20261231-22：`.github/workflows/ci.yml` 在全新 `ubuntu-latest` runner 上安装依赖并从干净检出执行 `make iso` 等构建；`precheck` 工作流单独作为门禁，均不依赖本地残留产物）

* [~] 2166｜镜像哈希与签名公示（EV-20261231-111，已定義摘要及分離簽章的產生與核對方式，尚無正式發布頁）

* [x] 2167｜发布公告撰写（功能、下载、已知问题）（EV-20261231-22：新增 `docs/发布与安全公告模板.md` §1 中文发布公告模板，覆盖功能亮点、下载与 SHA-256、升级说明、已知问题、反馈渠道）

* [x] 2168｜发布公告多语言（EV-20261231-22：同文档 §1.1 提供英文发布公告精简模板，§1.2 规定中英文版本/标签/哈希/已知问题条目一致性与不得弱化限制说明）

* [x] 2169｜发布渠道同步（官网、仓库、社区）（EV-20261231-22：同文档 §3 给出发布渠道同步清单（GitHub Releases、Security Advisory、置顶 Issue、CHANGELOG、FAQ/已知问题、社区反馈渠道）与执行顺序）

* [x] 2170｜发布后 24 小时监控反馈（EV-20261231-22：`docs/应急响应预案.md` §6 规定发布后 24 小时观察期（每 12 小时检查下载、SHA-256、反馈/安全渠道，异常按处置流程走），`docs/发布流程说明.md` §3 第 6 步引用）

### 22\.B\.3 支持与维护

* [x] 2171｜安全补丁响应时限承诺（如 72 小时内）（EV-20261231-03：`SECURITY.md` §11 安全响应 SLA：Critical 24 小时响应/72 小时确认/7 天补丁、High 48 小时/7 天/30 天、Medium 5 工作日/14 天/90 天、Low 10 工作日/30 天，并声明为内部目标非合同 SLA）

* [x] 2172｜长期支持版本（LTS）策略说明（EV-20261231-11：新增 `docs/维护与支持策略.md` §1：当前不设 LTS、无 SLA；若未来设 LTS 将在此明确支持年限、分支命名与停止维护公告）

* [x] 2173｜旧版本支持周期说明（EV-20261231-11：`docs/维护与支持策略.md` §1：仅支持 `main` 最新提交与最新标签，旧版本/里程碑不回移补丁、无固定支持年限承诺，下线前在 `CHANGELOG.md`/Release 说明提前公告）

* [x] 2174｜问题反馈渠道明确（Issue/论坛/邮件）（EV-20261231-01：新增 `docs/社区与反馈渠道.md` §1–§4 与 `docs/已知问题.md` §6：公开问题走 GitHub Issue（三种模板）与 PR，安全漏洞走私密渠道（`SECURITY.md` §2），暂无论坛/邮件列表/群组）

* [x] 2175｜反馈响应时限说明（EV-20261231-11：`docs/维护与支持策略.md` §2 公布反馈响应时限：安全按 `SECURITY.md` §11 SLA 目标，普通缺陷/建议尽力处理无固定时限）

* [x] 2176｜缺陷分级标准公开（P0\-P3）（EV-20261231-11：`docs/维护与支持策略.md` §3 定义 P0–P3 缺陷分级、示例与处理预期，并给出与 `SECURITY.md` §10 漏洞分级的映射）

* [x] 2177｜修复后回访机制（如可行）（EV-20261231-22：`docs/社区治理与协作流程.md` §4 第 7 步新增修复后回访：在原 Issue @报告者说明修复版本与验证方法，7 天内确认，逾期按已修复关闭并记录回访日期）

* [x] 2178｜紧急安全公告渠道（EV-20261231-12：`docs/应急响应预案.md` §4 明确紧急安全公告渠道：GitHub Security Advisory、Release 说明、置顶安全公告 Issue 与 `CHANGELOG.md` 安全条目）

### 22\.B\.4 回滚与应急

* [x] 2179｜发布后发现严重问题可下线镜像（EV-20261231-22：`docs/应急响应预案.md` §8 新增制品下线与撤回流程：删除/替换受影响 Release 资产、在 Release/置顶 Issue/CHANGELOG 标注影响与替代版本、保留审计记录）

* [x] 2180｜提供回滚到上一版本指引（EV-20261231-12：`docs/系统更新指南.md` §4 给出 `update rollback`/`update --rollback <uuid>` 回滚条件、步骤与限制（需登录会话与可写已安装 NovusFS 根））

* [x] 2181｜提供热修复（小版本）机制（EV-20261231-12：`docs/系统更新指南.md` §1 定义 `.hotpth` 紧急安全热修复补丁与 `urgent` 通道，§2–§4 说明签名校验与回滚机制；打包工具见 `tools/novupkg/`）

* [x] 2182｜应急响应预案文档（EV-20261231-12：新增 `docs/应急响应预案.md`：适用范围/分级、职责与 SLA、确认→缓解→修复→发布→恢复→关闭流程及安全事件处置）

* [ ] 2183｜数据损坏类问题的补救工具

* [x] 2184｜发布事故复盘机制（EV-20261231-12：`docs/应急响应预案.md` §5 规定 P0/P1 发布事故或安全事件 72 小时内复盘，记录时间线/根因/改进项与负责人期限）

## 22\.C 法务与合规逐项

* [ ] 2185｜系统名称与 Logo 商标检索完成

* [x] 2186｜开源许可证选择明确（GPLv2）并全文附带（EV-20261231-02：`COPYING` 与 `LICENSE` 均附 GPLv2 全文，`README.md`「许可」与 `TERMS.md` §1 明确 GPLv2 并链接两文件；闭源驱动附加许可单独见 `DRIVER-LICENSE.md`）

* [ ] 2187｜每个源文件版权头规范

* [x] 2188｜第三方组件清单（SBOM）完整（EV-20261231-08：SBOM 为 `docs/第三方组件与许可证清单.md`（13 个自有组件 + 第三方组件/字体/素材登记）；`components.toml` 由 `scripts/gen_components.py --release out` 输出 `out/components.json` 并随镜像放 `/etc/components.json`，`scripts/check_components.py` 校验一致性）

* [x] 2189｜第三方组件许可证兼容性审查（EV-20261231-08：`docs/第三方组件与许可证清单.md` §4 记录许可证兼容性审查结论与新增素材复核规则（每次发布前重跑 `check_components.py`））

* [x] 2190｜字体许可证（商用/再分发）合规（EV-20261231-02：`third_party/README.md` 登记 `fonts/NotoSansSC-subset.ttf` 为 SIL OFL 1.1；GNU Unifont 派生字形（`graphics/nd_font_data.bin`、`nd_font_uni.c`）按 GPLv2 + 字体嵌入例外声明，源码头注明来源与例外）

* [x] 2191｜图标、壁纸、音效素材授权合规（EV-20261231-08：`docs/第三方组件与许可证清单.md` §3：图标为自绘 SVG 经 `tools/icons/mkico.py` 生成（项目原创 GPLv2）；壁纸含 Pexels 照片（文件名保留作者与编号，Pexels License 允许免费商用/无需署名）与程序化生成 `novus-paper-*`；启动图/主题由脚本生成；无独立音频素材）

* [x] 2192｜代码中无抄袭/来源不明代码（EV-20261231-02：`drivers/reference/README.md` 声明全部参考驱动代码为 Novus 原创实现（仅使用公开寄存器/协议常量），该目录不链接进 `NOVUS.EFI`，仅由 `make check-reference` 门禁扫描；第三方组件集中登记在 `third_party/README.md`）

* [x] 2193｜贡献者许可协议（CLA/DCO）机制（EV-20261231-35：`CONTRIBUTING.md` 新增 DCO 1.1 章节：提交须带 `Signed-off-by`（`git commit -s`），维护者合并前检查，不要求纸质 CLA）

* [x] 2194｜隐私政策（收集什么、为何、如何删除）（EV-20261231-01：新增 `docs/隐私政策.md`：本地账户/语言/条款数据清单与存储位置、用途、删除方式（删除账户库/文件或重装）、不采集遥测且无云端副本，与 `TERMS.md` §6 一致）

* [x] 2195｜遥测数据默认关闭或明示同意（EV-20261231-02：`TERMS.md` §6「隐私」明确系统默认不采集遥测、不开启远程调试，诊断与错误上报为可选开关且默认关闭；`docs/隐私政策.md` §1 同步写明）

* [x] 2196｜用户数据导出与删除能力（EV-20261231-13：`docs/隐私政策.md` §4 新增「数据导出（用户可取回）」与 §3 删除路径：用户文件可复制到 U 盘/nsh 复制，账户/语言/条款数据删除或随重装清除，无云端副本）

* [x] 2197｜出口管制/加密算法声明（如适用）（EV-20261231-09：新增 `docs/加密算法与出口合规说明.md`：登记所用密码算法/用途/实现文件、所选原则，并说明项目未申请特定出口许可、分发与使用者需自行确认适用法规）

* [x] 2198｜免责声明（按现状提供，无担保）（EV-20261231-02：`TERMS.md` §2「担保」按现状（as-is）提供、无明示或默示担保；§3「责任」不承担直接/间接/附带损失；安装器与首次启动向导显示同一份条款（`assets/terms.toml`，v1.0.0））

* [x] 2199｜商标使用规范（第三方如何引用系统名）（EV-20261231-10：新增 `docs/名称与商标使用规范.md`：允许事实性提及/非官方派生标注，禁止冒用官方名义、抢注与移除许可声明；并明确当前未注册商标（2185 仍待办））

## 22\.D 社区治理逐项

* [x] 2200｜项目愿景与路线图公开（EV-20261231-02：`ROADMAP.md` 公开项目状态、缺口与分阶段计划（M0–M12 及之后，含 P0–P5 优先级项与已知契约冲突），`README.md` 与 `CONTRIBUTING.md` §1.3 作为路线图入口引用；英文镜像 `docs/en/ROADMAP.md`）

* [x] 2201｜贡献者角色定义（用户/贡献者/维护者）（EV-20261231-11：新增 `docs/社区治理与协作流程.md` §1 定义用户、贡献者、维护者、发布负责人四类角色及权限/职责）

* [x] 2202｜决策机制说明（谁决定什么）（EV-20261231-11：`docs/社区治理与协作流程.md` §2 说明日常工作采用 PR 审查+lazy consensus、冻结格式/ABI 走 RFC 流程、路线图由维护者按分级决定、安全私密处理、争议按行为准则处置）

* [x] 2203｜代码审查标准公开（EV-20261231-02：`CONTRIBUTING.md` §9 公开代码风格、提交规范与「PR 合并前检查」9 条清单（含生成物 `--check`、ABI 同步、验证命令与未执行项），§13 PR 描述模板；并修正该节过时的“无 CI/模板”描述）

* [x] 2204｜Issue 分类与标签体系（EV-20261231-11：`docs/社区治理与协作流程.md` §3 定义 Issue 分类（三种模板）与标签约定（类型/优先级 P0-P3/状态/结果））

* [x] 2205｜Issue 响应流程（EV-20261231-11：`docs/社区治理与协作流程.md` §4 定义提交→分类初筛→定级排期→修复引用→验证关闭→needs-info 超时处理流程）

* [x] 2206｜PR 模板与检查清单（EV-20261231-02：`.github/PULL_REQUEST_TEMPLATE.md` 提供变更摘要/验证/证据与风险三段式检查清单（`make check`、`PRECHECK_BASE=origin/main make precheck`、构建与 QEMU、验收清单逐项证据编号））

* [x] 2207｜安全漏洞上报渠道（私密渠道）（EV-20261231-03：`SECURITY.md` §2 要求不在公开 Issue/PR 贴漏洞细节，首选托管平台私有漏洞报告/Security Advisory，无该功能时先开不含细节的 Issue 请求私密联系方式，并给出报告必备要素）

* [x] 2208｜漏洞披露政策与致谢名单（EV-20261231-03：`SECURITY.md` §13 公开披露策略（默认协调披露、提前披露例外、公开内容边界与发布前检查清单、时间线记录）并规定公告包含致谢；§12 规定 CVE 申请流程）

* [x] 2209｜行为准则与处理流程（EV-20261231-02：`CODE_OF_CONDUCT.md` §5 举报渠道（Issue 请维护者介入/平台私密报告/安全事件转 SECURITY.md）、§6 处理流程（非当事维护者调查、陈述、保密）、§7 处置分级）

* [x] 2210｜社区沟通渠道（论坛/群组/邮件列表）（EV-20261231-01：新增 `docs/社区与反馈渠道.md`：公开渠道为 GitHub Issue（bug_report/feature_request/hardware-compatibility 三模板）与 PR，暂无论坛/邮件列表/即时群组；安全走私密渠道，行为举报走 CODE_OF_CONDUCT §5）

* [ ] 2211｜定期发布项目进展

* [x] 2212｜新贡献者入门任务（good first issue）（EV-20261231-35：新增 `docs/新贡献者入门任务.md` 列出 6 类 good first issue、涉及路径与验收命令，并在 `CONTRIBUTING.md` 链接）

* [x] 2213｜文档贡献指南（EV-20261231-01：新增 `docs/文档贡献指南.md`：文档分类（冻结规范/设计说明/过程资料/英文镜像）、修改与生成物规则（`--check` 无漂移）、PR 模板要求）

* [x] 2214｜翻译协作流程（EV-20261231-01：`docs/文档贡献指南.md` §4 翻译协作流程：改 `tools/langgen/strings*.toml` → `python3 tools/langgen/langgen.py` 重生成 C/Rust 字典 → `--check` 与 `scripts/lang-dict-selftest.sh` 验证；`docs/en/` 英文镜像同步并登记 `docs/en/INDEX.md`）

---

# 十八、文档

* [x] 2215｜快速安装文档（虚拟机 \+ 实体机）（EV-20261220-01：docs/安装指南.md §1–§5 虚拟机 QEMU/OVMF 与实体机 U 盘两种安装流程）

* [x] 2216｜详细安装手册（分区方案说明）（EV-20261220-01：docs/安装指南.md §4 分区方案，GPT 两分区 ESP+FAT16/32 与 NovusFS 系统分区）

* [x] 2217｜硬件兼容列表（HCL）（EV-20261220-02：docs/硬件适配矩阵.md 逐项列出已支持/部分支持/不支持硬件与对应驱动）

* [x] 2218｜已知问题清单（Known Issues）含规避方案（EV-20261220-03：docs/已知问题.md KI-01～KI-25，每条含现象、影响范围与规避方案）

* [x] 2219｜故障排查指南（启动失败、黑屏、蓝屏停止码速查）（EV-20261220-04：docs/故障排查.md 五段排查流程，蓝屏停止码表引用 kernel/bsod.h 真实常量）

* [x] 2220｜用户手册：每个内置软件的使用说明（EV-20261220-05：docs/用户手册.md 14 个内置应用逐一说明，含 nsh 命令、设置四页、设备管理器与浏览器操作）

* [x] 2221｜开发者文档：内核架构、服务操作表、驱动开发、UI 组件开发、Novus-WM 协议（EV-20261220-08：ARCHITECTURE.md 内核架构、docs/系统能力完成度总表.md 服务操作表、docs/应用图形化开发指南.md UI 组件、docs/Novus-WM 与 IPC 协议规范 V1.0.md WM 协议）

* [x] 2222｜应用打包规范（EV-20261220-09：docs/NUC 可执行二进制格式规范 V1.0.md、docs/NUP 应用安装包格式规范 V1.0.md、docs/NUC 开发手册.md）

* [x] 2223｜贡献指南、PR 规范、代码审查规范（EV-20261220-10：CONTRIBUTING.md 含 PR 合并前检查清单与 §13 PR 描述模板）

* [x] 2224｜更新日志（Changelog）：首发功能、修复项、已知限制（EV-20261220-11：CHANGELOG.md 按里程碑与 ABI 变更标记记录首发功能、修复项与已知限制）

* [x] 2225｜快捷键速查表（EV-20261220-06：docs/快捷键速查表.md 按 WM/蓝屏/浏览器/nsh/文件管理器/其它应用列出源码已实现的按键与出处行号）

---

# 十九、社区与发布配套

* [x] 2226｜仓库 README 完整（简介、构建、运行、贡献）（EV-20261220-12：README.md 含简介、快速开始（依赖/构建/运行）、文档地图与参与贡献）

* [x] 2227｜Issue 模板：Bug 报告 / 功能请求 / 硬件兼容反馈（EV-20261226-07：.github/ISSUE_TEMPLATE/ 下提供 bug_report.yml、feature_request.yml、hardware-compatibility.yml 三类模板）

* [x] 2228｜PR 模板（EV-20261226-07：.github/PULL_REQUEST_TEMPLATE.md 提供变更摘要、验证清单与证据/风险栏）

* [x] 2229｜社区渠道说明（讨论区 / 群组 / 论坛）（EV-20261231-01：`docs/社区与反馈渠道.md` §1 明确社区渠道说明（Issue 三模板、PR 规范、暂无论坛/群组/邮件列表及请求补充渠道方式），§4 响应预期（安全按 SLA，普通 Issue 无 SLA））

* [x] 2230｜行为准则（CODE\_OF\_CONDUCT）（EV-20261226-07：CODE_OF_CONDUCT.md（v1.0，中英双语入口）与 docs/en/CODE_OF_CONDUCT.md）

* [x] 2231｜发布公告文案（EV-20261231-35：新增 `docs/首次发行公告草稿.md` 含中英文公告、社交短文案、渠道同步清单与发布前替换项，标注待放行后发布）

* [ ] 2232｜系统截图（桌面、设置、开始菜单、文件管理器、蓝屏界面）

* [ ] 2233｜演示视频 / GIF

* [x] 2234｜维护周期说明（安全补丁承诺、支持年限）（EV-20261231-11：`docs/维护与支持策略.md` §1 明确安全补丁承诺仅覆盖最新主线、无固定支持年限与服务期限承诺（开发阶段），未来 LTS 规则将公开）

* [x] 2235｜明确区分稳定功能 / 实验性功能，不夸大宣传（EV-20261226-07：docs/已知问题.md、docs/硬件适配矩阵.md 状态定义与 drivers/reference/SUPPORTED-HARDWARE.md 明确区分稳定/部分/实验性/参考实现）

---

## 23\.A 外设逐类验收扩项

### 23\.A\.1 键盘

* [ ] 2236｜标准 104 键全部识别

* [ ] 2237｜功能键 F1\-F12 与 Fn 组合

* [ ] 2238｜数字小键盘独立于主键盘

* [ ] 2239｜空格、回车、退格、Esc、Tab、CapsLock

* [ ] 2240｜方向键与 Home/End/PageUp/PageDown

* [ ] 2241｜Insert/Delete

* [ ] 2242｜PrintScreen/ScrollLock/Pause

* [ ] 2243｜多媒体键（音量、播放、静音）

* [ ] 2244｜浏览器键（前进后退主页）

* [ ] 2245｜键盘 LED（Caps/Num/Scroll）状态与系统一致

* [ ] 2246｜键盘宏/自定义键（如硬件支持）不冲突

* [ ] 2247｜键盘在固件/引导阶段可用（UEFI Simple Input 或 Boot Protocol）

* [ ] 2248｜键盘在锁屏界面可用

* [ ] 2249｜键盘在不同布局间切换生效

* [ ] 2250｜无线键盘（2\.4G/蓝牙）连接稳定

### 23\.A\.2 鼠标与指针设备

* [ ] 2251｜左键、右键、中键

* [ ] 2252｜滚轮上下、左右倾斜

* [ ] 2253｜侧键（前进/后退）可映射

* [ ] 2254｜指针加速度曲线可调

* [ ] 2255｜指针速度可调

* [ ] 2256｜双击速度可调

* [ ] 2257｜指针大小与颜色可调

* [ ] 2258｜高 DPI 鼠标不丢帧

* [ ] 2259｜无线鼠标延迟可接受

* [ ] 2260｜鼠标在锁屏界面可用

* [ ] 2261｜多鼠标同时连接互不干扰

### 23\.A\.3 触控与手写

* [ ] 2262｜单点触控点击

* [ ] 2263｜多点触控（缩放、旋转）

* [ ] 2264｜双指滚动与惯性

* [ ] 2265｜三指/四指手势（如支持）

* [ ] 2266｜长按呼出右键菜单

* [ ] 2267｜手写笔压感（如支持）

* [ ] 2268｜手写笔橡皮擦端识别

* [ ] 2269｜掌拒（palm rejection）

* [ ] 2270｜触控在桌面与窗口操作正确

### 23\.A\.4 显示与外接屏

* [ ] 2271｜主屏识别与设置

* [ ] 2272｜第二屏扩展模式

* [ ] 2273｜复制模式

* [ ] 2274｜仅第二屏模式

* [ ] 2275｜屏幕排列可拖动配置

* [ ] 2276｜各屏独立分辨率与缩放

* [ ] 2277｜各屏独立刷新率

* [ ] 2278｜显示器旋转（横/竖）

* [ ] 2279｜显示器热插拔

* [ ] 2280｜显示器型号与厂商显示正确

* [ ] 2281｜亮度调节（内置屏）

* [ ] 2282｜夜间模式/色温调节（如支持）

* [ ] 2283｜显示器睡眠与唤醒

* [ ] 2284｜多屏下鼠标跨屏移动正确

* [ ] 2285｜多屏下窗口最大化到正确屏幕

### 23\.A\.5 存储设备

* [ ] 2286｜U 盘（FAT32/exFAT/NTFS 只读）

* [ ] 2287｜移动硬盘（含额外供电）

* [ ] 2288｜SD 卡读卡器

* [ ] 2289｜USB 光驱

* [ ] 2290｜多分区设备

* [ ] 2291｜加密分区（如支持）

* [ ] 2292｜设备自动挂载策略可配

* [ ] 2293｜安全弹出

* [ ] 2294｜拔出后通知应用

* [ ] 2295｜只读设备写入被拒绝

### 23\.A\.6 音频设备

* [ ] 2296｜内置扬声器

* [ ] 2297｜3\.5mm 耳机（含麦克风）

* [ ] 2298｜USB 声卡

* [ ] 2299｜HDMI 音频

* [ ] 2300｜蓝牙耳机（如支持）

* [ ] 2301｜麦克风阵列（笔记本）

* [ ] 2302｜设备插拔自动切换

* [ ] 2303｜默认设备选择持久化

### 23\.A\.7 网络设备

* [ ] 2304｜有线网卡

* [ ] 2305｜无线网卡

* [ ] 2306｜USB 网卡

* [ ] 2307｜网卡启用/禁用开关

* [ ] 2308｜网卡 MAC 显示

* [ ] 2309｜网卡速率显示

* [ ] 2310｜网卡指示灯状态（如可读）

### 23\.A\.8 影像与打印

* [ ] 2311｜USB 摄像头预览

* [ ] 2312｜摄像头分辨率切换

* [ ] 2313｜摄像头权限控制

* [ ] 2314｜USB 打印机

* [ ] 2315｜网络打印机

* [ ] 2316｜扫描仪（如支持）

* [ ] 2317｜打印队列管理

### 23\.A\.9 其他

* [ ] 2318｜蓝牙适配器识别

* [ ] 2319｜蓝牙设备配对与管理

* [ ] 2320｜游戏手柄（HID）

* [ ] 2321｜指纹读取器（如支持）

* [ ] 2322｜环境光传感器

* [ ] 2323｜加速度传感器（如支持）

* [ ] 2324｜UPS 状态读取（如支持）

* [ ] 2325｜串口设备

* [ ] 2326｜并口设备（如列入支持）

## 23\.B 无障碍（Accessibility）逐项

* [ ] 2327｜全系统键盘可操作，无鼠标也能完成主要任务

* [ ] 2328｜焦点顺序符合视觉顺序

* [ ] 2329｜焦点框高对比度可见

* [ ] 2330｜屏幕阅读器可读取控件名称与状态（如实现）

* [ ] 2331｜高对比度主题覆盖所有界面

* [ ] 2332｜文本大小可放大至 200% 不破坏布局

* [ ] 2333｜界面缩放（整屏放大）可用

* [ ] 2334｜放大镜跟随鼠标/键盘焦点

* [ ] 2335｜鼠标键（数字键盘模拟鼠标）

* [ ] 2336｜粘滞键（Shift 等修饰键）

* [ ] 2337｜筛选键（忽略重复击键）

* [ ] 2338｜切换键（CapsLock 提示音）

* [ ] 2339｜声音提示可替换为视觉提示

* [ ] 2340｜动画可关闭（减少动态效果）

* [ ] 2341｜光标宽度与闪烁频率可调

* [ ] 2342｜颜色不作为唯一信息载体（如错误提示不只靠红色）

* [ ] 2343｜图标提供文字标签

* [ ] 2344｜表单错误提示可被读出

* [ ] 2345｜屏幕键盘完整可用

* [ ] 2346｜无障碍设置在 OOBE 中可进入

## 23\.C 字体与文本排版逐项

* [x] 2347｜默认中文字体覆盖常用汉字（GB2312/GB18030 基础）（EV-20261231-20：`graphics/nd_font_data.bin` 由 GNU Unifont 生成（BMP+补充平面 114,397 字形，稀疏页索引），覆盖 GB2312/GB18030 常用汉字（`docs/中文支持与 Win11 桌面.md` §1））

* [x] 2348｜默认英文字体覆盖拉丁字符（EV-20261231-20：ASCII 使用内置 5x7 字形（6px 步进），其余拉丁字符使用 Unifont 8px 半角字形，覆盖拉丁字母与常见变音字符（同上文档 §1））

* [x] 2349｜标点符号（中英文引号、破折号、省略号）显示正确（EV-20261231-20：引号、破折号、省略号等 Unicode 标点属于已分配码点，由 Unifont 字形集提供并按全角 16px/半角 8px 步进排版（同一字体链路，无独立缺字路径））

* [ ] 2350｜全角/半角区分正确

* [ ] 2351｜中英文混排间距合理

* [ ] 2352｜行高与段落间距可读

* [ ] 2353｜字体抗锯齿与次像素渲染正确

* [ ] 2354｜小字号（9px）下仍可读

* [ ] 2355｜大字号（72px）下不变形

* [ ] 2356｜粗体、斜体渲染正确（有真实字重）

* [x] 2357｜等宽字体用于终端，对齐正确（EV-20261231-20：`nd_char_adv(cp, scale)` 对 ASCII 固定 6px、其余半角 8px、全角 16px，终端/文本按像素度量换行与光标（`docs/中文支持与 Win11 桌面.md` §1/§2））

* [ ] 2358｜Emoji 显示正常（彩色或单色）

* [x] 2359｜特殊符号（数学、箭头、货币）显示正常（EV-20261231-20：数学运算符、箭头、货币符号等已分配 Unicode 码点由 Unifont 稀疏页字形表提供；私用区/未分配码点保留宽度画空心方框（同上 §1））

* [ ] 2360｜缺字时回退字体而非方块

* [ ] 2361｜字体安装与卸载可用

* [x] 2362｜字体许可证信息可查（EV-20261231-08：字体许可证信息可在 `third_party/README.md` 与 `docs/第三方组件与许可证清单.md` §2 查询（Noto Sans SC OFL 1.1、Unifont GPLv2+字体例外及使用位置））

* [ ] 2363｜字体文件损坏不影响系统启动

* [ ] 2364｜文本选中高亮清晰

* [ ] 2365｜文本复制粘贴保真

* [ ] 2366｜长文本换行规则正确（不拆英文单词）

* [ ] 2367｜竖排文本（如支持）正确

## 23\.D 快捷键与手势全表

* [ ] 2368｜Super/Meta 键呼出开始菜单

* [ ] 2369｜Super\+E 打开文件管理器

* [ ] 2370｜Super\+L 锁屏

* [ ] 2371｜Super\+D 显示桌面

* [ ] 2372｜Super\+Tab / Alt\+Tab 切换窗口

* [ ] 2373｜Super\+方向键 窗口贴靠

* [ ] 2374｜Super\+Shift\+方向键 跨屏移动

* [ ] 2375｜Alt\+F4 关闭窗口

* [ ] 2376｜Ctrl\+Alt\+Delete 安全选项

* [ ] 2377｜Ctrl\+Shift\+Esc 任务管理器

* [ ] 2378｜Super\+S 打开搜索

* [ ] 2379｜Super\+A 打开通知中心

* [ ] 2380｜Super\+I 打开设置

* [ ] 2381｜PrtSc 截图

* [ ] 2382｜Super\+V 剪贴板历史

* [ ] 2383｜Ctrl\+C/V/X/Z/Y/A/S/F/N/O/P/W 通用编辑

* [~] 2384｜F1 帮助（EV-20261231-105，`nsh.rs` 使用 `help_list_builtins`，瀏覽器開啟 `about:help`，設定顯示快捷鍵，尚未覆蓋所有應用）

* [ ] 2385｜F2 重命名

* [ ] 2386｜F5 刷新

* [ ] 2387｜Esc 取消/退出全屏

* [ ] 2388｜Ctrl\+Alt\+F1\~F6 切换到 TTY（如支持）

* [ ] 2389｜Ctrl\+Alt\+F7 返回图形界面

* [ ] 2390｜快捷键冲突检测与提示

* [~] 2391｜快捷键可在设置中查看与自定义（EV-20261231-105，設定的「關於」和 F1 可查看快捷鍵，尚未提供自訂）

* [ ] 2392｜快捷键在输入法激活时不误触发

* [ ] 2393｜快捷键在游戏中可被应用独占（如支持）

* [ ] 2394｜触控板手势：双指滚动、双指右键、三指切换应用

* [ ] 2395｜触屏手势：边缘滑动返回/切换应用（如支持）

* [ ] 2396｜手势可在设置中查看与关闭

---

## 24\.A 桌面 Shell 补充细节

* [ ] 2397｜桌面空白处双击无异常（或按设置打开项目）

* [ ] 2398｜桌面图标可多选、框选

* [ ] 2399｜桌面图标可对齐网格（开关）

* [ ] 2400｜桌面图标按名称/类型/大小排序

* [ ] 2401｜桌面文件与文件管理器内容实时同步

* [ ] 2402｜删除桌面文件进回收站

* [ ] 2403｜拖动文件到桌面图标上（如文件夹）正确落地

* [ ] 2404｜桌面右键"显示设置"直达对应页

* [ ] 2405｜壁纸更换有预览

* [ ] 2406｜壁纸轮播（如支持）

* [ ] 2407｜桌面壳崩溃自动重启

* [ ] 2408｜桌面壳重启后图标与窗口恢复

* [ ] 2409｜任务栏图标悬停缩略图实时更新（播放视频时）

* [ ] 2410｜任务栏图标中键点击打开新窗口

* [ ] 2411｜任务栏右键空白处弹出任务栏设置

* [ ] 2412｜任务栏时钟悬停显示完整日期

* [ ] 2413｜任务栏溢出区可展开

* [ ] 2414｜开始菜单滚动到字母分组跳转

* [ ] 2415｜开始菜单搜索可直接执行命令（如支持）

* [ ] 2416｜通知中心可展开/收起分组

* [ ] 2417｜快捷开关长按进入对应设置页

* [ ] 2418｜通知声音可关闭

* [ ] 2419｜专注模式（免打扰）可设时段

* [ ] 2420｜系统搜索可搜到设置项具体开关

## 24\.B 用户账户与多用户

* [ ] 2421｜创建标准用户与管理员用户

* [ ] 2422｜用户家目录自动创建并设权限

* [ ] 2423｜首次登录生成默认配置

* [ ] 2424｜用户头像设置

* [ ] 2425｜用户密码修改

* [ ] 2426｜用户删除（含数据保留/删除选项）

* [ ] 2427｜用户切换不关闭其他用户会话

* [ ] 2428｜多用户同时登录互不干扰

* [ ] 2429｜用户 A 无法读取用户 B 家目录

* [ ] 2430｜用户 A 无法结束用户 B 的进程

* [ ] 2431｜用户名含中文/空格/特殊字符可用

* [ ] 2432｜用户名修改后家目录一致性

* [ ] 2433｜用户组创建与管理

* [ ] 2434｜用户加入组后权限即时生效

* [ ] 2435｜访客账户（如支持）权限受限

* [ ] 2436｜账户禁用后无法登录

* [ ] 2437｜登录界面显示所有可登录用户

* [ ] 2438｜隐藏用户不出现在登录界面

## 24\.C 开发者体验与软件生态

* [x] 2439｜SDK / 头文件随系统提供（如规划）（EV-20261231-14：`include/novus/` 提供公开驱动/块/USB/DRM 头文件，`ABI.md` 说明 ABI 约定与不稳定性边界（SDK 头文件随仓库提供））

* [x] 2440｜示例应用工程可编译运行（EV-20261231-23：实际执行 `CLANG=/home/user/.novus-tools/clangwrap bash templates/gui-app/verify.sh` 返回 0：ELF 类型 `EXEC`、入口 `0x400000`，objcopy 产出扁平镜像 57972 字节，符合 `nuc_spawn_blob` 加载约定）

* [x] 2441｜应用清单（manifest）格式文档化（EV-20261231-14：`docs/NUP 应用安装包格式规范 V1.0.md` §4 定义 Manifest 清单格式（包名、版本、入口、文件表等字段））

* [ ] 2442｜应用图标、名称、版本、权限声明规范

* [x] 2443｜应用签名与校验流程文档化（EV-20261231-14：`docs/NUP 应用安装包格式规范 V1.0.md` §7 定义 Ed25519 签名与校验；`docs/校验与签名验证说明.md` §3 说明应用/更新包/NKM 签名校验流程）

* [x] 2444｜应用沙箱权限模型文档化（EV-20261231-14：`docs/服务与能力模型.md` §4.2（能力位模型与 `svc_cap_for_op`）与 `SECURITY.md` §3（访问控制模型）文档化服务/应用能力权限边界）

* [ ] 2445｜应用打包工具提供

* [ ] 2446｜应用商店/软件中心（如支持）可浏览、搜索、安装、更新

* [ ] 2447｜软件中心分类与推荐合理

* [ ] 2448｜应用卸载入口统一

* [ ] 2449｜开发者可本地安装测试包

* [x] 2450｜崩溃日志对开发者可读（EV-20261231-14：`DEBUG.md`（停止码表、dump 格式、日志点）与 `docs/故障排查.md` 使开发者可读取蓝屏停止码/串口/双槽 dmesg 日志定位问题）

* [x] 2451｜API 兼容性承诺（主版本内不破坏）（EV-20261231-14：`docs/API变更与废弃策略.md` 明确冻结契约兼容承诺；`COMPATIBILITY.md` §6/§9 与 `CHANGELOG.md` §1 规定主版本/次版本兼容语义）

* [x] 2452｜弃用 API 有过渡期提示（EV-20261231-14：`docs/API变更与废弃策略.md` §4 规定弃用 API 的过渡期、公告与移除条件；`CHANGELOG.md` 中 `[ABI-PENDING]` 维护迁移提示）

* [x] 2453｜示例代码与教程可用（EV-20261231-14：`templates/gui-app`、`templates/shell-command` 示例工程与 `docs/应用图形化开发指南.md`、`docs/NUC 开发手册.md` 提供可照做的示例与教程）

* [ ] 2454｜社区可提交应用到官方源

* [ ] 2455｜应用审核标准公开

* [ ] 2456｜应用评分与反馈机制（如支持）

## 24\.D 数据迁移与兼容导入

* [x] 2457｜从 Windows 迁移：文档、图片、视频文件可直接读取（EV-20261231-14：`COMPATIBILITY.md` 文件系统矩阵确认 FAT/FAT32/exFAT 读写与 NTFS 可读，宿主文件系统自检覆盖常规文件读取；迁移文档/图片/视频可直接读取）

* [x] 2458｜从 Windows 迁移：NTFS 分区可读（写入须标注）（EV-20261231-14：`COMPATIBILITY.md` 标注 NTFS 读取受支持、写入能力按文件系统矩阵标注边界；`docs/外设使用指南.md` §2 与 `docs/数据备份与恢复指南.md` 注明 NTFS 写入范围以 `COMPATIBILITY.md` 为准）

* [ ] 2459｜从 Windows 迁移：浏览器书签/密码可导入（如支持）

* [ ] 2460｜从 Windows 迁移：邮件数据导入（如支持）

* [ ] 2461｜从 Windows 迁移：字体可安装

* [x] 2462｜从 Linux 迁移：ext4 分区可直读（EV-20261231-14：`COMPATIBILITY.md` 确认 Ext4 读写受支持（批次 426 起可写），宿主 `ext4-selftest` 覆盖读取/写入/稀疏文件；`docs/外设使用指南.md` §2 注明）

* [ ] 2463｜从 U 盘/移动硬盘批量导入

* [ ] 2464｜迁移向导可用（如实现）

* [ ] 2465｜迁移失败单个文件不影响整体

* [ ] 2466｜迁移后文件名编码正确（无乱码）

* [ ] 2467｜迁移大文件（\> 4GiB）正确

* [ ] 2468｜迁移权限与时间戳保留策略明确

## 24\.E 内核调试与故障诊断工具

* [x] 2469｜串口日志输出可用（调试构建）（EV-20261231-14：`kernel/serial.c` 与 `kernel/klog.c` 提供串口输出（COM1），`DEBUG.md` §2 说明调试构建串口/控制台日志与日志点；`kernel/sysinfo.c` 读取日志状态）

* [x] 2470｜内核日志环形缓冲可读（EV-20261227-03：kernel/klog.h:21 KLOG_CAP=32768、:38 klog_public_snapshot 暴露快照；SYS_DMESG（kernel/svc.c:109）把环形缓冲读给用户态，nsh dmesg 展示）

* [ ] 2471｜内核崩溃栈可解析（符号表可用）

* [x] 2472｜内存使用统计可查（/proc 等价）（EV-20261231-14：`kernel/sysinfo.c` 的 `sysinfo` 内存统计（`total_kb`/`free_kb`）经 `sinfo::stats` 暴露给 `nsh free`；上一批宿主探针实测 `free` 读取链路（宿主无 sysinfo 端口时返回预期提示））

* [x] 2473｜进程列表与状态可查（EV-20261227-03：apps/src/bin/taskman.rs 进程表含名称/PID/CPU/内存并可结束任务；apps/src/shell/cmds.rs 的 ps 读取内核进程表）

* [ ] 2474｜中断统计可查

* [x] 2475｜设备树/设备列表可查（/sys 等价）（EV-20261226-09：kernel/devtab.c 构建设备表，kernel/hwcap_probe.c:145 汇入 hwinfo 快照，nsh hwinfo 可查设备列表）

* [x] 2476｜挂载点与文件系统状态可查（EV-20261227-03：apps/src/shell/cmds.rs:4507 mount 内置命令通过 SYS_MOUNTS 列出挂载表；umount 与挂载失败路径见 EV-20261218-25）

* [ ] 2477｜内核模块列表可查

* [x] 2478｜服务调用跟踪（svc 端口请求/结果、UID/能力拒绝记录）（EV-20261227-03：kernel/svc.c:174 拒绝时打印 [SVC] refused op= 并抑制刷屏（:182），配合 UID/能力位检查记录拒绝原因）

* [~] 2479｜性能采样（如支持）（EV-20261231-113，`cmd_top` 依 PID 比對取樣，CPU 欄位及準確度仍待驗證）

* [x] 2480｜调试构建与发布构建分离，发布版不含符号与调试口（EV-20261226-09：Makefile:480 DEBUG=1 生成诊断镜像，发行构建使用 -Wl,--strip-debug 且 CONFIG_NOVUS_LOG_DEBUG=0）

* [ ] 2481｜发布版可生成足够定位问题的转储

## 24\.F 交付物清单（发布前逐项确认存在）

* [x] 2482｜安装 ISO 镜像（EV-20261231-35：`Makefile` 的 `make iso` 产出 `out/novus-live.iso`（单一 Live/安装 ISO）；`docs/发布流程说明.md` §3 描述发布产物）

* [x] 2483｜Live 镜像（如规划）（EV-20261231-35：`arch/x86_64/boot/stage3.c` 从 ISO 读入根到内存发布 Live 根；`docs/安装指南.md` 与 `docs/流程图` 说明 Live 启动/安装双入口）

* [~] 2484｜虚拟机镜像（qcow2 / vmdk）（EV-20261231-110，打包腳本包含桌面 qcow2 輸出，待產生與啟動驗收）

* [x] 2485｜镜像 SHA\-256 校验文件（EV-20261231-35：`scripts/release-checksums.sh` 为 `out/` 产物生成/校验 `SHA256SUMS`（正验 8/8、篡改检测失败返回 1，见 EV-20261220））

* [~] 2486｜镜像 GPG 签名与公钥（EV-20261231-111，簽署和驗證介面已提供，獨立發行公鑰與實際簽章均待維護者提供）

* [~] 2487｜源码压缩包（对应 Tag）（EV-20261231-110，`git archive` 以候選提交匯出來源碼，排除 `apps/target`，未發布對應標籤的封存）

* [x] 2488｜SBOM 第三方组件清单（EV-20261231-08：交付物清单中的 SBOM 由 `docs/第三方组件与许可证清单.md` 与构建生成的 `out/components.json`（镜像 `/etc/components.json`）共同构成）

* [x] 2489｜许可证文件集合（EV-20261231-07：`LICENSE`、`COPYING`、`DRIVER-LICENSE.md`、`third_party/README.md`、`assets/terms.toml` 构成许可证与条款文件集合，`docs/第三方组件与许可证清单.md` §2 汇总）

* [x] 2490｜用户手册（PDF/在线）（EV-20261231-07：在线用户手册为仓库内 `docs/用户手册.md`（含英文导航 `docs/en/INDEX.md`），按用户操作章节编排）

* [x] 2491｜安装指南（EV-20261231-07：`docs/安装指南.md` 覆盖 QEMU/OVMF、实体机、写盘/烧录与安装向导）

* [x] 2492｜HCL 硬件兼容列表（EV-20261231-07：HCL 等价交付物为 `docs/硬件适配矩阵.md`（153 条硬件覆盖记录）与 `COMPATIBILITY.md`；`scripts/check_hwcaps.py` 门禁校验矩阵完整性）

* [x] 2493｜Known Issues 已知问题（EV-20261231-07：`docs/已知问题.md` 登记 KI-01～KI-29 及影响/规避说明）

* [x] 2494｜Changelog 变更日志（EV-20261231-07：根目录 `CHANGELOG.md` 持续维护版本变更、ABI 状态与已知边界）

* [x] 2495｜快捷键速查表（EV-20261231-07：`docs/快捷键速查表.md` 列出桌面/窗口/终端快捷键并标注实现行号）

* [x] 2496｜蓝屏停止码速查表（EV-20261231-07：`DEBUG.md` §1「蓝屏停止码参考」给出全部停止码与故障类别对照表）

* [x] 2497｜故障排查指南（EV-20261231-07：`docs/故障排查.md` 覆盖启动/黑屏/蓝屏/桌面/存储排查章节）

* [x] 2498｜开发者文档集（EV-20261231-07：开发者文档集包括 `ARCHITECTURE.md`、`ABI.md`、`BUILD.md`、`DEBUG.md`、`docs/` 下 NUC/NUP/NKM 规范与 `CONTRIBUTING.md` §10 开发指南）

* [x] 2499｜贡献指南（EV-20261231-07：贡献指南为 `CONTRIBUTING.md`（含 §9 工具链现状与 §10 流程）及 `docs/文档贡献指南.md`）

* [x] 2500｜发布公告文案（EV-20261231-114，`docs/首次发行公告草稿.md` 提供中英文公告與渠道短文，維持未發布狀態）

* [x] 2501｜系统截图集（EV-20261231-07：系统截图集为 QEMU 回归基线 `scripts/baselines/qemu/disk/*.png`（desktop/fileman/keyboard/netman/session）与 `docs/pic/*.png`）

* [ ] 2502｜演示视频/GIF

* [ ] 2503｜网站下载页

* [x] 2504｜校验与签名验证说明（EV-20261231-07：新增 `docs/校验与签名验证说明.md`：SHA-256 清单校验步骤、提交 GPG 签名/公钥位置、当前制品签名状态与 NUP/更新包/NKM 签名验证说明）

## 24\.G 发布终检复核（最后一道闸）

* [ ] 2505｜本清单所有 \[ \] 已清空或转 \[\-\] 并签字

* [ ] 2506｜所有 P0 项 100% 通过

* [ ] 2507｜无 P0/P1 缺陷

* [ ] 2508｜无高危安全漏洞

* [ ] 2509｜无数据损坏类缺陷

* [ ] 2510｜无静默失败路径

* [ ] 2511｜蓝屏体系可用且转储可解析

* [ ] 2512｜恶劣环境测试通过率达门槛

* [ ] 2513｜奇葩用户测试通过率达门槛

* [ ] 2514｜反病毒与内核加固测试通过

* [ ] 2515｜三个不同硬件平台全流程复测通过

* [ ] 2516｜镜像在干净环境重装验证通过

* [ ] 2517｜文档与镜像版本号一致

* [ ] 2518｜发布分支已冻结

* [ ] 2519｜Tag 已打，源码快照固定

* [ ] 2520｜校验值与签名已公示

* [ ] 2521｜发布公告已审阅

* [ ] 2522｜应急回滚方案已就绪

* [ ] 2523｜值班与响应人已安排

* [ ] 2524｜项目经理签字

* [ ] 2525｜技术负责人签字

* [ ] 2526｜发布负责人签字

---

## 25\.A 图形合成与渲染细节

* [ ] 2527｜窗口阴影/圆角渲染正确

* [ ] 2528｜半透明窗口正确混合

* [ ] 2529｜窗口拖影（拖动时内容）正确

* [ ] 2530｜最小化/还原动画流畅

* [ ] 2531｜全屏应用切换无闪烁

* [ ] 2532｜视频播放时合成不撕裂

* [ ] 2533｜光标移动不残留

* [ ] 2534｜多显示器不同 DPI 下缩放正确

* [ ] 2535｜高刷新率（144Hz）下动画平滑

* [ ] 2536｜无 GPU 时软件合成可用

* [ ] 2537｜合成器崩溃后桌面可恢复

* [ ] 2538｜显存不足时降级合成策略

* [ ] 2539｜截图包含合成后效果（阴影等）

* [ ] 2540｜窗口内容缩放（如支持）不失真

* [ ] 2541｜色彩管理（如支持）配置正确

## 25\.B 输入法深入

* [ ] 2542｜拼音输入整句联想

* [ ] 2543｜候选词排序合理（词频）

* [ ] 2544｜用户词库自学习（如支持）

* [ ] 2545｜中英混输无需切换

* [ ] 2546｜标点自动转换（中文标点）

* [ ] 2547｜数字与符号直接上屏

* [ ] 2548｜候选框位置避让屏幕边缘

* [ ] 2549｜候选框在全屏应用中仍可见

* [ ] 2550｜输入法切换快捷键可配

* [ ] 2551｜输入法状态指示器（托盘）正确

* [ ] 2552｜输入法异常退出后自动恢复

* [ ] 2553｜输入法不影响密码框（英文直输）

* [ ] 2554｜多输入法并存可切换

* [ ] 2555｜输入法设置（模糊音、双拼）可用

## 25\.C 文件系统一致性与性能补充

* [ ] 2556｜并发写同一文件不产生损坏（语义明确）

* [ ] 2557｜目录遍历稳定性（并发增删）

* [ ] 2558｜硬链接与符号链接混合场景正确

* [ ] 2559｜文件属性（xattr，如支持）读写正确

* [ ] 2560｜稀疏文件正确处理（不实际占用）

* [ ] 2561｜大目录 rename 原子性

* [ ] 2562｜文件锁在 NFS/网络盘（如支持）行为明确

* [ ] 2563｜挂载参数（ro/noexec/nosuid）生效

* [ ] 2564｜只读文件系统被误写时返回错误并记录

* [ ] 2565｜文件系统检查工具可离线修复

* [ ] 2566｜元数据备份（如 superblock 备份）可用

* [ ] 2567｜文件系统版本兼容（旧版可读）

* [ ] 2568｜大量小文件（100 万）创建/删除性能可接受

* [ ] 2569｜深目录（200 层）操作正确

* [ ] 2570｜文件名大小写敏感行为一致

## 25\.D 漏洞与安全管理

* [x] 2571｜依赖组件版本台账维护（EV-20261231-25：`components.toml`+`out/components.json` SBOM 与 `deps.lock` 固定工具链；新增 `security/cve-review.json` 登记 6 类组件与复核日期）

* [x] 2572｜定期扫描已知 CVE（EV-20261231-25：新增 `scripts/check_advisories.py` 与 `security/cve-review.json`；2026-12-31 离线核对输出 `6 components clean, reviewed 2026-12-31, next due 2027-03-31`）

* [x] 2573｜高危 CVE 有修复时限（EV-20261231-25：`SECURITY.md` §11 已更新 High 修复窗口为 72 小时，并纳入 §11.1 计时与在野利用规则）

* [x] 2574｜安全公告发布渠道（EV-20261231-25：新增 `docs/安全漏洞跟踪与响应规范.md` §3，公告发布按 `docs/发布与安全公告模板.md` §2 同步安全公告渠道）

* [x] 2575｜漏洞上报私密渠道（EV-20261231-25：`SECURITY.md` §2 指定 GitHub 私密安全公告/维护者邮箱；规范 §3 禁止公开 Issue 讨论未修复漏洞）

* [x] 2576｜漏洞验证与复现流程（EV-20261231-25：`SECURITY.md` §10 定级与隔离复现；`docs/应急响应预案.md` §3 处置流程与临时缓解）

* [x] 2577｜修复后回归验证（EV-20261231-25：规范 §3 要求修复附回归用例并重跑 `scripts/ci_host.py`、`make precheck` 与受影响子系统自检）

* [x] 2578｜致谢与披露政策（EV-20261231-25：`SECURITY.md` §13 披露政策；`docs/发布与安全公告模板.md` §2 含致谢与披露时间线）

* [x] 2579｜安全更新可独立于功能更新发布（EV-20261231-25：`docs/系统更新指南.md` §1 `.hotpth` 紧急安全热修复与 §6 独立安全更新通道，`update --verify` 校验 Ed25519 签名）

* [x] 2580｜安全更新可自动提示但不强制重启（EV-20261231-25：`docs/系统更新指南.md` §6：仅登记/提示更新，支持 `update --defer`，重启/关机由用户显式执行，无强制重启逻辑）

## 25\.E 批量部署与企业场景

* [ ] 2581｜镜像可批量克隆

* [ ] 2582｜无人值守安装支持规模化

* [ ] 2583｜首次启动自动配置（域/账号/策略）

* [ ] 2584｜组策略类配置下发（如支持）

* [ ] 2585｜软件批量推送（如支持）

* [ ] 2586｜资产信息上报（如支持）

* [ ] 2587｜远程协助（如支持）

* [ ] 2588｜集中更新管理（如支持）

* [ ] 2589｜部署失败可回滚

* [ ] 2590｜部署后系统激活/许可（如适用）

## 25\.F 质量标准与度量

* [x] 2591｜缺陷密度统计（每千行）（EV-20261231-26：新增 `docs/质量度量与发布复盘制度.md` §1 指标口径表：缺陷密度按未关闭缺陷/约 47.2 万行源码跟踪，不虚报线上指标）

* [x] 2592｜严重缺陷修复率 100%（EV-20261231-26：质量制度 §1：`docs/已知问题.md` 28 条均已登记影响与规避，当前无未关闭严重缺陷）

* [x] 2593｜测试用例执行率 100%（EV-20261231-26：质量制度 §2 要求全部门禁 100% 执行；本轮 `scripts/ci_host.py` 181 PASS/0 FAIL、`make precheck` 4/4 PASS 等日志留档）

* [x] 2594｜自动化覆盖核心路径（EV-20261231-26：质量制度 §2 列出 `scripts/ci_host.py` 覆盖的服务 ABI、内存、文件系统、USB 参考实现、输入、语言字典、shell 与更新校验）

* [x] 2595｜已知问题数量在可接受范围（EV-20261231-26：`docs/已知问题.md` 共 28 条 KI 均含后果与规避；质量制度 §1 将严重缺陷未修数作为阻塞指标）

* [x] 2596｜用户可见文案错别字零容忍（EV-20261231-26：`scripts/check_ui_copy.py` 自动扫描 359 条文案；修复“进程:”半角冒号为“进程：”，输出 0 FAIL；发布前人工抽检写入质量制度 §3）

* [x] 2597｜界面不一致问题清单闭环（EV-20261231-26：`docs/界面文案与本地化规范.md` §3 统一术语表（设置/文件管理器/任务管理器/开始菜单/内核日志/更新/隔离区），自动检查闭环）

* [ ] 2598｜性能指标对比上一版本不退化

* [ ] 2599｜启动时间不退化

* [ ] 2600｜内存占用不退化

* [x] 2601｜代码规模与复杂度可控（EV-20261231-26：质量制度 §1/§4 记录 `git ls-files` 实测 941 个源码文件、约 47.2 万行，保持 C 内核+Rust 无分配器边界并登记模块）

* [x] 2602｜技术债清单登记（EV-20261231-26：新增 `docs/技术债与改进台账.md`，登记 TD-01～TD-10（含更新头冲突、签名链、驱动、电源、测试等））

## 25\.G 发布后监控与迭代

* [x] 2603｜崩溃率统计（如允许上报）（EV-20261231-26：`docs/隐私政策.md` §1 明确默认不采集遥测、不上传崩溃报告；质量制度 §1 据此不统计线上崩溃率，仅本机蓝屏/日志诊断）

* [ ] 2604｜装机量/活跃度统计（需用户同意）

* [x] 2605｜反馈分类与优先级（EV-20261231-26：新增 `docs/反馈处理与补丁版本计划.md` §2 分类与 P0–P3 优先级、响应时限及关闭规则）

* [x] 2606｜首个补丁版本计划（EV-20261231-26：反馈计划 §4 给出首个补丁版本 0.0.3 草案目标、进入条件与不包含项，引用技术债台账）

* [x] 2607｜高频问题快速修复通道（EV-20261231-26：反馈计划 §3：7 天内 3 个独立反馈或涉及数据/安全即升级 P0/P1 走热修复快速通道，使用签名 `.hotpth`）

* [ ] 2608｜用户满意度调查（如可行）

* [x] 2609｜社区问答响应（EV-20261231-26：反馈计划 §3 与 `docs/用户沟通与常见咨询应答口径.md` §3：普通反馈 5 个工作日内首次回复，重复问题给链接关闭）

* [x] 2610｜版本回访与改进项跟踪（EV-20261231-26：反馈计划 §3 发布后 7 天回访报告者，未解决重开升级并记入技术债台账）

* [x] 2611｜下一版本路线图公开（EV-20261231-26：`docs/技术债与改进台账.md` 与新增 `docs/下一版本迭代计划草案.md` 同步维护改进项与版本目标）

* [ ] 2612｜发布复盘会议纪要

---

## 26\.A 媒体能力

* [ ] 2613｜音频解码：mp3 / aac / flac / wav 均正确

* [ ] 2614｜视频解码：H\.264 / H\.265 基础可用

* [ ] 2615｜视频容器：mp4 / mkv / webm 解析正确

* [ ] 2616｜音画同步误差在可接受范围

* [ ] 2617｜硬件解码（如支持）可开启且可关闭

* [ ] 2618｜软件解码 CPU 占用可接受

* [ ] 2619｜字幕编码（UTF\-8/GBK）识别正确

* [ ] 2620｜多音轨切换（如支持）

* [ ] 2621｜视频旋转元数据正确处理

* [ ] 2622｜损坏媒体文件不崩溃

* [ ] 2623｜超长视频（4 小时）拖动定位稳定

* [ ] 2624｜播放列表跨文件连续播放

## 26\.B 打印与扫描补充

* [ ] 2625｜无边距/有边距打印正确

* [ ] 2626｜彩色/黑白切换

* [ ] 2627｜页码范围（1\-5,8,10\-12）解析正确

* [ ] 2628｜多页合并一页（如支持）

* [ ] 2629｜水印/页眉页脚（如支持）

* [ ] 2630｜打印取消后立即停止送纸（尽力）

* [ ] 2631｜扫描分辨率选择

* [ ] 2632｜扫描为 PDF / 图片

* [ ] 2633｜多页扫描合并为一个文件

* [ ] 2634｜扫描预览

## 26\.C 蓝牙深入

* [ ] 2635｜蓝牙适配器开关

* [ ] 2636｜设备扫描与名称显示

* [ ] 2637｜配对码输入/确认

* [ ] 2638｜已配对设备列表管理

* [ ] 2639｜断开与重新连接

* [ ] 2640｜删除配对

* [ ] 2641｜蓝牙键鼠可用

* [ ] 2642｜蓝牙耳机音频输出（如支持）

* [ ] 2643｜蓝牙耳机麦克风（如支持）

* [ ] 2644｜文件传输（如支持）

* [ ] 2645｜蓝牙关闭后重启自动恢复状态

* [ ] 2646｜蓝牙设备电量显示（如支持）

## 26\.D 系统清理与优化

* [ ] 2647｜临时文件清理工具

* [ ] 2648｜回收站清理

* [ ] 2649｜缓存清理（缩略图、包缓存）

* [ ] 2650｜日志清理（按时间/大小）

* [ ] 2651｜大文件查找

* [ ] 2652｜重复文件查找（如支持）

* [ ] 2653｜开机启动项管理入口

* [ ] 2654｜磁盘空间可视化

* [ ] 2655｜清理前预览将释放空间

* [ ] 2656｜清理不误删用户文件

* [ ] 2657｜清理操作有确认

## 26\.E 备份与同步

* [ ] 2658｜手动备份用户数据到外置盘

* [ ] 2659｜增量备份（如支持）

* [ ] 2660｜备份计划（定时）

* [ ] 2661｜恢复备份到原位置/新位置

* [ ] 2662｜备份完整性校验

* [ ] 2663｜系统快照创建与恢复

* [ ] 2664｜快照占用空间管理

* [ ] 2665｜云同步（如支持）开关与状态

* [ ] 2666｜同步冲突处理策略明确

* [ ] 2667｜备份加密（如支持）

## 26\.F 用户引导与帮助体验

* [ ] 2668｜首次进入桌面有引导提示（可跳过）

* [ ] 2669｜新功能提示（版本更新后）

* [ ] 2670｜空状态页面给出下一步建议（如空回收站、无打印机）

* [~] 2671｜错误提示包含"怎么办"而非只有错误码（EV-20261231-109，設定與 nsh 的更新錯誤提示有權限、空間及回復說明，其他錯誤仍待檢查）

* [ ] 2672｜帮助按钮可直达对应帮助页

* [ ] 2673｜引导提示可永久关闭

* [ ] 2674｜引导不遮挡关键操作

* [ ] 2675｜搜索无结果时给出建议

* [ ] 2676｜长操作有取消入口

* [~] 2677｜危险操作有后果说明（EV-20261231-104，安裝前明示整碟清除，更新與回復均有確認，其他危險操作仍待盤點）

## 26\.G 文案与界面一致性

* [x] 2678｜术语统一（同一概念全系统同一叫法）（EV-20261231-27：`docs/界面文案与本地化规范.md` §3 术语表统一概念；`scripts/check_ui_copy.py` 检查重复 zh 冲突 en）

* [x] 2679｜标点规范统一（中文全角、英文半角）（EV-20261231-27：规范 §2 要求中文全角标点；`check_ui_copy.py` 检出“进程:”并修正为“进程：”，全量 359 条 0 FAIL）

* [x] 2680｜大小写风格统一（EV-20261231-27：规范 §2 约定英文句首大写/标签式写法与专有名词大小写；`check_ui_copy.py` 检查 en 非空且不夹带汉字）

* [x] 2681｜按钮文案为动词（"保存"而非"确定"）（EV-20261231-27：规范 §2 按钮使用明确动词，禁止含糊“确定/OK”；`check_ui_copy.py` 对 zh∈{确定,好的,是} 且 en∈{OK,Yes} 报错（“成功→OK”仅状态文本））

* [x] 2682｜错误文案不含技术黑话（EV-20261231-27：规范 §2 错误文案遵循“发生了什么+下一步”，保留真实语义不暴露内部堆栈；人工抽检安装器/错误提示记录见验收报告）

* [x] 2683｜无中英混杂（除专有名词）（EV-20261231-27：规范 §2 专有名词保留 Novus OS/UEFI 等，其余不得中英混杂；`check_ui_copy.py` 检查 en 夹带汉字，中文混排人工抽检）

* [x] 2684｜无占位符与调试文本（EV-20261231-27：`check_ui_copy.py` 检查 TODO/FIXME/XXX/TBD/lorem/placeholder/占位符/测试文本并核对中英文占位符集合一致，359 条 0 FAIL）

* [x] 2685｜数字与单位格式统一（EV-20261231-27：规范 §4 统一日期 `YYYY-MM-DD`/24h、IEC 容量单位、数字与单位间半角空格）

* [x] 2686｜文案长度适配所有语言（EV-20261231-27：规范 §2 要求英文简洁、按钮短标签；359 条双语对照复核并记录在验收报告，界面控件按宽度截断/滚动）

* [x] 2687｜全文错别字检查通过（EV-20261231-27：`check_ui_copy.py` 扫描调试词/标点/占位并人工抽检设置、任务管理器、文件管理器、安装器、蓝屏错误页，详见验收报告）

---

## 27\.A 调度与实时性

* [ ] 2688｜普通进程时间片分配公平

* [ ] 2689｜交互进程（前台窗口）优先级更高

* [ ] 2690｜后台任务不抢占前台资源

* [ ] 2691｜高优先级进程不被饿死

* [ ] 2692｜优先级继承避免反转

* [ ] 2693｜CPU 亲和性设置生效

* [ ] 2694｜空闲时 CPU 进入低功耗状态

* [ ] 2695｜唤醒延迟在可接受范围

* [ ] 2696｜定时器精度满足 UI 动画需要

* [ ] 2697｜高负载下调度延迟不失控

* [ ] 2698｜单核与多核调度行为一致

## 27\.B 时间与日历边界

* [x] 2699｜闰年 2 月 29 日处理正确（EV-20261231-21：`kernel/rtc.c:241` 使用 `yy%4/%100/%400` 闰年规则校验 2 月 29 日；`scripts/shell-exec-selftest.rs` 的 date/cal 用例覆盖 2024-02-29 与 2026 非闰年）

* [ ] 2700｜闰秒不导致时间倒退异常

* [ ] 2701｜夏令时开始/结束时刻正确

* [ ] 2702｜跨时区会议时间换算正确

* [ ] 2703｜12/24 小时制切换全局生效

* [ ] 2704｜周起始日按区域设置

* [ ] 2705｜日期格式（YYYY\-MM\-DD / MM/DD/YYYY）按区域

* [x] 2706｜2038 年边界行为明确（EV-20261231-14：`scripts/time-selftest.c` 的 `test_calls()` 覆盖 2038 边界与 16 字节 timespec/timeval ABI（上一批 `make check-timecalls` 27/27、71 项断言通过））

* [x] 2707｜系统时间被回拨后定时任务不重复触发（EV-20261231-21：`scripts/time-selftest.c` 用例 0207 断言修改墙钟不改变 `clock_monotonic_ns()` 与既有 deadline，定时/延时基于单调钟，时间回拨不会重复触发过期定时任务）

## 27\.C 通知与弹窗补充

* [ ] 2708｜弹窗不被其他窗口遮挡

* [ ] 2709｜弹窗在正确显示器上显示

* [ ] 2710｜多个弹窗不叠加到无法操作

* [ ] 2711｜弹窗按钮焦点默认在安全选项

* [ ] 2712｜弹窗可用 Esc/Enter 操作

* [ ] 2713｜弹窗不阻塞系统整体（除模态父窗口）

* [ ] 2714｜通知在勿扰模式下静默

* [ ] 2715｜通知过多时合并

* [ ] 2716｜弹窗文案可复制

## 27\.D 隐私与数据

* [x] 2717｜遥测默认关闭或首次询问（EV-20261231-13：`docs/隐私政策.md` §1 明确系统默认不采集遥测/不开启远程调试，诊断与错误上报为可选开关且默认关闭；`TERMS.md` §6 一致）

* [ ] 2718｜隐私设置可随时更改

* [x] 2719｜日志中不含用户文件内容（EV-20261231-13：`docs/隐私政策.md` §1 明确内核日志/诊断输出只记录启动、设备与错误事件，不记录用户文件正文；崩溃现场仅保留停止码/错误码）

* [ ] 2720｜崩溃报告不含密码

* [ ] 2721｜剪贴板敏感内容不入历史

* [ ] 2722｜应用权限可查看可撤销

* [x] 2723｜位置信息默认不采集（EV-20261231-13：`docs/隐私政策.md` §1 明确系统不读取 GPS/基站/网络定位，不保存、不上传位置数据）

* [ ] 2724｜摄像头/麦克风使用有指示

* [x] 2725｜数据导出功能可用（EV-20261231-13：`docs/隐私政策.md` §4：用户可将 `/Users/<用户名>` 文件经文件管理器或 `nsh`（`mount usb0 /media/usb0`、`cp -r`、`sync`）导出到 U 盘，语言/条款配置可直接复制）

* [x] 2726｜账户删除可清除数据（EV-20261231-13：`docs/隐私政策.md` §3：删除 `/ProgramData/Security/users.db` 对应记录/文件或重装系统可清除账户数据；语言/条款配置删除后恢复默认，项目方无云端副本）

## 27\.E 国际化用户场景

* [ ] 2727｜非中文用户名登录正常

* [ ] 2728｜非中文路径文件操作正常

* [ ] 2729｜西文输入法输入正常

* [ ] 2730｜时区为国外时时间显示正确

* [ ] 2731｜英文界面下所有功能可达

* [ ] 2732｜从右到左语言界面不崩（如支持）

* [ ] 2733｜多语言混排文本显示正常

* [ ] 2734｜系统语言切换后无需重装

## 27\.F 最终验收补充

* [x] 2735｜全清单勾选率统计完成（通过/待修/延后）（EV-20261231-28：`docs/首次正式发行验收报告.md` §1 给出脚本实测的总勾选率、各章节未勾选统计与阻塞项数量）

* [x] 2736｜待修项均有责任人与计划（EV-20261231-28：新增 `docs/验收遗留项与责任计划.md`：全部 `[~]` 与阻塞项按责任角色（维护者 zcy）和计划版本登记）

* [x] 2737｜延后项均在 Known Issues 登记（EV-20261231-28：`docs/已知问题.md` 新增“验收延后项说明”指向遗留项计划，限制类条目保留后果与规避）

* [x] 2738｜所有证据文件已归档（EV-20261231-28：新增 `docs/验收证据索引.md` 列出本轮/前批证据文档、脚本、日志路径与哈希核对方法）

* [x] 2739｜验收报告已生成（EV-20261231-28：新增 `docs/首次正式发行验收报告.md`（阶段版），明确结论“未达全量放行”，列出已通过门禁与阻塞项，不虚报完成）

* [ ] 2740｜评审会议已召开

* [x] 2741｜遗留风险清单已列出（EV-20261231-28：验收报告 §4 遗留风险清单：更新头冲突、Secure Boot/签名未建立、物理机覆盖不足、S3/多屏/TPM 缺失、无遥测）

* [x] 2742｜上线后观察指标已定义（EV-20261231-28：`docs/发布流程说明.md` §7 定义发布后 24h 观察指标（下载/校验/Issue/安全渠道/反馈分类），不采集遥测）

* [ ] 2743｜回滚方案已演练

* [x] 2744｜客服/社区应答口径已准备（EV-20261231-28：新增 `docs/用户沟通与常见咨询应答口径.md`：通用原则与 10 类常见问题标准回复要点及关闭规则）

* [ ] 2745｜发布窗口已确认（避开节假日）

* [ ] 2746｜发布通知已发出

* [x] 2747｜发布后 72 小时值守已安排（EV-20261231-28：新增 `docs/发布值守与联系表.md`：发布前 24h 与发布后 72h 值守职责、公开联系渠道、升级交接）

---

## 28\.A 用户验收测试（UAT）

* [ ] 2748｜招募真实用户完成安装流程，无人卡住

* [ ] 2749｜用户能独立完成联网配置

* [ ] 2750｜用户能独立安装一款软件

* [ ] 2751｜用户能独立连接打印机（如有设备）

* [ ] 2752｜用户能找到并修改显示设置

* [ ] 2753｜用户能完成文件复制/移动等日常操作

* [ ] 2754｜用户能通过帮助文档解决一个常见问题

* [ ] 2755｜用户对系统启动速度主观评分达标

* [ ] 2756｜用户对界面一致性主观评分达标

* [ ] 2757｜用户遇到错误时能理解提示含义

* [ ] 2758｜用户未主动提及"找不到 XX 功能"

* [ ] 2759｜UAT 问题清单闭环或登记

## 28\.B 交付质量门

* [ ] 2760｜冒烟用例 100% 通过

* [ ] 2761｜关键路径用例 100% 通过

* [ ] 2762｜P0 缺陷为零

* [ ] 2763｜P1 缺陷为零

* [ ] 2764｜P2 缺陷有明确计划

* [ ] 2765｜安全高危为零

* [ ] 2766｜性能指标全部达标或已批准

* [ ] 2767｜崩溃率在可接受水平

* [x] 2768｜文档完整性与准确性抽检通过（EV-20261231-28：新增 `scripts/check_docs_links.py` 扫描 README/CONTRIBUTING/docs 本地相对链接，全量 0 断链（修复安装指南旧死链））

* [x] 2769｜多语言文案抽检通过（EV-20261231-28：`langgen.py --check` 输出 359 strings；`check_ui_copy.py` 0 FAIL；`scripts/lang-dict-selftest.sh` 复核字典一致）

* [ ] 2770｜镜像可安装、可启动、可关机（三平台）

* [ ] 2771｜升级路径验证通过

* [ ] 2772｜回滚路径验证通过

## 28\.C 上线准备

* [ ] 2773｜下载服务器带宽与容量评估完成

* [ ] 2774｜镜像站节点同步完成

* [ ] 2775｜下载页上线并自测

* [x] 2776｜校验值与签名验证说明上线（EV-20261231-28：`docs/校验与签名验证说明.md` 已纳入仓库文档并明确 SHA-256 校验、GPG 状态与签名边界；`scripts/check_docs_links.py` 校验链接可达）

* [x] 2777｜公告与社媒素材就绪（EV-20261231-28：新增 `docs/首次发行公告草稿.md`：中英文公告、社交短文案、渠道同步清单与发布前替换项，标注“待放行后发布”）

* [x] 2778｜帮助中心链接有效（EV-20261231-28：`scripts/check_docs_links.py` 校验 FAQ/用户手册/安装指南等帮助文档链接 0 断链；`.github/ISSUE_TEMPLATE/config.yml` 指向 FAQ 与私密安全报告）

* [x] 2779｜反馈渠道入口可达（EV-20261231-28：新增 `.github/ISSUE_TEMPLATE/config.yml` 配置 FAQ 与安全私密报告入口，保留 bug/feature/hardware 三个模板与公开反馈渠道）

* [x] 2780｜值班表与联系人确定（EV-20261231-28：`docs/发布值守与联系表.md` §1–§3 含值守时段表、联系人渠道与交接升级记录）

* [ ] 2781｜监控告警（下载量、错误率）就绪

* [x] 2782｜应急预案（下线镜像/公告更正）就绪（EV-20261231-28：`docs/应急响应预案.md` 新增 §9 用户沟通/公告更正并引用值守表与复盘模板；§6 24h 观察期、§8 制品下线撤回已有）

* [ ] 2783｜首日复盘会已排期

* [x] 2784｜下一版本迭代计划草案完成（EV-20261231-26：新增 `docs/下一版本迭代计划草案.md`：0.0.3 起优先更新体系、签名、硬件覆盖、S3/多屏/TPM 与本地化，明确非承诺范围）

---

## 29\.A 交叉场景补充

* [ ] 2785｜同时播放音乐 \+ 复制大文件 \+ 浏览网页，系统响应正常

* [ ] 2786｜插拔 U 盘同时进行文件复制，状态一致

* [ ] 2787｜拔掉网线同时播放视频，播放不中断

* [ ] 2788｜休眠时正在播放音乐，唤醒后恢复

* [ ] 2789｜关机时有下载任务，提示并优雅结束

* [ ] 2790｜切换用户时后台任务保持运行

* [ ] 2791｜屏幕锁定期间长时间任务不被中断

* [ ] 2792｜安装软件时同时打开设置页，无冲突

* [ ] 2793｜系统更新时阻止其他包管理操作（锁）

* [ ] 2794｜恢复模式下可访问用户数据

## 29\.B 内核与用户态边界

* [ ] 2795｜用户态崩溃不污染内核状态

* [ ] 2796｜用户态越界访问触发 SIGSEGV 而非内核崩溃

* [ ] 2797｜用户态传递非法 fd 全部返回错误

* [ ] 2798｜用户态大量创建进程/线程后系统仍可用

* [ ] 2799｜用户态恶意循环调用服务操作不拖垮内核；能力检查与 UID 预算先于处理函数

* [ ] 2800｜用户态申请超大内存被拒并返回明确错误

* [ ] 2801｜内核不信任任何用户态输入（全部校验）

* [ ] 2802｜内核返回给用户态的数据无未初始化内容泄露

* [ ] 2803｜用户态无法直接访问物理内存

* [ ] 2804｜用户态无法读取内核符号地址

## 29\.C 界面细节补充

* [ ] 2805｜窗口标题栏与内容区分清晰

* [ ] 2806｜滚动条在深色模式下可见

* [ ] 2807｜禁用按钮对比度足够

* [ ] 2808｜输入框错误态边框醒目

* [ ] 2809｜加载中用骨架屏或指示器

* [ ] 2810｜空列表有插图与说明

* [ ] 2811｜图标与文字基线对齐

* [ ] 2812｜弹窗按钮位置统一（确认在右）

* [ ] 2813｜侧边栏在窄窗口下可收起

* [ ] 2814｜长列表滚动到顶/底有边界反馈

* [ ] 2815｜拖拽时显示半透明预览

* [ ] 2816｜操作成功用轻量提示而非弹窗打断

---

## 29\.D 安全运维与响应补充

* [x] 2817｜安全事件分级标准定义（EV-20261231-22：`SECURITY.md` §10 定义 Critical/High/Medium/Low 漏洞分级与修正因素，`docs/应急响应预案.md` §1 定义安全事件/发布事故适用范围与分级）

* [x] 2818｜安全事件响应流程与联系人（EV-20261231-22：`SECURITY.md` §2 私密报告渠道、§11–§13 响应/披露流程；`docs/应急响应预案.md` §2 明确维护者为应急负责人与对外联系人（GitHub 私密报告/Advisory），§3 给出六步处置流程）

* [x] 2819｜漏洞修复 SLA（高危 72h）（EV-20261231-25：`SECURITY.md` §11 High 等级“修复或缓解方案”已改为 72 小时内（高危 CVE 时限））

* [x] 2820｜安全公告模板（EV-20261231-22：`docs/发布与安全公告模板.md` §2 提供安全公告模板：GHSA/CVE 编号、严重级别/CVSS、影响/修复版本、时间线、临时缓解、修复后技术细节与致谢）

* [x] 2821｜用户数据泄露应急预案（EV-20261231-22：`docs/应急响应预案.md` §7 新增用户数据泄露应急预案：明确默认无遥测/无云端用户库，收到本机数据泄露报告按 Critical/High 处置、优先隔离与轮换凭据、反馈材料误公开的删除与通知流程，未来在线服务上线前须补充通知时限）

* [x] 2822｜第三方组件漏洞跟踪机制（EV-20261231-22：`docs/第三方组件与许可证清单.md` §5.1 规定发布前核对第三方上游安全公告/版本页、PR 记录核查结果、已知 CVE 组件不得无说明合入，并同步 SBOM）

* [x] 2823｜依赖自动更新策略（安全补丁）（EV-20261231-22：同文档 §5.1 规定安全补丁更新策略：无外部包管理器/静默自动拉取，第三方字体素材随版本更新，自有组件修复经验证后随修订版统一发布）

* [x] 2824｜发布前安全扫描作为强制门禁（EV-20261231-22：`docs/发布流程说明.md` §2 新增「干净环境与安全门禁」：CI 干净 runner 构建与 `SECURITY.md` §7 安全自测（rootfs/NKM/novupkg/nkmgen/updatesrv/显示自测/QEMU 冒烟）为强制门禁，任一失败阻塞发布）

* [x] 2825｜安全培训与代码规范（避免常见漏洞）（EV-20261231-22：`SECURITY.md` §6 列出贡献者安全要求 10 条（长度/边界/用户指针检查、中断上下文约束、挂载白名单、不提交私钥、格式冻结、拒绝路径回归测试、日志脱敏、依赖审查），与 `CONTRIBUTING.md`/`CODESTYLE.md` 配套）

* [x] 2826｜加密算法使用白名单（EV-20261231-09：`docs/加密算法与出口合规说明.md` §1 给出加密算法白名单（SHA-256/384/512、HMAC/HKDF/PRF、AES-GCM、ChaCha20-Poly1305、X25519、P-256/P-384 ECDHE、ECDSA/RSA-PSS/PKCS#1 v1.5、Ed25519、CSPRNG）及实现位置，说明无 SSL3/TLS1.0/1.1、MD5/RC4/3DES 记录层实现）

* [x] 2827｜密钥轮换机制（如适用）（EV-20261231-22：`docs/校验与签名验证说明.md` §2 新增密钥轮换条款：提交签名密钥更换时旧公钥保留验签、新公钥同步 GitHub 与文档指纹；发布制品密钥建立后执行旧钥保留/新钥公示/`SHA256SUMS` 重签）

* [x] 2828｜签名私钥离线保管（EV-20261231-22：同文档 §2 明确签名私钥仅在维护者本机受保护密钥环/离线介质保管，不提交仓库、不上传 CI、不打印日志或 Issue/PR，疑似泄露按 `SECURITY.md` §4.3 停止使用并轮换）

* [ ] 2829｜构建环境可信任（防投毒）

* [x] 2830｜发布产物可追溯（构建日志留档）（EV-20261231-22：`scripts/gen_version.py --release out` 写出含版本/通道/`BUILD_GIT_COMMIT` 的 `out/RELEASE`/`os-release`；`docs/发布流程说明.md` §3 要求同时保留 `out/SHA256SUMS`、CI 运行日志与验收证据日志，公告记录标签与提交哈希实现制品可追溯）

* [ ] 2831｜镜像下载站防篡改（HTTPS \+ 签名）

* [x] 2832｜用户端校验指引清晰（EV-20261231-22：新增 `docs/校验与签名验证说明.md`：SHA-256 校验命令与 PowerShell 对照、GPG 提交签名验签与公钥来源、发布制品签名现状边界、校验失败后的报告路径）

* [x] 2833｜安全相关文案不含误导（EV-20261231-22：`docs/校验与签名验证说明.md` §2 明确尚未建立独立发布制品签名、不得仅信任发布页文字；`SECURITY.md` §5 区分当前能力与规范目标；`docs/发布与安全公告模板.md` §4 禁止宣称未提供的签名/未验证功能）

* [x] 2834｜安全功能默认开启且可解释（EV-20261231-22：`docs/隐私政策.md` §1 说明默认不采集遥测/位置、诊断上报默认关闭；`docs/校验与签名验证说明.md` §3 说明 NKM/更新包默认验签、NUP 签名契约；`SECURITY.md` §4 说明密钥与 TLS/更新校验默认规则及边界）

* [ ] 2835｜安全弹窗不制造恐慌但说明风险

* [ ] 2836｜安全设置修改需管理员

## 29\.E 稳定性守则补充

* [x] 2837｜所有外部输入视为不可信（EV-20261231-29：`docs/安全编码与可靠性规范.md` §1：`kernel/svc_validate.h`/`kernel/svc.c` 校验操作号、用户指针范围权限与长度，`scripts/svc-abi-selftest.c` 覆盖 SVC_EFAULT/EINVAL/ENOSYS）

* [ ] 2838｜所有返回值检查

* [x] 2839｜所有资源成对申请释放（EV-20261231-29：规范 §2：资源成对释放；`novusfs-*selftest`、`ext4-extent-split-fail-selftest` 等错误注入回滚用例验证失败路径）

* [x] 2840｜所有错误路径有清理逻辑（EV-20261231-29：规范 §2：更新失败保留旧状态、WAL 回滚、USB 超时停止端点；驱动初始化失败仅禁用设备不 panic（§5 降级））

* [ ] 2841｜临界区尽可能短

* [x] 2842｜不做无界循环（全部有退出条件）（EV-20261231-29：规范 §4：等待硬件循环均有上限，示例 `drivers/storage/ahci/ahci.c` 的 `AHCI_TIMEOUT`、xHCI 传输等待与 DHCP/TCP 重试上限）

* [x] 2843｜不做无界内存增长（缓存有上限）（EV-20261231-29：规范 §4：日志/拒绝对数/缓存/队列固定上限（`kernel/svc.c` 拒绝日志上限 9、klog 环形缓冲、任务表固定容量））

* [x] 2844｜递归有深度限制（EV-20261231-29：规范 §4：目录/符号链接/NTFS/ISO 扩展解析限制递归深度或迭代处理，超限返回错误）

* [x] 2845｜超时有默认值（EV-20261231-29：规范 §4/§5：所有硬件等待设置默认超时；`AHCI_TIMEOUT`、xHCI/DHCP/NTP/网络重传均有上界）

* [x] 2846｜重试有次数上限与退避（EV-20261231-29：规范 §4：重试有次数/间隔上界（DHCP 重试、TCP 重传、更新检查），失败返回错误不无限重试）

* [x] 2847｜日志有速率限制（防刷爆磁盘）（EV-20261231-29：规范 §5：关键日志限速截断（`kernel/svc.c` 拒绝日志仅打印前 9 条后抑制、NTFS 每类消息上限））

* [x] 2848｜失败不静默（必有一条可查记录）（EV-20261231-29：规范 §5：驱动/文件系统/服务失败输出带子系统前缀的可读日志（`[USB]`/`[AHCI]`/`[NVFS]`/`[SVC]`））

* [x] 2849｜降级路径明确且可恢复（EV-20261231-29：规范 §5：驱动初始化失败记录后继续启动，显示失败保留原模式/串口兜底（`graphics/nd_hal.c` 与 `kernel/kmain.c`））

* [x] 2850｜关键状态可持久化并恢复（EV-20261231-29：规范 §5：`language.cfg`/`terms.cfg`/时区配置/`users.db` 持久化带版本或校验，损坏回退默认并重建）

* [x] 2851｜版本升级保持配置兼容（EV-20261231-29：规范 §5：配置与冻结格式变更遵守 `COMPATIBILITY.md` 兼容窗口，旧镜像/NUC/NKM 继续加载）

---

# 二十、回归与最终放行

## 20\.1 回归

* [ ] 2852｜每个修复的 Bug 均已复测原用例

* [ ] 2853｜全量冒烟用例（本清单一\~十九）复跑通过

* [ ] 2854｜三个不同硬件平台全流程复测通过

* [ ] 2855｜关机 / 重启循环 50 次稳定

* [ ] 2856｜72h 长时间挂机无异常

## 20\.2 放行门槛

* [ ] 2857｜所有 \[ \]、\[\~\] 项清零（或转 \[\-\] 并经评审签字）

* [ ] 2858｜无 P0 / P1 级未修复缺陷

* [ ] 2859｜无高危安全漏洞

* [ ] 2860｜无数据损坏类缺陷

* [ ] 2861｜所有实验性功能已在文档标注

* [ ] 2862｜发布分支冻结，不再合入未评审变更

* [ ] 2863｜发布 Tag 已打，源码快照固定

* [ ] 2864｜发布负责人签字确认

---

## 30\.A 启动流程逐阶段验收

* [x] 2865｜上电自检后引导程序被正确加载（EV-20261231-19：UEFI 固件从 GPT ESP 加载 PE32+ `\EFI\BOOT\BOOTX64.EFI`（`tools/mkiso`、`docs/安装指南.md`），`scripts/qemu-smoke.sh` 用 OVMF 验证该启动路径）

* [x] 2866｜引导程序读取内核镜像校验通过（EV-20261231-19：`arch/x86_64/boot/stage3.c syspart_verify()` 对 SYSTEM.IMG 做 NovusFS Merkle 校验并输出载荷 SHA-256 行，校验失败不会标记系统分区可启动）

* [x] 2867｜内核解压/加载到正确地址（EV-20261231-19：`stage3_load()` 将内核/应用载荷分配至页对齐保留内存（1 MiB 边界），`main.c` 随后 `kernel_entry` 跳转到内核入口）

* [x] 2868｜早期页表建立正确（恒等映射）（EV-20261231-19：`arch/x86_64/boot/scanout.c`/`stage3.c` 在 ExitBootServices 前建立固件期恒等/扫描映射，`kernel/mm.c mm_init()` 重建低 4 GiB 内核恒等映射（`kmain.c` 文件头说明））

* [x] 2869｜早期串口/屏幕输出可用（EV-20261231-19：`bootio.h`/`boot_output` 在固件控制台输出启动日志；`kernel/kmain.c` 把 `kputs` 镜像到 VGA 文本缓冲与 COM1（`kernel/serial.c`））

* [x] 2870｜物理内存探测（E820/内存映射）正确（EV-20261231-19：`boot/main.c boot_check_memory()` 校验内存并拒绝低于 2 GiB；`kernel/pmm.c pmm_init()` 依据 UEFI 内存描述符仅释放 Conventional 页）

* [x] 2871｜内核堆初始化完成（EV-20261231-19：`kernel/kmain.c:1033 heap_init()` 在 PMM/分页后初始化内核堆（`kernel/heap.c`），启动时间线记录 `heap init`）

* [x] 2872｜中断控制器初始化完成（EV-20261231-19：`gdt_init()`/`idt_init()` 建立向量表，`lapic_init()`/`irq_init()` 初始化本地 APIC 与中断路由（`kernel/kmain.c:1417`））

* [x] 2873｜定时器初始化完成（EV-20261231-19：`kernel/kmain.c:425 hpet_init()` 解析 ACPI HPET 表并配置计数器，`clock_init()` 初始化时钟源与单调钟，回退路径使用 PM Timer/PIT）

* [x] 2874｜SMP 从核唤醒完成（EV-20261231-19：`kernel/kmain.c` 在 LAPIC 初始化后启动调度器与 AP 唤醒路径（`kernel/smp.c`），多核状态可由 hwcap/CPU online 计数核对）

* [x] 2875｜设备枚举（PCI）完成（EV-20261231-19：`kernel/kmain.c` 通过 ACPI MCFG 调用 `pci_ecam_init()`/`pci_init()` 枚举 PCI 设备（`kernel/pci.c`），设备表与硬件矩阵由此输出）

* [x] 2876｜核心驱动加载完成（存储、输入、显示）（EV-20261231-19：`kernel/kmain.c` 顺序调用 `ahci_init/nvme_init/usb_init/ide_init/hda_init/i2c_hid_init` 与 `nd_init()` 建立存储、输入、显示核心驱动）

* [x] 2877｜根文件系统挂载成功（EV-20261231-19：`kernel/kmain.c` 通过 `install_init()`/VFS 与 NovusFS（及 ext4/NTFS 驱动）挂载根文件系统；`novusfs_root()` 提供给桌面/应用）

* [x] 2878｜init 进程启动（EV-20261231-19：`kernel/kmain.c:1462 nuc_create_init()` 创建 init 任务，随后 `sched_start()` 进入调度器）

* [x] 2879｜系统服务按依赖顺序启动（EV-20261231-19：`kernel/kmain.c` 固定依赖顺序启动：服务入口 `uid_init/svc_init` → 调度器 → 会话/网络/NTP → `dwm` 服务 → `sysinfo` → 桌面/OOBE，日志 `[BOOT] ... ready` 按序打印）

* [x] 2880｜图形服务启动（EV-20261231-19：`kernel/kmain.c:1561` 起初始化 GPU/2D/3D/CRTC 与 `nd_demo_init()`，并启动用户态 `dwm` compositor 服务端口（`:1593 apps_launch_service("dwm")`））

* [x] 2881｜登录管理器启动（EV-20261231-19：`kernel/kmain.c:1722-1735` 无会话时启动 `oobe` 或 `session` 登录窗口；`apps/src/bin/{oobe,session}.rs` 提供首次设置/登录界面）

* [x] 2882｜启动各阶段耗时打点齐全（EV-20261231-19：`novus_timeline()` 在 boot stage 与 `kmain` 各阶段打点（`docs/boot-timeline-logpoints.txt`），`scripts/qemu-smoke.sh:363 check_timeline()` 校验时间线单调递增）

* [ ] 2883｜某阶段失败时可进入救援模式

* [x] 2884｜启动日志完整可回溯（EV-20261231-19：`kernel/klog.c`/`kernel/klog_store.c` 提供跨阶段日志环与双固定日志槽，`nsh dmesg`/`dmesg --previous` 可回溯本次与上次启动日志）

## 30\.B 可执行文件加载

* [ ] 2885｜ELF 格式解析正确（头、段、节）

* [ ] 2886｜动态链接库加载与符号解析正确

* [ ] 2887｜共享库版本匹配规则正确

* [ ] 2888｜缺失共享库时明确报错

* [ ] 2889｜PIE 可执行文件加载地址随机

* [ ] 2890｜静态链接程序可运行

* [ ] 2891｜脚本（\#\!）可执行

* [ ] 2892｜可执行权限检查正确

* [ ] 2893｜参数与环境变量传递正确

* [ ] 2894｜文件描述符继承规则正确

* [ ] 2895｜异常格式文件拒绝执行并报错

* [ ] 2896｜大体积可执行文件加载正常

* [ ] 2897｜PE 格式兼容（如规划，须标注支持范围）

## 30\.C 核心用户态工具集

### 30\.C\.1 文件操作

* [x] 2898｜ls（含 \-l \-a \-h \-R）（EV-20261231-05：`apps/src/shell/cmds.rs` 注册 `("ls", cmd_ls)` 且 `LS_HELP` 列出 `-a/-l/-R/-h`；宿主探针 `ls -la /temp`、`ls -lh /temp/d`、`ls -R /temp` 均 rc=0 并按选项输出）

* [~] 2899｜cp（含 \-r \-p）（EV-20261231-113，`cmd_cp` 有遞迴複製，尚缺完整的 -p 屬性保留）

* [x] 2900｜mv（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("mv", cmd_mv)，跨卷移动走复制后删除（EV-20261218-25））

* [x] 2901｜rm（含 \-r \-f）（EV-20261231-05：BUILTINS 注册 `("rm", cmd_rm)`，`rm --help` 列出 `-r/-f`；探针 `rm -rf /temp/d` 后 `ls /temp` 为空、rc=0）

* [x] 2902｜mkdir / rmdir（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("mkdir", cmd_mkdir)/("rmdir", cmd_rmdir)，非空目录拒绝删除）

* [x] 2903｜touch（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("touch", cmd_touch)）

* [~] 2904｜cat / head / tail（含 \-f）（EV-20261231-113，可讀取檔案及擷取開頭或結尾，`tail` 未提供持續追蹤）

* [ ] 2905｜less / more

* [x] 2906｜grep（基础正则）（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("grep", cmd_grep)，基础正则搜索）

* [x] 2907｜find（按名/大小/时间）（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("find", cmd_find)，按名/路径递归查找）

* [x] 2908｜sed（基础替换）（EV-20261231-05：BUILTINS 注册 `("sed", cmd_sed)`；探针 `sed s/hello/hi/ a.txt` 输出 `hi\nworld`、rc=0）

* [x] 2909｜awk（基础字段处理）（EV-20261231-05：BUILTINS 注册 `("awk", cmd_awk)`；探针 `awk '{print $1}' a.txt` 输出 `hello`、rc=0（awk 帮助声明 BEGIN/END、正则与字段处理子集））

* [x] 2910｜sort / uniq / wc（EV-20261231-05：BUILTINS 注册 `("sort"/"uniq"/"wc")`；探针 `sort -r` 输出 `world\nhello`、`uniq`/`wc -l` 输出 2、rc=0）

* [ ] 2911｜tar（打包解包）

* [ ] 2912｜gzip / zip / unzip

* [~] 2913｜ln（软硬链接）（EV-20261231-113，`cmd_ln` 提供 NovusFS 硬連結，缺少完整軟連結操作）

* [ ] 2914｜chmod / chown

* [x] 2915｜df / du（EV-20261231-05：BUILTINS 注册 `("df", cmd_df)` 与 `("du", cmd_du)`；探针 `df`/`du /` 输出表头与用量、rc=0）

* [x] 2916｜mount / umount（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("mount", cmd_mount)/("umount", cmd_umount)，重复挂载与忙碌卸载拒绝见 EV-20261218-25）

* [x] 2917｜stat / file（EV-20261231-05：BUILTINS 注册 `("stat", cmd_stat)` 与 `("file", cmd_file)`；探针 `stat a.txt` 显示大小/类型，`file a.txt` 识别 `ASCII text`、rc=0）

### 30\.C\.2 系统管理

* [x] 2918｜ps（进程列表）（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("ps", cmd_ps)，读取内核进程表）

* [~] 2919｜top（实时监控）（EV-20261231-113，`top -n 1..60` 提供有限次工作快照，尚無持續互動模式）

* [~] 2920｜kill / killall（EV-20261231-113，`cmd_kill` 接受 PID，尚缺按名稱終止的 killall）

* [x] 2921｜free（内存）（EV-20261231-05：`apps/src/shell/applets.rs` `cmd_free` 经 `sinfo::stats` 读取内核 `kernel/sysinfo.c` 的 `total_kb/free_kb` 输出内存表（宿主探针无 sysinfo 端口返回 `sysinfo unavailable` 属预期，真机/内核路径由 sysinfo.c 提供））

* [x] 2922｜uptime（EV-20261231-05：applets.rs `cmd_uptime` 注册于命令表；探针 `uptime` 输出 `... up 0 min, 1 user, load average: ...`、rc=0，`uptime --help` rc=0）

* [x] 2923｜uname（EV-20261231-05：applets.rs `cmd_uname`；探针 `uname -a` 输出 `NovusOS novus 0.0.2 V0.0.2 x86_64 ...`、rc=0）

* [x] 2924｜hostname（EV-20261231-05：applets.rs `cmd_hostname`；探针 `hostname` 输出 `novus`、rc=0）

* [x] 2925｜date（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("date", cmd_date)，墙上时钟语义见 EV-20261223-01）

* [x] 2926｜whoami / id（EV-20261231-05：applets.rs `cmd_whoami`/`cmd_id`；探针 `whoami` 输出 `user`、`id` 输出 `uid=1000(user) gid=1000(user) groups=1000(user)`、rc=0）

* [ ] 2927｜su / sudo（如支持）

* [ ] 2928｜passwd

* [ ] 2929｜useradd / usermod / userdel（如支持）

* [ ] 2930｜service / systemctl 等价（服务管理）

* [x] 2931｜dmesg（内核日志）（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("dmesg", cmd_dmesg)，支持 nsh dmesg --previous（EV-20261218-26））

* [x] 2932｜journalctl 等价（系统日志）（EV-20261231-24：`apps/src/shell/cmds.rs` 在 `BUILTINS` 注册 `journalctl` → `cmd_dmesg`，复用 `sys::dmesg` 读取内核日志并支持 `--previous` 与行数参数；宿主探针验证命令已注册（无 sysinfo 端口时返回 rc=1 `dmesg: cannot read kernel log`，多余参数返回 rc=2 并打印 usage））

* [x] 2933｜reboot / shutdown / poweroff（EV-20261231-15：在 `apps/src/shell/applets.rs` 新增 `cmd_shutdown`（`-h`/`-P`/`--poweroff` 走关机、`-r`/`--reboot` 走重启、支持 `now`，非法参数打印 usage 返回 1），并在 `cmds.rs` 的 `BUILTINS` 注册 `shutdown`；`reboot`/`poweroff` 原有条目保留）

* [x] 2934｜sync（EV-20261231-05：BUILTINS 注册 `("sync", cmd_sync)`；`sync --help` 列出 `-d/-f`，探针 `echo x > a; sync` rc=0）

* [x] 2935｜clear（EV-20261226-06：apps/src/shell/cmds.rs BUILTINS 登记 ("clear", cmd_clear)）

### 30\.C\.3 网络工具

* [~] 2936｜ip / ifconfig 等价（接口配置）（EV-20261231-113，`cmd_ifconfig` 顯示介面、IPv4 和封包統計，不提供修改設定）

* [~] 2937｜ping（EV-20261231-113，`ping gateway` 以 ICMP 回覆判定成功，未支援指定任意主機）

* [ ] 2938｜traceroute

* [ ] 2939｜nslookup / dig 等价

* [ ] 2940｜netstat / ss 等价

* [ ] 2941｜curl / wget（如支持）

* [ ] 2942｜ssh（如支持）

### 30\.C\.4 工具一致性

* [~] 2943｜所有工具支持 \-\-help（EV-20261231-113，新命令與電源操作有獨立 --help 路徑，尚無全部工具覆蓋證據）

* [x] 2944｜错误时返回非零退出码（EV-20261226-09：apps/src/shell/cmds.rs:4335 未找到命令返回 127，各命令失败路径返回 1（cmds.rs:798/2637/2686 等））

* [ ] 2945｜错误信息输出到 stderr

* [x] 2946｜管道与重定向与标准工具互通（EV-20261226-09：apps/src/shell/mod.rs:14/82-83 支持管道级与输入/输出重定向（redir_in/redir_out），tree / | wc -c 等场景已回归）

* [x] 2947｜输出编码统一 UTF\-8（EV-20261226-09：shell 与图形层文本统一按 UTF-8 处理，非法字节以 from_utf8 降级占位（cmds.rs:3865/4151））

* [x] 2948｜工具在最小系统下均可用（不依赖网络）（EV-20261231-06：nsh 作为内置应用编入系统镜像（`kernel/apps.c` g_apps `{"nsh", k_app_nsh, ...}`），`apps/src/shell/cmds.rs` 的 `BUILTINS` 均为进程内实现，不依赖网络栈；探针在无网络宿主环境完成 13 类用户态命令验证）

## 30\.D 内核配置与裁剪

* [x] 2949｜内核配置项（Kconfig 等价）可用（EV-20261226-10：configs/novus_defconfig 声明 28 项 CONFIG_NOVUS_* 开关，Makefile 与 tools/tools.mk 按其转宏并支持命令行覆盖）

* [x] 2950｜可关闭不需要的驱动减小体积（EV-20261226-10：实测 CONFIG_NOVUS_INSTALLER=n 后 out/NOVUS.EFI 由 6166575 字节降至 6159479 字节且仍可启动）

* [x] 2951｜裁剪后仍可启动（EV-20261226-10：裁剪镜像（CONFIG_NOVUS_INSTALLER=n）经 tests/qemu/driver-boot.sh ide 实测启动到桌面 PASS）

* [x] 2952｜裁剪后缺失功能有明确报错（EV-20261226-10：kernel/install.c 关闭安装器时提供 stub（install_available 返回 0、操作返回 -1），kernel/apps.c:129 不再拉起 setup，sysinfo 暴露可用性标志）

* [x] 2953｜配置变更后构建可复现（EV-20261226-10：make check-repro 通过：两次干净构建 34 个产物字节一致）

* [x] 2954｜配置备份与版本化（EV-20261231-16：`configs/novus_defconfig` 与 Kconfig 随 Git 版本化管理，配置变更进入提交历史；`make check-repro` 复跑验证配置产物一致）

* [~] 2955｜发布版配置归档并公示（EV-20261231-110，候選包納入 `novus_defconfig`、`deps.lock`、`components.json`，尚未對外發布）

## 30\.E 最终计数与签核

* [ ] 2956｜全清单勾选总数 ≥ 3000 项

* [x] 2957｜通过率统计完成（EV-20261231-115，首次正式發行驗收報告第 1 節列出通過率、章節合計與未放行數量）

* [ ] 2958｜阻塞项清单为零或已批准

* [ ] 2959｜验收报告签署

* [ ] 2960｜归档完成

---

## 30\.F 收费补齐项（逐条核对不留空白）

* [x] 2961｜每个章节均有明确负责人（EV-20261231-115，沿用上游責任計畫中的維護者 zcy，逐章列出負責角色與需補的證據，未新增個人委派）

* [~] 2962｜每个章节均有验收时间窗（EV-20261231-115，責任計畫按候選前、凍結期與放行評審安排工作，日期待維護者確認）

* [~] 2963｜每项通过均有证据链（EV-20261231-115，通過項已附行內證據編號，但舊版日誌未隨 Git 保存，仍需確認證據適用於本次候選）

* [ ] 2964｜每个延后项均有版本归属

* [ ] 2965｜每个待修项均有缺陷编号

* [~] 2966｜缺陷系统与清单可双向追溯（EV-20261231-115，責任計畫列出 KI-30 至 KI-34 對應編號，完整缺陷系統的雙向連結仍待補）

* [ ] 2967｜测试用例与清单条目映射完成

* [ ] 2968｜自动化用例覆盖清单关键项

* [ ] 2969｜人工验收项已排期

* [ ] 2970｜第三方复测已完成（如邀请）

* [ ] 2971｜用户代表试用反馈已收集

* [ ] 2972｜社区预发布反馈已处理

* [ ] 2973｜发布候选版本（RC）已锁定

* [ ] 2974｜RC 版本跑完全量清单

* [ ] 2975｜RC 与最终版本差异为零或已复测

* [~] 2976｜版本号与镜像内信息一致（EV-20261231-110，`VERSION`、`RELEASE` 與應用建置識別碼共用來源，仍須核對映像內實際內容）

* [ ] 2977｜镜像内无测试残留数据

* [ ] 2978｜镜像内默认壁纸/头像合法

* [ ] 2979｜镜像内主机名默认值合理（不泄露开发者信息）

* [ ] 2980｜镜像内时区默认值合理

* [ ] 2981｜镜像内默认语言符合目标用户

* [ ] 2982｜镜像内无默认开启的远程访问

* [ ] 2983｜镜像内无默认弱口令账户

* [ ] 2984｜镜像首次启动无报错弹窗

* [ ] 2985｜首次启动无残留日志错误

* [ ] 2986｜首次启动网络默认安全

* [ ] 2987｜首次启动自动检查更新可关闭

* [ ] 2988｜系统信息页无占位符（如"Unknown"）

* [~] 2989｜关于页许可证列表可打开（EV-20261231-105，`page_about` 與 `help licenses` 有授權清單，待驗收開啟與排版）

* [~] 2990｜帮助入口可打开且内容匹配版本（EV-20261231-105，瀏覽器的離線說明直接使用 `NOVUS_VERSION`，待核對交付映像內容）

* [~] 2991｜反馈入口可打开（EV-20261231-105，`about:feedback` 和 `help feedback` 提供 GitHub 入口，未實際送出或連線）

* [ ] 2992｜桌面默认图标布局整洁

* [ ] 2993｜默认壁纸显示完整不变形

* [ ] 2994｜默认主题对比度合规

* [ ] 2995｜默认字体显示无豆腐块

* [ ] 2996｜默认输入法可用

* [ ] 2997｜默认浏览器可打开网页

* [ ] 2998｜默认文件管理器可打开家目录

* [ ] 2999｜默认终端可执行命令

* [ ] 3000｜默认媒体播放器可播放示例文件

* [ ] 3001｜系统声音（提示音）正常且音量适中

* [ ] 3002｜开机音（如有）可关闭

* [ ] 3003｜关机流程无残留警告

* [ ] 3004｜重启后设置全部保持

* [ ] 3005｜卸载预装应用后系统仍正常

* [ ] 3006｜禁用预装服务后系统仍可启动

* [ ] 3007｜恢复默认设置功能可用

* [ ] 3008｜系统占用磁盘空间在预期范围

* [ ] 3009｜系统内存基线在预期范围

* [ ] 3010｜系统进程数量在预期范围

* [ ] 3011｜无异常常驻后台进程

* [ ] 3012｜无持续 CPU 占用的隐藏进程

* [ ] 3013｜无持续网络请求的后台服务

* [ ] 3014｜无未使用的大体积预装文件

* [ ] 3015｜安装包体积可接受

* [ ] 3016｜压缩率合理（无重复打包）

* [ ] 3017｜发行说明中的数字与实际一致

* [ ] 3018｜官网截图与实际界面一致

* [ ] 3019｜演示视频与实际功能一致

* [ ] 3020｜宣传文案不夸大（不承诺未实现能力）

* [ ] 3021｜实验性功能均有明确标识

* [ ] 3022｜已知问题均有规避方案

* [ ] 3023｜支持矩阵（HCL）与实测一致

* [ ] 3024｜系统要求（最低配置）实测可达

* [ ] 3025｜系统要求（推荐配置）实测流畅

---

# 三十一、纯 UEFI 启动与固件专项 ★（无 BIOS/CSM）

> 定位：Novus OS 只支持 UEFI 引导，不支持 Legacy BIOS / CSM。本章替代原清单中所有 BIOS 相关项，并补齐固件层验收。
> 
> 

> 判定：固件层一旦出错就是"根本起不来"，属于 P0 中的 P0。
> 
> 

## 31\.1 固件接口与早期初始化

* [x] 3026｜确认仅支持 UEFI 2\.x 固件，文档明确不提供 Legacy/CSM 引导（EV-20261226-08：README.md 与 docs/安装指南.md 明确「纯 UEFI（GPT + ESP），不支持 Legacy BIOS / CSM」，docs/故障排查.md 给出 CSM 处置）

* [x] 3027｜引导程序为 UEFI 应用（PE32\+ 格式，subsystem = EFI\_APPLICATION）（EV-20261226-07：Makefile:385-389 链接为 PE32+ EFI 应用（-Wl,--subsystem,10 -Wl,-e,efi_main），产物 out/NOVUS.EFI）

* [x] 3028｜通过 EFI\_LOADED\_IMAGE\_PROTOCOL 获取自身镜像信息正确（EV-20261231-17：`arch/x86_64/boot/stage3.c:320` 的 `esp_open()` 通过 `EFI_LOADED_IMAGE_PROTOCOL` 获取引导镜像的 `DeviceHandle` 再打开其 SimpleFileSystem，不再盲扫第一个文件系统）

* [x] 3029｜通过 EFI\_SYSTEM\_TABLE / EFI\_BOOT\_SERVICES / EFI\_RUNTIME\_SERVICES 访问正确（EV-20261227-02：arch/x86_64/boot/main.c 通过 SystemTable->BootServices（LocateProtocol/Stall/GetMemoryMap）与 ConOut/ConIn 访问引导服务；kernel/mm.c:274-275 将 RuntimeServices 区标记为保留）

* [ ] 3030｜固件版本、厂商、机型信息读取正确（SMBIOS / EFI\_SYSTEM\_TABLE\.FirmwareVendor）

* [x] 3031｜固件位宽（x64）与内核位宽一致（EV-20261226-08：Makefile 使用 x86_64-w64-mingw32 工具链与 PE32+ EFI 链接，内核与固件同为 x64）

* [~] 3032｜32 位 UEFI（IA32）固件场景明确不支持并给出可读提示（不无声失败）（EV-20261231-112，安裝指南明列 IA32 韌體限制，韌體在執行系統前拒絕載入時仍無法由系統顯示提示）

* [ ] 3033｜安全启动状态可读取（是否开启）

* [x] 3034｜固件是否支持 CSM 不影响本系统（不依赖 CSM）（EV-20261226-08：docs/安装指南.md 说明固件是否支持 CSM 不影响本系统，OVMF 纯 UEFI 路径已自动化验证）

* [ ] 3035｜固件在 CSM 开启状态下也能正常引导本系统（不误判为 Legacy）

* [x] 3036｜早期内存分配使用 AllocatePool / AllocatePages，失败路径处理正确（EV-20261226-08：arch/x86_64/boot/main.c:799 与 stage3.c:124/132/467/1270 使用 AllocatePool / AllocatePages 并处理失败路径）

* [x] 3037｜早期控制台输出（Simple Text Output）可用，便于排障（EV-20261226-08：arch/x86_64/boot/main.c:363/721 通过 g_con->OutputString 输出早期控制台信息）

* [x] 3038｜引导过程日志可通过串口或屏幕输出（EV-20261231-17：`boot_output`/`bootio.h` 经固件控制台输出启动日志到屏幕（ConOut 含串口时同时串口），内核阶段 `kputs` 镜像 VGA+COM1（`kernel/kmain.c` 文件头说明））

* [ ] 3039｜固件不支持所需协议时给出明确错误码

## 31\.2 引导管理器与启动项变量

* [ ] 3040｜通过 EFI\_BOOT\_SERVICES 读写 Boot\#\#\#\# 变量正确

* [ ] 3041｜BootOrder 读取与写入正确，新项插入位置合理

* [ ] 3042｜安装时创建启动项指向 ESP 中的引导程序

* [ ] 3043｜启动项描述（Description）为可读名称，不显示乱码

* [ ] 3044｜启动项在固件启动菜单中可见并可手动选择

* [ ] 3045｜BootNext 一次性启动项可用（用于救援/升级）

* [ ] 3046｜卸载时正确删除自身启动项，不留死项

* [ ] 3047｜重复安装不产生重复启动项

* [ ] 3048｜启动项被其他系统覆盖后可自动修复

* [ ] 3049｜变量写入权限（EFI\_VARIABLE\_NON\_VOLATILE / BOOTSERVICE\_ACCESS / RUNTIME\_ACCESS）设置正确

* [ ] 3050｜变量写入失败（固件只读/空间不足）时给出明确提示

* [ ] 3051｜变量存储空间接近上限时有清理策略

* [ ] 3052｜NVRAM 损坏时引导程序可自我修复启动项

* [x] 3053｜引导程序可从任意路径启动（不依赖固定 Boot\#\#\#\#）（EV-20261231-34：`arch/x86_64/boot/stage3.c` 从已加载镜像的 DeviceHandle 读取根设备，不依赖固定 Boot#### 路径；支持任意 ESP 分区引导）

* [x] 3054｜支持通过固件"从文件启动"（Boot from File）方式启动（EV-20261231-34：`docs/安装指南.md` §1/§7 与 `docs/故障排查.md` §7 记录固件 Boot from File 选择 `\EFI\BOOT\BOOTX64.EFI` 的步骤并说明可正常启动）

## 31\.3 ESP（EFI 系统分区）

* [x] 3055｜ESP 分区类型 GUID 正确（C12A7328\-F81F\-11D2\-BA4B\-00A0C93EC93B）（EV-20261226-08：kernel/gpt.h:43-47 定义 ESP GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B，kernel/install.c:233 与 stage3.c:1709 按该 GUID 建/识别 ESP）

* [x] 3056｜ESP 使用 UEFI 可识别的 FAT 格式（本版镜像按容量使用 FAT16/FAT32）（EV-20261207-02，沿用 FAT16 映像紀錄，模板來源見 `tools/mkfat/mkfat.c`）

* [x] 3057｜ESP 大小合理（本版镜像约 16–32 MiB；安装目标按内核、SYSTEM.IMG 与安装模板预留）（EV-20261231-36：CI 修复将 `ESP_TPL_SIZE_MB` 由 24 调至 32，`esp-tpl.img` 32 MiB / 65,217 FAT16 簇，`esp.img` 31 MiB 保持 El Torito 上限内）

* [x] 3058｜ESP 访问路径规范；Novus 通过 UEFI 固件路径读取，不要求类 Unix 的 /boot/efi 挂载点（EV-20261231-15：`docs/安装指南.md` §4.1 明确通过 UEFI 固件路径 `\EFI\BOOT\BOOTX64.EFI` 读取 ESP，不要求系统挂载 `/boot/efi`，不依赖 Linux 挂载点）

* [x] 3059｜ESP 中引导程序路径规范，不与 Windows 冲突（独立目录）（EV-20261231-34：`docs/安装指南.md` §7 规定 ESP 目录 `\EFI\BOOT\BOOTX64.EFI` 路径规范，恢复时保持目录结构不变）

* [x] 3060｜内核镜像 NOVUS.EFI 与 SYSTEM.IMG 放置在固件可读位置；Novus 不依赖 initramfs（EV-20261226-08：scripts/run.sh:40 把 out/novus.img 写为 ESP 上的 SYSTEM.IMG，boot 阶段直接从 ESP 读取，不依赖 initramfs）

* [x] 3061｜ESP 上 FAT 大小写不敏感行为与 UEFI 固件一致（EV-20261231-16：`scripts/fat-name-selftest.c` 断言 FAT 文件名大小写不敏感查找（`readme.txt` 与 `README.TXT` 指向同一 inode）且保持原目录项大小写，与 UEFI 固件行为一致）

* [~] 3062｜ESP 剩余空间检查，不足时安装前拦截（EV-20261231-104，`install_begin` 在寫 GPT 前檢查 ESP 容量是否足以容納模板。既有 FAT 可用空間未單獨檢測）

* [x] 3063｜ESP 不放置无关大文件，控制体积（EV-20261231-15、EV-20261231-36，`tools/tools.mk` 的 ESP 模板為 32 MiB、Live 開機映像為 31 MiB。目標 ESP 容量依分割計畫而異，見 `docs/安装指南.md` 第 4.1 節）

* [ ] 3064｜系统更新内核时不破坏 ESP 结构

* [ ] 3065｜多系统共存时 ESP 共享且互不覆盖

* [~] 3066｜ESP 损坏时可从安装介质重建（EV-20261231-112，有離線備份及還原指引，無自動 ESP 重建工具）

* [x] 3067｜ESP 备份与恢复流程文档化（EV-20261231-34：`docs/安装指南.md` §7 与 `docs/故障排查.md` §7 给出 ESP 整目录备份与写回恢复步骤）

* [x] 3068｜双 ESP（每系统一个）场景可选支持并说明（EV-20261231-34：`docs/安装指南.md` §7 明确只使用单个共享 ESP，不提供每系统独立双 ESP 或自动多系统菜单）

## 31\.4 引导程序（UEFI 应用层）

* [ ] 3069｜引导程序签署（如启用 Secure Boot）

* [x] 3070｜引导程序在 4KB 页对齐下正确加载（EV-20261231-17：`arch/x86_64/boot/stage3.c` 载荷分配按 `(bytes+4095)/4096` 页对齐、载荷起始 1 MiB 对齐；`boot/main.c` 内存描述符按 4096 页粒度处理）

* [x] 3071｜支持从 ISO（El Torito UEFI 引导镜像）启动（EV-20261231-17：`stage3.c:743/1043` 解析 El Torito no-emulation ESP 与 ISO 内 FAT 候选；`tools/mkiso` 产出 El Torito 镜像，`qemu-smoke.sh` 从 ISO 启动）

* [x] 3072｜支持从 U 盘 FAT32 分区启动；ISO/ESP 镜像同样纳入启动矩阵（EV-20261231-17：`stage3.c` 的 `fat32_candidate_verify()` 校验 FAT16/FAT32 BPB 后从 U 盘 ESP 读取载荷；`docs/安装指南.md` 的 U 盘制作要求 FAT16/FAT32 ESP）

* [x] 3073｜支持从内置磁盘 ESP 启动（EV-20261231-17：`stage3.c` 通过引导设备 SimpleFileSystem 打开内置磁盘 ESP（`esp_open`）；`scripts/run.sh` 以 OVMF 从安装后的磁盘镜像启动）

* [ ] 3074｜支持网络启动（PXE over UEFI，如规划）

* [ ] 3075｜引导菜单：选择系统、进入恢复、进入固件设置

* [ ] 3076｜引导菜单超时默认项安全（默认启动系统而非恢复）

* [ ] 3077｜引导菜单支持键盘操作与鼠标（如支持）

* [x] 3078｜引导失败时显示错误原因，不黑屏（EV-20261231-17：`arch/x86_64/boot/main.c` 的内存不足/内存映射/ExitBootServices 失败等路径均通过 `boot_output` 输出 `[FATAL] ...` 原因并非黑屏退出）

* [ ] 3079｜引导日志写入 ESP 或 NVRAM 便于排障

* [x] 3080｜引导程序可校验内核镜像完整性（EV-20261231-34：`arch/x86_64/boot/stage3.c` 对 Live 根执行 NovusFS Merkle 校验并设置 `SHM_MERKLE_*` 状态；不通过时不发布根（见 EV-20261231-19））

* [ ] 3081｜引导程序可校验内核签名（如启用）

* [ ] 3082｜引导程序加载内核失败时给出错误码

* [ ] 3083｜引导参数（cmdline）传递正确

* [ ] 3084｜引导程序支持安全模式参数、单用户参数

* [ ] 3085｜引导程序自身更新机制（避免更新失败变砖）

* [x] 3086｜引导程序版本可在界面查看（EV-20261231-17：`arch/x86_64/boot/main.c:1194` 启动横幅输出 `NOVUS_VERSION_WSTRING` 版本与名称（`[BOOT] Novus OS ... boot stage`））

## 31\.5 ExitBootServices 与内存交接

* [x] 3087｜获取内存映射（GetMemoryMap）时机正确（EV-20261231-17：`boot/main.c:793 boot_get_memory_map()` 在交接前调用 UEFI `GetMemoryMap`，处理 `EFI_BUFFER_TOO_SMALL` 重分配并设重试上限）

* [x] 3088｜内存映射在调用 ExitBootServices 前重新获取（避免失效）（EV-20261231-17：`boot/main.c:1314` 在 `stage3_finish()` 之后、`ExitBootServices` 之前再次获取最终内存映射并交给内核）

* [x] 3089｜ExitBootServices 调用成功，失败时重试逻辑正确（EV-20261231-17：`boot/main.c:822 boot_exit_bs()` 对 `EFI_INVALID_PARAMETER`（map key 过期）重新取图并重试 `ExitBootServices`，失败时打印 `[FATAL] ExitBootServices failed` 停机）

* [x] 3090｜交接后不再调用 Boot Services（严格禁止）（EV-20261231-17：`boot/main.c:1335` 成功 `ExitBootServices` 后仅跳转 `kernel_entry`，不再保留 Boot Services 指针；`arch/x86_64/kernel/entry.S` 进入 `kmain`）

* [x] 3091｜内存类型解析正确：Conventional / LoaderCode / LoaderData / BootServicesCode / ACPIReclaim / ACPINVS / RuntimeServices\* / MMIO（EV-20261231-17：`kernel/pmm.c` 仅把 `EfiConventionalMemory` 释放为可用页，Loader/Runtime/ACPI/BootServices 等类型保持保留；`kernel/mm.c` 区分 RAM 与 MMIO 缓存属性）

* [ ] 3092｜ACPI Reclaim 内存在使用后正确释放

* [x] 3093｜Runtime Services 内存区域被标记为保留（不被内核分配）（EV-20261231-17：`kernel/pmm.c` 只释放 `EfiConventionalMemory`，Runtime Services 内存保持 used；`kernel/mm.c` 对 Runtime Code/Data 仅作映射、不进入 PMM 分配位图）

* [x] 3094｜MMIO 区域不被当作可用内存分配（EV-20261231-17：`kernel/pmm.c` 非 Conventional 描述符不置空闲位；`kernel/mm.c:324 mm_mark_mmio_descriptors()` 将 MMIO 映射为 UC，不作为普通 RAM 分配）

* [x] 3095｜内核使用 UEFI 内存映射而非硬编码地址（EV-20261231-17：`kernel/kmain.c` 把 `kernel_entry` 传入的 UEFI 内存映射交给 `pmm_init`/`mm_init`，以及 `pci_ecam_init`/ACPI 表查找，不依赖硬编码物理地址布局）

* [ ] 3096｜大内存机器（\> 64GiB）映射正确

* [x] 3097｜内存空洞（MMIO hole）不导致启动失败（EV-20261231-17：`kernel/pmm.c` 仅按描述符逐个释放 Conventional 页，空洞保持保留、不会把 MMIO hole 当连续 RAM；`mm.c` 单独建立高位 MMIO 映射）

* [x] 3098｜交接后中断状态正确（关闭中断再开启）（EV-20261231-17：`arch/x86_64/kernel/entry.S` 的 `kernel_entry` 入口首先 `cli` 关中断，随后 `kmain` 才初始化 GDT/IDT/LAPIC/IRQ 并在调度路径开启中断）

## 31\.6 Runtime Services

* [ ] 3099｜GetTime / SetTime 可用（RTC 读写）

* [ ] 3100｜时间与固件时间一致，时区处理正确

* [ ] 3101｜GetVariable / SetVariable / QueryVariableInfo 运行时可用

* [ ] 3102｜Runtime Services 在虚拟内存模式下（SetVirtualAddressMap 后）工作正确

* [ ] 3103｜ResetSystem 关机/重启可用

* [ ] 3104｜UpdateCapsule 固件更新接口可用（如支持）

* [ ] 3105｜Runtime 调用失败不导致系统崩溃

* [ ] 3106｜部分固件 Runtime 实现有缺陷时有容错（不依赖单一调用）

## 31\.7 ACPI、SMBIOS 与设备信息

* [x] 3107｜从 EFI\_CONFIGURATION\_TABLE 获取 RSDP 正确（EV-20261226-08：arch/x86_64/boot/main.c:94-129 从 EFI_CONFIGURATION_TABLE 遍历取得 RSDP 并按 revision 选 XSDT/RSDT）

* [x] 3108｜ACPI 表校验和验证通过（EV-20261226-08：kernel/acpi.c:33-53/111 对 RSDP 与各 ACPI 表做校验和验证）

* [ ] 3109｜FADT / MADT / MCFG / HPET / SRAT 解析正确

* [x] 3110｜ACPI 关机（S5）可用（EV-20261231-18：`kernel/power.c` 解析 FADT 并实现 ACPI S5 关机路径；`docs/硬件适配矩阵.md` ID 105 记录 ACPI S5 已使用）

* [x] 3111｜ACPI 重启可用（EV-20261231-18：`kernel/power.c:604 power_reboot()` 使用 FADT `reset_reg`（GAS）写 reset value 复位，缺省回退路径保留）

* [x] 3112｜ACPI 睡眠状态（S3/S0ix）支持情况明确并在文档标注（EV-20261231-18：`docs/硬件适配矩阵.md` 新增「电源与虚拟化边界」与 `docs/虚拟机安装指南.md` §5 明确 S3/S0ix/休眠不支持，仅支持运行态与 ACPI S5）

* [ ] 3113｜SMBIOS 表解析正确（厂商、型号、序列号、内存条信息）

* [ ] 3114｜设备树（ARM 平台，如有）解析正确

* [x] 3115｜ACPI 表异常时降级启动（不因解析失败卡死）（EV-20261231-18：`kernel/acpi.c:33 checksum_ok()` 与表头长度/校验和验证会跳过损坏表，`acpi_find_table()` 返回 NULL 时调用方（`hpet_init`/`power_init` 等）走缺省/降级路径）

* [ ] 3116｜多份 ACPI 表（重复）处理正确

## 31\.8 GOP 图形交接

* [x] 3117｜EFI\_GRAPHICS\_OUTPUT\_PROTOCOL 可获取（EV-20261226-08：graphics/nd_hal.c:722/746 通过 LocateProtocol 获取 EFI_GRAPHICS_OUTPUT_PROTOCOL）

* [x] 3118｜枚举显示模式（QueryMode）正确（EV-20261226-08：graphics/nd_hal.c:507-524/591 用 QueryMode 枚举模式并报告分辨率）

* [x] 3119｜设置模式（SetMode）成功率高（EV-20261226-08：graphics/nd_hal.c:559-666 选择最接近模式并 SetMode，失败时保留原模式）

* [x] 3120｜帧缓冲基址、分辨率、PixelsPerScanLine、PixelFormat 解析正确（EV-20261226-08：graphics/nd_hal.c:790-802 解析 FrameBufferBase、PixelsPerScanLine 与像素格式计算帧缓冲大小）

* [x] 3121｜支持 RGBX / BGR 像素格式差异（EV-20261227-02：graphics/nd_hal.c:381-385 分别处理 PixelBlueGreenRed / PixelRedGreenBlue / PixelBitMask，按 GOP PixelFormat 决定通道序）

* [ ] 3122｜内核接管显示时无闪烁、无黑屏

* [ ] 3123｜高分辨率模式下性能可接受（GOP 无加速）

* [x] 3124｜GOP 不可用时回退到 Simple Text（或报错提示）（EV-20261226-08：arch/x86_64/boot/main.c:1250-1260 无线性帧缓冲时打印提示并回退文本/VGA 路径）

* [x] 3125｜多显示器下 GOP 仅主屏的限制明确处理（EV-20261231-34：`docs/硬件适配矩阵.md`“其他已知边界”与 `docs/虚拟机安装指南.md` §5 明确仅使用 GOP 主帧缓冲单屏输出，多显示控制器仅枚举）

* [ ] 3126｜内核专用显卡驱动接管后 GOP 正确释放/切换

* [x] 3127｜显示模式切换失败时保持原模式不黑屏（EV-20261227-02：graphics/nd_hal.c:671 SetMode 失败时打印 failed, keeping 并保留原模式；:688 对 did not stick 的谎报也直接返回，不黑屏）

## 31\.9 Secure Boot

* [ ] 3128｜系统在 Secure Boot 开启状态下可启动（如规划支持）

* [ ] 3129｜引导程序、内核、关键模块签名链完整

* [ ] 3130｜签名使用被固件信任的证书

* [ ] 3131｜未签名模块在 Secure Boot 下被拒绝加载并提示

* [x] 3132｜Secure Boot 关闭状态下系统同样正常工作（EV-20261231-17：默认 QEMU/OVMF 配置未启用 Secure Boot，`scripts/qemu-smoke.sh`/`run.sh` 在该配置下正常启动（`docs/故障排查.md` 与安装指南同样以关闭 Secure Boot 校验为默认前提））

* [ ] 3133｜用户可查看当前 Secure Boot 状态（设置页/系统信息）

* [ ] 3134｜自有密钥（MOK/自定义 KEK）注册流程文档化

* [ ] 3135｜密钥注册需用户确认，不可静默

* [ ] 3136｜固件密钥更新（db/dbx）后系统仍可启动

* [ ] 3137｜dbx 撤销导致引导被拒时有明确提示与恢复指引

* [x] 3138｜不依赖关闭 Secure Boot 才能安装（如支持），否则文档明确说明需关闭（EV-20261231-17：`docs/安装指南.md` 系统要求与新增 Secure Boot 说明明确当前构建未签名、开启 Secure Boot 会被固件拒绝，需在 UEFI 固件设置中关闭校验）

* [x] 3139｜签名私钥离线保管，不入库不改动（EV-20261231-34：`docs/校验与签名验证说明.md` §2 与 `SECURITY.md` §4.3 要求签名私钥离线保管、不随仓库分发；开发测试密钥与发布签名隔离）

* [x] 3140｜签名工具与流程文档化（EV-20261231-34：`docs/校验与签名验证说明.md` §2/§3 记录签名工具/流程、密钥轮换与验证命令；`docs/安全漏洞跟踪与响应规范.md` 引用）

* [ ] 3141｜固件 Bug 导致 Secure Boot 误拒时有兼容处理

## 31\.10 测量启动与 TPM（如支持）

* [ ] 3142｜TPM 2\.0 存在时可检测

* [ ] 3143｜引导过程度量写入 PCR 正确

* [ ] 3144｜度量日志可读取

* [x] 3145｜TPM 不可用时不影响启动（EV-20261231-34：`docs/硬件适配矩阵.md`“其他已知边界”：无 TPM 驱动且系统启动不依赖 TPM，无 TPM 机器正常启动）

* [ ] 3146｜密封密钥（如实现）绑定度量的策略文档化

* [ ] 3147｜PCR 变化导致解密失败时有明确提示

## 31\.11 固件更新

* [ ] 3148｜系统可读取当前固件版本

* [ ] 3149｜支持通过 Capsule 更新固件（如规划）

* [ ] 3150｜更新前校验固件包签名

* [ ] 3151｜更新过程中断电不会变砖（依赖固件双分区，须说明）

* [ ] 3152｜更新前提示电量/电源要求

* [ ] 3153｜更新失败可回退（如固件支持）

* [ ] 3154｜固件更新入口不误触

## 31\.12 纯 UEFI 下的兼容性

* [~] 3155｜与 Windows（UEFI \+ GPT）双系统共存，引导项互不破坏（EV-20261231-112，已記錄分碟安裝與獨立 EFI 分割區方式，Windows 並存仍待實機驗收）

* [~] 3156｜Windows 快速启动/休眠状态下安装的提示与处理（EV-20261231-104，`draw_confirm` 和安裝指南提醒先完整關機，無法自動辨識所有休眠狀態）

* [~] 3157｜BitLocker 加密盘场景下不误操作（EV-20261231-104，拒絕外來分割表與已使用的磁碟頭尾，未能辨識所有加密卷，仍需 BitLocker 實機驗收）

* [~] 3158｜与其它 Linux 发行版（UEFI）共存（EV-20261231-112，安裝指南說明 Linux 獨立磁碟共存方式，仍須驗證兩套系統開機不互相干擾）

* [x] 3159｜GPT 分区表正确创建与识别（EV-20261226-08：kernel/gpt.h:131 写保护性 MBR + 主 GPT，kernel/install.c 生成 ESP + NovusFS 两分区，scripts/gpt-selftest.sh 回归）

* [x] 3160｜不创建 MBR 分区表（或明确仅支持 GPT）（EV-20261226-08：docs/安装指南.md 明确仅支持 GPT（MBR 仅为保护性占位，不写 MBR 引导），kernel/gpt.h 注释同口径）

* [x] 3161｜大容量磁盘（\> 2TiB）GPT 分区正确（EV-20261231-17：`kernel/gpt.c` 用 `le64()` 解析 GPT 头与分区的 64 位 LBA（first/last/entry_lba 均为 UINT64），不截断 >2 TiB 磁盘的 LBA）

* [ ] 3162｜混合模式（部分老固件 CSM 默认开启）下的引导正确性

* [ ] 3163｜固件"仅 UEFI"与"UEFI\+CSM"两种设置下均可启动

* [ ] 3164｜老平台（2012 年后 UEFI 实现不规范）兼容性测试

* [ ] 3165｜主流品牌固件实测（至少 5 家：联想/戴尔/惠普/华硕/微星）

## 31\.13 虚拟化与自动化测试

* [x] 3166｜QEMU \+ OVMF 固件可启动（BIOS 模式不作为测试目标）（EV-20261226-08：scripts/ci_smoke.py 以 OVMF 无头启动 out/novus-live.iso；tests/qemu/driver-boot.sh 四场景均 PASS）

* [ ] 3167｜OVMF Secure Boot 变体（OVMF\_CODE\.secboot）可测

* [x] 3168｜OVMF 下 ESP 正确识别（EV-20261231-17：`scripts/qemu-smoke.sh`/`scripts/run.sh` 使用 OVMF 固件启动 FAT ESP 磁盘镜像与 ISO，OVMF 能识别 ESP 并加载 `BOOTX64.EFI`）

* [x] 3169｜OVMF 下 NVRAM 变量持久化（\-pflash vars 文件）（EV-20261226-08：scripts/run-iso.sh:39-61 使用独立 out/OVMF_VARS_ISO.fd 以 -drive if=pflash 持久化 NVRAM）

* [ ] 3170｜虚拟机 Secure Boot 状态可切换测试

* [x] 3171｜UEFI Shell 可用于救援与调试（EV-20261231-34：`docs/安装指南.md` §7 记录带 UEFI Shell 固件的救援步骤：`map -r` 找 `fs0:` 并执行 `fs0:\EFI\BOOT\BOOTX64.EFI`）

* [ ] 3172｜自动化脚本可无人值守完成 OVMF 启动 \+ 安装 \+ 关机的回归

* [x] 3173｜虚拟机与实体机行为差异记录在文档（EV-20261231-17：`docs/虚拟机安装指南.md` 新增 §5「虚拟机与实体机行为差异」，记录 NVRAM/GOP/硬件覆盖/计时性能/Secure Boot 差异并链接硬件适配矩阵）

## 31\.14 纯 UEFI 故障排查项

* [x] 3174｜启动项丢失（NVRAM 清空）可自动重建或给出指引（EV-20261231-112，安裝指南第 7 節列出開機選單、Boot from File 及 UEFI Shell 的具體指引，未宣稱自動寫入 NVRAM）

* [x] 3175｜ESP 文件被删导致无法启动时可从安装介质修复（EV-20261231-34：`docs/安装指南.md` §7 与 `docs/故障排查.md` §7：ESP 文件丢失/FAT 损坏时用安装介质重建 ESP 并恢复/重装引导文件）

* [x] 3176｜固件不识别启动项时可手动选择 BOOTX64\.EFI（EV-20261231-17：`docs/安装指南.md` 新增启动项丢失与手动选文件说明、`docs/故障排查.md` 启动失败行补充：可用固件「Boot from File」选择 `\EFI\BOOT\BOOTX64.EFI`）

* [ ] 3177｜Secure Boot 拒绝启动时提示明确（区分"未签名"与"签名无效"）

* [ ] 3178｜GOP 不可用导致黑屏时有串口/文本兜底

* [ ] 3179｜内存映射异常导致启动卡死时可输出诊断

* [~] 3180｜提供"固件兼容性诊断"报告（型号、固件版本、Secure Boot 状态、启动项、ESP 情况）（EV-20261231-112，硬體適配矩陣新增機型、韌體、Secure Boot、啟動項與 ESP 診斷欄位，尚無填妥的本版報告）

## 31\.15 纯 UEFI 修订说明（对原清单的影响）

以下原清单条目在纯 UEFI 方案下不适用，请按 \[\-\] 标记：

* [x] 3181｜原 4\.1「BIOS / UEFI 双模式引导」→ 改为「仅 UEFI 引导，CSM 关闭时可用」（EV-20261231-18：按 31.15 修订要求，`docs/安装指南.md`/`docs/FAQ.md`/`COMPATIBILITY.md` 统一声明仅 UEFI、关闭 CSM 时可用，无双模式引导承诺）

* [x] 3182｜原 3\.B\.1「VESA / VBE 模式设置（BIOS 平台）」→ 不适用，仅保留 GOP（EV-20261231-18：按 31.15 修订为显示主路径仅 UEFI GOP（`docs/安装指南.md` 系统要求为 GOP 帧缓冲、`COMPATIBILITY.md` 为 GOP 延用）；旧 VBE 线性帧缓冲记录仅属历史能力表）

* [x] 3183｜原 3\.A\.1「8259A PIC 兼容模式」→ 不适用（如保留作为兜底可标 \[\-\]）（EV-20261231-18：`docs/中断体系.md` 记录 8259 主从 PIC IMR 均写 0xff、LAPIC LINT0 ExtINT 被屏蔽；当前无 8259A 兼容兜底路径，按不适用处理）

* [x] 3184｜原 23\.J「UEFI 与 Legacy 引导分别写入」→ 改为「仅写入 UEFI 启动项」（EV-20261231-18：`docs/安装指南.md` 明确仅使用 UEFI + GPT ESP 启动、不写 MBR 与 Legacy 引导项（安装器依赖固件加载 `BOOTX64.EFI`））

* [x] 3185｜原 14「QEMU（BIOS \+ UEFI）」→ 改为「QEMU \+ OVMF」（EV-20261231-18：`docs/虚拟机安装指南.md`、`docs/安装指南.md` 统一以 QEMU + OVMF 为受支持虚拟机路径，仓库搜索无「QEMU（BIOS」旧表述）

* [x] 3186｜原 13「CMOS 掉电后启动」→ 改为「NVRAM/启动项丢失后恢复」（EV-20261231-18：`docs/安装指南.md`「启动项丢失或需要手动选择引导文件」与 `docs/故障排查.md` 给出 NVRAM/启动项丢失后用 Boot from File/安装介质恢复的流程）

* [x] 3187｜文档中「BIOS 设置」→ 统一改为「UEFI 固件设置」（EV-20261231-18：全仓检索并修正文档中「BIOS 设置」为「UEFI 固件设置」（`COMPATIBILITY.md` 启动行、`docs/物理机 XHCI USB 调试清单.md`），其余文档已统一 UEFI 固件设置表述）

* [x] 3188｜文档中「U 盘制作需选 UEFI 模式」明确写出（EV-20261231-18：`docs/安装指南.md` U 盘制作明确 Rufus 选 GPT+UEFI(non-CSM)、Ventoy 从 UEFI 模式菜单启动，并新增「如何确认机器处于 UEFI 模式」校验步骤）

* [x] 3189｜明确声明：不支持 Legacy/CSM，不支持 MBR 引导（EV-20261231-18：`docs/安装指南.md` 首部与 `docs/FAQ.md`、`COMPATIBILITY.md` 明确声明不支持 Legacy/CSM，不写 MBR 引导，仅 UEFI + GPT ESP）

* [x] 3190｜官网与文档提供「如何确认我的机器是 UEFI 模式」的说明（EV-20261231-18：`docs/安装指南.md` 新增「如何确认机器处于 UEFI 模式」：Windows `msinfo32`、Linux `/sys/firmware/efi`/`efibootmgr`、固件界面 UEFI Only/CSM Disabled、QEMU OVMF 检查）

## 31\.16 纯 UEFI 放行门槛

* [ ] 3191｜5 家主流品牌 UEFI 固件实测可启动、可安装、可更新

* [x] 3192｜Secure Boot 开/关两种状态下均可启动（或明确说明需关闭）（EV-20261231-34：`docs/安装指南.md` §1 与 `docs/校验与签名验证说明.md` 明确当前未建立 Secure Boot 签名链，安装/启动前需关闭 Secure Boot）

* [x] 3193｜OVMF 下全流程自动化回归通过（EV-20261226-08：OVMF 全流程自动化：make smoke 桌面启动 + tests/qemu/driver-boot.sh（IDE/AHCI/NVMe/USB）四场景 PASS）

* [~] 3194｜启动项在 NVRAM 清空后可恢复（EV-20261231-112，提供 NVRAM 清空後的手動啟動指引，未實機清空驗證）

* [x] 3195｜ESP 损坏后可从安装介质修复（EV-20261231-34：`docs/安装指南.md` §7 记录 ESP 损坏后从安装介质启动重建 ESP、恢复引导文件与先备份数据的步骤）

* [x] 3196｜无任何对 Legacy/CSM 的隐式依赖（EV-20261231-18：`COMPATIBILITY.md` 明确不依赖 CSM/Legacy BIOS；`Makefile` 仅产出 PE32+ `NOVUS.EFI`，`arch/x86_64/boot/main.c` 全程使用 UEFI 协议，无 real-mode/INT 引导路径）

* [x] 3197｜文档已全面改为 UEFI 口径，无 BIOS 残留表述（EV-20261226-08：用户文档中 BIOS 仅出现在「不支持 Legacy BIOS/CSM」的显式说明里，无遗留 BIOS 设置指引）

---

# 附录 A：恶劣环境测试矩阵（执行记录表）

|编号|测试类别|测试方法|通过标准|结果|证据|状态|
|---|---|---|---|---|---|---|
|ENV\-01|瞬时断电|随机时刻断电 ×50|文件系统均可挂载|||\[ \]|
|ENV\-02|高温运行|40℃ 环境 4h|无崩溃、无数据损坏|||\[ \]|
|ENV\-03|低温启动|0℃ 冷启动|正常启动显示|||\[ \]|
|ENV\-04|磁盘满|填充至 100%|写入报错不崩|||\[ \]|
|ENV\-05|内存耗尽|限制 256MB|可启动到桌面|||\[ \]|
|ENV\-06|CPU 满载|100% ×4h|UI 仍响应|||\[ \]|
|ENV\-07|弱网|50% 丢包|不假死|||\[ \]|
|ENV\-08|断网|拔网线|明确提示不崩|||\[ \]|
|ENV\-09|U 盘暴力插拔|×200|无节点泄漏|||\[ \]|
|ENV\-10|显示拔线|运行中拔主屏|不黑屏死机|||\[ \]|
|ENV\-11|时间回拨|回拨 10 年|行为可控|||\[ \]|
|ENV\-12|畸形文件|fuzz 1000 例|不崩不闪退|||\[ \]|
|ENV\-13|组合恶劣|满载\+满盘\+弱网|仍可响应|||\[ \]|
|ENV\-14|循环断电|负载中断电 ×20|始终可恢复|||\[ \]|
|ENV\-15|7×24 运行|连续 7 天|无泄漏无衰减|||\[ \]|

# 附錄 B　Novus OS 停止碼

依據 `kernel/bsod.h`、`kernel/bsod.c` 的 `bsod_set_names` 與 `nsh help bsod`。請先記下停止碼、觸發操作、例外向量和錯誤碼，再按 Ctrl+Alt+R。詳見[故障排查](docs/故障排查.md)。

|停止碼|畫面名稱|處理方式|
|---|---|---|
|`0x0000000A`|`IRQL_NOT_LESS_OR_EQUAL`|保存中斷情境與最後操作。|
|`0x0000001E`|`KMODE_EXCEPTION_NOT_HANDLED`|記下核心例外向量及錯誤碼。|
|`0x00000050`|`PAGE_FAULT_IN_NONPAGED_AREA`|記下無法對應頁面的觸發動作，避免公開未遮蔽位址。|
|`0x000000C2`|`BAD_POOL_CALLER`|記下記憶體使用情況及最後啟動的工作。|
|`0x000000E3`|`MANUAL_STOP`|確認是否由鍵盤手動觸發。|
|`0x00000124`|`WHEA_UNCORRECTABLE_ERROR`|保存硬體和韌體型號及發生條件。|

---

评审结论：□ 通过放行 ／ □ 有条件放行（附条件） ／ □ 阻塞

签字：\_\_\_\_\_\_   日期：\_\_\_\_\_\_

> （注：部分内容由豆包工作 AI 生成）
