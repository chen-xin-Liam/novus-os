/**
 * Novus OS - generic application-protocol transport (SYS_NETPROTO).
 *
 * One bounded TCP request/reply exchange and one UDP datagram exchange, driven
 * from the calling task so the shell and apps can speak plaintext and binary
 * application protocols without a new syscall per protocol.
 */
#include "kernel.h"
#include "cpu.h"
#include "sched.h"
#include "net.h"

static UINT8  g_udp_buf[2048];
static UINT32 g_udp_len;
static UINT32 g_udp_src;
static UINT16 g_udp_sport;
static int    g_udp_ready;

void net_proto_udp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  UINT32 n = len;
  if (n > (UINT32)sizeof(g_udp_buf)) {
    n = (UINT32)sizeof(g_udp_buf);
  }
  {
    UINT32 i;
    for (i = 0; i < n; i++) {
      g_udp_buf[i] = p[i];
    }
  }
  g_udp_len = n;
  g_udp_src = src;
  g_udp_sport = sport;
  g_udp_ready = 1;
}

int net_proto_udp(UINT32 dst, UINT16 dport, const UINT8 *tx, UINT32 txlen,
                  UINT8 *rx, UINT32 cap, UINT32 timeout_ms) {
  UINT64 deadline;
  UINT32 take;

  if (dst == 0u || dport == 0u || txlen > NETPROTO_TX_MAX || cap == 0u) {
    return -1;
  }
  g_udp_ready = 0;
  g_udp_len = 0;
  g_udp_src = dst;
  g_udp_sport = dport;
  if (net_udp_send(dst, NETPROTO_UDP_LOCAL_PORT, dport, tx, txlen) != 0) {
    return -2;
  }
  deadline = cpu_uptime_us() + (UINT64)timeout_ms * 1000ull;
  while (!g_udp_ready && cpu_uptime_us() < deadline) {
    net_tick();
    sched_yield();
  }
  if (!g_udp_ready || g_udp_src != dst || g_udp_sport != dport) {
    return -3;
  }
  take = g_udp_len;
  if (take > cap) {
    take = cap;
  }
  {
    UINT32 i;
    for (i = 0; i < take; i++) {
      rx[i] = g_udp_buf[i];
    }
  }
  return (int)take;
}

int net_proto_tcp(UINT32 dst, UINT16 dport, const UINT8 *tx, UINT32 txlen,
                  UINT8 *rx, UINT32 cap, UINT32 timeout_ms) {
  UINT64 deadline;
  UINT64 idle_deadline = 0;
  UINT32 off = 0;

  if (dst == 0u || dport == 0u || txlen > NETPROTO_TX_MAX || cap == 0u) {
    return -1;
  }
  if (net_tcp_open(dst, dport, (const UINT8 *)0, 0u) != 0) {
    return -2;
  }
  deadline = cpu_uptime_us() + (UINT64)timeout_ms * 1000ull;
  while (net_tcp_phase() == NET_TCP_WAIT && cpu_uptime_us() < deadline) {
    net_tick();
    sched_yield();
  }
  if (net_tcp_phase() != NET_TCP_OPEN) {
    net_tcp_close();
    return -3;
  }
  if (txlen != 0u && net_tcp_send(tx, txlen) != 0) {
    net_tcp_close();
    return -4;
  }
  while (off < cap && cpu_uptime_us() < deadline) {
    UINT32 have;
    net_tick();
    sched_yield();
    have = net_tcp_rx_len();
    if (have != 0u) {
      UINT32 take = have;
      const UINT8 *src = net_tcp_rx_data();
      UINT32 i;
      if (take > cap - off) {
        take = cap - off;
      }
      for (i = 0; i < take; i++) {
        rx[off + i] = src[i];
      }
      net_tcp_consume(take);
      off += take;
      idle_deadline = cpu_uptime_us() + 300000ull;
    } else if (off != 0u && idle_deadline != 0u && cpu_uptime_us() > idle_deadline) {
      break;
    }
    if (net_tcp_phase() == NET_TCP_CLOSED || net_tcp_phase() == NET_TCP_FAIL) {
      break;
    }
  }
  net_tcp_close();
  return (int)off;
}

/* Host-side unit tests include this file with NOVUS_NET_PROTO_TEST defined;
 * the network stack is stubbed there. */
