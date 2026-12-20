# 第 424 批：SNTP 只认地址不认端口；没有 RTC 的机器永远对不上时间

## 现象

两条，都不在网线正常、RTC 正常的机器上出现，所以一直没被看见：

1. **任何来自对时服务器 IP 的 UDP 包都能改系统时钟。** 客户端只比对发送方地址
   （`src != g_server`）与回显的 transmit 时间戳，没有比对源端口。同一条链路上
   的任何人（同一 NAT 后面的其它主机、被接管的中间设备、服务器上跑着的别的
   服务）只要把包发到本机的 12345 端口，就能让系统时间按它说的走。
   `net_dns_input()` 早就补上了这个检查（"`sport` matters ... Only the sender's
   address used to be checked"），NTP 这条路径漏了同一件事。

2. **RTC 缺失/读不出来/被内核拒收的机器永远学不到时间。**
   `ntp_send_now()` 开头是 `if (local == 0u || g_server == 0u) return -1;`，
   而 `local` 来自 `clock_realtime_ns()`，后者在 `g_base_valid == 0` 时返回 0。
   `g_base_valid` 只在 `clock_refresh_realtime()` 成功读到 CMOS 时置位。于是
   恰好是最需要网络时间的机器——没有 RTC、CMOS 电池没电、RTC 读出超范围——连
   请求都不发：tick 里失败三次后回到 `ST_LINK`，30 秒后重试，永远循环，系统
   停在 1970。日志里只会看到 `[NTP] send failed, retrying later`。

## 根因

第 1 条是漏了一个参数：`net_ntp_input(p, len, src)` 根本没有源端口可用，
`net.c` 的分派处也没把 `get16(p)` 传下去（DNS 传了）。

第 2 条是把"本地有时钟"当成了"能对时"的前提。RFC 4330 允许客户端的 transmit
timestamp 为 0，服务器照样回 t2/t3；问题只在于没有 t1 就没有"偏移"可算——但
仍然可以用 **服务器的 transmit 时间 + 单程延迟（RTT/2）** 把本地时钟建立起来。
这是任何第一次对时都必须接受的误差（路径不对称），而它比"永远停在 1970"好得多。

## 修法

`kernel/net.h` / `kernel/net.c`：

- `net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport)`，
  分派处传 `get16(p)`，与 DNS 一致。

`kernel/net_ntp.c`：

- 输入函数开头 `sport != NTP_PORT` 直接返回。
- 新增 `g_unsynced`：请求发出时 `clock_realtime_ns()` 为 0 就置位。
- `ntp_send_now()` 不再因为 `local == 0` 提前返回：transmit timestamp 写 0
  （`g_tx = 0`），其余不变。回显校验因此变成"originate 必须是 0"，仍然能挡住
  别的流量。
- 收到应答后，`g_unsynced` 分支走另一条路：
  - `processing = t3 - t2`，要求 `0 <= processing <= elapsed`（与服务端自洽）；
  - `rtt = elapsed - processing`；
  - `t3` 转 Unix 纳秒（`ntp_to_unix_ns()`：32.32 定点，秒字段按 1900 起算的
    32 位纪元；差值落在 1970 之前的自动加一个 2^32 秒的纪元；仍落在
    `CLOCK_EPOCH_MIN_SEC .. CLOCK_EPOCH_MAX_SEC` 之外就拒收）；
  - `corrected = t3_unix + rtt/2`，`clock_set_realtime_ns()`，然后
    `clock_ntp_discipline(0, rtt)`（这一拍测不出漂移，偏移按 0 记，基线照常
    建立，下一次同步就有 `g_last_sync_mono` 可用了）；
  - 状态进 `ST_DONE`，一小时后再同步。
- 有 RTC 的路径一行没改，仍然走 `(receive + transmit - elapsed) / 2` 的偏移
  公式。

## 证据

新增 `scripts/net-ntp-selftest.sh` / `.c`（include 真的 `kernel/net_ntp.c`，
桩掉时钟与 UDP 发送，因此能看到真正要发出去的包和交给
`clock_set_realtime_ns()` 的值），登记进 `scripts/ci_host.py` 的全套用例
（161 → **162** 条）。24 条断言：

- 墙钟为 0 时**仍然发请求**，包长 48、`p[0] == 0x23`（VN4/mode3/LI0）、
  transmit timestamp 为 0；
- 同一份应答从 **999 端口**送来：时钟不动、状态仍是等待；
- 同一份应答从 **123 端口**送来：时钟被设成 `t3 + rtt/2`（40 ms 往返、服务端
  处理 10 ms，误差 ≤ 8 ns），`clock_ntp_discipline` 拿到的 RTT 是 30 ms；
- 拒绝：错误的服务器地址、LI=3、stratum 0、mode 3、处理时间超过往返时间；
- 有 RTC 的老路径：请求里带着本地时间，服务端快 500 ms 时最终步进量
  `500 ms + 40 ms`（`t4 = t1 + 40 ms`），discipline 看到的偏移 500 ms、RTT
  30 ms；originate 不匹配的过期应答被丢弃。

正向：`net-ntp: 24 checks, 0 failures`。

签名多了一个参数，四处旧用例跟着改：`scripts/arp-selftest.c`、
`scripts/udp-selftest.c`、`scripts/net-frag-selftest.c` 里 `net_ntp_input()` 的桩
补上 `UINT16 sport`，`scripts/time-selftest.c` 的 5 处调用补上 `123u`（它 include
的是真的 `kernel/net_ntp.c`，所以同时验证了有 RTC 那条老路径没有被改坏：
`[TIME-TEST] PASS`）。第一次全套跑的时候这四个用例就是因为这个编译失败报出来
的（`conflicting types for 'net_ntp_input'`），改完逐条重跑：
`time PASS / arp 50 checks 0 failures / udp 23 checks 0 failures /
net-frag 27 checks 0 failures / net-ntp 24 checks 0 failures`，然后整套重跑。

反向验证两条（都改完再恢复，恢复后重跑仍是 0 failures）：

1. 去掉 `sport != NTP_PORT` → **24 checks, 2 failures**：
   `a reply from the wrong source port is ignored`、
   `the client keeps waiting after a wrong port`（时钟被 999 端口的包改掉了）。
2. 把 `ntp_send_now()` 改回 `if (local == 0u) return -1;` →
   **24 checks, 10 failures**，从"墙钟为 0 时仍然发请求"开始整条链路全灭。

构建 `build_sync.cmd` 末行 `exit=0`；镜像 72,972,288 B，md5
`74CC5AD9D9455D66726C7F9C5D099645`（与第 423 批 `0D5CFC50…` 不同）。QEMU
（vm 侧 `/tmp/nov/n424.iso` md5 `74cc5ad9d9455d66726c7f9c5d099645`，与 Windows
侧一致）q35+OVMF 光盘启动到桌面，串口 `[BOOT] mounts applied`、
`fileman/taskman/settings up`、`[USER] Hello, Novus!`、`nxprobe: NX enforced`、
`[DWM] double buffered`，截图「运行时间 0 分 4 秒」「7 个任务 · 3 个窗口」
「41 / 2999 MB」、任务栏 20:42 / 2026/12/20；串口里 `warn|error|fail` 计数 0。
本批未改 UI。

## 如实说明

- 无 RTC 的那次对时精度只有"路径不对称 + 服务端处理时间的估计"，比正常偏移
  公式差一个往返不对称的量；拿到第一次时间之后，后续同步走的是正常公式。
- 无 RTC 时 `g_tx == 0`，回显校验只能要求 originate 为 0，比有时间戳时弱；
  源地址 + 源端口 + mode/stratum/LI + processing 自洽仍然全部要求。
- 纪元判定按"差值落在 1970 之前就加一个 2^32 秒"来做，覆盖 2036 年之前；2036
  年以后（NTP 第一次回绕之后）无 RTC 的那一次对时会有歧义，等真到那天再说。
- 没有实现 KoD（stratum 0 只在测试里断言被拒收，客户端不会因为 RATE 退避），
  也没有持久化上次的 RTC 时间；DNS 的 TC 仍然没有 TCP 回退、没有 EDNS0。
- QEMU 的 `qrun.sh` 是 `-nic none`，NTP 在 QEMU 里跑不到，QEMU 侧只证明启动
  没有回归，行为是宿主机用例证明的。
