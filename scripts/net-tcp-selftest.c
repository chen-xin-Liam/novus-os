/* Host regression for kernel/net_tcp.c: what the client does with a segment
 * that does not belong to the stream.
 *
 * Two things were wrong in net_tcp_input():
 *
 *  1. The TCP checksum was never verified. A segment whose bytes were damaged
 *     on the way in was copied into the receive buffer and ACKed, so a page
 *     could render half a sentence of garbage with no error anywhere.
 *
 *  2. The receive edge advanced by the whole segment even when the receive
 *     buffer only had room for part of it. The bytes that did not fit were
 *     dropped, but the ACK said they had arrived, so the peer never resent
 *     them: on a peer that overruns the advertised window the middle of the
 *     reply disappears while every counter says "received".
 *
 * The test drives the real file (included below) with a fake link: segments are
 * built here with an independent checksum implementation, and what goes out on
 * the wire is captured so the ACK numbers can be checked.
 */

#include <stdio.h>
#include <string.h>

#include "../kernel/net_tcp.c"

/* ---- host stubs ---------------------------------------------------------- */

static net_cfg_t g_cfg;
static netdev_t g_dev;

netdev_t *net_active(void) { return &g_dev; }
const net_cfg_t *net_cfg(void) { return &g_cfg; }

static UINT8 g_out[1600];
static UINT32 g_out_len;
static UINT32 g_out_count;

int net_send_ip(UINT32 dst, UINT8 proto, const UINT8 *payload, UINT32 len) {
  (void)dst; (void)proto;
  if (len > sizeof(g_out)) {
    return -1;
  }
  memcpy(g_out, payload, len);
  g_out_len = len;
  g_out_count++;
  return 0;
}

static UINT64 g_ticks;
UINT64 sched_ticks(void) { return g_ticks; }

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }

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

static UINT32 be32(const UINT8 *p) {
  return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | p[3];
}

static void put_be16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static void put_be32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 24);
  p[1] = (UINT8)(v >> 16);
  p[2] = (UINT8)(v >> 8);
  p[3] = (UINT8)v;
}

/* An independent one's-complement sum over the pseudo header and the segment,
 * written the slow obvious way so it cannot share a mistake with csum_tcp(). */
static UINT32 own_sum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8 ph[12];
  UINT32 sum = 0;
  UINT32 i;

  ph[0] = (UINT8)(src & 0xFF);
  ph[1] = (UINT8)((src >> 8) & 0xFF);
  ph[2] = (UINT8)((src >> 16) & 0xFF);
  ph[3] = (UINT8)((src >> 24) & 0xFF);
  ph[4] = (UINT8)(dst & 0xFF);
  ph[5] = (UINT8)((dst >> 8) & 0xFF);
  ph[6] = (UINT8)((dst >> 16) & 0xFF);
  ph[7] = (UINT8)((dst >> 24) & 0xFF);
  ph[8] = 0;
  ph[9] = 6;
  ph[10] = (UINT8)(len >> 8);
  ph[11] = (UINT8)len;

  for (i = 0; i < 12u; i += 2u) {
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
  return sum;
}

static UINT16 own_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  return (UINT16)(~own_sum(src, dst, seg, len) & 0xFFFFu);
}

/* Build a segment from the server to the client. The checksum goes in last,
 * over the finished header and payload. */
static UINT32 mkseg(UINT8 *seg, UINT16 sport, UINT16 dport, UINT32 seq,
                    UINT32 ack, UINT8 flags, const UINT8 *data, UINT32 dlen) {
  UINT32 i;
  UINT32 len = 20u + dlen;

  put_be16(seg + 0, sport);
  put_be16(seg + 2, dport);
  put_be32(seg + 4, seq);
  put_be32(seg + 8, ack);
  seg[12] = 0x50u;
  seg[13] = flags;
  put_be16(seg + 14, 4096u);
  put_be16(seg + 16, 0u);
  put_be16(seg + 18, 0u);
  for (i = 0; i < dlen; i++) {
    seg[20u + i] = data[i];
  }
  put_be16(seg + 16, own_csum(g_cfg.ip, NET_IP(10, 0, 2, 2), seg, len));
  return len;
}

static UINT32 g_server_sport;
static UINT32 g_server_seq;

/* Push the connection to ESTABLISHED through a real SYN / SYN-ACK exchange:
 * the SYN that went out carries the ISN, so the SYN-ACK acknowledges it. */
static void handshake(void) {
  static const UINT8 req[] = "GET / HTTP/1.0\r\n\r\n";
  UINT8 seg[64];
  UINT32 syn_seq;
  UINT32 len;

  g_cfg.ip = NET_IP(10, 0, 2, 15);
  g_cfg.mask = NET_IP(255, 255, 255, 0);
  g_cfg.gw = NET_IP(10, 0, 2, 1);
  g_ticks = 1000;

  net_tcp_open(NET_IP(10, 0, 2, 2), 80, req, sizeof(req) - 1u);
  syn_seq = be32(g_out + 4);
  g_server_sport = 80;

  /* SYN-ACK: peer ISN 0x40000000, acknowledging our SYN. */
  len = mkseg(seg, 80, (UINT16)(g_out[0] << 8 | g_out[1]), 0x40000000u,
              syn_seq + 1u, 0x12u, 0, 0);
  net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
  g_server_seq = 0x40000001u;
}

static void feed_data(const UINT8 *data, UINT32 dlen) {
  UINT8 seg[1600];
  UINT32 len = mkseg(seg, (UINT16)g_server_sport, (UINT16)(g_out[0] << 8 | g_out[1]),
                     g_server_seq, 0u, 0x18u, data, dlen);
  net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
  g_server_seq += dlen;
}

int main(void) {
  handshake();
  if (net_tcp_phase() != NET_TCP_OPEN) {
    printf("FAIL handshake: phase=%d\n", net_tcp_phase());
    return 2;
  }

  /* 1. A well-formed segment is accepted. */
  {
    static const UINT8 body[] = "hello novus";
    feed_data(body, 11u);
    ok(net_tcp_rx_len() == 11u, "valid segment accepted");
    ok(memcmp(net_tcp_rx_data(), body, 11u) == 0, "valid segment bytes");
  }

  /* 2. The same segment with one payload byte flipped must not reach the
   *    buffer. Before the fix the checksum was ignored, so the bytes landed
   *    and the client ACKed them. */
  {
    static const UINT8 body[] = "corrupt me";
    UINT8 seg[64];
    UINT32 len = mkseg(seg, (UINT16)g_server_sport,
                       (UINT16)(g_out[0] << 8 | g_out[1]), g_server_seq, 0u, 0x18u,
                       body, 10u);
    UINT32 before = net_tcp_rx_len();
    UINT32 before_acks = g_out_count;
    seg[20] ^= 0x01u; /* checksum now stale */
    net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
    ok(net_tcp_rx_len() == before, "corrupt segment is not buffered");
    ok(g_out_count == before_acks, "corrupt segment is not ACKed");
    /* The stream edge must not move either: the peer still owes these bytes.
     * Hand it a clean copy of the same 10 bytes and check the ACK it answers
     * with - if the corrupt segment had moved the edge, the clean copy would
     * look out of order and the ACK would sit 10 bytes ahead. */
    {
      UINT8 probe[64];
      UINT32 plen = mkseg(probe, (UINT16)g_server_sport,
                          (UINT16)(g_out[0] << 8 | g_out[1]), g_server_seq, 0u,
                          0x18u, body, 10u);
      net_tcp_input(probe, plen, NET_IP(10, 0, 2, 2));
      ok(be32(g_out + 8) == g_server_seq + 10u, "corrupted bytes still owed");
      ok(net_tcp_rx_len() == before + 10u, "resend of same bytes is accepted");
    }
    g_server_seq += 10u;
  }

  /* 3. Fill the receive buffer, then hand it a 100-byte segment when only a
   *    few bytes of window are left. Only what fits may be acknowledged; the
   *    rest has to stay "owed" so the peer resends it. */
  {
    UINT8 chunk[300];
    UINT8 seg[400];
    UINT32 i;
    UINT32 free_before;
    UINT32 seq_before;
    UINT32 acked;
    UINT32 len;

    for (i = 0; i < sizeof(chunk); i++) {
      chunk[i] = (UINT8)('a' + (i % 26u));
    }
    while (NET_TCP_RX_CAP - net_tcp_rx_len() >= sizeof(chunk)) {
      feed_data(chunk, sizeof(chunk));
    }
    while (NET_TCP_RX_CAP - net_tcp_rx_len() >= 10u) {
      feed_data(chunk, 10u);
    }
    ok(NET_TCP_RX_CAP - net_tcp_rx_len() < 10u, "buffer nearly full");

    free_before = NET_TCP_RX_CAP - net_tcp_rx_len();
    seq_before = g_server_seq;
    len = mkseg(seg, (UINT16)g_server_sport, (UINT16)(g_out[0] << 8 | g_out[1]),
                seq_before, 0u, 0x18u, chunk, 100u);
    net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
    acked = be32(g_out + 8);
    ok(net_tcp_rx_len() == NET_TCP_RX_CAP, "buffer fills to capacity");
    ok(acked == seq_before + free_before,
       "only the bytes that fit are acknowledged");
  }

  printf("[NET-TCP-TEST] %u checks, %u failures\n", g_checks, g_fails);
  return g_fails == 0u ? 0 : 1;
}
