# 第 427 批：DNS 截断应答（TC）改走 TCP 重查

日期：2026-12-21　分支：`fix/nightly-bugfixes`　镜像 md5：`73BFE2B1472D092B7730B002AD23B77C`

## 现象

浏览器打不开一部分网站，串口里只有一行

```
[DNS] truncated response
```

紧接着是 `[HTTP] dns unresolved`，页面显示"无法解析该地址"。同一个名字在 Windows
上正常，换个短名字（比如 `example.com`）在本系统里也正常 —— 出问题的都是**答录
比 512 字节长**的域名：CDN 后面的站点、带一堆 A 记录的负载均衡域名、有长 CNAME
链的名字。

## 根因

`kernel/net_dns.c` 的 `net_dns_input()` 收到 UDP 应答后，看到 DNS 头里的 TC 位置
1（被截断）就：

```c
if ((p[2] & 0x02u) != 0u) {
  g_state = 3;                      /* 直接当失败收场 */
  kputs("[DNS] truncated response\n");
  return;
}
```

TC 的语义不是"这个名字没有地址"，而是"我把问题答不完，请用 TCP 再问一次"
（RFC 1035 4.2.2、RFC 7766）。UDP 应答不带 EDNS0 时服务器只承诺 512 字节，
一个 CDN 名字常常答不下这 512 字节，于是服务器发 TC、我们把整个解析判死。
也就是说：**服务器其实答得出来，是我们不肯再问一遍**。

## 修法

1. `net_dns_input()` 只做来源校验（服务器地址 + 源端口 53），解析主体拆成
   `dns_handle(p, len, over_tcp)`，UDP 与 TCP 两条路复用同一份解析/校验代码 ——
   给 TCP 另写一个解析器，就是给"接受了本该拒绝的应答"再开一次口子。
2. TC 现在不再判死：`g_state = DNS_ST_TC`（新状态 4），日志改成
   `[DNS] truncated response, retrying over TCP`。
3. 新增 `net_dns_tcp()`：连同一个服务器的 53 端口，把**同一份**查询报文前加
   2 字节长度前缀发出去（TCP 上的 DNS 报文格式），收满"长度前缀承诺的字节数"
   后再交给 `dns_handle(..., over_tcp=1)`。连接、收发都用现成的
   `net_tcp_*`（和 HTTP 客户端同一套），带 5 秒总时限 + 3 秒空闲时限，
   单个连接最多收 `NET_TCP_RX_CAP`（4 KiB）。
4. **不能在包分发里做这件事**：`net_dns_input()` 是 `net_tick()` 里被调用
   的，在里面驱动 TCP 会递归进接收路径。所以 TCP 重查由"已经在等这个答案"的
   调用方在自己的上下文里发起：`kernel/trap.c` 的 `SYS_HTTP` 等待循环现在把
   状态 4 也当"进行中"，看到 4 就调 `net_dns_tcp()` 再跳出。
5. `kernel/net_ntp.c` 的 DNS 阶段：状态 4 意味着"要等一次 TCP 往返"，而 NTP
   的 tick 同样在 `net_tick()` 里、不能驱动连接，所以这里直接落到已知的
   `NTP_FALLBACK_IP`，不干等 5 秒。
6. TCP 上仍然带 TC 的应答、长度前缀与实收字节不符、报文短于 12 字节、超过
   4 KiB —— 一律 `g_state = 3`，不拿半个报文去凑一个地址。
   状态 4 期间到达的 UDP 应答一律忽略：这次查询已经交给 TCP 决定了。

## 证据

单条用例 `scripts/dns-selftest.c`（真 `#include "../kernel/net_dns.c"`，用 fake
UDP 链路 + fake TCP peer 抓真实收发的字节）：

| 检查 | 结果 |
| --- | --- |
| 正向 `scripts/dns-selftest.sh` | **161 checks, 0 failures**（上一批 143） |
| 反向 1：TC 分支改回 `g_state = 3` | **15 failures**（TC 不再进 TCP、TCP 会话没建、地址没拿到…） |
| 反向 2：`dns_handle(buf+2, need, 1)` 改成 `0`（TCP 来的报文不标记来源） | **1 failure**（`the log says the TCP answer was truncated`） |
| 恢复后复跑 | 161 checks, 0 failures |
| `net-ntp-selftest` | 24 checks, 0 failures |
| `net-tcp-selftest` | 21 checks, 0 failures |

新增断言（用例 24–26）：

- TC 之后状态是 4，日志写 "retrying over TCP"，地址仍为 0；
- TC 之后再来一个 UDP 应答，状态仍是 4（UDP 不能再决定这次查询）；
- `net_dns_tcp()` 打开的是**同一个服务器**的 **53** 端口；
- 发出去的请求 = 2 字节大端长度前缀 + 与 UDP 完全相同的查询报文
  （逐字节 `memcmp`）；
- TCP 里拿到的完整应答解析出正确地址、状态 2；
- 长度前缀承诺 100 字节但只给几十字节 → 返回 −1、状态 3、无地址；
- TCP 上仍带 TC → 返回 −1、状态 3、日志 "truncated over TCP"，不再重试。

构建/整机：

- `build_sync.cmd` 末行 `exit=0`，镜像 72,988,672 B，md5 `73BFE2B1472D092B7730B002AD23B77C`；
- 全套 `scripts/ci_host.py`：162 条见结论；
- QEMU（云主机 `vm`，q35+OVMF，光盘启动 + AHCI 系统盘）：vm 侧 `n427.iso`
  md5 `73bfe2b1…` 与 Windows 侧一致；串口 `live root from RAM`、
  `mounts applied`、`fileman, taskman, settings up`、`Hello, Novus!`、
  `nxprobe: NX enforced`、`DWM double buffered`，`warn|error|fail` 计数 **0**；
  截图 `/tmp/nov/f427.png`（1024×768）见「运行时间 0 分 37 秒」
  「7 个任务 · 3 个窗口」「41 / 2999 MB」、IPC 10492 发出 / 11 队列满、
  任务栏 `22:11` / `2026/12/20`。本批未改 UI，QEMU 只作回归证据。

## 没做 / 仍然缺的

- **没有 EDNS0**：查询仍是不带 OPT 的老格式，服务器只能按 512 字节答，
  所以"答不下"的域名依然会先吃一次 TC，多一个 TCP 往返（功能上已经正确）。
  加 OPT 可以把这次往返省掉，需要同时处理不支持 EDNS 的服务器回的 FORMERR。
- **NCSI 探测不跟 TCP 重查**：`net_ncsi.c` 看到状态不是 1 就当 DNS 失败，
  这只是连通性探测，失败会按"没有外网"处理，不影响浏览器的解析路径。
- **查询报文超过 192 字节时**（名字接近 255 字节上限）：`net_tcp_send()` 会按
  窗口分片发送，用例覆盖的是普通长度；极端长名字的 TCP 路径没有单独的用例。
- 之前记录的其它项（NTP 无 KoD 退避、无 RTC 时精度只能靠路径对称估计、
  `net_send_ip()` 对 `len > 1400` 直接 −1 不分片）本批未动。
