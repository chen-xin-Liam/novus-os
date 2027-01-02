/* Host regression for the UDP datagram checks in drivers/net/net.c.
 *
 * What was wrong:
 *
 *  1. net_udp_input() never looked at the UDP checksum. A single flipped bit
 *     in transit - or a datagram planted by another host on the same LAN -
 *     was handed straight to the DHCP, DNS and NTP parsers as if it were
 *     intact. Every other receive path in the stack already verified its own
 *     checksum (IPv4 header, ICMP, TCP); UDP was the one hole.
 *
 *  2. The length field in the UDP header was never read. The IP total length
 *     decided how many bytes a parser got, so a datagram could claim one size
 *     and deliver another: short datagrams were padded by the Ethernet frame
 *     (frames below 60 bytes are padded, and the padding went to the parser as
 *     payload), and oversized datagrams were cut by the IP length with no
 *     error at all.
 *
 *  3. net_udp_send() transmitted a zero checksum, which RFC 768 defines as
 *     "not computed". Nothing on the wire could therefore verify our
 *     datagrams, and a strict peer is entitled to discard them.
 *
 * The test includes the real drivers/net/net.c and drives both directions through
 * the real code: a fake NIC records what the send path emits, and the parsers
 * are stubbed so a dispatch can be counted and its payload length checked.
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

/* Parsers are stubs: what matters here is whether they were called and with
 * how many bytes, not what they parse. */
static UINT32 g_dhcp_calls;
static UINT32 g_dhcp_len;
static UINT32 g_dns_calls;
static UINT32 g_ntp_calls;

void net_dhcp_input(const UINT8 *p, UINT32 len) {
  (void)p;
  g_dhcp_calls++;
  g_dhcp_len = len;
}
void net_dhcp_tick(void) {}
void net_dns_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  (void)p; (void)len; (void)src; (void)sport;
  g_dns_calls++;
}
void net_dns_tick(void) {}
void net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  (void)sport;
  (void)p; (void)len; (void)src;
  g_ntp_calls++;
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

#define MAXFRAMES 4

static UINT8  g_frame[MAXFRAMES][1600];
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

static const UINT8  g_our_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const UINT32 g_our_ip = NET_IP(10, 0, 2, 15);
static const UINT32 g_server = NET_IP(10, 0, 2, 2);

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

/* ---- datagram helpers ---------------------------------------------------- */

static UINT8 g_msg[256];

/* Reference checksum, written independently of drivers/net/net.c: assemble the
 * pseudo header and the datagram into one buffer and sum its 16 bit big-endian
 * words, folding once at the end. */
static UINT16 ref_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8  buf[12 + 1600];
  UINT32 sum = 0;
  UINT32 i;

  buf[0] = (UINT8)(src);
  buf[1] = (UINT8)(src >> 8);
  buf[2] = (UINT8)(src >> 16);
  buf[3] = (UINT8)(src >> 24);
  buf[4] = (UINT8)(dst);
  buf[5] = (UINT8)(dst >> 8);
  buf[6] = (UINT8)(dst >> 16);
  buf[7] = (UINT8)(dst >> 24);
  buf[8] = 0u;
  buf[9] = 17u;
  buf[10] = (UINT8)(len >> 8);
  buf[11] = (UINT8)len;
  memcpy(buf + 12, seg, len);
  for (i = 0; i + 1u < 12u + len; i += 2u) {
    sum += ((UINT32)buf[i] << 8) | buf[i + 1u];
  }
  if (((12u + len) & 1u) != 0u) {
    sum += (UINT32)buf[12u + len - 1u] << 8;
  }
  while ((sum >> 16) != 0u) {
    sum = (sum & 0xFFFFu) + (sum >> 16);
  }
  return (UINT16)(~sum & 0xFFFFu);
}

/* Build a datagram in g_msg. `len_field` overrides the header length (0 means
 * "the real one"), `cks_mode` 0 leaves the field zero, 1 computes it, 2 plants
 * a wrong value. */
static UINT32 build_udp(UINT16 sport, UINT16 dport, const UINT8 *payload,
                        UINT32 plen, UINT16 len_field_override, UINT8 cks_mode,
                        UINT32 extra_tail) {
  UINT32 total = 8u + plen;
  UINT16 field = (len_field_override != 0u) ? len_field_override
                                            : (UINT16)total;
  UINT32 i;

  memset(g_msg, 0, sizeof(g_msg));
  put16(g_msg + 0, sport);
  put16(g_msg + 2, dport);
  put16(g_msg + 4, field);
  put16(g_msg + 6, 0);
  for (i = 0; i < plen; i++) {
    g_msg[8u + i] = payload[i];
  }
  if (cks_mode == 1u) {
    put16(g_msg + 6, ref_csum(g_server, g_our_ip, g_msg, total));
  } else if (cks_mode == 2u) {
    put16(g_msg + 6, (UINT16)(ref_csum(g_server, g_our_ip, g_msg, total) ^ 0x5A5Au));
  }
  for (i = 0; i < extra_tail; i++) {
    g_msg[total + i] = 0xEEu; /* Ethernet padding, never part of the datagram */
  }
  return total + extra_tail;
}

int main(void) {
  netdev_t dev;
  UINT8    payload[16];
  UINT32   n;
  UINT32   i;

  memset(&dev, 0, sizeof(dev));
  strcpy(dev.name, "fake0");
  dev.link = NET_LINK_ETHER;
  dev.state = NET_STATE_UP;
  dev.mtu = 1500u;
  memcpy(dev.mac, g_our_mac, 6);
  dev.send = fake_send;
  dev.poll = fake_poll;
  net_register(&dev);
  net_dhcp_apply(g_our_ip, NET_IP(255, 255, 255, 0), g_server);
  reset_frames();
  g_ticks = 100u;

  for (i = 0; i < sizeof(payload); i++) {
    payload[i] = (UINT8)(0x40u + i);
  }

  /* ---- §1 a datagram with a good checksum reaches its parser -------------- */
  n = build_udp(68u, 68u, payload, 12u, 0u, 1u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 1u, "good checksum: datagram is dispatched");
  ok(g_dhcp_len == 12u, "good checksum: payload is 12 bytes");

  /* ---- §2 a flipped bit in the payload is refused ------------------------ */
  g_msg[8u + 3u] ^= 0x01u;
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 1u, "flipped payload byte: not dispatched");
  {
    UINT32 ok_n = 0, bad_len = 0, bad_csum = 0;

    net_udp_stats(&ok_n, &bad_len, &bad_csum);
    ok(bad_csum == 1u, "flipped payload byte: counted as a checksum error");
    ok(ok_n == 1u, "flipped payload byte: not counted as delivered");
  }

  /* ---- §3 a corrupted checksum field is refused -------------------------- */
  n = build_udp(68u, 68u, payload, 12u, 0u, 2u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 1u, "wrong checksum field: not dispatched");

  /* ---- §4 a zero checksum is "not computed" and is accepted -------------- */
  n = build_udp(68u, 68u, payload, 12u, 0u, 0u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 2u, "zero checksum (RFC 768 not-computed) is accepted");

  /* ---- §5 a length field larger than the datagram is refused ------------- */
  n = build_udp(68u, 68u, payload, 12u, 40u, 1u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 2u, "length field beyond the segment: not dispatched");

  /* ---- §6 a length field below the header size is refused ---------------- */
  n = build_udp(68u, 68u, payload, 12u, 4u, 1u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 2u, "length field below 8: not dispatched");
  {
    UINT32 ok_n = 0, bad_len = 0, bad_csum = 0;

    net_udp_stats(&ok_n, &bad_len, &bad_csum);
    ok(bad_len == 2u, "both bad lengths are counted");
    /* One from the flipped byte in §2, one from the planted checksum in §3:
     * a datagram rejected for its length must not also be charged to the
     * checksum counter. */
    ok(bad_csum == 2u, "checksum counter did not move for bad lengths");
  }

  /* ---- §7 trailing frame padding is not payload -------------------------- */
  /* 4 byte payload, 20 bytes of padding behind it, correct checksum over the
   * real datagram only. */
  n = build_udp(68u, 68u, payload, 4u, 0u, 1u, 20u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 3u, "padded frame: datagram is dispatched");
  ok(g_dhcp_len == 4u, "padded frame: parser sees 4 bytes, not 24");

  /* ---- §8 the same padding with a length that includes it fails ---------- */
  n = build_udp(68u, 68u, payload, 4u, 32u, 1u, 0u);
  net_udp_input(g_msg, n, g_server);
  ok(g_dhcp_calls == 3u, "length that swallows padding: refused");

  /* ---- §9 the send path emits a real checksum ---------------------------- */
  reset_frames();
  ok(net_udp_send(0xFFFFFFFFu, 68u, 67u, payload, 16u) == 0,
     "broadcast send succeeds");
  ok(g_fcount == 1u, "one frame leaves the stack");
  if (g_fcount >= 1u) {
    const UINT8 *f = g_frame[0];
    const UINT8 *ip = f + 14;
    const UINT8 *seg;
    UINT32       seglen;
    UINT16       sent;

    ok(f[12] == 0x08u && f[13] == 0x00u, "frame is IPv4");
    ok(ip[9] == 17u, "IP protocol is UDP");
    seg = ip + ((UINT32)(ip[0] & 0x0Fu) * 4u);
    seglen = get16(ip + 2) - ((UINT32)(ip[0] & 0x0Fu) * 4u);
    ok(seglen == 8u + 16u, "UDP part is header plus payload");
    ok(get16(seg + 4) == seglen, "length field matches the datagram");
    sent = get16(seg + 6);
    ok(sent != 0u, "checksum is computed, not left at zero");
    /* Put the field back into the datagram and verify it the way a receiver
     * does: pseudo header plus datagram must fold to zero. */
    ok(ref_csum(g_our_ip, 0xFFFFFFFFu, seg, seglen) == 0u,
       "the peer's own check on our datagram folds to zero");
    ok(g_flen[0] == 14u + 20u + 8u + 16u, "frame length is exact");
  }

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return (g_fails == 0u) ? 0 : 1;
}
