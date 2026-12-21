/**
 * Novus OS - automatic SNTP client.
 *
 * A single outstanding request at a time. After DHCP has a lease the client
 * resolves ntp.aliyun.com with the existing DNS resolver, sends one RFC 4330
 * client packet to UDP/123, and corrects the software clock by the measured
 * offset. The server address is cached, so later hourly re-syncs need no DNS.
 * All work happens in net_tick(); nothing blocks the boot path.
 */

#include "kernel.h"
#include "sched.h"
#include "net.h"
#include "clock.h"

#include <string.h>

#if CONFIG_NOVUS_NET && CONFIG_NOVUS_NTP

#define NTP_PORT          123u
#define NTP_PKT_LEN       48u
#define NTP_EPOCH_DIFF    2208988800ULL
#define NTP_MAX_SKEW      946080000LL  /* reject corrections over 30 years */

/* ntp.aliyun.com when DNS is unavailable (wire byte order: 203.107.6.88). */
#define NTP_FALLBACK_IP   (203u | (107u << 8) | (6u << 16) | (88u << 24))

#define ST_OFF   0u
#define ST_LINK  1u
#define ST_DNS   2u
#define ST_SEND  3u
#define ST_WAIT  4u
#define ST_DONE  5u

static UINT8  g_state;
static UINT32 g_server;
static UINT64 g_deadline;
static UINT64 g_next_sync;
static UINT8  g_tries;
static UINT8  g_resolved;
static UINT8  g_unsynced; /* sent without a local wall anchor (see below) */
static UINT64 g_tx;
static UINT64 g_tx_mono;
static INT64  g_tx_wall;

/* Tick intervals are much shorter than half the counter range. */
static int ntp_due(UINT64 now, UINT64 deadline) {
  return now - deadline < (1ULL << 63);
}

/* Differences, not absolute timestamps, disambiguate NTP eras across the
 * 2036 rollover. The signed half-era (68 years) exceeds our skew bound.
 * Split whole seconds before scaling to avoid overflowing 64 bits. */
static INT64 ntp_diff_ns(UINT64 end, UINT64 start) {
  UINT64 diff = end - start;
  int negative = (diff >> 63) != 0;
  UINT64 mag = negative ? 0u - diff : diff;
  INT64 ns = (INT64)(mag >> 32) * 1000000000LL +
             (INT64)(((UINT32)mag * 1000000000ULL + (1ULL << 31)) >> 32);

  return negative ? -ns : ns;
}

int    net_ntp_status(void) { return (int)g_state; }
UINT32 net_ntp_server(void) { return g_server; }

static void ntp_put64(UINT8 *p, UINT64 v) {
  UINT32 i;

  for (i = 0u; i < 8u; i++) {
    p[i] = (UINT8)(v >> (56u - i * 8u));
  }
}

static UINT64 ntp_get64(const UINT8 *p) {
  UINT64 v = 0u;
  UINT32 i;

  for (i = 0u; i < 8u; i++) {
    v = (v << 8) | (UINT64)p[i];
  }
  return v;
}

static void ntp_log_ip(UINT32 ip) {
  char   s[16];
  UINT32 n = 0u;
  UINT32 i;

  for (i = 0u; i < 4u; i++) {
    UINT32 v = (ip >> (i * 8u)) & 0xFFu;

    if (v >= 100u) {
      s[n++] = (char)('0' + v / 100u);
    }
    if (v >= 10u) {
      s[n++] = (char)('0' + (v / 10u) % 10u);
    }
    s[n++] = (char)('0' + v % 10u);
    if (i < 3u) {
      s[n++] = '.';
    }
  }
  s[n] = '\0';
  kputs(s);
}

static void ntp_use_fallback(void) {
  g_server = NTP_FALLBACK_IP;
  g_resolved = 1u;
  g_state = ST_SEND;
  g_deadline = sched_ticks();
  kputs("[NTP] DNS unavailable, using 203.107.6.88\n");
}

/* NTP timestamp to Unix nanoseconds. The seconds field counts from 1900 in a
 * 32-bit era, so a value is only meaningful once the era is chosen: the one
 * that ends in 2036 covers every date this kernel accepts up to then, and a
 * second one is added when the plain difference lands before 1970. Anything
 * still outside the accepted epoch window is refused instead of being turned
 * into a wild wall clock. */
static INT64 ntp_to_unix_ns(UINT64 t) {
  UINT64 sec = t >> 32;
  UINT64 frac = (UINT32)t;
  /* Not `unix`: glibc's <unistd.h> spells the non-POSIX feature macro
   * `unix` as an object-like macro (unix = 1), so a local of that name
   * turns into `INT64 1 = ...` and the host build of this file - the
   * net-ntp and time host cases compile it directly - dies on
   * "expected identifier or '(' before numeric constant". */
  INT64  unix_ns = (INT64)sec - (INT64)NTP_EPOCH_DIFF;

  if (unix_ns < CLOCK_EPOCH_MIN_SEC) {
    unix_ns += 4294967296LL;
  }
  if (unix_ns < CLOCK_EPOCH_MIN_SEC || unix_ns > CLOCK_EPOCH_MAX_SEC) {
    return -1;
  }
  return unix_ns * 1000000000LL + (INT64)((frac * 1000000000ULL) >> 32);
}

static int ntp_send_now(void) {
  UINT8 pkt[NTP_PKT_LEN];
  UINT64 local;

  g_tx_mono = clock_monotonic_ns();
  g_tx_wall = clock_realtime_ns();
  local = (UINT64)g_tx_wall;

  if (g_server == 0u) {
    return -1;
  }
  memset(pkt, 0, sizeof(pkt));
  pkt[0] = 0x23u; /* LI=0, VN=4, mode=3 (client) */
  pkt[1] = 4u;    /* poll interval hint */
  /* An unset clock (no RTC, or a CMOS read the kernel refused) used to end the
   * request right here: without a local time there is no t1 to write, so the
   * client never asked and the machine stayed at the epoch forever - exactly
   * the machine that needed the network clock. The request still goes out with
   * a zero transmit timestamp, and the reply is then applied against the
   * server's own transmit time instead of an offset (see net_ntp_input). */
  g_unsynced = (local == 0u) ? 1u : 0u;
  g_tx = 0u;
  if (!g_unsynced) {
    g_tx = ((local / 1000000000u + NTP_EPOCH_DIFF) << 32) |
           (((local % 1000000000u) << 32) / 1000000000u);
  }
  ntp_put64(pkt + 40u, g_tx);
  return net_udp_send(g_server, NET_NTP_LOCAL_PORT, NTP_PORT, pkt,
                      (UINT32)sizeof(pkt));
}


void net_ntp_init(void) {
  g_state = ST_LINK;
  g_server = 0u;
  g_tries = 0u;
  g_resolved = 0u;
  g_tx = 0u;
  g_deadline = sched_ticks() + 100u;
  g_next_sync = 0u;
  kputs("[NTP] auto-sync enabled: ntp.aliyun.com\n");
}

void net_ntp_tick(void) {
  UINT64 now;
  UINT8  dhcp;

  if (g_state == ST_OFF) {
    return;
  }
  now = sched_ticks();

  if (g_state == ST_DONE) {
    if (ntp_due(now, g_next_sync)) {
      g_state = ST_SEND;
      g_tries = 0u;
      g_deadline = now;
    }
    return;
  }

  if (g_state == ST_LINK) {
    if (!ntp_due(now, g_deadline)) {
      return;
    }
    if (net_active() == 0 || net_cfg()->ip == 0u) {
      return;
    }
    dhcp = net_dhcp_state();
    if (dhcp != NET_DHCP_BOUND && dhcp != NET_DHCP_FALLBACK) {
      return;
    }
    if (g_server == 0u && !g_resolved) {
      if (net_dns_server() == 0u) {
        ntp_use_fallback();
        return;
      }
      /* The DNS slot is shared; only a query still in flight blocks us.
       * A completed query (ok or failed) already released the slot. */
      if (net_dns_status() == 1) {
        g_deadline = now + 50u;
        return;
      }
      if (net_dns_resolve("ntp.aliyun.com") != 0) {
        ntp_use_fallback();
        return;
      }
      g_state = ST_DNS;
      g_deadline = now + 500u;
      kputs("[NTP] resolving ntp.aliyun.com\n");
      return;
    }
    if (g_server == 0u) {
      ntp_use_fallback();
      return;
    }
    g_state = ST_SEND;
    g_deadline = now;
    return;
  }

  if (g_state == ST_DNS) {
    int status = net_dns_status();

    if (status == 2) {
      UINT32 ip = net_dns_addr();

      g_server = (ip != 0u) ? ip : NTP_FALLBACK_IP;
      g_resolved = 1u;
      g_state = ST_SEND;
      g_deadline = now;
      kputs("[NTP] server ");
      ntp_log_ip(g_server);
      kputs("\n");
    } else if (status == 3 || status == 4 || ntp_due(now, g_deadline)) {
      /* Status 4 is a truncated DNS answer that has to be redone over TCP. The
       * NTP tick runs under net_tick and cannot drive a connection from there,
       * and the resolver's TCP retry belongs to whoever is waiting for the name
       * - so this caller takes its known-good fallback address instead of
       * sitting on a state nobody will finish. */
      ntp_use_fallback();
    }
    return;
  }

  if (g_state == ST_SEND) {
    int sent;

    if (!ntp_due(now, g_deadline)) {
      return;
    }
    sent = ntp_send_now();
    if (sent == -2) { /* ARP miss: next tick retries */
      g_deadline = now + 20u;
      return;
    }
    if (sent != 0) {
      g_tries++;
      if (g_tries >= 3u) {
        kputs("[NTP] send failed, retrying later\n");
        g_state = ST_LINK;
        g_deadline = now + 3000u;
      } else {
        g_deadline = now + 50u;
      }
      return;
    }
    g_state = ST_WAIT;
    g_deadline = now + 300u;
    return;
  }

  if (g_state == ST_WAIT && ntp_due(now, g_deadline)) {
    if (++g_tries < 3u) {
      g_state = ST_SEND;
      g_deadline = now + 20u;
    } else {
      kputs("[NTP] no reply, retrying later\n");
      g_state = ST_LINK;
      g_deadline = now + 3000u;
    }
  }
}

void net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  UINT64 t2, t3, now, elapsed;
  INT64  receive, transmit, processing, rtt, delta, corrected, wall;
  UINT8  version;
  UINT8  stratum;

  /* The reply has to come from UDP/123 on the server that was asked. Only the
   * address used to be checked, so any UDP packet from that host - the port the
   * sender happened to use - could stand in for the answer. */
  if (g_state != ST_WAIT || g_server == 0u || src != g_server ||
      sport != NTP_PORT) {
    return;
  }
  if (p == NULL || len < NTP_PKT_LEN || (p[0] & 0x07u) != 4u ||
      (p[0] >> 6) == 3u) {
    return;
  }
  version = (UINT8)((p[0] >> 3) & 0x07u);
  stratum = p[1];
  if ((version != 3u && version != 4u) || stratum == 0u || stratum > 15u) {
    return;
  }
  /* The server must echo our transmit timestamp: this rejects stray UDP
   * traffic that happens to land on the local port. */
  if (ntp_get64(p + 24u) != g_tx) {
    return;
  }
  now = clock_monotonic_ns();
  elapsed = now - g_tx_mono;
  if (elapsed > 3000000000ULL) return;
  t2 = ntp_get64(p + 32u);
  t3 = ntp_get64(p + 40u);
  if (t2 == 0u || t3 == 0u) return;

  /* Sent without a local wall clock (no RTC or an unreadable one): there is no
   * t1 to subtract, so the offset formula has nothing to stand on. Take the
   * server's transmit time plus half the measured round trip instead - the
   * error is the path asymmetry, which is what any first correction lives
   * with. This is the only way such a machine ever leaves the epoch. */
  if (g_unsynced) {
    INT64 server;
    INT64 rtt_first;

    processing = ntp_diff_ns(t3, t2);
    if (processing < 0 || processing > (INT64)elapsed) return;
    rtt_first = (INT64)elapsed - processing;
    server = ntp_to_unix_ns(t3);
    if (server < 0) return;
    corrected = server + rtt_first / 2;
    if (corrected < 0) return;
    if (clock_set_realtime_ns(corrected) != 0) return;
    clock_ntp_discipline(0, rtt_first > 2147483647 ? 2147483647 : (INT32)rtt_first);
    g_state = ST_DONE;
    g_tries = 0u;
    g_next_sync = sched_ticks() + 360000u; /* one hour at 10 ms/tick */
    kputs("[NTP] clock set from server (no local clock), rtt ");
    kputs_dec((UINT64)rtt_first);
    kputs(" ns\n");
    return;
  }

  wall = g_tx_wall + (INT64)elapsed;
  /* Discard a sample straddling an administrative clock step. Allow a
   * millisecond for skew between the two local clock reads. */
  delta = clock_realtime_ns() - wall;
  if (delta < -1000000LL || delta > 1000000LL) return;

  /* RFC 4330: t4 = t1 + elapsed. Subtract the server's processing time
   * from the RTT; reject impossible timestamps before applying a step. */
  receive = ntp_diff_ns(t2, g_tx);
  transmit = ntp_diff_ns(t3, g_tx);
  processing = transmit - receive;
  if (processing < 0 || processing > (INT64)elapsed) return;
  rtt = (INT64)elapsed - processing;
  delta = (receive + transmit - (INT64)elapsed) / 2;
  if (delta > NTP_MAX_SKEW * 1000000000LL ||
      delta < -NTP_MAX_SKEW * 1000000000LL) return;
  corrected = wall + delta;
  if (clock_set_realtime_ns(corrected) != 0) return;
  clock_ntp_discipline(delta, rtt > 2147483647 ? 2147483647 : (INT32)rtt);

  g_state = ST_DONE;
  g_tries = 0u;
  g_next_sync = sched_ticks() + 360000u; /* one hour at 10 ms/tick */
  kputs("[NTP] synced via ntp.aliyun.com, offset ");
  if (delta < 0) kputs("-");
  kputs_dec((UINT64)(delta < 0 ? -delta : delta));
  kputs(" ns, rtt ");
  kputs_dec((UINT64)rtt);
  kputs(" ns, drift ");
  delta = clock_drift_ppm();
  if (delta < 0) kputs("-");
  kputs_dec((UINT64)(delta < 0 ? -delta : delta));
  kputs(" ppm\n");
}

#else /* !CONFIG_NOVUS_NET || !CONFIG_NOVUS_NTP */

void net_ntp_init(void) {}
void net_ntp_tick(void) {}
void net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  (void)p;
  (void)len;
  (void)src;
  (void)sport;
}
int net_ntp_status(void) { return 0; }
UINT32 net_ntp_server(void) { return 0u; }

#endif
