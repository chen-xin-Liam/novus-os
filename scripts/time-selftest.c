/* Use real RTC conversion, clock and NTP state machine. Replace hardware,
 * network transport and scheduler inputs; no real time or network required. */
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "uefi.h"

#define IRQ_SAVE() 0u
#define IRQ_RESTORE(f) ((void)(f))
#define NOVUS_CPU_H
static UINT8 reg, cmos[256];
static unsigned reads;
static void io_out8(UINT16 port, UINT8 v) { assert(port == 0x70); reg = v; }
static UINT8 io_in8(UINT16 port) {
  assert(port == 0x71);
  reads++;
  return cmos[reg];
}

#include "../kernel/irqctx.c"
#include "../kernel/clock.c"
#include "../kernel/rtc.c"
#include "../kernel/net_ntp.c"

static UINT64 mono, ticks;
static UINT8 packet[48];
static netdev_t device;
static net_cfg_t config = {.ip = 1};
static UINT64 test_source(void) { return mono; }
UINT64 cpu_uptime_us(void) { return mono; }
UINT64 sched_ticks(void) { return ticks; }
void kputs(const char *s) { fputs(s, stdout); }
void kputs_dec(UINT64 n) { printf("%llu", (unsigned long long)n); }
netdev_t *net_active(void) { return &device; }
const net_cfg_t *net_cfg(void) { return &config; }
UINT8 net_dhcp_state(void) { return NET_DHCP_BOUND; }
UINT32 net_dns_server(void) { return 0; }
UINT32 net_dns_addr(void) { return 0; }
int net_dns_status(void) { return 0; }
int net_dns_resolve(const char *name) { (void)name; return -1; }
int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *p,
                 UINT32 len) {
  assert(dst == net_ntp_server() && sport == NET_NTP_LOCAL_PORT && dport == 123);
  assert(len == sizeof(packet) && p[0] == 0x23);
  memcpy(packet, p, len);
  return 0;
}

/* kernel/rtc.c persists the timezone through the VFS. The selftest does not
 * mount a filesystem, and "no persistent root" is exactly the branch that
 * keeps the offset in memory, so stub the four VFS entry points to say so. */
int vfs_root_persistent(void) { return 0; }
vfs_fs_t *vfs_root(void) { return NULL; }
int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  (void)fs;
  (void)path;
  (void)buf;
  (void)len;
  return -1;
}
int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  (void)fs;
  (void)path;
  (void)buf;
  (void)len;
  return -1;
}

static void test_rtc(void) {
  rtc_calendar_t date;
  unsigned before;

  clock_init();
  clock_set_source(test_source);
  irqctx_enter();
  assert(!rtc_unix() && !rtc_calendar_read(0, &date) && !reads);
  assert(!clock_refresh_realtime() && irqctx_violations() == 1 && !reads);
  irqctx_leave();
  /* 2038-01-19 03:14:07, binary mode. */
  cmos[11] = 6;
  cmos[0x32] = 20;
  cmos[9] = 38;
  cmos[8] = 1;
  cmos[7] = 19;
  cmos[4] = 3;
  cmos[2] = 14;
  cmos[0] = 7;
  assert(clock_refresh_realtime() && rtc_unix() == 2147483647u);
  cmos[10] = 128;
  assert(!clock_refresh_realtime());
  mono += 1250000000;
  before = reads;
  irqctx_enter();
  assert(rtc_unix() == 2147483648ULL && rtc_calendar_read(0, &date));
  assert(date.year == 2038 && date.second == 8 && before == reads);
  irqctx_leave();
  assert(clock_realtime_ns() == 2147483648250000000LL);
}

static void test_steps(void) {
  UINT64 deadline = clock_deadline_after(mono, 100);
  clock_ts_t ts;

  assert(clock_set_realtime(0) == 0 && !clock_realtime_ns());
  assert(clock_set_realtime(-1) < 0 && clock_set_realtime(LLONG_MAX) < 0);
  assert(clock_set_realtime(CLOCK_EPOCH_MAX_SEC) == 0);
  mono += 99;
  assert(clock_realtime_ns() == CLOCK_EPOCH_MAX_SEC * 1000000000LL);
  rtc_set_unix(ULLONG_MAX);
  assert(rtc_unix() == CLOCK_EPOCH_MAX_SEC);
  rtc_set_unix(2147483649ULL);
  assert(clock_set_realtime(2147483648LL) == 0); /* repeat a second */
  assert(clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.sec == 2147483648LL);
  assert(!clock_deadline_reached(clock_monotonic_ns(), deadline));
  mono -= 50;
  assert(clock_monotonic_ns() == deadline - 1);
  mono += 51;
  assert(clock_deadline_reached(clock_monotonic_ns(), deadline));
  assert(clock_deadline_after(ULLONG_MAX - 1, 2) == ULLONG_MAX);
  assert(clock_ns_from_ticks(ULLONG_MAX) == ULLONG_MAX);
  assert(clock_sec_add_ns(LLONG_MAX - 1, UINT_MAX) == LLONG_MAX);
  assert(clock_sec_add_ns(2147483647, 1000000000) == 2147483648LL);
}

static UINT64 stamp(UINT64 ns) {
  UINT64 seconds = ns / 1000000000 + 2208988800ULL;
  return (seconds << 32) + ((ns % 1000000000) << 32) / 1000000000;
}

/* 20 ms each way and 10 ms server processing. */
static void exchange(INT64 offset) {
  INT64 local = clock_realtime_ns();
  UINT32 server, count = clock_sync_count();
  UINT64 deadline = clock_deadline_after(mono, 50000001);

  net_ntp_tick();
  net_ntp_tick();
  assert(net_ntp_status() == 4 && ntp_get64(packet + 40) == stamp(local));
  server = net_ntp_server();
  packet[0] = 0x24;
  packet[1] = 2;
  memcpy(packet + 24, packet + 40, 8);
  mono += 50000000;
  ntp_put64(packet + 32, stamp(local + offset + 30000000));
  ntp_put64(packet + 40, stamp(local + offset + 20000000));
  net_ntp_input(packet, 48, server, 123u); /* negative processing */
  ntp_put64(packet + 32, stamp(local + offset + 20000000));
  ntp_put64(packet + 40, stamp(local + offset + 30000000));
  net_ntp_input(packet, 48, server ^ 1, 123u);
  net_ntp_input(packet, 47, server, 123u);
  packet[24] ^= 1;
  net_ntp_input(packet, 48, server, 123u);
  packet[24] ^= 1;
  assert(clock_sync_count() == count);
  net_ntp_input(packet, 48, server, 123u);
  assert(net_ntp_status() == 5 && clock_sync_count() == count + 1);
  assert(clock_last_offset_ns() == offset && clock_last_rtt_ns() == 40000000);
  assert(clock_last_sync_mono_ns() == mono);
  assert(!clock_deadline_reached(clock_monotonic_ns(), deadline));
  assert(clock_refresh_realtime());
  assert(clock_realtime_ns() == local + 50000000 + offset);
}

static void test_ntp(void) {
  const UINT64 day = 86400ULL * 1000000000;

  INT64 reference;

  /* Cross the NTP era boundary in flight. Start near tick wrap too. */
  ticks = ULLONG_MAX - 50;
  net_ntp_init();
  net_ntp_tick();
  assert(net_ntp_status() == 1);
  ticks += 100;
  assert(clock_set_realtime_ns(2085978495990000000LL) == 0);
  exchange(250000000);
  assert(clock_drift_ppm() == 0);
  /* A simulated fast oscillator accumulates 432 ms in one day, below
   * the 1 s/day test budget. The same clock is corrected on receipt. */
  reference = clock_realtime_ns() + (INT64)day;
  mono += day + 432000000 - 50000000;
  ticks += 8640000;
  exchange(reference - clock_realtime_ns() - 50000000);
  assert(clock_realtime_ns() == reference);
  assert(clock_last_offset_ns() == -432000000 && clock_drift_ppm() == -5);
  puts("[TIME-TEST] simulated day: -432 ms correction, -5 ppm (budget <1 s/day)");
  assert(clock_set_realtime(2147483648LL) == 0);
  mono += 1;
  clock_ntp_discipline(LLONG_MAX, 1);
  assert(clock_drift_ppm() == 0);
  mono++;
  clock_ntp_discipline(LLONG_MIN, 1);
  assert(clock_drift_ppm() == INT_MIN);
  mono++;
  clock_ntp_discipline(LLONG_MAX, 1);
  assert(clock_drift_ppm() == INT_MAX);
  mono = ULLONG_MAX;
  assert(clock_realtime_ns() == CLOCK_EPOCH_MAX_SEC * 1000000000LL);
  clock_init();
  assert(clock_monotonic_ns() == ULLONG_MAX);
}

int main(void) {
  test_rtc();
  test_steps();
  test_ntp();
  puts("[TIME-TEST] PASS");
  return 0;
}
