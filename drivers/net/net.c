/**
 * Novus OS - network core: devices, framing, ARP, IPv4, ICMP (M10).
 */

#include "kernel.h"
#include "pmm.h"
#include "sched.h"
#include "pci.h"
#include "net.h"
#include "net_http3.h"

#if CONFIG_NOVUS_NET

#define ETH_HDR   14u
#define ETH_ARP   0x0608u /* 0x0806 on the wire, read little endian */
#define ETH_IPV4  0x0008u /* 0x0800 */
#define IP_ICMP   1u
#define IP_UDP    17u
#define IP_TCP    6u

#define NET_FRAME_MAX 1560u

static netdev_t  g_devs[NET_MAX_DEVS];
static int       g_ndev;
static netdev_t *g_active;
static net_cfg_t g_cfg;
static UINT8     g_dhcp_state;
static UINT32    g_dhcp_since;
static UINT8     g_rx[NET_FRAME_MAX];
static UINT8     g_tx[NET_FRAME_MAX];

/* ---- helpers ---------------------------------------------------------- */

static void put16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static UINT16 get16(const UINT8 *p) {
  return (UINT16)(((UINT16)p[0] << 8) | p[1]);
}

/* Wire order <-> UINT32 (our address type is "bytes in memory order"). */
static UINT32 ip_from_wire(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static void ip_to_wire(UINT8 *p, UINT32 ip) {
  p[0] = (UINT8)ip;
  p[1] = (UINT8)(ip >> 8);
  p[2] = (UINT8)(ip >> 16);
  p[3] = (UINT8)(ip >> 24);
}

static UINT16 csum(const UINT8 *p, UINT32 len) {
  UINT32 sum = 0;
  UINT32 i;

  for (i = 0; i + 1u < len; i += 2u) {
    sum += ((UINT32)p[i] << 8) | p[i + 1u];
  }
  if ((len & 1u) != 0u) {
    sum += (UINT32)p[len - 1u] << 8;
  }
  while ((sum >> 16) != 0u) {
    sum = (sum & 0xFFFFu) + (sum >> 16);
  }
  return (UINT16)(~sum & 0xFFFFu);
}

/* ---- device registry -------------------------------------------------- */

int net_count(void) { return g_ndev; }

netdev_t *net_dev(int i) {
  return (i >= 0 && i < g_ndev) ? &g_devs[i] : 0;
}

netdev_t *net_active(void) { return g_active; }

void net_io_stats(UINT64 *rx_bytes, UINT64 *tx_bytes) {
  UINT32 i;
  UINT32 n = (g_ndev > 0) ? (UINT32)g_ndev : 0u;
  UINT64 rx = 0;
  UINT64 tx = 0;

  for (i = 0; i < n; i++) {
    rx += g_devs[i].rx_bytes;
    tx += g_devs[i].tx_bytes;
  }
  if (rx_bytes != (UINT64 *)0) {
    *rx_bytes = rx;
  }
  if (tx_bytes != (UINT64 *)0) {
    *tx_bytes = tx;
  }
}

const net_cfg_t *net_cfg(void) { return &g_cfg; }

UINT8 net_dhcp_state(void) { return g_dhcp_state; }

UINT32 net_dhcp_leased_ms(void) {
  return (g_dhcp_state == NET_DHCP_BOUND) ? (sched_ticks() - g_dhcp_since) * 10u
                                          : 0u;
}

const char *net_link_name(UINT8 link) {
  switch (link) {
  case NET_LINK_ETHER: return "以太网";
  case NET_LINK_FIBER: return "光纤/SFP";
  case NET_LINK_WIFI:  return "无线";
  default:             return "未知";
  }
}

const char *net_state_name(UINT8 state) {
  switch (state) {
  case NET_STATE_UP:    return "已连接";
  case NET_STATE_DOWN:  return "未连接";
  case NET_STATE_NODRV: return "无驱动";
  default:              return "未知";
  }
}

void net_register(netdev_t *d) {
  if (d == 0 || g_ndev >= NET_MAX_DEVS) {
    return;
  }
  g_devs[g_ndev++] = *d;
  if (g_active == 0 && d->state == NET_STATE_UP) {
    g_active = &g_devs[g_ndev - 1];
  }
}

int net_send_frame(const UINT8 *frame, UINT32 len) {
  if (g_active == 0 || g_active->send == 0) {
    return -1;
  }
  if (g_active->send(g_active, frame, len) != 0) {
    g_active->tx_err++;
    return -1;
  }
  g_active->tx_pkts++;
  g_active->tx_bytes += len;
  return 0;
}

/*
 * Device selection is intentionally centralized: protocol code always sends
 * through the first registered UP device rather than choosing a NIC itself.
 * The driver callback owns hardware submission; this layer accounts only
 * successful submissions and reports a failed callback as a TX error.
 */

/* ---- ARP -------------------------------------------------------------- */

/*
 * A mapping ages from the last packet that taught it to us, never from the
 * last time it was used. Refreshing the age on lookup made a busy entry
 * immortal - expiry only ever reached addresses nobody was talking to - so
 * when the MAC behind an address changed (router replaced or failed over, the
 * DHCP server handing that lease to another machine, a migrated VM) every
 * frame kept going to the old MAC and nothing re-resolved it. Only a reboot
 * recovered. Lookup now leaves the age alone, so a stale mapping dies on its
 * own and the next send re-ARPs.
 */
#define ARP_TTL_TICKS (NET_ARP_TTL_MS / 10u) /* 30 s at 100 Hz */
#define ARP_SLOTS     NET_ARP_SLOTS

typedef struct {
  UINT32 ip;
  UINT8  mac[6];
  UINT8  valid;
  UINT32 age;   /* tick of the last packet that taught us this mapping */
  UINT32 hits;  /* successful lookups since this mapping was learned */
} arp_entry_t;

static arp_entry_t      g_arp[ARP_SLOTS];
static net_diag_stats_t g_diag;
static UINT32      g_arp_log;
static UINT32      g_arp_req_log;  /* how many request lines were printed */
static UINT32      g_arp_exp_log;  /* how many expiry lines were printed */
static UINT32      g_arp_sent_log; /* how many reply lines were printed */

int net_arp_lookup(UINT32 ip, UINT8 *mac) {
  UINT32 now = sched_ticks();
  int    i;

  for (i = 0; i < ARP_SLOTS; i++) {
    if (!g_arp[i].valid || g_arp[i].ip != ip) {
      continue;
    }
    if ((now - g_arp[i].age) > ARP_TTL_TICKS) {
      /* Over-age but net_arp_tick() has not swept it yet: a miss, so expiry
       * does not depend on how promptly the tick runs. */
      g_arp[i].valid = 0;
      if (g_diag.arp_entries > 0u) {
        g_diag.arp_entries--;
      }
      g_diag.arp_expired++;
      continue;
    }
    if (mac != 0) {
      UINT32 k;
      for (k = 0; k < 6u; k++) {
        mac[k] = g_arp[i].mac[k];
      }
    }
    g_arp[i].hits++;
    g_diag.arp_hits++;
    return 1;
  }
  g_diag.arp_misses++;
  return 0;
}

void net_arp_request(UINT32 ip) {
  UINT8 *f = g_tx;
  UINT32 i;

  for (i = 0; i < 6u; i++) {
    f[i] = 0xFFu;  /* broadcast */
    f[6u + i] = g_active->mac[i];
  }
  put16(f + 12, 0x0806u);
  put16(f + 14, 1u);           /* ethernet */
  put16(f + 16, 0x0800u);      /* IPv4 */
  f[18] = 6u;
  f[19] = 4u;
  put16(f + 20, 1u);           /* request */
  for (i = 0; i < 6u; i++) {
    f[22u + i] = g_active->mac[i];
    f[32u + i] = 0u;
  }
  ip_to_wire(f + 28, g_cfg.ip);
  ip_to_wire(f + 38, ip);
  /* A dead ARP path is indistinguishable from a dead peer unless both sides
   * of the exchange are logged, so the request is traced too. */
  if (g_arp_req_log < 8u) {
    g_arp_req_log++;
    kputs("[NET] arp request for ");
    kputs_hex(ip);
    kputs("\n");
  }
  (void)net_send_frame(f, 42u);
}

/* Slot to give up when every entry is live: the oldest mapping, not blindly
 * slot 0 (taken from the wire most often, so it was usually fresh). */
static int arp_evict_slot(void) {
  UINT32 now = sched_ticks();
  int    worst = 0;
  int    i;

  for (i = 1; i < ARP_SLOTS; i++) {
    if ((now - g_arp[i].age) > (now - g_arp[worst].age)) {
      worst = i;
    }
  }
  return worst;
}

static void arp_learn(UINT32 ip, const UINT8 *mac, UINT8 from_reply) {
  int slot = -1;
  int i;

  for (i = 0; i < ARP_SLOTS; i++) {
    if (g_arp[i].valid && g_arp[i].ip == ip) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    for (i = 0; i < ARP_SLOTS; i++) {
      if (!g_arp[i].valid) {
        slot = i;
        break;
      }
    }
  }
  if (slot < 0) {
    slot = arp_evict_slot();
    g_diag.arp_evictions++;
  }
  if (g_arp_log < 6u) {
    g_arp_log++;
    kputs(from_reply ? "[NET] arp reply for " : "[NET] arp request from ");
    kputs_hex(ip);
    kputs("\n");
  }
  if (!g_arp[slot].valid) {
    g_diag.arp_entries++;
  }
  g_diag.arp_learns++;
  g_arp[slot].ip = ip;
  g_arp[slot].valid = 1;
  g_arp[slot].age = sched_ticks();
  g_arp[slot].hits = 0;
  for (i = 0; i < 6; i++) {
    g_arp[slot].mac[i] = mac[i];
  }
}

/*
 * Answer a request aimed at this host. Without this nothing on the wire could
 * learn our MAC, so no peer could reach this machine first: inbound ping, an
 * inbound TCP connect or a server running here all failed with the peer's own
 * ARP going unanswered, while outbound traffic (which resolves the peer) was
 * fine. The reply is unicast to the asker, as RFC 826 asks.
 */
static void arp_respond(const UINT8 *peer_mac, UINT32 peer_ip) {
  UINT8 *f = g_tx;
  UINT32 i;

  if (g_active == 0) {
    return;
  }
  for (i = 0; i < 6u; i++) {
    f[i] = peer_mac[i];            /* destination: the asker */
    f[6u + i] = g_active->mac[i];  /* our source address */
    f[22u + i] = g_active->mac[i]; /* sender hardware address */
    f[32u + i] = peer_mac[i];      /* target hardware address */
  }
  put16(f + 12, 0x0806u);
  put16(f + 14, 1u);   /* ethernet */
  put16(f + 16, 0x0800u); /* IPv4 */
  f[18] = 6u;
  f[19] = 4u;
  put16(f + 20, 2u); /* reply */
  ip_to_wire(f + 28, g_cfg.ip);
  ip_to_wire(f + 38, peer_ip);
  if (g_arp_sent_log < 8u) {
    g_arp_sent_log++;
    kputs("[NET] arp reply sent to ");
    kputs_hex(peer_ip);
    kputs("\n");
  }
  (void)net_send_frame(f, 42u);
}

void net_arp_input(const UINT8 *p, UINT32 len) {
  UINT16 op;
  UINT32 spa;
  UINT32 tpa;
  UINT8  sha[6];
  int    i;

  /* `p` points at the ARP payload, not the frame: 28 bytes for IPv4 over
   * Ethernet. Operation is at 6, sender MAC at 8, sender IP at 14, target IP
   * at 24. */
  if (len < 28u) {
    return;
  }
  /* Ethernet + IPv4 with 6/4 byte addresses is the only shape this stack
   * speaks; another link layer must not be cached as if it were Ethernet. */
  if (get16(p) != 1u || get16(p + 2) != 0x0800u || p[4] != 6u || p[5] != 4u) {
    return;
  }
  op = get16(p + 6);
  if (op != 1u && op != 2u) {
    return;
  }
  for (i = 0; i < 6; i++) {
    sha[i] = p[8u + i];
  }
  spa = ip_from_wire(p + 14);
  tpa = ip_from_wire(p + 24);

  /* A sender whose MAC has the group bit set (broadcast/multicast) cannot own
   * a unicast address; neither can the zero/broadcast address itself, and our
   * own address arriving as a sender means the wire is claiming a conflict -
   * do not let any of those into the cache. */
  if ((sha[0] & 1u) != 0u || spa == 0u || spa == 0xFFFFFFFFu ||
      spa == g_cfg.ip) {
    return;
  }
  if (op == 2u) {
    /* Some other host's answer. Explaining our table from it is exactly how a
     * shared LAN redirects our traffic to a MAC that never owned the address;
     * a broadcast answer (some routers send those) is still ours to take. */
    if (tpa != g_cfg.ip && tpa != 0xFFFFFFFFu) {
      return;
    }
  } else {
    if (g_cfg.ip == 0u || tpa != g_cfg.ip) {
      return; /* a request for another host: nothing to answer or learn */
    }
    arp_respond(sha, spa);
  }
  /* Requests teach us as well (RFC 826): a peer that changed its MAC
   * announces itself the next time it asks for us. */
  arp_learn(spa, sha, (UINT8)(op == 2u));
}

void net_arp_tick(void) {
  UINT32 now = sched_ticks();
  int    i;

  for (i = 0; i < ARP_SLOTS; i++) {
    if (g_arp[i].valid && (now - g_arp[i].age) > ARP_TTL_TICKS) { /* 30 s */
      if (g_arp_exp_log < 8u) {
        g_arp_exp_log++;
        kputs("[NET] arp expire ");
        kputs_hex(g_arp[i].ip);
        kputs("\n");
      }
      g_arp[i].valid = 0;
      if (g_diag.arp_entries > 0u) {
        g_diag.arp_entries--;
      }
      g_diag.arp_expired++;
    }
  }
}

UINT32 net_arp_snapshot(net_arp_info_t *out, UINT32 max) {
  UINT32 now = sched_ticks();
  UINT32 count = 0;
  int    i;

  for (i = 0; i < ARP_SLOTS; i++) {
    UINT32 age;
    net_arp_info_t *e;

    if (!g_arp[i].valid) {
      continue;
    }
    age = now - g_arp[i].age;
    if (age > ARP_TTL_TICKS) {
      g_arp[i].valid = 0;
      if (g_diag.arp_entries > 0u) {
        g_diag.arp_entries--;
      }
      g_diag.arp_expired++;
      continue;
    }
    if (out != 0 && count < max) {
      UINT32 k;

      e = &out[count];
      e->ip = g_arp[i].ip;
      for (k = 0; k < 6u; k++) {
        e->mac[k] = g_arp[i].mac[k];
      }
      e->flags = NET_ARP_FLAG_VALID;
      if (g_cfg.gw != 0u && g_arp[i].ip == g_cfg.gw) {
        e->flags |= NET_ARP_FLAG_GATEWAY;
      }
      e->pad = 0;
      e->age_ms = age * 10u;
      e->ttl_ms = ARP_TTL_TICKS * 10u;
      e->hits = g_arp[i].hits;
      e->slot = (UINT32)i;
    }
    count++;
  }
  return count;
}

UINT32 net_arp_flush(void) {
  UINT32 cleared = 0;
  int    i;

  for (i = 0; i < ARP_SLOTS; i++) {
    if (g_arp[i].valid) {
      g_arp[i].valid = 0;
      g_arp[i].hits = 0;
      cleared++;
    }
  }
  if (g_diag.arp_entries >= cleared) {
    g_diag.arp_entries -= cleared;
  } else {
    g_diag.arp_entries = 0;
  }
  g_diag.arp_flushes++;
  if (cleared != 0u) {
    kputs("[NET] arp cache flushed count=");
    kputs_dec(cleared);
    kputs("\n");
  }
  return cleared;
}

/* ---- routing table and next-hop cache ---------------------------------- */

#define ROUTE_CACHE_TTL_TICKS (NET_ROUTE_CACHE_TTL_MS / 10u)

typedef struct {
  UINT8  valid;
  UINT32 dest;
  UINT32 mask;
  UINT32 gateway;
  UINT32 metric;
  UINT32 flags;
  UINT8  prefix;
  char   iface[12];
} route_entry_t;

typedef struct {
  UINT8  valid;
  UINT32 dst;
  UINT32 gateway;
  UINT32 mask;
  UINT32 metric;
  UINT32 flags;
  UINT32 age;  /* tick when this decision was cached */
  UINT32 hits;
  UINT8  prefix;
  char   iface[12];
} route_cache_entry_t;

static route_entry_t       g_routes[NET_ROUTE_MAX];
static route_cache_entry_t g_rcache[NET_ROUTE_CACHE_SLOTS];
static UINT32              g_route_count;
static UINT32              g_route_generation;

static void route_name_copy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;

  if (cap == 0u) {
    return;
  }
  while (i + 1u < cap && src != 0 && src[i] != '\0') {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static UINT8 mask_prefix(UINT32 mask) {
  UINT8 n = 0;
  UINT32 bits = mask;

  while (bits != 0u) {
    n = (UINT8)(n + (bits & 1u));
    bits >>= 1;
  }
  return n;
}

static void route_cache_clear(void) {
  UINT32 i;
  for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
    g_rcache[i].valid = 0;
    g_rcache[i].hits = 0;
  }
  g_diag.route_cache_entries = 0;
}

void net_route_rebuild(void) {
  const char *ifname = (g_active != 0) ? g_active->name : "";

  g_route_count = 0;
  route_cache_clear();
  g_route_generation++;
  g_diag.route_generation = g_route_generation;
  g_diag.route_rebuilds++;

  if (g_active == 0) {
    return;
  }
  if (g_cfg.ip != 0u && g_cfg.mask != 0u) {
    route_entry_t *r = &g_routes[g_route_count++];

    r->valid = 1;
    r->dest = g_cfg.ip & g_cfg.mask;
    r->mask = g_cfg.mask;
    r->gateway = 0;
    r->metric = 0;
    r->flags = NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_CONNECTED;
    r->prefix = mask_prefix(r->mask);
    route_name_copy(r->iface, sizeof(r->iface), ifname);
  }
  if (g_cfg.gw != 0u && g_route_count < NET_ROUTE_MAX) {
    route_entry_t *r = &g_routes[g_route_count++];

    r->valid = 1;
    r->dest = 0;
    r->mask = 0;
    r->gateway = g_cfg.gw;
    r->metric = 100;
    r->flags = NET_ROUTE_FLAG_UP | NET_ROUTE_FLAG_DEFAULT;
    r->prefix = 0;
    route_name_copy(r->iface, sizeof(r->iface), ifname);
  }
}

UINT32 net_route_flush(void) {
  UINT32 cleared = 0;
  UINT32 i;

  for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
    if (g_rcache[i].valid) {
      g_rcache[i].valid = 0;
      g_rcache[i].hits = 0;
      cleared++;
    }
  }
  g_diag.route_cache_entries = 0;
  g_diag.route_flushes++;
  if (cleared != 0u) {
    kputs("[NET] route cache flushed count=");
    kputs_dec(cleared);
    kputs("\n");
  }
  return cleared;
}

static void route_cache_insert(UINT32 dst, const route_entry_t *r, UINT32 hop) {
  UINT32 now = sched_ticks();
  UINT32 slot = NET_ROUTE_CACHE_SLOTS;
  UINT32 oldest_age = 0;
  UINT32 oldest = 0;
  UINT32 i;

  for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
    UINT32 age;

    if (!g_rcache[i].valid) {
      slot = i;
      break;
    }
    age = now - g_rcache[i].age;
    if (age > ROUTE_CACHE_TTL_TICKS) {
      g_rcache[i].valid = 0;
      if (g_diag.route_cache_entries > 0u) {
        g_diag.route_cache_entries--;
      }
      slot = i;
      break;
    }
    if (age >= oldest_age) {
      oldest_age = age;
      oldest = i;
    }
  }
  if (slot >= NET_ROUTE_CACHE_SLOTS) {
    slot = oldest;
  }
  if (!g_rcache[slot].valid) {
    g_diag.route_cache_entries++;
  }
  g_rcache[slot].valid = 1;
  g_rcache[slot].dst = dst;
  g_rcache[slot].gateway = hop;
  g_rcache[slot].mask = r->mask;
  g_rcache[slot].metric = r->metric;
  g_rcache[slot].flags = r->flags | NET_ROUTE_FLAG_CACHE;
  g_rcache[slot].age = now;
  g_rcache[slot].hits = 0;
  g_rcache[slot].prefix = r->prefix;
  route_name_copy(g_rcache[slot].iface, sizeof(g_rcache[slot].iface), r->iface);
}

UINT32 net_route_lookup(UINT32 dst) {
  UINT32 now = sched_ticks();
  UINT32 i;
  UINT32 best = 0;
  int    found = 0;

  for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
    if (!g_rcache[i].valid) {
      continue;
    }
    if ((now - g_rcache[i].age) > ROUTE_CACHE_TTL_TICKS) {
      g_rcache[i].valid = 0;
      if (g_diag.route_cache_entries > 0u) {
        g_diag.route_cache_entries--;
      }
      continue;
    }
    if (g_rcache[i].dst == dst) {
      g_rcache[i].hits++;
      g_diag.route_hits++;
      return g_rcache[i].gateway;
    }
  }

  g_diag.route_misses++;
  for (i = 0; i < g_route_count && i < NET_ROUTE_MAX; i++) {
    const route_entry_t *r = &g_routes[i];

    if (!r->valid) {
      continue;
    }
    if ((dst & r->mask) != (r->dest & r->mask)) {
      continue;
    }
    if (!found || r->prefix > g_routes[best].prefix) {
      best = i;
      found = 1;
    }
  }
  if (!found) {
    /* No route yet (before DHCP or a static setup): preserve the old
     * gateway-less behaviour and send directly only when ARP can resolve it. */
    return dst;
  }
  {
    const route_entry_t *r = &g_routes[best];
    UINT32 hop = (r->gateway != 0u) ? r->gateway : dst;

    route_cache_insert(dst, r, hop);
    return hop;
  }
}

UINT32 net_route_snapshot(net_route_info_t *out, UINT32 max) {
  UINT32 i;
  UINT32 count = 0;

  for (i = 0; i < g_route_count && i < NET_ROUTE_MAX; i++) {
    const route_entry_t *r = &g_routes[i];
    net_route_info_t *e;

    if (!r->valid) {
      continue;
    }
    if (out != 0 && count < max) {
      UINT32 k;

      e = &out[count];
      e->dest = r->dest;
      e->mask = r->mask;
      e->gateway = r->gateway;
      e->metric = r->metric;
      e->flags = r->flags;
      e->age_ms = 0;
      e->hits = 0;
      for (k = 0; k < sizeof(e->iface); k++) {
        e->iface[k] = 0;
      }
      route_name_copy(e->iface, sizeof(e->iface), r->iface);
      e->prefix = r->prefix;
      e->pad[0] = 0;
      e->pad[1] = 0;
      e->pad[2] = 0;
    }
    count++;
  }
  return count;
}

UINT32 net_route_cache_snapshot(net_route_info_t *out, UINT32 max) {
  UINT32 now = sched_ticks();
  UINT32 count = 0;
  UINT32 i;

  for (i = 0; i < NET_ROUTE_CACHE_SLOTS; i++) {
    UINT32 age;
    net_route_info_t *e;

    if (!g_rcache[i].valid) {
      continue;
    }
    age = now - g_rcache[i].age;
    if (age > ROUTE_CACHE_TTL_TICKS) {
      g_rcache[i].valid = 0;
      if (g_diag.route_cache_entries > 0u) {
        g_diag.route_cache_entries--;
      }
      continue;
    }
    if (out != 0 && count < max) {
      UINT32 k;

      e = &out[count];
      e->dest = g_rcache[i].dst;
      e->mask = g_rcache[i].mask;
      e->gateway = g_rcache[i].gateway;
      e->metric = g_rcache[i].metric;
      e->flags = g_rcache[i].flags;
      e->age_ms = age * 10u;
      e->hits = g_rcache[i].hits;
      for (k = 0; k < sizeof(e->iface); k++) {
        e->iface[k] = 0;
      }
      route_name_copy(e->iface, sizeof(e->iface), g_rcache[i].iface);
      e->prefix = g_rcache[i].prefix;
      e->pad[0] = 0;
      e->pad[1] = 0;
      e->pad[2] = 0;
    }
    count++;
  }
  return count;
}

void net_diag_stats(net_diag_stats_t *out) {
  UINT32 arp_count;
  UINT32 cache_count;

  if (out == 0) {
    return;
  }
  arp_count = net_arp_snapshot(0, 0);
  cache_count = net_route_cache_snapshot(0, 0);
  *out = g_diag;
  out->arp_capacity = NET_ARP_SLOTS;
  out->route_capacity = NET_ROUTE_MAX;
  out->route_cache_capacity = NET_ROUTE_CACHE_SLOTS;
  out->arp_entries = arp_count;
  out->route_cache_entries = cache_count;
  out->route_entries = g_route_count;
  out->route_generation = g_route_generation;
  out->reserved = 0;
}

/* ---- IPv4 ------------------------------------------------------------- */

static UINT16 g_ip_id;

/*
 * Off-link destinations are reached through the router, so the ARP lookup
 * must name the gateway rather than the final address. Without this an
 * internet host is simply unreachable: nothing on the local wire owns its
 * IP, so the ARP request goes unanswered forever.
 */
static UINT32 ip_next_hop(UINT32 dst) {
  return net_route_lookup(dst);
}

int net_send_ip(UINT32 dst, UINT8 proto, const UINT8 *payload, UINT32 len) {
  UINT8 *f = g_tx;
  UINT8 *ip = f + ETH_HDR;
  UINT32 i;
  UINT8  dstmac[6];
  UINT32 total = 20u + len;
  UINT32 hop;

  if (g_active == 0 || len > 1400u) {
    return -1;
  }
  hop = (dst == 0xFFFFFFFFu) ? dst : ip_next_hop(dst);
  if (dst == 0xFFFFFFFFu) {
    for (i = 0; i < 6u; i++) {
      dstmac[i] = 0xFFu;
    }
  } else if (!net_arp_lookup(hop, dstmac)) {
    net_arp_request(hop);
    return -2; /* caller retries once the ARP reply lands */
  }
  for (i = 0; i < 6u; i++) {
    f[i] = dstmac[i];
    f[6u + i] = g_active->mac[i];
  }
  put16(f + 12, 0x0800u);

  ip[0] = 0x45u;
  ip[1] = 0;
  put16(ip + 2, (UINT16)total);
  put16(ip + 4, ++g_ip_id);
  put16(ip + 6, 0x4000u); /* don't fragment */
  ip[8] = 64u;
  ip[9] = proto;
  put16(ip + 10, 0);
  ip_to_wire(ip + 12, g_cfg.ip);
  ip_to_wire(ip + 16, dst);
  put16(ip + 10, csum(ip, 20u));
  for (i = 0; i < len; i++) {
    ip[20u + i] = payload[i];
  }
  return net_send_frame(f, ETH_HDR + total);
}

/*
 * IPv4 input does not queue a packet while neighbor resolution is pending.
 * A cache miss emits ARP and returns a distinct retry result, so the caller
 * must decide whether and when to submit the original payload again.
 * Fragmentation is also absent on the send side: outbound payloads are bounded
 * before framing.
 */

/* ---- IPv4 fragment reassembly ------------------------------------------ */

/*
 * A datagram that arrives in pieces used to be thrown away, and the *first*
 * piece was not even recognised as a piece: its fragment offset is zero, so it
 * passed the old "no fragment reassembly" test and went up the stack as a whole
 * datagram whose checksum then failed (the transport header names the original
 * length) or, with a zero checksum, parsed garbage. Either way a reply larger
 * than one link MTU never arrived: a tunnel or PPPoE link with a 1400-byte MTU
 * silently ate every large DNS answer and every full-size HTTPS record.
 *
 * One reassembly context is enough for this stack: it carries one TCP
 * connection and one DNS query at a time, and fragments from a second source
 * are rare enough that dropping the older context is honest. The buffer is
 * bounded, the fragment list is a bitmap of 8-byte units (the unit IPv4
 * fragments are cut on), and an overlap discards the whole datagram as RFC
 * 5722 requires - letting overlapping pieces overwrite each other is how the
 * fragment-overlap attacks work.
 */
#define NET_FRAG_CAP   2048u
#define NET_FRAG_UNITS (NET_FRAG_CAP / 8u)
/* 3 s at 100 Hz. A lost tail must not hold the slot while a later datagram
 * from the same peer waits behind it. */
#define NET_FRAG_TTL   300u

static UINT8  g_frag_buf[NET_FRAG_CAP];
static UINT8  g_frag_have[NET_FRAG_UNITS];
static UINT32 g_frag_src;
static UINT32 g_frag_id;
static UINT32 g_frag_total;    /* 0 until the fragment with MF clear arrives */
static UINT32 g_frag_units;    /* units present, for the completion test */
static UINT32 g_frag_deadline;
static UINT8  g_frag_proto;
static UINT8  g_frag_active;
static UINT32 g_frag_assembled;
static UINT32 g_frag_dropped;
static UINT32 g_frag_overlap;

void net_frag_stats(UINT32 *assembled, UINT32 *dropped, UINT32 *overlap) {
  if (assembled != (UINT32 *)0) *assembled = g_frag_assembled;
  if (dropped != (UINT32 *)0) *dropped = g_frag_dropped;
  if (overlap != (UINT32 *)0) *overlap = g_frag_overlap;
}

static void frag_clear(void) {
  UINT32 i;

  g_frag_active = 0u;
  g_frag_total = 0u;
  g_frag_units = 0u;
  g_frag_id = 0u;
  g_frag_src = 0u;
  g_frag_proto = 0u;
  for (i = 0; i < NET_FRAG_UNITS; i++) {
    g_frag_have[i] = 0u;
  }
}

void net_frag_tick(void) {
  if (g_frag_active != 0u && sched_ticks() > g_frag_deadline) {
    g_frag_dropped++;
    kputs("[IP] fragment reassembly expired\n");
    frag_clear();
  }
}

static void net_dispatch_ip(UINT8 proto, const UINT8 *payload, UINT32 plen,
                            UINT32 src) {
  switch (proto) {
  case IP_ICMP:
    net_icmp_input(payload, plen, src);
    break;
  case IP_UDP:
    net_udp_input(payload, plen, src);
    break;
  case IP_TCP:
    net_tcp_input(payload, plen, src);
    net_ftp_input(payload, plen, src);
    net_smb_input(payload, plen, src);
    break;
  default:
    break;
  }
}

static void frag_input(UINT32 src, UINT8 proto, UINT32 id, UINT32 off,
                       int more, const UINT8 *payload, UINT32 plen) {
  UINT32 first;
  UINT32 units;
  UINT32 i;

  /* A non-last fragment carries a whole number of 8-byte units; anything else
   * cannot be placed and is a malformed piece, not a piece to guess about.
   *
   * A zero-length piece is a different case, and refusing every one of them
   * dropped datagrams that had fully arrived. RFC 791 puts no minimum on a
   * fragment's data length, so a sender that cuts on the 8-byte boundary that
   * happens to be the end of the datagram can emit the end marker as an empty
   * piece: pieces covering every byte carry MF=1 and the terminator carries
   * MF=0 and no data. That is the only piece that can set g_frag_total, so
   * throwing it away as malformed lost the whole datagram - and, because the
   * drop path also clears the context, threw away the bytes that were already
   * reassembled. A zero-length piece *with* MF set is the genuinely malformed
   * one: it can never advance the reassembly, so it stays refused. */
  if (off > NET_FRAG_CAP || off + plen > NET_FRAG_CAP ||
      (plen == 0u && more != 0) || (more != 0 && (plen & 7u) != 0u)) {
    if (g_frag_active != 0u && g_frag_src == src && g_frag_id == id) {
      frag_clear();
    }
    g_frag_dropped++;
    kputs("[IP] bad fragment dropped\n");
    return;
  }
  if (g_frag_active != 0u &&
      (g_frag_src != src || g_frag_id != id || g_frag_proto != proto)) {
    /* One context: the older datagram gives way and is counted as lost. */
    g_frag_dropped++;
    frag_clear();
  }
  if (g_frag_active == 0u) {
    frag_clear();
    g_frag_src = src;
    g_frag_id = id;
    g_frag_proto = proto;
    g_frag_active = 1u;
    g_frag_deadline = sched_ticks() + NET_FRAG_TTL;
  }
  first = off / 8u;
  units = plen / 8u;
  /* A trailing partial unit only exists in the last fragment, whose length need
   * not be a multiple of 8; count it so completion works for both. */
  if ((plen & 7u) != 0u) {
    units++;
  }
  if (first + units > NET_FRAG_UNITS) {
    frag_clear();
    g_frag_dropped++;
    kputs("[IP] fragment beyond the buffer\n");
    return;
  }
  for (i = 0; i < units; i++) {
    if (g_frag_have[first + i] != 0u) {
      /* RFC 5722: overlapping fragments (a retransmitted piece included)
       * discard the whole datagram. */
      frag_clear();
      g_frag_overlap++;
      kputs("[IP] overlapping fragment, datagram dropped\n");
      return;
    }
  }
  for (i = 0; i < plen; i++) {
    g_frag_buf[off + i] = payload[i];
  }
  for (i = 0; i < units; i++) {
    g_frag_have[first + i] = 1u;
  }
  g_frag_units += units;
  if (more == 0) {
    g_frag_total = off + plen;
  }
  if (g_frag_total != 0u && g_frag_units >= (g_frag_total + 7u) / 8u) {
    UINT32 total = g_frag_total;

    /* The units cover the datagram; the tail unit of a short last fragment
     * counted as a whole one, so the byte count is the authority. */
    frag_clear();
    g_frag_assembled++;
    net_dispatch_ip(proto, g_frag_buf, total, src);
  }
}

void net_ip_input(const UINT8 *p, UINT32 len) {
  UINT32 ihl;
  UINT32 src;
  UINT32 dst;
  UINT16 c;
  UINT16 frag;
  UINT8  proto;
  const UINT8 *payload;
  UINT32 plen;

  if (len < 20u || (p[0] >> 4) != 4u) {
    return;
  }
  ihl = (UINT32)(p[0] & 0x0Fu) * 4u;
  if (ihl < 20u || len < ihl) {
    return;
  }
  c = csum(p, ihl);
  if (c != 0u) {
    return;
  }
  dst = ip_from_wire(p + 16);
  if (dst != g_cfg.ip && dst != 0xFFFFFFFFu) {
    return;
  }
  src = ip_from_wire(p + 12);
  proto = p[9];
  payload = p + ihl;
  plen = get16(p + 2);
  if (plen < ihl) {
    return;
  }
  plen -= ihl;
  if (plen > len - ihl) {
    plen = len - ihl;
  }
  frag = get16(p + 6);
  if ((frag & 0x3FFFu) != 0u) {
    /* Either a nonzero fragment offset or MF set: this is a piece. */
    frag_input(src, proto, get16(p + 4), (UINT32)(frag & 0x1FFFu) * 8u,
               (frag & 0x2000u) != 0u, payload, plen);
    return;
  }
  net_dispatch_ip(proto, payload, plen, src);
}

/* ---- ICMP: echo, which is what "ping" needs --------------------------- */

static UINT8  g_ping_state;   /* 0 idle 1 arp 2 sent 3 ok 4 timeout */
static UINT32 g_ping_target;
static UINT32 g_ping_sent;
static UINT32 g_ping_rtt;
static UINT32 g_ping_deadline;
static UINT8  g_ping_tries;

int net_ping_status(void) { return g_ping_state; }
UINT32 net_ping_rtt_ms(void) { return g_ping_rtt * 10u; }
UINT32 net_ping_target(void) { return g_ping_target; }

static void ping_send_echo(void) {
  UINT8  buf[32];
  UINT32 i;
  UINT16 c;

  for (i = 0; i < sizeof(buf); i++) {
    buf[i] = (UINT8)('a' + (i % 26u));
  }
  buf[0] = 8u; /* echo request */
  buf[1] = 0u;
  put16(buf + 2, 0);
  put16(buf + 4, 0x1234u);
  put16(buf + 6, (UINT16)(g_ping_tries + 1u));
  for (i = 8; i < sizeof(buf); i++) {
    buf[i] = (UINT8)(i * 7u);
  }
  c = csum(buf, sizeof(buf));
  put16(buf + 2, c);
  g_ping_sent = sched_ticks();
  if (net_send_ip(g_ping_target, IP_ICMP, buf, sizeof(buf)) != 0) {
    kputs("[NET] ping send failed (no route/arp)\n");
  }
}

int net_ping(UINT32 ip) {
  if (g_active == 0 || g_cfg.ip == 0u) {
    return -1;
  }
  g_ping_target = ip;
  g_ping_rtt = 0;
  g_ping_tries = 0;
  g_ping_state = 1;
  g_ping_deadline = sched_ticks() + 100u; /* 1 s per stage */
  net_arp_request(ip);
  return 0;
}

void net_icmp_tick(void) {
  UINT32 now = sched_ticks();

  if (g_ping_state != 1u && g_ping_state != 2u) {
    return;
  }
  if (now < g_ping_deadline) {
    return;
  }
  if (g_ping_tries >= 3u) {
    g_ping_state = 4;
    kputs("[NET] ping timeout\n");
    return;
  }
  g_ping_tries++;
  g_ping_deadline = now + 100u;
  kputs("[NET] ping retry ");
  kputs_hex(g_ping_tries);
  kputs("\n");
  ping_send_echo();
  g_ping_state = 2;
}

void net_icmp_input(const UINT8 *p, UINT32 len, UINT32 src) {
  if (len < 8u || p[0] != 0u || p[1] != 0u) {
    return; /* not an echo reply */
  }
  if (csum(p, len) != 0u) {
    return;
  }
  if (src != g_ping_target || g_ping_state != 2u) {
    return;
  }
  g_ping_rtt = sched_ticks() - g_ping_sent;
  g_ping_state = 3;
  kputs("[NET] ping ");
  kputs_hex(g_ping_target);
  kputs(" rtt=");
  kputs_hex(g_ping_rtt * 10u);
  kputs("ms\n");
}

/* ---- UDP -------------------------------------------------------------- */

/* Receive counters, so a datagram that was thrown away for a reason the
 * parsers never see can still be counted and shown. */
static UINT32 g_udp_ok;
static UINT32 g_udp_bad_len;
static UINT32 g_udp_bad_csum;

void net_udp_stats(UINT32 *ok, UINT32 *bad_len, UINT32 *bad_csum) {
  if (ok != 0) {
    *ok = g_udp_ok;
  }
  if (bad_len != 0) {
    *bad_len = g_udp_bad_len;
  }
  if (bad_csum != 0) {
    *bad_csum = g_udp_bad_csum;
  }
}

/* Pseudo header plus datagram, the same shape as the TCP checksum: addresses
 * are stored in wire order, so their four bytes are the pseudo header bytes. */
static UINT16 csum_udp(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8  ph[12];
  const UINT8 *sb = (const UINT8 *)&src;
  const UINT8 *db = (const UINT8 *)&dst;
  UINT32 sum = 0;
  UINT32 i;

  for (i = 0; i < 4u; i++) {
    ph[i] = sb[i];
    ph[4u + i] = db[i];
  }
  ph[8] = 0u;
  ph[9] = 17u; /* UDP */
  put16(ph + 10, (UINT16)len);
  for (i = 0; i + 1u < sizeof(ph); i += 2u) {
    sum += ((UINT32)ph[i] << 8) | ph[i + 1u];
  }
  for (i = 0; i + 1u < len; i += 2u) {
    sum += ((UINT32)seg[i] << 8) | seg[i + 1u];
  }
  if ((len & 1u) != 0u) {
    sum += (UINT32)seg[len - 1u] << 8;
  }
  while ((sum >> 16) != 0u) {
    sum = (sum & 0xFFFFu) + (sum >> 16);
  }
  return (UINT16)(~sum & 0xFFFFu);
}

int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                 UINT32 len) {
  UINT8  buf[1500];
  UINT16 c;

  if (len > sizeof(buf) - 8u) {
    return -1;
  }
  put16(buf + 0, sport);
  put16(buf + 2, dport);
  put16(buf + 4, (UINT16)(len + 8u));
  put16(buf + 6, 0);
  {
    UINT32 i;

    for (i = 0; i < len; i++) {
      buf[8u + i] = data[i];
    }
  }
  /* A zero checksum is legal in IPv4 and means "not computed", so every
   * receiver treats the datagram as unverified. Sending a real one costs a
   * pass over the payload we just copied and lets a strict peer (and our own
   * receive path) check the bytes end to end. RFC 768: a computed result of
   * zero is transmitted as all ones. */
  c = csum_udp(g_cfg.ip, dst, buf, len + 8u);
  put16(buf + 6, (c == 0u) ? 0xFFFFu : c);
  return net_send_ip(dst, IP_UDP, buf, len + 8u);
}

void net_udp_input(const UINT8 *p, UINT32 len, UINT32 src) {
  UINT16 dport;
  UINT32 ulen;
  UINT16 cks;

  if (len < 8u) {
    return;
  }
  /* The length field is the datagram's own size, and until now it was never
   * read: the IP total length (or the frame's padding) decided how many bytes
   * the parser got. A datagram whose header lies about its size now fails
   * here instead of inside a DHCP or DNS parser that trusts whatever follows
   * the eight byte header. */
  ulen = get16(p + 4);
  if (ulen < 8u || ulen > len) {
    g_udp_bad_len++;
    return;
  }
  /* Trailing bytes past the datagram's own length (Ethernet padding, for
   * instance) are not part of it and must not reach a parser. */
  cks = get16(p + 6);
  if (cks != 0u && csum_udp(src, g_cfg.ip, p, ulen) != 0u) {
    g_udp_bad_csum++;
    return;
  }
  g_udp_ok++;
  dport = get16(p + 2);
  if (dport == 68u) { /* DHCP client port */
    net_dhcp_input(p + 8, ulen - 8u);
    return;
  }
  if (dport == NET_DNS_LOCAL_PORT) { /* our one DNS query socket */
    net_dns_input(p + 8, ulen - 8u, src, get16(p));
    return;
  }
  if (dport == NET_NTP_LOCAL_PORT) { /* reply from the SNTP server */
    net_ntp_input(p + 8, ulen - 8u, src, get16(p));
    return;
  }
  if (dport == NET_H3_LOCAL_PORT) { /* HTTP/3 over QUIC reply */
    net_h3_input(p + 8, ulen - 8u, src, get16(p));
    return;
  }
  if (dport == NETPROTO_UDP_LOCAL_PORT) { /* SYS_NETPROTO UDP reply */
    net_proto_udp_input(p + 8, ulen - 8u, src, get16(p));
    return;
  }
  (void)src;
}

/* ---- input path ------------------------------------------------------- */

static void net_eth_input(const UINT8 *f, UINT32 len) {
  UINT16 type;

  if (len < ETH_HDR) {
    return;
  }
  type = get16(f + 12);
  if (type == 0x0806u) {
    net_arp_input(f + ETH_HDR, len - ETH_HDR);
  } else if (type == 0x0800u) {
    net_ip_input(f + ETH_HDR, len - ETH_HDR);
  }
}

/*
 * The network tick drains at most eight frames from the driver's poll
 * callback, then advances protocol timers once. This bounds receive work per
 * scheduler tick; a still-nonempty driver queue is left for the next tick.
 * Ethernet dispatch only hands payloads upward after the minimum header.
 */
void net_tick(void) {
  UINT32 i;

  if (g_active == 0) {
    return;
  }
  for (i = 0; i < 8u; i++) { /* bounded work per tick */
    UINT32 len = 0;

    if (g_active->poll == 0 || g_active->poll(g_active, g_rx, sizeof(g_rx),
                                              &len) == 0) {
      break;
    }
    if (len > ETH_HDR) {
      g_active->rx_pkts++;
      g_active->rx_bytes += len;
      net_eth_input(g_rx, len);
    } else {
      g_active->rx_drop++;
    }
  }
  net_arp_tick();
  net_frag_tick();
  net_dhcp_tick();
  net_icmp_tick();
  net_tcp_tick();
  net_ftp_tick();
  net_smb_tick();
  net_dns_tick();
  net_ntp_tick();
  net_ncsi_tick();
}

void net_dhcp_apply(UINT32 ip, UINT32 mask, UINT32 gw) {
  g_cfg.ip = ip;
  g_cfg.mask = mask;
  g_cfg.gw = gw;
  g_dhcp_state = NET_DHCP_BOUND;
  g_dhcp_since = sched_ticks();
  net_route_rebuild();
  /* One ping straight after the lease: it is the cheapest end-to-end proof
   * that ARP, IPv4 and ICMP work, and it lands in the boot log. */
  if (g_ping_state == 0u && gw != 0u) {
    (void)net_ping(gw);
  }
  kputs("[NET] ip ");
  kputs_hex((UINT64)(ip & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((ip >> 8) & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((ip >> 16) & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((ip >> 24) & 0xFFu));
  kputs(" gw ");
  kputs_hex((UINT64)(gw & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((gw >> 8) & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((gw >> 16) & 0xFFu));
  kputs(".");
  kputs_hex((UINT64)((gw >> 24) & 0xFFu));
  kputs("\n");
  /* The lease is the first moment the stack can do anything: run the NCSI
   * probe once, so the boot log says whether the internet is actually
   * reachable and the network app starts with a verdict instead of "idle". */
  (void)net_ncsi_check();
}

/* The address in use is no longer ours: the server NAKed it or the lease ran
 * out. Clear it so nothing keeps routing through a lease that expired - the
 * next DHCP ACK installs the new one through net_dhcp_apply(). */
void net_dhcp_release(void) {
  g_cfg.ip = 0;
  g_cfg.mask = NET_IP(255, 255, 255, 0);
  g_cfg.gw = 0;
  g_dhcp_state = NET_DHCP_IDLE;
  g_dhcp_since = sched_ticks();
  net_route_rebuild();
  kputs("[NET] dhcp address released\n");
}

/* ---- boot ------------------------------------------------------------- */

void net_log(void) {
  int i;

  for (i = 0; i < g_ndev; i++) {
    kputs("[NET] ");
    kputs(g_devs[i].name);
    if (g_devs[i].model[0] != '\0') {
      kputs(" (");
      kputs(g_devs[i].model);
      kputs(")");
    }
    kputs(" link=");
    kputs(net_link_name(g_devs[i].link));
    kputs(" state=");
    kputs(net_state_name(g_devs[i].state));
    kputs(" mac=");
    kputs_hex((UINT64)g_devs[i].mac[0]);
    kputs(":");
    kputs_hex((UINT64)g_devs[i].mac[1]);
    kputs(":");
    kputs_hex((UINT64)g_devs[i].mac[5]);
    kputs("\n");
  }
  if (g_active != 0) {
    kputs("[NET] active ");
    kputs(g_active->name);
    kputs("\n");
  } else {
    kputs("[NET] no usable network device\n");
  }
}

int net_init(void) {
  g_ndev = 0;
  g_active = 0;
  g_cfg.ip = 0;
  g_cfg.mask = NET_IP(255, 255, 255, 0);
  g_cfg.gw = 0;
  g_dhcp_state = NET_DHCP_IDLE;
  net_route_rebuild();

  pci_log();
  /* Paravirtual first: in a VM it is the fastest link, and the first device
   * that reports UP becomes the active one. */
  (void)net_virtio_probe();
  (void)net_rtl8139_probe();
  (void)net_rtl8168_probe();
  (void)net_ne2k_probe();
  (void)net_e1000_probe();
  (void)net_igb_probe();
  (void)net_wifi_probe();
  net_log();
  if (g_active != 0) {
    net_dhcp_start();
  }
  return (g_active != 0) ? 0 : -1;
}

#else /* !CONFIG_NOVUS_NET */

int net_init(void) { return -1; }
void net_tick(void) {}
int net_count(void) { return 0; }
netdev_t *net_dev(int i) { (void)i; return 0; }
netdev_t *net_active(void) { return 0; }
void net_io_stats(UINT64 *r, UINT64 *t) {
  if (r != (UINT64 *)0) *r = 0u;
  if (t != (UINT64 *)0) *t = 0u;
}
const net_cfg_t *net_cfg(void) { static net_cfg_t c; return &c; }
UINT8 net_dhcp_state(void) { return 0; }
UINT32 net_dhcp_leased_ms(void) { return 0; }
const char *net_link_name(UINT8 l) { (void)l; return "-"; }
const char *net_state_name(UINT8 s) { (void)s; return "-"; }
int net_send_frame(const UINT8 *f, UINT32 l) { (void)f; (void)l; return -1; }
int net_send_ip(UINT32 d, UINT8 p, const UINT8 *b, UINT32 l) { (void)d; (void)p; (void)b; (void)l; return -1; }
int net_ping(UINT32 ip) { (void)ip; return -1; }
int net_ping_status(void) { return 0; }
UINT32 net_ping_rtt_ms(void) { return 0; }
UINT32 net_ping_target(void) { return 0; }
int net_tcp_test(UINT32 ip, UINT16 port) { (void)ip; (void)port; return -1; }
int net_tcp_status(void) { return 0; }
int net_tcp_tx_rc(void) { return -1; }
void net_tcp_kick(UINT64 now_us) { (void)now_us; }
UINT32 net_tcp_bytes(void) { return 0; }
void net_log(void) {}
void net_arp_input(const UINT8 *p, UINT32 l) { (void)p; (void)l; }
int net_arp_lookup(UINT32 ip, UINT8 *m) { (void)ip; (void)m; return 0; }
void net_arp_request(UINT32 ip) { (void)ip; }
void net_arp_tick(void) {}
UINT32 net_arp_snapshot(net_arp_info_t *out, UINT32 max) { (void)out; (void)max; return 0; }
UINT32 net_arp_flush(void) { return 0; }
UINT32 net_route_snapshot(net_route_info_t *out, UINT32 max) { (void)out; (void)max; return 0; }
UINT32 net_route_cache_snapshot(net_route_info_t *out, UINT32 max) { (void)out; (void)max; return 0; }
UINT32 net_route_flush(void) { return 0; }
UINT32 net_route_lookup(UINT32 dst) { return dst; }
void   net_route_rebuild(void) {}
void   net_diag_stats(net_diag_stats_t *out) { (void)out; }
void net_icmp_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_icmp_tick(void) {}
void net_udp_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_dhcp_input(const UINT8 *p, UINT32 l) { (void)p; (void)l; }
void net_dhcp_tick(void) {}
void net_dhcp_start(void) {}
void net_dhcp_release(void) {}
void net_tcp_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_tcp_tick(void) {}
void net_ip_input(const UINT8 *p, UINT32 l) { (void)p; (void)l; }
void net_frag_tick(void) {}
void net_frag_stats(UINT32 *a, UINT32 *d, UINT32 *o) {
  if (a != (UINT32 *)0) *a = 0u;
  if (d != (UINT32 *)0) *d = 0u;
  if (o != (UINT32 *)0) *o = 0u;
}
int net_udp_send(UINT32 d, UINT16 s, UINT16 p, const UINT8 *b, UINT32 l) { (void)d; (void)s; (void)p; (void)b; (void)l; return -1; }
void net_register(netdev_t *d) { (void)d; }
int net_e1000_probe(void) { return -1; }
int net_igb_probe(void) { return -1; }
int net_rtl8168_probe(void) { return -1; }
int net_ne2k_probe(void) { return -1; }
int net_wifi_probe(void) { return -1; }

#endif
