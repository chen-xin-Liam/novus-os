# 第 696 批：通用网络协议传输层（SYS_NETPROTO）与 netreq 多协议工具

## 背景

此前内核虽然已有 IPv4/ARP/ICMP/UDP/TCP/DNS/DHCP/NTP/HTTP/HTTP3 等专用实现，但用户态没有一个通用的「按需向任意主机/端口发送任意请求并取回响应」的入口：新增一种文本/二进制协议就要再写一套内核专用客户端。本批补齐这一层，使 shell 及任意 NUC 程序可以复用同一套 TCP/UDP 传输能力，并用预设覆盖常见应用层协议。

## 实现内容

- **内核网络协议模块** `drivers/net/net_proto.c`
  - `net_proto_tcp()`：通过 `net_tcp_open()` 建立连接，发送请求，循环收取 `net_tcp_rx_data()`，在收到 FIN/对端关闭或空闲 300ms 后结束；响应上限 `NETPROTO_RX_MAX=8192` 字节。
  - `net_proto_udp()`：使用本地端口 `NETPROTO_UDP_LOCAL_PORT=40001` 发送 UDP 请求并等待单次应答；`net_udp_input()` 增加该端口分发到 `net_proto_udp_input()`，不干扰 DHCP/DNS/NTP/HTTP3 既有端口。
  - `apps/src/sys.rs` 增加 `#[repr(C, packed)] NetprotoReq` 与 `netproto()` 封装，与内核 ABI 对齐。
- **系统调用**：`SYS_NETPROTO=85` 接入 `kernel/svc.h`（`SVC_OP_MAX` 84→85）、`kernel/svc.c`（注册 `netproto`，`SVC_A_OPAQUE`，`UID_CAP_NET` 权限，并纳入 `svc_sandbox_denies` 的 `DENY_NET` 强制沙盒拦截）、`kernel/trap.c`（实现 `sys_netproto_call`：请求复制、mode/port/tx_len/host 校验、CAP_NET 检查、DNS 解析、默认 5000ms 超时限制在 100..30000ms、内核结果回拷用户缓冲）。
- **shell 命令 `netreq`**（`apps/src/shell/applets.rs`、`cmds.rs`、`help.rs`）：支持 `tcp`/`udp` 原始交互，以及 `http`、`whois`、`ftp`、`smtp`、`pop3`、`imap`、`mqtt`、`tftp` 协议预设；失败输出 `netreq: failed rc=N`。
- **ABI 检查**：`scripts/check_svc_abi.py` 断言 `SVC_OP_MAX == 85`。
- **宿主机自测**：新增 `scripts/net-proto-selftest.c/.sh`（3 项检查）并登记 `scripts/ci_host.py`，覆盖 TCP 握手/发送/接收/关闭、UDP 请求-应答以及非法参数防护。

## 验证结果

- Windows MSYS2 `make all -j4`：exit=0，产物 `out/NOVUS.EFI` 等构建成功。
- `python3 scripts/check_svc_abi.py`：17/17 PASS。
- `HOSTCC=gcc bash scripts/net-proto-selftest.sh`：`net-proto-selftest: 3 checks passed`。
- 本批为内核/shell 命令行改动，不涉及 UI，未做 QEMU 截图；未在真实公网服务器上逐一联调各协议预设，仅完成宿主机自测与构建验证。

## 边界与后续

- TCP 会话为单连接流程，接收上限 8KB；UDP 等待单次应答；不实现流式传输/多路复用。
- 各协议预设（HTTP/FTP/SMTP/POP3/IMAP/MQTT/TFTP/WHOIS）为最小明文交互，不支持 TLS 或认证扩展、二进制内容解码等；TLS 场景可继续使用已有 HTTPS/HTTP3 路径。
- 仍需在真实 QEMU 镜像和公网服务器上做各预设的端到端验证。

## 变更文件

- `drivers/net/net_proto.c`（新增）、`drivers/net/net.h`、`drivers/net/net.c`、`Makefile`
- `kernel/svc.h`、`kernel/svc.c`、`kernel/trap.c`、`scripts/check_svc_abi.py`
- `apps/src/sys.rs`、`apps/src/shell/applets.rs`、`apps/src/shell/cmds.rs`、`apps/src/shell/help.rs`
- `scripts/net-proto-selftest.c`（新增）、`scripts/net-proto-selftest.sh`（新增）、`scripts/ci_host.py`
- `docs/第696批-通用网络协议传输层SYS_NETPROTO与netreq多协议工具.md`、`docs/系统能力完成度总表.md`、`ROADMAP.md`
