/* Host regression for drivers/net/net_http3.c (HTTP/3 over QUIC v1).
 *
 * Offline mode (no arguments) exercises the QPACK static table encoder,
 * QPACK field-section decoder and the RFC 7541 Huffman decoder.
 *
 * End-to-end mode (<port> <root.der> <host> <path> [cookie]) drives the real
 * client over a POSIX UDP socket against scripts/http3-selftest-server.py
 * (aioquic): QUIC Initial/Handshake/1-RTT packet protection, TLS 1.3 handshake
 * with X25519 and WebPKI certificate verification, QPACK response decoding and
 * HTTP/1.1 response synthesis.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>

#include "../drivers/net/net_http3.h"
#include "csprng.h"

/* Include the implementation directly so the offline tests can drive the
 * static QPACK/Huffman helpers, like scripts/net-tcp-selftest.c does. */
#include "../drivers/net/net_http3.c"

void novus_sha256_host(const UINT8 *data, UINT64 len, UINT8 *out);
void novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
    novus_sha256_host(data, len, out);
}
void kputs(const char *s) { fputs(s, stderr); }

static int g_fd = -1;
static struct sockaddr_in g_srv;
static UINT64 g_start_ns;

static UINT64 mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000000000ull + (UINT64)ts.tv_nsec;
}

UINT64 cpu_uptime_us(void) { return (mono_ns() - g_start_ns) / 1000ull; }
void sched_yield(void) { usleep(500); }
UINT64 rtc_unix(void) { return (UINT64)time(NULL); }

void net_tick(void) {
    unsigned char buf[2048];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(g_fd, buf, sizeof(buf), MSG_DONTWAIT,
                             (struct sockaddr *)&from, &fl);
        if (n <= 0) break;
        net_h3_input(buf, (UINT32)n, ntohl(from.sin_addr.s_addr),
                     ntohs(from.sin_port));
    }
}

int net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                 UINT32 len) {
    struct sockaddr_in to = g_srv;
    (void)sport; (void)dport;
    to.sin_addr.s_addr = htonl(dst);
    return sendto(g_fd, data, len, 0, (struct sockaddr *)&to, sizeof(to)) > 0
               ? 0
               : -1;
}

/* ---- offline unit tests -------------------------------------------------- */
static UINT32 g_checks;
static UINT32 g_fails;

static void ok(int cond, const char *name) {
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("FAIL %s\n", name);
    }
}

static int contains(const char *hay, UINT32 hlen, const char *needle) {
    UINT32 nl = (UINT32)strlen(needle), i;
    for (i = 0; i + nl <= hlen; i++) {
        if (memcmp(hay + i, needle, nl) == 0) return 1;
    }
    return 0;
}

static void unit_tests(void) {
    static const UINT8 huff_www[] = {
        0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
    };
    UINT8 dec[64];
    UINT32 dn = 0;
    UINT8 blk[256];
    UINT32 bn = 0;
    UINT8 qreq[512];
    UINT32 qn;

    ok(h3_huff_decode(huff_www, sizeof(huff_www), dec, sizeof(dec), &dn) == 0 &&
           dn == 15 && memcmp(dec, "www.example.com", 15) == 0,
       "huffman decode RFC7541 C.4.1 www.example.com");

    /* Response field section: prefix(0,0), static :status 200 (index 25),
     * literal-with-literal-name x-test: h3-ok. */
    memset(&g_h3, 0, sizeof(g_h3));
    blk[bn++] = 0x00;
    blk[bn++] = 0x00;
    blk[bn++] = (UINT8)(0xc0u | 25u);
    bn += h3_qpack_literal(blk + bn, "x-test", 6u, "h3-ok", 5u);
    ok(h3_qpack_decode(blk, bn) == 0 && g_h3.have_status &&
           g_h3.http_status == 200 &&
           contains(g_h3.headers, g_h3.headers_len, "x-test: h3-ok\r\n"),
       "qpack decode status 200 + literal header");

    qn = h3_build_qpack_request("example.com", 443u, "/hello?q=1", "sid=42",
                                qreq, sizeof(qreq));
    ok(qn > 16 && qreq[0] == 0x00 && qreq[1] == 0x00 &&
           qreq[2] == (UINT8)(0xc0u | 17u) &&
           qreq[3] == (UINT8)(0xc0u | 23u) &&
           contains((const char *)qreq, qn, ":authority") &&
           contains((const char *)qreq, qn, "example.com") &&
           contains((const char *)qreq, qn, "/hello?q=1") &&
           contains((const char *)qreq, qn, "sid=42"),
       "qpack request encoding");

    memset(&g_h3, 0, sizeof(g_h3));
    g_h3.http_status = 200;
    g_h3.body_len = 5;
    memcpy(g_h3.body, "hello", 5);
    memcpy(g_h3.headers, "content-type: text/plain\r\n", 26);
    g_h3.headers_len = 26;
    {
        UINT8 out[256];
        int rc = h3_synthesize(out, sizeof(out));
        ok(rc > 0 && contains((const char *)out, (UINT32)rc, "HTTP/1.1 200 OK\r\n") &&
               contains((const char *)out, (UINT32)rc, "content-type: text/plain\r\n") &&
               contains((const char *)out, (UINT32)rc, "content-length: 5\r\n") &&
               rc >= 5 && memcmp(out + rc - 5, "hello", 5) == 0,
           "HTTP/1.1 response synthesis");
    }
}

static UINT8 *slurp(const char *path, UINT32 *len) {
    FILE *f = fopen(path, "rb");
    long n;
    UINT8 *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    b = (UINT8 *)malloc((size_t)n);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *len = (UINT32)n;
    return b;
}

static int e2e(const char *port_s, const char *root_path, const char *host,
               const char *path, const char *cookie) {
    UINT32 port = (UINT32)atoi(port_s), rlen = 0;
    UINT8 *root = slurp(root_path, &rlen);
    x509_der_t roots[1];
    static UINT8 out[131072];
    int rc;
    UINT8 seed[32];
    UINT32 i;

    if (!root || rlen == 0) {
        fprintf(stderr, "cannot read root %s\n", root_path);
        return 1;
    }
    for (i = 0; i < sizeof(seed); i++) seed[i] = (UINT8)(i * 37u + 11u);
    tls_rng_seed(novus_sha256_host, seed, sizeof(seed));

    g_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_fd < 0) { perror("socket"); return 1; }
    {
        struct sockaddr_in me;
        int fl;
        memset(&me, 0, sizeof(me));
        me.sin_family = AF_INET;
        me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        me.sin_port = htons(4433);
        if (bind(g_fd, (struct sockaddr *)&me, sizeof(me)) != 0) {
            perror("bind");
            return 1;
        }
        fl = fcntl(g_fd, F_GETFL, 0);
        fcntl(g_fd, F_SETFL, fl | O_NONBLOCK);
    }
    memset(&g_srv, 0, sizeof(g_srv));
    g_srv.sin_family = AF_INET;
    g_srv.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_srv.sin_port = htons((uint16_t)port);
    g_start_ns = mono_ns();

    roots[0].der = root;
    roots[0].len = rlen;
    rc = net_http3_get_ex(0x7f000001u, (UINT16)port, host, path, cookie,
                          (UINT64)time(NULL), roots, 1u, out, sizeof(out));
    if (rc <= 0) {
        printf("FAIL e2e %s: rc=%d\n", path, rc);
        return 1;
    }
    if (strcmp(path, "/redirect") == 0) {
        ok(contains((const char *)out, (UINT32)rc, "HTTP/1.1 302 Found\r\n") &&
               contains((const char *)out, (UINT32)rc, "location: /\r\n"),
           "e2e redirect response");
    } else {
        ok(contains((const char *)out, (UINT32)rc, "HTTP/1.1 200 OK\r\n"),
           "e2e response status line");
    }
    if (strcmp(path, "/big") != 0 && strcmp(path, "/redirect") != 0) {
        ok(contains((const char *)out, (UINT32)rc, "x-test: h3-ok\r\n"),
           "e2e response header");
    }
    if (cookie && cookie[0]) {
        char want[256];
        snprintf(want, sizeof(want), "x-req-cookie: %s\r\n", cookie);
        ok(contains((const char *)out, (UINT32)rc, want),
           "e2e request cookie round trip");
    }
    if (strcmp(path, "/big") == 0) {
        ok(rc > 5000 && contains((const char *)out, (UINT32)rc, "XXXXX"),
           "e2e big response body");
    } else if (strcmp(path, "/redirect") != 0) {
        ok(contains((const char *)out, (UINT32)rc, "Hello from HTTP/3"),
           "e2e response body");
    }
    return 0;
}

int main(int argc, char **argv) {
    unit_tests();
    if (argc >= 5) {
        if (e2e(argv[1], argv[2], argv[3], argv[4], argc > 5 ? argv[5] : "")) {
            g_fails++;
        }
    }
    printf("http3-selftest: %u checks, %u failures\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
