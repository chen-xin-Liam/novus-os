/* Host regression for the network diagnostics added in batch 715:
 * ARP snapshot/flush/counters, routing table rebuild, longest-prefix lookup,
 * next-hop route cache hits/expiry/eviction/flush and the sysinfo wire ABI.
 *
 * Includes the real drivers/net/net.c and drives it through a fake device,
 * exactly like scripts/arp-selftest.c.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net.c"
#include "../kernel/sysinfo.h"

/* The on-wire diagnostic reply and record layouts are cross-language: the
 * Rust client mirrors these sizes and field offsets. */
_Static_assert(sizeof(sysinfo_netdiag_req_t) == 8u, "netdiag req 8 bytes");
_Static_assert(sizeof(sysinfo_netdiag_arp_t) == 40u, "arp rec 40 bytes");
_Static_assert(sizeof(sysinfo_netdiag_route_t) == 40u, "route rec 40 bytes");
_Static_assert(sizeof(sysinfo_netdiag_rsp_t) == 128u, "netdiag rsp 128 bytes");
_Static_assert(sizeof(sysinfo_netdiag_stats_t) == 72u, "netdiag stats 72 bytes");

/* ---- host stubs ---------------------------------------------------------- */

static UINT64 g_ticks;

UINT64 sched_ticks(void) { return g_ticks; }

static char   g_log[2048];
static UINT32 g_loglen;

void kputs(const char *s) {
  while (*s != '\0' && g_loglen + 1u < sizeof(g_log)) {
    g_log[g_loglen++] = *s++;
  }
  g_log[g_loglen] = '\0';
}

void kputs_hex(UINT64 v) { (void)v; }
void kputs_dec(UINT64 v) { (void)v; }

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

static UINT8 g_msg[28];

static void arp_msg(UINT16 op, const UINT8 *sha, UINT32 spa, const UINT8 *tha,
                    UINT32 tpa) {
  memset(g_msg, 0, sizeof(g_msg));
  g_msg[0] = 0x00; g_msg[1] = 0x01;
  g_msg[2] = 0x08; g_msg[3] = 0x00;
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

static int find_arp(const net_arp_info_t *a, UINT32 n, UINT32 ip,
                    net_arp_info_t *out) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    if (a[i].ip == ip) {
      if (out != 0) {
        *out = a[i];
      }
      return 1;
    }
  }
  return 0;
}

static int find_route(const net_route_info_t *r, UINT32 n, UINT32 dest,
                      net_route_info_t *out) {
  UINT32 i;

  for (i = 0; i < n; i++) {
    if (r[i].dest == dest) {
      if (out != 0) {
        *out = r[i];
      }
      return 1;
    }
  }
  return 0;
}

int main(void) {
  netdev_t dev;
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

  ip_ours = NET_IP(192, 168, 1, 10);
  ip_gw = NET_IP(192, 168, 1, 1);
  ip_peer = NET_IP(192, 168, 1, 20);
  g_ticks = 0;
  net_dhcp_apply(ip_ours, NET_IP(255, 255, 255, 0), ip_gw);
  reset_frames();

  /* ---- §1 routing table built from the DHCP lease ------------------------- */
  {
    net_route_info_t r[NET_ROUTE_MAX];
    net_route_info_t connected;
    net_route_info_t def;
    UINT32 n;

    n = net_route_snapshot(r, NET_ROUTE_MAX);
    ok(n == 2u, "route table has connected + default after DHCP apply");
    ok(find_route(r, n, NET_IP(192, 168, 1, 0), &connected) == 1,
       "connected route for the leased subnet is present");
    ok(connected.mask == NET_IP(255, 255, 255, 0), "connected route mask is /24");
    ok(connected.gateway == 0u, "connected route has no gateway");
    ok(connected.metric == 0u, "connected route metric is 0");
    ok((connected.flags & (NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_CONNECTED)) ==
           (NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_CONNECTED),
       "connected route flags are UP|CONNECTED");
    ok(connected.prefix == 24u, "connected route prefix length is 24");
    ok(strcmp(connected.iface, "fake0") == 0, "connected route names the interface");
    ok(find_route(r, n, 0u, &def) == 1, "default route is present");
    ok(def.mask == 0u && def.gateway == ip_gw, "default route uses the gateway");
    ok((def.flags & (NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_DEFAULT)) ==
           (NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_DEFAULT),
       "default route flags are UP|DEFAULT");
    ok(def.metric == 100u, "default route metric is 100");
    ok(def.prefix == 0u, "default route prefix length is 0");
  }

  /* ---- §2 next-hop lookup: on-link direct, off-link via gateway ----------- */
  {
    UINT32 hop;

    ok(net_route_lookup(ip_peer) == ip_peer,
       "on-link destination resolves directly to itself");
    hop = net_route_lookup(ip_peer);
    ok(hop == ip_peer, "second on-link lookup uses the cached decision");

    ok(net_route_lookup(NET_IP(8, 8, 8, 8)) == ip_gw,
       "off-link destination resolves to the default gateway");
    ok(net_route_lookup(NET_IP(8, 8, 8, 8)) == ip_gw,
       "second off-link lookup uses the cached gateway");
    ok(net_route_lookup(NET_IP(192, 168, 1, 77)) == NET_IP(192, 168, 1, 77),
       "other on-link host also bypasses the gateway");
  }

  /* ---- §3 route cache snapshot and hit/miss counters --------------------- */
  {
    net_route_info_t c[NET_ROUTE_CACHE_SLOTS];
    net_route_info_t e;
    net_diag_stats_t st;
    UINT32 n;

    n = net_route_cache_snapshot(c, NET_ROUTE_CACHE_SLOTS);
    ok(n == 3u, "three distinct destinations created three cache entries");
    ok(find_route(c, n, ip_peer, &e) == 1, "cache contains the on-link host");
    ok(e.gateway == ip_peer, "cached on-link next hop is the destination");
    ok(e.prefix == 24u && e.mask == NET_IP(255, 255, 255, 0),
       "on-link cache entry records the connected route /24");
    ok((e.flags & NET_ROUTE_FLAG_CACHE) != 0, "cache entry is flagged CACHE");
    ok(strcmp(e.iface, "fake0") == 0, "cache entry carries the interface name");
    ok(e.hits >= 1u, "on-link cache entry counted its hit");

    ok(find_route(c, n, NET_IP(8, 8, 8, 8), &e) == 1,
       "cache contains the external destination");
    ok(e.gateway == ip_gw, "external cache entry stores the resolved gateway");
    ok(e.mask == 0u && e.prefix == 0u,
       "external cache entry came from the default route");
    ok((e.flags & NET_ROUTE_FLAG_CACHE) != 0 &&
           (e.flags & NET_ROUTE_FLAG_DEFAULT) != 0,
       "external cache entry keeps DEFAULT and CACHE flags");
    ok(e.hits >= 1u, "external cache entry counted its hit");

    net_diag_stats(&st);
    ok(st.route_entries == 2u, "stats route_entries matches table size");
    ok(st.route_capacity == NET_ROUTE_MAX, "stats route_capacity matches max");
    ok(st.route_cache_capacity == NET_ROUTE_CACHE_SLOTS,
       "stats route_cache_capacity matches max");
    ok(st.route_cache_entries == n, "stats route_cache_entries matches snapshot");
    ok(st.route_hits >= 2u, "stats route_hits counts cached lookups");
    ok(st.route_misses >= 3u, "stats route_misses counts first lookups");
    ok(st.route_rebuilds >= 1u, "stats route_rebuilds counts DHCP rebuild");
  }

  /* ---- §4 cache expiry after 30 seconds ---------------------------------- */
  {
    net_diag_stats_t st;
    UINT32 misses0;

    net_diag_stats(&st);
    misses0 = st.route_misses;
    g_ticks = 3100u;
    ok(net_route_cache_snapshot(0, 0) == 0u,
       "route cache entries expire after 30 seconds");
    net_diag_stats(&st);
    ok(st.route_cache_entries == 0u, "stats show the expired cache is empty");
    ok(net_route_lookup(ip_peer) == ip_peer,
       "lookup after expiry still resolves the direct next hop");
    net_diag_stats(&st);
    ok(st.route_misses > misses0, "post-expiry lookup is counted as a miss");
    ok(net_route_cache_snapshot(0, 0) == 1u,
       "post-expiry lookup repopulates the cache");
  }

  /* ---- §5 route cache flush removes entries, keeps the table -------------- */
  {
    net_diag_stats_t st;
    net_route_info_t r[NET_ROUTE_MAX];
    UINT32 cleared;
    UINT32 flushes0;

    net_diag_stats(&st);
    flushes0 = st.route_flushes;
    (void)net_route_lookup(NET_IP(1, 1, 1, 1));
    ok(net_route_cache_snapshot(0, 0) == 2u, "cache has two entries before flush");
    cleared = net_route_flush();
    ok(cleared == 2u, "net_route_flush returns the number of cleared entries");
    ok(net_route_cache_snapshot(0, 0) == 0u, "cache is empty after flush");
    ok(net_route_snapshot(r, NET_ROUTE_MAX) == 2u,
       "flushing the cache keeps the routing table intact");
    net_diag_stats(&st);
    ok(st.route_flushes == flushes0 + 1u, "flush counter increments");
    ok(st.route_cache_entries == 0u, "stats reflect the empty cache");
    ok(net_route_flush() == 0u, "flushing an empty cache returns zero");
    ok(net_route_lookup(NET_IP(1, 1, 1, 1)) == ip_gw,
       "lookup after flush resolves through the gateway again");
    ok(net_route_cache_snapshot(0, 0) == 1u,
       "lookup after flush recreates one cache entry");
  }

  /* ---- §6 full cache evicts the oldest decision --------------------------- */
  {
    net_route_info_t c[NET_ROUTE_CACHE_SLOTS];
    UINT32 i;
    UINT32 n;

    net_route_flush();
    g_ticks = 5000u;
    for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
      g_ticks = 5000u + (UINT64)i * 100u;
      ok(net_route_lookup(NET_IP(9, 9, 9, (UINT8)(i + 1u))) == ip_gw,
         "external destination resolves before cache is full");
    }
    ok(net_route_cache_snapshot(0, 0) == NET_ROUTE_CACHE_SLOTS,
       "cache holds exactly its capacity");
    g_ticks = 6000u;
    ok(net_route_lookup(NET_IP(9, 9, 9, 99)) == ip_gw,
       "ninth external destination still resolves");
    n = net_route_cache_snapshot(c, NET_ROUTE_CACHE_SLOTS);
    ok(n == NET_ROUTE_CACHE_SLOTS, "cache stays at capacity after ninth lookup");
    ok(find_route(c, n, NET_IP(9, 9, 9, 1), 0) == 0,
       "the oldest cache decision was evicted");
    ok(find_route(c, n, NET_IP(9, 9, 9, 99), 0) == 1,
       "the newest cache decision is present");
    ok(find_route(c, n, NET_IP(9, 9, 9, 2), 0) == 1,
       "the second-oldest decision survived eviction");
  }

  /* ---- §7 config change rebuilds the table and drops stale cache ---------- */
  {
    net_route_info_t r[NET_ROUTE_MAX];
    net_route_info_t connected;
    net_diag_stats_t st0;
    net_diag_stats_t st1;
    UINT32 n;

    net_diag_stats(&st0);
    g_ticks = 7000u;
    net_dhcp_apply(NET_IP(10, 0, 2, 15), NET_IP(255, 255, 255, 0),
                   NET_IP(10, 0, 2, 2));
    reset_frames();
    n = net_route_snapshot(r, NET_ROUTE_MAX);
    ok(n == 2u, "route table rebuilt after lease change");
    ok(find_route(r, n, NET_IP(10, 0, 2, 0), &connected) == 1,
       "new connected subnet route is installed");
    ok(connected.prefix == 24u && connected.gateway == 0u,
       "new connected route is /24 and direct");
    ok(net_route_lookup(NET_IP(10, 0, 2, 99)) == NET_IP(10, 0, 2, 99),
       "new on-link destination resolves directly");
    ok(net_route_lookup(NET_IP(1, 1, 1, 1)) == NET_IP(10, 0, 2, 2),
       "new default gateway is used for off-link traffic");
    ok(net_route_cache_snapshot(0, 0) == 2u,
       "new route decisions populate the cache");
    net_diag_stats(&st1);
    ok(st1.route_rebuilds >= st0.route_rebuilds + 1u,
       "route rebuild counter increments on DHCP apply");
    ok(st1.route_generation > st0.route_generation,
       "route generation increments on DHCP apply");
  }

  /* ---- §8 DHCP release empties the route table ---------------------------- */
  {
    net_diag_stats_t st;

    g_ticks = 7200u;
    net_dhcp_release();
    ok(net_route_snapshot(0, 0) == 0u, "DHCP release removes the routes");
    ok(net_route_cache_snapshot(0, 0) == 0u,
       "DHCP release clears the route cache");
    ok(net_route_lookup(ip_peer) == ip_peer,
       "lookup with no route falls back to direct delivery");
    net_diag_stats(&st);
    ok(st.route_entries == 0u, "stats report an empty routing table");
    /* restore an address for the ARP tests below */
    net_dhcp_apply(ip_ours, NET_IP(255, 255, 255, 0), ip_gw);
    reset_frames();
  }

  /* ---- §9 ARP snapshot: IP/MAC/flags/age/TTL/hits ------------------------ */
  {
    net_arp_info_t a[NET_ARP_SLOTS];
    net_arp_info_t e;
    UINT32 n;
    UINT8  m[6];

    net_arp_flush();
    g_ticks = 10000u;
    feed(g_mac_a, ip_gw, ip_ours);
    g_ticks = 10400u;
    feed(g_mac_b, ip_peer, ip_ours);
    g_ticks = 11000u;
    ok(net_arp_lookup(ip_gw, m) == 1u && mac_eq(m, g_mac_a),
       "lookup after learning returns the cached gateway MAC");

    n = net_arp_snapshot(a, NET_ARP_SLOTS);
    ok(n == 2u, "ARP snapshot reports both learned entries");
    ok(find_arp(a, n, ip_gw, &e) == 1, "ARP snapshot includes the gateway");
    ok(mac_eq(e.mac, g_mac_a), "gateway entry MAC matches the reply");
    ok((e.flags & NET_ARP_FLAG_VALID) != 0, "gateway entry is flagged VALID");
    ok((e.flags & NET_ARP_FLAG_GATEWAY) != 0, "gateway entry is flagged GATEWAY");
    ok(e.age_ms == 10000u, "gateway age is 1000 ticks = 10 seconds");
    ok(e.ttl_ms == NET_ARP_TTL_MS, "gateway TTL is reported as 30 seconds");
    ok(e.hits == 1u, "gateway hit counter includes the lookup");
    ok(e.slot < NET_ARP_SLOTS, "gateway slot index is within the table");

    ok(find_arp(a, n, ip_peer, &e) == 1, "ARP snapshot includes the peer");
    ok(mac_eq(e.mac, g_mac_b), "peer entry MAC matches the reply");
    ok((e.flags & NET_ARP_FLAG_GATEWAY) == 0, "peer is not marked as gateway");
    ok(e.age_ms == 6000u, "peer age is 600 ticks = 6 seconds");
    ok(e.hits == 0u, "untouched peer still reports zero hits");

    ok(net_arp_snapshot(0, 0) == 2u, "null snapshot is a pure count");
    ok(net_arp_snapshot(a, 1u) == 2u,
       "limited snapshot still reports the full entry count");
  }

  /* ---- §10 ARP snapshot skips expired entries and counts expiry ----------- */
  {
    net_arp_info_t a[NET_ARP_SLOTS];
    net_diag_stats_t st0;
    net_diag_stats_t st1;
    net_arp_info_t e;

    net_diag_stats(&st0);
    /* gateway learned at tick 10000; peer at tick 10400. At tick 13400 the
     * gateway is 3400 ticks old (expired) while the peer is 3000 (still live). */
    g_ticks = 13400u;
    ok(net_arp_snapshot(a, NET_ARP_SLOTS) == 1u,
       "snapshot hides the expired gateway entry");
    ok(find_arp(a, 1u, ip_peer, &e) == 1, "live peer remains visible");
    ok(find_arp(a, 1u, ip_gw, 0) == 0, "expired gateway is not listed");
    net_diag_stats(&st1);
    ok(st1.arp_expired > st0.arp_expired, "expiry counter increments");
    ok(st1.arp_entries == 1u, "live ARP entry count is updated");
  }

  /* ---- §11 ARP flush clears entries and logs/counts it -------------------- */
  {
    net_arp_info_t a[NET_ARP_SLOTS];
    net_diag_stats_t st0;
    net_diag_stats_t st1;
    UINT32 cleared;
    UINT8  m[6];

    g_ticks = 14000u;
    feed(g_mac_a, ip_gw, ip_ours);
    feed(g_mac_b, ip_peer, ip_ours);
    ok(net_arp_snapshot(a, NET_ARP_SLOTS) == 2u, "two live ARP entries before flush");
    net_diag_stats(&st0);
    cleared = net_arp_flush();
    ok(cleared == 2u, "net_arp_flush returns two cleared entries");
    ok(net_arp_snapshot(a, NET_ARP_SLOTS) == 0u, "ARP table is empty after flush");
    ok(net_arp_lookup(ip_gw, m) == 0u, "lookup after flush is a miss");
    net_diag_stats(&st1);
    ok(st1.arp_entries == 0u, "stats ARP entries is zero after flush");
    ok(st1.arp_flushes == st0.arp_flushes + 1u, "ARP flush counter increments");
    ok(net_arp_flush() == 0u, "flushing an empty ARP table returns zero");
  }

  /* ---- §12 ARP eviction/reset counters and table capacity ---------------- */
  {
    net_arp_info_t a[NET_ARP_SLOTS];
    net_diag_stats_t st0;
    net_diag_stats_t st1;
    UINT32 i;
    UINT8  m[6];

    net_arp_flush();
    net_diag_stats(&st0);
    /* Fill all eight slots, then one more to force an eviction. */
    for (i = 0; i < NET_ARP_SLOTS; i++) {
      UINT8 mk[6];

      memcpy(mk, g_mac_a, 6);
      mk[5] = (UINT8)(0x40u + i);
      g_ticks = 20000u + (UINT64)i * 10u;
      feed(mk, NET_IP(10, 0, 1, (UINT8)(i + 1u)), ip_ours);
    }
    ok(net_arp_snapshot(a, NET_ARP_SLOTS) == NET_ARP_SLOTS,
       "ARP cache fills to capacity");
    g_ticks = 20100u;
    feed(g_mac_b, NET_IP(10, 0, 1, 99), ip_ours);
    ok(net_arp_snapshot(a, NET_ARP_SLOTS) == NET_ARP_SLOTS,
       "ninth ARP entry keeps the table at capacity");
    ok(net_arp_lookup(NET_IP(10, 0, 1, 1), m) == 0u,
       "oldest ARP entry was evicted");
    ok(net_arp_lookup(NET_IP(10, 0, 1, 99), m) == 1u && mac_eq(m, g_mac_b),
       "newest ARP entry is usable after eviction");
    net_diag_stats(&st1);
    ok(st1.arp_evictions > st0.arp_evictions, "ARP eviction counter increments");
    ok(st1.arp_capacity == NET_ARP_SLOTS, "stats ARP capacity is 8");
    ok(st1.arp_learns >= st0.arp_learns + 9u, "ARP learn counter counts replies");

    /* A fresh mapping replaces the old MAC and resets its hit count. */
    g_ticks = 20200u;
    feed(g_mac_a, NET_IP(10, 0, 1, 99), ip_ours);
    ok(net_arp_lookup(NET_IP(10, 0, 1, 99), m) == 1u && mac_eq(m, g_mac_a),
       "re-learned address uses the new MAC");
    net_arp_snapshot(a, NET_ARP_SLOTS);
    ok(find_arp(a, NET_ARP_SLOTS, NET_IP(10, 0, 1, 99), 0) == 1,
       "re-learned address appears once in the snapshot");
  }

  /* ---- §13 end-to-end send path still uses the cache + route lookup ------- */
  {
    UINT8 payload[4] = {8, 0, 0, 0};

    net_arp_flush();
    net_route_flush();
    g_ticks = 30000u;
    reset_frames();
    ok(net_send_ip(NET_IP(8, 8, 8, 8), IP_ICMP, payload, sizeof(payload)) == -2,
       "send to an unresolved gateway reports the ARP miss");
    ok(g_fcount == 1u, "an ARP request for the gateway was emitted");
    if (g_fcount >= 1u) {
      const UINT8 *f = g_frame[0];
      UINT16       op = (UINT16)((f[20] << 8) | f[21]);

      ok(op == 1u, "miss emitted an ARP request");
      ok(memcmp(f + 38, &ip_gw, 4) == 0,
         "off-link send ARPs for the default gateway, not the destination");
    }
    feed(g_mac_a, ip_gw, ip_ours);
    g_ticks = 30100u;
    reset_frames();
    ok(net_send_ip(NET_IP(8, 8, 8, 8), IP_ICMP, payload, sizeof(payload)) == 0,
       "send succeeds after the gateway answer arrives");
    ok(g_fcount == 1u, "one frame was emitted after resolution");
    if (g_fcount >= 1u) {
      ok(mac_eq(g_frame[0], g_mac_a),
         "off-link frame is addressed to the gateway MAC");
    }
    ok(net_route_cache_snapshot(0, 0) == 1u,
       "route lookup after ARP resolution used/created the next-hop cache");
  }

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return (g_fails == 0u) ? 0 : 1;
}
