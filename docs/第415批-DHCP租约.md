# 第 415 批：DHCP 客户端的广播标志、PAD 选项与租约续租

## 1. 缺陷

三处，都是「QEMU 的 slirp 恰好会掩盖、真机一定会撞上」的类型。

### 1.1 未配置时不设 BOOTP BROADCAST 标志

`kernel/net_dhcp.c::dhcp_send()` 把 BOOTP 头的 flags（偏移 10、11）留成 0。RFC 2131 §4.1 说得很清楚：客户端把 broadcast 位置 0，等于声明「我有办法收单播」，于是服务器**可以**把 OFFER/ACK 单播到它正借给你的那个地址。而本栈的接收路径（`kernel/net.c::net_ip_input()`）只认两种目的地址：

```c
dst = ip_from_wire(p + 16);
if (dst != g_cfg.ip && dst != 0xFFFFFFFFu) {
  return;   /* 此时 g_cfg.ip == 0：单播报文的 dst 永远不等于 0 */
}
```

租约还没到手时 `g_cfg.ip` 是 0，于是这条单播的 OFFER 被静默丢弃；8 秒后客户端打印 `[NET] dhcp timeout, using the emulated-network defaults`，把地址设成 QEMU slirp 的 `10.0.2.15`。在真实局域网上这个网段根本不存在，机器等于没有网络，而日志里那句话看起来像「网线没插」。

### 1.2 PAD 选项被当成「code + len」

选项遍历器对每个 TLV 都读两个字节：

```c
UINT8 code = p[off];
UINT8 olen = p[off + 1u];
```

但 RFC 2132 §3.1 规定 pad 是**单字节**（code 0，没有长度字段）。服务器为了对齐插一个 pad 时，遍历器会把后面那个选项的**长度字节当成 pad 的长度**：`... 00 01 04 FF FF 00 00 ...` 被读成 code=0、len=1，`off` 偏两字节，接下来读到的就是地址值而不是下一个选项；一旦这个「长度」超出剩余长度，循环直接 `break`，后面的 mask/router/DNS 全部丢失，租约以编译期默认值（255.255.255.0、网关 0、无 DNS）生效。

### 1.3 租约从不续租，NAK 被当成无关报文

`net_dhcp_input()` 收到 ACK 后只做两件事：`g_phase = 0`、`net_dhcp_apply()`。option 51（租期）根本没解析，所以：

- 租约到期后客户端继续用这个地址。桌面长时间开着（本项目的常态），地址可能已被服务器分配给下一台机器，形成地址冲突，而且没有任何日志；
- 服务器用 DHCPNAK 明确拒绝（换网段、地址被占用）时，客户端在 selecting 状态继续重传同一个 REQUEST 八次，最后掉进 `10.0.2.15` 的兜底，而不是重新走 DISCOVER。

## 2. 修法

1. **BROADCAST 标志**：`dhcp_send()` 在 `net_cfg()->ip == 0` 时把 flags 置 `0x8000`（字节 10 = 0x80）。服务器随即必须广播，而广播目的地址 `255.255.255.255` 本来就在接收路径的放行名单里。RENEWING/REBINDING 时地址已经在手，标志保持 0。
2. **PAD 单字节**：遍历器先判 `code == 0` 就 `off++` 继续，不读长度；其余分支改用不溢出的边界判断（`len - off < 2`、`olen > len - off - 2`），畸形即止。
3. **续租状态机**：解析 option 51/58/59，`dhcp_schedule()` 算出三个绝对 tick：
   - T1 = option 58，缺省 `lease/2`；T2 = option 59，缺省 `lease*7/8`；
   - 58/59 不合法（T1 ≥ lease 或 T2 ≤ T1）时回落到缺省值；
   - option 51 为 `0xFFFFFFFF` 视为永久租约，不排任何截止时间。
   
   `net_dhcp_tick()` 在无事务（`g_phase == 0`）且已绑定时：到 T1 发**单播** REQUEST（dst = 服务器、ciaddr = 本机地址、不带 option 50/54），每秒重试一次；到 T2 改发**广播** REQUEST（REBINDING）；到租期则 `net_dhcp_release()` 清掉地址并重新 DISCOVER。
4. **NAK**：任何阶段收到 type 6 → 释放地址、`net_dhcp_start()` 重新广播 DISCOVER（xid 用计数器混真实时钟，保证与上一次不同）。
5. **续租 ACK 不丢配置**：续租 ACK 常常 `yiaddr = 0` 且不带 option 1/3。现在只有真的给了才覆盖——`has_mask` / `has_gw` 标记，否则沿用当前值；地址取 `yiaddr ? yiaddr : net_cfg()->ip`。否则一次续租就会把网关清成 0。
6. `net_dhcp_release()` 新增在 `kernel/net.c`（`ip/mask/gw` 归零、状态回 `NET_DHCP_IDLE`），`net.h` 声明，`!CONFIG_NOVUS_NET` 分支给空实现。

## 3. 证据

新增用例 `scripts/dhcp-selftest.c` + `scripts/dhcp-selftest.sh`，已加入 `scripts/ci_host.py` 的 `OPTIONAL_SHELL`（全套 155 → 156 条）。

用例把 `kernel/net_dhcp.c` 整个 include 进来，用假链路（抓 `net_udp_send` 的报文）和假 tick 驱动状态机，**76 checks**：

| 组 | 断言要点 |
| --- | --- |
| §1 DISCOVER | 目的地址/端口 68→67、op、hwtype、xid、**flags == 0x8000**、ciaddr=0、chaddr、magic cookie、option 53=1、option 55 要 6 项、末尾 255 |
| §2 OFFER→REQUEST | 广播、ciaddr=0、flags=0x8000、53=3、**option 50 = 被提议地址**、**option 54 = 服务器地址** |
| §3 ACK | 只 apply 一次、地址/掩码/网关/DNS 来自 option 1/3/6、`g_phase==0`、`g_bound==1`、`g_lease_s==200`、T1=+10000 tick、T2=+17500、到期 +20000 |
| §4 T1 续租 | T1 前一 tick 不发；到 T1 发**单播**、**ciaddr 有值**、**flags 清 0**、**无 option 50**、**无 option 54**；tick+1 不再发，tick+100（1 秒）再发一次 |
| §5 续租 ACK | `yiaddr=0`、只有 option 51：地址保持、**掩码与网关保持**、T1 从本次 ACK 重新计时 |
| §6 T2 | REBINDING 用广播、ciaddr 仍是本机地址 |
| §7 NAK | 释放地址、`g_phase==1`、重新广播 DISCOVER、**xid 与首次不同** |
| §8 PAD | OFFER/ACK 里 pad 出现在 option 1/3、51 之前，掩码/网关/租期仍被正确读出 |
| §9/§10 T1/T2 选项 | option 58/59 生效；58 超出租期、59 小于 58 时回落缺省 |
| §11 永久租约 | 0xFFFFFFFF → 无截止时间，永不续租 |
| §12 到期 | 到期前不释放；到期释放地址并发广播 DISCOVER（flags=0x8000，因为地址已清空） |

- 改后：`76 checks, 0 failures`（`-Wall -Wextra -Werror` 无警告）。
- 改前对照：同一份观察写成的探针（`C:\msys64\tmp\olddhcp\scripts\probe.c`，只用旧版本也有状态的断言）分别对 `git show HEAD:kernel/net_dhcp.c` 与改后文件编译运行 → **旧 13 checks / 10 failures**，新 **16 checks / 0 failures**。旧版失败项：广播标志、pad 后的掩码、pad 后的网关、NAK 释放、NAK 后的 DISCOVER、NAK 后 DISCOVER 的广播标志、T1 续租、到期释放、到期后的 DISCOVER、到期 DISCOVER 的广播标志。
- 构建：`cmd /c C:\msys64\tmp\build_sync409.cmd` 末行 `exit=0`；`out/novus-live.iso` 72,972,288 B，md5 **`53DEE5CB00B9B22F40BA233C787640D2`**（第 414 批为 `A3B2C8F31E3708186F2639324F35A549`，内核重编已进镜像）。
- 全套 `scripts/ci_host.py`：156/156 pass。

## 4. 如实说明

- 本轮没有 QEMU 截图：改动全在 `kernel/` 的网络层，没有渲染/交互变化；且云主机 QEMU 通路（`103.36.63.187:10005`）此前实测仍超时，`/tmp/nov` 下的辅助脚本也被清空。DHCP 的证据是宿主机状态机用例（含改前对照）与镜像 md5。
- 真机验证（把 BROADCAST 标志换成真实服务器单播行为）本轮无法做，只能按 RFC 2131 §4.1 的语义论证。
- 没有引入 RELEASE/DECLINE 报文，也没有实现 option 61（client identifier）；租约到期前的地址冲突检测（ARP 探测）仍未做。
