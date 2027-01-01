/**
 * Novus OS - HTTPS client over the minimal TCP stack (TLS 1.3 / 1.2).
 *
 * The TLS clients (security/tls/) drive net_tcp through a tls_io_t adapter.
 * Trust anchors are installed at boot from the generated cabundle (a set of
 * real vendor roots). Until at least one anchor is installed https_get fails
 * closed rather than trusting everything.
 */
#ifndef NOVUS_NET_HTTP_H
#define NOVUS_NET_HTTP_H

#include "uefi.h"

#define NET_HTTP_MAX 131072u
/* 148 production vendor roots + a few spare slots (E2E test anchor). */
#define NET_HTTP_MAX_ROOTS 192u

/* Install a single trusted root (DER, copied into a bounded buffer). Kept for
 * compatibility and for the isolated QEMU test anchor. */
int net_http_set_ca(const UINT8 *der, UINT32 len);

/* Install a set of trust anchors described by a flat DER blob plus an
 * offset/length table (see security/novu/cabundle.c). The DER bytes are NOT
 * copied: they stay in the image's read-only data. */
int net_http_set_ca_set(const UINT8 *blob, const UINT32 *offs,
                        const UINT32 *lens, UINT32 count);

/* Append one more anchor (DER copied into a bounded slot). Used only by the
 * E2E build to add the QEMU test CA; returns -1 when the set is full. */
int net_http_add_ca(const UINT8 *der, UINT32 len);

/* Number of installed trust anchors. */
UINT32 net_http_root_count(void);

/* Perform a GET and write the response body into out[cap]. Returns the body
 * length, or -1. `now_unix` feeds certificate validity checking. `cookie` is a
 * `Cookie:` header value ("" or NULL for none): dynamic pages hand out a
 * session id in Set-Cookie and expect it on every later request. */
int https_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                 const char *cookie, UINT64 now_unix, UINT8 *out, UINT32 cap);

/* Same, no cookies. */
int https_get(UINT32 ip, UINT16 port, const char *host, const char *path,
              UINT64 now_unix, UINT8 *out, UINT32 cap);

/* HTTP/3 (QUIC v1 over UDP) GET. Returns >0 on success with the same
 * HTTP/1.1-shaped byte stream as https_get_ex, or -1 on failure so the caller
 * can fall back to the TCP TLS path. Requires the installed cabundle. */
int https_get_h3_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                    const char *cookie, UINT64 now_unix, UINT8 *out, UINT32 cap);

/* Perform a plain HTTP/1.0 GET over bare TCP and write the raw response (status
 * line, headers, body) into out[cap]. Same request bytes as https_get; there is
 * no handshake and no trust anchor to check, which is what an http:// URL
 * means. Returns the byte count, or -1. */
int http_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                const char *cookie, UINT8 *out, UINT32 cap);

int http_get(UINT32 ip, UINT16 port, const char *host, const char *path,
             UINT8 *out, UINT32 cap);

/* Default ports: https_get is normally called with 443, http_get with 80. The
 * Host header gains a ":port" suffix whenever the port is not the default. */
#define NET_HTTP_PORT_TLS   443u
#define NET_HTTP_PORT_PLAIN 80u

int net_http_ready(void);

#endif /* NOVUS_NET_HTTP_H */
