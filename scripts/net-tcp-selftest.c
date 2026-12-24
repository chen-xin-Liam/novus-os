/* Host regression for drivers/net/net_tcp.c: what the client does with a segment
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

#include "../drivers/net/net_tcp.c"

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

/* The connection identity now mixes the real clock, which keeps running while a
 * service call has the scheduler tick stopped. */
static UINT64 g_us;
UINT64 cpu_uptime_us(void) { return g_us; }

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

/* The request every connection in this test sends. It is long enough to be
 * acknowledged in pieces, which is what the retransmit checks below need. */
static const UINT8 g_req[] = "GET / HTTP/1.0\r\n\r\n";
#define REQ_LEN (sizeof(g_req) - 1u)

static UINT32 g_syn_seq;   /* ISN this client picked, as seen on the wire */

/* Push the connection to ESTABLISHED through a real SYN / SYN-ACK exchange:
 * the SYN that went out carries the ISN, so the SYN-ACK acknowledges it. */
static void handshake_tx(const UINT8 *tx, UINT32 txlen) {
  UINT8 seg[64];
  UINT32 syn_seq;
  UINT32 len;

  g_cfg.ip = NET_IP(10, 0, 2, 15);
  g_cfg.mask = NET_IP(255, 255, 255, 0);
  g_cfg.gw = NET_IP(10, 0, 2, 1);
  g_ticks = 1000;

  net_tcp_open(NET_IP(10, 0, 2, 2), 80, tx, txlen);
  syn_seq = be32(g_out + 4);
  g_syn_seq = syn_seq;
  g_server_sport = 80;

  /* SYN-ACK: peer ISN 0x40000000, acknowledging our SYN. */
  len = mkseg(seg, 80, (UINT16)(g_out[0] << 8 | g_out[1]), 0x40000000u,
              syn_seq + 1u, 0x12u, 0, 0);
  net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
  g_server_seq = 0x40000001u;
}

static void handshake(void) {
  handshake_tx(g_req, REQ_LEN);
}

static void feed_data(const UINT8 *data, UINT32 dlen) {
  UINT8 seg[1600];
  UINT32 len = mkseg(seg, (UINT16)g_server_sport, (UINT16)(g_out[0] << 8 | g_out[1]),
                     g_server_seq, 0u, 0x18u, data, dlen);
  net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
  g_server_seq += dlen;
}

/* Pure ACK from the server, acknowledging `ack`. */
static void feed_ack(UINT32 ack) {
  UINT8 seg[64];
  UINT32 len = mkseg(seg, (UINT16)g_server_sport,
                     (UINT16)(g_out[0] << 8 | g_out[1]), g_server_seq, ack,
                     0x10u, 0, 0);
  net_tcp_input(seg, len, NET_IP(10, 0, 2, 2));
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

  /* 3. A partial ACK means the peer took only the head of the request. The
   *    retransmit that follows has to start at the unacknowledged edge and
   *    carry the tail that is still owed - the old code pushed g_tx from byte
   *    zero at that sequence number, so the peer received the head of the
   *    request a second time in place of the bytes it was missing and the
   *    request body arrived corrupted. */
  {
    UINT32 acked;
    UINT32 tail = REQ_LEN - 5u;

    net_tcp_close();
    handshake();
    if (net_tcp_phase() != NET_TCP_OPEN) {
      printf("FAIL partial-ack: handshake phase=%d\n", net_tcp_phase());
      return 2;
    }
    acked = g_syn_seq + 1u + 5u;
    feed_ack(acked);
    g_ticks += 500u;
    net_tcp_tick();
    ok(be32(g_out + 4) == acked, "retransmit starts at the unacked edge");
    ok(g_out_len == 20u + tail, "retransmit carries only the missing tail");
    ok(memcmp(g_out + 20, g_req + 5u, tail) == 0,
       "retransmit payload is the unacked tail");
  }

  /* 4. Once the whole request is acknowledged there is nothing left to resend:
   *    the client is waiting for the reply, which may take longer than one
   *    retransmit period. The old tick counted those empty periods as failed
   *    retries and tore the connection down after three of them, so any reply
   *    slower than ~3 s came back as "timeout". */
  {
    UINT32 i;

    net_tcp_close();
    handshake();
    if (net_tcp_phase() != NET_TCP_OPEN) {
      printf("FAIL reply-wait: handshake phase=%d\n", net_tcp_phase());
      return 2;
    }
    feed_ack(g_syn_seq + 1u + REQ_LEN);
    for (i = 0; i < 10u; i++) {
      g_ticks += 200u;
      net_tcp_tick();
    }
    ok(net_tcp_phase() == NET_TCP_OPEN,
       "acked request keeps waiting for a slow reply");
  }

  /* 5. A TLS-style send keeps its bytes in the caller's buffer, not in g_tx.
   *    When such a segment goes unacknowledged the retransmit must not put the
   *    (empty or unrelated) g_tx content on the wire at the edge; it may only
   *    send a bare ACK so the peer's retransmit timer fires. */
  {
    static const UINT8 blob[120] = "record";

    net_tcp_close();
    handshake_tx((const UINT8 *)0, 0u);
    if (net_tcp_phase() != NET_TCP_OPEN) {
      printf("FAIL tls-send: handshake phase=%d\n", net_tcp_phase());
      return 2;
    }
    ok(net_tcp_send(blob, sizeof(blob)) == 0, "tls-style send accepted");
    g_ticks += 500u;
    net_tcp_tick();
    ok(g_out_len == 20u, "no stale payload is resent without a buffer");
    ok((g_out[13] & 0x08u) == 0u, "retransmit carries no PSH data");
  }

  /* 6. Fill the receive buffer, then hand it a 100-byte segment when only a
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
    UINT32 guard = 0u;

    net_tcp_close();
    handshake();
    if (net_tcp_phase() != NET_TCP_OPEN) {
      printf("FAIL window: handshake phase=%d\n", net_tcp_phase());
      return 2;
    }
    for (i = 0; i < sizeof(chunk); i++) {
      chunk[i] = (UINT8)('a' + (i % 26u));
    }
    while (NET_TCP_RX_CAP - net_tcp_rx_len() >= sizeof(chunk) && guard++ < 64u) {
      feed_data(chunk, sizeof(chunk));
    }
    while (NET_TCP_RX_CAP - net_tcp_rx_len() >= 10u && guard++ < 4096u) {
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

  /* 7. Two connections opened back to back - the TLS 1.3 -> 1.2 fallback, a
   *    redirect chain, an F5 retry - must not reuse the same 4-tuple and ISN.
   *    The old code took both from sched_ticks(), and a service call runs with
   *    the timer tick stopped, so the second connection was byte-for-byte the
   *    first one's SYN: a peer holding the closed connection in TIME_WAIT read
   *    it as a retransmission and never answered, which is what the browser
   *    showed as "tls12 connect timeout" with an empty txrc. */
  {
    UINT16 sport_a;
    UINT16 sport_b;
    UINT32 iss_a;
    UINT32 iss_b;
    UINT16 old_a;
    UINT16 old_b;

    g_ticks = 1000u;
    g_us = 5000000u;
    net_tcp_close();
    net_tcp_open(NET_IP(10, 0, 2, 2), 443, (const UINT8 *)0, 0u);
    sport_a = (UINT16)(((UINT16)g_out[0] << 8) | g_out[1]);
    iss_a = be32(g_out + 4);
    net_tcp_close();
    net_tcp_open(NET_IP(10, 0, 2, 2), 443, (const UINT8 *)0, 0u);
    sport_b = (UINT16)(((UINT16)g_out[0] << 8) | g_out[1]);
    iss_b = be32(g_out + 4);

    ok(sport_a != sport_b, "reconnect picks a new source port");
    ok(iss_a != iss_b, "reconnect picks a new ISN");
    ok(sport_a >= 41000u && sport_a < 61000u, "source port is in the dynamic range");
    ok(sport_b >= 41000u && sport_b < 61000u, "second source port is in the dynamic range");

    /* Counter-evidence: the retired formula derives both from the frozen tick,
     * so it hands out the identical tuple twice no matter how much time passed
     * on the wall clock. */
    old_a = (UINT16)(40000u + (sched_ticks() & 0x3FFu));
    g_us += 60000000u;
    old_b = (UINT16)(40000u + (sched_ticks() & 0x3FFu));
    ok(old_a == old_b, "frozen tick reused the same port before the fix");
  }

  printf("[NET-TCP-TEST] %u checks, %u failures\n", g_checks, g_fails);
  return g_fails == 0u ? 0 : 1;
}
