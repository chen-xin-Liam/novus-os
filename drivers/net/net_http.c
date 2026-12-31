/**
 * Novus OS - HTTPS client (see net_http.h).
 */
#include "kernel.h"
#include "cpu.h"
#include "sched.h"
#include "net.h"
#include "net_http.h"
#include "net_http3.h"
#include "rtc.h"
#include "tls13_client.h"
#include "tls12_client.h"
#include "chain.h"
#include "csprng.h"
#include "../lib/novuslib_rs.h"
#include <stddef.h>

/* One connection at a time; the TLS clients and their scratch live in BSS.
 *
 * Trust anchors are described by an array of {der,len} pointing either into
 * the generated cabundle in .rodata (the real vendor roots, ~170 KB, far
 * too large to copy; see tools/cabundle/roots.pem for the current count) or
 * into a small bump buffer for roots installed at runtime (single-root
 * compatibility API and the isolated E2E test anchor). */
static tls13_client_t g_tls13;
static tls12_client_t g_tls12;
static x509_der_t g_roots[NET_HTTP_MAX_ROOTS];
static UINT32 g_nroots;
static UINT8 g_ca_store[8192];
static UINT32 g_ca_store_used;
static int g_rng_ready;

static void ca_reset(void) {
  g_nroots = 0u;
  g_ca_store_used = 0u;
}

static const UINT8 *ca_alloc(const UINT8 *der, UINT32 len) {
  UINT8 *dst;
  UINT32 i;
  if (der == (const UINT8 *)0 || len == 0u ||
      len > sizeof(g_ca_store) - g_ca_store_used) {
    return (const UINT8 *)0;
  }
  dst = g_ca_store + g_ca_store_used;
  for (i = 0; i < len; i++) dst[i] = der[i];
  g_ca_store_used += len;
  return dst;
}

int net_http_ready(void) { return g_nroots != 0u; }

UINT32 net_http_root_count(void) { return g_nroots; }

int net_http_set_ca(const UINT8 *der, UINT32 len) {
  const UINT8 *copy;
  ca_reset();
  copy = ca_alloc(der, len);
  if (copy == (const UINT8 *)0) return -1;
  g_roots[0].der = copy;
  g_roots[0].len = len;
  g_nroots = 1u;
  return 0;
}

int net_http_set_ca_set(const UINT8 *blob, const UINT32 *offs,
                        const UINT32 *lens, UINT32 count) {
  UINT32 i;
  if (blob == (const UINT8 *)0 || offs == (const UINT32 *)0 ||
      lens == (const UINT32 *)0 || count == 0u ||
      count > NET_HTTP_MAX_ROOTS) {
    return -1;
  }
  ca_reset();
  for (i = 0; i < count; i++) {
    if (lens[i] == 0u) return -1;
    g_roots[i].der = blob + offs[i];
    g_roots[i].len = lens[i];
  }
  g_nroots = count;
  return 0;
}

int net_http_add_ca(const UINT8 *der, UINT32 len) {
  const UINT8 *copy;
  if (g_nroots >= NET_HTTP_MAX_ROOTS) return -1;
  copy = ca_alloc(der, len);
  if (copy == (const UINT8 *)0) return -1;
  g_roots[g_nroots].der = copy;
  g_roots[g_nroots].len = len;
  g_nroots++;
  return 0;
}

#ifdef NOVU_RELEASE_PUBKEY
/* Release HTTPS cannot use a guessable boot-time seed. */
static int tls_seed_hardware(UINT8 seed[32]) {
  UINT32 features;
  cpuid(1, 0, NULL, NULL, &features, NULL);
  if (!(features & (1u << 30))) return 0;
  for (UINT32 i = 0; i < 32; i += 8) {
    UINT64 word;
    UINT8 ok = 0;
    for (UINT32 attempt = 0; attempt < 10 && !ok; attempt++) {
      __asm__ volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) : : "cc");
    }
    if (!ok) return 0;
    memcpy(seed + i, &word, sizeof(word));
  }
  return 1;
}
#endif

static void rng_bridge(UINT8 *out, UINT32 len) {
  tls_rng_bytes(out, len);
}

/* Wall clock for certificate validity comes from the global rtc_unix() in
 * rtc.c (declared in rtc.h above). */

static int io_send(void *ctx, const UINT8 *buf, UINT32 len) {
  (void)ctx;
  /* Queue the segment; the network pump below actually transmits it. */
  int r = net_tcp_send(buf, len);
  net_tick(); /* flush queued TX so the peer receives our flight promptly */
  return r;
}

static int io_recv(void *ctx, UINT8 *buf, UINT32 max) {
  /* B-35: this wait used to be bounded by a spin count of two million. Each
   * iteration runs net_tick() and sched_yield(), so on the emulator two
   * million of them is minutes, not a timeout: a handshake that stalls - the
   * peer sent FIN, or the certificate chain failed to chain - left the caller
   * sitting here long enough that the whole service entry looked dead, since
   * the request is served in the caller's own context and every other
   * application's service call queued behind it. The bound belongs on the
   * clock, and it has to be the idle clock: the handshake legitimately waits
   * while a slow link delivers a certificate, but five seconds without a
   * single byte is a peer that is not coming. */
  UINT64 give_up = cpu_uptime_us() + 5000000ull;

  (void)ctx;
  for (;;) {
    UINT32 avail = net_tcp_rx_len();
    if (avail > 0u) {
      const UINT8 *src = net_tcp_rx_data();
      UINT32 take = (avail < max) ? avail : max;
      UINT32 i;
      for (i = 0; i < take; i++) {
        buf[i] = src[i];
      }
      net_tcp_consume(take);
      return (int)take;
    }
    if (net_tcp_phase() == NET_TCP_FAIL || net_tcp_phase() == NET_TCP_IDLE ||
        net_tcp_phase() == NET_TCP_CLOSED) {
      return -1;
    }
    /* The HTTPS handshake is a blocking state machine driven from a scheduler
     * tick, so net_tick() is not otherwise re-invoked while we wait. Pump the
     * network here so queued TX is sent and incoming TCP segments are received
     * (the outer net_tick for this tick has already returned, so this is a
     * fresh, non-reentrant call). */
    net_tick();
    sched_yield();
    if (cpu_uptime_us() > give_up) {
      kputs("[HTTP] tls read idle timeout\n");
      return -1;
    }
  }
}

/* Request line + Host header. `port` goes into the Host header only when it is
 * not the scheme's default: HTTP/1.0 lets a client omit it, but a server on a
 * non-standard port is entitled to reject a request whose Host disagrees with
 * the socket it arrived on, and virtual hosts key off exactly this string. */
static int build_request(char *req, UINT32 cap, const char *host,
                         const char *path, const char *cookie,
                         UINT16 port, UINT16 dflt_port) {
  UINT32 n = 0;
  const char *p;
  char digits[6];
  UINT32 nd = 0;
  UINT16 v = port;

  for (p = "GET "; *p != 0 && n < cap; p++) req[n++] = *p;
  for (p = (path && *path) ? path : "/"; *p != 0 && n < cap; p++) req[n++] = *p;
  for (p = " HTTP/1.1\r\nHost: "; *p != 0 && n < cap; p++) req[n++] = *p;
  for (p = host; *p != 0 && n < cap; p++) req[n++] = *p;
  if (port != dflt_port && port != 0u) {
    if (n < cap) req[n++] = ':';
    while (v > 0u && nd < sizeof(digits)) {
      digits[nd++] = (char)('0' + (v % 10u));
      v = (UINT16)(v / 10u);
    }
    while (nd > 0u && n < cap) req[n++] = digits[--nd];
  }
  /* The session id a dynamic page handed out. It has to travel on the same
   * request that asks for the next page, or a PHP session (and any login)
   * starts over on every click. */
  if (cookie != (const char *)0 && *cookie != 0) {
    for (p = "\r\nCookie: "; *p != 0 && n < cap; p++) req[n++] = *p;
    for (p = cookie; *p != 0 && n < cap; p++) req[n++] = *p;
  }
  /* Declare the two codings the browser can decode. Without this line every
   * server sends the page uncompressed, and a 16 KB response buffer then holds
   * maybe one screen of a modern page; with it, the same buffer carries four or
   * five times the text. A server is still free to ignore the header, which is
   * why the browser also decodes a body that arrives compressed anyway. */
  for (p = "\r\nAccept-Encoding: gzip, deflate"; *p != 0 && n < cap; p++) {
    req[n++] = *p;
  }
  /* Modern sites sniff User-Agent / Accept: without them some WAFs and
   * responsive front ends answer 403 or a bare mobile stub. Ask for the same
   * desktop HTML a browser gets; the renderer still drops tags it doesn't
   * understand. */
  for (p = "\r\nUser-Agent: Mozilla/5.0 (X11; NovusOS x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"; *p != 0 && n < cap; p++) {
    req[n++] = *p;
  }
  for (p = "\r\nAccept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"; *p != 0 && n < cap; p++) {
    req[n++] = *p;
  }
  for (p = "\r\nAccept-Language: zh-CN,zh;q=0.9,en;q=0.8"; *p != 0 && n < cap; p++) {
    req[n++] = *p;
  }
  for (p = "\r\nConnection: close\r\n\r\n"; *p != 0 && n < cap; p++) req[n++] = *p;
  return (int)n;
}

/* Same request without a Cookie header: the entry points that have no session
 * (the updater, the E2E probe) keep their old signatures. */
int https_get(UINT32 ip, UINT16 port, const char *host, const char *path,
              UINT64 now_unix, UINT8 *out, UINT32 cap) {
  return https_get_ex(ip, port, host, path, (const char *)0, now_unix, out, cap);
}

int http_get(UINT32 ip, UINT16 port, const char *host, const char *path,
             UINT8 *out, UINT32 cap) {
  return http_get_ex(ip, port, host, path, (const char *)0, out, cap);
}

static int seed_rng_once(void) {
  if (g_rng_ready) return 1;
  {
    UINT8 seed[32];
#ifdef NOVU_RELEASE_PUBKEY
    if (!tls_seed_hardware(seed)) {
      kputs("[HTTP] release TLS requires hardware randomness\n");
      return 0;
    }
#else
    UINT32 i;
    UINT64 t = sched_ticks();
    for (i = 0; i < 32u; i++) {
      seed[i] = (UINT8)(t >> ((i & 7u) * 8u)) ^ (UINT8)(i * 31u + 7u);
    }
#endif
    tls_rng_seed(novus_rs_sha256, seed, sizeof(seed));
    for (UINT32 i = 0; i < sizeof(seed); i++) ((volatile UINT8 *)seed)[i] = 0;
    g_rng_ready = 1;
  }
  return 1;
}

int https_get_h3_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                    const char *cookie, UINT64 now_unix, UINT8 *out, UINT32 cap) {
  if (out == (UINT8 *)0 || cap == 0u || g_nroots == 0u ||
      host == (const char *)0) {
    kputs("[HTTP] no cabundle\n");
    return -1;
  }
  if (!seed_rng_once()) return -1;
  return net_http3_get_ex(ip, port, host, path, cookie, now_unix,
                          g_roots, g_nroots, out, cap);
}

int https_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                 const char *cookie, UINT64 now_unix, UINT8 *out, UINT32 cap) {
  tls_io_t io;
  char req[1024];
  UINT32 off = 0, rl;
  int rc, got = 0, mode;

  if (out == (UINT8 *)0 || cap == 0u || g_nroots == 0u ||
      host == (const char *)0) {
    kputs("[HTTP] no cabundle\n");
    return -1; /* fail closed without a trust anchor */
  }
  if (!seed_rng_once()) return -1;

  net_tcp_close();
  if (net_tcp_open(ip, port, (const UINT8 *)0, 0) != 0) {
    kputs("[HTTP] tls tcp open refused\n");
    return -1;
  }
  /* Drive the network here too: the probe may run before the scheduler's tick
   * starts pumping net_tick(), and the 3-way handshake only completes once
   * net_tick() processes the peer's SYN-ACK. Without this the connection would
   * never reach OPEN and the TLS client would fail before sending anything.
   * Bounded by the clock rather than by a spin count: the count made the
   * patience of a fetch depend on how fast the host happens to be, so a slow
   * machine (or an ARP miss that needs the tick's retransmit) gave up early. */
  {
    UINT64 give_up = cpu_uptime_us() + 5000000ull;

    while (net_tcp_phase() == NET_TCP_WAIT) {
      UINT64 now = cpu_uptime_us();
      net_tick();
      net_tcp_kick(now);   /* the tick's own retry cannot fire here */
      sched_yield();
      if (now > give_up) {
        kputs("[HTTP] tls connect timeout txrc=");
        kputs_hex((UINT64)(UINT32)net_tcp_tx_rc());
        kputs("\n");
        net_tcp_close();
        return -1;
      }
    }
  }
  if (net_tcp_phase() != NET_TCP_OPEN) {
    kputs("[HTTP] tls connect failed\n");
    net_tcp_close();
    return -1;
  }

  io.send = io_send;
  io.recv = io_recv;
  {
    UINT64 now = (now_unix != 0u) ? now_unix : rtc_unix();
    mode = 1;
    rc = tls13_client_connect_set(&g_tls13, host, io, (void *)0,
                                  g_roots, g_nroots,
                                  now, novus_rs_sha256, rng_bridge);
    if (rc != 0) {
      if (rc == -2) {
        kputs("[HTTP] tls13 negotiated TLS1.2\n");
      } else {
        kputs("[HTTP] tls13 rc=");
        kputs_hex((UINT64)(UINT32)rc);
        kputs("\n");
      }
      /* Fall back to TLS 1.2 on a fresh connection. Every step here used to
       * return -1 silently, so a fallback that never got off the ground looked
       * exactly like a TLS 1.3 failure in the log: the last line the reader saw
       * was "tls13 rc=" and then a bare "-1" from the whole call. */
      net_tcp_close();
      mode = 0;
      if (net_tcp_open(ip, port, (const UINT8 *)0, 0) != 0) {
        kputs("[HTTP] tls12 tcp open refused\n");
        return -1;
      }
      {
        UINT64 give_up = cpu_uptime_us() + 5000000ull;

        while (net_tcp_phase() == NET_TCP_WAIT) {
          UINT64 tick_now = cpu_uptime_us();
          net_tick();
          net_tcp_kick(tick_now);
          sched_yield();
          if (tick_now > give_up) {
            kputs("[HTTP] tls12 connect timeout txrc=");
            kputs_hex((UINT64)(UINT32)net_tcp_tx_rc());
            kputs("\n");
            net_tcp_close();
            return -1;
          }
        }
      }
      if (net_tcp_phase() != NET_TCP_OPEN) {
        kputs("[HTTP] tls12 connect failed\n");
        net_tcp_close();
        return -1;
      }
      rc = tls12_client_connect_set(&g_tls12, host, io, (void *)0,
                                    g_roots, g_nroots,
                                    now, novus_rs_sha256, rng_bridge);
      if (rc != 0) {
        kputs("[HTTP] tls12 rc=");
        kputs_hex((UINT64)(UINT32)rc);
        kputs("\n");
        net_tcp_close();
        return -1;
      }
      mode = 2;
    }
  }

  rl = (UINT32)build_request(req, sizeof(req), host, path, cookie, port,
                             (UINT16)NET_HTTP_PORT_TLS);
  if (mode == 1) {
    rc = tls13_client_write(&g_tls13, (const UINT8 *)req, rl);
  } else {
    rc = tls12_client_write(&g_tls12, (const UINT8 *)req, rl);
  }
  if (rc != 0) {
    kputs("[HTTP] tls write rc=");
    kputs_hex((UINT64)(UINT32)rc);
    kputs("\n");
    net_tcp_close();
    return -1;
  }

  /* The reader only returns what is already decrypted, so a response that
   * arrives in more than one segment ends the read early and the page would
   * be truncated. Wait for further records while the connection is still up,
   * with an idle bound so a silent peer cannot hang the fetch. */
  {
    UINT64 total_until = cpu_uptime_us() + 60000000ull;
    UINT64 idle_until = cpu_uptime_us() + 6000000ull;

    for (;;) {
      if (off >= cap || cpu_uptime_us() > total_until) {
        break;
      }
      if (mode == 1) {
        got = tls13_client_read(&g_tls13, out + off, cap - off);
      } else {
        got = tls12_client_read(&g_tls12, out + off, cap - off);
      }
      if (got > 0) {
        off += (UINT32)got;
        idle_until = cpu_uptime_us() + 6000000ull;
        continue;
      }
      if (got < 0) {
        break;
      }
      if (net_tcp_phase() != NET_TCP_OPEN || cpu_uptime_us() > idle_until) {
        break;
      }
      net_tick();
      sched_yield();
    }
  }
  if (off == 0u) {
    kputs("[HTTP] tls read empty mode=");
    kputs_dec((UINT64)mode);
    kputs(" got=");
    kputs_dec((UINT64)(UINT32)(got < 0 ? -got : got));
    kputs("\n");
  }
  net_tcp_close();
  return (int)off;
}

/* Plain HTTP/1.0 GET over bare TCP: the same request bytes https_get builds,
 * sent without a handshake. There is no certificate and therefore nothing to
 * verify, so this path deliberately does not look at g_nroots - that check
 * belongs to TLS only, and applying it here is what made http:// unreachable. */
int http_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                const char *cookie, UINT8 *out, UINT32 cap) {
  char req[1024];
  UINT32 off = 0, rl;

  if (out == (UINT8 *)0 || cap == 0u || host == (const char *)0 ||
      port == 0u || ip == 0u) {
    return -1;
  }

  net_tcp_close();
  if (net_tcp_open(ip, port, (const UINT8 *)0, 0) != 0) {
    kputs("[HTTP] tcp open refused\n");
    return -1;
  }
  /* Same reason as https_get: the handshake only completes when net_tick()
   * sees the SYN-ACK, and the caller may not be inside a tick yet. */
  {
    UINT64 give_up = cpu_uptime_us() + 5000000ull;

    while (net_tcp_phase() == NET_TCP_WAIT) {
      UINT64 now = cpu_uptime_us();
      net_tick();
      net_tcp_kick(now);
      sched_yield();
      if (now > give_up) {
        UINT8 mac[6];
        kputs("[HTTP] connect timeout txrc=");
        kputs_hex((UINT64)(UINT32)net_tcp_tx_rc());
        kputs(" gw_arp=");
        kputs_dec((UINT64)(net_arp_lookup(net_cfg()->gw, mac) ? 1 : 0));
        kputs("\n");
        net_tcp_close();
        return -1;
      }
    }
  }
  if (net_tcp_phase() != NET_TCP_OPEN) {
    kputs("[HTTP] connect failed\n");
    net_tcp_close();
    return -1;
  }

  rl = (UINT32)build_request(req, sizeof(req), host, path, cookie, port,
                             (UINT16)NET_HTTP_PORT_PLAIN);
  if (net_tcp_send((const UINT8 *)req, rl) != 0) {
    kputs("[HTTP] send failed\n");
    net_tcp_close();
    return -1;
  }
  net_tick(); /* push the request out before waiting for the reply */

  {
    /* Idle deadline rather than a spin count: bytes reset it, so a slow link
     * still delivers a large body while a dead peer is dropped in ~5 s. */
    UINT64 idle_until = cpu_uptime_us() + 5000000ull;

    for (;;) {
      UINT32 avail = net_tcp_rx_len();

      if (avail > 0u) {
        const UINT8 *src = net_tcp_rx_data();
        UINT32 take = (avail < cap - off) ? avail : (cap - off);
        UINT32 i;

        for (i = 0; i < take; i++) {
          out[off + i] = src[i];
        }
        net_tcp_consume(take);
        off += take;
        idle_until = cpu_uptime_us() + 5000000ull;
        if (off >= cap) {
          break;
        }
        continue;
      }
      /* Drain before looking at the phase: the last segment and the FIN can be
       * processed by the same tick, and returning early would drop the body. */
      if (net_tcp_phase() == NET_TCP_FAIL || net_tcp_phase() == NET_TCP_IDLE ||
          net_tcp_phase() == NET_TCP_CLOSED) {
        break;
      }
      net_tick();
      sched_yield();
      if (cpu_uptime_us() > idle_until) {
        kputs("[HTTP] body timeout rx=");
        kputs_dec(net_tcp_rx_len());
        kputs("\n");
        break;
      }
    }
  }
  net_tcp_close();
  return (int)off;
}
