/**
 * Novus OS - SHA-384 / SHA-512 (FIPS 180-4).
 *
 * Needed because real CA chains sign intermediates with ecdsa-with-SHA384 /
 * sha384WithRSAEncryption; this tree only had SHA-256 and SHA-1. Both digests
 * share one compression function, so they live in one file.
 */
#ifndef NOVUS_TLS_SHA512_H
#define NOVUS_TLS_SHA512_H

#include "../novu/novu_format.h"

/* SHA-512 of `len` bytes at `data`; out must hold 64 bytes. */
void tls_sha512(const UINT8 *data, UINT64 len, UINT8 out[64]);

/* SHA-384: the SHA-512 core with the SHA-384 IV, truncated to 48 bytes. */
void tls_sha384(const UINT8 *data, UINT64 len, UINT8 out[48]);

#endif /* NOVUS_TLS_SHA512_H */
