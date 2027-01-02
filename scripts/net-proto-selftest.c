/* Host regression for the generic SYS_NETPROTO TCP/UDP exchange loop. */
#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_proto.c"

static UINT64 g_us;
static int g_phase;
static const char *g_reply;
static UINT32 g_reply_len;
static UINT32 g_reply_off;
static UINT8 g_sent[512];
static UINT32 g_sent_len;
static int g_udp_send_ok;

UINT64 cpu_uptime_us(void) { return g_us; }
void sched_yield(void) {}
void net_tick(void) {
  g_us += 1000;
  if (g_phase == NET_TCP_WAIT) g_phase = NET_TCP_OPEN;
}
int net_tcp_open(UINT32 ip, UINT16 port, const UINT8 *tx, UINT32 l) {
  (void)ip; (void)port; (void)tx; (void)l;
  g_phase = NET_TCP_WAIT; g_reply_off = 0; g_sent_len = 0;
  return 0;
}
void net_tcp_close(void) { g_phase = NET_TCP_IDLE; }
int net_tcp_phase(void) { return g_phase; }
int net_tcp_send(const UINT8 *d, UINT32 l) {
  if (l > sizeof(g_sent)) return -1;
  memcpy(g_sent, d, l); g_sent_len = l; return 0;
}
UINT32 net_tcp_rx_len(void) { return g_reply_len - g_reply_off; }
const UINT8 *net_tcp_rx_data(void) { return (const UINT8 *)g_reply + g_reply_off; }
void net_tcp_consume(UINT32 n) {
  g_reply_off += n;
  if (g_reply_off >= g_reply_len) g_phase = NET_TCP_CLOSED;
}
int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *d, UINT32 l) {
  static const char ok[] = "UDOK";
  (void)d;
  if (!g_udp_send_ok || l > 512 || sport == 0 || dport == 0) return -1;
  net_proto_udp_input((const UINT8 *)ok, 4, dst, dport);
  return 0;
}

int main(void) {
  UINT8 out[64];
  UINT8 tx[4] = {'P','I','N','G'};
  int rc;

  g_reply = "PONG"; g_reply_len = 4;
  rc = net_proto_tcp(NET_IP(10,0,2,2), 25, tx, 4, out, sizeof(out), 500);
  if (rc != 4 || memcmp(out, "PONG", 4) != 0 || g_sent_len != 4 ||
      memcmp(g_sent, "PING", 4) != 0) {
    printf("tcp failure rc=%d sent=%u\n", rc, g_sent_len);
    return 1;
  }

  g_udp_send_ok = 1;
  rc = net_proto_udp(NET_IP(10,0,2,2), 69, tx, 4, out, sizeof(out), 500);
  if (rc != 4 || memcmp(out, "UDOK", 4) != 0) {
    printf("udp failure rc=%d\n", rc);
    return 1;
  }

  if (net_proto_tcp(0, 80, tx, 4, out, sizeof(out), 500) != -1 ||
      net_proto_tcp(NET_IP(10,0,2,2), 80, tx, 513, out, sizeof(out), 500) != -1 ||
      net_proto_udp(NET_IP(10,0,2,2), 69, tx, 4, out, 0, 500) != -1) {
    return 1;
  }
  printf("net-proto-selftest: 3 checks passed\n");
  return 0;
}
