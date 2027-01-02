/* Host regression for the ARP cache in drivers/net/net.c.
 *
 * What was wrong:
 *
 *  1. Nothing ever answered an ARP request. net_arp_input() returned unless the
 *     operation was a reply, so a peer that wanted to reach this machine first
 *     (inbound ping, an inbound TCP connect, a server running here) got no
 *     answer and could never learn our MAC. Outbound traffic worked because we
 *     resolved the peer ourselves, which is why this stayed hidden.
 *
 *  2. net_arp_lookup() stamped `age = sched_ticks()` on every hit, and
 *     net_arp_tick() only expired entries older than 30 s. An entry that was
 *     used more often than once per 30 s therefore never expired: when the MAC
 *     behind an address changed (router replaced or failed over, the DHCP
 *     server handing the lease to another machine, a migrated VM) every frame
 *     kept going to the old MAC forever. Only a reboot cleared it.
 *
 *  3. Every reply seen on the wire was cached, whoever it was for, and a
 *     request was never allowed to teach anything. On a shared LAN another
 *     host's answer could overwrite our mapping, and a peer that changed its
 *     MAC was only noticed if it happened to answer us.
 *
 *  4. A full table always gave up slot 0, whatever its age.
 *
 * The test includes the real drivers/net/net.c and drives it through a fake device,
 * so the cache and the frames it emits are checked as the real code runs them.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net.c"

/* Host stub: firewall tests live in firewall-selftest.c. */
int net_firewall_filter(int inbound, UINT8 ip_proto, UINT16 port) {
  (void)inbound; (void)ip_proto; (void)port; return 1;
}

/* ---- host stubs ---------------------------------------------------------- */

static UINT64 g_ticks;

UINT64 sched_ticks(void) { return g_ticks; }

static char   g_log[1024];
static UINT32 g_loglen;

void kputs(const char *s) {
  while (*s != '\0' && g_loglen + 1u < sizeof(g_log)) {
    g_log[g_loglen++] = *s++;
  }
  g_log[g_loglen] = '\0';
}

void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }

static int log_has(const char *needle) {
  return strstr(g_log, needle) != 0;
}

void net_dhcp_input(const UINT8 *p, UINT32 len) { (void)p; (void)len; }
void net_dhcp_tick(void) {}
void net_dns_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  (void)p; (void)len; (void)src; (void)sport;
}
void net_dns_tick(void) {}
void net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  (void)sport;
  (void)p; (void)len; (void)src;
}
void net_ntp_tick(void) {}
void net_tcp_input(const UINT8 *p, UINT32 len, UINT32 src) {
  (void)p; (void)len; (void)src;
}
void net_tcp_tick(void) {}
int  net_ncsi_check(void) { return 0; }
void net_ncsi_tick(void) {}

/* net_init() enumerates the drivers; this test registers its own device. */
void net_dhcp_start(void) {}
int  net_e1000_probe(void) { return 0; }
int  net_igb_probe(void) { return 0; }
int  net_virtio_probe(void) { return 0; }
int  net_rtl8139_probe(void) { return 0; }
int  net_rtl8168_probe(void) { return -1; }
int  net_ne2k_probe(void) { return -1; }
int  net_wifi_probe(void) { return 0; }
void pci_log(void) {}
void net_ftp_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_ftp_tick(void) {}
void net_smb_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_smb_tick(void) {}
void net_proto_udp_input(const UINT8 *p, UINT32 l, UINT32 s, UINT16 sp) { (void)p; (void)l; (void)s; (void)sp; }
void net_h3_input(const UINT8 *d, UINT32 l, UINT32 s, UINT16 sp) { (void)d; (void)l; (void)s; (void)sp; }

/* ---- fake device --------------------------------------------------------- */

#define MAXFRAMES 8

static UINT8  g_frame[MAXFRAMES][96];
static UINT32 g_flen[MAXFRAMES];
static UINT32 g_fcount;

static int fake_send(netdev_t *d, const UINT8 *frame, UINT32 len) {
  (void)d;
  if (g_fcount < MAXFRAMES && len <= sizeof(g_frame[0])) {
    memcpy(g_frame[g_fcount], frame, len);
    g_flen[g_fcount] = len;
  }
  g_fcount++;
  return 0;
}

static int fake_poll(netdev_t *d, UINT8 *buf, UINT32 cap, UINT32 *out_len) {
  (void)d; (void)buf; (void)cap; (void)out_len;
  return 0;
}

static const UINT8 g_our_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const UINT8 g_mac_a[6]   = {0xAA, 0xBB, 0xCC, 0x00, 0x11, 0x22};
static const UINT8 g_mac_b[6]   = {0xAA, 0xBB, 0xCC, 0x00, 0x33, 0x44};

static void reset_frames(void) {
  g_fcount = 0;
  memset(g_frame, 0, sizeof(g_frame));
  memset(g_flen, 0, sizeof(g_flen));
}

/* ---- checks -------------------------------------------------------------- */

static UINT32 g_checks;
static UINT32 g_fails;

static void ok(int cond, const char *name) {
  g_checks++;
  if (!cond) {
    g_fails++;
    printf("FAIL %s\n", name);
  }
}

static int mac_eq(const UINT8 *a, const UINT8 *b) {
  return memcmp(a, b, 6) == 0;
}

/* ---- ARP payload helpers ------------------------------------------------- */

static UINT8 g_msg[28];
static const UINT8 g_zero_mac[6] = {0, 0, 0, 0, 0, 0};

static void arp_msg(UINT16 op, const UINT8 *sha, UINT32 spa, const UINT8 *tha,
                    UINT32 tpa) {
  memset(g_msg, 0, sizeof(g_msg));
  g_msg[0] = 0x00; g_msg[1] = 0x01; /* ethernet */
  g_msg[2] = 0x08; g_msg[3] = 0x00; /* IPv4 */
  g_msg[4] = 6;    g_msg[5] = 4;
  g_msg[6] = (UINT8)(op >> 8); g_msg[7] = (UINT8)op;
  memcpy(g_msg + 8, sha, 6);
  memcpy(g_msg + 14, &spa, 4);
  memcpy(g_msg + 18, tha, 6);
  memcpy(g_msg + 24, &tpa, 4);
}

static void feed(const UINT8 *sha, UINT32 spa, UINT32 tpa) {
  arp_msg(2u, sha, spa, g_our_mac, tpa);
  net_arp_input(g_msg, sizeof(g_msg));
}

static UINT32 lookup(UINT32 ip, UINT8 *mac) {
  return (UINT32)net_arp_lookup(ip, mac);
}

int main(void) {
  netdev_t dev;
  UINT8    mac[6];
  UINT32   ip_ours;
  UINT32   ip_gw;
  UINT32   ip_peer;

  memset(&dev, 0, sizeof(dev));
  strcpy(dev.name, "fake0");
  dev.link = NET_LINK_ETHER;
  dev.state = NET_STATE_UP;
  dev.mtu = 1500u;
  memcpy(dev.mac, g_our_mac, 6);
  dev.send = fake_send;
  dev.poll = fake_poll;
  net_register(&dev);

  ok(net_active() != 0, "fake device becomes the active link");

  /* Address the stack the way the DHCP code does: same entry point the kernel
   * uses, so the cache sees the real configured address. */
  ip_ours = NET_IP(192, 168, 1, 10);
  ip_gw = NET_IP(192, 168, 1, 1);
  ip_peer = NET_IP(192, 168, 1, 20);
  net_dhcp_apply(ip_ours, NET_IP(255, 255, 255, 0), ip_gw);
  reset_frames();
  g_ticks = 0;

  /* ---- §1 a reply addressed to us teaches the cache ---------------------- */
  feed(g_mac_a, ip_gw, ip_ours);
  ok(lookup(ip_gw, mac) == 1u, "reply to us is cached");
  ok(mac_eq(mac, g_mac_a), "cached MAC is the sender's MAC");

  /* ---- §2 an entry in constant use still expires ------------------------- */
  /* Learned at tick 0. Lookups all the way to 30 s must not extend its life. */
  {
    UINT32 t;
    int    all_hit = 1;

    for (t = 0; t <= 3000u; t += 250u) {
      g_ticks = t;
      if (lookup(ip_gw, mac) != 1u) {
        all_hit = 0;
      }
    }
    ok(all_hit == 1, "entry is usable for the whole 30 s");
    g_ticks = 3100u;
    ok(lookup(ip_gw, mac) == 0u,
       "entry older than 30 s is a miss even though it was just used");
  }

  /* ---- §3 a re-learned mapping starts its life over ---------------------- */
  g_ticks = 3100u;
  feed(g_mac_a, ip_gw, ip_ours);
  g_ticks = 3300u;
  ok(lookup(ip_gw, mac) == 1u, "fresh reply re-installs the mapping");
  g_ticks = 6200u;
  ok(lookup(ip_gw, mac) == 0u, "re-installed mapping expires on its own age");
  g_ticks = 0;
  feed(g_mac_a, ip_gw, ip_ours);

  /* ---- §4 an answer for another host is not ours to cache ---------------- */
  g_ticks = 10u;
  feed(g_mac_b, NET_IP(192, 168, 1, 50), NET_IP(192, 168, 1, 77));
  ok(lookup(NET_IP(192, 168, 1, 50), mac) == 0u,
     "reply addressed to another host is ignored");

  /* ---- §5 a broadcast answer is still ours ------------------------------- */
  feed(g_mac_b, NET_IP(192, 168, 1, 51), 0xFFFFFFFFu);
  ok(lookup(NET_IP(192, 168, 1, 51), mac) == 1u,
     "broadcast reply is accepted");

  /* ---- §6 unserious senders never enter the cache ------------------------ */
  {
    static const UINT8 multicast[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    static const UINT8 bcast[6]     = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    feed(multicast, NET_IP(192, 168, 1, 60), ip_ours);
    ok(lookup(NET_IP(192, 168, 1, 60), mac) == 0u,
       "multicast sender MAC is rejected");
    feed(bcast, NET_IP(192, 168, 1, 61), ip_ours);
    ok(lookup(NET_IP(192, 168, 1, 61), mac) == 0u,
       "broadcast sender MAC is rejected");
    feed(g_mac_b, 0u, ip_ours);
    ok(lookup(0u, mac) == 0u, "sender address 0.0.0.0 is rejected");
    feed(g_mac_b, 0xFFFFFFFFu, ip_ours);
    ok(lookup(0xFFFFFFFFu, mac) == 0u, "sender address 255.255.255.255 is rejected");
    feed(g_mac_b, ip_ours, ip_ours);
    ok(lookup(ip_ours, mac) == 0u, "our own address cannot be cached as a peer");
  }

  /* ---- §7 malformed ARP is ignored --------------------------------------- */
  arp_msg(2u, g_mac_b, NET_IP(192, 168, 1, 70), g_our_mac, ip_ours);
  net_arp_input(g_msg, 20u);
  ok(lookup(NET_IP(192, 168, 1, 70), mac) == 0u, "short ARP payload is dropped");
  arp_msg(3u, g_mac_b, NET_IP(192, 168, 1, 71), g_our_mac, ip_ours);
  net_arp_input(g_msg, sizeof(g_msg));
  ok(lookup(NET_IP(192, 168, 1, 71), mac) == 0u, "unknown ARP opcode is dropped");
  arp_msg(2u, g_mac_b, NET_IP(192, 168, 1, 72), g_our_mac, ip_ours);
  g_msg[4] = 8u; /* hardware length 8: not Ethernet */
  net_arp_input(g_msg, sizeof(g_msg));
  ok(lookup(NET_IP(192, 168, 1, 72), mac) == 0u,
     "non-Ethernet ARP payload is dropped");

  /* ---- §8 we answer a request for our address ---------------------------- */
  {
    UINT8 tha[6] = {0, 0, 0, 0, 0, 0};

    reset_frames();
    arp_msg(1u, g_mac_b, ip_peer, tha, ip_ours);
    net_arp_input(g_msg, sizeof(g_msg));
    ok(g_fcount == 1u, "request for our address produces exactly one frame");
    if (g_fcount >= 1u) {
      const UINT8 *f = g_frame[0];
      UINT16       op = (UINT16)((f[20] << 8) | f[21]);

      ok(g_flen[0] == 42u, "reply is a bare 42 byte ARP frame");
      ok(mac_eq(f, g_mac_b), "reply is unicast to the asker");
      ok(mac_eq(f + 6, g_our_mac), "reply source is our MAC");
      ok(f[12] == 0x08u && f[13] == 0x06u, "reply ethertype is ARP");
      ok(op == 2u, "reply operation is 2");
      ok(mac_eq(f + 22, g_our_mac), "sender hardware address is ours");
      ok(memcmp(f + 28, &ip_ours, 4) == 0, "sender address is our IP");
      ok(mac_eq(f + 32, g_mac_b), "target hardware address is the asker");
      ok(memcmp(f + 38, &ip_peer, 4) == 0, "target address is the asker's IP");
    }
    ok(lookup(ip_peer, mac) == 1u && mac_eq(mac, g_mac_b),
       "request that names us also teaches the sender");
    ok(log_has("arp reply sent to") == 1,
       "the answered request shows up in the boot log");
  }

  /* ---- §9 a request for another host is neither answered nor learned ----- */
  reset_frames();
  arp_msg(1u, g_mac_a, NET_IP(192, 168, 1, 80), g_zero_mac,
          NET_IP(192, 168, 1, 81));
  net_arp_input(g_msg, sizeof(g_msg));
  ok(g_fcount == 0u, "request for another host is not answered");
  ok(lookup(NET_IP(192, 168, 1, 80), mac) == 0u,
     "request for another host is not cached");

  /* ---- §10 a request from a multicast MAC is not answered ---------------- */
  reset_frames();
  {
    static const UINT8 multicast[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x02};

    arp_msg(1u, multicast, NET_IP(192, 168, 1, 82), g_zero_mac, ip_ours);
    net_arp_input(g_msg, sizeof(g_msg));
    ok(g_fcount == 0u, "request from a multicast MAC is not answered");
  }

  /* ---- §11 a full table gives up the oldest mapping ---------------------- */
  {
    UINT32 k;
    UINT8  m[6];

    /* Start from an empty table through the public path: age everything out
     * with the tick, so the fill below lands in known slots. */
    g_ticks = 20000u;
    net_arp_tick();
    ok(lookup(ip_gw, m) == 0u, "aging out empties the cache");

    /* Fill all eight slots; the newest entry sits in slot 0, the oldest in the
     * last slot on purpose. */
    for (k = 0; k < ARP_SLOTS; k++) {
      UINT8 mack[6];

      memcpy(mack, g_mac_a, 6);
      mack[5] = (UINT8)(0x30u + k);
      g_ticks = (UINT64)(800u - 100u * k);
      feed(mack, NET_IP(10, 0, 0, (UINT8)(k + 1u)), ip_ours);
    }
    ok(lookup(NET_IP(10, 0, 0, 8), m) == 1u, "eighth entry is cached");
    /* Ninth distinct address: the oldest (10.0.0.8, learned first at tick 800
     * while it is now the last slot) has to go, not slot 0. */
    g_ticks = 900u;
    feed(g_mac_b, NET_IP(10, 0, 0, 9), ip_ours);
    ok(lookup(NET_IP(10, 0, 0, 9), m) == 1u, "ninth entry is cached");
    ok(lookup(NET_IP(10, 0, 0, 1), m) == 1u,
       "the freshest entry survives eviction");
    ok(lookup(NET_IP(10, 0, 0, 8), m) == 0u,
       "the oldest entry is the one evicted");
  }

  /* ---- §12 a peer that changes its MAC is picked up --------------------- */
  g_ticks = 1000u;
  feed(g_mac_b, ip_gw, ip_ours);
  ok(lookup(ip_gw, mac) == 1u && mac_eq(mac, g_mac_b),
     "a new MAC for a known address replaces the old one");

  /* ---- §13 the send path re-resolves instead of using a dead mapping ----- */
  {
    UINT8 payload[4] = {8, 0, 0, 0};

    g_ticks = 9000u; /* everything above is stale now */
    reset_frames();
    ok(net_send_ip(ip_gw, IP_ICMP, payload, sizeof(payload)) == -2,
       "send to an expired mapping reports the ARP miss");
    ok(g_fcount == 1u, "exactly one ARP request goes out");
    if (g_fcount >= 1u) {
      const UINT8 *f = g_frame[0];
      UINT16       op = (UINT16)((f[20] << 8) | f[21]);

      ok(memcmp(f, "\xFF\xFF\xFF\xFF\xFF\xFF", 6) == 0,
         "the request is broadcast");
      ok(op == 1u, "the frame is an ARP request");
      ok(memcmp(f + 38, &ip_gw, 4) == 0,
         "the request asks for the address that just expired");
    }
  }

  /* ---- §14 a healthy mapping is used for the frame ----------------------- */
  g_ticks = 9100u;
  feed(g_mac_a, ip_gw, ip_ours);
  reset_frames();
  ok(net_send_ip(ip_gw, IP_ICMP, (const UINT8 *)"abcd", 4) == 0,
     "send to a fresh mapping succeeds");
  ok(g_fcount == 1u, "one frame leaves the stack");
  if (g_fcount >= 1u) {
    const UINT8 *f = g_frame[0];

    ok(mac_eq(f, g_mac_a), "frame is sent to the cached MAC");
    ok(mac_eq(f + 6, g_our_mac), "frame is sourced from our MAC");
    ok(f[12] == 0x08u && f[13] == 0x00u, "frame ethertype is IPv4");
    ok(g_flen[0] == 14u + 20u + 4u, "frame carries the 20 byte IP header");
  }

  /* ---- §15 the tick sweeps an idle entry --------------------------------- */
  g_ticks = 12900u; /* 3800 ticks after the last learn */
  reset_frames();
  net_arp_tick();
  ok(lookup(ip_gw, mac) == 0u, "the tick expires an idle mapping");

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return (g_fails == 0u) ? 0 : 1;
}
