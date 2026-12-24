/* Host regression for drivers/net/net_dhcp.c: what the client puts on the wire, what
 * it does with the reply, and what happens to the lease after it is bound.
 *
 * What was wrong:
 *
 *  1. The DISCOVER and selecting REQUEST left the BROADCAST flag (BOOTP
 *     flags, bit 15) clear. RFC 2131 4.1 then lets the server unicast the
 *     OFFER and the ACK to the address it is lending, and this stack keeps
 *     nothing but datagrams addressed to its own (still unset) address or to
 *     255.255.255.255 - so on a real network the offer was dropped and the
 *     boot log ended in "dhcp timeout, using the emulated-network defaults"
 *     with 10.0.2.15 on a LAN that never used that subnet.
 *
 *  2. The option walker consumed a length byte after code 0. Pad has no
 *     length (RFC 2132 3.1), so a pad byte in front of the router or DNS
 *     option swallowed that option's length and the loop broke on the size it
 *     found there: mask, gateway and DNS silently fell back to the built-in
 *     defaults.
 *
 *  3. The lease was never renewed. After the ACK the client forgot the lease
 *     time (option 51) entirely, so a machine left running longer than the
 *     lease went on using an address the server was free to hand out again -
 *     an address conflict nobody logged.
 *
 *  4. A DHCPNAK was ignored. In the selecting state the client kept
 *     retransmitting a REQUEST the server had just refused, eight times, and
 *     then dropped itself onto the QEMU fallback address.
 *
 * The test includes the real file and drives it with a fake link and a fake
 * tick counter, so the whole state machine runs on the host.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_dhcp.c"

/* ---- host stubs ---------------------------------------------------------- */

static net_cfg_t g_cfg;
static netdev_t g_dev;
static UINT64    g_ticks;

netdev_t *net_active(void) { return &g_dev; }
const net_cfg_t *net_cfg(void) { return &g_cfg; }
UINT64 sched_ticks(void) { return g_ticks; }

static UINT8  g_tx[600];
static UINT32 g_txlen;
static UINT32 g_txcount;
static UINT32 g_tx_dst;
static UINT32 g_tx_sport;
static UINT32 g_tx_dport;

int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                 UINT32 len) {
  if (len > sizeof(g_tx)) {
    return -1;
  }
  memcpy(g_tx, data, len);
  g_txlen = len;
  g_tx_dst = dst;
  g_tx_sport = sport;
  g_tx_dport = dport;
  g_txcount++;
  return 0;
}

/* net.c's net_dhcp_apply(), reduced to what the test can observe: the address
 * it installs and the counters. */
static UINT32 g_applied_ip;
static UINT32 g_applied_mask;
static UINT32 g_applied_gw;
static UINT32 g_apply_count;

void net_dhcp_apply(UINT32 ip, UINT32 mask, UINT32 gw) {
  g_applied_ip = ip;
  g_applied_mask = mask;
  g_applied_gw = gw;
  g_apply_count++;
  g_cfg.ip = ip;
  g_cfg.mask = mask;
  g_cfg.gw = gw;
}

static UINT32 g_released;

void net_dhcp_release(void) {
  g_released++;
  g_cfg.ip = 0;
  g_cfg.mask = 0xFFu | (0xFFu << 8) | (0xFFu << 16);
  g_cfg.gw = 0;
}

static UINT32 g_dns_server;

void net_dns_set_server(UINT32 ip) { g_dns_server = ip; }

static char   g_log[512];
static UINT32 g_loglen;

void kputs(const char *s) {
  while (*s != '\0' && g_loglen + 1u < sizeof(g_log)) {
    g_log[g_loglen++] = *s++;
  }
  g_log[g_loglen] = '\0';
}

void kputs_dec(UINT64 v) { (void)v; }

static void log_reset(void) {
  g_loglen = 0;
  g_log[0] = '\0';
}

/* ---- test helpers -------------------------------------------------------- */

static UINT32 g_checks;
static UINT32 g_fails;

static void ok(int cond, const char *name) {
  g_checks++;
  if (!cond) {
    g_fails++;
    printf("FAIL %s\n", name);
  }
}

/* Walk the option area of the last transmitted message and return the offset
 * of `code`, or -1. Pads are single bytes here, exactly as the RFC says. */
static int find_opt(const UINT8 *msg, UINT32 len, UINT8 code) {
  UINT32 off = 240u;

  while (off < len) {
    UINT8 c = msg[off];

    if (c == 255u) {
      return -1;
    }
    if (c == 0u) {
      off++;
      continue;
    }
    if (len - off < 2u || (UINT32)msg[off + 1u] > len - off - 2u) {
      return -1;
    }
    if (c == code) {
      return (int)off;
    }
    off += (UINT32)msg[off + 1u] + 2u;
  }
  return -1;
}

static UINT32 tx_u32be(UINT32 off) {
  return ((UINT32)g_tx[off] << 24) | ((UINT32)g_tx[off + 1] << 16) |
         ((UINT32)g_tx[off + 2] << 8) | (UINT32)g_tx[off + 3];
}

static UINT32 tx_u16be(UINT32 off) {
  return ((UINT32)g_tx[off] << 8) | (UINT32)g_tx[off + 1];
}

/* Four wire bytes read back into the kernel's address type. */
static UINT32 tx_addr(UINT32 off) {
  return (UINT32)g_tx[off] | ((UINT32)g_tx[off + 1] << 8) |
         ((UINT32)g_tx[off + 2] << 16) | ((UINT32)g_tx[off + 3] << 24);
}

static void reset_tx(void) {
  g_txcount = 0;
  g_txlen = 0;
  g_tx_dst = 0;
  g_tx_sport = 0;
  g_tx_dport = 0;
}

/* ---- reply builder ------------------------------------------------------- */

static UINT8 *opt_u8(UINT8 *p, UINT8 code, UINT8 v) {
  p[0] = code;
  p[1] = 1;
  p[2] = v;
  return p + 3;
}

static UINT8 *opt_u32_be(UINT8 *p, UINT8 code, UINT32 v) {
  p[0] = code;
  p[1] = 4;
  p[2] = (UINT8)(v >> 24);
  p[3] = (UINT8)(v >> 16);
  p[4] = (UINT8)(v >> 8);
  p[5] = (UINT8)v;
  return p + 6;
}

static UINT8 *opt_ip(UINT8 *p, UINT8 code, UINT32 ip) {
  p[0] = code;
  p[1] = 4;
  p[2] = (UINT8)ip;
  p[3] = (UINT8)(ip >> 8);
  p[4] = (UINT8)(ip >> 16);
  p[5] = (UINT8)(ip >> 24);
  return p + 6;
}

static UINT8 *opt_pad(UINT8 *p) {
  *p = 0u;
  return p + 1;
}

/* A BOOTREPLY with the fields every test needs filled in. */
static UINT32 reply_head(UINT8 *msg, UINT32 yiaddr, UINT32 xid) {
  memset(msg, 0, 300);
  msg[0] = 2; /* BOOTREPLY */
  msg[1] = 1;
  msg[2] = 6;
  msg[4] = (UINT8)(xid >> 24);
  msg[5] = (UINT8)(xid >> 16);
  msg[6] = (UINT8)(xid >> 8);
  msg[7] = (UINT8)xid;
  msg[16] = (UINT8)yiaddr;
  msg[17] = (UINT8)(yiaddr >> 8);
  msg[18] = (UINT8)(yiaddr >> 16);
  msg[19] = (UINT8)(yiaddr >> 24);
  msg[236] = 0x63;
  msg[237] = 0x82;
  msg[238] = 0x53;
  msg[239] = 0x63;
  return 240u;
}

static UINT32 reply_finish(UINT8 *msg, UINT32 off) {
  msg[off++] = 255u;
  return off;
}

static void feed(UINT8 *msg, UINT32 len) { net_dhcp_input(msg, len); }

/* Addresses used below. */
#define SRV_IP    NET_IP(192, 168, 1, 1)
#define OUR_IP    NET_IP(192, 168, 1, 50)
#define MASK_24   NET_IP(255, 255, 255, 0)
#define MASK_16   NET_IP(255, 255, 0, 0)
#define DNS_IP    NET_IP(192, 168, 1, 53)

static void fresh_start(UINT64 now) {
  memset(&g_cfg, 0, sizeof(g_cfg));
  memset(&g_dev, 0, sizeof(g_dev));
  g_dev.mac[0] = 0x02;
  g_dev.mac[5] = 0x5A;
  g_ticks = now;
  g_applied_ip = 0;
  g_applied_mask = 0;
  g_applied_gw = 0;
  g_apply_count = 0;
  g_released = 0;
  g_dns_server = 0;
  reset_tx();
  log_reset();
  net_dhcp_start();
}

/* Offer + ACK for the current transaction, so a test can start from "bound".
 * `lease` is option 51 in seconds, 0 to leave the option out. */
static void bind_lease(UINT32 lease, UINT32 mask, UINT32 gw, UINT32 dns) {
  UINT8  msg[300];
  UINT32 off;

  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 2) - msg);            /* OFFER */
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, lease) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);

  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);            /* ACK */
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  if (lease != 0u) {
    off = (UINT32)(opt_u32_be(msg + off, 51, lease) - msg);
  }
  off = (UINT32)(opt_ip(msg + off, 1, mask) - msg);
  off = (UINT32)(opt_ip(msg + off, 3, gw) - msg);
  off = (UINT32)(opt_ip(msg + off, 6, dns) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
}

/* ---- tests --------------------------------------------------------------- */

int main(void) {
  UINT8  msg[300];
  UINT32 off;
  UINT32 first_xid;
  int    o;

  /* ---- 1. the DISCOVER itself ---- */
  fresh_start(1000u);
  ok(g_txcount == 1, "discover sent exactly once");
  ok(g_tx_dst == 0xFFFFFFFFu, "discover is broadcast");
  ok(g_tx_sport == 68u && g_tx_dport == 67u, "discover ports 68 -> 67");
  ok(g_tx[0] == 1u, "op is BOOTREQUEST");
  ok(g_tx[1] == 1u && g_tx[2] == 6u, "ethernet, 6-byte hardware address");
  ok(tx_u32be(4) == g_xid, "xid in the header is the transaction id");
  ok(tx_u16be(10) == 0x8000u, "broadcast flag set while unconfigured");
  ok(tx_addr(12) == 0u, "ciaddr zero in DISCOVER");
  ok(g_tx[28] == 0x02u && g_tx[33] == 0x5Au, "chaddr is the device MAC");
  ok(tx_u32be(236) == 0x63825363u, "DHCP magic cookie");
  o = find_opt(g_tx, g_txlen, 53);
  ok(o > 0 && g_tx[o + 1] == 1u && g_tx[o + 2] == 1u, "option 53 = DISCOVER");
  o = find_opt(g_tx, g_txlen, 55);
  ok(o > 0 && g_tx[o + 1] == 6u, "parameter request list asks for six options");
  ok(g_tx[g_txlen - 1u] == 255u, "message ends with the END option");
  first_xid = g_xid;

  /* ---- 2. OFFER -> REQUEST (selecting) ---- */
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 2) - msg);
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 7200) - msg);
  off = (UINT32)(opt_ip(msg + off, 1, MASK_24) - msg);
  off = reply_finish(msg, off);
  reset_tx();
  feed(msg, off);
  ok(g_txcount == 1, "offer answered with one REQUEST");
  ok(g_tx_dst == 0xFFFFFFFFu, "selecting REQUEST is broadcast");
  ok(tx_addr(12) == 0u, "ciaddr still zero while selecting");
  ok(tx_u16be(10) == 0x8000u, "broadcast flag on the selecting REQUEST");
  o = find_opt(g_tx, g_txlen, 53);
  ok(o > 0 && g_tx[o + 2] == 3u, "option 53 = REQUEST");
  o = find_opt(g_tx, g_txlen, 50);
  ok(o > 0 && g_tx[o + 1] == 4u && tx_addr((UINT32)o + 2u) == OUR_IP,
     "option 50 names the offered address");
  o = find_opt(g_tx, g_txlen, 54);
  ok(o > 0 && g_tx[o + 1] == 4u && tx_addr((UINT32)o + 2u) == SRV_IP,
     "option 54 names the server");

  /* ---- 3. ACK binds the lease and schedules the renewals ---- */
  g_ticks = 1500u;
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 200) - msg); /* 200 s = 20000 ticks */
  off = (UINT32)(opt_ip(msg + off, 1, MASK_24) - msg);
  off = (UINT32)(opt_ip(msg + off, 3, SRV_IP) - msg);
  off = (UINT32)(opt_ip(msg + off, 6, DNS_IP) - msg);
  off = reply_finish(msg, off);
  reset_tx();
  feed(msg, off);
  ok(g_apply_count == 1, "ACK installs the address once");
  ok(g_applied_ip == OUR_IP, "installed address is yiaddr");
  ok(g_applied_mask == MASK_24, "installed mask comes from option 1");
  ok(g_applied_gw == SRV_IP, "installed gateway comes from option 3");
  ok(g_dns_server == DNS_IP, "DNS server comes from option 6");
  ok(g_phase == 0u, "no transaction left open after the ACK");
  ok(g_bound == 1u, "lease is bound");
  ok(g_lease_s == 200u, "lease time remembered");
  ok(g_renew_at == 1500u + 10000u, "T1 defaults to half the lease");
  ok(g_rebind_at == 1500u + 17500u, "T2 defaults to 7/8 of the lease");
  ok(g_expire_at == 1500u + 20000u, "lease expires at 100%");

  /* ---- 4. renewal at T1: unicast, ciaddr set, no options 50/54 ---- */
  reset_tx();
  g_ticks = g_renew_at - 1u;
  net_dhcp_tick();
  ok(g_txcount == 0, "nothing sent before T1");
  g_ticks = g_renew_at;
  net_dhcp_tick();
  ok(g_txcount == 1, "renewing REQUEST sent at T1");
  ok(g_tx_dst == SRV_IP, "renewing REQUEST is unicast to the server");
  ok(tx_addr(12) == OUR_IP, "renewing REQUEST carries ciaddr");
  ok(tx_u16be(10) == 0u, "renewing REQUEST clears the broadcast flag");
  ok(find_opt(g_tx, g_txlen, 50) < 0, "renewing REQUEST has no option 50");
  ok(find_opt(g_tx, g_txlen, 54) < 0, "renewing REQUEST has no option 54");
  o = find_opt(g_tx, g_txlen, 53);
  ok(o > 0 && g_tx[o + 2] == 3u, "renewing message is a REQUEST");

  /* one retry per second, not one per tick */
  reset_tx();
  g_ticks = g_renew_at + 1u;
  net_dhcp_tick();
  ok(g_txcount == 0, "no second REQUEST one tick later");
  g_ticks = g_renew_at + 100u;
  net_dhcp_tick();
  ok(g_txcount == 1, "retry one second later");

  /* ---- 5. a renewal ACK without mask/router keeps what is in use ---- */
  g_ticks = g_renew_at + 150u;
  off = reply_head(msg, 0u, g_xid); /* servers often leave yiaddr empty here */
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 200) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_apply_count == 2, "renewal ACK re-installs the lease");
  ok(g_applied_ip == OUR_IP, "renewal ACK with no yiaddr keeps our address");
  ok(g_applied_mask == MASK_24, "renewal ACK without option 1 keeps the mask");
  ok(g_applied_gw == SRV_IP, "renewal ACK without option 3 keeps the gateway");
  ok(g_bound == 1u && g_renew == 0u, "lease re-armed, no renew pending");
  ok(g_renew_at == g_ticks + 10000u, "T1 counted from the renewal ACK");

  /* ---- 6. rebinding at T2: broadcast, ciaddr still set ---- */
  reset_tx();
  g_ticks = g_rebind_at;
  net_dhcp_tick();
  ok(g_txcount == 1, "rebinding REQUEST sent at T2");
  ok(g_tx_dst == 0xFFFFFFFFu, "rebinding REQUEST is broadcast");
  ok(tx_addr(12) == OUR_IP, "rebinding REQUEST keeps ciaddr");
  ok(g_renew == 2u, "state is rebinding");

  /* ---- 7. NAK drops the address and starts over ---- */
  reset_tx();
  g_ticks = g_rebind_at + 10u;
  off = reply_head(msg, 0u, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 6) - msg); /* NAK */
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_released == 1u, "NAK releases the address");
  ok(g_cfg.ip == 0u, "address cleared after the NAK");
  ok(g_phase == 1u && g_bound == 0u, "back to discovery after the NAK");
  ok(g_txcount == 1, "a fresh DISCOVER went out");
  ok(g_tx_dst == 0xFFFFFFFFu && tx_u16be(10) == 0x8000u,
     "discovery after NAK is broadcast");
  ok(g_xid != first_xid, "discovery after NAK uses a new xid");

  /* ---- 8. pad bytes in the option area ---- */
  fresh_start(5000u);
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 2) - msg);
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 3600) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_ip(msg + off, 1, MASK_16) - msg);
  off = (UINT32)(opt_ip(msg + off, 3, NET_IP(10, 0, 0, 1)) - msg);
  off = (UINT32)(opt_ip(msg + off, 6, DNS_IP) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_txcount == 2, "offer with pads still produces a REQUEST");
  g_ticks = 5100u;
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 3600) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_ip(msg + off, 1, MASK_16) - msg);
  off = (UINT32)(opt_pad(msg + off) - msg);
  off = (UINT32)(opt_ip(msg + off, 3, NET_IP(10, 0, 0, 1)) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_applied_mask == MASK_16, "mask after a pad byte is read, not defaulted");
  ok(g_applied_gw == NET_IP(10, 0, 0, 1), "gateway after a pad byte is read");
  ok(g_lease_s == 3600u, "lease time after a pad byte is read");

  /* ---- 9. server-chosen T1/T2 ---- */
  fresh_start(9000u);
  bind_lease(1000u, MASK_24, SRV_IP, DNS_IP);
  ok(g_lease_s == 1000u, "lease from option 51");
  ok(g_renew_at == 9000u + 50000u, "default T1 without option 58");
  /* now with 58/59 */
  fresh_start(9000u);
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 2) - msg);
  off = (UINT32)(opt_ip(msg + off, 54, SRV_IP) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  reset_tx();
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 1000) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 58, 100) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 59, 800) - msg);
  off = (UINT32)(opt_ip(msg + off, 1, MASK_24) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_renew_at == 9000u + 10000u, "option 58 wins over the default T1");
  ok(g_rebind_at == 9000u + 80000u, "option 59 wins over the default T2");
  ok(g_expire_at == 9000u + 100000u, "expiry is still the full lease");

  /* ---- 10. nonsense T1/T2 fall back to the defaults ---- */
  fresh_start(9000u);
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 2) - msg);
  off = reply_finish(msg, off);
  feed(msg, off);
  off = reply_head(msg, OUR_IP, g_xid);
  off = (UINT32)(opt_u8(msg + off, 53, 5) - msg);
  off = (UINT32)(opt_u32_be(msg + off, 51, 100) - msg); /* 100 s */
  off = (UINT32)(opt_u32_be(msg + off, 58, 200) - msg); /* T1 past the lease */
  off = (UINT32)(opt_u32_be(msg + off, 59, 50) - msg);  /* T2 before T1 */
  off = reply_finish(msg, off);
  feed(msg, off);
  ok(g_renew_at == 9000u + 5000u, "T1 outside the lease falls back to half");
  ok(g_rebind_at == 9000u + 8750u, "T2 before T1 falls back to 7/8");

  /* ---- 11. infinite lease: nothing to renew, nothing to expire ---- */
  fresh_start(20000u);
  bind_lease(0xFFFFFFFFu, MASK_24, SRV_IP, DNS_IP);
  ok(g_expire_at == 0u && g_renew_at == 0u, "infinite lease has no deadline");
  reset_tx();
  g_ticks = 20000u + 5000000u;
  net_dhcp_tick();
  ok(g_txcount == 0, "infinite lease is never renewed");

  /* ---- 12. expiry releases the address and rediscovers ---- */
  fresh_start(30000u);
  bind_lease(60u, MASK_24, SRV_IP, DNS_IP); /* 60 s = 6000 ticks */
  ok(g_expire_at == 30000u + 6000u, "60 s lease is 6000 ticks");
  reset_tx();
  g_ticks = 30000u + 5999u;
  net_dhcp_tick();
  ok(g_released == 0u, "lease still valid one tick before expiry");
  reset_tx();
  g_ticks = 30000u + 6000u;
  net_dhcp_tick();
  ok(g_released == 1u, "expiry releases the address");
  ok(g_txcount == 1 && g_tx_dst == 0xFFFFFFFFu, "expiry starts a new DISCOVER");
  ok(g_cfg.ip == 0u, "expired address is no longer configured");
  ok(tx_u16be(10) == 0x8000u, "discovery after expiry sets the broadcast flag");

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return (g_fails == 0u) ? 0 : 1;
}
