/**
 * Novus OS - HTTP/3 client over QUIC v1 (RFC 9000/9001/9114/9204).
 *
 * One blocking request at a time, matching https_get_ex: resolve/connect is
 * done by the caller, this module only needs the peer IPv4 address. The
 * response is rendered into the same raw HTTP/1.1-shaped byte stream the
 * browser already parses (status line, headers, body), and the caller falls
 * back to TCP TLS if this returns <= 0.
 */
#ifndef NOVUS_NET_HTTP3_H
#define NOVUS_NET_HTTP3_H

#include "uefi.h"
#include "chain.h"

/* Fixed client UDP port for the single QUIC connection. net_udp_input()
 * delivers replies arriving on this port to net_h3_input(). */
#define NET_H3_LOCAL_PORT 4433u

/* Perform an HTTP/3 GET. Returns the number of bytes written to out (the
 * synthesized HTTP/1.1 response), or <= 0 on failure/timeout. `roots` is the
 * same trust-anchor set used by https_get_ex. `now_unix` may be 0 to use the
 * kernel RTC. */
int net_http3_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                     const char *cookie, UINT64 now_unix,
                     const x509_der_t *roots, UINT32 nroots,
                     UINT8 *out, UINT32 cap);

/* UDP payload entry point called from net_udp_input(). */
void net_h3_input(const UINT8 *data, UINT32 len, UINT32 src, UINT16 sport);

#endif /* NOVUS_NET_HTTP3_H */
