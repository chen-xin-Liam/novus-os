/* Host regression for the SNTP client (drivers/net/net_ntp.c).
 *
 * Two things were wrong in how a reply was accepted and how a request was
 * built when the machine has no wall clock:
 *
 *  1. Only the sender's address was checked, not its port. Any UDP packet
 *     from the resolver host - whichever port it came from - could stand in
 *     for the time answer, and the client would step the system clock by it.
 *     DNS had already been fixed the same way (see net_dns_input()).
 *
 *  2. ntp_send_now() refused to send at all when clock_realtime_ns() was
 *     zero, which is exactly the machine with no RTC, an unreadable CMOS or
 *     a CMOS the kernel refused: it never asked for the time, so it stayed at
 *     the epoch forever - the one case where the network clock is the only
 *     way to learn the time. The request now goes out with a zero transmit
 *     timestamp and the reply is applied against the server's transmit time
 *     plus half the measured round trip, since there is no t1 to subtract.
 *
 * The test includes the real file and drives it through stubbed clocks and a
 * captured UDP send, so it checks the packet that would go on the wire and
 * the value handed to clock_set_realtime_ns().
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_ntp.c"

/* ---- host stubs ---------------------------------------------------------- */

static net_cfg_t g_cfg;
static netdev_t  g_dev;

netdev_t *net_active(void) { return &g_dev; }
const net_cfg_t *net_cfg(void) { return &g_cfg; }

static UINT64 g_ticks;
UINT64 sched_ticks(void) { return g_ticks; }

static UINT8  g_out[64];
static UINT32 g_out_len;
static UINT32 g_out_calls;
static UINT32 g_out_dst;

int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                 UINT32 len) {
  (void)sport;
  (void)dport;
  if (len > sizeof(g_out)) {
    return -1;
  }
  memcpy(g_out, data, len);
  g_out_len = len;
  g_out_dst = dst;
  g_out_calls++;
  return 0;
}

static char   g_log[256];
static UINT32 g_loglen;

void kputs(const char *s) {
  while (*s != '\0' && g_loglen + 1u < sizeof(g_log)) {
    g_log[g_loglen++] = *s++;
  }
  g_log[g_loglen] = '\0';
}
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

/* The clocks. g_rt_base == 0 means "no wall clock at all", which is the state
 * the second fix is about. */
static UINT64 g_mono;
static INT64  g_rt_base;
static UINT64 g_rt_base_mono;
static INT64  g_set_ns;
static UINT32 g_set_calls;
static INT64  g_disc_offset;
static INT32  g_disc_rtt;
static UINT32 g_disc_calls;

UINT64 clock_monotonic_ns(void) { return g_mono; }

INT64 clock_realtime_ns(void) {
  return g_rt_base == 0 ? 0 : g_rt_base + (INT64)(g_mono - g_rt_base_mono);
}

int clock_set_realtime_ns(INT64 ns) {
  g_set_ns = ns;
  g_set_calls++;
  return 0;
}

void clock_ntp_discipline(INT64 offset_ns, INT32 rtt_ns) {
  g_disc_offset = offset_ns;
  g_disc_rtt = rtt_ns;
  g_disc_calls++;
}

INT32 clock_drift_ppm(void) { return 0; }

/* DNS is not part of this test: a zero server makes the client take its
 * compiled-in fallback address, which keeps the exchange to one hop. */
UINT32 net_dns_server(void) { return 0u; }
int    net_dns_status(void) { return 0; }
int    net_dns_resolve(const char *name) { (void)name; return -1; }
UINT32 net_dns_addr(void) { return 0u; }

UINT8 net_dhcp_state(void) { return NET_DHCP_BOUND; }

/* ---- test helpers -------------------------------------------------------- */

static UINT32 g_checks;
static UINT32 g_fails;

static void ok(int cond, const char *what) {
  g_checks++;
  if (!cond) {
    g_fails++;
    printf("FAIL %s\n", what);
  }
}

static INT64 i64_abs(INT64 v) { return v < 0 ? -v : v; }

/* A 32.32 NTP timestamp for a Unix time in nanoseconds. */
static UINT64 ts_from_unix_ns(INT64 ns) {
  UINT64 sec = (UINT64)(ns / 1000000000LL);
  UINT64 rem = (UINT64)(ns % 1000000000LL);

  return ((sec + NTP_EPOCH_DIFF) << 32) |
         ((rem << 32) / 1000000000ULL);
}

static UINT64 get64(const UINT8 *p) {
  UINT64 v = 0u;
  UINT32 i;

  for (i = 0; i < 8u; i++) {
    v = (v << 8) | (UINT64)p[i];
  }
  return v;
}

static void put64(UINT8 *p, UINT64 v) {
  UINT32 i;

  for (i = 0; i < 8u; i++) {
    p[i] = (UINT8)(v >> (56u - i * 8u));
  }
}

/* One reply packet: LI/version/mode, stratum, originate, receive, transmit. */
static void build_reply(UINT8 *p, UINT8 li, UINT8 stratum, UINT8 mode,
                        UINT64 originate, UINT64 t2, UINT64 t3) {
  memset(p, 0, NTP_PKT_LEN);
  p[0] = (UINT8)((li << 6) | (4u << 3) | mode);
  p[1] = stratum;
  put64(p + 24u, originate);
  put64(p + 32u, t2);
  put64(p + 40u, t3);
}

/* Bring the client to "one request sent, waiting for the reply". */
static void start_query(void) {
  g_cfg.ip = 0x0100000Au; /* 10.0.0.1, any non-zero address */
  g_ticks = 1000u;
  g_mono = 1000000000ULL;
  g_rt_base_mono = g_mono;
  g_out_calls = 0u;
  g_set_calls = 0u;
  g_set_ns = 0;
  g_disc_calls = 0u;
  g_disc_offset = 0;
  g_disc_rtt = 0;
  net_ntp_init();
  g_ticks += 200u; /* past the 100-tick link delay */
  net_ntp_tick();  /* ST_LINK -> fallback address, ST_SEND */
  net_ntp_tick();  /* ST_SEND -> request out, ST_WAIT */
}

/* ---- tests --------------------------------------------------------------- */

#define RT0 1797811200LL /* 2026-12-21T00:00:00Z */

/* No wall clock: the request still goes out, with a zero transmit timestamp. */
static void test_unsynced_sends(void) {
  UINT8 reply[NTP_PKT_LEN];

  g_rt_base = 0;
  start_query();
  ok(g_out_calls == 1u, "a request is sent when the wall clock is unset");
  ok(net_ntp_status() == 4, "the client is waiting for the reply");
  ok(g_out_len == NTP_PKT_LEN, "the request is one NTP packet");
  ok(g_out[0] == 0x23u, "the request is version 4, mode 3, LI 0");
  ok(get64(g_out + 40u) == 0u,
     "an unset clock sends a zero transmit timestamp");

  /* A reply from the right host but the wrong port must not be used. */
  build_reply(reply, 0u, 2u, 4u, 0u, 0u, 0u);
  g_mono += 40000000ULL; /* 40 ms on the wire */
  put64(reply + 32u, ts_from_unix_ns(RT0 * 1000000000LL - 10000000LL));
  put64(reply + 40u, ts_from_unix_ns(RT0 * 1000000000LL));
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, 999u);
  ok(g_set_calls == 0u, "a reply from the wrong source port is ignored");
  ok(net_ntp_status() == 4, "the client keeps waiting after a wrong port");

  /* The same reply from UDP/123 sets the clock from the server's time. */
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 1u, "a reply from UDP/123 is accepted");
  ok(net_ntp_status() == 5, "the client reports a completed sync");
  /* rtt = 40 ms - 10 ms processing = 30 ms, half of it is added to t3. */
  ok(i64_abs(g_set_ns - (RT0 * 1000000000LL + 15000000LL)) <= 8LL,
     "the unset clock becomes the server transmit time plus half the RTT");
  ok(g_disc_calls == 1u, "the sample is passed to the clock discipline");
  ok(i64_abs((INT64)g_disc_rtt - 30000000LL) <= 8LL,
     "the disciplined RTT excludes the server's processing time");
}

/* Every rejection path: nothing may step the clock. */
static void test_rejects(void) {
  UINT8 reply[NTP_PKT_LEN];
  UINT64 t3 = ts_from_unix_ns(RT0 * 1000000000LL);

  g_rt_base = 0;
  start_query();

  /* Server address that was not asked. */
  build_reply(reply, 0u, 2u, 4u, 0u, t3, t3);
  net_ntp_input(reply, NTP_PKT_LEN, 0x08080808u, NTP_PORT);
  ok(g_set_calls == 0u, "a reply from another host is ignored");

  /* Leap indicator 3 (unsynchronised server). */
  build_reply(reply, 3u, 2u, 4u, 0u, t3, t3);
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 0u, "a server with leap indicator 3 is ignored");

  /* Stratum 0 is a kiss-o'-death, not time. */
  build_reply(reply, 0u, 0u, 4u, 0u, t3, t3);
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 0u, "stratum 0 is ignored");

  /* Mode 3 (client) is not a server reply. */
  build_reply(reply, 0u, 2u, 3u, 0u, t3, t3);
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 0u, "a packet that is not a server reply is ignored");

  /* Server processing longer than our round trip is impossible. */
  build_reply(reply, 0u, 2u, 4u, 0u, t3,
              ts_from_unix_ns(RT0 * 1000000000LL + 60000000LL));
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 0u, "processing time beyond the round trip is ignored");
}

/* A working RTC: the classic offset path still applies the same correction. */
static void test_synced_offset(void) {
  UINT8  reply[NTP_PKT_LEN];
  INT64  base = RT0 * 1000000000LL;
  UINT64 t1;

  g_rt_base = base;
  start_query();
  ok(g_out_calls == 1u, "a request is sent when the clock is set");
  t1 = get64(g_out + 40u);
  ok(t1 == ts_from_unix_ns(base), "the request carries the local time");

  /* 40 ms of flight, 10 ms of server processing, and a server that is 500 ms
   * ahead: offset = (515 + 525 - 40) / 2 = 500 ms. */
  g_mono += 40000000ULL;
  build_reply(reply, 0u, 2u, 4u, t1,
              ts_from_unix_ns(base + 515000000LL),
              ts_from_unix_ns(base + 525000000LL));
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 1u, "the reply is applied");
  ok(i64_abs(g_set_ns - (base + 540000000LL)) <= 8LL,
     "the clock is stepped by the measured offset");
  ok(i64_abs(g_disc_offset - 500000000LL) <= 8LL,
     "the discipline sees the offset");
  ok(i64_abs((INT64)g_disc_rtt - 30000000LL) <= 8LL,
     "the discipline sees the round trip");

  /* A stale reply (originate does not match) must be dropped. */
  g_set_calls = 0u;
  g_rt_base = base;
  start_query();
  build_reply(reply, 0u, 2u, 4u, t1 + 1u,
              ts_from_unix_ns(base + 515000000LL),
              ts_from_unix_ns(base + 525000000LL));
  net_ntp_input(reply, NTP_PKT_LEN, NTP_FALLBACK_IP, NTP_PORT);
  ok(g_set_calls == 0u, "a reply that does not echo our timestamp is ignored");
}

int main(void) {
  test_unsynced_sends();
  test_rejects();
  test_synced_offset();

  printf("net-ntp: %u checks, %u failures\n", (unsigned)g_checks,
         (unsigned)g_fails);
  return g_fails == 0u ? 0 : 1;
}
