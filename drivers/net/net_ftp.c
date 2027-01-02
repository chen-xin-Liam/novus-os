/**
 * Novus OS - built-in FTP server (RFC 959 subset, passive mode).
 *
 * A small polled TCP server that shares the kernel's network tick.  It owns
 * one control connection plus one passive data connection at a time, which is
 * enough for standard single-session clients (ftp, lftp, curl, FileZilla)
 * transferring files from the kernel's root file system.
 *
 * Supported: USER/PASS (anonymous), PWD/CWD/CDUP, TYPE/MODE/STRU, PASV/EPSV,
 * LIST/NLST, RETR/STOR, DELE/MKD/RMD, RNFR/RNTO, SIZE, MDTM, SYST, FEAT,
 * NOOP, OPTS UTF8 ON, QUIT.  Active mode (PORT/EPRT) and TLS (AUTH TLS) are
 * explicitly refused; data is sent in plain text, as FTP specifies.
 */

#include "kernel.h"
#include "sched.h"
#include "net.h"
#include "vfs.h"

#if CONFIG_NOVUS_NET

#define FTP_TCP_IDLE    0u
#define FTP_TCP_LISTEN  1u
#define FTP_TCP_SYN     2u
#define FTP_TCP_EST     3u
#define FTP_TCP_PEERFIN 4u

#define FTP_RX_CAP    2048u
#define FTP_CMD_MAX   512u
#define FTP_PATH_MAX_ 256u
#define FTP_LIST_CAP  4096u
#define FTP_IO_CHUNK  1024u

typedef struct {
  UINT8  state;
  UINT16 lport;
  UINT32 rip;
  UINT16 rport;
  UINT32 iss;
  UINT32 snd_nxt;
  UINT32 rcv_nxt;
  UINT32 rxlen;
  UINT8  rx[FTP_RX_CAP];
} ftp_tcp_t;

static ftp_tcp_t g_ctrl;
static ftp_tcp_t g_data;

static struct {
  UINT8  active;
  UINT16 port;
  UINT32 data_seq;
  UINT16 data_port;
  UINT8  hello;
  UINT8  logged_in;
  char   user[32];
  char   cwd[FTP_PATH_MAX_];
  char   line[FTP_CMD_MAX];
  UINT32 line_len;
  char   rnfr[FTP_PATH_MAX_];
  UINT8  rnfr_ok;
  UINT8  xfer;          /* 0 none, 1 LIST, 2 RETR, 3 STOR */
  UINT8  xfer_started;
  UINT32 xfer_ino;
  UINT64 xfer_size;
  UINT64 xfer_off;
  UINT32 xfer_deadline;
  UINT32 files_sent;
  UINT32 files_recv;
  UINT32 commands;
} g_ftp;

static UINT8  g_list_buf[FTP_LIST_CAP];
static UINT32 g_list_len;
static UINT8  g_io_buf[FTP_IO_CHUNK];
static UINT8  g_txseg[20u + 1024u];
static UINT8  g_reply[512];
static UINT32 g_reply_len;

static UINT32 ftp_cpu_ms(void) { return (UINT32)(cpu_uptime_us() / 1000ull); }

static UINT32 ftp_slen(const char *s) {
  UINT32 n = 0;
  if (s == (const char *)0) return 0;
  while (s[n] != '\0' && n < 65535u) n++;
  return n;
}

static void ftp_scopy(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0;
  if (cap == 0u) return;
  if (src != (const char *)0) {
    while (src[i] != '\0' && i + 1u < cap) { dst[i] = src[i]; i++; }
  }
  dst[i] = '\0';
}

static int ftp_scmp(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) { a++; b++; }
  return (unsigned char)*a - (unsigned char)*b;
}

static void put16w(UINT8 *p, UINT16 v) {
  p[0] = (UINT8)(v >> 8);
  p[1] = (UINT8)v;
}

static void put32w(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v >> 24);
  p[1] = (UINT8)(v >> 16);
  p[2] = (UINT8)(v >> 8);
  p[3] = (UINT8)v;
}

static UINT32 rdu32(const UINT8 *p) {
  return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
         ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static UINT32 sum_be(UINT32 sum, const UINT8 *p, UINT32 len) {
  UINT32 i;
  for (i = 0; i + 1u < len; i += 2u) {
    sum += ((UINT32)p[i] << 8) | p[i + 1u];
  }
  if ((len & 1u) != 0u) sum += (UINT32)p[len - 1u] << 8;
  return sum;
}

static UINT16 ftp_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8 ph[12];
  const UINT8 *sb = (const UINT8 *)&src;
  const UINT8 *db = (const UINT8 *)&dst;
  UINT32 sum = 0;
  UINT32 i;
  for (i = 0; i < 4u; i++) {
    ph[i] = sb[i];
    ph[4u + i] = db[i];
  }
  ph[8] = 0u;
  ph[9] = 6u;
  put16w(ph + 10, (UINT16)len);
  sum = sum_be(sum, ph, sizeof(ph));
  sum = sum_be(sum, seg, len);
  while ((sum >> 16) != 0u) sum = (sum & 0xFFFFu) + (sum >> 16);
  return (UINT16)(~sum & 0xFFFFu);
}

/* ---- small TCP server core --------------------------------------------- */

static int ftp_tcp_emit(ftp_tcp_t *c, UINT32 seq, UINT8 flags,
                        const UINT8 *data, UINT32 len) {
  UINT32 i;
  UINT32 free_rx;
  UINT16 win;
  if (len > 1024u) return -1;
  free_rx = (c->rxlen < FTP_RX_CAP) ? (FTP_RX_CAP - c->rxlen) : 0u;
  win = (UINT16)((free_rx > 4096u) ? 4096u : free_rx);
  put16w(g_txseg + 0, c->lport);
  put16w(g_txseg + 2, c->rport);
  put32w(g_txseg + 4, seq);
  put32w(g_txseg + 8, c->rcv_nxt);
  g_txseg[12] = 0x50u;
  g_txseg[13] = flags;
  put16w(g_txseg + 14, win);
  put16w(g_txseg + 16, 0u);
  put16w(g_txseg + 18, 0u);
  for (i = 0; i < len; i++) g_txseg[20u + i] = data[i];
  put16w(g_txseg + 16, ftp_csum(net_cfg()->ip, c->rip, g_txseg, 20u + len));
  return net_send_ip(c->rip, 6u, g_txseg, 20u + len);
}

static int ftp_tcp_send(ftp_tcp_t *c, const UINT8 *data, UINT32 len) {
  UINT32 off = 0;
  if (c->state != FTP_TCP_EST && c->state != FTP_TCP_SYN) return -1;
  while (off < len) {
    UINT32 take = len - off;
    if (take > 1000u) take = 1000u;
    if (ftp_tcp_emit(c, c->snd_nxt, 0x18u /* PSH|ACK */, data + off, take) < 0) {
      return -1;
    }
    c->snd_nxt += take;
    off += take;
  }
  return 0;
}

static void ftp_tcp_send_fin(ftp_tcp_t *c) {
  (void)ftp_tcp_emit(c, c->snd_nxt, 0x11u /* FIN|ACK */, (const UINT8 *)0, 0u);
  c->snd_nxt += 1u;
}

static void ftp_tcp_drop(ftp_tcp_t *c) {
  c->state = FTP_TCP_IDLE;
  c->rxlen = 0;
  c->rip = 0;
  c->rport = 0;
}

static void ftp_tcp_listen(ftp_tcp_t *c, UINT16 port) {
  c->state = FTP_TCP_LISTEN;
  c->lport = port;
  c->rxlen = 0;
  c->rip = 0;
  c->rport = 0;
  c->snd_nxt = 0;
  c->rcv_nxt = 0;
}

static void ftp_tcp_consume(ftp_tcp_t *c, UINT32 n) {
  UINT32 i;
  if (n > c->rxlen) n = c->rxlen;
  for (i = 0; i + n < c->rxlen; i++) c->rx[i] = c->rx[i + n];
  c->rxlen -= n;
}

static void ftp_tcp_input(ftp_tcp_t *c, const UINT8 *p, UINT32 len, UINT32 src) {
  UINT16 sport;
  UINT16 dport;
  UINT32 seq;
  UINT32 ack;
  UINT8 flags;
  UINT32 hdr;
  UINT32 plen;

  if (c->state == FTP_TCP_IDLE || len < 20u) return;
  dport = (UINT16)(((UINT16)p[2] << 8) | p[3]);
  if (dport != c->lport) return;
  sport = (UINT16)(((UINT16)p[0] << 8) | p[1]);
  if (c->state != FTP_TCP_LISTEN &&
      (src != c->rip || sport != c->rport)) return;
  if (ftp_csum(src, net_cfg()->ip, p, len) != 0u) return;
  seq = rdu32(p + 4);
  ack = rdu32(p + 8);
  flags = p[13];
  hdr = (UINT32)(p[12] >> 4) * 4u;
  if (hdr < 20u || len < hdr) return;
  plen = len - hdr;

  if (c->state == FTP_TCP_LISTEN) {
    if ((flags & 0x02u /* SYN */) != 0u && (flags & 0x10u /* ACK */) == 0u) {
      UINT32 mix;
      c->rip = src;
      c->rport = sport;
      c->rxlen = 0;
      mix = (UINT32)cpu_uptime_us() ^ ((UINT32)sched_ticks() << 7) ^
            (UINT32)(0x9E3779B9u * (1u + g_ftp.data_seq));
      c->iss = mix | 1u;
      c->snd_nxt = c->iss + 1u;
      c->rcv_nxt = seq + 1u;
      c->state = FTP_TCP_SYN;
      (void)ftp_tcp_emit(c, c->iss, 0x12u /* SYN|ACK */, (const UINT8 *)0, 0u);
    }
    return;
  }
  if ((flags & 0x04u /* RST */) != 0u) {
    ftp_tcp_drop(c);
    return;
  }
  if (c->state == FTP_TCP_SYN) {
    if ((flags & 0x02u) != 0u) {
      (void)ftp_tcp_emit(c, c->iss, 0x12u, (const UINT8 *)0, 0u);
      return;
    }
    if ((flags & 0x10u) != 0u && ack == c->snd_nxt) {
      c->state = FTP_TCP_EST;
      if (c == &g_ctrl) g_ftp.hello = 1u;
    } else {
      return;
    }
  }
  if (c->state != FTP_TCP_EST && c->state != FTP_TCP_PEERFIN) return;

  if (plen != 0u) {
    if (seq == c->rcv_nxt) {
      UINT32 free_rx = FTP_RX_CAP - c->rxlen;
      UINT32 take = (plen < free_rx) ? plen : free_rx;
      UINT32 i;
      for (i = 0; i < take; i++) c->rx[c->rxlen + i] = p[hdr + i];
      c->rxlen += take;
      c->rcv_nxt += take;
    }
    (void)ftp_tcp_emit(c, c->snd_nxt, 0x10u /* ACK */, (const UINT8 *)0, 0u);
  }
  if ((flags & 0x01u /* FIN */) != 0u && seq + plen == c->rcv_nxt) {
    c->rcv_nxt += 1u;
    (void)ftp_tcp_emit(c, c->snd_nxt, 0x10u, (const UINT8 *)0, 0u);
    c->state = FTP_TCP_PEERFIN;
  }
}

/* ---- reply helpers ----------------------------------------------------- */

static void rep_begin(void) { g_reply_len = 0; }
static void rep_str(const char *s) {
  while (*s != '\0' && g_reply_len + 1u < sizeof(g_reply)) g_reply[g_reply_len++] = (UINT8)*s++;
}
static void rep_ch(char c) {
  if (g_reply_len + 1u < sizeof(g_reply)) g_reply[g_reply_len++] = (UINT8)c;
}
static void rep_u64(UINT64 v) {
  char tmp[24];
  UINT32 n = 0;
  if (v == 0u) { rep_ch('0'); return; }
  while (v != 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
  while (n > 0u) rep_ch(tmp[--n]);
}
static void rep_send(void) {
  if (g_reply_len == 0u) return;
  (void)ftp_tcp_send(&g_ctrl, g_reply, g_reply_len);
}
static void reply1(const char *s) { rep_begin(); rep_str(s); rep_str("\r\n"); rep_send(); }
static void reply_num(UINT32 code, const char *s) {
  rep_begin(); rep_u64(code); rep_ch(' '); rep_str(s); rep_str("\r\n"); rep_send();
}

/* ---- path helpers ------------------------------------------------------ */

static void path_copy(char *dst, const char *src) { ftp_scopy(dst, FTP_PATH_MAX_, src); }

static int ftp_make_path(const char *arg, char *out) {
  char joined[FTP_PATH_MAX_ * 2u];
  char norm[FTP_PATH_MAX_];
  UINT32 jl = 0;
  UINT32 i = 0;
  UINT32 nlen = 1u;

  if (arg == (const char *)0 || arg[0] == '\0') {
    path_copy(out, g_ftp.cwd);
    return 0;
  }
  if (arg[0] == '/') {
    while (arg[jl] != '\0' && jl + 1u < sizeof(joined)) { joined[jl] = arg[jl]; jl++; }
  } else {
    UINT32 cl = ftp_slen(g_ftp.cwd);
    for (i = 0; i < cl && jl + 1u < sizeof(joined); i++) joined[jl++] = g_ftp.cwd[i];
    if (jl == 0u || joined[jl - 1u] != '/') joined[jl++] = '/';
    for (i = 0; arg[i] != '\0' && jl + 1u < sizeof(joined); i++) joined[jl++] = arg[i];
  }
  joined[jl] = '\0';
  norm[0] = '/';
  norm[1] = '\0';
  i = 0;
  while (i < jl) {
    UINT32 start;
    UINT32 clen;
    while (i < jl && joined[i] == '/') i++;
    start = i;
    while (i < jl && joined[i] != '/') i++;
    clen = i - start;
    if (clen == 0u) continue;
    if (clen == 1u && joined[start] == '.') continue;
    if (clen == 2u && joined[start] == '.' && joined[start + 1u] == '.') {
      while (nlen > 1u && norm[nlen - 1u] != '/') nlen--;
      if (nlen > 1u) nlen--;
      norm[nlen] = '\0';
      if (nlen == 0u) { norm[0] = '/'; norm[1] = '\0'; nlen = 1u; }
      continue;
    }
    if (nlen + (nlen > 1u ? 1u : 0u) + clen + 1u >= FTP_PATH_MAX_) return -1;
    if (nlen > 1u) norm[nlen++] = '/';
    for (UINT32 k = 0; k < clen; k++) norm[nlen++] = joined[start + k];
    norm[nlen] = '\0';
  }
  if (nlen == 0u) { norm[0] = '/'; norm[1] = '\0'; }
  path_copy(out, norm);
  return 0;
}

static int ftp_stat_path(const char *full, UINT32 *ino_out, UINT64 *size_out,
                         UINT16 *mode_out) {
  vfs_fs_t *fs = vfs_root();
  UINT32 ino;
  UINT64 size = 0;
  UINT16 mode = 0;
  if (fs == (vfs_fs_t *)0) return -1;
  ino = vfs_lookup_path(fs, full);
  if (ino == 0u) return -1;
  if (fs->stat != (void *)0 && fs->stat(fs, ino, &size, &mode) != 0) return -1;
  if (ino_out) *ino_out = ino;
  if (size_out) *size_out = size;
  if (mode_out) *mode_out = mode;
  return 0;
}

/* ---- LIST rendering ---------------------------------------------------- */

static void list_append(const char *s) {
  while (*s != '\0' && g_list_len + 1u < sizeof(g_list_buf)) g_list_buf[g_list_len++] = (UINT8)*s++;
}
static void list_u64(UINT64 v) {
  char tmp[24];
  UINT32 n = 0;
  if (v == 0u) { list_append("0"); return; }
  while (v != 0u && n < sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
  while (n > 0u) { char c[2]; c[0] = tmp[--n]; c[1] = '\0'; list_append(c); }
}

static void ftp_list_cb(void *arg, UINT32 ino, const char *name) {
  vfs_fs_t *fs = (vfs_fs_t *)arg;
  UINT64 size = 0;
  UINT16 mode = 0;
  if (vfs_name_is_dot(name) != 0) return;
  (void)fs->stat(fs, ino, &size, &mode);
  if ((mode & VFS_MODE_DIR) != 0u) {
    list_append("drwxr-xr-x 1 ftp ftp ");
  } else {
    list_append("-rw-r--r-- 1 ftp ftp ");
  }
  list_u64((mode & VFS_MODE_DIR) != 0u ? 0u : size);
  list_append(" Jan 01 00:00 ");
  list_append(name);
  list_append("\r\n");
}

static void ftp_build_listing(const char *dir) {
  vfs_fs_t *fs = vfs_root();
  UINT32 ino;
  g_list_len = 0;
  if (fs == (vfs_fs_t *)0) return;
  ino = vfs_lookup_path(fs, dir);
  if (ino != 0u && fs->readdir != (void *)0) fs->readdir(fs, ino, ftp_list_cb, fs);
}

/* ---- data setup and transfers ----------------------------------------- */

static void ftp_data_reset(void) {
  g_ftp.xfer = 0u;
  g_ftp.xfer_started = 0u;
  ftp_tcp_drop(&g_data);
  g_ftp.data_port = 0u;
}

static int ftp_open_passive(void) {
  UINT16 p;
  g_ftp.data_seq++;
  p = (UINT16)(50000u + (g_ftp.data_seq % 1000u));
  if (p == g_ftp.port) p = (UINT16)(p + 1u);
  ftp_data_reset();
  g_ftp.data_port = p;
  ftp_tcp_listen(&g_data, p);
  return (int)p;
}

static void ftp_xfer_abort(const char *why) {
  ftp_data_reset();
  reply_num(451u, why);
}

static void ftp_start_listing(const char *path) {
  char dir[FTP_PATH_MAX_];
  if (path[0] == '\0') path_copy(dir, g_ftp.cwd);
  else if (ftp_make_path(path, dir) != 0) { reply_num(550u, "Bad path."); return; }
  ftp_build_listing(dir);
  g_ftp.xfer = 1u;
  g_ftp.xfer_started = 0u;
  g_ftp.xfer_off = 0u;
  g_ftp.xfer_size = g_list_len;
  g_ftp.xfer_deadline = ftp_cpu_ms() + 10000u;
  if (g_data.state == FTP_TCP_IDLE) { reply_num(425u, "Use PASV first."); ftp_data_reset(); return; }
  reply_num(150u, "Opening data connection for directory listing.");
}

static void ftp_start_retr(const char *arg) {
  char full[FTP_PATH_MAX_];
  UINT32 ino;
  UINT64 size;
  UINT16 mode;
  if (ftp_make_path(arg, full) != 0 || ftp_stat_path(full, &ino, &size, &mode) != 0) {
    reply_num(550u, "File unavailable."); return;
  }
  if ((mode & VFS_MODE_DIR) != 0u) { reply_num(550u, "Is a directory."); return; }
  if (g_data.state == FTP_TCP_IDLE) { reply_num(425u, "Use PASV first."); return; }
  g_ftp.xfer = 2u;
  g_ftp.xfer_started = 0u;
  g_ftp.xfer_ino = ino;
  g_ftp.xfer_size = size;
  g_ftp.xfer_off = 0u;
  g_ftp.xfer_deadline = ftp_cpu_ms() + 10000u;
  reply_num(150u, "Opening data connection for file transfer.");
}

static int ftp_prepare_stor(const char *arg, UINT32 *ino_out) {
  vfs_fs_t *fs = vfs_root();
  char full[FTP_PATH_MAX_];
  char tmp[FTP_PATH_MAX_];
  UINT32 parent = 0;
  char *leaf = (char *)0;
  UINT32 ino;
  UINT16 mode = 0;
  if (fs == (vfs_fs_t *)0 || ftp_make_path(arg, full) != 0 || full[0] == '\0') return -1;
  if (ftp_scmp(full, "/") == 0) return -1;
  path_copy(tmp, full);
  if (vfs_parent_path(fs, tmp, &parent, &leaf) != 0 || parent == 0u || leaf == (char *)0) return -1;
  ino = fs->lookup(fs, parent, leaf);
  if (ino == 0u) {
    if (fs->creat == (void *)0) return -1;
    ino = fs->creat(fs, parent, leaf);
    if (ino == 0u) return -1;
  } else {
    if (fs->stat != (void *)0) (void)fs->stat(fs, ino, (UINT64 *)0, &mode);
    if ((mode & VFS_MODE_DIR) != 0u) return -1;
    if (fs->trunc != (void *)0) (void)fs->trunc(fs, ino);
    else (void)vfs_truncate(fs, ino);
  }
  *ino_out = ino;
  return 0;
}

static void ftp_start_stor(const char *arg) {
  UINT32 ino = 0;
  if (g_data.state == FTP_TCP_IDLE) { reply_num(425u, "Use PASV first."); return; }
  if (ftp_prepare_stor(arg, &ino) != 0) { reply_num(550u, "Cannot create file."); return; }
  g_ftp.xfer = 3u;
  g_ftp.xfer_started = 0u;
  g_ftp.xfer_ino = ino;
  g_ftp.xfer_off = 0u;
  g_ftp.xfer_size = 0u;
  g_ftp.xfer_deadline = ftp_cpu_ms() + 10000u;
  reply_num(150u, "Ok to send data.");
}

static void ftp_xfer_tick(void) {
  vfs_fs_t *fs = vfs_root();
  if (fs == (vfs_fs_t *)0) return;
  if (g_ftp.xfer == 0u) {
    if (g_data.state == FTP_TCP_PEERFIN || g_data.state == FTP_TCP_EST) {
      /* No transfer pending: drop a stale data connection quietly. */
      if (g_data.state == FTP_TCP_PEERFIN) ftp_tcp_drop(&g_data);
    }
    return;
  }
  if (g_ftp.xfer == 1u || g_ftp.xfer == 2u) {
    if (g_data.state != FTP_TCP_EST) {
      if (g_data.state == FTP_TCP_IDLE || g_data.state == FTP_TCP_PEERFIN) {
        ftp_xfer_abort("Data connection closed.");
      } else if ((INT32)(ftp_cpu_ms() - g_ftp.xfer_deadline) > 0) {
        ftp_xfer_abort("Data connection timeout.");
      }
      return;
    }
    if (g_ftp.xfer_started == 0u) g_ftp.xfer_started = 1u;
    if (g_ftp.xfer == 1u) {
      UINT32 off = (UINT32)g_ftp.xfer_off;
      UINT32 left = (off < g_list_len) ? (g_list_len - off) : 0u;
      UINT32 take = (left > 1000u) ? 1000u : left;
      if (take != 0u) {
        if (ftp_tcp_send(&g_data, g_list_buf + off, take) < 0) { ftp_xfer_abort("Send failed."); return; }
        g_ftp.xfer_off += take;
      }
      if (g_ftp.xfer_off >= g_ftp.xfer_size) {
        ftp_tcp_send_fin(&g_data);
        ftp_data_reset();
        reply_num(226u, "Transfer complete.");
      }
    } else {
      if (g_ftp.xfer_off < g_ftp.xfer_size) {
        UINT32 want = FTP_IO_CHUNK;
        INT64 n;
        if ((UINT64)want > (g_ftp.xfer_size - g_ftp.xfer_off)) {
          want = (UINT32)(g_ftp.xfer_size - g_ftp.xfer_off);
        }
        n = fs->read(fs, g_ftp.xfer_ino, g_ftp.xfer_off, g_io_buf, want);
        if (n < 0) { ftp_xfer_abort("Read failed."); return; }
        if (n == 0) {
          g_ftp.xfer_size = g_ftp.xfer_off;
        } else {
          if (ftp_tcp_send(&g_data, g_io_buf, (UINT32)n) < 0) { ftp_xfer_abort("Send failed."); return; }
          g_ftp.xfer_off += (UINT64)n;
        }
      }
      if (g_ftp.xfer_off >= g_ftp.xfer_size) {
        ftp_tcp_send_fin(&g_data);
        ftp_data_reset();
        g_ftp.files_sent++;
        reply_num(226u, "Transfer complete.");
      }
    }
    return;
  }
  /* STOR */
  if (g_data.state == FTP_TCP_IDLE) { ftp_xfer_abort("Data connection closed."); return; }
  if (g_data.state == FTP_TCP_SYN || g_data.state == FTP_TCP_LISTEN) {
    if ((INT32)(ftp_cpu_ms() - g_ftp.xfer_deadline) > 0) ftp_xfer_abort("Data connection timeout.");
    return;
  }
  if (g_data.state == FTP_TCP_EST) g_ftp.xfer_started = 1u;
  while (g_data.rxlen > 0u) {
    INT64 n = fs->write(fs, g_ftp.xfer_ino, g_ftp.xfer_off, g_data.rx, g_data.rxlen);
    if (n <= 0) { ftp_xfer_abort("Write failed."); return; }
    g_ftp.xfer_off += (UINT64)n;
    ftp_tcp_consume(&g_data, (UINT32)n);
  }
  if (g_data.state == FTP_TCP_PEERFIN) {
    if (fs->sync != (void *)0) (void)fs->sync(fs);
    ftp_data_reset();
    g_ftp.files_recv++;
    reply_num(226u, "Transfer complete.");
  }
}

/* ---- command dispatch -------------------------------------------------- */

static int ftp_token(const char *line, char *cmd, UINT32 cap, const char **rest) {
  UINT32 i = 0;
  UINT32 n = 0;
  while (line[i] == ' ') i++;
  while (line[i] != '\0' && line[i] != ' ' && line[i] != '\r' && n + 1u < cap) {
    char c = line[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    cmd[n++] = c;
    i++;
  }
  cmd[n] = '\0';
  while (line[i] == ' ') i++;
  *rest = line + i;
  return n > 0u ? 0 : -1;
}

static void ftp_handle_command(const char *line) {
  char cmd[16];
  const char *arg;
  char full[FTP_PATH_MAX_];

  if (ftp_token(line, cmd, sizeof(cmd), &arg) != 0) { reply_num(500u, "Empty command."); return; }
  g_ftp.commands++;

  if (ftp_scmp(cmd, "USER") == 0) {
    ftp_scopy(g_ftp.user, sizeof(g_ftp.user), arg);
    g_ftp.logged_in = 0u;
    reply_num(331u, "User name okay, need password.");
    return;
  }
  if (ftp_scmp(cmd, "PASS") == 0) {
    if (g_ftp.user[0] == '\0') { reply_num(503u, "Send USER first."); return; }
    if (ftp_scmp(g_ftp.user, "anonymous") == 0 || ftp_scmp(g_ftp.user, "ftp") == 0) {
      g_ftp.logged_in = 1u;
      reply_num(230u, "User logged in, proceed.");
    } else {
      g_ftp.logged_in = 0u;
      reply_num(530u, "Login incorrect (anonymous only).");
    }
    return;
  }
  if (ftp_scmp(cmd, "QUIT") == 0) {
    reply_num(221u, "Goodbye.");
    ftp_tcp_send_fin(&g_ctrl);
    ftp_data_reset();
    g_ftp.logged_in = 0u;
    ftp_tcp_listen(&g_ctrl, g_ftp.port);
    return;
  }
  if (ftp_scmp(cmd, "SYST") == 0) { reply_num(215u, "UNIX Type: L8"); return; }
  if (ftp_scmp(cmd, "NOOP") == 0) { reply_num(200u, "NOOP ok."); return; }
  if (ftp_scmp(cmd, "FEAT") == 0) {
    reply1("211-Features:\r\n EPSV\r\n PASV\r\n SIZE\r\n UTF8\r\n211 End");
    return;
  }
  if (ftp_scmp(cmd, "OPTS") == 0) { reply_num(200u, "UTF8 mode enabled."); return; }
  if (ftp_scmp(cmd, "AUTH") == 0) { reply_num(502u, "TLS not implemented."); return; }
  if (ftp_scmp(cmd, "HELP") == 0) {
    reply1("214-The following commands are recognized:\r\n USER PASS PWD CWD CDUP TYPE MODE STRU PASV EPSV LIST NLST RETR STOR DELE MKD RMD RNFR RNTO SIZE MDTM SYST FEAT NOOP OPTS QUIT\r\n214 Help OK");
    return;
  }
  if (ftp_scmp(cmd, "PORT") == 0 || ftp_scmp(cmd, "EPRT") == 0) {
    reply_num(502u, "Active mode not supported; use PASV or EPSV.");
    return;
  }
  if (ftp_scmp(cmd, "TYPE") == 0) { reply_num(200u, "Type set."); return; }
  if (ftp_scmp(cmd, "MODE") == 0) { reply_num(200u, "Mode set to S."); return; }
  if (ftp_scmp(cmd, "STRU") == 0) { reply_num(200u, "Structure set to F."); return; }
  if (ftp_scmp(cmd, "ALLO") == 0) { reply_num(202u, "Allocation not needed."); return; }

  if (g_ftp.logged_in == 0u) { reply_num(530u, "Please login with USER and PASS."); return; }

  if (ftp_scmp(cmd, "PWD") == 0 || ftp_scmp(cmd, "XPWD") == 0) {
    rep_begin(); rep_str("257 \""); rep_str(g_ftp.cwd); rep_str("\" is current directory.\r\n"); rep_send();
    return;
  }
  if (ftp_scmp(cmd, "CWD") == 0 || ftp_scmp(cmd, "XCWD") == 0) {
    UINT32 ino = 0;
    UINT16 mode = 0;
    if (ftp_make_path(arg, full) != 0 || ftp_stat_path(full, &ino, (UINT64 *)0, &mode) != 0) {
      reply_num(550u, "Failed to change directory."); return;
    }
    if ((mode & VFS_MODE_DIR) == 0u) { reply_num(550u, "Not a directory."); return; }
    path_copy(g_ftp.cwd, full);
    reply_num(250u, "Directory successfully changed.");
    return;
  }
  if (ftp_scmp(cmd, "CDUP") == 0) {
    ftp_handle_command("CWD ..");
    return;
  }
  if (ftp_scmp(cmd, "PASV") == 0) {
    int p = ftp_open_passive();
    const UINT8 *ipb = (const UINT8 *)&net_cfg()->ip;
    rep_begin();
    rep_str("227 Entering Passive Mode (");
    rep_u64(ipb[0]); rep_ch(','); rep_u64(ipb[1]); rep_ch(',');
    rep_u64(ipb[2]); rep_ch(','); rep_u64(ipb[3]); rep_ch(',');
    rep_u64((UINT32)p >> 8); rep_ch(','); rep_u64((UINT32)p & 0xFFu);
    rep_str(").\r\n");
    rep_send();
    return;
  }
  if (ftp_scmp(cmd, "EPSV") == 0) {
    int p = ftp_open_passive();
    rep_begin(); rep_str("229 Entering Extended Passive Mode (|||"); rep_u64((UINT32)p);
    rep_str("|)\r\n"); rep_send();
    return;
  }
  if (ftp_scmp(cmd, "LIST") == 0 || ftp_scmp(cmd, "NLST") == 0) {
    /* Strip common ls-style options (-l, -a, -la). */
    while (*arg == '-') {
      while (*arg != '\0' && *arg != ' ') arg++;
      while (*arg == ' ') arg++;
    }
    ftp_start_listing(arg);
    return;
  }
  if (ftp_scmp(cmd, "RETR") == 0) {
    char path[FTP_PATH_MAX_];
    while (*arg == ' ') arg++;
    if (ftp_make_path(arg, path) != 0) { reply_num(550u, "Bad path."); return; }
    ftp_start_retr(path);
    return;
  }
  if (ftp_scmp(cmd, "STOR") == 0) {
    while (*arg == ' ') arg++;
    ftp_start_stor(arg);
    return;
  }
  if (ftp_scmp(cmd, "SIZE") == 0) {
    UINT32 ino; UINT64 size; UINT16 mode;
    if (ftp_make_path(arg, full) != 0 || ftp_stat_path(full, &ino, &size, &mode) != 0 ||
        (mode & VFS_MODE_DIR) != 0u) { reply_num(550u, "Could not get file size."); return; }
    rep_begin(); rep_u64(213u); rep_ch(' '); rep_u64(size); rep_str("\r\n"); rep_send();
    return;
  }
  if (ftp_scmp(cmd, "MDTM") == 0) {
    UINT32 ino;
    if (ftp_make_path(arg, full) != 0 || ftp_stat_path(full, &ino, (UINT64 *)0, (UINT16 *)0) != 0) {
      reply_num(550u, "File unavailable."); return;
    }
    reply_num(213u, "19700101000000");
    return;
  }
  if (ftp_scmp(cmd, "DELE") == 0) {
    vfs_fs_t *fs = vfs_root();
    if (ftp_make_path(arg, full) != 0 || ftp_scmp(full, "/") == 0 ||
        fs == (vfs_fs_t *)0 || vfs_unlink_path(fs, full) != 0) {
      reply_num(550u, "Delete failed."); return;
    }
    reply_num(250u, "Delete operation successful.");
    return;
  }
  if (ftp_scmp(cmd, "MKD") == 0 || ftp_scmp(cmd, "XMKD") == 0) {
    vfs_fs_t *fs = vfs_root();
    char tmp[FTP_PATH_MAX_];
    UINT32 parent = 0;
    char *leaf = (char *)0;
    if (fs == (vfs_fs_t *)0 || ftp_make_path(arg, full) != 0 || ftp_scmp(full, "/") == 0) {
      reply_num(550u, "Create directory failed."); return;
    }
    path_copy(tmp, full);
    if (vfs_parent_path(fs, tmp, &parent, &leaf) != 0 || parent == 0u || leaf == (char *)0 ||
        fs->mkdir == (void *)0 || fs->mkdir(fs, parent, leaf) == 0u) {
      reply_num(550u, "Create directory failed."); return;
    }
    rep_begin(); rep_str("257 \""); rep_str(full); rep_str("\" created.\r\n"); rep_send();
    return;
  }
  if (ftp_scmp(cmd, "RMD") == 0 || ftp_scmp(cmd, "XRMD") == 0) {
    vfs_fs_t *fs = vfs_root();
    if (ftp_make_path(arg, full) != 0 || ftp_scmp(full, "/") == 0 ||
        fs == (vfs_fs_t *)0 || vfs_unlink_path(fs, full) != 0) {
      reply_num(550u, "Remove directory failed."); return;
    }
    reply_num(250u, "Remove directory operation successful.");
    return;
  }
  if (ftp_scmp(cmd, "RNFR") == 0) {
    UINT32 ino;
    if (ftp_make_path(arg, full) != 0 || ftp_stat_path(full, &ino, (UINT64 *)0, (UINT16 *)0) != 0) {
      reply_num(550u, "File unavailable."); g_ftp.rnfr_ok = 0u; return;
    }
    path_copy(g_ftp.rnfr, full);
    g_ftp.rnfr_ok = 1u;
    reply_num(350u, "Ready for RNTO.");
    return;
  }
  if (ftp_scmp(cmd, "RNTO") == 0) {
    vfs_fs_t *fs = vfs_root();
    if (g_ftp.rnfr_ok == 0u || fs == (vfs_fs_t *)0 || ftp_make_path(arg, full) != 0 ||
        vfs_rename_path(fs, g_ftp.rnfr, full) != 0) {
      reply_num(550u, "Rename failed."); g_ftp.rnfr_ok = 0u; return;
    }
    g_ftp.rnfr_ok = 0u;
    reply_num(250u, "Rename successful.");
    return;
  }
  if (ftp_scmp(cmd, "ABOR") == 0) { ftp_data_reset(); reply_num(226u, "Abort successful."); return; }
  reply_num(502u, "Command not implemented.");
}

static void ftp_process_control(void) {
  if (g_ctrl.state != FTP_TCP_EST && g_ctrl.state != FTP_TCP_PEERFIN) return;
  while (g_ctrl.rxlen > 0u) {
    UINT8 ch = g_ctrl.rx[0];
    ftp_tcp_consume(&g_ctrl, 1u);
    if (ch == '\n') {
      UINT32 n = g_ftp.line_len;
      if (n > 0u && g_ftp.line[n - 1u] == '\r') n--;
      g_ftp.line[n] = '\0';
      g_ftp.line_len = 0u;
      if (g_ctrl.state == FTP_TCP_EST || g_ctrl.state == FTP_TCP_PEERFIN) ftp_handle_command(g_ftp.line);
      if (g_ctrl.state == FTP_TCP_LISTEN) break; /* QUIT reset */
    } else if (g_ftp.line_len + 1u < FTP_CMD_MAX) {
      g_ftp.line[g_ftp.line_len++] = (char)ch;
    } else {
      g_ftp.line_len = 0u;
      reply_num(500u, "Command too long.");
    }
  }
}

/* ---- lifecycle and tick ------------------------------------------------ */

void net_ftp_stop(void) {
  g_ftp.active = 0u;
  g_ftp.xfer = 0u;
  g_ftp.logged_in = 0u;
  ftp_tcp_drop(&g_ctrl);
  ftp_tcp_drop(&g_data);
}

int net_ftp_start(UINT16 port) {
  if (port == 0u) port = 21u;
  if (net_active() == (netdev_t *)0) return -1;
  net_ftp_stop();
  g_ftp.active = 1u;
  g_ftp.port = port;
  g_ftp.data_seq = 0u;
  g_ftp.data_port = 0u;
  g_ftp.hello = 0u;
  g_ftp.logged_in = 0u;
  g_ftp.user[0] = '\0';
  path_copy(g_ftp.cwd, "/");
  g_ftp.line_len = 0u;
  g_ftp.rnfr_ok = 0u;
  g_ftp.xfer = 0u;
  g_ftp.files_sent = 0u;
  g_ftp.files_recv = 0u;
  g_ftp.commands = 0u;
  ftp_tcp_listen(&g_ctrl, port);
  ftp_tcp_drop(&g_data);
  kputs("[FTP] server listening on port ");
  kputs_dec((UINT64)port);
  kputs("\n");
  return 0;
}

int net_ftp_active(void) { return g_ftp.active != 0u; }
UINT16 net_ftp_port(void) { return g_ftp.port; }
UINT32 net_ftp_commands(void) { return g_ftp.commands; }
UINT32 net_ftp_files_sent(void) { return g_ftp.files_sent; }
UINT32 net_ftp_files_recv(void) { return g_ftp.files_recv; }
int net_ftp_data_connected(void) {
  return g_data.state == FTP_TCP_EST || g_data.state == FTP_TCP_PEERFIN;
}

void net_ftp_input(const UINT8 *p, UINT32 len, UINT32 src) {
  if (g_ftp.active == 0u) return;
  ftp_tcp_input(&g_ctrl, p, len, src);
  if (g_data.state != FTP_TCP_IDLE) ftp_tcp_input(&g_data, p, len, src);
}

void net_ftp_tick(void) {
  if (g_ftp.active == 0u) return;
  if (g_ftp.hello != 0u && g_ctrl.state == FTP_TCP_EST) {
    g_ftp.hello = 0u;
    g_ftp.logged_in = 0u;
    g_ftp.user[0] = '\0';
    path_copy(g_ftp.cwd, "/");
    g_ftp.line_len = 0u;
    g_ftp.rnfr_ok = 0u;
    g_ftp.xfer = 0u;
    reply1("220 NovusFTP server ready.");
  }
  ftp_process_control();
  ftp_xfer_tick();
  if (g_ctrl.state == FTP_TCP_PEERFIN && g_ctrl.rxlen == 0u) {
    ftp_data_reset();
    g_ftp.logged_in = 0u;
    g_ftp.line_len = 0u;
    ftp_tcp_listen(&g_ctrl, g_ftp.port);
  }
}

#else

void net_ftp_stop(void) {}
int  net_ftp_start(UINT16 p) { (void)p; return -1; }
int  net_ftp_active(void) { return 0; }
UINT16 net_ftp_port(void) { return 0u; }
UINT32 net_ftp_commands(void) { return 0u; }
UINT32 net_ftp_files_sent(void) { return 0u; }
UINT32 net_ftp_files_recv(void) { return 0u; }
int  net_ftp_data_connected(void) { return 0; }
void net_ftp_input(const UINT8 *p, UINT32 l, UINT32 s) { (void)p; (void)l; (void)s; }
void net_ftp_tick(void) {}

#endif
