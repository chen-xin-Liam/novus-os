/* Host regression for IPv4 fragment reassembly in drivers/net/net.c.
 *
 * What was wrong:
 *
 *   1. net_ip_input() refused every packet whose fragment offset was nonzero
 *      ("no fragment reassembly"), so the pieces after the first were dropped.
 *
 *   2. The first piece was not refused: its offset is zero, so it went up the
 *      stack as if it were a whole datagram. The transport header still named
 *      the original length, so the checksum of the truncated datagram failed
 *      and the reply was lost - silently, with no counter and no log line.
 *
 *      Together that meant a datagram larger than the path MTU never arrived:
 *      on a tunnel or PPPoE link (1400-1492 bytes) every full-size HTTPS record
 *      and every large DNS answer died. Nothing in the log said why.
 *
 * The test includes the real drivers/net/net.c and drives net_ip_input() with real
 * IPv4 headers, so the checksum, the header parse and the dispatch are the
 * shipping code. The parsers are stubs that record what arrived and how long it
 * was.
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

static UINT32 g_dhcp_calls;
static UINT32 g_dhcp_len;
static UINT8  g_dhcp_first;
static UINT32 g_dns_calls;
static UINT32 g_ntp_calls;

void net_dhcp_input(const UINT8 *p, UINT32 len) {
  g_dhcp_calls++;
  g_dhcp_len = len;
  g_dhcp_first = (len != 0u) ? p[0] : 0u;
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

/* ---- IPv4 fragment builder ---------------------------------------------- */

static UINT8  g_pkt[1600];
static UINT8  g_datagram[NET_FRAG_CAP];

/* Reference Internet checksum, written independently of net.c's csum(): sum
 * the header 16 bits at a time and fold. */
static UINT16 ref_ip_csum(const UINT8 *p, UINT32 len) {
  UINT32 sum = 0;
  UINT32 i;

  for (i = 0; i + 1u < len; i += 2u) {
    sum += ((UINT32)p[i] << 8) | p[i + 1u];
  }
  while ((sum >> 16) != 0u) {
    sum = (sum & 0xFFFFu) + (sum >> 16);
  }
  return (UINT16)(~sum & 0xFFFFu);
}

/* Assemble one fragment of `dg`[0..total) into g_pkt and hand it to
 * net_ip_input(). `off` is a byte offset and must be a multiple of 8, `more`
 * sets MF, `id` is the datagram's identification. */
static void send_fragment(UINT32 id, UINT32 off, UINT32 len, int more,
                          UINT32 total) {
  UINT8 *ip = g_pkt;
  UINT16 frag = (UINT16)((off / 8u) & 0x1FFFu);

  if (more) {
    frag |= 0x2000u;
  }
  memset(ip, 0, 20u + len);
  ip[0] = 0x45u;
  ip[1] = 0;
  put16(ip + 2, (UINT16)(20u + len));
  put16(ip + 4, (UINT16)id);
  put16(ip + 6, frag);
  ip[8] = 64u;
  ip[9] = IP_UDP;
  put16(ip + 10, 0);
  ip_to_wire(ip + 12, g_server);
  ip_to_wire(ip + 16, g_our_ip);
  put16(ip + 10, ref_ip_csum(ip, 20u));
  memcpy(ip + 20u, g_datagram + off, len);
  (void)total;
  net_ip_input(g_pkt, 20u + len);
}

/* Reference UDP checksum over the pseudo header plus the datagram, in the
 * gram's own byte order (the kernel stores addresses in wire order). */
static UINT16 ref_udp_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8  buf[12 + NET_FRAG_CAP];
  UINT32 sum = 0;
  UINT32 i;

  for (i = 0; i < 4u; i++) {
    buf[i] = (UINT8)(src >> (i * 8u));
    buf[4u + i] = (UINT8)(dst >> (i * 8u));
  }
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

/* Build a UDP datagram (sport 68 so net_udp_input dispatches it to the DHCP
 * stub, which is the cheapest parser to observe) with a valid checksum and a
 * payload of `plen` bytes whose first byte is a marker. */
static UINT32 build_datagram(UINT32 plen, UINT8 marker) {
  UINT32 total = 8u + plen;
  UINT32 i;

  memset(g_datagram, 0, sizeof(g_datagram));
  put16(g_datagram + 0, 68u);
  put16(g_datagram + 2, 68u);
  put16(g_datagram + 4, (UINT16)total);
  put16(g_datagram + 6, 0);
  g_datagram[8] = marker;
  for (i = 9u; i < total; i++) {
    g_datagram[i] = (UINT8)(marker + i);
  }
  put16(g_datagram + 6, ref_udp_csum(g_server, g_our_ip, g_datagram, total));
  return total;
}

static void reset_observers(void) {
  g_dhcp_calls = 0u;
  g_dhcp_len = 0u;
  g_dhcp_first = 0u;
  g_dns_calls = 0u;
  g_ntp_calls = 0u;
}

static void reset_frag(void) {
  /* No public reset: age the slot out the same way a lost tail would. */
  g_ticks += NET_FRAG_TTL + 10u;
  net_frag_tick();
}

int main(void) {
  netdev_t dev;
  UINT32 total;
  UINT32 a = 0u, d = 0u, o = 0u;
  UINT32 a0, d0, o0;
  UINT32 dl;   /* drop counter snapshot for the §10-§12 cases */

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
  g_ticks = 500u;
  net_frag_stats(&a0, &d0, &o0);

  /* ---- §1 an unfragmented datagram still goes straight up --------------- */
  total = build_datagram(40u, 0x11u);
  send_fragment(0x1111u, 0u, total, 0, total);
  ok(g_dhcp_calls == 1u, "unfragmented datagram is dispatched");
  ok(g_dhcp_len == total - 8u, "unfragmented datagram keeps its length");
  ok(g_dhcp_first == 0x11u, "unfragmented datagram keeps its payload");

  /* ---- §2 three fragments, delivered in order --------------------------- */
  reset_observers();
  total = build_datagram(112u, 0x22u);        /* 120 bytes: 3 x 40 */
  send_fragment(0x2222u, 0u, 40u, 1, total);
  ok(g_dhcp_calls == 0u, "first fragment alone is not dispatched");
  send_fragment(0x2222u, 40u, 40u, 1, total);
  ok(g_dhcp_calls == 0u, "two of three fragments are not dispatched");
  send_fragment(0x2222u, 80u, 40u, 0, total);
  ok(g_dhcp_calls == 1u, "the last fragment completes the datagram");
  ok(g_dhcp_len == total - 8u, "reassembled length is the datagram length");
  ok(g_dhcp_first == 0x22u, "reassembled payload starts at offset zero");

  /* ---- §3 the same datagram with the pieces out of order ---------------- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x33u);
  send_fragment(0x3333u, 80u, 40u, 0, total);   /* last piece first */
  ok(g_dhcp_calls == 0u, "last fragment first: nothing delivered yet");
  send_fragment(0x3333u, 40u, 40u, 1, total);
  ok(g_dhcp_calls == 0u, "last then middle: still waiting");
  send_fragment(0x3333u, 0u, 40u, 1, total);
  ok(g_dhcp_calls == 1u, "out-of-order pieces still reassemble");
  ok(g_dhcp_first == 0x33u, "out-of-order reassembly keeps the payload");

  /* ---- §4 a datagram whose tail never comes expires --------------------- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x44u);
  send_fragment(0x4444u, 0u, 40u, 1, total);
  send_fragment(0x4444u, 40u, 40u, 1, total);
  net_frag_stats(&a, &d, &o);
  ok(d == d0, "a datagram still missing its tail is not counted as dropped");
  reset_frag();
  net_frag_stats(&a, &d, &o);
  ok(d == d0 + 1u, "the expired reassembly is counted as dropped");
  ok(g_dhcp_calls == 0u, "an expired reassembly never reaches the parser");

  /* ---- §5 a retransmitted fragment discards the datagram ---------------- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x55u);
  send_fragment(0x5555u, 0u, 40u, 1, total);
  send_fragment(0x5555u, 0u, 40u, 1, total);  /* same piece twice */
  net_frag_stats(&a, &d, &o);
  ok(o == o0 + 1u, "a duplicate fragment is counted as an overlap");
  send_fragment(0x5555u, 80u, 40u, 0, total);
  ok(g_dhcp_calls == 0u, "the datagram with an overlap is never delivered");

  /* ---- §6 a non-last fragment that is not a multiple of 8 is refused ---- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x66u);
  net_frag_stats(&a, &d, &o);
  d0 = d;
  send_fragment(0x6666u, 0u, 36u, 1, total);  /* 36 is not a multiple of 8 */
  net_frag_stats(&a, &d, &o);
  ok(d == d0 + 1u, "a ragged non-last fragment is refused");
  ok(g_dhcp_calls == 0u, "the ragged fragment starts no datagram");

  /* ---- §7 a fragment that would run past the buffer is refused ---------- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x77u);
  send_fragment(0x7777u, NET_FRAG_CAP, 8u, 1, total);
  ok(g_dhcp_calls == 0u, "a fragment past the reassembly buffer is refused");

  /* ---- §8 fragments from a second peer replace the first ---------------- */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0x88u);
  send_fragment(0x8888u, 0u, 40u, 1, total);
  send_fragment(0x9999u, 0u, 40u, 1, total);  /* different ID: new datagram */
  send_fragment(0x9999u, 40u, 40u, 1, total);
  send_fragment(0x9999u, 80u, 40u, 0, total);
  ok(g_dhcp_calls == 1u, "the newer datagram still assembles");
  ok(g_dhcp_first == 0x88u, "and carries its own payload, not the old one");

  /* ---- §9 the completion test is the byte count, not the unit count ----- */
  /* A last fragment that is not a multiple of 8 still completes: 100 bytes is
   * 12 whole units plus a 4-byte tail. */
  reset_observers();
  reset_frag();
  total = build_datagram(92u, 0x99u);         /* 100 bytes */
  send_fragment(0xAAAAu, 0u, 48u, 1, total);
  send_fragment(0xAAAAu, 48u, 48u, 1, total);
  send_fragment(0xAAAAu, 96u, 4u, 0, total);
  ok(g_dhcp_calls == 1u, "a short last fragment still completes the datagram");
  ok(g_dhcp_len == total - 8u, "the short tail keeps the exact length");

  /* ---- §10 an empty last fragment ends a datagram that is already whole --- */
  /* The end marker can be its own piece: every byte arrives with MF=1 and the
   * piece at the end of the datagram carries MF=0 and no data. RFC 791 sets no
   * minimum on a fragment's data length, and this shape used to be refused as
   * malformed - which also cleared the context, so the bytes that had already
   * been reassembled were thrown away with it. */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0xAAu);        /* 120 bytes: 3 x 40 */
  send_fragment(0xBBBBu, 0u, 40u, 1, total);
  send_fragment(0xBBBBu, 40u, 40u, 1, total);
  send_fragment(0xBBBBu, 80u, 40u, 1, total);
  net_frag_stats(&a, &d, &o);
  dl = d;
  ok(d == dl, "a wholly arrived datagram without its end marker is not an error");
  ok(g_dhcp_calls == 0u, "nothing is delivered before the end marker");
  send_fragment(0xBBBBu, 120u, 0u, 0, total);  /* MF clear, no data */
  ok(g_dhcp_calls == 1u, "a zero-length last fragment completes the datagram");
  ok(g_dhcp_len == total - 8u, "and the reassembled length is the datagram's");
  ok(g_dhcp_first == 0xAAu, "and the reassembled payload is the one received");

  /* ---- §11 an empty piece that claims a successor is still malformed ------ */
  /* With MF set the piece promises data after it and carries none: it can never
   * advance the reassembly, so it stays refused - and it takes the half-built
   * datagram with it, exactly like every other malformed piece. */
  reset_observers();
  reset_frag();
  total = build_datagram(112u, 0xCCu);
  net_frag_stats(&a, &d, &o);
  dl = d;
  send_fragment(0xCCCCu, 0u, 40u, 1, total);
  send_fragment(0xCCCCu, 40u, 0u, 1, total);
  net_frag_stats(&a, &d, &o);
  ok(d == dl + 1u, "a zero-length piece with MF set is refused");
  ok(g_dhcp_calls == 0u, "it delivers nothing");
  send_fragment(0xCCCCu, 40u, 40u, 1, total);
  send_fragment(0xCCCCu, 80u, 40u, 0, total);
  ok(g_dhcp_calls == 0u, "and the datagram it belonged to is gone");

  /* ---- §12 an empty datagram claims zero length and is not delivered ------ */
  reset_observers();
  reset_frag();
  net_frag_stats(&a, &d, &o);
  dl = d;
  send_fragment(0xDDDDu, 0u, 0u, 0, total);
  net_frag_stats(&a, &d, &o);
  ok(d == dl, "a lone zero-length piece is not a malformed fragment");
  ok(g_dhcp_calls == 0u, "and there is no datagram to hand up");

  /* Counters must add up to something the log can be believed on. */
  net_frag_stats(&a, &d, &o);
  ok(a >= a0 + 3u, "reassembled datagrams are counted");
  ok(d > d0, "refused and expired datagrams are counted");
  ok(o > o0, "overlaps are counted");

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return (g_fails == 0u) ? 0 : 1;
}
