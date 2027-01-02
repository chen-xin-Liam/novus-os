/**
 * Novus OS - self-developed SSH-2 server transport.
 *
 * See ssh_server.h for the supported wire subset. This translation unit
 * is freestanding: no libc, no heap, no globals. It reuses the kernel's
 * X25519 and AES block cipher plus the Rust SHA-256 / Ed25519 FFI.
 */
#include "ssh_server.h"
#include "novuslib_rs.h"
#include "../tls/x25519.h"


#define SSH_MSG_DISCONNECT 1u
#define SSH_MSG_IGNORE 2u
#define SSH_MSG_UNIMPLEMENTED 3u
#define SSH_MSG_DEBUG 4u
#define SSH_MSG_SERVICE_REQUEST 5u
#define SSH_MSG_SERVICE_ACCEPT 6u
#define SSH_MSG_KEXINIT 20u
#define SSH_MSG_NEWKEYS 21u
#define SSH_MSG_KEX_ECDH_INIT 30u
#define SSH_MSG_KEX_ECDH_REPLY 31u
#define SSH_MSG_USERAUTH_REQUEST 50u
#define SSH_MSG_USERAUTH_FAILURE 51u
#define SSH_MSG_USERAUTH_SUCCESS 52u
#define SSH_MSG_USERAUTH_PK_OK 60u
#define SSH_MSG_CHANNEL_OPEN 90u
#define SSH_MSG_CHANNEL_OPEN_CONFIRMATION 91u
#define SSH_MSG_CHANNEL_OPEN_FAILURE 92u
#define SSH_MSG_CHANNEL_WINDOW_ADJUST 93u
#define SSH_MSG_CHANNEL_DATA 94u
#define SSH_MSG_CHANNEL_EOF 96u
#define SSH_MSG_CHANNEL_CLOSE 97u
#define SSH_MSG_CHANNEL_REQUEST 98u
#define SSH_MSG_CHANNEL_SUCCESS 99u
#define SSH_MSG_CHANNEL_FAILURE 100u

#define SSH_PH_WAIT_BANNER 0u
#define SSH_PH_WAIT_KEXINIT 1u
#define SSH_PH_WAIT_NEWKEYS 2u
#define SSH_PH_AUTH 3u
#define SSH_PH_CONN 4u

static void s_memcpy(void *d, const void *s, UINT32 n) {
    __builtin_memcpy(d, s, n);
}
static void s_memmove(void *d, const void *s, UINT32 n) {
    UINT8 *dd = (UINT8 *)d;
    const UINT8 *ss = (const UINT8 *)s;
    UINT32 i;
    if (dd < ss) {
        for (i = 0; i < n; i++) dd[i] = ss[i];
    } else if (dd > ss) {
        for (i = n; i > 0u; i--) dd[i - 1u] = ss[i - 1u];
    }
}
static void s_memset(void *d, int v, UINT32 n) {
    __builtin_memset(d, v, n);
}
static int s_memcmp(const void *a, const void *b, UINT32 n) {
    return __builtin_memcmp(a, b, n);
}
static UINT32 get32(const UINT8 *p) {
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}
static void put32(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v >> 24);
    p[1] = (UINT8)(v >> 16);
    p[2] = (UINT8)(v >> 8);
    p[3] = (UINT8)v;
}

typedef struct {
    const UINT8 *p;
    UINT32 len;
    UINT32 off;
} rd_t;

static int rd_u8(rd_t *r, UINT8 *v) {
    if (r->off + 1u > r->len) return -1;
    *v = r->p[r->off++];
    return 0;
}
static int rd_u32(rd_t *r, UINT32 *v) {
    if (r->off + 4u > r->len) return -1;
    *v = get32(r->p + r->off);
    r->off += 4u;
    return 0;
}
static int rd_str(rd_t *r, const UINT8 **p, UINT32 *len) {
    UINT32 n;
    if (rd_u32(r, &n) != 0) return -1;
    if (n > r->len - r->off) return -1;
    *p = r->p + r->off;
    *len = n;
    r->off += n;
    return 0;
}
static int rd_skip(rd_t *r, UINT32 n) {
    if (n > r->len - r->off) return -1;
    r->off += n;
    return 0;
}

typedef struct {
    UINT8 *p;
    UINT32 cap;
    UINT32 off;
} wr_t;

static int wr_raw(wr_t *w, const void *src, UINT32 n) {
    if (n > w->cap - w->off) return -1;
    s_memcpy(w->p + w->off, src, n);
    w->off += n;
    return 0;
}
static int wr_u8(wr_t *w, UINT8 v) {
    return wr_raw(w, &v, 1u);
}
static int wr_u32(wr_t *w, UINT32 v) {
    UINT8 b[4];
    put32(b, v);
    return wr_raw(w, b, 4u);
}
static int wr_str(wr_t *w, const void *src, UINT32 n) {
    if (wr_u32(w, n) != 0) return -1;
    return wr_raw(w, src, n);
}
static int wr_cstr(wr_t *w, const char *s) {
    UINT32 n = 0;
    while (s[n] != '\0') n++;
    return wr_str(w, s, n);
}

static int list_has(const UINT8 *p, UINT32 len, const char *name) {
    UINT32 i = 0;
    UINT32 nlen = 0;
    while (name[nlen] != '\0') nlen++;
    while (i < len) {
        UINT32 start = i;
        while (i < len && p[i] != (UINT8)',') i++;
        if (i - start == nlen && s_memcmp(p + start, name, nlen) == 0)
            return 1;
        if (i < len) i++;
    }
    return 0;
}

static void sha256_cb(const ssh_server_t *s, const UINT8 *d, UINT32 n,
                      UINT8 out[32]) {
    s->ops.sha256(d, (UINT64)n, out);
}

/* HMAC-SHA256 used for packet MACs. hashbuf is large enough for the SSH
 * packet plaintext + one block. */
static void hmac_sha256(ssh_server_t *s, const UINT8 *key, UINT32 keylen,
                        const UINT8 *data, UINT32 len, UINT8 out[32]) {
    UINT8 k[64];
    UINT8 inner[32];
    UINT32 i;

    s_memset(k, 0, sizeof(k));
    if (keylen > 64u) {
        s->ops.sha256(key, (UINT64)keylen, k);
    } else if (keylen != 0u) {
        s_memcpy(k, key, keylen);
    }
    for (i = 0; i < 64u; i++) s->hashbuf[i] = (UINT8)(k[i] ^ 0x36u);
    s_memcpy(s->hashbuf + 64u, data, len);
    s->ops.sha256(s->hashbuf, (UINT64)len + 64u, inner);
    for (i = 0; i < 64u; i++) s->hashbuf[i] = (UINT8)(k[i] ^ 0x5cu);
    s_memcpy(s->hashbuf + 64u, inner, 32u);
    s->ops.sha256(s->hashbuf, 96u, out);
}

static void ctr_block(const aes_ctx_t *ctx, UINT8 ctr[16], UINT8 out[16]) {
    int i;
    aes_encrypt_block(ctx, ctr, out);
    for (i = 15; i >= 0; i--) {
        ctr[i] = (UINT8)(ctr[i] + 1u);
        if (ctr[i] != 0u) break;
    }
}

static void ctr_apply(const aes_ctx_t *ctx, UINT8 ctr[16],
                      UINT8 ks[16], UINT32 *ks_off, UINT8 *data, UINT32 len) {
    UINT32 i;
    for (i = 0; i < len; i++) {
        if (*ks_off == 0u) ctr_block(ctx, ctr, ks);
        data[i] ^= ks[*ks_off];
        *ks_off = (*ks_off + 1u) & 15u;
    }
}

static int out_append(ssh_server_t *s, const UINT8 *p, UINT32 n) {
    if (n > SSH_MAX_OUT - s->outlen) return -1;
    s_memcpy(s->outbuf + s->outlen, p, n);
    s->outlen += n;
    return 0;
}

static void fill_random(ssh_server_t *s, UINT8 *out, UINT32 n) {
    s->ops.rng(s->ops.ctx, out, n);
}

static int send_packet(ssh_server_t *s, const UINT8 *payload, UINT32 plen) {
    UINT8 *pkt = s->tx_pending;
    UINT32 block = s->out_enc ? 16u : 8u;
    UINT32 pad = block - ((5u + plen) % block);
    UINT32 total;

    if (pad < 4u) pad += block;
    total = 4u + 1u + plen + pad;
    if (total > sizeof(s->tx_pending)) return -1;
    put32(pkt, 1u + plen + pad);
    pkt[4] = (UINT8)pad;
    if (plen != 0u) s_memcpy(pkt + 5u, payload, plen);
    fill_random(s, pkt + 5u + plen, pad);

    if (!s->out_enc) {
        if (out_append(s, pkt, total) != 0) return -1;
        s->out_seq++;
        return 0;
    }
    {
        UINT8 mac[32];

        put32(s->mac_in, s->out_seq);
        s_memcpy(s->mac_in + 4u, pkt, total);
        hmac_sha256(s, s->mac_key_s2c, 32u, s->mac_in, total + 4u, mac);
        ctr_apply(&s->aes_s2c, s->ctr_s2c, s->ks_s2c, &s->ks_off_s2c,
                  pkt, total);
        if (out_append(s, pkt, total) != 0) return -1;
        if (out_append(s, mac, 32u) != 0) return -1;
        s->out_seq++;
        return 0;
    }
}

static void send_disconnect(ssh_server_t *s, UINT32 reason) {
    UINT8 pay[64];
    wr_t w;
    w.p = pay;
    w.cap = sizeof(pay);
    w.off = 0;
    (void)wr_u8(&w, SSH_MSG_DISCONNECT);
    (void)wr_u32(&w, reason);
    (void)wr_cstr(&w, "protocol error");
    (void)wr_cstr(&w, "");
    (void)send_packet(s, pay, w.off);
    s->done = 1;
}

static int server_send_kexinit(ssh_server_t *s) {
    wr_t w;
    UINT8 cookie[16];

    fill_random(s, cookie, 16u);
    w.p = s->i_s;
    w.cap = sizeof(s->i_s);
    w.off = 0;
    if (wr_u8(&w, SSH_MSG_KEXINIT) != 0 ||
        wr_raw(&w, cookie, 16u) != 0 ||
        wr_cstr(&w, "curve25519-sha256,curve25519-sha256@libssh.org") != 0 ||
        wr_cstr(&w, "ssh-ed25519") != 0 ||
        wr_cstr(&w, "aes128-ctr") != 0 ||
        wr_cstr(&w, "aes128-ctr") != 0 ||
        wr_cstr(&w, "hmac-sha2-256") != 0 ||
        wr_cstr(&w, "hmac-sha2-256") != 0 ||
        wr_cstr(&w, "none") != 0 ||
        wr_cstr(&w, "none") != 0 ||
        wr_cstr(&w, "") != 0 ||
        wr_cstr(&w, "") != 0 ||
        wr_u8(&w, 0u) != 0 ||
        wr_u32(&w, 0u) != 0) {
        return -1;
    }
    s->i_s_len = w.off;
    s->kex_sent = 1u;
    return send_packet(s, s->i_s, s->i_s_len);
}

static void derive_key(ssh_server_t *s, UINT8 letter, UINT8 *out, UINT32 need) {
    wr_t w;
    UINT8 digest[32];

    w.p = s->hashbuf;
    w.cap = sizeof(s->hashbuf);
    w.off = 0;
    (void)wr_str(&w, s->k_mpint, s->k_mpint_len);
    (void)wr_raw(&w, s->session_id, 32u);
    (void)wr_u8(&w, letter);
    (void)wr_raw(&w, s->session_id, 32u);
    sha256_cb(s, s->hashbuf, w.off, digest);
    s_memcpy(out, digest, need);
}

static int handle_kexinit(ssh_server_t *s, const UINT8 *pay, UINT32 plen) {
    rd_t r;
    const UINT8 *l;
    UINT32 n;
    int i;

    if (plen > sizeof(s->i_c)) return -1;
    s_memcpy(s->i_c, pay, plen);
    s->i_c_len = plen;
    r.p = pay;
    r.len = plen;
    r.off = 0;
    if (rd_skip(&r, 17u) != 0) return -1;
    for (i = 0; i < 10; i++) {
        if (rd_str(&r, &l, &n) != 0) { return -1; }
        if (i == 0) {
            if (!list_has(l, n, "curve25519-sha256") &&
                !list_has(l, n, "curve25519-sha256@libssh.org")) {
                return -1;
            }
        } else if (i == 1) {
            if (!list_has(l, n, "ssh-ed25519")) { return -1; }
        } else if (i == 2 || i == 3) {
            if (!list_has(l, n, "aes128-ctr")) { return -1; }
        } else if (i == 4 || i == 5) {
            if (!list_has(l, n, "hmac-sha2-256")) { return -1; }
        } else if (i == 6 || i == 7) {
            if (!list_has(l, n, "none")) { return -1; }
        }
    }
    return 0;
}

static int handle_kex_ecdh(ssh_server_t *s, const UINT8 *pay, UINT32 plen) {
    rd_t r;
    const UINT8 *qc;
    UINT32 qc_len;
    UINT8 priv[32];
    UINT8 qs[32];
    UINT8 shared[32];
    UINT8 ks[64];
    UINT8 sig[64];
    UINT8 h[32];
    wr_t w;
    UINT32 i;
    UINT32 kslen;

    if (s->i_c_len == 0u || s->i_s_len == 0u) return -1;
    r.p = pay;
    r.len = plen;
    r.off = 0;
    if (rd_skip(&r, 1u) != 0) return -1;
    if (rd_str(&r, &qc, &qc_len) != 0 || qc_len != 32u) return -1;

    fill_random(s, priv, 32u);
    priv[0] = (UINT8)(priv[0] & 248u);
    priv[31] = (UINT8)((priv[31] & 127u) | 64u);
    {
        UINT8 base[32];
        s_memset(base, 0, 32u);
        base[0] = 9u;
        tls_x25519(qs, priv, base);
        tls_x25519(shared, priv, qc);
    }
    for (i = 0; i < 32u; i++) {
        if (shared[i] != 0u) break;
    }
    if (i == 32u) return -1;

    {
        UINT32 start = 0;
        UINT32 n;
        while (start < 31u && shared[start] == 0u) start++;
        n = 32u - start;
        if ((shared[start] & 0x80u) != 0u) {
            s->k_mpint[0] = 0u;
            s_memcpy(s->k_mpint + 1u, shared + start, n);
            s->k_mpint_len = n + 1u;
        } else {
            s_memcpy(s->k_mpint, shared + start, n);
            s->k_mpint_len = n;
        }
    }

    w.p = ks;
    w.cap = sizeof(ks);
    w.off = 0;
    if (wr_cstr(&w, SSH_HOST_KEY_ALG) != 0) return -1;
    if (wr_str(&w, s->host_pub, 32u) != 0) return -1;
    kslen = w.off;

    w.p = s->hashbuf;
    w.cap = sizeof(s->hashbuf);
    w.off = 0;
    if (wr_str(&w, s->v_c, s->v_c_len) != 0) return -1;
    if (wr_str(&w, s->v_s, s->v_s_len) != 0) return -1;
    if (wr_str(&w, s->i_c, s->i_c_len) != 0) return -1;
    if (wr_str(&w, s->i_s, s->i_s_len) != 0) return -1;
    if (wr_str(&w, ks, kslen) != 0) return -1;
    if (wr_str(&w, qc, 32u) != 0) return -1;
    if (wr_str(&w, qs, 32u) != 0) return -1;
    if (wr_str(&w, s->k_mpint, s->k_mpint_len) != 0) return -1;
    sha256_cb(s, s->hashbuf, w.off, h);
    s_memcpy(s->session_id, h, 32u);

    if (!novus_rs_ed25519_sign(sig, h, 32u, s->cfg.host_seed)) {
        return -1;
    }

    w.p = s->hashbuf;
    w.cap = sizeof(s->hashbuf);
    w.off = 0;
    if (wr_u8(&w, SSH_MSG_KEX_ECDH_REPLY) != 0) return -1;
    if (wr_str(&w, ks, kslen) != 0) return -1;
    if (wr_str(&w, qs, 32u) != 0) return -1;
    if (wr_u32(&w, 4u + (UINT32)(sizeof(SSH_HOST_KEY_ALG) - 1u) + 4u + 64u) != 0)
        return -1;
    if (wr_cstr(&w, SSH_HOST_KEY_ALG) != 0) return -1;
    if (wr_str(&w, sig, 64u) != 0) return -1;
    if (send_packet(s, s->hashbuf, w.off) != 0) return -1;

    {
        UINT8 iv_c[16], iv_s[16], key_c[16], key_s[16];
        UINT8 mac_c[32], mac_s[32];
        derive_key(s, (UINT8)'A', iv_c, 16u);
        derive_key(s, (UINT8)'B', iv_s, 16u);
        derive_key(s, (UINT8)'C', key_c, 16u);
        derive_key(s, (UINT8)'D', key_s, 16u);
        derive_key(s, (UINT8)'E', mac_c, 32u);
        derive_key(s, (UINT8)'F', mac_s, 32u);
        if (aes_init(&s->aes_c2s, key_c, 16u) != 0) return -1;
        if (aes_init(&s->aes_s2c, key_s, 16u) != 0) return -1;
        s_memcpy(s->ctr_c2s, iv_c, 16u);
        s_memcpy(s->ctr_s2c, iv_s, 16u);
        s_memcpy(s->mac_key_c2s, mac_c, 32u);
        s_memcpy(s->mac_key_s2c, mac_s, 32u);
        s->ks_off_c2s = 0u;
        s->ks_off_s2c = 0u;
    }
    {
        UINT8 nk = SSH_MSG_NEWKEYS;
        if (send_packet(s, &nk, 1u) != 0) return -1;
    }
    s->out_enc = 1u;
    s->phase = SSH_PH_WAIT_NEWKEYS;
    return 0;
}

static int auth_user_ok(const ssh_server_t *s, const UINT8 *user,
                        UINT32 user_len) {
    if (s->cfg.username_len == 0u) return 1;
    return user_len == s->cfg.username_len &&
           s_memcmp(user, s->cfg.username, user_len) == 0;
}

static int auth_pub_enabled(const ssh_server_t *s) {
    UINT32 i;
    for (i = 0; i < 32u; i++) {
        if (s->cfg.auth_pub[i] != 0u) return 1;
    }
    return 0;
}

static void send_auth_failure(ssh_server_t *s) {
    UINT8 pay[96];
    const char *methods = (s->cfg.password_len != 0u) ?
                          "publickey,password" : "publickey";
    wr_t w;
    w.p = pay;
    w.cap = sizeof(pay);
    w.off = 0;
    (void)wr_u8(&w, SSH_MSG_USERAUTH_FAILURE);
    (void)wr_cstr(&w, methods);
    (void)wr_u8(&w, 0u);
    (void)send_packet(s, pay, w.off);
}

static void send_auth_success(ssh_server_t *s) {
    UINT8 msg = SSH_MSG_USERAUTH_SUCCESS;
    (void)send_packet(s, &msg, 1u);
    s->authed = 1u;
    s->phase = SSH_PH_CONN;
}

static int handle_userauth(ssh_server_t *s, const UINT8 *pay, UINT32 plen) {
    rd_t r;
    UINT8 msg;
    const UINT8 *user, *service, *method;
    UINT32 user_len, service_len, method_len;

    r.p = pay;
    r.len = plen;
    r.off = 0;
    if (rd_u8(&r, &msg) != 0 || msg != SSH_MSG_USERAUTH_REQUEST) return -1;
    if (rd_str(&r, &user, &user_len) != 0 ||
        rd_str(&r, &service, &service_len) != 0 ||
        rd_str(&r, &method, &method_len) != 0) return -1;
    if (service_len != 14u || s_memcmp(service, "ssh-connection", 14u) != 0) {
        send_auth_failure(s);
        return 0;
    }
    if (method_len == 9u && s_memcmp(method, "publickey", 9u) == 0) {
        UINT8 has_sig;
        const UINT8 *alg, *blob;
        UINT32 alg_len, blob_len;
        UINT32 signed_len;
        if (rd_u8(&r, &has_sig) != 0 ||
            rd_str(&r, &alg, &alg_len) != 0 ||
            rd_str(&r, &blob, &blob_len) != 0) return -1;
        signed_len = r.off;

        /* Parse the key blob: string alg, string 32-byte key. */
        {
            rd_t kr;
            const UINT8 *kal, *kp;
            UINT32 kal_len, kp_len;
            kr.p = blob;
            kr.len = blob_len;
            kr.off = 0;
            if (rd_str(&kr, &kal, &kal_len) != 0 ||
                rd_str(&kr, &kp, &kp_len) != 0 ||
                kal_len != 11u || s_memcmp(kal, "ssh-ed25519", 11u) != 0 ||
                kp_len != 32u ||
                alg_len != 11u || s_memcmp(alg, "ssh-ed25519", 11u) != 0) {
                send_auth_failure(s);
                return 0;
            }
            if (!auth_pub_enabled(s) ||
                s_memcmp(kp, s->cfg.auth_pub, 32u) != 0) {
                send_auth_failure(s);
                return 0;
            }
            if (!has_sig) {
                UINT8 pay2[160];
                wr_t w;
                w.p = pay2;
                w.cap = sizeof(pay2);
                w.off = 0;
                if (wr_u8(&w, SSH_MSG_USERAUTH_PK_OK) != 0 ||
                    wr_str(&w, alg, alg_len) != 0 ||
                    wr_str(&w, blob, blob_len) != 0) return -1;
                return send_packet(s, pay2, w.off);
            }
            {
                const UINT8 *sigblob, *sigalg, *sig;
                UINT32 sigblob_len, sigalg_len, sig_len;
                rd_t sr;
                if (rd_str(&r, &sigblob, &sigblob_len) != 0) return -1;
                sr.p = sigblob;
                sr.len = sigblob_len;
                sr.off = 0;
                if (rd_str(&sr, &sigalg, &sigalg_len) != 0 ||
                    rd_str(&sr, &sig, &sig_len) != 0 ||
                    sigalg_len != 11u ||
                    s_memcmp(sigalg, "ssh-ed25519", 11u) != 0 ||
                    sig_len != 64u) {
                    send_auth_failure(s);
                    return 0;
                }
                {
                    wr_t w;
                    UINT32 need = 4u + 32u + signed_len;
                    if (need > sizeof(s->hashbuf)) return -1;
                    w.p = s->hashbuf;
                    w.cap = sizeof(s->hashbuf);
                    w.off = 0;
                    if (wr_str(&w, s->session_id, 32u) != 0 ||
                        wr_raw(&w, pay, signed_len) != 0) return -1;
                    if (!auth_user_ok(s, user, user_len) ||
                        !novus_rs_ed25519_verify(sig, s->hashbuf,
                                                 (UINT64)w.off, kp)) {
                        send_auth_failure(s);
                        return 0;
                    }
                    send_auth_success(s);
                    return 0;
                }
            }
        }
    }
    if (method_len == 8u && s_memcmp(method, "password", 8u) == 0) {
        UINT8 change;
        const UINT8 *pw;
        UINT32 pw_len;
        UINT32 i;
        int ok = 1;
        if (rd_u8(&r, &change) != 0 ||
            rd_str(&r, &pw, &pw_len) != 0) return -1;
        (void)change;
        if (s->cfg.password_len == 0u || pw_len != s->cfg.password_len ||
            !auth_user_ok(s, user, user_len)) {
            ok = 0;
        } else {
            for (i = 0; i < pw_len; i++) {
                if (pw[i] != (UINT8)s->cfg.password[i]) ok = 0;
            }
        }
        if (ok) {
            send_auth_success(s);
        } else {
            send_auth_failure(s);
        }
        return 0;
    }
    send_auth_failure(s);
    return 0;
}

static void send_channel_data(ssh_server_t *s, const UINT8 *data,
                              UINT32 len) {
    UINT32 off = 0;
    while (off < len) {
        UINT32 take = len - off;
        wr_t w;
        if (take > SSH_MAX_OUT_CHUNK) take = SSH_MAX_OUT_CHUNK;
        if (s->remote_max_packet != 0u &&
            take > s->remote_max_packet - 9u) {
            take = s->remote_max_packet - 9u;
        }
        if (take == 0u) break;
        w.p = s->hashbuf;
        w.cap = sizeof(s->hashbuf);
        w.off = 0;
        if (wr_u8(&w, SSH_MSG_CHANNEL_DATA) != 0 ||
            wr_u32(&w, s->client_channel) != 0 ||
            wr_str(&w, data + off, take) != 0) break;
        if (send_packet(s, s->hashbuf, w.off) != 0) break;
        off += take;
    }
}

static void send_channel_reply(ssh_server_t *s, UINT8 msg) {
    UINT8 pay[5];
    put32(pay + 1, s->client_channel);
    pay[0] = msg;
    (void)send_packet(s, pay, 5u);
}

static void send_exit_status(ssh_server_t *s, UINT32 code) {
    wr_t w;
    w.p = s->hashbuf;
    w.cap = sizeof(s->hashbuf);
    w.off = 0;
    if (wr_u8(&w, SSH_MSG_CHANNEL_REQUEST) != 0 ||
        wr_u32(&w, s->client_channel) != 0 ||
        wr_cstr(&w, "exit-status") != 0 ||
        wr_u8(&w, 0u) != 0 ||
        wr_u32(&w, code) != 0) return;
    (void)send_packet(s, s->hashbuf, w.off);
}

static void send_eof_close(ssh_server_t *s) {
    UINT8 pay[5];
    pay[0] = SSH_MSG_CHANNEL_EOF;
    put32(pay + 1, s->client_channel);
    (void)send_packet(s, pay, 5u);
    pay[0] = SSH_MSG_CHANNEL_CLOSE;
    (void)send_packet(s, pay, 5u);
    s->exec_done = 1u;
    s->done = 1u;
}

static int is_exit_cmd(const char *cmd, UINT32 len) {
    while (len > 0u && (cmd[len - 1u] == ' ' || cmd[len - 1u] == '\t'))
        len--;
    if (len == 4u && s_memcmp(cmd, "exit", 4u) == 0) return 1;
    if (len == 6u && s_memcmp(cmd, "logout", 6u) == 0) return 1;
    return 0;
}

static void run_command(ssh_server_t *s, const char *cmd, UINT32 cmd_len,
                        int close_after) {
    UINT32 out_len = 0;
    UINT32 exit_code = 0;
    char cmdbuf[SSH_MAX_CMD + 1];

    if (cmd_len > SSH_MAX_CMD) cmd_len = SSH_MAX_CMD;
    s_memcpy(cmdbuf, cmd, cmd_len);
    cmdbuf[cmd_len] = '\0';
    s->exec_out[0] = '\0';
    if (s->ops.exec != (void *)0) {
        (void)s->ops.exec(s->ops.ctx, cmdbuf, cmd_len,
                          s->exec_out, SSH_MAX_OUT_CHUNK,
                          &out_len, &exit_code);
    } else {
        exit_code = 127u;
    }
    if (out_len > SSH_MAX_OUT_CHUNK) out_len = SSH_MAX_OUT_CHUNK;
    if (out_len != 0u) {
        send_channel_data(s, (const UINT8 *)s->exec_out, out_len);
    }
    if (close_after) {
        send_exit_status(s, exit_code);
        send_eof_close(s);
    } else {
        send_channel_data(s, (const UINT8 *)"novus> ", 7u);
    }
}

static int handle_channel_request(ssh_server_t *s, const UINT8 *pay,
                                  UINT32 plen) {
    rd_t r;
    UINT8 msg;
    UINT32 recipient;
    const UINT8 *req;
    UINT32 req_len;
    UINT8 want_reply;

    r.p = pay;
    r.len = plen;
    r.off = 0;
    if (rd_u8(&r, &msg) != 0 || msg != SSH_MSG_CHANNEL_REQUEST ||
        rd_u32(&r, &recipient) != 0 ||
        rd_str(&r, &req, &req_len) != 0 ||
        rd_u8(&r, &want_reply) != 0) return -1;
    (void)recipient;

    if (req_len == 7u && s_memcmp(req, "pty-req", 7u) == 0) {
        s->pty_allocated = 1u;
        if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_SUCCESS);
        return 0;
    }
    if (req_len == 3u && s_memcmp(req, "env", 3u) == 0) {
        if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_SUCCESS);
        return 0;
    }
    if (req_len == 13u && s_memcmp(req, "window-change", 13u) == 0) {
        if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_SUCCESS);
        return 0;
    }
    if (req_len == 4u && s_memcmp(req, "exec", 4u) == 0) {
        const UINT8 *cmd;
        UINT32 cmd_len;
        if (rd_str(&r, &cmd, &cmd_len) != 0) return -1;
        if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_SUCCESS);
        run_command(s, (const char *)cmd, cmd_len, 1);
        return 0;
    }
    if (req_len == 5u && s_memcmp(req, "shell", 5u) == 0) {
        s->shell_mode = 1u;
        s->line_len = 0u;
        if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_SUCCESS);
        send_channel_data(s, (const UINT8 *)"novus> ", 7u);
        return 0;
    }
    if (want_reply) send_channel_reply(s, SSH_MSG_CHANNEL_FAILURE);
    return 0;
}

static void shell_finish_line(ssh_server_t *s, int close_after) {
    UINT32 len = s->line_len;
    char cmd[SSH_MAX_CMD + 1];
    UINT32 i;
    s->line_len = 0u;
    while (len > 0u && (s->line[len - 1u] == ' ' || s->line[len - 1u] == '\t'))
        len--;
    for (i = 0; i < len; i++) cmd[i] = s->line[i];
    cmd[len] = '\0';
    if (len == 0u) {
        if (close_after) {
            send_exit_status(s, 0u);
            send_eof_close(s);
        } else {
            send_channel_data(s, (const UINT8 *)"novus> ", 7u);
        }
        return;
    }
    if (is_exit_cmd(cmd, len)) {
        send_exit_status(s, 0u);
        send_eof_close(s);
        return;
    }
    run_command(s, cmd, len, close_after);
}

static int handle_channel_data(ssh_server_t *s, const UINT8 *pay,
                               UINT32 plen) {
    rd_t r;
    UINT8 msg;
    UINT32 recipient;
    const UINT8 *data;
    UINT32 data_len;
    UINT32 i;

    r.p = pay;
    r.len = plen;
    r.off = 0;
    if (rd_u8(&r, &msg) != 0 || msg != SSH_MSG_CHANNEL_DATA ||
        rd_u32(&r, &recipient) != 0 ||
        rd_str(&r, &data, &data_len) != 0) return -1;
    (void)recipient;
    if (!s->shell_mode) return 0;
    for (i = 0; i < data_len; i++) {
        UINT8 c = data[i];
        if (c == '\r' || c == '\n') {
            if (s->pty_allocated) send_channel_data(s, (const UINT8 *)"\r\n", 2u);
            shell_finish_line(s, 0);
            if (s->done) return 0;
        } else if (c == 127u || c == 8u) {
            if (s->line_len > 0u) {
                s->line_len--;
                if (s->pty_allocated)
                    send_channel_data(s, (const UINT8 *)"\b \b", 3u);
            }
        } else if (c == 3u) {
            s->line_len = 0u;
            send_channel_data(s, (const UINT8 *)"^C\r\nnovus> ", 11u);
        } else if (c == 4u) {
            shell_finish_line(s, 1);
            if (s->done) return 0;
        } else if (c >= 32u && c < 127u && s->line_len < SSH_MAX_CMD) {
            s->line[s->line_len++] = (char)c;
            if (s->pty_allocated) send_channel_data(s, &c, 1u);
        }
    }
    return 0;
}

static int handle_packet(ssh_server_t *s, const UINT8 *pay, UINT32 plen) {
    UINT8 msg;

    if (plen == 0u) return -1;
    msg = pay[0];
    if (msg == SSH_MSG_IGNORE || msg == SSH_MSG_DEBUG) return 0;
    if (msg == SSH_MSG_DISCONNECT) {
        s->done = 1u;
        return 0;
    }
    if (s->phase == SSH_PH_WAIT_KEXINIT) {
        if (msg == SSH_MSG_KEXINIT) return handle_kexinit(s, pay, plen);
        if (msg == SSH_MSG_KEX_ECDH_INIT) return handle_kex_ecdh(s, pay, plen);
        return 0;
    }
    if (s->phase == SSH_PH_WAIT_NEWKEYS) {
        if (msg == SSH_MSG_NEWKEYS) {
            s->in_enc = 1u;
            s->phase = SSH_PH_AUTH;
            return 0;
        }
        return 0;
    }
    if (s->phase == SSH_PH_AUTH || s->phase == SSH_PH_CONN) {
        if (msg == SSH_MSG_SERVICE_REQUEST) {
            rd_t r;
            const UINT8 *svc;
            UINT32 svc_len;
            r.p = pay;
            r.len = plen;
            r.off = 1u;
            if (rd_str(&r, &svc, &svc_len) != 0) return -1;
            if (svc_len == 12u && s_memcmp(svc, "ssh-userauth", 12u) == 0) {
                UINT8 out[32];
                wr_t w;
                w.p = out;
                w.cap = sizeof(out);
                w.off = 0;
                if (wr_u8(&w, SSH_MSG_SERVICE_ACCEPT) != 0 ||
                    wr_str(&w, svc, svc_len) != 0) return -1;
                return send_packet(s, out, w.off);
            }
            send_disconnect(s, 7u);
            return 0;
        }
        if (msg == SSH_MSG_USERAUTH_REQUEST && s->phase == SSH_PH_AUTH) {
            return handle_userauth(s, pay, plen);
        }
        if (msg == SSH_MSG_CHANNEL_OPEN && s->phase == SSH_PH_CONN) {
            rd_t r;
            const UINT8 *ctype;
            UINT32 ctype_len;
            UINT32 sender, win, maxp;
            r.p = pay;
            r.len = plen;
            r.off = 1u;
            if (rd_str(&r, &ctype, &ctype_len) != 0 ||
                rd_u32(&r, &sender) != 0 ||
                rd_u32(&r, &win) != 0 ||
                rd_u32(&r, &maxp) != 0) return -1;
            if (ctype_len == 7u && s_memcmp(ctype, "session", 7u) == 0) {
                UINT8 out[32];
                wr_t w;
                s->client_channel = sender;
                s->remote_window = win;
                s->remote_max_packet = maxp;
                s->channel_open = 1u;
                s->shell_mode = 0u;
                s->pty_allocated = 0u;
                s->exec_done = 0u;
                w.p = out;
                w.cap = sizeof(out);
                w.off = 0;
                if (wr_u8(&w, SSH_MSG_CHANNEL_OPEN_CONFIRMATION) != 0 ||
                    wr_u32(&w, sender) != 0 ||
                    wr_u32(&w, 0u) != 0 ||
                    wr_u32(&w, 0x10000u) != 0 ||
                    wr_u32(&w, SSH_MAX_OUT_CHUNK) != 0) return -1;
                return send_packet(s, out, w.off);
            }
            {
                UINT8 out[64];
                wr_t w;
                w.p = out;
                w.cap = sizeof(out);
                w.off = 0;
                if (wr_u8(&w, SSH_MSG_CHANNEL_OPEN_FAILURE) != 0 ||
                    wr_u32(&w, sender) != 0 ||
                    wr_u32(&w, 3u) != 0 ||
                    wr_cstr(&w, "unsupported channel type") != 0 ||
                    wr_cstr(&w, "") != 0) return -1;
                return send_packet(s, out, w.off);
            }
        }
        if (msg == SSH_MSG_CHANNEL_REQUEST && s->phase == SSH_PH_CONN) {
            return handle_channel_request(s, pay, plen);
        }
        if (msg == SSH_MSG_CHANNEL_DATA && s->phase == SSH_PH_CONN) {
            return handle_channel_data(s, pay, plen);
        }
        if (msg == SSH_MSG_CHANNEL_EOF && s->phase == SSH_PH_CONN) {
            if (s->shell_mode) {
                if (s->line_len != 0u) shell_finish_line(s, 1);
                else {
                    send_exit_status(s, 0u);
                    send_eof_close(s);
                }
            }
            return 0;
        }
        if (msg == SSH_MSG_CHANNEL_CLOSE && s->phase == SSH_PH_CONN) {
            if (!s->exec_done) {
                UINT8 out[5];
                out[0] = SSH_MSG_CHANNEL_CLOSE;
                put32(out + 1, s->client_channel);
                (void)send_packet(s, out, 5u);
                s->exec_done = 1u;
            }
            s->done = 1u;
            return 0;
        }
        if (msg == SSH_MSG_CHANNEL_WINDOW_ADJUST) return 0;
        return 0;
    }
    (void)send_disconnect(s, 2u);
    return 0;
}

/* Process buffered packets until no complete packet remains. */
static int process_packets(ssh_server_t *s) {
    for (;;) {
        if (s->phase == SSH_PH_WAIT_BANNER) return 0;
        if (s->inlen < 4u) return 0;
        if (!s->in_enc) {
            UINT32 plen = get32(s->inbuf);
            UINT32 total;
            UINT32 pad;
            UINT32 paylen;
            if (plen < 2u || plen > SSH_MAX_PACKET + 64u) return -1;
            total = 4u + plen;
            if (s->inlen < total) return 0;
            pad = s->inbuf[4];
            if (pad < 4u || pad > plen - 1u) return -1;
            paylen = plen - 1u - pad;
            if (paylen > sizeof(s->rx_pkt)) return -1;
            s_memcpy(s->rx_pkt, s->inbuf + 5u, paylen);
            {
                UINT32 left = s->inlen - total;
                if (left != 0u)
                    s_memmove(s->inbuf, s->inbuf + total, left);
                s->inlen = left;
            }
            s->in_seq++;
            if (handle_packet(s, s->rx_pkt, paylen) != 0) { return -1; }
            continue;
        } else {
            UINT8 first[16];
            UINT8 tc[16], tks[16];
            UINT32 toff;
            UINT32 plen;
            UINT32 total;
            UINT32 pad;
            UINT32 paylen;
            UINT32 enc_len;
            UINT8 mac[32];
            UINT8 expect[32];

            if (s->inlen < 16u) return 0;
            s_memcpy(tc, s->ctr_c2s, 16u);
            s_memcpy(tks, s->ks_c2s, 16u);
            toff = s->ks_off_c2s;
            s_memcpy(first, s->inbuf, 16u);
            ctr_apply(&s->aes_c2s, tc, tks, &toff, first, 16u);
            plen = get32(first);
            if (plen < 2u || plen > SSH_MAX_PACKET) return -1;
            total = 4u + plen + 32u;
            if (s->inlen < total) return 0;
            enc_len = total - 32u;
            if (enc_len > sizeof(s->rx_pkt)) return -1;
            s_memcpy(s->rx_pkt, s->inbuf, enc_len);
            ctr_apply(&s->aes_c2s, s->ctr_c2s, s->ks_c2s,
                      &s->ks_off_c2s, s->rx_pkt, enc_len);
            put32(s->mac_in, s->in_seq);
            s_memcpy(s->mac_in + 4u, s->rx_pkt, enc_len);
            hmac_sha256(s, s->mac_key_c2s, 32u, s->mac_in,
                        enc_len + 4u, expect);
            s_memcpy(mac, s->inbuf + enc_len, 32u);
            if (s_memcmp(mac, expect, 32u) != 0) { return -1; }
            pad = s->rx_pkt[4];
            if (pad < 4u || pad > plen - 1u) return -1;
            paylen = plen - 1u - pad;
            {
                UINT32 left = s->inlen - total;
                if (left != 0u)
                    s_memmove(s->inbuf, s->inbuf + total, left);
                s->inlen = left;
            }
            s->in_seq++;
            if (handle_packet(s, s->rx_pkt + 5u, paylen) != 0) { return -1; }
            continue;
        }
    }
}

int ssh_server_init(ssh_server_t *s, const ssh_server_cfg_t *cfg,
                    const ssh_server_ops_t *ops) {
    UINT32 i;
    int any = 0;

    if (s == (ssh_server_t *)0 || cfg == (const ssh_server_cfg_t *)0 ||
        ops == (const ssh_server_ops_t *)0 ||
        ops->sha256 == (void *)0 || ops->rng == (void *)0) return -1;
    for (i = 0; i < 32u; i++) {
        if (cfg->host_seed[i] != 0u) any = 1;
    }
    if (!any) return -1;
    s_memset(s, 0, (UINT32)sizeof(*s));
    s->cfg = *cfg;
    s->ops = *ops;
    s->active = 1u;
    s->phase = SSH_PH_WAIT_BANNER;
    s->v_s_len = (UINT32)sizeof(SSH_SERVER_IDENT) - 1u;
    s_memcpy(s->v_s, SSH_SERVER_IDENT, s->v_s_len);
    if (!novus_rs_ed25519_public_key(s->host_pub, s->cfg.host_seed))
        return -1;
    if (out_append(s, (const UINT8 *)SSH_SERVER_IDENT,
                   (UINT32)sizeof(SSH_SERVER_IDENT) - 1u) != 0) return -1;
    if (out_append(s, (const UINT8 *)"\r\n", 2u) != 0) return -1;
    return 0;
}

int ssh_server_feed(ssh_server_t *s, const UINT8 *data, UINT32 len) {
    UINT32 off = 0;

    if (s == (ssh_server_t *)0 || !s->active) return -1;
    if (len != 0u && data == (const UINT8 *)0) return -1;
    while (off < len && !s->done) {
        UINT32 space = SSH_MAX_IN - s->inlen;
        UINT32 take = len - off;
        if (take > space) take = space;
        if (take != 0u) {
            s_memcpy(s->inbuf + s->inlen, data + off, take);
            s->inlen += take;
            off += take;
        }
        if (s->phase == SSH_PH_WAIT_BANNER) {
            UINT32 i;
            UINT32 line_end = 0;
            int found = 0;
            for (i = 0; i < s->inlen && i < 255u; i++) {
                if (s->inbuf[i] == (UINT8)'\n') {
                    line_end = i;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                if (s->inlen >= 255u) {
                    send_disconnect(s, 2u);
                    return -1;
                }
                continue;
            }
            if (line_end > 0u && s->inbuf[line_end - 1u] == (UINT8)'\r')
                line_end--;
            if (line_end < 8u ||
                (s_memcmp(s->inbuf, "SSH-2.0-", 8u) != 0 &&
                 s_memcmp(s->inbuf, "SSH-1.99-", 9u) != 0)) {
                send_disconnect(s, 2u);
                return -1;
            }
            s->v_c_len = line_end;
            s_memcpy(s->v_c, s->inbuf, line_end);
            {
                UINT32 used = 0;
                while (used < s->inlen && s->inbuf[used] != (UINT8)'\n')
                    used++;
                if (used < s->inlen) used++;
                {
                    UINT32 left = s->inlen - used;
                    if (left != 0u)
                        s_memmove(s->inbuf, s->inbuf + used, left);
                    s->inlen = left;
                }
            }
            s->phase = SSH_PH_WAIT_KEXINIT;
            if (server_send_kexinit(s) != 0) return -1;
        }
        if (s->phase != SSH_PH_WAIT_BANNER) {
            if (process_packets(s) != 0) {
                send_disconnect(s, 2u);
                return -1;
            }
        }
        if (take == 0u && off < len) {
            /* Output/input buffer full without progress: fail rather than spin. */
            return -1;
        }
    }
    if (!s->done && s->phase != SSH_PH_WAIT_BANNER) {
        if (process_packets(s) != 0) {
            send_disconnect(s, 2u);
            return -1;
        }
    }
    return 0;
}

UINT32 ssh_server_drain(ssh_server_t *s, UINT8 *out, UINT32 cap) {
    UINT32 n;
    if (s == (ssh_server_t *)0 || s->outlen == 0u || out == (UINT8 *)0)
        return 0;
    n = s->outlen;
    if (n > cap) n = cap;
    s_memcpy(out, s->outbuf, n);
    if (n < s->outlen) {
        s_memmove(s->outbuf, s->outbuf + n, s->outlen - n);
        s->outlen -= n;
    } else {
        s->outlen = 0u;
    }
    return n;
}

int ssh_server_finished(const ssh_server_t *s) {
    return (s != (ssh_server_t *)0 && s->done) ? 1 : 0;
}
