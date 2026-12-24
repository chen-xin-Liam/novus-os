/* Host regression for drivers/net/net_dns.c: the question the resolver puts on the
 * wire, and what it accepts as an answer.
 *
 * What was wrong:
 *
 *  1. The query buffer was 160 bytes and the length handed to encode_name()
 *     left out the four bytes of QTYPE/QCLASS. A name that filled the buffer
 *     exactly put those two 16-bit writes at g_query[160..161] - past the end
 *     of the array and into the next static (g_qlen) - and the query that
 *     followed read past the buffer. Names that came out at 145..255 wire
 *     bytes, which RFC 1035 allows, were reported as "bad name" instead.
 *
 *  2. The name walk treated a label whose top bits were 01/10 as if its byte
 *     were a length, so a malformed answer sent the parser wandering through
 *     the message and it took whatever A record it ran into.
 *
 *  3. A response with TC (truncated) set was parsed anyway and reported as
 *     "no A record", which reads like "this name has no address".
 *
 *  4. Answers were never checked against the question. The first A record in
 *     the answer section was taken whatever name it belonged to, so a reply
 *     for a different name - or one carrying an unrelated record - handed the
 *     caller that address. CNAME chains worked only by accident, because the
 *     target's A record was accepted without being asked for.
 *
 *  5. Only the sender's address was checked, not its port; and RCODE 3
 *     (NXDOMAIN, "this name does not exist") was logged as "server error",
 *     the same line as SERVFAIL and REFUSED.
 *
 * The test includes the real file so the static query buffer is visible, and
 * drives it through a fake link that captures what would be sent.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_dns.c"

/* ---- host stubs ---------------------------------------------------------- */

static net_cfg_t g_cfg;
static netdev_t g_dev;

netdev_t *net_active(void) { return &g_dev; }
const net_cfg_t *net_cfg(void) { return &g_cfg; }

static UINT8  g_out[1024];
static UINT32 g_out_len;
static UINT32 g_out_count;
static UINT32 g_out_sport;
static UINT32 g_out_dport;

int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                 UINT32 len) {
  (void)dst;
  if (len > sizeof(g_out)) {
    return -1;
  }
  memcpy(g_out, data, len);
  g_out_len = len;
  g_out_sport = sport;
  g_out_dport = dport;
  g_out_count++;
  return 0;
}

static UINT64 g_ticks;
UINT64 sched_ticks(void) { return g_ticks; }

/* ---- fake TCP peer -------------------------------------------------------
 *
 * A truncated UDP answer moves the lookup onto a TCP connection to the same
 * server: RFC 1035 4.2.2 prefixes the message with its length there and the
 * 512-byte UDP limit is gone. The resolver drives that connection itself, so
 * the test stands in for it: it records what was asked, hands back whatever
 * response the case installed, and lets the clock move so the read loop's
 * idle bound can expire when a reply is short. */

static UINT8  g_tcp_resp[600];
static UINT32 g_tcp_resplen;
static UINT32 g_tcp_rxoff;
static UINT8  g_tcp_sent[512];
static UINT32 g_tcp_sentlen;
static UINT32 g_tcp_open_ip;
static UINT32 g_tcp_open_port;
static UINT32 g_tcp_open_count;
static UINT32 g_tcp_phase_now;
static UINT64 g_us;

UINT64 cpu_uptime_us(void) { g_us += 1000u; return g_us; }
void sched_yield(void) {}
void net_tick(void) {}

int net_tcp_open(UINT32 ip, UINT16 port, const UINT8 *tx, UINT32 txlen) {
  g_tcp_open_ip = ip;
  g_tcp_open_port = port;
  g_tcp_open_count++;
  g_tcp_phase_now = NET_TCP_OPEN;
  g_tcp_rxoff = 0;
  if (tx != (const UINT8 *)0 && txlen != 0u && txlen <= sizeof(g_tcp_sent)) {
    memcpy(g_tcp_sent, tx, txlen);
    g_tcp_sentlen = txlen;
  }
  return 0;
}
void net_tcp_close(void) { g_tcp_phase_now = NET_TCP_IDLE; }
int  net_tcp_phase(void) { return (int)g_tcp_phase_now; }
int  net_tcp_tx_rc(void) { return 0; }
void net_tcp_kick(UINT64 now_us) { (void)now_us; }
UINT32 net_tcp_rx_len(void) { return g_tcp_resplen - g_tcp_rxoff; }
const UINT8 *net_tcp_rx_data(void) { return g_tcp_resp + g_tcp_rxoff; }
int net_tcp_send(const UINT8 *data, UINT32 len) {
  if (len > sizeof(g_tcp_sent) - g_tcp_sentlen) {
    return -1;
  }
  memcpy(g_tcp_sent + g_tcp_sentlen, data, len);
  g_tcp_sentlen += len;
  return 0;
}
void net_tcp_consume(UINT32 n) {
  if (n > g_tcp_resplen - g_tcp_rxoff) {
    n = g_tcp_resplen - g_tcp_rxoff;
  }
  g_tcp_rxoff += n;
}

/* The log lines are part of what the resolver says: "no such name" and
 * "server error" are different outcomes for the caller. */
static char   g_log[512];
static UINT32 g_loglen;

void kputs(const char *s) {
  while (*s != '\0' && g_loglen + 1u < sizeof(g_log)) {
    g_log[g_loglen++] = *s++;
  }
  g_log[g_loglen] = '\0';
}
void kputs_hex(UINT64 v) { (void)v; }

static void log_reset(void) {
  g_loglen = 0;
  g_log[0] = '\0';
}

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

static void put_be16(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static void reset_link(void) {
  g_out_len = 0;
  g_out_count = 0;
}

/* Build "l1.l2.l3..." with the given label lengths. Returns the string length
 * in bytes, or 0 when the shape would not fit the scratch buffer. */
static UINT32 make_name(char *out, UINT32 cap, const UINT32 *lens, UINT32 n) {
  UINT32 i, k, at = 0;

  for (i = 0; i < n; i++) {
    if (at + lens[i] + 2u > cap) {
      return 0;
    }
    if (i != 0u) {
      out[at++] = '.';
    }
    for (k = 0; k < lens[i]; k++) {
      out[at++] = (char)('a' + (i % 26u));
    }
  }
  out[at] = '\0';
  return at;
}

/* A response for the query in flight: header, one question echoed as a
 * compression pointer, then `ancount` answers built by the caller. */
static UINT32 reply_header(UINT8 *p, UINT8 flags, UINT16 qd, UINT16 an) {
  p[0] = (UINT8)(g_id >> 8);
  p[1] = (UINT8)g_id;
  p[2] = flags;
  p[3] = 0x80u; /* RA */
  put_be16(p + 4, qd);
  put_be16(p + 6, an);
  p[8] = p[9] = p[10] = p[11] = 0;
  return 12u;
}

/* The question section a resolver copies back: the name asked for, spelled out
 * at offset 12 (that is where the real query has it, and the answers below
 * point at it), then QTYPE/QCLASS. */
static UINT32 put_question(UINT8 *p, UINT32 off) {
  UINT32 i;

  for (i = 0; i < g_qnamelen; i++) {
    p[off + i] = g_qname[i];
  }
  off += g_qnamelen;
  put_be16(p + off, 1); /* QTYPE A */
  put_be16(p + off + 2, 1); /* QCLASS IN */
  return off + 4u;
}

static UINT32 put_a_answer(UINT8 *p, UINT32 off, UINT16 type, UINT16 rdlen) {
  p[off + 0] = 0xC0u;
  p[off + 1] = 0x0Cu;
  put_be16(p + off + 2, type);
  put_be16(p + off + 4, 1);
  p[off + 6] = p[off + 7] = p[off + 8] = p[off + 9] = 0; /* TTL */
  put_be16(p + off + 10, rdlen);
  return off + 12u;
}

/* Write `s` (dotted) as an uncompressed wire name; returns the new offset. */
static UINT32 put_name(UINT8 *p, UINT32 off, const char *s) {
  while (*s != '\0') {
    const char *dot = strchr(s, '.');
    UINT32 lbl = (dot != NULL) ? (UINT32)(dot - s) : (UINT32)strlen(s);

    p[off++] = (UINT8)lbl;
    memcpy(p + off, s, lbl);
    off += lbl;
    s += lbl;
    if (*s == '.') {
      s++;
    }
  }
  p[off++] = 0u;
  return off;
}

/* A record header (or any type) whose owner name is written out in full. The
 * rdata is left to the caller at the returned offset. */
static UINT32 put_record(UINT8 *p, UINT32 off, const char *owner, UINT16 type,
                         UINT16 rdlen) {
  off = put_name(p, off, owner);
  put_be16(p + off, type);
  put_be16(p + off + 2, 1); /* class IN */
  p[off + 4] = p[off + 5] = p[off + 6] = p[off + 7] = 0; /* TTL */
  put_be16(p + off + 8, rdlen);
  return off + 10u;
}

static const UINT32 k_peer = 0x0302A8C0u; /* 192.168.2.3, wire order */
static const UINT16 k_sport = 53u;        /* where the resolver answers from */

int main(void) {
  char name[320];
  UINT8 rep[512];
  UINT32 off, rc;

  g_cfg.ip = 0x0201A8C0u; /* 192.168.1.2 */
  g_cfg.mask = 0x00FFFFFFu;
  g_cfg.gw = 0x0101A8C0u;
  memset(&g_dev, 0, sizeof(g_dev));
  net_dns_set_server(k_peer);

  /* 1. The plain case, and the bytes the resolver is supposed to send. */
  reset_link();
  rc = net_dns_resolve("example.com");
  ok(rc == 0, "simple name accepted");
  ok(g_out_count == 1u, "simple name sends one query");
  ok(g_out_len == 12u + 13u + 4u, "simple query length");
  ok(g_out_len == g_qlen, "reported length is what went out");
  ok(g_out[12] == 7u && memcmp(g_out + 13, "example", 7) == 0,
     "first label on the wire");
  ok(g_out[20] == 3u && memcmp(g_out + 21, "com", 3) == 0, "second label");
  ok(g_out[24] == 0u, "root terminator");
  ok(g_out[25] == 0u && g_out[26] == 1u, "QTYPE A after the name");
  ok(g_out[27] == 0u && g_out[28] == 1u, "QCLASS IN after QTYPE");
  ok(g_out_dport == 53u, "sent to the DNS port");
  ok(g_out_sport == NET_DNS_LOCAL_PORT, "sent from the resolver's own port");
  ok((g_out[2] & 0x01u) != 0u && g_out[5] == 1u, "RD set, one question");

  /* 2. "example.com." is the same name, not a second label "" . */
  reset_link();
  ok(net_dns_resolve("example.com.") == 0, "trailing dot accepted");
  ok(g_out_len == 29u && g_out[24] == 0u, "trailing dot encodes the same");

  /* 3. Shapes that are not names. None of them may put a query on the wire. */
  reset_link();
  ok(net_dns_resolve("a..b") == -1, "empty label refused");
  ok(g_out_count == 0u, "empty label sends nothing");
  ok(net_dns_resolve(".") == -1, "bare dot refused");
  ok(net_dns_resolve("") == -1, "empty name refused");

  {
    UINT32 lens[1] = {64u};
    make_name(name, sizeof(name), lens, 1);
    reset_link();
    ok(net_dns_resolve(name) == -1, "64-byte label refused");
    ok(g_out_count == 0u, "64-byte label sends nothing");
  }

  /* 3b. Names that must never reach the resolver: an IPv4 literal (with or
   *     without the root dot, RFC 3986 3.2.2) and "localhost" (RFC 6761 6.5,
   *     the loopback interface). Both used to be sent as queries - the literal
   *     parser sat inline in the SYS_HTTPS handler and only took exactly three
   *     dots that were not the last byte - so "http://10.0.2.2.:8099/" and
   *     "http://localhost:8099/" failed on a link whose resolver did not know
   *     the name, and the browser could only say "connection failed".
   *
   *     Addresses come back in kernel byte order: first octet in the low byte. */
  {
    UINT32 a = 0u;

    reset_link();
    ok(net_host_addr("127.0.0.1", &a) == 1, "loopback literal answered");
    ok(a == 0x0100007Fu, "127.0.0.1 in kernel byte order");
    ok(net_host_addr("10.0.2.2", &a) == 1, "plain literal answered");
    ok(a == 0x0202000Au, "10.0.2.2 in kernel byte order");
    ok(net_host_addr("255.255.255.255", &a) == 1, "all-ones literal answered");
    ok(a == 0xFFFFFFFFu, "255.255.255.255 in kernel byte order");
    ok(net_host_addr("255.255.255.255.", &a) == 1, "16-byte root-terminated literal");
    ok(a == 0xFFFFFFFFu, "root dot does not change the address");
    ok(net_host_addr("10.0.2.2.", &a) == 1, "root dot accepted on a literal");
    ok(a == 0x0202000Au, "root-terminated literal is the same address");
    ok(net_host_addr("1.2.3.04", &a) == 1, "leading zero in a label accepted");
    ok(a == 0x04030201u, "leading zero does not shift the value");

    ok(net_host_addr("1.2.3", &a) == 0, "three labels are not a literal");
    ok(net_host_addr("1.2.3.4.5", &a) == 0, "five labels are not a literal");
    ok(net_host_addr("1..2.3.4", &a) == 0, "empty label refused");
    ok(net_host_addr(".1.2.3.4", &a) == 0, "leading dot refused");
    ok(net_host_addr("256.0.0.1", &a) == 0, "octet above 255 refused");
    ok(net_host_addr("0001.2.3.4", &a) == 0, "four digits in a label refused");
    ok(net_host_addr("1.2.3.4x", &a) == 0, "trailing letter refused");
    ok(net_host_addr("1.2.3.4 ", &a) == 0, "trailing space refused");
    ok(net_host_addr(" 1.2.3.4", &a) == 0, "leading space refused");
    ok(net_host_addr("", &a) == 0, "empty name is not an address");
    ok(net_host_addr("example.com", &a) == 0, "ordinary name needs the resolver");

    ok(net_host_addr("localhost", &a) == 1, "localhost answered without a query");
    ok(a == 0x0100007Fu, "localhost is 127.0.0.1");
    ok(net_host_addr("LOCALHOST", &a) == 1, "localhost is case-folded");
    ok(a == 0x0100007Fu, "folded localhost is 127.0.0.1");
    ok(net_host_addr("LocalHost.", &a) == 1, "root-terminated localhost answered");
    ok(a == 0x0100007Fu, "root-terminated localhost is 127.0.0.1");
    ok(net_host_addr("localhost..", &a) == 0, "a second root dot is not a name");
    ok(net_host_addr("localhostx", &a) == 0, "localhostx is a different name");
    ok(net_host_addr("localhost.example", &a) == 0, "localhost.example goes to DNS");
    ok(g_out_count == 0u, "no query went out for any of these");
  }

  /* 4. A name the old buffer could not hold: 63+63+63+61 = 255 wire bytes. */
  {
    UINT32 lens[4] = {63u, 63u, 63u, 61u};
    make_name(name, sizeof(name), lens, 4);
    reset_link();
    rc = net_dns_resolve(name);
    ok(rc == 0, "255-byte name accepted");
    ok(g_qlen == 12u + 255u + 4u, "255-byte name query length");
    ok(g_qlen <= (UINT32)sizeof(g_query), "255-byte query fits the buffer");
    ok(g_out_len == g_qlen && g_out[12] == 63u, "255-byte name on the wire");
    ok(g_out[12u + 254u] == 0u, "root terminator inside the name");
    ok(g_out[12u + 255u] == 0u && g_out[12u + 256u] == 1u,
       "QTYPE A after a 255-byte name");
    ok(g_out[12u + 257u] == 0u && g_out[12u + 258u] == 1u,
       "QCLASS IN after a 255-byte name");
  }

  /* 5. One byte too long is still refused - and the query length never
   *    exceeds the buffer, which is the invariant that used to break at 146. */
  {
    UINT32 lens[4] = {63u, 63u, 63u, 62u};
    make_name(name, sizeof(name), lens, 4);
    reset_link();
    ok(net_dns_resolve(name) == -1, "256-byte name refused");
    ok(g_out_count == 0u, "256-byte name sends nothing");
  }

  /* 6. The exact boundary the old code overflowed at: a 146-byte wire name.
   *    Under the old arithmetic this produced g_qlen == 162 for a 160-byte
   *    buffer, i.e. a query that read past the array. */
  {
    UINT32 lens[3] = {63u, 63u, 16u};
    make_name(name, sizeof(name), lens, 3);
    reset_link();
    rc = net_dns_resolve(name);
    ok(rc == 0, "146-byte name accepted");
    ok(g_qlen == 12u + 146u + 4u, "146-byte name query length");
    ok(g_qlen <= (UINT32)sizeof(g_query), "146-byte query stays in bounds");
    ok(g_out_len == g_qlen, "146-byte query length on the wire");
    ok(g_out[12u + 146u + 3u] == 1u, "QCLASS is the last byte of the query");
  }

  /* 7. A well-formed answer sets the address. 1.2.3.4 on the wire. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the answer tests");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 1u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 1u, 4u);
  rep[off + 0] = 1u; rep[off + 1] = 2u; rep[off + 2] = 3u; rep[off + 3] = 4u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "A record accepted");
  ok(net_dns_addr() == 0x04030201u, "address stored in wire order");

  /* 8. The same answer from the wrong peer is ignored. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the wrong peer test");
  net_dns_input(rep, off, k_peer ^ 1u, k_sport);
  ok(net_dns_status() == 1, "answer from another host ignored");
  ok(net_dns_addr() == 0u, "no address from another host");

  /* 8b. ...and so is one from the right host but a port other than 53. Only
   *     the address used to be checked. */
  net_dns_input(rep, off, k_peer, 54u);
  ok(net_dns_status() == 1, "answer from another port ignored");
  ok(net_dns_addr() == 0u, "no address from another port");
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "the same answer from the resolver's port is taken");
  ok(net_dns_addr() == 0x04030201u, "address from the resolver's port");

  /* 9. CNAME then A, the CNAME carrying a compressed target: the A record that
   *    matters belongs to the target, not to the question. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the CNAME test");
  off = reply_header(rep, 0x81u, 1u, 2u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 5u, 2u); /* CNAME, rdata is a pointer to 12 */
  rep[off + 0] = 0xC0u;
  rep[off + 1] = 0x0Cu;
  off += 2u;
  off = put_a_answer(rep, off, 1u, 4u);
  rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 9u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "answer after a CNAME accepted");
  ok(net_dns_addr() == 0x0900000Au, "CNAME chain address");

  /* 10. A reserved label type in the question name is a malformed message, not
   *     a length. The old walk added 0x41+1 to the offset, so the "answers"
   *     this test places exactly where that walk lands were accepted as real:
   *     an address out of a message the server never sent in that form. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the reserved-label test");
  off = reply_header(rep, 0x81u, 1u, 1u);
  rep[off + 0] = 0x41u; /* 0b01xxxxxx: reserved, byte value 65 */
  memset(rep + off + 1, 'x', 65);
  off += 66u;
  rep[off + 0] = 0xC0u; /* the name the old walk thought it was reading */
  rep[off + 1] = 0x0Cu;
  put_be16(rep + off + 2, 1); /* QTYPE, where the old walk thought it was */
  put_be16(rep + off + 4, 1);
  off += 6u;
  ok(off == 84u, "the fake answer starts where the old walk landed");
  off = put_a_answer(rep, off, 1u, 4u);
  rep[off + 0] = 6u; rep[off + 1] = 6u; rep[off + 2] = 6u; rep[off + 3] = 6u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 1, "reserved label type aborts the parse");
  ok(net_dns_addr() == 0u, "no address from a malformed message");

  /* 11. A truncated response is its own failure. The answer section here does
   *     hold an A record - a server that set TC and still appended one - and
   *     the old code took it: status 2 with an address out of a message the
   *     server itself said was incomplete. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the TC test");
  off = reply_header(rep, 0x83u, 1u, 1u); /* QR + TC */
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 1u, 4u);
  rep[off + 0] = 6u; rep[off + 1] = 6u; rep[off + 2] = 6u; rep[off + 3] = 6u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 4, "truncated response asks for a TCP retry");
  ok(net_dns_addr() == 0u, "no address from a truncated response");
  /* The lookup has moved to TCP, so a stray UDP message must not decide it. */
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 4, "UDP replies are ignored once the lookup moved to TCP");

  /* 12. An answer that is not 4 bytes of IPv4 is not an address. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the rdlen test");
  off = reply_header(rep, 0x81u, 1u, 1u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 1u, 6u);
  memset(rep + off, 0xAB, 6);
  off += 6u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "wrong rdlen is refused");
  ok(net_dns_addr() == 0u, "no address from a wrong rdlen");

  /* 13. read_name() itself: a plain name decodes, and the malformed shapes are
   *     refused instead of being walked as lengths. */
  {
    UINT8 buf[8] = {0x03u, 'a', 'b', 'c', 0x00u, 0xC0u, 0x00u, 0x00u};
    UINT8 buf2[2] = {0xC0u, 0x0Cu};
    UINT8 buf3[2] = {0x03u, 'a'};
    UINT8 out[DNS_NAME_MAX + 1u];
    UINT32 outlen = 0;

    ok(read_name(buf, sizeof(buf), 0u, out, &outlen) == 5u,
       "a plain name decodes");
    ok(outlen == 5u && out[0] == 3u && out[1] == 'a' && out[4] == 0u,
       "decoded name keeps its wire form");
    ok(read_name(buf, sizeof(buf), 5u, out, &outlen) == 7u,
       "a pointer to an earlier name decodes");
    ok(outlen == 5u && out[1] == 'a', "the pointer expands to the same name");
    ok(read_name(buf2, sizeof(buf2), 0u, out, &outlen) == 0u,
       "a forward pointer is malformed");
    ok(read_name(buf3, sizeof(buf3), 0u, out, &outlen) == 0u,
       "a label past the end is malformed");
    ok(read_name(buf, 1u, 0u, out, &outlen) == 0u, "empty buffer is malformed");
  }

  /* 14. An A record for a name nobody asked about is not the answer. The old
   *     parser took the first A record in the section whatever its owner and
   *     handed back 6.6.6.6 for a question about example.com. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the foreign-owner test");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 1u);
  off = put_question(rep, off);
  off = put_record(rep, off, "evil.test", 1u, 4u);
  rep[off + 0] = 6u; rep[off + 1] = 6u; rep[off + 2] = 6u; rep[off + 3] = 6u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "A record for another name is refused");
  ok(net_dns_addr() == 0u, "no address from a foreign owner");
  ok(strstr(g_log, "no A record") != NULL, "a foreign owner is not an address");

  /* 15. A real chain, written out: example.com CNAME cdn.example.net, then the
   *     A record of the target. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the real chain test");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 2u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 5u, 17u); /* "cdn.example.net" = 17 wire bytes */
  off = put_name(rep, off, "cdn.example.net");
  off = put_record(rep, off, "cdn.example.net", 1u, 4u);
  rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 9u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "the target's A record ends the chain");
  ok(net_dns_addr() == 0x0900000Au, "address from the chain target");

  /* 15b. The same two records the other way round: the target's A record first,
   *      the CNAME second. The chase has to come back for it. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the out-of-order chain");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 2u);
  off = put_question(rep, off);
  off = put_record(rep, off, "cdn.example.net", 1u, 4u);
  rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 9u;
  off += 4u;
  off = put_a_answer(rep, off, 5u, 17u);
  off = put_name(rep, off, "cdn.example.net");
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "a chain in either order is followed");
  ok(net_dns_addr() == 0x0900000Au, "address from the out-of-order chain");

  /* 16. The question the server echoes back is what ties the answer to the
   *     query: a message with no question, or one for another name, is not an
   *     answer to the query in flight. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the no-question test");
  off = reply_header(rep, 0x81u, 0u, 1u);
  off = put_record(rep, off, "example.com", 1u, 4u);
  rep[off + 0] = 5u; rep[off + 1] = 5u; rep[off + 2] = 5u; rep[off + 3] = 5u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 1, "a response without the question is ignored");
  ok(net_dns_addr() == 0u, "no address without the question");

  ok(net_dns_resolve("example.com") == 0, "resolve for the other-question test");
  off = reply_header(rep, 0x81u, 1u, 1u);
  off = put_name(rep, off, "other.test");
  put_be16(rep + off, 1); /* QTYPE A */
  put_be16(rep + off + 2, 1); /* QCLASS IN */
  off += 4u;
  off = put_record(rep, off, "other.test", 1u, 4u);
  rep[off + 0] = 7u; rep[off + 1] = 7u; rep[off + 2] = 7u; rep[off + 3] = 7u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 1, "an answer to another question is ignored");
  ok(net_dns_addr() == 0u, "no address from another question");

  /* 17. Names compare the way DNS compares them: the case a server echoes back
   *     is not a different name. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the case test");
  off = reply_header(rep, 0x81u, 1u, 1u);
  off = put_name(rep, off, "EXAMPLE.COM");
  put_be16(rep + off, 1);
  put_be16(rep + off + 2, 1);
  off += 4u;
  off = put_record(rep, off, "Example.Com", 1u, 4u);
  rep[off + 0] = 8u; rep[off + 1] = 8u; rep[off + 2] = 4u; rep[off + 3] = 4u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "owner names compare case-insensitively");
  ok(net_dns_addr() == 0x04040808u, "address from a differently cased answer");

  /* 18. RCODE 3 is NXDOMAIN - a definite "this name does not exist" - and used
   *     to be logged as "server error", the same line as SERVFAIL. */
  ok(net_dns_resolve("nosuch.example") == 0, "resolve for the NXDOMAIN test");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 0u);
  rep[3] = 0x83u; /* RA + rcode 3 */
  off = put_question(rep, off);
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "NXDOMAIN is a failure");
  ok(strstr(g_log, "no such name") != NULL, "NXDOMAIN says the name is missing");
  ok(strstr(g_log, "server error") == NULL, "NXDOMAIN is not a server error");

  /* 18b. SERVFAIL still is one. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the SERVFAIL test");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 0u);
  rep[3] = 0x82u; /* RA + rcode 2 */
  off = put_question(rep, off);
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "SERVFAIL is a failure");
  ok(strstr(g_log, "server error") != NULL, "SERVFAIL says server error");

  /* 19. The A record of a CNAME target kept in the additional section. Windows
   *     DNS Server answers this way: ANCOUNT holds only the CNAME and the
   *     address rides in ARCOUNT. The parser used to walk ANCOUNT alone, so the
   *     lookup ended as "no A record" although the message carried the address
   *     of the very name it had just been pointed at. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the additional-A test");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 1u);
  put_be16(rep + 8, 1u); /* ARCOUNT */
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 5u, 17u); /* CNAME -> cdn.example.net */
  off = put_name(rep, off, "cdn.example.net");
  off = put_record(rep, off, "cdn.example.net", 1u, 4u);
  rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 9u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "A record in the additional section is taken");
  ok(net_dns_addr() == 0x0900000Au, "address from the additional section");

  /* 20. The same address with no answer records at all: the additionals are
   *     searched for the chased name on their own. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the bare additional");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 0u);
  put_be16(rep + 8, 1u);
  off = put_question(rep, off);
  off = put_record(rep, off, "example.com", 1u, 4u);
  rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 7u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 2, "additional-only answer accepted");
  ok(net_dns_addr() == 0x0700000Au, "address from an additional-only answer");

  /* 21. ...but only for the name being chased. An A record for some other host
   *     in the additionals is not this name's address. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the foreign additional");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 1u);
  put_be16(rep + 8, 1u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 5u, 17u);
  off = put_name(rep, off, "cdn.example.net");
  off = put_record(rep, off, "evil.test", 1u, 4u);
  rep[off + 0] = 6u; rep[off + 1] = 6u; rep[off + 2] = 6u; rep[off + 3] = 6u;
  off += 4u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "foreign additional record is not the answer");
  ok(net_dns_addr() == 0u, "no address from a foreign additional");

  /* 22. A CNAME in the additionals is not followed: the chase belongs to the
   *     answer section, and a message with no A record still has no address. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the additional-CNAME");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 0u);
  put_be16(rep + 8, 1u);
  off = put_question(rep, off);
  off = put_record(rep, off, "example.com", 5u, 17u);
  off = put_name(rep, off, "cdn.example.net");
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 3, "an additional CNAME is not followed");
  ok(net_dns_addr() == 0u, "no address from an additional CNAME");

  /* 23. A malformed additional record aborts the parse; the lookup stays in
   *     flight for the retry instead of answering with something else. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the torn additional");
  log_reset();
  off = reply_header(rep, 0x81u, 1u, 1u);
  put_be16(rep + 8, 1u);
  off = put_question(rep, off);
  off = put_a_answer(rep, off, 5u, 17u);
  off = put_name(rep, off, "cdn.example.net");
  off = put_record(rep, off, "cdn.example.net", 1u, 4u);
  /* the rdlen says 4 but only two bytes are there */
  rep[off + 0] = 10u; rep[off + 1] = 0u;
  off += 2u;
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 1, "a torn additional record aborts the parse");
  ok(net_dns_addr() == 0u, "no address from a torn additional record");

  /* 24. A truncated UDP answer is finished over TCP: the same question goes to
   *     the same server on port 53, prefixed with its length, and the full
   *     answer that comes back is what the caller gets. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the TCP retry");
  log_reset();
  off = reply_header(rep, 0x83u, 1u, 0u); /* QR + TC, nothing else */
  off = put_question(rep, off);
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 4, "TC leaves the lookup waiting for TCP");
  ok(strstr(g_log, "retrying over TCP") != NULL, "the log says the retry is over TCP");
  {
    UINT32 qlen = g_qlen;
    UINT32 alen;

    off = reply_header(rep, 0x81u, 1u, 1u);
    off = put_question(rep, off);
    off = put_a_answer(rep, off, 1u, 4u);
    rep[off + 0] = 10u; rep[off + 1] = 0u; rep[off + 2] = 0u; rep[off + 3] = 5u;
    off += 4u;
    alen = off;
    g_tcp_resp[0] = (UINT8)(alen >> 8);
    g_tcp_resp[1] = (UINT8)alen;
    memcpy(g_tcp_resp + 2, rep, alen);
    g_tcp_resplen = alen + 2u;
    g_tcp_rxoff = 0;
    g_tcp_sentlen = 0;
    g_tcp_open_count = 0;
    g_tcp_open_ip = 0;
    g_tcp_open_port = 0;
    g_us = 0;

    ok(net_dns_tcp() == 0, "net_dns_tcp finishes the truncated lookup");
    ok(net_dns_status() == 2, "the TCP answer latches state 2");
    ok(net_dns_addr() == 0x0500000Au, "address out of the TCP answer");
    ok(g_tcp_open_count == 1u, "one TCP connection was opened");
    ok(g_tcp_open_ip == k_peer, "TCP retry goes to the server that answered");
    ok(g_tcp_open_port == 53u, "TCP retry uses the DNS port");
    ok(g_tcp_sentlen == qlen + 2u, "the TCP request is the question plus a length");
    ok(g_tcp_sent[0] == (UINT8)(qlen >> 8) && g_tcp_sent[1] == (UINT8)qlen,
       "the length prefix is the query length");
    ok(memcmp(g_tcp_sent + 2, g_query, qlen) == 0,
       "the TCP payload is the question already built for UDP");
  }

  /* 25. A TCP reply that promises more bytes than it delivers, or a message
   *     shorter than a DNS header, is a failure - not an answer with a zero
   *     address. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the short TCP reply");
  off = reply_header(rep, 0x83u, 1u, 0u);
  off = put_question(rep, off);
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 4, "TC again leaves the lookup waiting for TCP");
  g_tcp_resp[0] = 0u;
  g_tcp_resp[1] = 100u; /* promises 100 bytes */
  memcpy(g_tcp_resp + 2, rep, off); /* delivers fewer */
  g_tcp_resplen = off + 2u;
  g_tcp_rxoff = 0;
  g_us = 0;
  ok(net_dns_tcp() == -1, "a short TCP reply fails the lookup");
  ok(net_dns_status() == 3, "a short TCP reply leaves state 3");
  ok(net_dns_addr() == 0u, "no address from a short TCP reply");

  /* 26. A server that still sets TC on TCP has nothing more to give: that is a
   *     failure, and it must not loop back into another retry. */
  ok(net_dns_resolve("example.com") == 0, "resolve for the TC-over-TCP reply");
  off = reply_header(rep, 0x83u, 1u, 0u);
  off = put_question(rep, off);
  net_dns_input(rep, off, k_peer, k_sport);
  ok(net_dns_status() == 4, "TC before the TCP retry");
  { UINT32 alen;
    log_reset();
    off = reply_header(rep, 0x83u, 1u, 0u);
    off = put_question(rep, off);
    alen = off;
    g_tcp_resp[0] = (UINT8)(alen >> 8);
    g_tcp_resp[1] = (UINT8)alen;
    memcpy(g_tcp_resp + 2, rep, alen);
    g_tcp_resplen = alen + 2u;
    g_tcp_rxoff = 0;
    g_us = 0;
    ok(net_dns_tcp() == -1, "TC over TCP fails the lookup");
    ok(net_dns_status() == 3, "TC over TCP leaves state 3");
    ok(strstr(g_log, "truncated over TCP") != NULL, "the log says the TCP answer was truncated");
  }

  printf("%u checks, %u failures\n", g_checks, g_fails);
  return g_fails == 0u ? 0 : 1;
}
