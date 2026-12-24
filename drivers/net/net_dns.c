/**
 * Novus OS - DNS resolver (M10 follow-up).
 *
 * One A-record query at a time: build the question name, send it to the
 * server the DHCP lease named, retry three times, then answer with the first
 * A record in the response. Names are not compressed on the way out and only
 * the simple pointer-free form is accepted on the way back, which is all an
 * ordinary recursive resolver needs to say.
 */

#include "kernel.h"
#include "sched.h"
#include "net.h"

#if CONFIG_NOVUS_NET

static UINT32 g_server;
static UINT16 g_id;
static UINT8  g_state; /* 0 idle 1 running 2 ok 3 fail 4 truncated, retry over TCP */
static UINT32 g_addr;
static UINT32 g_deadline;
static UINT8  g_tries;
/* 12-byte header + the longest name the wire form allows (255 bytes,
 * terminator included) + QTYPE/QCLASS. The buffer used to be 160 bytes, which
 * silently capped names at 144 wire bytes - a legal, if unusual, name came
 * back as "bad name" - and the length passed to encode_name() left out the
 * four bytes of QTYPE/QCLASS, so a name that filled the old buffer exactly put
 * those two writes at g_query[160..161], past the end of the array and into
 * the next static (g_qlen). */
#define DNS_QCAP     272u
#define DNS_NAME_MAX 255u
/* State 4: the UDP answer carried TC and the question has to be asked again
 * over TCP. Only a caller in its own context can do that (net_dns_tcp()). */
#define DNS_ST_TC    4u

static UINT8  g_query[DNS_QCAP];
static UINT32 g_qlen;
/* The name asked for, in wire form, so a reply's owner names can be checked
 * against it. The old parser took the first A record in the answer section
 * whatever name it belonged to: one unrelated record, or a server answering a
 * different question, and the caller got that address as if it were the one it
 * asked for. */
static UINT8  g_qname[DNS_NAME_MAX + 1u];
static UINT32 g_qnamelen;

/* CNAME targets are followed up to this many hops; two buffers so the name
 * being chased and the next one do not overlap. */
#define DNS_CHAIN_MAX 8u
static UINT8  g_chain_a[DNS_NAME_MAX + 1u];
static UINT8  g_chain_b[DNS_NAME_MAX + 1u];

void net_dns_set_server(UINT32 ip) { g_server = ip; }

UINT32 net_dns_server(void) { return g_server; }

int    net_dns_status(void) { return (int)g_state; }
UINT32 net_dns_addr(void) { return g_addr; }

static void put16w(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static UINT16 get16w(const UINT8 *p) {
  return (UINT16)(((UINT16)p[0] << 8) | p[1]);
}

/* Wire bytes -> our address type, whose memory order is the wire order. */
static UINT32 ip_from_wire(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

/* "a.b.c" -> 3 a 1 b 1 c 0; returns the encoded length or 0 on a bad name.
 *
 * `cap` covers the terminator as well as the labels, and the wire form may not
 * exceed DNS_NAME_MAX bytes in total (RFC 1035 2.3.4): a name that would is
 * refused here rather than sent as a query no resolver has to answer. One
 * trailing dot is the explicit root label and encodes exactly like the
 * implicit one. */
static UINT32 encode_name(const char *name, UINT8 *out, UINT32 cap) {
  UINT32 n = 0;
  UINT32 i = 0;

  /* An empty string is a caller with no host name, not a query for the root:
   * the old code encoded it as a lone root label and sent it, so every failed
   * URL parse turned into one pointless question to the resolver. */
  if (name[0] == '\0') {
    return 0;
  }
  while (name[i] != '\0') {
    UINT32 start = i;
    UINT32 lbl;

    while (name[i] != '\0' && name[i] != '.') {
      i++;
    }
    lbl = i - start;
    /* An empty label is "a..b" or ".a": nothing legal is spelled that way. */
    if (lbl == 0u || lbl > 63u || n + 1u + lbl + 1u > cap ||
        n + 1u + lbl + 1u > DNS_NAME_MAX) {
      return 0;
    }
    out[n++] = (UINT8)lbl;
    while (start < i) {
      out[n++] = (UINT8)name[start++];
    }
    if (name[i] == '.') {
      i++;
      if (name[i] == '\0') {
        break; /* "example.com." is the root-terminated form of the same name */
      }
    }
  }
  out[n++] = 0u;
  return n;
}

static void dns_send(void) {
  if (g_qlen == 0u || g_server == 0u) {
    return;
  }
  /* A miss on the ARP cache is not fatal: the next tick retries. */
  (void)net_udp_send(g_server, NET_DNS_LOCAL_PORT, 53u, g_query, g_qlen);
}

/*
 * Names that need no query.
 *
 * RFC 6761 6.5: "localhost" names the loopback interface and must be answered
 * locally - a query for it is a round trip no DNS server is required to answer. RFC
 * 3986 3.2.2 lets a host name end in a dot ("example.com." and "example.com"
 * are the same host), so a dotted quad written that way is the same literal.
 *
 * The literal parser used to live inline in the SYS_HTTPS handler and accepted
 * only exactly three dots that were not the last byte. "http://localhost:8099/"
 * and "http://10.0.2.2.:8099/" therefore both went to the resolver, which on a
 * link without a server - or with one that does not know the name - failed the
 * request. The browser had one message for every cause ("connection failed"),
 * so a perfectly valid address read as a broken site.
 *
 * `out` receives the address in the kernel's own form: bytes in memory order,
 * first octet in the low byte (see ip_from_wire/ip_to_wire in net.c).
 */
int net_host_addr(const char *name, UINT32 *out) {
  static const char loop[] = "localhost";
  UINT32 ip = 0u, part = 0u, digits = 0u, dots = 0u, i, len;
  int literal = 1;

  if (name == (const char *)0 || out == (UINT32 *)0) {
    return 0;
  }
  /* "255.255.255.255." is the longest legal spelling: 16 bytes. A byte past
   * the NUL is never read: the loop stops at the terminator first. */
  for (i = 0u; i < 17u; i++) {
    char c = name[i];

    if (c == '\0') {
      break;
    }
    if (i == 16u) {
      literal = 0;
      break;
    }
    if (c >= '0' && c <= '9') {
      part = part * 10u + (UINT32)(c - '0');
      digits++;
      if (part > 255u || digits > 3u) {
        literal = 0;
        break;
      }
    } else if (c == '.') {
      if (digits == 0u) {
        literal = 0; /* "1..2", or a leading dot */
        break;
      }
      if (dots == 3u) {
        /* A fourth dot is the root suffix of an already complete literal, and
         * only the last byte may be one: "1.2.3.4." is the same host,
         * "1.2.3.4.5" is not a literal at all. */
        if (name[i + 1u] != '\0') {
          literal = 0;
        }
        break;
      }
      ip |= part << (8u * dots);
      part = 0u;
      digits = 0u;
      dots++;
    } else {
      literal = 0;
      break;
    }
  }
  if (literal && dots == 3u && digits != 0u) {
    ip |= part << 24;
    *out = ip;
    return 1;
  }
  /* Not a literal: the other name answered without a query is "localhost",
   * optionally root-terminated ("localhost."). Case folding is ASCII only,
   * which is the alphabet DNS names use. */
  len = 0u;
  while (name[len] != '\0' && len < 32u) {
    len++;
  }
  if (len == 9u || len == 10u) {
    int same = 1;

    for (i = 0u; i < 9u; i++) {
      char c = name[i];

      if (c >= 'A' && c <= 'Z') {
        c = (char)(c + 32);
      }
      if (c != loop[i]) {
        same = 0;
      }
    }
    if (same && (len == 9u || name[9] == '.')) {
      *out = 0x0100007Fu; /* 127.0.0.1 */
      return 1;
    }
  }
  return 0;
}

int net_dns_resolve(const char *name) {
  UINT32 n;

  g_addr = 0;
  g_state = 3;
  g_qlen = 0;
  if (net_active() == 0 || net_cfg()->ip == 0u || g_server == 0u) {
    kputs("[DNS] no link or no server\n");
    return -1;
  }
  /* Header: id, flags (RD), qdcount 1, the rest zero. */
  g_id = (UINT16)(sched_ticks() * 37u + 1u);
  g_query[0] = (UINT8)(g_id >> 8);
  g_query[1] = (UINT8)g_id;
  g_query[2] = 0x01u;
  g_query[3] = 0x00u;
  g_query[4] = 0x00u;
  g_query[5] = 0x01u;
  g_query[6] = 0x00u;
  g_query[7] = 0x00u;
  g_query[8] = 0x00u;
  g_query[9] = 0x00u;
  g_query[10] = 0x00u;
  g_query[11] = 0x00u;
  n = 12u + encode_name(name, g_query + 12u, DNS_QCAP - 12u - 4u);
  if (n <= 12u) {
    kputs("[DNS] bad name\n");
    return -1;
  }
  /* The question is the header, the name and four more bytes. encode_name()
   * already leaves room, so this only catches a future change to the two
   * constants above; a query one byte longer than the buffer would otherwise
   * read past g_query in net_udp_send(). */
  if (n + 4u > DNS_QCAP) {
    kputs("[DNS] bad name\n");
    return -1;
  }
  /* Keep the name for the answer check. encode_name() just wrote it at
   * g_query + 12 and n counts the header, so the wire length is n - 12. */
  g_qnamelen = n - 12u;
  {
    UINT32 i;

    for (i = 0; i < g_qnamelen; i++) {
      g_qname[i] = g_query[12u + i];
    }
  }
  put16w(g_query + n, 1u); /* QTYPE A */
  put16w(g_query + n + 2u, 1u); /* QCLASS IN */
  g_qlen = n + 4u;
  g_tries = 0;
  g_deadline = sched_ticks() + 100u;
  g_state = 1;
  dns_send();
  kputs("[DNS] query ");
  kputs(name);
  kputs("\n");
  return 0;
}

void net_dns_tick(void) {
  UINT32 now = sched_ticks();

  if (g_state != 1u || now < g_deadline) {
    return;
  }
  if (++g_tries > 3u) {
    g_state = 3;
    kputs("[DNS] timeout\n");
    return;
  }
  g_deadline = now + 100u;
  dns_send();
}

/* Resend the query in flight, for a caller that is waiting on it in its own
 * context. The tick's retry is one second apart and needs the scheduler to run
 * net_tick for this port; a task blocked inside a syscall cannot count on
 * either. It also matters before the first retry: dns_send() gives up when the
 * ARP entry for the server has aged out (net_send_ip returns -2 and the packet
 * is gone), and nothing else re-arms the lookup, so the first second after a
 * quiet period used to be a silent loss. Returns 1 when a query was resent. */
int net_dns_kick(void) {
  if (g_state != 1u || g_qlen == 0u) {
    return 0;
  }
  dns_send();
  return 1;
}

/* Dotted form for the log; the raw value is stored in wire byte order. */
static void dns_log_ip(UINT32 ip) {
  char   s[16];
  UINT32 n = 0;
  UINT32 i;

  for (i = 0; i < 4u; i++) {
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

/* Decode a (possibly compressed) name at `off` into its uncompressed wire form
 * in `out` (DNS_NAME_MAX + 1 bytes) and report its length through `outlen`.
 * Returns the offset just past the name in the message, or 0 when the name is
 * malformed.
 *
 * This replaced a walk that only measured names: a label whose two top bits
 * were 01 or 10 was added to the offset as if its byte were a length, so a
 * malformed answer sent the parser wandering through the message and it took
 * whatever A record it ran into. Decoding also makes the owner name available,
 * which is what the answer check needs. */
static UINT32 read_name(const UINT8 *p, UINT32 len, UINT32 off, UINT8 *out,
                        UINT32 *outlen) {
  UINT32 n = 0;
  UINT32 next = 0; /* where the message continues after a compressed name */
  UINT32 hops = 0;

  for (;;) {
    UINT8 c;

    if (off >= len) {
      return 0;
    }
    c = p[off];
    if (c == 0u) {
      out[n++] = 0u;
      *outlen = n;
      return (next != 0u) ? next : off + 1u;
    }
    if ((c & 0xC0u) == 0xC0u) {
      UINT32 ptr;

      if (off + 2u > len) {
        return 0;
      }
      ptr = ((UINT32)(c & 0x3Fu) << 8) | (UINT32)p[off + 1u];
      if (next == 0u) {
        next = off + 2u;
      }
      /* A compression pointer may only point at an earlier byte. Anything else
       * is a loop, and the hop cap keeps a chain of pointers to earlier
       * pointers from taking forever. */
      if (ptr >= off || ++hops > DNS_NAME_MAX) {
        return 0;
      }
      off = ptr;
      continue;
    }
    if ((c & 0xC0u) != 0u) {
      return 0; /* 01/10: reserved label type, not a length */
    }
    if (off + 1u + (UINT32)c > len) {
      return 0;
    }
    if (n + 1u + (UINT32)c + 1u > DNS_NAME_MAX + 1u) {
      return 0; /* more than the 255 bytes RFC 1035 allows */
    }
    out[n++] = c;
    {
      UINT32 k;

      for (k = 0; k < (UINT32)c; k++) {
        out[n++] = p[off + 1u + k];
      }
    }
    off += 1u + (UINT32)c;
  }
}

/* Wire-form names compared the way DNS does: case-insensitive in the ASCII
 * letters. Length bytes are 0..63 and never collide with 'A'..'Z'. */
static int name_eq(const UINT8 *a, UINT32 alen, const UINT8 *b, UINT32 blen) {
  UINT32 i;

  if (alen != blen) {
    return 0;
  }
  for (i = 0; i < alen; i++) {
    UINT8 x = a[i];
    UINT8 y = b[i];

    if (x >= (UINT8)'A' && x <= (UINT8)'Z') {
      x = (UINT8)(x + 32u);
    }
    if (y >= (UINT8)'A' && y <= (UINT8)'Z') {
      y = (UINT8)(y + 32u);
    }
    if (x != y) {
      return 0;
    }
  }
  return 1;
}

/* Walk the `count` resource records that begin at `start` and look for the
 * answer to `want`.
 *
 * Returns 1 and stores the address when an A record for `want` turns up, 2 when
 * a CNAME for `want` was found (its decoded target is left in `cname`, and
 * only when `follow` is set), 0 when neither was there, and -1 when a record is
 * malformed. `oname` is the caller's scratch for the owner names.
 *
 * This is used for the answer section and for the additional section. A
 * resolver is allowed to keep the A record of a CNAME target in the
 * additionals - Windows DNS Server has always done it - and this parser only
 * ever walked ANCOUNT, so such a reply became "no A record": the name does
 * exist and the message even carries its address, but the browser reported a
 * failed lookup. Only A records are taken from the additionals; a CNAME there
 * is not followed, so the chase order stays the answer section's. */
static int section_scan(const UINT8 *p, UINT32 len, UINT32 start, UINT32 count,
                        const UINT8 *want, UINT32 wantlen, UINT8 *oname,
                        UINT32 *onamelen, UINT8 *cname, UINT32 *cnamelen,
                        UINT32 *addr, int follow) {
  UINT32 off = start;
  UINT32 i;
  int found = 0;

  for (i = 0; i < count; i++) {
    UINT32 after = read_name(p, len, off, oname, onamelen);
    UINT16 type;
    UINT16 cls;
    UINT16 rdlen;
    UINT32 data;

    if (after == 0u || after + 10u > len) {
      return -1; /* malformed */
    }
    type = get16w(p + after);
    cls = get16w(p + after + 2u);
    rdlen = get16w(p + after + 8u);
    data = after + 10u;
    if (data + (UINT32)rdlen > len) {
      return -1; /* malformed */
    }
    if (cls == 1u && name_eq(oname, *onamelen, want, wantlen)) {
      if (type == 1u && rdlen == 4u) {
        *addr = ip_from_wire(p + data);
        return 1;
      }
      if (follow && type == 5u && found == 0 &&
          read_name(p, len, data, cname, cnamelen) != 0u) {
        found = 2;
      }
    }
    off = data + (UINT32)rdlen;
  }
  return found;
}

/* Parse one response and latch the answer (state 2) or the failure (state 3).
 *
 * `over_tcp` says the message came back on the TCP retry rather than the UDP
 * query: it changes nothing about the sections, only what a TC bit means (see
 * the TC branch below). Separated from net_dns_input() because the TCP path
 * reads the message out of its own buffer, and both have to run the exact same
 * checks - a second parser written for TCP is a second chance to accept an
 * answer the UDP path rejects. */
static void dns_handle(const UINT8 *p, UINT32 len, int over_tcp) {
  UINT8  oname[DNS_NAME_MAX + 1u];
  UINT32 onamelen;
  UINT32 an_start;
  UINT32 ad_start;
  const UINT8 *cur = g_qname;
  UINT32 curlen = g_qnamelen;
  UINT8 *alt = g_chain_a;
  UINT32 altlen = 0;
  UINT32 ancount;
  UINT32 arcount;
  UINT32 i;
  UINT32 pass;
  UINT32 off;

  if (len < 12u) {
    return;
  }
  if (get16w(p) != g_id) {
    return;
  }
  if ((p[2] & 0x80u) == 0u) {
    return; /* not a response */
  }
  /* TC: the server could only fit part of the answer in a UDP message and is
   * telling us to ask over TCP. Treating that as "no A record" - or worse,
   * walking the truncated section and taking whatever survived the cut - was
   * wrong; and so was the next version, which gave up on the name entirely. A
   * CDN name routinely answers with more A records than 512 bytes hold, so
   * those names had no address at all even though the server had answered. The
   * query is now repeated on TCP (DNS_ST_TC, see net_dns_tcp()), which carries
   * the whole message. A message that is still truncated on TCP is a broken
   * server, and only that ends the lookup. */
  if ((p[2] & 0x02u) != 0u) {
    if (over_tcp != 0) {
      g_state = 3;
      kputs("[DNS] truncated over TCP\n");
      return;
    }
    g_state = (UINT8)DNS_ST_TC;
    kputs("[DNS] truncated response, retrying over TCP\n");
    return;
  }
  /* RCODE 3 is NXDOMAIN: the name does not exist, which is a definite answer
   * and not the server failing at something. It used to be logged as "server
   * error", the same line as SERVFAIL and REFUSED. */
  if ((p[3] & 0x0Fu) == 3u) {
    g_state = 3;
    kputs("[DNS] no such name\n");
    return;
  }
  if ((p[3] & 0x0Fu) != 0u) {
    g_state = 3;
    kputs("[DNS] server error\n");
    return;
  }
  /* We always send exactly one question and a resolver has to copy it back; a
   * message without it cannot be matched to what was asked. Ignored rather than
   * failed, so a stray packet does not end the lookup that is still in
   * flight - the retry and the timeout still cover this query. */
  if (get16w(p + 4) == 0u) {
    return;
  }
  off = 12u;
  for (i = 0; i < (UINT32)get16w(p + 4); i++) {
    UINT32 after = read_name(p, len, off, oname, &onamelen);

    if (after == 0u || after + 4u > len) {
      return; /* malformed */
    }
    if (i == 0u &&
        (!name_eq(oname, onamelen, g_qname, g_qnamelen) ||
         get16w(p + after) != 1u || get16w(p + after + 2u) != 1u)) {
      return; /* answered a different question than the one in flight */
    }
    off = after + 4u;
  }
  an_start = off;
  ancount = get16w(p + 6);
  arcount = get16w(p + 8);

  /* Where the additional section begins: just past the answers. Walked once so
   * the chase can look there on every pass without re-walking the records it
   * already read. */
  ad_start = an_start;
  for (i = 0; i < ancount; i++) {
    UINT32 after = read_name(p, len, ad_start, oname, &onamelen);
    UINT32 rdlen;

    if (after == 0u || after + 10u > len) {
      return; /* malformed */
    }
    rdlen = get16w(p + after + 8u);
    if (after + 10u + rdlen > len) {
      return; /* malformed */
    }
    ad_start = after + 10u + rdlen;
  }

  /* A record only counts when its owner name is the name being chased, and a
   * CNAME only counts the same way - it then moves the chase to its target.
   * Records for other names are skipped, and the pass loop lets a target's A
   * record come before or after the CNAME. The additional section is searched
   * for an A record on the same pass (see section_scan). */
  for (pass = 0; pass <= DNS_CHAIN_MAX; pass++) {
    UINT32 addr = 0u;
    int ra;
    int rd = 0;

    ra = section_scan(p, len, an_start, ancount, cur, curlen, oname, &onamelen,
                      alt, &altlen, &addr, pass < DNS_CHAIN_MAX);
    if (ra < 0) {
      return; /* malformed */
    }
    if (ra == 1) {
      g_addr = addr;
      g_state = 2;
      kputs("[DNS] answer ");
      dns_log_ip(g_addr);
      kputs("\n");
      return;
    }
    if (arcount != 0u) {
      rd = section_scan(p, len, ad_start, arcount, cur, curlen, oname,
                        &onamelen, alt, &altlen, &addr, 0);
      if (rd < 0) {
        return; /* malformed */
      }
      if (rd == 1) {
        g_addr = addr;
        g_state = 2;
        kputs("[DNS] answer ");
        dns_log_ip(g_addr);
        kputs("\n");
        return;
      }
    }
    if (ra != 2 && rd != 2) {
      break;
    }
    cur = alt;
    curlen = altlen;
    alt = (alt == g_chain_a) ? g_chain_b : g_chain_a;
  }
  g_state = 3;
  kputs("[DNS] no A record\n");
}

/* The UDP reply said TC. Ask the same question again on a TCP connection to
 * the same server: RFC 1035 4.2.2 puts a 16-bit length in front of the message
 * there, and nothing caps the answer at 512 bytes.
 *
 * This runs in the caller's own context, like the HTTP client does, because the
 * resolver cannot spin inside net_dns_input(): that function is called from the
 * packet dispatch inside net_tick(), and driving the stack recursively from
 * there would re-enter the receive path. The caller that is already waiting for
 * the answer (the browser's DNS wait loop) is the one place where blocking for
 * a few hundred milliseconds is what it was going to do anyway. */
int net_dns_tcp(void) {
  static UINT8 buf[NET_TCP_RX_CAP];
  /* The length prefix plus the question this resolver already built. The
   * question can be up to DNS_QCAP bytes, and net_tcp_send() chunks anything
   * larger than its window, so the whole thing goes in one call. */
  static UINT8 req[DNS_QCAP + 2u];
  UINT32 got = 0;
  UINT32 need = 0;
  UINT64 give_up;
  UINT64 idle_until;

  if (g_state != (UINT8)DNS_ST_TC || g_qlen == 0u || g_server == 0u ||
      g_qlen > DNS_QCAP) {
    return -1;
  }
  /* Length prefix, then the question this resolver already built for UDP. */
  req[0] = (UINT8)(g_qlen >> 8);
  req[1] = (UINT8)g_qlen;
  {
    UINT32 i;

    for (i = 0; i < g_qlen; i++) {
      req[2u + i] = g_query[i];
    }
  }

  net_tcp_close();
  if (net_tcp_open(g_server, 53u, (const UINT8 *)0, 0) != 0) {
    kputs("[DNS] tcp open refused\n");
    g_state = 3;
    return -1;
  }
  give_up = cpu_uptime_us() + 5000000ull;
  while (net_tcp_phase() == NET_TCP_WAIT) {
    UINT64 now = cpu_uptime_us();

    net_tick();
    net_tcp_kick(now);
    sched_yield();
    if (now > give_up) {
      kputs("[DNS] tcp connect timeout\n");
      net_tcp_close();
      g_state = 3;
      return -1;
    }
  }
  if (net_tcp_phase() != NET_TCP_OPEN) {
    kputs("[DNS] tcp connect failed\n");
    net_tcp_close();
    g_state = 3;
    return -1;
  }
  if (net_tcp_send(req, g_qlen + 2u) != 0) {
    kputs("[DNS] tcp send failed\n");
    net_tcp_close();
    g_state = 3;
    return -1;
  }

  /* Read until the length prefix and the message it promises have arrived. The
   * peer is free to split that over as many segments as it likes, so the loop
   * counts bytes rather than reads. */
  give_up = cpu_uptime_us() + 5000000ull;
  idle_until = cpu_uptime_us() + 3000000ull;
  for (;;) {
    UINT32 avail = net_tcp_rx_len();

    if (avail != 0u) {
      const UINT8 *src = net_tcp_rx_data();
      UINT32 take = avail;

      if (take > (UINT32)sizeof(buf) - got) {
        take = (UINT32)sizeof(buf) - got;
      }
      for (UINT32 i = 0; i < take; i++) {
        buf[got + i] = src[i];
      }
      net_tcp_consume(take);
      got += take;
      idle_until = cpu_uptime_us() + 3000000ull;
      if (got >= 2u) {
        need = ((UINT32)buf[0] << 8) | (UINT32)buf[1];
        if (need + 2u > (UINT32)sizeof(buf)) {
          kputs("[DNS] tcp reply too large\n");
          break;
        }
        if (need + 2u <= got) {
          break;
        }
      }
      continue;
    }
    if (net_tcp_phase() != NET_TCP_OPEN || cpu_uptime_us() > idle_until ||
        cpu_uptime_us() > give_up) {
      break;
    }
    net_tick();
    sched_yield();
  }
  net_tcp_close();
  if (got < 2u) {
    kputs("[DNS] tcp reply empty\n");
    g_state = 3;
    return -1;
  }
  need = ((UINT32)buf[0] << 8) | (UINT32)buf[1];
  if (need + 2u > got || need < 12u) {
    kputs("[DNS] tcp reply short\n");
    g_state = 3;
    return -1;
  }
  dns_handle(buf + 2u, need, 1);
  if (g_state != 2u) {
    /* dns_handle() leaves the state alone for a message that is not even an
     * answer to this question; that is still a dead lookup here. */
    g_state = 3;
    return -1;
  }
  return 0;
}

void net_dns_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport) {
  /* `sport` matters: the reply has to come back from the resolver's port on
   * the server that was asked. Only the sender's address used to be checked,
   * so any UDP packet from that host could stand in for the answer. A lookup
   * that has moved on to TCP (DNS_ST_TC) takes no more UDP replies: the TCP
   * answer decides its outcome. */
  if (g_state != 1u || src != g_server || sport != 53u) {
    return;
  }
  dns_handle(p, len, 0);
}

#else

void   net_dns_set_server(UINT32 ip) { (void)ip; }
UINT32 net_dns_server(void) { return 0; }
int    net_dns_resolve(const char *name) { (void)name; return -1; }
int    net_host_addr(const char *name, UINT32 *out) { (void)name; (void)out; return 0; }
int    net_dns_status(void) { return 0; }
UINT32 net_dns_addr(void) { return 0; }
int    net_dns_tcp(void) { return -1; }
void   net_dns_input(const UINT8 *p, UINT32 l, UINT32 s, UINT16 sp) {
  (void)p;
  (void)l;
  (void)s;
  (void)sp;
}
void   net_dns_tick(void) {}
int    net_dns_kick(void) { return 0; }

#endif
