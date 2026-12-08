/**
 * Novus OS - NIST P-384 ECDSA signature verification.
 *
 * P-384 exists here for one concrete reason: real CA chains (Cloudflare's
 * "TLS Issuing ECC CA 3" -> "SSL.com TLS Transit ECC CA R2") sign
 * intermediates with ecdsa-with-SHA384 on a P-384 key, so without this the
 * chain stops at the first intermediate.
 */
#ifndef NOVUS_TLS_P384_H
#define NOVUS_TLS_P384_H

#include "../novu/novu_format.h"

/* Verify ECDSA-P384/SHA-384. All inputs are 48-byte big-endian: the affine
 * public key coordinates qx/qy, the signature scalars r/s, and the SHA-384
 * digest. Returns 0 on success, -1 on failure. */
INT32 tls_p384_ecdsa_verify(const UINT8 qx[48], const UINT8 qy[48],
                            const UINT8 r[48], const UINT8 s[48],
                            const UINT8 hash[48]);

#endif /* NOVUS_TLS_P384_H */
