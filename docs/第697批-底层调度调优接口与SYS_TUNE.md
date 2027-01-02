# 第 697 批：底层调度调优接口（tune.h / SYS_TUNE / sysinfo TUNE）

- 基线：`upstream/main=82ce935ab2709c5e97bdc1ccd1e72f6ff93ea43a`
- 分支：`feat/perf-tuning-api`
- 目标：给应用和系统工具提供受控的底层性能设置接口：进程可调整自身调度优先级与时间片，全局可切换平衡/低延迟/吞吐三种调度模式，并通过 NUC 系统调用与 sysinfo 服务双向暴露。

## 本轮落地

### 1. 调度器调优能力（`kernel/tune.h`、`kernel/sched.h`、`kernel/sched.c`）

- 新增 `kernel/tune.h` 定义稳定 ABI 常量：调优 ID（优先级/时间片/模式/复位）、优先级类别（IDLE/LOW/NORMAL/HIGH = 0..3）、时间片上限 32 tick、调度模式（BALANCED/LATENCY/THROUGHPUT = 0..2）与能力位图 `TUNE_SUPPORTED_MASK=0x1E`。
- `task_t` 新增 `sched_prio`、`slice_req`、`dispatches`，保留原有 `ticks`；新建任务默认 NORMAL、自动时间片，fork/线程继承父任务调优参数。
- `task_slice()` 支持三层预算：显式 `slice_req`（1..32）优先；否则按类别权重 IDLE 1/4、LOW 1/2、NORMAL 1、HIGH 2 倍乘全局基础片；前台任务再翻倍，上限 64 tick。默认 NORMAL+BALANCED 仍为历史 4 tick（前台 8 tick），未调优启动时序不变。
- `task_pick_next()` 在 woken 优先与最久等待两轮扫描中先比较优先级类别，同类保持原顺序，不破坏既有轮转与防饥饿逻辑。
- 三种全局模式对应基础片：低延迟 2 tick、平衡 4 tick、吞吐 8 tick；切换时重算全部存活任务的当前预算。
- 新增 `sched_tune_apply()` / `sched_tune_info()` / `sched_perf_mode()` / `sched_base_slice()` / `sched_perf_set_mode()`，返回值遵循负 errno（-1 无此任务、-2 参数非法）。
- `sched_switch_frame()` 每次真正分发 CPU 时递增 `dispatches`，供调优反馈。

### 2. sysinfo 服务接口（`kernel/sysinfo.h`、`kernel/sysinfo.c`）

- 新增 `SYSINFO_REQ_TUNE=0x0329` 与 `SYSINFO_RSP_TUNE=0x032A`（0x0325/0x0326 已由任务管理器监控 `MONITOR` 占用）。
- 请求 `sysinfo_tune_t`（16 字节，`pid/id/set/value`）：`set=0` 查询、`set=1` 应用；任务 ID 的 `pid=0` 表示调用者自身，`TUNE_ID_MODE` 忽略 pid 修改/查询全局模式。
- 回复 `sysinfo_tune_rsp_t`（40 字节）：目标 pid、能力位图、全局模式、任务类别、配置/生效时间片、分发次数、累计 tick、全局基础片。应用后同一往返返回最新快照，客户端无需二次查询。
- 管理端可对任意存活 pid 调优，普通应用也可经此接口查询全局模式；非法 id/越界值/不存在任务统一返回错误回复。

### 3. NUC 系统调用（`kernel/svc.h`、`kernel/svc.c`、`kernel/trap.c`、`apps/src/sys.rs`）

- 新增 `SYS_TUNE=89`，服务操作表升至 `SVC_OP_MAX=89`（84 已由 `SYS_NVGPU` 占用），登记 `[SYS_TUNE] = {89, "tune", 0, 0, SVC_A_OPAQUE, 0}`（经服务端口，不走 trap 传输列表）。
- 系统调用参数：`rdi=id, rsi=set, rdx=value`，只能作用于当前进程自身；`TUNE_ID_MODE` 只允许查询，修改返回 `SVC_EPERM`，全局模式修改仅经 sysinfo。
- 返回 0 成功、`SVC_EINVAL` 参数非法、`SVC_ENOENT` 目标不存在；查询 PRIO/SLICE 返回当前值。
- Rust `sys.rs` 增加 `TUNE_*` 常量与 `tune(id,set,value)` 封装；`sinfo.rs` 增加 `TuneRsp`（编译期断言 40 字节）、`tune()` / `tune_set()` 客户端。
- `scripts/check_svc_abi.py` 的 `op_max` 断言随 ABI 更新为 89。

### 4. 宿主测试与修复（`scripts/sched-selftest.c`）

- 补充 `power_button_poll()` 桩，修复既有的 `sched-selftest.sh` 在宿主链接阶段因上游新增调用而失败的问题（此前该测试无法在 Windows/MinGW 宿主运行）。
- 扩展调度自测：验证 HIGH=8、IDLE=1、LOW=2 权重、显式 slice=7 覆盖、全局基础片=2 时 NORMAL 生效=2。
- 扩展宿主回归：验证 `sched_tune_apply` 设置/越界拒绝/无任务拒绝、`sched_tune_info` 快照全部字段、LATENCY/THROUGHPUT/BALANCED 模式切换、RESET 复位以及非法模式拒绝。

## 验证

- 本机 Windows/MinGW：`make all -j4` exit=0（EFI 链接成功）。
- `bash scripts/sched-selftest.sh` exit=0（foreground 80:40、tuning 与线程描述符宿主断言全过）。
- `bash scripts/svc-abi-selftest.sh` exit=0（2067 checks / 0 failures，100 万 fuzz 用例）。
- `python3 scripts/check_svc_abi.py` 17/17 PASS（`SVC_OP_MAX=89`，0..89 注册表稠密、0 洞、transport 与 Rust 列表一致）。
- `bash scripts/display-selftest.sh` exit=0（`[ND] selftest PASS`）；`bash scripts/blkdev-selftest.sh` exit=0（20 checks passed）。
- `python3 scripts/check_components.py` 21/23，2 项为既有 OOBE/installer terms 失败，与本次改动无关。
- 本次未改图形界面，未做 QEMU 截图；GPG 签名提交、推送 fork 并向上游开 PR。
- 按审查意见同步上游 `main`（`b98753d0a8`）解决 `docs/系统能力完成度总表.md` 冲突并统一编号后复验：`make all -j4` exit=0；`python3 scripts/check_svc_abi.py` 17/17（`SVC_OP_MAX=89`，90 行注册表 0 洞）；`bash scripts/sched-selftest.sh` PASS；`bash scripts/svc-abi-selftest.sh` 2067 checks / 0 failures。

## 边界（如实）

- sysinfo TUNE 与 SYS_TUNE 的运行时行为目前由内核调度器宿主回归覆盖，未在 QEMU 中单独跑用户态客户端调用；IPC 协议布局由 C/Rust 两侧结构体对齐与 40 字节静态断言保证。
- 全局调度模式与任务调优参数仅内存态，重启后恢复默认，未持久化到磁盘。
- sysinfo TUNE 未新增细粒度 capability 校验，与现有 sysinfo 管理类请求保持同一访问模型。
