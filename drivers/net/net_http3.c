/**
 * Novus OS - HTTP/3 client over QUIC v1 (RFC 9000/9001/9114/9204).
 *
 * A bounded single-connection implementation: QUIC Initial/Handshake/1-RTT
 * packet protection (AES-128-GCM or ChaCha20-Poly1305), TLS 1.3 handshake
 * with X25519 and WebPKI certificate verification, QPACK static-table
 * encoding/decoding (Huffman literals included), SETTINGS and a single GET
 * request on stream 0. The response is synthesized into the HTTP/1.1-shaped
 * raw byte stream the browser already consumes; on any failure the caller
 * falls back to the existing TCP TLS client.
 */
#include "kernel.h"
#include "cpu.h"
#include "sched.h"
#include "net.h"
#include "net_http.h"
#include "net_http3.h"
#include "rtc.h"
#include "aes.h"
#include "gcm.h"
#include "chacha20poly1305.h"
#include "hkdf.h"
#include "hmac.h"
#include "x25519.h"
#include "tls13_keys.h"
#include "tls13_msg.h"
#include "x509.h"
#include "chain.h"
#include "rsa.h"
#include "p256.h"
#include "asn1.h"
#include "csprng.h"
#include "../lib/novuslib_rs.h"
#include "net_http3_tables.h"
#include <stddef.h>

#define H3_CRYPTO_MAX 16384u
#define H3_RX_MAX     131072u
#define H3_BODY_MAX   131072u
#define H3_HDR_MAX    16384u
#define H3_RXQ_SLOTS  16u
#define H3_PKT_MAX    1600u

#define H3_LEVEL_INITIAL   0
#define H3_LEVEL_HANDSHAKE 1
#define H3_LEVEL_APP       2
#define H3_LEVELS          3

#define H3_QUIC_VERSION 0x00000001u

/* QUIC frame types. */
#define H3_FRAME_PADDING          0x00u
#define H3_FRAME_PING             0x01u
#define H3_FRAME_ACK              0x02u
#define H3_FRAME_ACK_ECN          0x03u
#define H3_FRAME_RESET_STREAM     0x04u
#define H3_FRAME_STOP_SENDING     0x05u
#define H3_FRAME_CRYPTO           0x06u
#define H3_FRAME_NEW_TOKEN        0x07u
#define H3_FRAME_STREAM           0x08u
#define H3_FRAME_MAX_DATA         0x10u
#define H3_FRAME_MAX_STREAM_DATA  0x11u
#define H3_FRAME_MAX_STREAMS_BIDI 0x12u
#define H3_FRAME_MAX_STREAMS_UNI  0x13u
#define H3_FRAME_DATA_BLOCKED     0x14u
#define H3_FRAME_STREAM_DATA_BLK  0x15u
#define H3_FRAME_STREAMS_BLK_BIDI 0x16u
#define H3_FRAME_STREAMS_BLK_UNI  0x17u
#define H3_FRAME_NEW_CID          0x18u
#define H3_FRAME_RETIRE_CID       0x19u
#define H3_FRAME_PATH_CHALLENGE   0x1au
#define H3_FRAME_PATH_RESPONSE    0x1bu
#define H3_FRAME_CONN_CLOSE       0x1cu
#define H3_FRAME_CONN_CLOSE_APP   0x1du
#define H3_FRAME_HANDSHAKE_DONE   0x1eu

/* HTTP/3 frame types. */
#define H3_HTTP_DATA       0x00u
#define H3_HTTP_HEADERS    0x01u
#define H3_HTTP_SETTINGS   0x04u
#define H3_HTTP_GOAWAY     0x07u

typedef struct {
    UINT8 key[32];
    UINT8 iv[12];
    UINT8 hp[32];
    UINT32 key_len;
    UINT32 hp_len;
    UINT16 suite;
    int ready;
    UINT64 largest_rx;
} h3_keyset_t;

typedef struct {
    int active;
    UINT32 peer_ip;
    UINT16 peer_port;
    UINT8 scid[20];
    UINT8 scid_len;
    UINT8 dcid[20];        /* current destination CID (server chosen) */
    UINT8 dcid_len;
    UINT8 init_dcid[20];   /* original destination CID from first Initial */
    UINT8 init_dcid_len;
    UINT8 server_scid[20];
    UINT8 server_scid_len;
    UINT8 token[256];
    UINT32 token_len;
    UINT8 retry_scid[20];
    UINT8 retry_scid_len;
    int retried;

    UINT8 rxq_data[H3_RXQ_SLOTS][H3_PKT_MAX];
    UINT16 rxq_len[H3_RXQ_SLOTS];
    UINT32 rxq_src[H3_RXQ_SLOTS];
    UINT16 rxq_sport[H3_RXQ_SLOTS];
    UINT8 rxq_head, rxq_tail;

    h3_keyset_t init_c, init_s;
    h3_keyset_t hs_c, hs_s;
    h3_keyset_t ap_c, ap_s;
    UINT16 suite;

    /* TLS handshake state. */
    int tls_state;         /* 0 wait SH, 1 wait EE..Finished, 2 done */
    UINT8 priv[32], pub[32];
    UINT8 client_random[32], session_id[32];
    tls_hash_t hash;
    UINT8 c_hs_secret[32], s_hs_secret[32];
    UINT8 master[32];
    UINT8 th2[32], th3[32], th4[32];
    UINT8 client_finished[4 + 32];
    UINT8 leaf_buf[4096];
    const UINT8 *leaf_der;
    UINT32 leaf_len;
    const x509_der_t *roots;
    UINT32 nroots;
    UINT64 now_unix;
    const char *host;
    UINT8 server_tp_initial_cid[20];
    UINT8 server_tp_initial_len;
    int tp_got_initial;
    UINT8 server_tp_odcid[20];
    UINT8 server_tp_odcid_len;
    int tp_got_odcid;
    int alpn_ok;
    int need_finish;
    int finish_sent;

    /* Crypto stream reassembly per encryption level. */
    UINT8 crypto_data[H3_LEVELS][H3_CRYPTO_MAX];
    UINT8 crypto_valid[H3_LEVELS][H3_CRYPTO_MAX / 8u];
    UINT32 crypto_consumed[H3_LEVELS];

    /* Packet number spaces: 0 Initial, 1 Handshake, 2 1-RTT. */
    UINT32 pn_next[3];
    UINT64 ack_largest[3];
    UINT64 ack_bits[3];
    int ack_dirty[3];
    int got_initial_packet;
    int got_handshake_done;

    /* Response stream 0 reassembly. */
    UINT8 rx_stream[H3_RX_MAX];
    UINT8 rx_valid[H3_RX_MAX / 8u];
    UINT32 rx_contig;
    UINT32 rx_highest;
    int rx_fin;
    UINT32 rx_consumed;

    /* Decoded HTTP/3 response. */
    UINT16 http_status;
    int have_status;
    char headers[H3_HDR_MAX];
    UINT32 headers_len;
    UINT8 body[H3_BODY_MAX];
    UINT32 body_len;
    char synth_ack_ignore;

    int last_error;
} h3_state_t;

static h3_state_t g_h3;

/* QPACK/Huffman scratch: static so no call frame grows by kilobytes. */
static UINT8 g_h3_field_val[4096];
static UINT8 g_h3_field_name[512];
static UINT8 g_h3_scratch[8192];
static UINT8 g_h3_hdr[H3_HDR_MAX + 256];

static void h3_log(const char *s) {
    kputs(s);
}


static void h3_copy(UINT8 *dst, const UINT8 *src, UINT32 n) {
    UINT32 i;
    for (i = 0; i < n; i++) dst[i] = src[i];
}

static void h3_zero(UINT8 *dst, UINT32 n) {
    UINT32 i;
    for (i = 0; i < n; i++) dst[i] = 0;
}

static UINT32 h3_strlen(const char *s) {
    UINT32 n = 0;
    while (s && s[n]) n++;
    return n;
}

static UINT32 rd16(const UINT8 *p) {
    return ((UINT32)p[0] << 8) | p[1];
}
static UINT32 rd24(const UINT8 *p) {
    return ((UINT32)p[0] << 16) | (((UINT32)p[1]) << 8) | p[2];
}
static UINT32 rd32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | p[3];
}
static void put16(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v >> 8);
    p[1] = (UINT8)v;
}
static void put24(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v >> 16);
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)v;
}
static void put32(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)v;
}

/* ---- QUIC variable-length integers (RFC 9000 section 16) ---------------- */
static UINT32 h3_vint_len(UINT64 v) {
    if (v < 64u) return 1;
    if (v < 16384u) return 2;
    if (v < 1073741824u) return 4;
    return 8;
}

static UINT32 h3_vint_put(UINT8 *p, UINT64 v) {
    if (v < 64u) {
        p[0] = (UINT8)v;
        return 1;
    }
    if (v < 16384u) {
        put16(p, (UINT32)v | 0x4000u);
        return 2;
    }
    if (v < 1073741824u) {
        put32(p, (UINT32)v | 0x80000000u);
        return 4;
    }
    put32(p, (UINT32)((v >> 32) | 0xc0000000u));
    put32(p + 4, (UINT32)v);
    return 8;
}

static int h3_vint_get(const UINT8 *p, UINT32 len, UINT64 *out) {
    UINT32 n;
    UINT64 v;
    if (len == 0u) return 0;
    n = 1u << (p[0] >> 6);
    if (n > len) return 0;
    if (n == 1u) v = p[0] & 0x3fu;
    else if (n == 2u) v = rd16(p) & 0x3fffu;
    else if (n == 4u) v = rd32(p) & 0x3fffffffu;
    else v = (((UINT64)rd32(p) & 0x3fffffffu) << 32) | rd32(p + 4);
    if (out) *out = v;
    return (int)n;
}

static int h3_varint_at(const UINT8 *p, UINT32 len, UINT32 *pos, UINT64 *out) {
    int n = h3_vint_get(p + *pos, len - *pos, out);
    if (n <= 0) return -1;
    *pos += (UINT32)n;
    return 0;
}

/* ---- QUIC/TLS key schedule and packet protection ------------------------ */
static const UINT8 H3_INITIAL_SALT_V1[20] = {
    0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
    0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a
};

static void h3_keys_from_secret(h3_keyset_t *ks, const UINT8 *secret,
                                UINT16 suite, int quic_labels) {
    ks->suite = suite;
    ks->key_len = (suite == 0x1301u) ? 16u : 32u;
    ks->hp_len = (suite == 0x1303u) ? 32u : ks->key_len;
    (void)quic_labels;
    /* RFC 9001 section 5.1: every QUIC encryption level derives its
     * key/iv/hp with the "quic key"/"quic iv"/"quic hp" labels. */
    (void)tls13_hkdf_expand_label(&g_h3.hash, secret, 32u, "quic key",
                                  (const UINT8 *)0, 0, ks->key, ks->key_len);
    (void)tls13_hkdf_expand_label(&g_h3.hash, secret, 32u, "quic iv",
                                  (const UINT8 *)0, 0, ks->iv, 12u);
    (void)tls13_hkdf_expand_label(&g_h3.hash, secret, 32u, "quic hp",
                                  (const UINT8 *)0, 0, ks->hp, ks->hp_len);
    ks->ready = 1;
    ks->largest_rx = 0;
}

static void h3_derive_initial_keys(h3_keyset_t *client, h3_keyset_t *server,
                                   const UINT8 *dcid, UINT8 dcid_len) {
    UINT8 init_secret[32], csec[32], ssec[32];
    tls_hkdf_extract(&g_h3.hash, H3_INITIAL_SALT_V1, 20u, dcid, dcid_len,
                     init_secret);
    (void)tls13_hkdf_expand_label(&g_h3.hash, init_secret, 32u, "client in",
                                  (const UINT8 *)0, 0, csec, 32u);
    (void)tls13_hkdf_expand_label(&g_h3.hash, init_secret, 32u, "server in",
                                  (const UINT8 *)0, 0, ssec, 32u);
    h3_keys_from_secret(client, csec, 0x1301u, 1);
    h3_keys_from_secret(server, ssec, 0x1301u, 1);
}

/* Header protection key length differs from the AEAD key length only for
 * ChaCha20; both AES suites use 16/32 bytes equal to their key size. */
static void h3_hp_mask(const h3_keyset_t *ks, const UINT8 sample[16],
                       UINT8 mask[5]) {
    if (ks->suite == 0x1303u) {
        UINT8 zeros[5] = {0, 0, 0, 0, 0};
        UINT32 counter = (UINT32)sample[0] | ((UINT32)sample[1] << 8) |
                         ((UINT32)sample[2] << 16) | ((UINT32)sample[3] << 24);
        UINT8 nonce[12];
        h3_copy(nonce, sample + 4, 12u);
        chacha20_xor(ks->hp, nonce, counter, zeros, 5u, mask);
    } else {
        aes_ctx_t ctx;
        UINT8 block[16];
        (void)aes_init(&ctx, ks->hp, ks->key_len);
        aes_encrypt_block(&ctx, sample, block);
        h3_copy(mask, block, 5u);
    }
}

static void h3_pkt_nonce(const UINT8 iv[12], UINT64 pn, UINT8 nonce[12]) {
    UINT32 i;
    h3_copy(nonce, iv, 12u);
    for (i = 0; i < 8u; i++) {
        nonce[4u + i] ^= (UINT8)(pn >> ((7u - i) * 8u));
    }
}

static int h3_aead_seal(const h3_keyset_t *ks, const UINT8 nonce[12],
                        const UINT8 *aad, UINT32 aad_len,
                        const UINT8 *pt, UINT32 pt_len,
                        UINT8 *ct, UINT8 tag[16]) {
    if (ks->suite == 0x1303u) {
        return (int)chacha20poly1305_encrypt(ks->key, nonce, aad, aad_len,
                                             pt, pt_len, ct, tag);
    }
    return (int)gcm_encrypt(ks->key, ks->key_len, nonce, aad, aad_len,
                            pt, pt_len, ct, tag);
}

static int h3_aead_open(const h3_keyset_t *ks, const UINT8 nonce[12],
                        const UINT8 *aad, UINT32 aad_len,
                        const UINT8 *ct, UINT32 ct_len,
                        const UINT8 tag[16], UINT8 *pt) {
    if (ks->suite == 0x1303u) {
        return (int)chacha20poly1305_decrypt(ks->key, nonce, aad, aad_len,
                                             ct, ct_len, tag, pt);
    }
    return (int)gcm_decrypt(ks->key, ks->key_len, nonce, aad, aad_len,
                            ct, ct_len, tag, pt);
}

static UINT64 h3_decode_pn(UINT64 largest, UINT64 truncated, UINT32 pn_len) {
    UINT64 expected = largest + 1u;
    UINT64 win = (UINT64)1u << (pn_len * 8u);
    UINT64 hwin = win / 2u;
    UINT64 mask = win - 1u;
    UINT64 candidate = (expected & ~mask) | truncated;
    if (candidate + hwin <= expected && candidate < (((UINT64)1u << 62) - win)) {
        candidate += win;
    } else if (candidate > expected + hwin && candidate >= win) {
        candidate -= win;
    }
    return candidate;
}

/* Build a long-header packet (Initial type_bits=0, Handshake type_bits=2). */
static UINT32 h3_build_long(UINT8 *out, UINT32 cap, UINT8 type_bits,
                            UINT32 space, const UINT8 *dcid, UINT8 dlen,
                            const UINT8 *scid, UINT8 slen,
                            const UINT8 *token, UINT32 tlen,
                            const UINT8 *frames, UINT32 flen,
                            h3_keyset_t *ks, UINT32 min_dgram) {
    UINT8 *pt = g_h3_scratch;
    UINT32 ptlen = flen;
    UINT32 p, pn_off, header_len, total, pn;
    UINT8 nonce[12], tag[16], sample[16], mask[5];
    UINT32 i;

    if (flen > 2048u) return 0u;
    h3_copy(pt, frames, flen);
    if (min_dgram != 0u) {
        for (i = 0; i < 256u && ptlen < 1900u; i++) {
            UINT32 vlen = h3_vint_len((UINT64)(4u + ptlen + 16u));
            UINT32 over = 1u + 4u + 1u + (UINT32)dlen + 1u + (UINT32)slen +
                          h3_vint_len((UINT64)tlen) + tlen + vlen + 4u +
                          ptlen + 16u;
            UINT32 need;
            UINT32 k;
            if (over >= min_dgram) break;
            need = min_dgram - over;
            if (ptlen + need > 1900u) need = 1900u - ptlen;
            if (need == 0u) break;
            for (k = 0; k < need; k++) pt[ptlen++] = 0; /* PADDING */
        }
    }

    p = 0;
    out[p++] = (UINT8)(0xc0u | (UINT32)(type_bits << 4) | 0x03u);
    put32(out + p, H3_QUIC_VERSION); p += 4;
    out[p++] = dlen;
    h3_copy(out + p, dcid, dlen); p += dlen;
    out[p++] = slen;
    h3_copy(out + p, scid, slen); p += slen;
    if (type_bits == 0u) {
        p += h3_vint_put(out + p, tlen);
        if (tlen != 0u) { h3_copy(out + p, token, tlen); p += tlen; }
    }
    p += h3_vint_put(out + p, 4u + ptlen + 16u);
    pn_off = p;
    pn = g_h3.pn_next[space]++;
    put32(out + p, pn); p += 4;
    header_len = p;
    if (header_len + ptlen + 16u > cap) return 0u;
    h3_pkt_nonce(ks->iv, (UINT64)pn, nonce);
    if (h3_aead_seal(ks, nonce, out, header_len, pt, ptlen,
                     out + header_len, tag) != 0) return 0u;
    h3_copy(out + header_len + ptlen, tag, 16u);
    total = header_len + ptlen + 16u;
    /* Header protection sample starts pn_offset + 4. With 4-byte PN that is
     * exactly the first ciphertext byte. */
    h3_copy(sample, out + pn_off + 4u, 16u);
    h3_hp_mask(ks, sample, mask);
    out[0] ^= (UINT8)(mask[0] & 0x0fu);
    for (i = 0; i < 4u; i++) out[pn_off + i] ^= mask[1u + i];
    return total;
}

static UINT32 h3_build_short(UINT8 *out, UINT32 cap, const UINT8 *frames,
                             UINT32 flen, h3_keyset_t *ks) {
    UINT8 *pt = g_h3_scratch;
    UINT32 p, pn_off, header_len, total, pn;
    UINT8 nonce[12], tag[16], sample[16], mask[5];
    UINT32 i;

    if (flen > 2048u) return 0u;
    h3_copy(pt, frames, flen);
    p = 0;
    out[p++] = 0x43u; /* short header, fixed bit, 4-byte packet number */
    h3_copy(out + p, g_h3.dcid, g_h3.dcid_len);
    p += g_h3.dcid_len;
    pn_off = p;
    pn = g_h3.pn_next[2]++;
    put32(out + p, pn); p += 4;
    header_len = p;
    if (header_len + flen + 16u > cap) return 0u;
    h3_pkt_nonce(ks->iv, (UINT64)pn, nonce);
    if (h3_aead_seal(ks, nonce, out, header_len, pt, flen,
                     out + header_len, tag) != 0) return 0u;
    h3_copy(out + header_len + flen, tag, 16u);
    total = header_len + flen + 16u;
    h3_copy(sample, out + pn_off + 4u, 16u);
    h3_hp_mask(ks, sample, mask);
    out[0] ^= (UINT8)(mask[0] & 0x1fu);
    for (i = 0; i < 4u; i++) out[pn_off + i] ^= mask[1u + i];
    return total;
}

static int h3_open_pkt(const UINT8 *pkt, UINT32 pkt_len, int is_long,
                       UINT32 pn_off, h3_keyset_t *ks, int space,
                       UINT8 *plain, UINT32 *plain_len, UINT64 *pn_out) {
    UINT8 hdr[320];
    UINT8 sample[16], mask[5], nonce[12], tag[16];
    UINT8 first;
    UINT32 pn_len, hlen, pat, ct_len, trunc;
    UINT64 full_pn;
    UINT32 i;

    if (!ks->ready || pn_off + 4u + 16u > pkt_len) return -1;
    h3_copy(sample, pkt + pn_off + 4u, 16u);
    h3_hp_mask(ks, sample, mask);
    first = (UINT8)(pkt[0] ^ (mask[0] & (is_long ? 0x0fu : 0x1fu)));
    pn_len = (UINT32)(first & 0x03u) + 1u;
    if (pn_off + pn_len + 16u > pkt_len) return -1;
    hlen = pn_off + pn_len;
    if (hlen > sizeof(hdr)) return -1;
    h3_copy(hdr, pkt, hlen);
    hdr[0] = first;
    for (i = 0; i < pn_len; i++) hdr[pn_off + i] ^= mask[1u + i];
    trunc = 0;
    for (i = 0; i < pn_len; i++) trunc = (trunc << 8) | hdr[pn_off + i];
    full_pn = h3_decode_pn(ks->largest_rx, (UINT64)trunc, pn_len);
    ct_len = pkt_len - hlen - 16u;
    pat = pkt_len - 16u;
    h3_copy(tag, pkt + pat, 16u);
    h3_pkt_nonce(ks->iv, full_pn, nonce);
    if (h3_aead_open(ks, nonce, hdr, hlen, pkt + hlen, ct_len, tag, plain) != 0) {
        h3_log("[HTTP3] open aead fail\n");
        return -1;
    }
    if (full_pn > ks->largest_rx || ks->largest_rx == 0) ks->largest_rx = full_pn;
    if (plain_len) *plain_len = ct_len;
    if (pn_out) *pn_out = full_pn;
    (void)space;
    return 0;
}

static void h3_note_rx(int space, UINT64 pn) {
    if (space < 0 || space >= 3) return;
    if (g_h3.ack_dirty[space] == 0 && g_h3.ack_largest[space] == 0 &&
        g_h3.ack_bits[space] == 0) {
        g_h3.ack_largest[space] = pn;
        g_h3.ack_bits[space] = 1;
    } else if (pn > g_h3.ack_largest[space]) {
        UINT64 shift = pn - g_h3.ack_largest[space];
        if (shift >= 64u) g_h3.ack_bits[space] = 1;
        else g_h3.ack_bits[space] = (g_h3.ack_bits[space] << shift) | 1;
        g_h3.ack_largest[space] = pn;
    } else {
        UINT64 delta = g_h3.ack_largest[space] - pn;
        if (delta < 64u) g_h3.ack_bits[space] |= ((UINT64)1u << delta);
    }
    g_h3.ack_dirty[space] = 1;
}

static UINT32 h3_ack_frame(UINT8 *out, int space) {
    UINT32 p = 0, range = 0;
    UINT64 bits = g_h3.ack_bits[space];
    if (!g_h3.ack_dirty[space]) return 0u;
    out[p++] = H3_FRAME_ACK;
    p += h3_vint_put(out + p, g_h3.ack_largest[space]);
    p += h3_vint_put(out + p, 0); /* ACK Delay */
    while (range < 63u && ((bits >> (range + 1u)) & 1u) != 0u) range++;
    p += h3_vint_put(out + p, 0); /* ACK Range Count */
    p += h3_vint_put(out + p, range); /* First ACK Range */
    return p;
}

/* ---- TLS 1.3 ClientHello for QUIC (ALPN h3 + transport parameters) ------- */
static UINT32 h3_put_ext(UINT8 *p, UINT16 type, const UINT8 *data, UINT32 len) {
    put16(p, type);
    put16(p + 2, (UINT32)len);
    if (len) h3_copy(p + 4, data, len);
    return 4u + len;
}


static UINT32 h3_build_tp_params(UINT8 *out, UINT32 cap) {
    UINT32 p = 0;
    UINT32 id, l;
    (void)cap;
#define H3_TP_VINT(idv, v) do { \
        UINT32 _n = h3_vint_len((UINT64)(v)); \
        UINT8 _b[8]; \
        h3_vint_put(_b, (UINT64)(v)); \
        id = (UINT32)(idv); l = _n; \
        p += h3_vint_put(out + p, id); p += h3_vint_put(out + p, l); \
        h3_copy(out + p, _b, l); p += l; \
    } while (0)
    H3_TP_VINT(0x01u, 30000u);        /* max_idle_timeout */
    H3_TP_VINT(0x03u, 1452u);         /* max_udp_payload_size */
    H3_TP_VINT(0x04u, 1048576u);      /* initial_max_data */
    H3_TP_VINT(0x05u, 65536u);        /* initial_max_stream_data_bidi_local */
    H3_TP_VINT(0x06u, 65536u);        /* initial_max_stream_data_bidi_remote */
    H3_TP_VINT(0x07u, 65536u);        /* initial_max_stream_data_uni */
    H3_TP_VINT(0x08u, 4u);            /* initial_max_streams_bidi */
    H3_TP_VINT(0x09u, 4u);            /* initial_max_streams_uni */
    H3_TP_VINT(0x0au, 3u);            /* ack_delay_exponent */
    H3_TP_VINT(0x0bu, 25u);           /* max_ack_delay */
    H3_TP_VINT(0x0eu, 2u);            /* active_connection_id_limit */
    /* initial_source_connection_id (0x0f) = our SCID */
    p += h3_vint_put(out + p, 0x0fu);
    p += h3_vint_put(out + p, (UINT64)g_h3.scid_len);
    h3_copy(out + p, g_h3.scid, g_h3.scid_len);
    p += g_h3.scid_len;
#undef H3_TP_VINT
    return p;
}

static UINT32 h3_build_clienthello(UINT8 *out, UINT32 cap) {
    UINT8 exts[640];
    UINT8 tp[128];
    UINT8 sni[256];
    UINT8 alpn[8];
    UINT8 ks[64];
    UINT8 sv[8];
    UINT8 groups[8];
    UINT8 sigalgs[16];
    UINT32 p = 4u, ep = 0, tp_len, host_len, i;
    UINT32 ext_total;
    const char *h = g_h3.host;

    if (cap < 512u) return 0u;
    host_len = h3_strlen(h);
    if (host_len == 0u || host_len > 250u) return 0u;

    put16(out + p, 0x0303u); p += 2;
    h3_copy(out + p, g_h3.client_random, 32u); p += 32u;
    out[p++] = 0u; /* legacy_session_id must be empty in QUIC */
    put16(out + p, 4u); p += 2; /* cipher_suites length */
    put16(out + p, 0x1301u); p += 2;
    put16(out + p, 0x1303u); p += 2;
    out[p++] = 1u; out[p++] = 0u; /* compression methods */

    /* supported_versions: TLS 1.3 */
    sv[0] = 2u; sv[1] = 0x03u; sv[2] = 0x04u;
    ep += h3_put_ext(exts + ep, 0x002bu, sv, 3u);

    /* supported_groups: x25519 */
    put16(groups, 2u); put16(groups + 2, 0x001du);
    ep += h3_put_ext(exts + ep, 0x000au, groups, 4u);

    /* signature_algorithms */
    put16(sigalgs, 6u);
    put16(sigalgs + 2, 0x0804u);
    put16(sigalgs + 4, 0x0403u);
    put16(sigalgs + 6, 0x0401u);
    ep += h3_put_ext(exts + ep, 0x000du, sigalgs, 8u);

    /* key_share: x25519 + public key */
    put16(ks, 36u);
    put16(ks + 2, 0x001du);
    put16(ks + 4, 32u);
    h3_copy(ks + 6, g_h3.pub, 32u);
    ep += h3_put_ext(exts + ep, 0x0033u, ks, 38u);

    /* server_name */
    put16(sni, 1u + 2u + host_len);
    sni[2] = 0;
    put16(sni + 3, host_len);
    for (i = 0; i < host_len; i++) sni[5u + i] = (UINT8)h[i];
    ep += h3_put_ext(exts + ep, 0x0000u, sni, 5u + host_len);

    /* ALPN: h3 */
    alpn[0] = 0u; alpn[1] = 3u; alpn[2] = 2u; alpn[3] = 'h'; alpn[4] = '3';
    ep += h3_put_ext(exts + ep, 0x0010u, alpn, 5u);

    /* quic_transport_parameters */
    tp_len = h3_build_tp_params(tp, sizeof(tp));
    ep += h3_put_ext(exts + ep, 0x0039u, tp, tp_len);

    ext_total = ep;
    put16(out + p, ext_total); p += 2;
    h3_copy(out + p, exts, ext_total); p += ext_total;
    out[0] = 0x01u; /* ClientHello */
    put24(out + 1, p - 4u);
    return p;
}

/* ---- QPACK / Huffman decoding (RFC 9204 / RFC 7541 Appendix B) ---------- */
static int h3_pfx_get(const UINT8 *p, UINT32 len, UINT32 *pos,
                      UINT32 prefix_bits, UINT64 *out) {
    UINT64 mask = ((UINT64)1u << prefix_bits) - 1u;
    UINT64 v;
    UINT32 shift = 0;
    if (*pos >= len) return -1;
    v = p[(*pos)++] & mask;
    if (v < mask) { *out = v; return 0; }
    for (;;) {
        UINT8 b;
        if (*pos >= len || shift > 56u) return -1;
        b = p[(*pos)++];
        v += (UINT64)(b & 0x7fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) break;
    }
    *out = v;
    return 0;
}

static int h3_huff_decode(const UINT8 *in, UINT32 len, UINT8 *out, UINT32 cap,
                          UINT32 *outlen) {
    UINT32 bit = 0, total = len * 8u, op = 0;
    UINT64 code = 0;
    UINT32 clen = 0;
    UINT32 since = 0;
    UINT64 sincebits = 0;

    for (bit = 0; bit < total; bit++) {
        UINT32 b = (in[bit >> 3] >> (7u - (bit & 7u))) & 1u;
        int found = -1;
        UINT32 i;
        code = (code << 1) | b;
        clen++;
        since++;
        sincebits = (sincebits << 1) | b;
        if (clen > 30u) return -1;
        for (i = 0; i < 257u; i++) {
            if (g_h3_huff_len[i] == clen && g_h3_huff_code[i] == code) {
                found = (int)i;
                break;
            }
        }
        if (found >= 0) {
            if (found == 256) return -1; /* EOS must not appear */
            if (op >= cap) return -1;
            out[op++] = (UINT8)found;
            code = 0;
            clen = 0;
            since = 0;
            sincebits = 0;
        }
    }
    /* Padding must be <= 7 bits and all ones. */
    if (since > 7u) return -1;
    if (since != 0u) {
        UINT64 want = ((UINT64)1u << since) - 1u;
        if (sincebits != want) return -1;
    }
    *outlen = op;
    return 0;
}

static int h3_pfx_str_get(const UINT8 *p, UINT32 len, UINT32 *pos,
                          UINT32 prefix_bits, UINT8 *out, UINT32 cap,
                          UINT32 *outlen) {
    UINT32 hbit = (UINT32)1u << prefix_bits;
    int huff;
    UINT64 slen;
    if (*pos >= len) return -1;
    huff = (p[*pos] & hbit) != 0u;
    if (h3_pfx_get(p, len, pos, prefix_bits, &slen) != 0) return -1;
    if (slen > len - *pos) return -1;
    if (huff) {
        if (h3_huff_decode(p + *pos, (UINT32)slen, out, cap, outlen) != 0) {
            return -1;
        }
    } else {
        if (slen > cap) return -1;
        h3_copy(out, p + *pos, (UINT32)slen);
        *outlen = (UINT32)slen;
    }
    *pos += (UINT32)slen;
    return 0;
}

static int h3_hdr_name_ok(const UINT8 *s, UINT32 n) {
    UINT32 i;
    for (i = 0; i < n; i++) {
        if (s[i] < 0x20u || s[i] > 0x7eu || s[i] == ':') return 0;
    }
    return n != 0u;
}

static int h3_hdr_val_ok(const UINT8 *s, UINT32 n) {
    UINT32 i;
    for (i = 0; i < n; i++) {
        UINT8 c = s[i];
        if (c == '\r' || c == '\n' || c == 0) return 0;
        if (c != '\t' && c < 0x20u) return 0;
    }
    return 1;
}

static int h3_append_header(const UINT8 *name, UINT32 nlen, const UINT8 *val,
                            UINT32 vlen) {
    UINT32 need = nlen + 2u + vlen + 2u;
    if (g_h3.headers_len + need > H3_HDR_MAX) return -1;
    if (!h3_hdr_name_ok(name, nlen) || !h3_hdr_val_ok(val, vlen)) {
        return (nlen >= 1u && name[0] == ':') ? 0 : -1;
    }
    h3_copy((UINT8 *)g_h3.headers + g_h3.headers_len, name, nlen);
    g_h3.headers_len += nlen;
    g_h3.headers[g_h3.headers_len++] = ':';
    g_h3.headers[g_h3.headers_len++] = ' ';
    h3_copy((UINT8 *)g_h3.headers + g_h3.headers_len, val, vlen);
    g_h3.headers_len += vlen;
    g_h3.headers[g_h3.headers_len++] = '\r';
    g_h3.headers[g_h3.headers_len++] = '\n';
    return 0;
}

static int h3_parse_status(const UINT8 *v, UINT32 n) {
    UINT32 i, s = 0;
    if (n < 3u || n > 3u) return n == 3u ? 0 : -1;
    for (i = 0; i < n; i++) {
        if (v[i] < '0' || v[i] > '9') return -1;
        s = s * 10u + (UINT32)(v[i] - '0');
    }
    return (int)s;
}

static int h3_qpack_decode(const UINT8 *p, UINT32 len) {
    UINT32 pos = 0;
    UINT64 ric, delta_base;
    UINT32 i;

    g_h3.headers_len = 0;
    g_h3.have_status = 0;
    g_h3.http_status = 0;
    if (h3_pfx_get(p, len, &pos, 8u, &ric) != 0) return -1;
    if (h3_pfx_get(p, len, &pos, 7u, &delta_base) != 0) return -1;
    /* Static-only decoder: dynamic table capacity is advertised as zero. */
    if (ric != 0u) return -1;
    (void)delta_base;

    while (pos < len) {
        UINT8 b = p[pos];
        if ((b & 0x80u) != 0u) {
            UINT64 idx;
            int t = (b & 0x40u) != 0u;
            if (h3_pfx_get(p, len, &pos, 6u, &idx) != 0) return -1;
            if (!t || idx >= 99u) return -1;
            {
                const h3_qpack_static_t *e = &g_h3_qpack_static[idx];
                if (e->name[0] == ':') {
                    if (e->nlen == 7u && e->name[1] == 's' &&
                        e->name[2] == 't') {
                        int st = h3_parse_status((const UINT8 *)e->value, e->vlen);
                        if (st < 100) return -1;
                        if (st >= 200) {
                            g_h3.http_status = (UINT16)st;
                            g_h3.have_status = 1;
                        }
                    }
                } else {
                    if (h3_append_header((const UINT8 *)e->name, e->nlen,
                                         (const UINT8 *)e->value, e->vlen) != 0) {
                        return -1;
                    }
                }
            }
        } else if ((b & 0xc0u) == 0x40u) {
            UINT64 idx;
            UINT32 vlen = 0;
            int t = (b & 0x10u) != 0u;
            const h3_qpack_static_t *e;
            if (h3_pfx_get(p, len, &pos, 4u, &idx) != 0) return -1;
            if (!t || idx >= 99u) return -1;
            e = &g_h3_qpack_static[idx];
            if (h3_pfx_str_get(p, len, &pos, 7u, g_h3_field_val,
                               sizeof(g_h3_field_val), &vlen) != 0) return -1;
            if (e->name[0] == ':') {
                if (e->nlen == 7u && e->name[1] == 's' &&
                    e->name[2] == 't') {
                    int st = h3_parse_status(g_h3_field_val, vlen);
                    if (st < 100) return -1;
                    if (st >= 200) {
                        g_h3.http_status = (UINT16)st;
                        g_h3.have_status = 1;
                    }
                }
            } else {
                if (h3_append_header((const UINT8 *)e->name, e->nlen,
                                     g_h3_field_val, vlen) != 0) return -1;
            }
        } else if ((b & 0xe0u) == 0x20u) {
            UINT32 nlen = 0, vlen = 0;
            if (h3_pfx_str_get(p, len, &pos, 3u, g_h3_field_name,
                               sizeof(g_h3_field_name), &nlen) != 0) return -1;
            if (h3_pfx_str_get(p, len, &pos, 7u, g_h3_field_val,
                               sizeof(g_h3_field_val), &vlen) != 0) return -1;
            if (nlen != 0u && g_h3_field_name[0] == ':') {
                if (nlen == 7u && g_h3_field_name[1] == 's' &&
                    g_h3_field_name[2] == 't') {
                    int st = h3_parse_status(g_h3_field_val, vlen);
                    if (st < 100) return -1;
                    if (st >= 200) {
                        g_h3.http_status = (UINT16)st;
                        g_h3.have_status = 1;
                    }
                }
            } else {
                if (h3_append_header(g_h3_field_name, nlen,
                                     g_h3_field_val, vlen) != 0) return -1;
            }
        } else {
            return -1; /* post-base / dynamic references are unsupported */
        }
        (void)i;
    }
    return g_h3.have_status ? 0 : -1;
}

/* ---- QPACK static-table request encoder -------------------------------- */
static UINT32 h3_pfx_put(UINT8 *p, UINT32 prefix_bits, UINT8 high_bits,
                         UINT64 v) {
    UINT32 mask = (1u << prefix_bits) - 1u;
    UINT32 n = 0;
    if (v < mask) {
        p[n++] = (UINT8)(high_bits | (UINT8)v);
        return n;
    }
    p[n++] = (UINT8)(high_bits | (UINT8)mask);
    v -= mask;
    while (v >= 128u) {
        p[n++] = (UINT8)(0x80u | (v & 0x7fu));
        v >>= 7;
    }
    p[n++] = (UINT8)v;
    return n;
}

static UINT32 h3_qpack_literal(UINT8 *p, const char *name, UINT32 nlen,
                               const char *val, UINT32 vlen) {
    UINT32 n = 0;
    n += h3_pfx_put(p + n, 3u, 0x20u, nlen);
    h3_copy(p + n, (const UINT8 *)name, nlen); n += nlen;
    n += h3_pfx_put(p + n, 7u, 0x00u, vlen);
    h3_copy(p + n, (const UINT8 *)val, vlen); n += vlen;
    return n;
}

static UINT32 h3_build_qpack_request(const char *host, UINT16 port,
                                     const char *path, const char *cookie,
                                     UINT8 *out, UINT32 cap) {
    UINT32 n = 0;
    UINT32 host_len = h3_strlen(host), path_len = h3_strlen(path);
    UINT32 cookie_len = cookie ? h3_strlen(cookie) : 0u;
    char authority[160];
    UINT32 alen = 0, i;

    if (cap < 64u || path_len == 0u) return 0u;
    for (i = 0; i < host_len && alen < sizeof(authority) - 8u; i++) {
        authority[alen++] = host[i];
    }
    if (port != 0u && port != 443u) {
        char pb[8];
        UINT32 pn = 0, v = port;
        char rev[8];
        while (v > 0u && pn < sizeof(rev)) { rev[pn++] = (char)('0' + (v % 10u)); v /= 10u; }
        pb[0] = ':';
        authority[alen++] = ':';
        while (pn > 0u) authority[alen++] = rev[--pn];
        (void)pb;
    }
    authority[alen] = 0;

    if (n + 2u > cap) return 0u;
    out[n++] = 0x00u; /* Required Insert Count = 0 */
    out[n++] = 0x00u; /* Delta Base = 0 */
    if (n + 1u > cap) return 0u;
    out[n++] = (UINT8)(0xc0u | 17u); /* indexed :method GET */
    if (n + 1u > cap) return 0u;
    out[n++] = (UINT8)(0xc0u | 23u); /* indexed :scheme https */
    if (n + 300u > cap) return 0u;
    n += h3_qpack_literal(out + n, ":authority", 10u, authority, alen);
    n += h3_qpack_literal(out + n, ":path", 5u, path, path_len);
    n += h3_qpack_literal(out + n, "user-agent", 10u,
                          "NovusOS/1.0", 11u);
    if (cookie_len != 0u) {
        n += h3_qpack_literal(out + n, "cookie", 6u, cookie, cookie_len);
    }
    return n;
}

/* ---- TLS 1.3 handshake message handling for QUIC ------------------------ */
static UINT64 g_h3_peer_max_uni = 3;
static UINT64 g_h3_peer_max_bidi = 3;

static int h3_memeq(const UINT8 *a, const UINT8 *b, UINT32 n) {
    UINT32 i;
    for (i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static int h3_parse_serverhello_msg(const UINT8 *msg, UINT32 total,
                                    UINT16 *suite_out, UINT8 server_pub[32]) {
    const UINT8 *body = msg + 4u;
    UINT32 blen = total - 4u, p = 0, end, ext_end;
    UINT32 sidlen;
    UINT16 suite;
    int version_ok = 0, ks_ok = 0;

    if (msg[0] != TLS13_HS_SERVER_HELLO || blen < 2u + 32u + 1u + 2u + 1u + 2u) {
        return -1;
    }
    end = blen;
    if (rd16(body + p) != 0x0303u) return -1;
    p += 2u + 32u;
    sidlen = body[p++];
    if (sidlen > 32u || p + sidlen > end) return -1;
    if (sidlen != 0u) return -1;
    p += sidlen;
    if (p + 4u > end) return -1;
    suite = (UINT16)rd16(body + p);
    p += 2u;
    if (suite != 0x1301u && suite != 0x1303u) return -1;
    if (body[p++] != 0u) return -1; /* legacy_compression_method */
    if (p + 2u > end) return -1;
    {
        UINT32 ext_len = rd16(body + p);
        p += 2u;
        if (p + ext_len > end) return -1;
        ext_end = p + ext_len;
        while (p + 4u <= ext_end) {
            UINT16 et = (UINT16)rd16(body + p);
            UINT16 el = (UINT16)rd16(body + p + 2u);
            const UINT8 *ed = body + p + 4u;
            if (p + 4u + el > ext_end) return -1;
            if (et == 0x002bu) {
                if (el == 2u && rd16(ed) == 0x0304u) version_ok = 1;
            } else if (et == 0x0033u) {
                if (el >= 4u && rd16(ed) == 0x001du && rd16(ed + 2u) == 32u &&
                    el >= 36u) {
                    h3_copy(server_pub, ed + 4u, 32u);
                    ks_ok = 1;
                }
            }
            p += 4u + el;
        }
    }
    if (!version_ok || !ks_ok) return -1;
    *suite_out = suite;
    return 0;
}

static void h3_derive_hs_keys(const UINT8 *shared) {
    UINT8 zeros[32], empty_hash[32], early[32], derived[32], handshake[32];
    UINT8 th1[32], derived2[32];
    h3_zero(zeros, 32u);
    g_h3.hash.hash((const UINT8 *)"", 0u, empty_hash);
    tls13_transcript_hash(&g_h3.hash, th1);
    tls_hkdf_extract(&g_h3.hash, zeros, 32u, zeros, 32u, early);
    tls13_derive_secret(&g_h3.hash, early, 32u, "derived", empty_hash, derived);
    tls_hkdf_extract(&g_h3.hash, derived, 32u, shared, 32u, handshake);
    tls13_derive_secret(&g_h3.hash, handshake, 32u, "c hs traffic", th1,
                        g_h3.c_hs_secret);
    tls13_derive_secret(&g_h3.hash, handshake, 32u, "s hs traffic", th1,
                        g_h3.s_hs_secret);
    tls13_derive_secret(&g_h3.hash, handshake, 32u, "derived", empty_hash,
                        derived2);
    tls_hkdf_extract(&g_h3.hash, derived2, 32u, zeros, 32u, g_h3.master);
    h3_keys_from_secret(&g_h3.hs_c, g_h3.c_hs_secret, g_h3.suite, 0);
    h3_keys_from_secret(&g_h3.hs_s, g_h3.s_hs_secret, g_h3.suite, 0);
}

static int h3_verify_certificate(const UINT8 *body, UINT32 body_len) {
    UINT32 ctxlen, listlen, p, end;
    x509_der_t certs[8];
    UINT32 n = 0;

    if (body_len < 4u) return -1;
    ctxlen = body[0];
    p = 1u + ctxlen;
    if (p + 3u > body_len) return -1;
    listlen = rd24(body + p);
    p += 3u;
    if (p + listlen > body_len) return -1;
    end = p + listlen;
    while (p + 3u <= end && n < 8u) {
        UINT32 cl = rd24(body + p);
        p += 3u;
        if (p + cl > end) return -1;
        certs[n].der = body + p;
        certs[n].len = cl;
        n++;
        p += cl;
        if (p + 2u > end) break;
        {
            UINT32 el = rd16(body + p);
            p += 2u + el;
        }
    }
    if (n == 0u) return -1;
    if (certs[0].len > sizeof(g_h3.leaf_buf)) return -1;
    h3_copy(g_h3.leaf_buf, certs[0].der, certs[0].len);
    g_h3.leaf_der = g_h3.leaf_buf;
    g_h3.leaf_len = certs[0].len;
    if (g_h3.nroots == 0u || g_h3.roots == (const x509_der_t *)0) return -1;
    return (int)tls_chain_verify_set(certs, n, g_h3.roots, g_h3.nroots,
                                     g_h3.now_unix, g_h3.host,
                                     g_h3.hash.hash);
}

static int h3_verify_certverify(const UINT8 *body, UINT32 body_len) {
    static const char ctx[] = "TLS 1.3, server CertificateVerify";
    UINT16 scheme;
    UINT32 sig_len, ctxlen, total;
    const UINT8 *sig;
    UINT8 sc[64 + sizeof(ctx) + 1 + 32];
    UINT8 digest[32];
    x509_cert_t leaf;

    if (body_len < 4u || g_h3.leaf_der == (const UINT8 *)0) return -1;
    scheme = (UINT16)rd16(body);
    sig_len = rd16(body + 2u);
    sig = body + 4u;
    if (4u + sig_len > body_len) return -1;
    if (tls_x509_parse(g_h3.leaf_der, g_h3.leaf_len, &leaf) != 0) return -1;
    ctxlen = (UINT32)(sizeof(ctx) - 1u);
    for (total = 0; total < 64u; total++) sc[total] = 0x20u;
    h3_copy(sc + 64u, (const UINT8 *)ctx, ctxlen);
    sc[64u + ctxlen] = 0u;
    h3_copy(sc + 64u + ctxlen + 1u, g_h3.th2, 32u);
    total = 64u + ctxlen + 1u + 32u;
    g_h3.hash.hash(sc, total, digest);

    if (scheme == 0x0804u) {
        const UINT8 *n;
        UINT32 n_len, e;
        if (tls_x509_pubkey_rsa(&leaf, &n, &n_len, &e) != 0) return -1;
        return (int)tls_rsa_pss_sha256_verify(n, n_len, e, sig, sig_len,
                                              digest, g_h3.hash.hash);
    } else if (scheme == 0x0401u) {
        const UINT8 *n;
        UINT32 n_len, e;
        if (tls_x509_pubkey_rsa(&leaf, &n, &n_len, &e) != 0) return -1;
        return (int)tls_rsa_pkcs1_sha256_verify(n, n_len, e, sig, sig_len,
                                                digest);
    } else if (scheme == 0x0403u) {
        UINT8 qx[32], qy[32], r[32], s[32];
        asn1_reader_t sr, seq;
        const UINT8 *rv, *sv;
        UINT32 rl, sl, i;
        UINT8 tag;
        if (tls_x509_pubkey_ec(&leaf, qx, qy) != 0) return -1;
        asn1_init(&sr, sig, sig_len);
        if (asn1_enter(&sr, ASN1_SEQUENCE, &seq) != 0) return -1;
        if (asn1_next(&seq, &tag, &rv, &rl) != 0 || tag != ASN1_INTEGER) return -1;
        if (asn1_next(&seq, &tag, &sv, &sl) != 0 || tag != ASN1_INTEGER) return -1;
        while (rl > 1u && rv[0] == 0u) { rv++; rl--; }
        while (sl > 1u && sv[0] == 0u) { sv++; sl--; }
        h3_zero(r, 32u); h3_zero(s, 32u);
        for (i = 0; i < rl && i < 32u; i++) r[32u - rl + i] = rv[i];
        for (i = 0; i < sl && i < 32u; i++) s[32u - sl + i] = sv[i];
        return (int)tls_p256_ecdsa_verify(qx, qy, r, s, digest);
    }
    return -1;
}

static int h3_parse_tp(const UINT8 *tp, UINT32 len) {
    UINT32 p = 0;
    while (p < len) {
        UINT64 id, plen;
        const UINT8 *val;
        if (h3_varint_at(tp, len, &p, &id) != 0) return -1;
        if (h3_varint_at(tp, len, &p, &plen) != 0) return -1;
        if (plen > len - p) return -1;
        val = tp + p;
        if (id == 0x00u) {
            if ((UINT32)plen != g_h3.init_dcid_len ||
                !h3_memeq(val, g_h3.init_dcid, g_h3.init_dcid_len)) {
                return -1;
            }
            g_h3.tp_got_odcid = 1;
        } else if (id == 0x0fu) {
            if ((UINT32)plen != g_h3.server_scid_len ||
                !h3_memeq(val, g_h3.server_scid, g_h3.server_scid_len)) {
                return -1;
            }
            g_h3.tp_got_initial = 1;
        } else if (id == 0x10u) {
            if (!g_h3.retried || (UINT32)plen != g_h3.retry_scid_len ||
                !h3_memeq(val, g_h3.retry_scid, g_h3.retry_scid_len)) {
                return -1;
            }
        } else if (id == 0x08u) {
            UINT64 v;
            if (h3_vint_get(val, (UINT32)plen, &v) > 0) g_h3_peer_max_bidi = v;
        } else if (id == 0x09u) {
            UINT64 v;
            if (h3_vint_get(val, (UINT32)plen, &v) > 0) g_h3_peer_max_uni = v;
        }
        p += (UINT32)plen;
    }
    return 0;
}

static int h3_parse_ee(const UINT8 *body, UINT32 body_len) {
    UINT32 ext_len, p = 2u, end;
    if (body_len < 2u) return -1;
    ext_len = rd16(body);
    if (2u + ext_len > body_len) return -1;
    end = 2u + ext_len;
    while (p + 4u <= end) {
        UINT16 et = (UINT16)rd16(body + p);
        UINT16 el = (UINT16)rd16(body + p + 2u);
        const UINT8 *ed = body + p + 4u;
        if (p + 4u + el > end) return -1;
        if (et == 0x0010u) {
            UINT32 q = 2u;
            UINT32 ll;
            if (el < 2u) return -1;
            ll = rd16(ed);
            if (2u + ll > el) return -1;
            while (q + 1u <= 2u + ll) {
                UINT32 pl = ed[q++];
                if (q + pl > 2u + ll) return -1;
                if (pl == 2u && ed[q] == 'h' && ed[q + 1u] == '3') {
                    g_h3.alpn_ok = 1;
                }
                q += pl;
            }
        } else if (et == 0x0039u) {
            if (h3_parse_tp(ed, el) != 0) return -1;
        }
        p += 4u + el;
    }
    if (!g_h3.alpn_ok || !g_h3.tp_got_odcid || !g_h3.tp_got_initial) {
        return -1;
    }
    return 0;
}

static int h3_handle_tls_msg(int level, const UINT8 *msg, UINT32 total) {
    UINT8 type = msg[0];
    UINT32 body_len = rd24(msg + 1u);
    const UINT8 *body = msg + 4u;
    if (4u + body_len != total) return -1;

    if (type == TLS13_HS_SERVER_HELLO) {
        UINT16 suite = 0;
        UINT8 server_pub[32], shared[32];
        if (level != H3_LEVEL_INITIAL) return -1;
        if (h3_parse_serverhello_msg(msg, total, &suite, server_pub) != 0) {
            return -1;
        }
        g_h3.suite = suite;
        tls13_transcript_add(msg, total);
        tls_x25519(shared, g_h3.priv, server_pub);
        h3_derive_hs_keys(shared);
        g_h3.tls_state = 1;
        return 0;
    }
    if (type == TLS13_HS_ENCRYPTED_EXT) {
        if (level != H3_LEVEL_HANDSHAKE || g_h3.tls_state != 1) return -1;
        if (h3_parse_ee(body, body_len) != 0) return -1;
        tls13_transcript_add(msg, total);
        return 0;
    }
    if (type == TLS13_HS_CERTIFICATE) {
        int rc;
        if (level != H3_LEVEL_HANDSHAKE || g_h3.tls_state != 1) return -1;
        rc = h3_verify_certificate(body, body_len);
        if (rc != 0) {
            h3_log("[HTTP3] cert chain fail\n");
            return -1;
        }
        tls13_transcript_add(msg, total);
        tls13_transcript_hash(&g_h3.hash, g_h3.th2);
        return 0;
    }
    if (type == TLS13_HS_CERT_VERIFY) {
        if (level != H3_LEVEL_HANDSHAKE || g_h3.tls_state != 1) return -1;
        if (h3_verify_certverify(body, body_len) != 0) {
            h3_log("[HTTP3] certverify fail\n");
            return -1;
        }
        tls13_transcript_add(msg, total);
        tls13_transcript_hash(&g_h3.hash, g_h3.th3);
        return 0;
    }
    if (type == TLS13_HS_FINISHED) {
        UINT8 expected[32], fk[32], c_ap[32], s_ap[32], th4[32];
        UINT32 i;
        UINT8 diff = 0;
        if (level != H3_LEVEL_HANDSHAKE || g_h3.tls_state != 1) return -1;
        if (body_len < 32u) return -1;
        tls13_hkdf_expand_label(&g_h3.hash, g_h3.s_hs_secret, 32u, "finished",
                                (const UINT8 *)0, 0, fk, 32u);
        tls_hmac_sha256(g_h3.hash.hash, fk, 32u, g_h3.th3, 32u, expected);
        for (i = 0; i < 32u; i++) diff |= (UINT8)(expected[i] ^ body[i]);
        if (diff != 0) {
            h3_log("[HTTP3] server Finished mismatch\n");
            return -1;
        }
        tls13_transcript_add(msg, total);
        tls13_transcript_hash(&g_h3.hash, th4);
        tls13_derive_secret(&g_h3.hash, g_h3.master, 32u, "c ap traffic", th4,
                            c_ap);
        tls13_derive_secret(&g_h3.hash, g_h3.master, 32u, "s ap traffic", th4,
                            s_ap);
        h3_keys_from_secret(&g_h3.ap_c, c_ap, g_h3.suite, 0);
        h3_keys_from_secret(&g_h3.ap_s, s_ap, g_h3.suite, 0);
        /* Client Finished over th4. */
        tls13_finished_verify(&g_h3.hash, g_h3.c_hs_secret, 32u, th4,
                              g_h3.client_finished + 4u);
        g_h3.client_finished[0] = TLS13_HS_FINISHED;
        g_h3.client_finished[1] = 0;
        g_h3.client_finished[2] = 0;
        g_h3.client_finished[3] = 32u;
        g_h3.need_finish = 1;
        g_h3.tls_state = 2;
        return 0;
    }
    return 0; /* ignore unknown handshake messages */
}

/* ---- CRYPTO stream reassembly ------------------------------------------- */
static int h3_bit_get(const UINT8 *bits, UINT32 i) {
    return (bits[i >> 3] >> (i & 7u)) & 1;
}
static void h3_bit_set(UINT8 *bits, UINT32 i) {
    bits[i >> 3] |= (UINT8)(1u << (i & 7u));
}

static int h3_drain_crypto(int level);

static int h3_store_crypto(int level, UINT64 off, const UINT8 *data, UINT32 len) {
    UINT32 i;
    if (level < 0 || level >= H3_LEVELS || off + len > H3_CRYPTO_MAX) return -1;
    for (i = 0; i < len; i++) {
        UINT32 at = (UINT32)off + i;
        if (!h3_bit_get(g_h3.crypto_valid[level], at)) {
            g_h3.crypto_data[level][at] = data[i];
            h3_bit_set(g_h3.crypto_valid[level], at);
        }
    }
    return 0;
}

static int h3_drain_crypto(int level) {
    for (;;) {
        UINT32 p = g_h3.crypto_consumed[level];
        UINT32 avail = 0, blen, total;
        if (p >= H3_CRYPTO_MAX) return 0;
        while (p + avail < H3_CRYPTO_MAX &&
               h3_bit_get(g_h3.crypto_valid[level], p + avail)) {
            avail++;
        }
        if (avail < 4u) return 0;
        blen = rd24(g_h3.crypto_data[level] + p + 1u);
        if (blen > H3_CRYPTO_MAX - 4u) return -1;
        total = 4u + blen;
        if (avail < total) return 0;
        if (h3_handle_tls_msg(level, g_h3.crypto_data[level] + p, total) != 0) {
            return -1;
        }
        g_h3.crypto_consumed[level] = p + total;
    }
}

/* ---- HTTP/3 response stream parsing ------------------------------------- */
static int h3_drain_rx_stream(void) {
    for (;;) {
        UINT32 p = g_h3.rx_consumed;
        UINT64 ftype, flen;
        UINT32 pos = p;
        const UINT8 *pl;
        if (p >= g_h3.rx_contig) return 0;
        if (h3_varint_at(g_h3.rx_stream, g_h3.rx_contig, &pos, &ftype) != 0) {
            return 0;
        }
        if (h3_varint_at(g_h3.rx_stream, g_h3.rx_contig, &pos, &flen) != 0) {
            return 0;
        }
        if (flen > H3_RX_MAX - pos) return -1;
        if ((UINT64)g_h3.rx_contig < (UINT64)pos + flen) return 0;
        pl = g_h3.rx_stream + pos;
        if (ftype == H3_HTTP_HEADERS) {
            if (!g_h3.have_status) {
                if (h3_qpack_decode(pl, (UINT32)flen) != 0) return -1;
            }
        } else if (ftype == H3_HTTP_DATA) {
            if (g_h3.body_len + (UINT32)flen > H3_BODY_MAX) return -1;
            h3_copy(g_h3.body + g_h3.body_len, pl, (UINT32)flen);
            g_h3.body_len += (UINT32)flen;
        }
        /* Other frame types (GOAWAY, GREASE, unknown extension frames) are
         * bounded by flen and skipped. */
        g_h3.rx_consumed = pos + (UINT32)flen;
        if (g_h3.have_status && g_h3.rx_fin &&
            g_h3.rx_consumed >= g_h3.rx_highest &&
            g_h3.rx_contig >= g_h3.rx_highest) {
            return 0;
        }
    }
}

static int h3_store_stream(UINT64 off, const UINT8 *data, UINT32 len, int fin) {
    UINT32 i;
    if (off + len > H3_RX_MAX) return -1;
    for (i = 0; i < len; i++) {
        UINT32 at = (UINT32)off + i;
        if (!h3_bit_get(g_h3.rx_valid, at)) {
            g_h3.rx_stream[at] = data[i];
            h3_bit_set(g_h3.rx_valid, at);
        }
    }
    if (fin) g_h3.rx_fin = 1;
    if ((UINT32)(off + len) > g_h3.rx_highest) g_h3.rx_highest = (UINT32)(off + len);
    while (g_h3.rx_contig < H3_RX_MAX &&
           h3_bit_get(g_h3.rx_valid, g_h3.rx_contig)) {
        g_h3.rx_contig++;
    }
    return h3_drain_rx_stream();
}

/* ---- QUIC frame processing ---------------------------------------------- */
static int h3_skip_varints(const UINT8 *p, UINT32 len, UINT32 *pos, int count) {
    UINT64 v;
    int i;
    for (i = 0; i < count; i++) {
        if (h3_varint_at(p, len, pos, &v) != 0) return -1;
    }
    return 0;
}

static int h3_process_frames(int space, const UINT8 *p, UINT32 len, int level) {
    UINT32 pos = 0;

    while (pos < len) {
        UINT64 ftype;
        if (h3_varint_at(p, len, &pos, &ftype) != 0) return -1;

        if (ftype == H3_FRAME_PADDING) {
            continue;
        } else if (ftype == H3_FRAME_PING) {
            continue;
        } else if (ftype == H3_FRAME_ACK || ftype == H3_FRAME_ACK_ECN) {
            UINT64 largest, delay, ranges, first;
            if (h3_varint_at(p, len, &pos, &largest) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &delay) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &ranges) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &first) != 0) return -1;
            (void)largest; (void)delay; (void)first;
            if (ranges > 64u) return -1;
            while (ranges > 0u) {
                if (h3_skip_varints(p, len, &pos, 2) != 0) return -1;
                ranges--;
            }
            if (ftype == H3_FRAME_ACK_ECN) {
                if (h3_skip_varints(p, len, &pos, 3) != 0) return -1;
            }
        } else if (ftype == H3_FRAME_RESET_STREAM) {
            if (h3_skip_varints(p, len, &pos, 3) != 0) return -1;
        } else if (ftype == H3_FRAME_STOP_SENDING) {
            if (h3_skip_varints(p, len, &pos, 2) != 0) return -1;
        } else if (ftype == H3_FRAME_CRYPTO) {
            UINT64 off, clen;
            if (h3_varint_at(p, len, &pos, &off) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &clen) != 0) return -1;
            if (clen > len - pos) return -1;
            if (level <= H3_LEVEL_HANDSHAKE) {
                if (h3_store_crypto(level, off, p + pos, (UINT32)clen) != 0) {
                    return -1;
                }
                pos += (UINT32)clen;
                if (h3_drain_crypto(level) != 0) return -1;
            } else {
                pos += (UINT32)clen;
            }
        } else if (ftype == H3_FRAME_NEW_TOKEN) {
            UINT64 tl;
            if (h3_varint_at(p, len, &pos, &tl) != 0) return -1;
            if (tl > len - pos) return -1;
            pos += (UINT32)tl;
        } else if (ftype >= H3_FRAME_STREAM && ftype <= (H3_FRAME_STREAM | 0x07u)) {
            UINT32 flags = (UINT32)(ftype & 0x07u);
            UINT64 sid, off = 0, slen;
            int has_len = (flags & 0x02u) != 0u;
            int fin = (flags & 0x01u) != 0u;
            if (h3_varint_at(p, len, &pos, &sid) != 0) return -1;
            if (flags & 0x04u) {
                if (h3_varint_at(p, len, &pos, &off) != 0) return -1;
            }
            if (has_len) {
                if (h3_varint_at(p, len, &pos, &slen) != 0) return -1;
            } else {
                slen = len - pos;
            }
            if (slen > len - pos) return -1;
            if (sid == 0u) {
                if (level != H3_LEVEL_APP) return -1;
                if (h3_store_stream(off, p + pos, (UINT32)slen, fin) != 0) {
                    return -1;
                }
            }
            pos += (UINT32)slen;
        } else if (ftype == H3_FRAME_MAX_DATA) {
            if (h3_skip_varints(p, len, &pos, 1) != 0) return -1;
        } else if (ftype == H3_FRAME_MAX_STREAM_DATA ||
                   ftype == H3_FRAME_STREAM_DATA_BLK) {
            if (h3_skip_varints(p, len, &pos, 2) != 0) return -1;
        } else if (ftype == H3_FRAME_MAX_STREAMS_BIDI ||
                   ftype == H3_FRAME_MAX_STREAMS_UNI ||
                   ftype == H3_FRAME_DATA_BLOCKED ||
                   ftype == H3_FRAME_STREAMS_BLK_BIDI ||
                   ftype == H3_FRAME_STREAMS_BLK_UNI ||
                   ftype == H3_FRAME_RETIRE_CID) {
            if (h3_skip_varints(p, len, &pos, 1) != 0) return -1;
        } else if (ftype == H3_FRAME_NEW_CID) {
            UINT64 seq, retire;
            UINT32 clen;
            if (h3_varint_at(p, len, &pos, &seq) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &retire) != 0) return -1;
            if (pos >= len) return -1;
            clen = p[pos++];
            if (clen > 20u || clen + 16u > len - pos) return -1;
            pos += clen + 16u;
        } else if (ftype == H3_FRAME_PATH_CHALLENGE ||
                   ftype == H3_FRAME_PATH_RESPONSE) {
            if (len - pos < 8u) return -1;
            pos += 8u;
        } else if (ftype == H3_FRAME_CONN_CLOSE) {
            UINT64 err, frm, rlen;
            if (h3_varint_at(p, len, &pos, &err) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &frm) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &rlen) != 0) return -1;
            if (rlen > len - pos) return -1;
            h3_log("[HTTP3] peer connection_close\n");
            return -1;
        } else if (ftype == H3_FRAME_CONN_CLOSE_APP) {
            UINT64 err, rlen;
            if (h3_varint_at(p, len, &pos, &err) != 0) return -1;
            if (h3_varint_at(p, len, &pos, &rlen) != 0) return -1;
            if (rlen > len - pos) return -1;
            h3_log("[HTTP3] peer application_close\n");
            return -1;
        } else if (ftype == H3_FRAME_HANDSHAKE_DONE) {
            g_h3.got_handshake_done = 1;
        } else {
            return -1;
        }
    }
    (void)space;
    return 0;
}

/* ---- UDP datagram -> QUIC packets --------------------------------------- */
static int h3_process_datagram(const UINT8 *dg, UINT32 len) {
    UINT32 off = 0;
    static UINT8 plain[1600];

    while (off < len) {
        UINT8 first = dg[off];
        if ((first & 0x80u) != 0u) {
            UINT32 p = off + 1u;
            UINT32 version, dcilen, scilen;
            const UINT8 *dcid, *scid;
            UINT8 type;
            UINT32 token_len = 0;
            UINT64 plen64;
            UINT32 pn_off, pkt_end, plain_len = 0;
            UINT64 pn = 0;
            h3_keyset_t *ks;

            if (p + 4u > len) return 0;
            version = rd32(dg + p); p += 4u;
            if (version != H3_QUIC_VERSION) return 0;
            if (p >= len) return 0;
            dcilen = dg[p++];
            if (dcilen > 20u || p + dcilen > len) return 0;
            dcid = dg + p; p += dcilen;
            if (p >= len) return 0;
            scilen = dg[p++];
            if (scilen > 20u || p + scilen > len) return 0;
            scid = dg + p; p += scilen;
            type = (UINT8)((first >> 4) & 0x03u);
            if (type == 3u) {
                h3_log("[HTTP3] retry not supported\n");
                return 0;
            }
            if (type != 0u && type != 2u) return 0;
            if (type == 0u) {
                UINT64 tl;
                if (h3_varint_at(dg, len, &p, &tl) != 0) return 0;
                if (tl > len - p) return 0;
                token_len = (UINT32)tl;
                p += token_len;
            }
            if (h3_varint_at(dg, len, &p, &plen64) != 0) return 0;
            if (plen64 > len - p) return 0;
            pn_off = p;
            pkt_end = p + (UINT32)plen64;
            if (dcilen != g_h3.scid_len ||
                !h3_memeq(dcid, g_h3.scid, g_h3.scid_len)) {
                return 0; /* unrelated / stale datagram */
            }
            if (type == 0u && !g_h3.got_initial_packet) {
                if (scilen == 0u || scilen > 20u) return 0;
                g_h3.server_scid_len = (UINT8)scilen;
                h3_copy(g_h3.server_scid, scid, scilen);
                g_h3.dcid_len = (UINT8)scilen;
                h3_copy(g_h3.dcid, scid, scilen);
                g_h3.got_initial_packet = 1;
            } else if (type == 2u) {
                if (scilen != g_h3.server_scid_len ||
                    !h3_memeq(scid, g_h3.server_scid, g_h3.server_scid_len)) {
                    return 0;
                }
            }
            ks = (type == 0u) ? &g_h3.init_s : &g_h3.hs_s;
            if (!ks->ready) return 0;
            if (h3_open_pkt(dg + off, pkt_end - off, 1, pn_off - off, ks,
                            (type == 0u) ? 0 : 1, plain, &plain_len, &pn) != 0) {
                h3_log(type == 0u ? "[HTTP3] initial decrypt fail\n"
                                  : "[HTTP3] handshake decrypt fail\n");
                return 0; /* drop and keep waiting; lost packets resent */
            }
            h3_note_rx((type == 0u) ? 0 : 1, pn);
            if (h3_process_frames((type == 0u) ? 0 : 1, plain, plain_len,
                                  (type == 0u) ? H3_LEVEL_INITIAL
                                               : H3_LEVEL_HANDSHAKE) != 0) {
                return -1;
            }
            off = pkt_end;
        } else {
            UINT32 pn_off = off + 1u + g_h3.scid_len;
            UINT32 plain_len = 0;
            UINT64 pn = 0;
            if (!g_h3.ap_s.ready) return 0;
            if (pn_off >= len) return 0;
            if (!h3_memeq(dg + off + 1u, g_h3.scid, g_h3.scid_len)) return 0;
            if (h3_open_pkt(dg + off, len - off, 0, pn_off - off, &g_h3.ap_s,
                            2, plain, &plain_len, &pn) != 0) {
                h3_log("[HTTP3] short packet decrypt fail\n");
                return 0;
            }
            h3_note_rx(2, pn);
            if (h3_process_frames(2, plain, plain_len, H3_LEVEL_APP) != 0) {
                return -1;
            }
            off = len;
        }
    }
    return 0;
}

/* ---- HTTP/3 / QUIC transmit helpers and blocking driver ----------------- */
static UINT8 g_h3_ch[1024];
static UINT8 g_h3_ctl[256];
static UINT8 g_h3_req[512];
static UINT8 g_h3_initpkt[H3_PKT_MAX];
static UINT8 g_h3_hspkt[H3_PKT_MAX];
static UINT8 g_h3_apppkt[H3_PKT_MAX];

static int h3_try_send(const UINT8 *pkt, UINT32 len) {
    int rc;
    if (len == 0u || len > 1200u) return -1;
    rc = net_udp_send(g_h3.peer_ip, NET_H3_LOCAL_PORT, g_h3.peer_port, pkt, len);
    return rc == 0 ? 0 : -1;
}

static UINT32 h3_build_initial_packet(UINT8 *pkt, const UINT8 *ch, UINT32 chlen) {
    UINT8 *f = g_h3_hdr;
    UINT32 n = 0;
    f[n++] = H3_FRAME_CRYPTO;
    n += h3_vint_put(f + n, 0);
    n += h3_vint_put(f + n, chlen);
    h3_copy(f + n, ch, chlen); n += chlen;
    return h3_build_long(pkt, H3_PKT_MAX, 0, 0, g_h3.init_dcid,
                         g_h3.init_dcid_len, g_h3.scid, g_h3.scid_len,
                         (const UINT8 *)0, 0, f, n, &g_h3.init_c, 1200u);
}

static UINT32 h3_build_finish_packet(UINT8 *pkt) {
    UINT8 *f = g_h3_hdr;
    UINT32 n = 0;
    UINT32 a = h3_ack_frame(g_h3_hdr + 64u, 1);
    if (a != 0u) {
        h3_copy(f + n, g_h3_hdr + 64u, a);
        n += a;
        g_h3.ack_dirty[1] = 0;
    }
    f[n++] = H3_FRAME_CRYPTO;
    n += h3_vint_put(f + n, 0);
    n += h3_vint_put(f + n, 36u);
    h3_copy(f + n, g_h3.client_finished, 36u);
    n += 36u;
    return h3_build_long(pkt, H3_PKT_MAX, 2, 1, g_h3.server_scid,
                         g_h3.server_scid_len, g_h3.scid, g_h3.scid_len,
                         (const UINT8 *)0, 0, f, n, &g_h3.hs_c, 0u);
}

static UINT32 h3_build_control_packet(UINT8 *pkt) {
    UINT8 *f = g_h3_hdr;
    UINT8 *sd = g_h3_ctl;
    UINT32 sn = 0, n = 0, a;
    /* client control stream type 0x00 + SETTINGS frame */
    sd[sn++] = 0x00u;
    sd[sn++] = H3_HTTP_SETTINGS;
    sd[sn++] = 0x0du; /* 13 bytes of settings */
    /* QPACK_MAX_TABLE_CAPACITY = 0 */
    sd[sn++] = 0x01u; sd[sn++] = 0x01u; sd[sn++] = 0x00u;
    /* MAX_FIELD_SECTION_SIZE = 16384 */
    sd[sn++] = 0x06u; sd[sn++] = 0x04u;
    sd[sn++] = 0x80u; sd[sn++] = 0x00u; sd[sn++] = 0x40u; sd[sn++] = 0x00u;
    /* QPACK_BLOCKED_STREAMS = 0 */
    sd[sn++] = 0x07u; sd[sn++] = 0x01u; sd[sn++] = 0x00u;
    a = h3_ack_frame(f, 2);
    if (a != 0u) {
        n += a;
        g_h3.ack_dirty[2] = 0;
    }
    /* STREAM frame, stream id 2, LEN set, FIN clear: 0x0a */
    f[n++] = 0x0au;
    n += h3_vint_put(f + n, 2u);
    n += h3_vint_put(f + n, sn);
    h3_copy(f + n, sd, sn); n += sn;
    return h3_build_short(pkt, H3_PKT_MAX, f, n, &g_h3.ap_c);
}

static UINT32 h3_build_request_packet(UINT8 *pkt, const char *host, UINT16 port,
                                      const char *path, const char *cookie) {
    UINT8 *f = g_h3_hdr;
    UINT32 qn, n = 0, a;
    const char *use_path = (path && path[0]) ? path : "/";
    qn = h3_build_qpack_request(host, port, use_path, cookie, g_h3_req,
                                sizeof(g_h3_req));
    if (qn == 0u) return 0u;
    /* Request stream payload: HEADERS frame type 0x01 + length + QPACK block. */
    /* Build into a scratch region after request block to avoid overlap. */
    {
        UINT8 *st = g_h3_ctl + 64u; /* ctl not used in same packet */
        UINT32 sl = 0;
        st[sl++] = H3_HTTP_HEADERS;
        sl += h3_vint_put(st + sl, qn);
        h3_copy(st + sl, g_h3_req, qn); sl += qn;
        a = h3_ack_frame(f, 2);
        if (a != 0u) {
            n += a;
            g_h3.ack_dirty[2] = 0;
        }
        /* STREAM id 0, LEN + FIN (0x0b) */
        f[n++] = 0x0bu;
        n += h3_vint_put(f + n, 0u);
        n += h3_vint_put(f + n, sl);
        h3_copy(f + n, st, sl); n += sl;
    }
    return h3_build_short(pkt, H3_PKT_MAX, f, n, &g_h3.ap_c);
}

static const char *h3_reason(UINT16 st) {
    switch (st) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 303: return "See Other";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Response";
    }
}

static UINT32 h3_uint_str(char *out, UINT32 v) {
    char rev[12];
    UINT32 n = 0, i;
    if (v == 0u) { out[0] = '0'; return 1; }
    while (v > 0u && n < sizeof(rev)) {
        rev[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    for (i = 0; i < n; i++) out[i] = rev[n - 1u - i];
    return n;
}

static int h3_headers_has_content_length(void) {
    const char *needle = "content-length:";
    UINT32 nl = 15u, i, j;
    for (i = 0; i + nl <= g_h3.headers_len; i++) {
        int ok = 1;
        for (j = 0; j < nl; j++) {
            UINT8 c = (UINT8)g_h3.headers[i + j];
            if (c >= 'A' && c <= 'Z') c = (UINT8)(c + 32u);
            if (c != (UINT8)needle[j]) { ok = 0; break; }
        }
        if (ok) return 1;
    }
    return 0;
}

static int h3_synthesize(UINT8 *out, UINT32 cap) {
    UINT32 n = 0, i, blen;
    const char *reason = h3_reason(g_h3.http_status);
    char num[16];
    UINT32 nn;
    const char *prefix = "HTTP/1.1 ";
    const char *crlf = "\r\n";
    const char *clh = "content-length: ";

    if (cap < 64u) return -1;
#define H3_APPEND_STR(s) do { \
        const char *_s = (s); \
        while (*_s && n < cap) out[n++] = (UINT8)*_s++; \
    } while (0)
    H3_APPEND_STR(prefix);
    nn = h3_uint_str(num, g_h3.http_status);
    for (i = 0; i < nn && n < cap; i++) out[n++] = (UINT8)num[i];
    if (n < cap) out[n++] = ' ';
    H3_APPEND_STR(reason);
    H3_APPEND_STR(crlf);
    for (i = 0; i < g_h3.headers_len && n < cap; i++) {
        out[n++] = (UINT8)g_h3.headers[i];
    }
    if (!h3_headers_has_content_length()) {
        H3_APPEND_STR(clh);
        nn = h3_uint_str(num, g_h3.body_len);
        for (i = 0; i < nn && n < cap; i++) out[n++] = (UINT8)num[i];
        H3_APPEND_STR(crlf);
    }
    H3_APPEND_STR(crlf);
    blen = g_h3.body_len;
    if (blen > cap - n) blen = cap - n;
    for (i = 0; i < blen; i++) out[n++] = g_h3.body[i];
#undef H3_APPEND_STR
    return (int)n;
}

static void h3_send_close_app(void) {
    UINT8 *f = g_h3_hdr;
    UINT32 n = 0;
    UINT8 pkt[H3_PKT_MAX];
    UINT32 plen;
    if (!g_h3.ap_c.ready) return;
    f[n++] = H3_FRAME_CONN_CLOSE_APP;
    n += h3_vint_put(f + n, 0x0100u); /* H3_NO_ERROR */
    n += h3_vint_put(f + n, 0u);      /* reason phrase length */
    plen = h3_build_short(pkt, sizeof(pkt), f, n, &g_h3.ap_c);
    (void)h3_try_send(pkt, plen);
}

void net_h3_input(const UINT8 *data, UINT32 len, UINT32 src, UINT16 sport) {
    UINT8 next;
    if (!g_h3.active || data == (const UINT8 *)0) return;
    if (src != g_h3.peer_ip || sport != g_h3.peer_port) return;
    if (len == 0u || len > H3_PKT_MAX) return;
    next = (UINT8)((g_h3.rxq_tail + 1u) % H3_RXQ_SLOTS);
    if (next == g_h3.rxq_head) return; /* queue full: drop */
    h3_copy(g_h3.rxq_data[g_h3.rxq_tail], data, len);
    g_h3.rxq_len[g_h3.rxq_tail] = (UINT16)len;
    g_h3.rxq_src[g_h3.rxq_tail] = src;
    g_h3.rxq_sport[g_h3.rxq_tail] = sport;
    g_h3.rxq_tail = next;
}

int net_http3_get_ex(UINT32 ip, UINT16 port, const char *host, const char *path,
                     const char *cookie, UINT64 now_unix,
                     const x509_der_t *roots, UINT32 nroots,
                     UINT8 *out, UINT32 cap) {
    UINT32 chlen, plen;
    UINT64 start, now, last_init = 0, last_fin = 0, last_ctl = 0, last_req = 0;
    int init_ok = 0, fin_ok = 0, ctl_ok = 0, req_ok = 0;
    int result = -1;
    UINT8 base[32];

    if (ip == 0u || host == (const char *)0 || host[0] == 0 ||
        out == (UINT8 *)0 || cap == 0u || nroots == 0u ||
        roots == (const x509_der_t *)0) {
        return -1;
    }
    memset(&g_h3, 0, sizeof(g_h3));
    g_h3_peer_max_uni = 3;
    g_h3_peer_max_bidi = 3;
    g_h3.active = 1;
    g_h3.peer_ip = ip;
    g_h3.peer_port = port ? port : 443u;
    g_h3.roots = roots;
    g_h3.nroots = nroots;
    g_h3.now_unix = now_unix ? now_unix : rtc_unix();
    g_h3.host = host;
    g_h3.hash = tls_hash_sha256(novus_rs_sha256);

    g_h3.scid_len = 8u;
    g_h3.init_dcid_len = 8u;
    tls_rng_bytes(g_h3.scid, 8u);
    tls_rng_bytes(g_h3.init_dcid, 8u);
    tls_rng_bytes(g_h3.client_random, 32u);
    tls_rng_bytes(g_h3.session_id, 32u);
    tls_rng_bytes(g_h3.priv, 32u);
    memset(base, 0, sizeof(base));
    base[0] = 9u;
    tls_x25519(g_h3.pub, g_h3.priv, base);
    g_h3.suite = 0x1301u;
    h3_derive_initial_keys(&g_h3.init_c, &g_h3.init_s, g_h3.init_dcid,
                           g_h3.init_dcid_len);
    tls13_transcript_reset();
    chlen = h3_build_clienthello(g_h3_ch, sizeof(g_h3_ch));
    if (chlen == 0u) {
        h3_log("[HTTP3] clienthello build fail\n");
        g_h3.active = 0;
        return -1;
    }
    tls13_transcript_add(g_h3_ch, chlen);

    start = cpu_uptime_us();
    for (;;) {
        now = cpu_uptime_us();
        net_tick();
        while (g_h3.rxq_head != g_h3.rxq_tail) {
            UINT8 slot = g_h3.rxq_head;
            UINT32 dlen = g_h3.rxq_len[slot];
            g_h3.rxq_head = (UINT8)((slot + 1u) % H3_RXQ_SLOTS);
            if (h3_process_datagram(g_h3.rxq_data[slot], dlen) != 0) {
                h3_log("[HTTP3] packet processing failed\n");
                goto done;
            }
        }
        if (g_h3.have_status && g_h3.rx_fin && g_h3.rx_consumed >= g_h3.rx_highest &&
            g_h3.rx_contig >= g_h3.rx_highest) {
            result = 1;
            break;
        }
        if (now - start > 6000000ull) {
            h3_log("[HTTP3] timeout\n");
            break;
        }
        if (!g_h3.got_initial_packet && now - start > 2500000ull) {
            h3_log("[HTTP3] no initial response\n");
            break;
        }
        if (g_h3.tls_state == 0 && now - start < 2500000ull) {
            if (!init_ok || now - last_init >= 300000ull) {
                plen = h3_build_initial_packet(g_h3_initpkt, g_h3_ch, chlen);
                if (h3_try_send(g_h3_initpkt, plen) == 0) init_ok = 1;
                last_init = now;
            }
        }
        if (g_h3.need_finish && !g_h3.have_status && !g_h3.got_handshake_done &&
            g_h3.hs_c.ready) {
            if (!fin_ok || now - last_fin >= 400000ull) {
                plen = h3_build_finish_packet(g_h3_hspkt);
                if (h3_try_send(g_h3_hspkt, plen) == 0) fin_ok = 1;
                last_fin = now;
            }
        }
        if (fin_ok && g_h3.ap_c.ready && !g_h3.have_status) {
            if (!ctl_ok || now - last_ctl >= 900000ull) {
                plen = h3_build_control_packet(g_h3_apppkt);
                if (h3_try_send(g_h3_apppkt, plen) == 0) ctl_ok = 1;
                last_ctl = now;
            }
            if (!req_ok || now - last_req >= 900000ull) {
                plen = h3_build_request_packet(g_h3_apppkt, host, g_h3.peer_port,
                                               path, cookie);
                if (h3_try_send(g_h3_apppkt, plen) == 0) req_ok = 1;
                last_req = now;
            }
        }
        sched_yield();
    }
done:
    if (result == 1) h3_send_close_app();
    g_h3.active = 0;
    if (result == 1) {
        result = h3_synthesize(out, cap);
    }
    return result;
}
