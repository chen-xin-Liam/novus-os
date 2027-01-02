/**
 * Novus OS - built-in SMB2/SMB 2.1 file server (port 445).
 *
 * Minimal polled TCP server implementing the SMB2 dialect 2.0.2/2.1 subset
 * needed for file sharing: NEGOTIATE, SESSION_SETUP (anonymous or NTLMSSP
 * Type1/Type3 challenge/accept), TREE_CONNECT, CREATE, READ, WRITE, CLOSE,
 * FLUSH, QUERY_DIRECTORY, QUERY_INFO, ECHO, TREE_DISCONNECT, LOGOFF.
 *
 * Transport is the 4-byte NetBIOS Session Service header (00 + 24-bit BE
 * length) followed by an SMB2 message.  Files are served from the kernel VFS
 * root as a single disk share; signing/encryption/SMB3 are not implemented.
 */

#include "kernel.h"
#include "sched.h"
#include "net.h"
#include "vfs.h"

#if CONFIG_NOVUS_NET

#define SMB_TCP_IDLE   0u
#define SMB_TCP_LISTEN 1u
#define SMB_TCP_SYN    2u
#define SMB_TCP_EST    3u
#define SMB_TCP_PEERFIN 4u

#define SMB_RX_CAP     8192u
#define SMB_TX_CAP     8192u
#define SMB_MAX_IO     4096u
#define SMB_HANDLES    16u
#define SMB_PATH_MAX_  256u

#define SMB2_NEGOTIATE        0u
#define SMB2_SESSION_SETUP    1u
#define SMB2_LOGOFF           2u
#define SMB2_TREE_CONNECT     3u
#define SMB2_TREE_DISCONNECT  4u
#define SMB2_CREATE           5u
#define SMB2_CLOSE            6u
#define SMB2_FLUSH            7u
#define SMB2_READ             8u
#define SMB2_WRITE            9u
#define SMB2_ECHO             13u
#define SMB2_QUERY_DIRECTORY  14u
#define SMB2_QUERY_INFO       16u

#define STATUS_SUCCESS                   0x00000000u
#define STATUS_PENDING                   0x00000103u
#define STATUS_NO_MORE_FILES             0x80000006u
#define STATUS_INVALID_PARAMETER         0xC000000Du
#define STATUS_NO_SUCH_FILE              0xC000000Fu
#define STATUS_END_OF_FILE               0xC0000011u
#define STATUS_MORE_PROCESSING_REQUIRED  0xC0000016u
#define STATUS_ACCESS_DENIED             0xC0000022u
#define STATUS_BUFFER_TOO_SMALL          0xC0000023u
#define STATUS_OBJECT_NAME_INVALID       0xC0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND     0xC0000034u
#define STATUS_OBJECT_NAME_COLLISION     0xC0000035u
#define STATUS_LOGON_FAILURE             0xC000006Du
#define STATUS_FILE_CLOSED               0xC0000128u
#define STATUS_INVALID_DEVICE_REQUEST    0xC0000010u
#define STATUS_UNEXPECTED_IO_ERROR       0xC00000E9u
#define STATUS_NOT_SUPPORTED             0xC00000BBu
#define STATUS_BAD_NETWORK_NAME          0xC00000CCu
#define STATUS_FILE_IS_A_DIRECTORY       0xC00000BAu
#define STATUS_NOT_A_DIRECTORY           0xC0000103u

typedef struct {
  UINT8  state;
  UINT16 lport;
  UINT32 rip;
  UINT16 rport;
  UINT32 iss;
  UINT32 snd_nxt;
  UINT32 rcv_nxt;
  UINT32 rxlen;
  UINT8  rx[SMB_RX_CAP];
} smb_tcp_t;

typedef struct {
  UINT8  used;
  UINT64 fid;
  UINT32 ino;
  UINT64 size;
  UINT8  is_dir;
  UINT32 dir_index;
  char   path[SMB_PATH_MAX_];
} smb_handle;

static smb_tcp_t g_conn;
static struct {
  UINT8  active;
  UINT16 port;
  UINT64 session_id;
  UINT32 tree_id;
  UINT32 conn_count;
  UINT32 requests;
  UINT32 reads;
  UINT32 writes;
  UINT32 neg_dialect;
  smb_handle handles[SMB_HANDLES];
  UINT64 next_fid;
  UINT8  resp_pending;
} g_smb;

static UINT8 g_seg[20u + 1024u];
static UINT8 g_txmsg[4u + SMB_TX_CAP];
static UINT8 g_outbuf[SMB_MAX_IO + 512u];
static UINT8 g_dirbuf[SMB_MAX_IO];
static UINT8 g_ntlm[256];
static UINT8 g_req_copy[SMB_RX_CAP];

/* ---- little-endian helpers --------------------------------------------- */

static void put16(UINT8 *p, UINT16 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); }
static void put32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8);
  p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24);
}
static void put64(UINT8 *p, UINT64 v) { put32(p, (UINT32)v); put32(p + 4, (UINT32)(v >> 32)); }
static UINT16 get16le(const UINT8 *p) { return (UINT16)(p[0] | ((UINT16)p[1] << 8)); }
static UINT32 get32le(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}
static UINT64 get64le(const UINT8 *p) {
  return (UINT64)get32le(p) | ((UINT64)get32le(p + 4) << 32);
}

static void put16w(UINT8 *p, UINT16 v) { p[0] = (UINT8)(v >> 8); p[1] = (UINT8)v; }
static void put32w(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 24); p[1] = (UINT8)(v >> 16);
  p[2] = (UINT8)(v >> 8); p[3] = (UINT8)v;
}

static UINT32 smb_slen(const char *s) {
  UINT32 n = 0;
  if (s == (const char *)0) return 0;
  while (s[n] != '\0' && n < 65535u) n++;
  return n;
}
static void smb_scopy(char *d, UINT32 cap, const char *s) {
  UINT32 i = 0;
  if (cap == 0u) return;
  if (s != (const char *)0) while (s[i] != '\0' && i + 1u < cap) { d[i] = s[i]; i++; }
  d[i] = '\0';
}
static int smb_scmp(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) { a++; b++; }
  return (unsigned char)*a - (unsigned char)*b;
}

/* ---- TCP server core --------------------------------------------------- */

static UINT32 sum_be(UINT32 sum, const UINT8 *p, UINT32 len) {
  UINT32 i;
  for (i = 0; i + 1u < len; i += 2u) sum += ((UINT32)p[i] << 8) | p[i + 1u];
  if ((len & 1u) != 0u) sum += (UINT32)p[len - 1u] << 8;
  return sum;
}
static UINT16 smb_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8 ph[12];
  const UINT8 *sb = (const UINT8 *)&src;
  const UINT8 *db = (const UINT8 *)&dst;
  UINT32 sum = 0, i;
  for (i = 0; i < 4u; i++) { ph[i] = sb[i]; ph[4u + i] = db[i]; }
  ph[8] = 0u; ph[9] = 6u; put16w(ph + 10, (UINT16)len);
  sum = sum_be(sum, ph, sizeof(ph));
  sum = sum_be(sum, seg, len);
  while ((sum >> 16) != 0u) sum = (sum & 0xFFFFu) + (sum >> 16);
  return (UINT16)(~sum & 0xFFFFu);
}

static int smb_emit(UINT32 seq, UINT8 flags, const UINT8 *data, UINT32 len) {
  UINT32 i, free_rx;
  UINT16 win;
  if (len > 1024u) return -1;
  free_rx = (g_conn.rxlen < SMB_RX_CAP) ? (SMB_RX_CAP - g_conn.rxlen) : 0u;
  win = (UINT16)((free_rx > 4096u) ? 4096u : free_rx);
  put16w(g_seg + 0, g_conn.lport);
  put16w(g_seg + 2, g_conn.rport);
  put32w(g_seg + 4, seq);
  put32w(g_seg + 8, g_conn.rcv_nxt);
  g_seg[12] = 0x50u; g_seg[13] = flags;
  put16w(g_seg + 14, win);
  put16w(g_seg + 16, 0u); put16w(g_seg + 18, 0u);
  for (i = 0; i < len; i++) g_seg[20u + i] = data[i];
  put16w(g_seg + 16, smb_csum(net_cfg()->ip, g_conn.rip, g_seg, 20u + len));
  return net_send_ip(g_conn.rip, 6u, g_seg, 20u + len);
}

static int smb_send_raw(const UINT8 *data, UINT32 len) {
  UINT32 off = 0;
  if (g_conn.state != SMB_TCP_EST) return -1;
  while (off < len) {
    UINT32 take = len - off;
    if (take > 1000u) take = 1000u;
    if (smb_emit(g_conn.snd_nxt, 0x18u, data + off, take) < 0) return -1;
    g_conn.snd_nxt += take;
    off += take;
  }
  return 0;
}

static void smb_tcp_drop(void) {
  g_conn.state = SMB_TCP_IDLE;
  g_conn.rxlen = 0;
  g_conn.rip = 0;
  g_conn.rport = 0;
}

static void smb_reset_session(void) {
  for (UINT32 i = 0; i < SMB_HANDLES; i++) g_smb.handles[i].used = 0u;
  g_smb.session_id = 0u;
  g_smb.tree_id = 0u;
  g_smb.resp_pending = 0u;
}

static void smb_tcp_listen(UINT16 port) {
  g_conn.state = SMB_TCP_LISTEN;
  g_conn.lport = port;
  g_conn.rxlen = 0;
  g_conn.rip = 0;
  g_conn.rport = 0;
  g_conn.snd_nxt = 0;
  g_conn.rcv_nxt = 0;
  smb_reset_session();
}

static void smb_tcp_consume(UINT32 n) {
  UINT32 i;
  if (n > g_conn.rxlen) n = g_conn.rxlen;
  for (i = 0; i + n < g_conn.rxlen; i++) g_conn.rx[i] = g_conn.rx[i + n];
  g_conn.rxlen -= n;
}

static void smb_tcp_input(const UINT8 *p, UINT32 len, UINT32 src) {
  UINT16 sport, dport;
  UINT32 seq, ack, hdr, plen;
  UINT8 flags;

  if (g_conn.state == SMB_TCP_IDLE || len < 20u) return;
  dport = (UINT16)(((UINT16)p[2] << 8) | p[3]);
  if (dport != g_conn.lport) return;
  sport = (UINT16)(((UINT16)p[0] << 8) | p[1]);
  if (g_conn.state != SMB_TCP_LISTEN &&
      (src != g_conn.rip || sport != g_conn.rport)) return;
  if (smb_csum(src, net_cfg()->ip, p, len) != 0u) return;
  seq = ((UINT32)p[4] << 24) | ((UINT32)p[5] << 16) | ((UINT32)p[6] << 8) | p[7];
  ack = ((UINT32)p[8] << 24) | ((UINT32)p[9] << 16) | ((UINT32)p[10] << 8) | p[11];
  flags = p[13];
  hdr = (UINT32)(p[12] >> 4) * 4u;
  if (hdr < 20u || len < hdr) return;
  plen = len - hdr;

  if (g_conn.state == SMB_TCP_LISTEN) {
    if ((flags & 0x02u) != 0u && (flags & 0x10u) == 0u) {
      UINT32 mix;
      smb_reset_session();
      g_conn.rip = src; g_conn.rport = sport; g_conn.rxlen = 0;
      mix = (UINT32)cpu_uptime_us() ^ ((UINT32)sched_ticks() << 7) ^
            (0x85EBCA6Bu * (g_smb.conn_count + 1u));
      g_conn.iss = mix | 1u;
      g_conn.snd_nxt = g_conn.iss + 1u;
      g_conn.rcv_nxt = seq + 1u;
      g_conn.state = SMB_TCP_SYN;
      (void)smb_emit(g_conn.iss, 0x12u, (const UINT8 *)0, 0u);
    }
    return;
  }
  if ((flags & 0x04u) != 0u) { smb_tcp_listen(g_smb.port); return; }
  if (g_conn.state == SMB_TCP_SYN) {
    if ((flags & 0x02u) != 0u) {
      (void)smb_emit(g_conn.iss, 0x12u, (const UINT8 *)0, 0u);
      return;
    }
    if ((flags & 0x10u) != 0u && ack == g_conn.snd_nxt) {
      g_conn.state = SMB_TCP_EST;
      g_smb.conn_count++;
      smb_reset_session();
    } else {
      return;
    }
  }
  if (g_conn.state != SMB_TCP_EST && g_conn.state != SMB_TCP_PEERFIN) return;

  if (plen != 0u) {
    if (seq == g_conn.rcv_nxt) {
      UINT32 free_rx = SMB_RX_CAP - g_conn.rxlen;
      UINT32 take = (plen < free_rx) ? plen : free_rx;
      for (UINT32 i = 0; i < take; i++) g_conn.rx[g_conn.rxlen + i] = p[hdr + i];
      g_conn.rxlen += take;
      g_conn.rcv_nxt += take;
    }
    (void)smb_emit(g_conn.snd_nxt, 0x10u, (const UINT8 *)0, 0u);
  }
  if ((flags & 0x01u) != 0u && seq + plen == g_conn.rcv_nxt) {
    g_conn.rcv_nxt += 1u;
    (void)smb_emit(g_conn.snd_nxt, 0x10u, (const UINT8 *)0, 0u);
    g_conn.state = SMB_TCP_PEERFIN;
  }
}

/* ---- response framing -------------------------------------------------- */

static UINT32 smb_hdr(UINT8 *out, const UINT8 *req, UINT32 status, UINT16 cmd,
                      UINT64 session, UINT32 tree, UINT16 credit) {
  for (UINT32 i = 0; i < 64u; i++) out[i] = 0u;
  out[0] = 0xFEu; out[1] = 'S'; out[2] = 'M'; out[3] = 'B';
  put16(out + 4, 64u);
  put16(out + 6, 1u);            /* CreditCharge */
  put32(out + 8, status);
  put16(out + 12, cmd);
  put16(out + 14, credit);
  put32(out + 16, 1u);           /* SMB2_FLAGS_SERVER_TO_REDIR */
  put64(out + 24, get64le(req + 24));
  put32(out + 36, tree);
  put64(out + 40, session);
  return 64u;
}

static void smb_send_frame(UINT32 msg_len) {
  if (msg_len == 0u || msg_len > SMB_TX_CAP) return;
  g_txmsg[0] = 0u;
  g_txmsg[1] = (UINT8)(msg_len >> 16);
  g_txmsg[2] = (UINT8)(msg_len >> 8);
  g_txmsg[3] = (UINT8)msg_len;
  (void)smb_send_raw(g_txmsg, 4u + msg_len);
}

static void smb_send_error(const UINT8 *req, UINT32 status, UINT64 session,
                           UINT32 tree) {
  UINT8 *r = g_txmsg + 4u;
  UINT16 cmd = get16le(req + 12);
  smb_hdr(r, req, status, cmd, session, tree, 1u);
  put16(r + 64, 9u);
  r[66] = 0u; r[67] = 0u;
  put32(r + 68, 0u);
  smb_send_frame(64u + 8u);
}

/* ---- SPNEGO / NTLMSSP helpers ------------------------------------------ */

static UINT32 smb_find_ntlm(const UINT8 *sec, UINT32 len) {
  static const UINT8 sig[8] = {'N','T','L','M','S','S','P',0};
  if (len < 12u) return 0xFFFFFFFFu;
  for (UINT32 i = 0; i + 8u <= len; i++) {
    UINT32 j;
    for (j = 0; j < 8u; j++) if (sec[i + j] != sig[j]) break;
    if (j == 8u) return i;
  }
  return 0xFFFFFFFFu;
}

/* SPNEGO NegTokenResp wrapping an optional NTLM token and negState. */
static UINT32 smb_der_wrlen(UINT8 *p, UINT32 n) {
  if (n < 128u) { p[0] = (UINT8)n; return 1u; }
  if (n < 256u) { p[0] = 0x81u; p[1] = (UINT8)n; return 2u; }
  p[0] = 0x82u; p[1] = (UINT8)(n >> 8); p[2] = (UINT8)n; return 3u;
}

static UINT32 smb_spnego_wrap(UINT8 *out, UINT32 cap, UINT8 neg_state,
                              const UINT8 *tok, UINT32 toklen) {
  UINT8 inner[512];
  UINT8 seq[520];
  UINT32 il = 0, sl = 0, n = 0;
  if (toklen > 380u || cap < toklen + 40u) return 0u;
  inner[il++] = 0xA0u; inner[il++] = 3u; inner[il++] = 0x0Au;
  inner[il++] = 1u; inner[il++] = neg_state;
  if (toklen != 0u && tok != (const UINT8 *)0) {
    UINT8 oct[400];
    UINT32 ol = 0;
    oct[ol++] = 0x04u;
    ol += smb_der_wrlen(oct + ol, toklen);
    for (UINT32 i = 0; i < toklen; i++) oct[ol++] = tok[i];
    inner[il++] = 0xA2u;
    il += smb_der_wrlen(inner + il, ol);
    for (UINT32 i = 0; i < ol; i++) inner[il++] = oct[i];
  }
  seq[sl++] = 0x30u;
  sl += smb_der_wrlen(seq + sl, il);
  for (UINT32 i = 0; i < il; i++) seq[sl++] = inner[i];
  out[n++] = 0xA1u;
  n += smb_der_wrlen(out + n, sl);
  for (UINT32 i = 0; i < sl; i++) out[n++] = seq[i];
  return n;
}

static UINT32 smb_ntlm_type2(UINT8 *out) {
  static const UINT8 sig[8] = {'N','T','L','M','S','S','P',0};
  static const UINT8 chal[8] = {0x4Eu,0x4Fu,0x56u,0x55u,0x53u,0x31u,0x32u,0x33u};
  static const UINT8 dom[10] = {'N',0,'O',0,'V',0,'U',0,'S',0};
  for (UINT32 i = 0; i < 8u; i++) out[i] = sig[i];
  put32(out + 8, 2u);
  put16(out + 12, 0u); put16(out + 14, 0u); put32(out + 16, 0x38u);
  put32(out + 20, 0xE28A8235u);
  for (UINT32 i = 0; i < 8u; i++) out[24u + i] = chal[i];
  for (UINT32 i = 0; i < 8u; i++) out[32u + i] = 0u;
  put16(out + 40, 32u); put16(out + 42, 32u); put32(out + 44, 56u);
  out[48] = 6u; out[49] = 1u; out[50] = 0xB1u; out[51] = 0x1Du;
  out[52] = 0u; out[53] = 0u; out[54] = 0u; out[55] = 0x0Fu;
  /* TargetInfo AV pairs: NbDomainName(2) "NOVUS", NbComputerName(1) "NOVUS", EOL */
  put16(out + 56, 2u); put16(out + 58, 10u);
  for (UINT32 i = 0; i < 10u; i++) out[60u + i] = dom[i];
  put16(out + 70, 1u); put16(out + 72, 10u);
  for (UINT32 i = 0; i < 10u; i++) out[74u + i] = dom[i];
  put16(out + 84, 0u); put16(out + 86, 0u);
  return 88u;
}

/* ---- VFS path and handle helpers --------------------------------------- */

static void smb_put_utf8(char *out, UINT32 cap, UINT32 *used, UINT32 cp) {
  if (cp < 0x80u) {
    if (*used + 1u < cap) out[(*used)++] = (char)cp;
  } else if (cp < 0x800u) {
    if (*used + 2u < cap) {
      out[(*used)++] = (char)(0xC0u | (cp >> 6));
      out[(*used)++] = (char)(0x80u | (cp & 0x3Fu));
    }
  } else {
    if (*used + 3u < cap) {
      out[(*used)++] = (char)(0xE0u | (cp >> 12));
      out[(*used)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[(*used)++] = (char)(0x80u | (cp & 0x3Fu));
    }
  }
}

/* Decode an SMB UTF-16LE path into a normalized absolute VFS path. */
static int smb_path_from_utf16(const UINT8 *u, UINT32 bytes, char *out) {
  char dec[SMB_PATH_MAX_];
  UINT32 dl = 0, n = 0, i = 0;
  if ((bytes & 1u) != 0u) return -1;
  for (i = 0; i + 1u < bytes && dl + 4u < (UINT32)sizeof(dec); i += 2u) {
    UINT32 cp = (UINT32)u[i] | ((UINT32)u[i + 1u] << 8);
    char c;
    if (cp == '\\') cp = '/';
    if (cp == ':') return -1;
    if (cp < 0x80u && cp >= 0x20u) {
      c = (char)cp;
      dec[dl++] = c;
    } else {
      smb_put_utf8(dec, sizeof(dec), &dl, cp);
    }
  }
  if (dl >= (UINT32)sizeof(dec)) dl = (UINT32)sizeof(dec) - 1u;
  dec[dl] = '\0';
  out[n++] = '/';
  i = 0;
  while (i < dl) {
    UINT32 start, clen;
    while (i < dl && dec[i] == '/') i++;
    start = i;
    while (i < dl && dec[i] != '/') i++;
    clen = i - start;
    if (clen == 0u) continue;
    if (clen == 1u && dec[start] == '.') continue;
    if (clen == 2u && dec[start] == '.' && dec[start + 1u] == '.') {
      return -1; /* reject traversal components entirely */
    }
    if (n > 1u) {
      if (n + 1u + clen >= SMB_PATH_MAX_) return -1;
      out[n++] = '/';
    } else {
      if (n + clen >= SMB_PATH_MAX_) return -1;
    }
    for (UINT32 k = 0; k < clen; k++) out[n++] = dec[start + k];
  }
  out[n] = '\0';
  return 0;
}

static smb_handle *smb_find_handle(const UINT8 *fid) {
  UINT64 p = get64le(fid);
  UINT64 v = get64le(fid + 8);
  for (UINT32 i = 0; i < SMB_HANDLES; i++) {
    if (g_smb.handles[i].used != 0u && g_smb.handles[i].fid == p &&
        (v == 0u || g_smb.handles[i].fid == v)) return &g_smb.handles[i];
  }
  return (smb_handle *)0;
}

static smb_handle *smb_alloc_handle(void) {
  for (UINT32 i = 0; i < SMB_HANDLES; i++) {
    if (g_smb.handles[i].used == 0u) {
      for (UINT32 j = 0; j < sizeof(smb_handle); j++) ((UINT8 *)&g_smb.handles[i])[j] = 0u;
      g_smb.handles[i].used = 1u;
      return &g_smb.handles[i];
    }
  }
  return (smb_handle *)0;
}

/* ---- SMB2 command handlers --------------------------------------------- */

static void smb_handle_negotiate(const UINT8 *req, UINT32 len) {
  UINT16 cnt = (len >= 64u + 36u) ? get16le(req + 64u + 2u) : 0u;
  UINT16 chosen = 0u;
  const UINT8 *dialects;
  static const UINT8 srv_guid[16] = {'N','O','V','U','S','-','S','M',
                                     'B','-','S','R','V','-','0','1'};

  if (len < 64u + 36u || get16le(req + 64u) != 36u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, 0u, 0u);
    return;
  }
  if (cnt > 64u) cnt = 64u;
  dialects = req + 64u + 36u;
  for (UINT32 i = 0; i < cnt; i++) {
    UINT16 d;
    if (64u + 36u + (i + 1u) * 2u > len) break;
    d = get16le(dialects + i * 2u);
    if ((d == 0x0210u || d == 0x0202u) && d > chosen) chosen = d;
  }
  if (chosen == 0u) {
    smb_send_error(req, STATUS_NOT_SUPPORTED, 0u, 0u);
    return;
  }
  g_smb.neg_dialect = chosen;
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_NEGOTIATE, 0u, 0u, 1u);
    for (UINT32 i = 0; i < 64u; i++) b[i] = 0u;
    put16(b + 0, 65u);
    put16(b + 2, 0u);         /* security mode: signing/encryption disabled */
    put16(b + 4, chosen);
    put16(b + 6, 0u);
    for (UINT32 i = 0; i < 16u; i++) b[8u + i] = srv_guid[i];
    put32(b + 24, 0u);        /* capabilities */
    put32(b + 28, SMB_MAX_IO);
    put32(b + 32, SMB_MAX_IO);
    put32(b + 36, SMB_MAX_IO);
    put64(b + 40, 0u);        /* system time */
    put64(b + 48, 0u);        /* server start time */
    put16(b + 56, 0u); put16(b + 58, 0u);
    put32(b + 60, 0u);
    smb_send_frame(128u);
  }
}

static void smb_handle_session_setup(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  UINT16 sec_off, sec_len;
  const UINT8 *sec = (const UINT8 *)0;
  UINT32 status = STATUS_SUCCESS;
  UINT16 sess_flags = 0u;
  UINT32 resp_sec_len = 0u;

  if (len < 64u + 24u || get16le(body) != 25u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, 0u, 0u);
    return;
  }
  sec_off = get16le(body + 12);
  sec_len = get16le(body + 14);
  if (sec_len != 0u) {
    if (sec_off < 64u + 24u || (UINT32)sec_off + sec_len > len) {
      smb_send_error(req, STATUS_INVALID_PARAMETER, 0u, 0u);
      return;
    }
    sec = req + sec_off;
  }
  if (sec_len == 0u) {
    sess_flags = 0x0002u; /* anonymous / null session */
    if (g_smb.session_id == 0u) g_smb.session_id = 0x4E4F565553000001ull;
  } else {
    UINT32 pos = smb_find_ntlm(sec, sec_len);
    if (pos == 0xFFFFFFFFu) {
      g_smb.session_id = 0u;
      smb_send_error(req, STATUS_LOGON_FAILURE, 0u, 0u);
      return;
    }
    {
      UINT32 nt_type = get32le(sec + pos + 8u);
      if (nt_type == 1u) {
        UINT32 t2len = smb_ntlm_type2(g_ntlm);
        status = STATUS_MORE_PROCESSING_REQUIRED;
        if (g_smb.session_id == 0u) g_smb.session_id = 0x4E4F565553000001ull;
        if (pos == 0u) {
          for (UINT32 i = 0; i < t2len; i++) g_outbuf[i] = g_ntlm[i];
          resp_sec_len = t2len;
        } else {
          resp_sec_len = smb_spnego_wrap(g_outbuf, sizeof(g_outbuf), 1u, g_ntlm, t2len);
        }
      } else if (nt_type == 3u) {
        status = STATUS_SUCCESS;
        sess_flags = 0x0001u; /* guest session: credentials accepted as guest */
        if (g_smb.session_id == 0u) g_smb.session_id = 0x4E4F565553000001ull;
        if (pos != 0u) resp_sec_len = smb_spnego_wrap(g_outbuf, sizeof(g_outbuf), 0u, (const UINT8 *)0, 0u);
      } else {
        g_smb.session_id = 0u;
        smb_send_error(req, STATUS_LOGON_FAILURE, 0u, 0u);
        return;
      }
    }
  }
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    UINT32 total = 64u + 8u + resp_sec_len;
    if (total > 4u + SMB_TX_CAP) {
      smb_send_error(req, STATUS_BUFFER_TOO_SMALL, 0u, 0u);
      return;
    }
    smb_hdr(r, req, status, SMB2_SESSION_SETUP, g_smb.session_id, 0u, 1u);
    put16(b + 0, 9u);
    put16(b + 2, sess_flags);
    put16(b + 4, resp_sec_len != 0u ? (UINT16)(64u + 8u) : 0u);
    put16(b + 6, (UINT16)resp_sec_len);
    for (UINT32 i = 0; i < resp_sec_len; i++) b[8u + i] = g_outbuf[i];
    smb_send_frame(total);
  }
}

static void smb_handle_tree_connect(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  UINT16 poff, plen;
  char path[SMB_PATH_MAX_];
  if (len < 64u + 8u || get16le(body) != 9u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, 0u);
    return;
  }
  poff = get16le(body + 4);
  plen = get16le(body + 6);
  if (plen == 0u || poff < 64u || (UINT32)poff + plen > len || (plen & 1u) != 0u) {
    smb_send_error(req, STATUS_BAD_NETWORK_NAME, g_smb.session_id, 0u);
    return;
  }
  if (smb_path_from_utf16(req + poff, plen, path) != 0) {
    smb_send_error(req, STATUS_BAD_NETWORK_NAME, g_smb.session_id, 0u);
    return;
  }
  g_smb.tree_id = 1u;
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_TREE_CONNECT, g_smb.session_id,
            g_smb.tree_id, 1u);
    put16(b + 0, 16u);
    b[2] = 1u; /* SMB2_SHARE_TYPE_DISK */
    b[3] = 0u;
    put32(b + 4, 0u);          /* share flags */
    put32(b + 8, 0u);          /* capabilities */
    put32(b + 12, 0x001F01FFu); /* maximal access */
    smb_send_frame(64u + 16u);
  }
}

static void smb_handle_tree_disconnect(const UINT8 *req, UINT32 len) {
  if (len < 64u + 4u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, get32le(req + 36));
    return;
  }
  for (UINT32 i = 0; i < SMB_HANDLES; i++) g_smb.handles[i].used = 0u;
  g_smb.tree_id = 0u;
  {
    UINT8 *r = g_txmsg + 4u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_TREE_DISCONNECT, g_smb.session_id,
            get32le(req + 36), 1u);
    put16(r + 64, 4u); put16(r + 66, 0u);
    smb_send_frame(64u + 4u);
  }
}

static void smb_handle_create(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  UINT32 disp, opts, attrs;
  UINT16 noff, nlen;
  char full[SMB_PATH_MAX_];
  vfs_fs_t *fs = vfs_root();
  UINT32 ino = 0u;
  UINT64 size = 0u;
  UINT16 mode = 0u;
  UINT8 is_dir = 0u, action = 0u;
  smb_handle *h;

  if (len < 64u + 56u || get16le(body) != 57u || fs == (vfs_fs_t *)0) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  disp = get32le(body + 36);
  opts = get32le(body + 40);
  attrs = get32le(body + 28);
  (void)attrs;
  noff = get16le(body + 44);
  nlen = get16le(body + 46);
  if (nlen != 0u && (noff < 64u || (UINT32)noff + nlen > len || (nlen & 1u) != 0u)) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (smb_path_from_utf16(nlen ? req + noff : (const UINT8 *)0, nlen, full) != 0) {
    smb_send_error(req, STATUS_OBJECT_NAME_INVALID, g_smb.session_id, g_smb.tree_id);
    return;
  }
  ino = vfs_lookup_path(fs, full);
  if (ino != 0u) {
    if (fs->stat == (void *)0 || fs->stat(fs, ino, &size, &mode) != 0) {
      smb_send_error(req, STATUS_OBJECT_NAME_NOT_FOUND, g_smb.session_id, g_smb.tree_id);
      return;
    }
    is_dir = (mode & VFS_MODE_DIR) != 0u ? 1u : 0u;
    if ((opts & 0x0001u) != 0u && is_dir == 0u) {
      smb_send_error(req, STATUS_NOT_A_DIRECTORY, g_smb.session_id, g_smb.tree_id);
      return;
    }
    if ((opts & 0x0040u) != 0u && is_dir != 0u) {
      smb_send_error(req, STATUS_FILE_IS_A_DIRECTORY, g_smb.session_id, g_smb.tree_id);
      return;
    }
    if (disp == 2u /* FILE_CREATE */) {
      smb_send_error(req, STATUS_OBJECT_NAME_COLLISION, g_smb.session_id, g_smb.tree_id);
      return;
    }
    if ((disp == 0u || disp == 4u || disp == 5u) && is_dir == 0u) {
      if (fs->trunc != (void *)0) (void)fs->trunc(fs, ino);
      else (void)vfs_truncate(fs, ino);
      size = 0u;
      action = 3u; /* FILE_OVERWRITTEN */
    } else {
      action = 1u; /* FILE_OPENED */
    }
  } else {
    char tmp[SMB_PATH_MAX_];
    UINT32 parent = 0u;
    char *leaf = (char *)0;
    if (disp == 1u || disp == 4u) {
      smb_send_error(req, STATUS_OBJECT_NAME_NOT_FOUND, g_smb.session_id, g_smb.tree_id);
      return;
    }
    if (smb_scmp(full, "/") == 0 || smb_slen(full) >= sizeof(tmp)) {
      smb_send_error(req, STATUS_OBJECT_NAME_COLLISION, g_smb.session_id, g_smb.tree_id);
      return;
    }
    smb_scopy(tmp, sizeof(tmp), full);
    if (vfs_parent_path(fs, tmp, &parent, &leaf) != 0 || parent == 0u || leaf == (char *)0) {
      smb_send_error(req, STATUS_OBJECT_NAME_NOT_FOUND, g_smb.session_id, g_smb.tree_id);
      return;
    }
    if ((opts & 0x0001u) != 0u) {
      if (fs->mkdir == (void *)0) {
        smb_send_error(req, STATUS_ACCESS_DENIED, g_smb.session_id, g_smb.tree_id);
        return;
      }
      ino = fs->mkdir(fs, parent, leaf);
      is_dir = 1u;
    } else {
      if (fs->creat == (void *)0) {
        smb_send_error(req, STATUS_ACCESS_DENIED, g_smb.session_id, g_smb.tree_id);
        return;
      }
      ino = fs->creat(fs, parent, leaf);
      is_dir = 0u;
    }
    if (ino == 0u) {
      smb_send_error(req, STATUS_ACCESS_DENIED, g_smb.session_id, g_smb.tree_id);
      return;
    }
    size = 0u;
    action = 2u; /* FILE_CREATED */
  }
  h = smb_alloc_handle();
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_ACCESS_DENIED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  g_smb.next_fid++;
  if (g_smb.next_fid == 0u) g_smb.next_fid = 1u;
  h->fid = g_smb.next_fid;
  h->ino = ino;
  h->size = size;
  h->is_dir = is_dir;
  smb_scopy(h->path, sizeof(h->path), full);
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    UINT64 alloc = (size + 4095u) & ~((UINT64)4095u);
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_CREATE, g_smb.session_id, g_smb.tree_id, 1u);
    for (UINT32 i = 0; i < 88u; i++) b[i] = 0u;
    put16(b + 0, 89u);
    b[2] = 0u; b[3] = 0u;
    put32(b + 4, action);
    put64(b + 40, alloc);
    put64(b + 48, size);
    put32(b + 56, is_dir != 0u ? 0x10u : 0x80u);
    put64(b + 64, h->fid);
    put64(b + 72, h->fid);
    put32(b + 80, 0u);
    put32(b + 84, 0u);
    smb_send_frame(64u + 88u);
  }
}

static void smb_handle_close(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  UINT64 size = 0u;
  UINT8 is_dir = 0u;
  if (len < 64u + 24u || get16le(body) != 24u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 8);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  size = h->size;
  is_dir = h->is_dir;
  h->used = 0u;
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_CLOSE, g_smb.session_id, g_smb.tree_id, 1u);
    for (UINT32 i = 0; i < 60u; i++) b[i] = 0u;
    put16(b + 0, 60u);
    put64(b + 40, (size + 4095u) & ~((UINT64)4095u));
    put64(b + 48, size);
    put32(b + 56, is_dir != 0u ? 0x10u : 0x80u);
    smb_send_frame(64u + 60u);
  }
}

static void smb_handle_flush(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  vfs_fs_t *fs = vfs_root();
  if (len < 64u + 24u || get16le(body) != 24u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 8);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (fs != (vfs_fs_t *)0 && fs->sync != (void *)0) (void)fs->sync(fs);
  {
    UINT8 *r = g_txmsg + 4u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_FLUSH, g_smb.session_id, g_smb.tree_id, 1u);
    put16(r + 64, 4u); put16(r + 66, 0u);
    smb_send_frame(68u);
  }
}

static void smb_handle_read(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  vfs_fs_t *fs = vfs_root();
  UINT32 want, got = 0u, status = STATUS_SUCCESS;
  UINT64 off;
  if (len < 64u + 48u || get16le(body) != 49u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 16);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (h->is_dir != 0u) {
    smb_send_error(req, STATUS_INVALID_DEVICE_REQUEST, g_smb.session_id, g_smb.tree_id);
    return;
  }
  want = get32le(body + 4);
  off = get64le(body + 8);
  if (want > SMB_MAX_IO) want = SMB_MAX_IO;
  if (fs == (vfs_fs_t *)0 || fs->read == (void *)0) {
    smb_send_error(req, STATUS_UNEXPECTED_IO_ERROR, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (off >= h->size || want == 0u) {
    smb_send_error(req, STATUS_END_OF_FILE, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (off + want > h->size) want = (UINT32)(h->size - off);
  {
    INT64 n = fs->read(fs, h->ino, off, g_outbuf, want);
    if (n < 0) {
      smb_send_error(req, STATUS_UNEXPECTED_IO_ERROR, g_smb.session_id, g_smb.tree_id);
      return;
    }
    got = (UINT32)n;
  }
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, status, SMB2_READ, g_smb.session_id, g_smb.tree_id, 1u);
    put16(b + 0, 17u);
    b[2] = 80u; /* DataOffset from SMB2 header start */
    b[3] = 0u;
    put32(b + 4, got);
    put32(b + 8, 0u);
    put32(b + 12, 0u);
    for (UINT32 i = 0; i < got; i++) b[16u + i] = g_outbuf[i];
    g_smb.reads++;
    smb_send_frame(64u + 16u + got);
  }
}

static void smb_handle_write(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  vfs_fs_t *fs = vfs_root();
  UINT16 doff;
  UINT32 wlen;
  UINT64 off;
  INT64 n;
  if (len < 64u + 48u || get16le(body) != 49u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 16);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (h->is_dir != 0u) {
    smb_send_error(req, STATUS_INVALID_DEVICE_REQUEST, g_smb.session_id, g_smb.tree_id);
    return;
  }
  doff = get16le(body + 2);
  wlen = get32le(body + 4);
  off = get64le(body + 8);
  if (wlen > SMB_MAX_IO || doff < 64u + 48u || (UINT32)doff + wlen > len) {
    smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (fs == (vfs_fs_t *)0 || fs->write == (void *)0) {
    smb_send_error(req, STATUS_UNEXPECTED_IO_ERROR, g_smb.session_id, g_smb.tree_id);
    return;
  }
  n = fs->write(fs, h->ino, off, req + doff, wlen);
  if (n < 0 || (UINT32)n != wlen) {
    smb_send_error(req, STATUS_UNEXPECTED_IO_ERROR, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (off + wlen > h->size) h->size = off + wlen;
  g_smb.writes++;
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_WRITE, g_smb.session_id, g_smb.tree_id, 1u);
    put16(b + 0, 17u);
    put16(b + 2, 0u);
    put32(b + 4, wlen);
    put32(b + 8, 0u);
    put16(b + 12, 0u);
    put16(b + 14, 0u);
    smb_send_frame(64u + 16u);
  }
}

static void smb_handle_query_info(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  UINT8 info_type, cls;
  UINT32 out_len = 0u, cap;
  if (len < 64u + 40u || get16le(body) != 41u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 24);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  info_type = body[2];
  cls = body[3];
  cap = get32le(body + 4);
  if (cap > sizeof(g_outbuf)) cap = sizeof(g_outbuf);
  if (info_type != 1u) {
    smb_send_error(req, STATUS_NOT_SUPPORTED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  for (UINT32 i = 0; i < cap; i++) g_outbuf[i] = 0u;
  if (cls == 4u) { /* FileBasicInformation */
    if (cap < 40u) { smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id); return; }
    put32(g_outbuf + 32, h->is_dir != 0u ? 0x10u : 0x80u);
    out_len = 40u;
  } else if (cls == 5u) { /* FileStandardInformation */
    UINT64 alloc = (h->size + 4095u) & ~((UINT64)4095u);
    if (cap < 24u) { smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id); return; }
    put64(g_outbuf + 0, alloc);
    put64(g_outbuf + 8, h->size);
    put32(g_outbuf + 16, 1u);
    g_outbuf[20] = 0u; g_outbuf[21] = h->is_dir;
    out_len = 24u;
  } else if (cls == 6u) { /* FileInternalInformation */
    if (cap < 8u) { smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id); return; }
    put64(g_outbuf + 0, h->ino);
    out_len = 8u;
  } else if (cls == 7u) { /* FileEaInformation */
    if (cap < 4u) { smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id); return; }
    out_len = 4u;
  } else if (cls == 34u) { /* FileNetworkOpenInformation */
    if (cap < 56u) { smb_send_error(req, STATUS_BUFFER_TOO_SMALL, g_smb.session_id, g_smb.tree_id); return; }
    put64(g_outbuf + 32, (h->size + 4095u) & ~((UINT64)4095u));
    put64(g_outbuf + 40, h->size);
    put32(g_outbuf + 48, h->is_dir != 0u ? 0x10u : 0x80u);
    out_len = 56u;
  } else {
    smb_send_error(req, STATUS_NOT_SUPPORTED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_QUERY_INFO, g_smb.session_id, g_smb.tree_id, 1u);
    put16(b + 0, 9u);
    put16(b + 2, 72u);
    put32(b + 4, out_len);
    for (UINT32 i = 0; i < out_len; i++) b[8u + i] = g_outbuf[i];
    smb_send_frame(64u + 8u + out_len);
  }
}

/* ---- QUERY_DIRECTORY --------------------------------------------------- */

typedef struct {
  vfs_fs_t *fs;
  UINT8 cls;
  UINT32 max;
  UINT32 len;
  UINT32 prev;
  UINT8 have_prev;
  UINT32 count;
  UINT32 skip;
  UINT32 seen;
  char pattern[128];
} smb_dir_ctx;

static void smb_dirbuf_append_name(UINT8 *dst, UINT32 *off, const char *name) {
  for (UINT32 i = 0; name[i] != '\0' && *off + 2u <= SMB_MAX_IO; i++) {
    dst[(*off)++] = (UINT8)name[i];
    dst[(*off)++] = 0u;
  }
}

static char smb_ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int smb_pattern_match(const char *pat, const char *name) {
  if (pat[0] == '\0' || smb_scmp(pat, "*") == 0 || smb_scmp(pat, "*.*") == 0) return 1;
  /* Case-insensitive ASCII glob supporting '*' and '?'. */
  while (*pat != '\0') {
    if (*pat == '*') {
      while (*pat == '*') pat++;
      if (*pat == '\0') return 1;
      while (*name != '\0') { if (smb_pattern_match(pat, name)) return 1; name++; }
      return 0;
    }
    if (*name == '\0') return 0;
    if (*pat != '?' && smb_ascii_lower(*pat) != smb_ascii_lower(*name)) return 0;
    pat++; name++;
  }
  return *name == '\0';
}

static void smb_dir_cb(void *arg, UINT32 ino, const char *name) {
  smb_dir_ctx *ctx = (smb_dir_ctx *)arg;
  UINT64 size = 0u;
  UINT16 mode = 0u;
  UINT32 start, hdr, nlen, need;
  if (vfs_name_is_dot(name) != 0) return;
  if (!smb_pattern_match(ctx->pattern, name)) return;
  if (ctx->seen < ctx->skip) { ctx->seen++; return; }
  if (ctx->fs->stat != (void *)0) (void)ctx->fs->stat(ctx->fs, ino, &size, &mode);
  nlen = smb_slen(name) * 2u;
  if (ctx->cls == 0x0Cu) hdr = 12u;
  else if (ctx->cls == 1u) hdr = 64u;
  else if (ctx->cls == 2u) hdr = 68u;
  else if (ctx->cls == 3u) hdr = 94u;
  else if (ctx->cls == 0x25u) hdr = 104u;
  else return;
  need = hdr + nlen;
  start = ctx->len;
  if (ctx->have_prev != 0u) {
    while ((start & 7u) != 0u) start++;
    if (start + need > ctx->max) return;
    put32(g_dirbuf + ctx->prev, start - ctx->prev);
    for (UINT32 i = ctx->len; i < start; i++) g_dirbuf[i] = 0u;
  } else if (need > ctx->max) {
    return;
  }
  for (UINT32 i = 0; i < need; i++) g_dirbuf[start + i] = 0u;
  if (ctx->cls == 0x0Cu) {
    put32(g_dirbuf + start + 4, ctx->count);
    put32(g_dirbuf + start + 8, nlen);
    ctx->len = start + 12u;
    smb_dirbuf_append_name(g_dirbuf, &ctx->len, name);
  } else {
    UINT8 *e = g_dirbuf + start;
    put32(e + 4, ctx->count);
    put64(e + 40, (mode & VFS_MODE_DIR) != 0u ? 0u : size);
    put64(e + 48, ((mode & VFS_MODE_DIR) != 0u ? 0u : size + 4095u) & ~((UINT64)4095u));
    put32(e + 56, (mode & VFS_MODE_DIR) != 0u ? 0x10u : 0x80u);
    put32(e + 60, nlen);
    if (ctx->cls == 1u) {
      ctx->len = start + 64u;
    } else if (ctx->cls == 2u) {
      ctx->len = start + 68u;
    } else if (ctx->cls == 3u) {
      ctx->len = start + 94u;
    } else { /* 0x25 FileIdBothDirectoryInformation */
      put64(e + 96, ino);
      ctx->len = start + 104u;
    }
    smb_dirbuf_append_name(g_dirbuf, &ctx->len, name);
  }
  ctx->len = start + hdr + nlen;
  ctx->prev = start;
  ctx->have_prev = 1u;
  ctx->count++;
  ctx->seen++;
}

static void smb_handle_query_directory(const UINT8 *req, UINT32 len) {
  const UINT8 *body = req + 64u;
  smb_handle *h;
  vfs_fs_t *fs = vfs_root();
  smb_dir_ctx ctx;
  UINT16 noff, nlen;
  UINT32 out_max;
  if (len < 64u + 32u || get16le(body) != 33u || fs == (vfs_fs_t *)0) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  h = smb_find_handle(body + 8);
  if (h == (smb_handle *)0) {
    smb_send_error(req, STATUS_FILE_CLOSED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (h->is_dir == 0u) {
    smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
    return;
  }
  noff = get16le(body + 24);
  nlen = get16le(body + 26);
  out_max = get32le(body + 28);
  for (UINT32 i = 0; i < sizeof(ctx); i++) ((UINT8 *)&ctx)[i] = 0u;
  ctx.fs = fs;
  ctx.cls = body[2];
  ctx.max = out_max;
  if (ctx.max > sizeof(g_dirbuf)) ctx.max = sizeof(g_dirbuf);
  ctx.skip = (body[3] & 1u) != 0u ? 0u : h->dir_index;
  if (nlen != 0u) {
    if (noff < 64u + 32u || (UINT32)noff + nlen > len || (nlen & 1u) != 0u) {
      smb_send_error(req, STATUS_INVALID_PARAMETER, g_smb.session_id, g_smb.tree_id);
      return;
    }
    for (UINT32 i = 0; i + 1u < nlen && i / 2u < sizeof(ctx.pattern) - 1u; i += 2u) {
      UINT16 cp = get16le(req + noff + i);
      ctx.pattern[i / 2u] = (cp < 128u) ? (char)cp : '?';
    }
  }
  if (ctx.cls != 0x0Cu && ctx.cls != 1u && ctx.cls != 2u && ctx.cls != 3u && ctx.cls != 0x25u) {
    smb_send_error(req, STATUS_NOT_SUPPORTED, g_smb.session_id, g_smb.tree_id);
    return;
  }
  if (fs->readdir != (void *)0) fs->readdir(fs, h->ino, smb_dir_cb, &ctx);
  h->dir_index = ctx.seen;
  if (ctx.len == 0u) {
    smb_send_error(req, STATUS_NO_MORE_FILES, g_smb.session_id, g_smb.tree_id);
    return;
  }
  {
    UINT8 *r = g_txmsg + 4u;
    UINT8 *b = r + 64u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_QUERY_DIRECTORY, g_smb.session_id,
            g_smb.tree_id, 1u);
    put16(b + 0, 9u);
    put16(b + 2, 72u);
    put32(b + 4, ctx.len);
    for (UINT32 i = 0; i < ctx.len; i++) b[8u + i] = g_dirbuf[i];
    smb_send_frame(72u + ctx.len);
  }
}

static void smb_handle_echo(const UINT8 *req, UINT32 len) {
  (void)len;
  {
    UINT8 *r = g_txmsg + 4u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_ECHO, get64le(req + 40),
            get32le(req + 36), 1u);
    put16(r + 64, 4u); put16(r + 66, 0u);
    smb_send_frame(68u);
  }
}

static void smb_handle_logoff(const UINT8 *req, UINT32 len) {
  (void)len;
  {
    UINT8 *r = g_txmsg + 4u;
    smb_hdr(r, req, STATUS_SUCCESS, SMB2_LOGOFF, g_smb.session_id, 0u, 1u);
    put16(r + 64, 4u); put16(r + 66, 0u);
    smb_send_frame(68u);
  }
  smb_reset_session();
}

static void smb_dispatch(const UINT8 *req, UINT32 len) {
  UINT16 cmd;
  UINT64 sess;
  UINT32 tree;
  if (len < 64u || req[0] != 0xFEu || req[1] != 'S' || req[2] != 'M' ||
      req[3] != 'B' || get16le(req + 4) != 64u) {
    return;
  }
  cmd = get16le(req + 12);
  sess = get64le(req + 40);
  tree = get32le(req + 36);
  g_smb.requests++;

  if (cmd == SMB2_NEGOTIATE) { smb_handle_negotiate(req, len); return; }
  if (cmd == SMB2_SESSION_SETUP) { smb_handle_session_setup(req, len); return; }
  if (cmd == SMB2_ECHO) { smb_handle_echo(req, len); return; }
  if (g_smb.session_id == 0u || sess != g_smb.session_id) {
    smb_send_error(req, STATUS_ACCESS_DENIED, g_smb.session_id, tree);
    return;
  }
  if (cmd == SMB2_TREE_CONNECT) { smb_handle_tree_connect(req, len); return; }
  if (cmd == SMB2_LOGOFF) { smb_handle_logoff(req, len); return; }
  if (g_smb.tree_id == 0u || tree != g_smb.tree_id) {
    smb_send_error(req, STATUS_BAD_NETWORK_NAME, g_smb.session_id, tree);
    return;
  }
  switch (cmd) {
  case SMB2_TREE_DISCONNECT: smb_handle_tree_disconnect(req, len); break;
  case SMB2_CREATE: smb_handle_create(req, len); break;
  case SMB2_CLOSE: smb_handle_close(req, len); break;
  case SMB2_FLUSH: smb_handle_flush(req, len); break;
  case SMB2_READ: smb_handle_read(req, len); break;
  case SMB2_WRITE: smb_handle_write(req, len); break;
  case SMB2_QUERY_DIRECTORY: smb_handle_query_directory(req, len); break;
  case SMB2_QUERY_INFO: smb_handle_query_info(req, len); break;
  default:
    smb_send_error(req, STATUS_NOT_SUPPORTED, g_smb.session_id, tree);
    break;
  }
}

/* ---- lifecycle and tick ------------------------------------------------ */

void net_smb_stop(void) {
  g_smb.active = 0u;
  smb_tcp_drop();
  smb_reset_session();
  g_smb.session_id = 0u;
  g_smb.tree_id = 0u;
}

int net_smb_start(UINT16 port) {
  if (port == 0u) port = 445u;
  if (net_active() == (netdev_t *)0) return -1;
  net_smb_stop();
  g_smb.active = 1u;
  g_smb.port = port;
  g_smb.conn_count = 0u;
  g_smb.requests = 0u;
  g_smb.reads = 0u;
  g_smb.writes = 0u;
  g_smb.neg_dialect = 0u;
  g_smb.next_fid = 0u;
  smb_tcp_listen(port);
  kputs("[SMB] server listening on port ");
  kputs_dec((UINT64)port);
  kputs("\n");
  return 0;
}

int net_smb_active(void) { return g_smb.active != 0u; }
UINT16 net_smb_port(void) { return g_smb.port; }
UINT32 net_smb_connections(void) { return g_smb.conn_count; }
UINT32 net_smb_requests(void) { return g_smb.requests; }
UINT32 net_smb_reads(void) { return g_smb.reads; }
UINT32 net_smb_writes(void) { return g_smb.writes; }
UINT32 net_smb_dialect(void) { return g_smb.neg_dialect; }
int net_smb_connected(void) { return g_conn.state == SMB_TCP_EST; }

void net_smb_input(const UINT8 *p, UINT32 len, UINT32 src) {
  if (g_smb.active == 0u) return;
  smb_tcp_input(p, len, src);
}

void net_smb_tick(void) {
  if (g_smb.active == 0u) return;
  if (g_conn.state != SMB_TCP_EST && g_conn.state != SMB_TCP_PEERFIN) return;
  while (g_conn.rxlen >= 4u) {
    UINT32 nb_len;
    if (g_conn.rx[0] != 0u) { smb_tcp_listen(g_smb.port); return; }
    nb_len = ((UINT32)g_conn.rx[1] << 16) | ((UINT32)g_conn.rx[2] << 8) |
             (UINT32)g_conn.rx[3];
    if (nb_len == 0u || nb_len > SMB_RX_CAP - 4u) {
      smb_tcp_listen(g_smb.port);
      return;
    }
    if (g_conn.rxlen < 4u + nb_len) break;
    for (UINT32 i = 0; i < nb_len; i++) g_req_copy[i] = g_conn.rx[4u + i];
    smb_tcp_consume(4u + nb_len);
    smb_dispatch(g_req_copy, nb_len);
    if (g_conn.state != SMB_TCP_EST && g_conn.state != SMB_TCP_PEERFIN) return;
  }
  if (g_conn.state == SMB_TCP_PEERFIN && g_conn.rxlen == 0u) {
    (void)smb_emit(g_conn.snd_nxt, 0x11u, (const UINT8 *)0, 0u); /* FIN */
    g_conn.snd_nxt++;
    smb_tcp_listen(g_smb.port);
  }
}

#else

void net_smb_stop(void) {}
int  net_smb_start(UINT16 p) { (void)p; return -1; }
int  net_smb_active(void) { return 0; }
UINT16 net_smb_port(void) { return 0u; }
UINT32 net_smb_connections(void) { return 0u; }
UINT32 net_smb_requests(void) { return 0u; }
UINT32 net_smb_reads(void) { return 0u; }
UINT32 net_smb_writes(void) { return 0u; }
UINT32 net_smb_dialect(void) { return 0u; }
int  net_smb_connected(void) { return 0; }
void net_smb_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_smb_tick(void) {}

#endif

