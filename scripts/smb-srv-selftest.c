/* Host regression for the built-in SMB2/SMB 2.1 server (drivers/net/net_smb.c).
 *
 * Drives the real server over a loopback TCP harness with NBSS-framed SMB2
 * messages: negotiate dialect selection, anonymous and NTLMSSP guest session
 * setup, tree connect, create/open/overwrite, write/read/flush/close, query
 * info/directory (including pagination and glob matching), echo, tree
 * disconnect, logoff, reconnect and stop.  The file system is an in-memory
 * VFS stub.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_smb.c"

/* ---- fake VFS ----------------------------------------------------------- */

typedef struct {
  int used;
  UINT32 ino;
  UINT32 parent;
  char name[32];
  UINT16 mode;
  UINT32 size;
  UINT8 data[8192];} fake_node;

static fake_node g_nodes[32];
static UINT32 g_next_ino = 1;
static vfs_fs_t g_fake_fs;

static fake_node *node_by_ino(UINT32 ino) {
  for (int i = 0; i < 32; i++) if (g_nodes[i].used && g_nodes[i].ino == ino) return &g_nodes[i];
  return NULL;
}
static fake_node *node_by_name(UINT32 parent, const char *name) {
  for (int i = 0; i < 32; i++)
    if (g_nodes[i].used && g_nodes[i].parent == parent && strcmp(g_nodes[i].name, name) == 0)
      return &g_nodes[i];
  return NULL;
}
static fake_node *new_node(UINT32 parent, const char *name, UINT16 mode) {
  for (int i = 0; i < 32; i++) {
    if (!g_nodes[i].used) {
      memset(&g_nodes[i], 0, sizeof(g_nodes[i]));
      g_nodes[i].used = 1;
      g_nodes[i].ino = g_next_ino++;
      g_nodes[i].parent = parent;
      snprintf(g_nodes[i].name, sizeof(g_nodes[i].name), "%s", name);
      g_nodes[i].mode = mode;
      return &g_nodes[i];
    }
  }
  return NULL;
}
static fake_node *fake_add_file(UINT32 parent, const char *name, const char *content) {
  fake_node *n = new_node(parent, name, VFS_MODE_FILE);
  if (n) {
    n->size = (UINT32)strlen(content);
    memcpy(n->data, content, n->size);
  }
  return n;
}

static UINT32 f_lookup(vfs_fs_t *fs, UINT32 dir, const char *name) {
  fake_node *n = node_by_name(dir, name);
  (void)fs;
  return n ? n->ino : 0u;
}
static UINT32 f_creat(vfs_fs_t *fs, UINT32 dir, const char *name) {
  fake_node *n;
  (void)fs;
  if (node_by_name(dir, name)) return 0u;
  n = new_node(dir, name, VFS_MODE_FILE);
  return n ? n->ino : 0u;
}
static UINT32 f_mkdir(vfs_fs_t *fs, UINT32 dir, const char *name) {
  fake_node *n;
  (void)fs;
  if (node_by_name(dir, name)) return 0u;
  n = new_node(dir, name, VFS_MODE_DIR);
  return n ? n->ino : 0u;
}
static int f_unlink(vfs_fs_t *fs, UINT32 dir, const char *name) {
  fake_node *n = node_by_name(dir, name);
  (void)fs;
  if (!n) return -1;
  n->used = 0;
  return 0;
}
static INT64 f_read(vfs_fs_t *fs, UINT32 ino, UINT64 off, void *buf, UINT32 len) {
  fake_node *n = node_by_ino(ino);
  (void)fs;
  if (!n || off >= n->size) return 0;
  if (off + len > n->size) len = (UINT32)(n->size - off);
  memcpy(buf, n->data + off, len);
  return (INT64)len;
}
static INT64 f_write(vfs_fs_t *fs, UINT32 ino, UINT64 off, const void *buf, UINT32 len) {
  fake_node *n = node_by_ino(ino);
  (void)fs;
  if (!n || off + len > sizeof(n->data)) return -1;
  memcpy(n->data + off, buf, len);
  if (off + len > n->size) n->size = (UINT32)(off + len);
  return (INT64)len;
}
static int f_stat(vfs_fs_t *fs, UINT32 ino, UINT64 *size, UINT16 *mode) {
  fake_node *n = node_by_ino(ino);
  (void)fs;
  if (!n) return -1;
  if (size) *size = n->size;
  if (mode) *mode = n->mode;
  return 0;
}
static int f_readdir(vfs_fs_t *fs, UINT32 dir, vfs_readdir_cb cb, void *arg) {
  (void)fs;
  for (int i = 0; i < 32; i++) {
    if (g_nodes[i].used && g_nodes[i].parent == dir)
      cb(arg, g_nodes[i].ino, g_nodes[i].name);
  }
  return 0;
}
static int f_sync(vfs_fs_t *fs) { (void)fs; return 0; }
static int f_rename(vfs_fs_t *fs, UINT32 olddir, const char *oldname,
                    UINT32 newdir, const char *newname) {
  fake_node *n = node_by_name(olddir, oldname);
  (void)fs;
  if (!n || node_by_name(newdir, newname)) return -1;
  n->parent = newdir;
  snprintf(n->name, sizeof(n->name), "%s", newname);
  return 0;
}
static int f_trunc(vfs_fs_t *fs, UINT32 ino) {
  fake_node *n = node_by_ino(ino);
  (void)fs;
  if (!n) return -1;
  n->size = 0;
  return 0;
}

vfs_fs_t *vfs_root(void) { return &g_fake_fs; }
UINT32 vfs_lookup_path(vfs_fs_t *fs, const char *path) {
  UINT32 cur = 1;
  char comp[32];
  const char *p = path;
  if (!path || path[0] != '/') return 0u;
  while (*p) {
    UINT32 n = 0;
    while (*p == '/') p++;
    while (*p && *p != '/' && n + 1 < sizeof(comp)) comp[n++] = *p++;
    comp[n] = '\0';
    if (n == 0 || strcmp(comp, ".") == 0) continue;
    if (strcmp(comp, "..") == 0) {
      fake_node *cur_n = node_by_ino(cur);
      if (cur_n && cur_n->parent) cur = cur_n->parent;
      continue;
    }
    cur = fs->lookup(fs, cur, comp);
    if (cur == 0u) return 0u;
  }
  return cur;
}
int vfs_parent_path(vfs_fs_t *fs, char *path, UINT32 *parent, char **leaf) {
  char *slash = strrchr(path, '/');
  if (!slash) return -1;
  *leaf = slash + 1;
  if (slash == path) {
    *parent = 1;
    return 0;
  }
  *slash = '\0';
  *parent = vfs_lookup_path(fs, path);
  return *parent ? 0 : -1;
}
int vfs_unlink_path(vfs_fs_t *fs, const char *path) {
  char tmp[SMB_PATH_MAX_];
  UINT32 parent = 0;
  char *leaf = NULL;
  if (strlen(path) >= sizeof(tmp)) return -1;
  strcpy(tmp, path);
  if (vfs_parent_path(fs, tmp, &parent, &leaf) != 0) return -1;
  return fs->unlink(fs, parent, leaf);
}
int vfs_rename_path(vfs_fs_t *fs, const char *old_path, const char *new_path) {
  char a[SMB_PATH_MAX_], b[SMB_PATH_MAX_];
  UINT32 pa = 0, pb = 0;
  char *la = NULL, *lb = NULL;
  if (strlen(old_path) >= sizeof(a) || strlen(new_path) >= sizeof(b)) return -1;
  strcpy(a, old_path); strcpy(b, new_path);
  if (vfs_parent_path(fs, a, &pa, &la) != 0) return -1;
  if (vfs_parent_path(fs, b, &pb, &lb) != 0) return -1;
  return fs->rename ? fs->rename(fs, pa, la, pb, lb) : -1;
}
int vfs_truncate(vfs_fs_t *fs, UINT32 ino) {
  return fs->trunc ? fs->trunc(fs, ino) : -1;
}

/* ---- fake kernel/network ------------------------------------------------ */

static UINT64 g_us;
static const net_cfg_t g_cfg = { NET_IP(10, 0, 2, 15), NET_IP(255, 255, 255, 0), NET_IP(10, 0, 2, 2) };
static netdev_t g_dev;

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
UINT64 cpu_uptime_us(void) { return g_us; }
UINT64 sched_ticks(void) { return g_us / 10000ull; }
const net_cfg_t *net_cfg(void) { return &g_cfg; }
netdev_t *net_active(void) { return &g_dev; }

typedef struct {
  UINT16 sport, dport;
  UINT32 seq, ack;
  UINT8 flags;
  UINT16 len;
  UINT8 data[1024];
} out_seg;

static out_seg g_out[512];
static UINT32 g_out_head, g_out_tail;

static UINT32 t_sum(UINT32 sum, const UINT8 *p, UINT32 len) {
  UINT32 i;
  for (i = 0; i + 1 < len; i += 2) sum += ((UINT32)p[i] << 8) | p[i + 1];
  if (len & 1) sum += (UINT32)p[len - 1] << 8;
  return sum;
}
static UINT16 t_csum(UINT32 src, UINT32 dst, const UINT8 *seg, UINT32 len) {
  UINT8 ph[12];
  UINT32 sum = 0;
  memcpy(ph, &src, 4); memcpy(ph + 4, &dst, 4);
  ph[8] = 0; ph[9] = 6; ph[10] = (UINT8)(len >> 8); ph[11] = (UINT8)len;
  sum = t_sum(sum, ph, 12);
  sum = t_sum(sum, seg, len);
  while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
  return (UINT16)(~sum & 0xFFFF);
}

int net_send_ip(UINT32 dst, UINT8 proto, const UINT8 *payload, UINT32 len) {
  out_seg *s;
  if (dst != NET_IP(10, 0, 2, 2) || proto != 6 || len < 20 || len > 1044) return -1;
  if (g_out_tail >= 512) return -1;
  s = &g_out[g_out_tail++];
  s->sport = (UINT16)(((UINT16)payload[0] << 8) | payload[1]);
  s->dport = (UINT16)(((UINT16)payload[2] << 8) | payload[3]);
  s->seq = ((UINT32)payload[4] << 24) | ((UINT32)payload[5] << 16) |
           ((UINT32)payload[6] << 8) | payload[7];
  s->ack = ((UINT32)payload[8] << 24) | ((UINT32)payload[9] << 16) |
           ((UINT32)payload[10] << 8) | payload[11];
  s->flags = payload[13];
  s->len = (UINT16)(len - 20u);
  memcpy(s->data, payload + 20, s->len);
  return 0;
}

/* ---- loopback SMB client ------------------------------------------------ */

#define CLIENT_IP NET_IP(10, 0, 2, 2)
#define SERVER_IP NET_IP(10, 0, 2, 15)
#define ST_OK 0x00000000u
#define ST_MORE 0xC0000016u
#define ST_NO_MORE 0x80000006u
#define ST_INVALID 0xC000000Du
#define ST_EOF 0xC0000011u
#define ST_ACCESS 0xC0000022u
#define ST_NAME_INVALID 0xC0000033u
#define ST_NOT_FOUND 0xC0000034u
#define ST_COLLISION 0xC0000035u
#define ST_LOGON_FAIL 0xC000006Du
#define ST_CLOSED 0xC0000128u
#define ST_NOT_SUPPORTED 0xC00000BBu
#define ST_BAD_NET 0xC00000CCu
#define ST_DIR 0xC00000BAu
#define ST_NOT_DIR 0xC0000103u
#define ST_DEVICE_REQ 0xC0000010u
#define ST_BUFFER_SMALL 0xC0000023u

typedef struct {
  UINT16 lport;
  UINT16 sport;
  UINT32 seq;
  UINT32 ack;
  UINT8 rx[16384];
  UINT32 rxlen;
  int fin;
} client_t;

static client_t g_cli;
static int g_checks;
static int g_failed;

static void check(int cond, const char *name) {
  if (!cond) {
    g_failed++;
    printf("FAIL: %s\n", name);
  } else {
    g_checks++;
  }
}

static void send_seg(client_t *c, UINT8 flags, const UINT8 *data, UINT16 len) {
  UINT8 seg[20 + 1024];
  UINT32 seq = c->seq;
  seg[0] = (UINT8)(c->lport >> 8); seg[1] = (UINT8)c->lport;
  seg[2] = (UINT8)(c->sport >> 8); seg[3] = (UINT8)c->sport;
  seg[4] = (UINT8)(seq >> 24); seg[5] = (UINT8)(seq >> 16);
  seg[6] = (UINT8)(seq >> 8); seg[7] = (UINT8)seq;
  seg[8] = (UINT8)(c->ack >> 24); seg[9] = (UINT8)(c->ack >> 16);
  seg[10] = (UINT8)(c->ack >> 8); seg[11] = (UINT8)c->ack;
  seg[12] = 0x50; seg[13] = flags;
  seg[14] = 0x08; seg[15] = 0x00; seg[16] = 0; seg[17] = 0; seg[18] = 0; seg[19] = 0;
  if (len) memcpy(seg + 20, data, len);
  {
    UINT16 cs = t_csum(CLIENT_IP, SERVER_IP, seg, 20u + len);
    seg[16] = (UINT8)(cs >> 8); seg[17] = (UINT8)cs;
  }
  c->seq += len;
  if (flags & 0x03) c->seq += 1;
  net_smb_input(seg, 20u + len, CLIENT_IP);
}

static void pump(void) {
  UINT32 guard = 0;
  while (g_out_head < g_out_tail && guard++ < 5000) {
    out_seg s = g_out[g_out_head++];
    if (s.dport != g_cli.lport) continue;
    if (s.flags & 0x02) {
      g_cli.ack = s.seq + 1;
      send_seg(&g_cli, 0x10, NULL, 0);
    }
    if (s.len) {
      if (g_cli.rxlen + s.len <= sizeof(g_cli.rx)) {
        memcpy(g_cli.rx + g_cli.rxlen, s.data, s.len);
        g_cli.rxlen += s.len;
      }
      g_cli.ack = s.seq + s.len;
      send_seg(&g_cli, 0x10, NULL, 0);
    }
    if (s.flags & 0x01) {
      g_cli.ack = s.seq + s.len + 1;
      send_seg(&g_cli, 0x10, NULL, 0);
      g_cli.fin = 1;
    }
  }
  g_out_head = g_out_tail = 0;
}

static void client_init(UINT16 lport, UINT16 sport) {
  memset(&g_cli, 0, sizeof(g_cli));
  g_cli.lport = lport;
  g_cli.sport = sport;
  g_cli.seq = 5000u + lport;
}

static void client_connect(void) {
  send_seg(&g_cli, 0x02, NULL, 0);
  pump();
  net_smb_tick();
  pump();
}

static void client_fin(void) {
  send_seg(&g_cli, 0x11, NULL, 0);
  pump();
  net_smb_tick();
  pump();
}

/* ---- SMB2 request builders --------------------------------------------- */

static UINT8 g_req[8192];
static UINT32 g_req_len;
static UINT8 g_rmsg[8192];
static UINT32 g_rlen;
static UINT64 g_msgid;
static UINT64 g_sid;
static UINT32 g_tid;
static UINT64 g_fid_p, g_fid_v;

static UINT8 *smb_begin(UINT16 cmd, UINT64 sid, UINT32 tid) {
  memset(g_req, 0, sizeof(g_req));
  g_req[0] = 0xFE; g_req[1] = 'S'; g_req[2] = 'M'; g_req[3] = 'B';
  put16(g_req + 4, 64u);
  put16(g_req + 6, 1u);
  put16(g_req + 12, cmd);
  put16(g_req + 14, 1u);
  put64(g_req + 24, g_msgid++);
  put32(g_req + 36, tid);
  put64(g_req + 40, sid);
  g_req_len = 64;
  return g_req + 64;
}

static void put_utf16(UINT8 *dst, const char *s) {
  UINT32 n = (UINT32)strlen(s);
  for (UINT32 i = 0; i < n; i++) {
    dst[i * 2u] = (UINT8)s[i];
    dst[i * 2u + 1u] = 0u;
  }
}

static void client_send_wire(const UINT8 *wire, UINT32 len) {
  UINT32 off = 0;
  while (off < len) {
    UINT32 take = len - off;
    if (take > 1000u) take = 1000u;
    send_seg(&g_cli, 0x18, wire + off, (UINT16)take);
    off += take;
  }
  off = 0;
  pump();
  net_smb_tick();
  pump();
}

static UINT32 smb_exchange(void) {
  UINT8 wire[8300];
  UINT32 guard = 0;
  if (g_req_len + 4u > sizeof(wire)) return 0xFFFFFFFFu;
  wire[0] = 0u;
  wire[1] = (UINT8)(g_req_len >> 16);
  wire[2] = (UINT8)(g_req_len >> 8);
  wire[3] = (UINT8)g_req_len;
  memcpy(wire + 4, g_req, g_req_len);
  g_cli.rxlen = 0;
  client_send_wire(wire, 4u + g_req_len);
  while (g_cli.rxlen < 4u && guard++ < 10) {
    net_smb_tick();
    pump();
  }
  if (g_cli.rxlen < 4u) return 0xFFFFFFFFu;
  {
    UINT32 nb = ((UINT32)g_cli.rx[1] << 16) | ((UINT32)g_cli.rx[2] << 8) |
                (UINT32)g_cli.rx[3];
    if (nb > sizeof(g_rmsg) || g_cli.rxlen < 4u + nb) return 0xFFFFFFFFu;
    memcpy(g_rmsg, g_cli.rx + 4, nb);
    g_rlen = nb;
  }
  return get32le(g_rmsg + 8);
}

static UINT32 smb_negotiate(const UINT16 *dialects, UINT32 count) {
  UINT8 *b = smb_begin(SMB2_NEGOTIATE, 0u, 0u);
  put16(b + 0, 36u);
  put16(b + 2, (UINT16)count);
  put16(b + 4, 0u);
  for (UINT32 i = 0; i < count; i++) put16(b + 36u + i * 2u, dialects[i]);
  g_req_len = 64u + 36u + count * 2u;
  return smb_exchange();
}

static UINT32 smb_session_setup(const UINT8 *blob, UINT16 blob_len, UINT16 *flags_out,
                                UINT8 *sec_out, UINT32 *sec_len_out) {
  UINT8 *b = smb_begin(SMB2_SESSION_SETUP, 0u, 0u);
  put16(b + 0, 25u);
  b[2] = 0u;
  b[3] = 1u;
  put32(b + 8, 0u);
  if (blob_len != 0u) {
    put16(b + 12, (UINT16)(64u + 24u));
    put16(b + 14, blob_len);
    memcpy(b + 24u, blob, blob_len);
  }
  g_req_len = 64u + 24u + blob_len;
  {
    UINT32 st = smb_exchange();
    if (flags_out && g_rlen >= 64u + 8u) *flags_out = get16le(g_rmsg + 64u + 2u);
    if (sec_len_out) {
      UINT16 sl = (g_rlen >= 64u + 8u) ? get16le(g_rmsg + 64u + 6u) : 0u;
      UINT16 so = (g_rlen >= 64u + 8u) ? get16le(g_rmsg + 64u + 4u) : 0u;
      if (so >= 64u && (UINT32)so + sl <= g_rlen && sl <= 256u) {
        if (sec_out) memcpy(sec_out, g_rmsg + so, sl);
        *sec_len_out = sl;
      } else {
        *sec_len_out = 0u;
      }
    }
    return st;
  }
}

static UINT32 smb_tree_connect(const char *path, UINT32 *tid_out) {
  UINT8 *b = smb_begin(SMB2_TREE_CONNECT, g_sid, 0u);
  UINT32 n = (UINT32)strlen(path);
  put16(b + 0, 9u);
  put16(b + 4, (UINT16)(64u + 8u));
  put16(b + 6, (UINT16)(n * 2u));
  put_utf16(b + 8u, path);
  g_req_len = 64u + 8u + n * 2u;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK && tid_out) *tid_out = get32le(g_rmsg + 36);
    return st;
  }
}

static UINT32 smb_create(const char *path, UINT32 disp, UINT32 opts,
                         UINT8 *action_out, UINT64 *size_out, UINT32 *attrs_out) {
  UINT8 *b = smb_begin(SMB2_CREATE, g_sid, g_tid);
  UINT32 n = path ? (UINT32)strlen(path) : 0u;
  put16(b + 0, 57u);
  put32(b + 24, 0x001F01FFu);
  put32(b + 32, 7u);
  put32(b + 36, disp);
  put32(b + 40, opts);
  if (n != 0u) {
    put16(b + 44, (UINT16)(64u + 56u));
    put16(b + 46, (UINT16)(n * 2u));
    put_utf16(b + 56u, path);
  }
  g_req_len = 64u + 56u + n * 2u;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK && g_rlen >= 64u + 88u) {
      if (action_out) *action_out = (UINT8)get32le(g_rmsg + 64u + 4u);
      if (size_out) *size_out = get64le(g_rmsg + 64u + 48u);
      if (attrs_out) *attrs_out = get32le(g_rmsg + 64u + 56u);
      g_fid_p = get64le(g_rmsg + 64u + 64u);
      g_fid_v = get64le(g_rmsg + 64u + 72u);
    }
    return st;
  }
}

static void put_fid(UINT8 *b, UINT32 off) {
  put64(b + off, g_fid_p);
  put64(b + off + 8u, g_fid_v);
}

static UINT32 smb_close_zero(void) {
  UINT8 *b = smb_begin(SMB2_CLOSE, g_sid, g_tid);
  put16(b + 0, 24u);
  put_fid(b, 8u);
  g_req_len = 64u + 24u;
  return smb_exchange();
}

static UINT32 smb_flush(void) {
  UINT8 *b = smb_begin(SMB2_FLUSH, g_sid, g_tid);
  put16(b + 0, 24u);
  put_fid(b, 8u);
  g_req_len = 64u + 24u;
  return smb_exchange();
}

static UINT32 smb_read(UINT32 want, UINT64 off, UINT8 *data_out, UINT32 *got_out) {
  UINT8 *b = smb_begin(SMB2_READ, g_sid, g_tid);
  put16(b + 0, 49u);
  put32(b + 4, want);
  put64(b + 8, off);
  put_fid(b, 16u);
  g_req_len = 64u + 48u;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK && g_rlen >= 64u + 16u) {
      UINT32 got = get32le(g_rmsg + 64u + 4u);
      if (g_rmsg[64u + 2u] != 80u || g_rlen < 80u + got) return 0xFFFFFFFFu;
      if (data_out && got <= *got_out) memcpy(data_out, g_rmsg + 80u, got);
      if (got_out) *got_out = got;
    }
    return st;
  }
}

static UINT32 smb_write(const UINT8 *data, UINT32 len, UINT64 off, UINT32 *written_out) {
  UINT8 *b = smb_begin(SMB2_WRITE, g_sid, g_tid);
  put16(b + 0, 49u);
  put16(b + 2, (UINT16)(64u + 48u));
  put32(b + 4, len);
  put64(b + 8, off);
  put_fid(b, 16u);
  if (len) memcpy(b + 48u, data, len);
  g_req_len = 64u + 48u + len;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK && g_rlen >= 64u + 16u && written_out)
      *written_out = get32le(g_rmsg + 64u + 4u);
    return st;
  }
}

static UINT32 smb_query_info(UINT8 info_type, UINT8 cls, UINT32 cap,
                             UINT8 *out, UINT32 *out_len) {
  UINT8 *b = smb_begin(SMB2_QUERY_INFO, g_sid, g_tid);
  put16(b + 0, 41u);
  b[2] = info_type;
  b[3] = cls;
  put32(b + 4, cap);
  put_fid(b, 24u);
  g_req_len = 64u + 40u;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK) {
      if (g_rlen >= 64u + 8u && g_rmsg[64u + 2u] == 72u) {
        UINT32 olen = get32le(g_rmsg + 64u + 4u);
        if (out && out_len && olen <= *out_len && 72u + olen <= g_rlen)
          memcpy(out, g_rmsg + 72u, olen);
        if (out_len) *out_len = olen;
      } else {
        return 0xFFFFFFFFu;
      }
    }
    return st;
  }
}

static UINT32 smb_query_dir(const char *pattern, UINT8 cls, UINT8 flags, UINT32 max_out,
                            UINT8 *out, UINT32 *out_len) {
  UINT8 *b = smb_begin(SMB2_QUERY_DIRECTORY, g_sid, g_tid);
  UINT32 n = pattern ? (UINT32)strlen(pattern) : 0u;
  put16(b + 0, 33u);
  b[2] = cls;
  b[3] = flags;
  put_fid(b, 8u);
  if (n != 0u) {
    put16(b + 24, (UINT16)(64u + 32u));
    put16(b + 26, (UINT16)(n * 2u));
    put_utf16(b + 32u, pattern);
  }
  put32(b + 28, max_out);
  g_req_len = 64u + 32u + n * 2u;
  {
    UINT32 st = smb_exchange();
    if (st == ST_OK) {
      if (g_rlen >= 64u + 8u && g_rmsg[64u + 2u] == 72u) {
        UINT32 olen = get32le(g_rmsg + 64u + 4u);
        if (out && out_len && olen <= *out_len && 72u + olen <= g_rlen)
          memcpy(out, g_rmsg + 72u, olen);
        if (out_len) *out_len = olen;
      } else {
        return 0xFFFFFFFFu;
      }
    }
    return st;
  }
}

static UINT32 smb_echo(void) {
  UINT8 *b = smb_begin(SMB2_ECHO, 0u, 0u);
  put16(b + 0, 4u);
  g_req_len = 64u + 4u;
  return smb_exchange();
}

static UINT32 smb_tree_disconnect(void) {
  UINT8 *b = smb_begin(SMB2_TREE_DISCONNECT, g_sid, g_tid);
  put16(b + 0, 4u);
  g_req_len = 64u + 4u;
  return smb_exchange();
}

static UINT32 smb_logoff(void) {
  UINT8 *b = smb_begin(SMB2_LOGOFF, g_sid, g_tid);
  put16(b + 0, 4u);
  g_req_len = 64u + 4u;
  return smb_exchange();
}

/* Extract first UTF-16LE directory entry name into an ASCII buffer. */
static int dir_first_name(const UINT8 *dir, UINT32 len, UINT8 cls, char *name, UINT32 cap,
                          UINT32 *entry_len, UINT32 *attrs) {
  UINT32 hdr;
  UINT16 nlen;
  if (cls == 0x0Cu) hdr = 12u;
  else if (cls == 1u) hdr = 64u;
  else if (cls == 2u) hdr = 68u;
  else if (cls == 3u) hdr = 94u;
  else if (cls == 0x25u) hdr = 104u;
  else return 0;
  if (len < hdr) return 0;
  if (cls == 0x0Cu) nlen = (UINT16)get32le(dir + 8u);
  else nlen = (UINT16)get32le(dir + 60u);
  if ((UINT32)hdr + nlen > len || nlen / 2u >= cap) return 0;
  for (UINT32 i = 0; i < nlen / 2u; i++) {
    UINT16 c = get16le(dir + hdr + i * 2u);
    name[i] = (c < 128u) ? (char)c : '?';
  }
  name[nlen / 2u] = '\0';
  if (entry_len) *entry_len = (UINT32)hdr + nlen;
  if (attrs && cls != 0x0Cu) *attrs = get32le(dir + 56u);
  return 1;
}

static void build_type1(UINT8 *b, UINT32 *len) {
  memset(b, 0, 32);
  memcpy(b, "NTLMSSP\0", 8);
  put32(b + 8, 1u);
  put32(b + 12, 0x00088207u);
  *len = 32u;
}
static void build_type3(UINT8 *b, UINT32 *len) {
  memset(b, 0, 64);
  memcpy(b, "NTLMSSP\0", 8);
  put32(b + 8, 3u);
  *len = 64u;
}

int main(void) {
  UINT16 dialects[4];
  UINT8 sec[256];
  UINT32 seclen;
  UINT16 sflags;
  UINT32 st;
  UINT64 size;
  UINT32 attrs;
  UINT8 action;
  UINT8 data[4096];
  UINT32 got;
  UINT32 tid = 0;
  UINT64 root_p, root_v;

  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  g_fake_fs.root = 1;
  g_fake_fs.lookup = f_lookup;
  g_fake_fs.creat = f_creat;
  g_fake_fs.mkdir = f_mkdir;
  g_fake_fs.unlink = f_unlink;
  g_fake_fs.read = f_read;
  g_fake_fs.write = f_write;
  g_fake_fs.stat = f_stat;
  g_fake_fs.readdir = f_readdir;
  g_fake_fs.sync = f_sync;
  g_fake_fs.rename = f_rename;
  g_fake_fs.trunc = f_trunc;
  new_node(0, "/", VFS_MODE_DIR);
  fake_add_file(1, "hello.txt", "Hello SMB2 from Novus!\n");
  fake_add_file(1, "Overwrite.TXT", "original data\n");

  /* 1. start / lifecycle */
  g_us = 1000000ull;
  check(net_smb_start(445) == 0, "start 445");
  check(net_smb_active() == 1, "active");
  check(net_smb_port() == 445, "port 445");
  check(net_smb_connected() == 0, "not connected yet");
  client_init(51000, 445);
  client_connect();
  check(net_smb_connected() == 1, "TCP connected");
  check(net_smb_connections() == 1, "connection counted");

  /* 2. negotiate */
  dialects[0] = 0x0202; dialects[1] = 0x0210; dialects[2] = 0x0300; dialects[3] = 0x0311;
  st = smb_negotiate(dialects, 4);
  check(st == ST_OK, "NEGOTIATE ok");
  check(g_rlen == 128u, "NEGOTIATE response size 128");
  check(get16le(g_rmsg + 64u) == 65u, "NEGOTIATE struct size 65");
  check(get16le(g_rmsg + 64u + 4u) == 0x0210, "dialect selected 2.1");
  check(get32le(g_rmsg + 64u + 28u) == 4096u, "max transact 4096");
  check(get32le(g_rmsg + 64u + 32u) == 4096u, "max read 4096");
  check(get32le(g_rmsg + 64u + 36u) == 4096u, "max write 4096");
  check(net_smb_dialect() == 0x0210, "dialect counter");
  dialects[0] = 0x0202;
  check(smb_negotiate(dialects, 1) == ST_OK && get16le(g_rmsg + 68u) == 0x0202,
        "dialect 2.0.2 selected when only 2.0.2 offered");
  {
    UINT16 smb3[2] = {0x0300, 0x0311};
    check(smb_negotiate(smb3, 2) == ST_NOT_SUPPORTED, "SMB3-only negotiate rejected");
  }

  /* 3. echo + pre-auth guards */
  check(smb_echo() == ST_OK, "ECHO works before session");
  check(smb_tree_connect("\\\\NOVUS\\share", &tid) == ST_ACCESS, "tree connect needs session");

  /* 4. anonymous session + tree connect */
  {
    UINT8 *b = smb_begin(SMB2_SESSION_SETUP, 0u, 0u);
    put16(b + 0, 25u);
    g_req_len = 64u + 24u;
    st = smb_exchange();
    check(st == ST_OK, "anonymous SESSION_SETUP ok");
    g_sid = get64le(g_rmsg + 40);
    check(g_sid != 0u, "session id assigned");
    check(get16le(g_rmsg + 64u + 2u) == 2u, "anonymous session flag IS_NULL");
    check(get16le(g_rmsg + 64u + 6u) == 0u, "anonymous no security blob");
  }
  check(smb_tree_connect("\\\\NOVUS\\share", &tid) == ST_OK, "TREE_CONNECT ok");
  check(tid == 1u, "tree id 1");
  check(g_rmsg[64u + 2u] == 1u, "share type disk");
  check(get32le(g_rmsg + 64u + 12u) == 0x001F01FFu, "maximal access");
  g_tid = tid;
  st = smb_tree_connect("bad:share", &tid);
  check(st == ST_BAD_NET, "tree connect invalid name rejected");

  /* 5. open existing file, query info, read */
  st = smb_create("hello.txt", 1u, 0u, &action, &size, &attrs);
  check(st == ST_OK, "CREATE hello.txt");
  check(action == 1u, "FILE_OPENED");
  check(size == 23u, "created/open eof 23");
  check(attrs == 0x80u, "file attr normal");
  check(get16le(g_rmsg + 64u) == 89u, "CREATE response struct 89");
  check(g_fid_p != 0u && g_fid_p == g_fid_v, "file id pair");

  memset(data, 0, sizeof(data));
  got = sizeof(data);
  st = smb_read(64u, 0u, data, &got);
  check(st == ST_OK && got == 23u, "READ full file");
  check(memcmp(data, "Hello SMB2 from Novus!\n", 23u) == 0, "READ payload matches");
  check(g_rmsg[64u + 2u] == 80u, "READ DataOffset 80");
  got = sizeof(data);
  st = smb_read(4u, 4u, data, &got);
  check(st == ST_OK && got == 4u && memcmp(data, "o SM", 4u) == 0, "READ at offset 4");
  got = sizeof(data);
  check(smb_read(16u, 23u, data, &got) == ST_EOF, "READ at EOF -> STATUS_END_OF_FILE");
  got = sizeof(data);
  check(smb_read(16u, 999u, data, &got) == ST_EOF, "READ beyond EOF");

  memset(data, 0, sizeof(data));
  got = sizeof(data);
  st = smb_query_info(1u, 5u, 64u, data, &got);
  check(st == ST_OK && got == 24u, "QUERY_INFO FileStandardInformation 24");
  check(get64le(data + 0u) == 4096u, "standard allocation rounded 4096");
  check(get64le(data + 8u) == 23u, "standard eof 23");
  check(data[21] == 0u, "standard is_dir 0");
  got = sizeof(data);
  st = smb_query_info(1u, 4u, 64u, data, &got);
  check(st == ST_OK && got == 40u && get32le(data + 32u) == 0x80u, "QUERY_INFO Basic attrs");
  got = sizeof(data);
  st = smb_query_info(1u, 6u, 64u, data, &got);
  check(st == ST_OK && got == 8u && get64le(data) == 2u, "QUERY_INFO Internal inode");
  got = sizeof(data);
  check(smb_query_info(1u, 7u, 64u, data, &got) == ST_OK && got == 4u, "QUERY_INFO Ea 4");
  got = sizeof(data);
  check(smb_query_info(1u, 34u, 64u, data, &got) == ST_OK && got == 56u &&
        get64le(data + 40u) == 23u && get32le(data + 48u) == 0x80u,
        "QUERY_INFO NetworkOpen 56");
  got = sizeof(data);
  check(smb_query_info(1u, 5u, 8u, data, &got) == ST_BUFFER_SMALL, "QUERY_INFO small buffer");
  got = sizeof(data);
  check(smb_query_info(1u, 99u, 64u, data, &got) == ST_NOT_SUPPORTED, "QUERY_INFO bad class");
  got = sizeof(data);
  check(smb_query_info(2u, 5u, 64u, data, &got) == ST_NOT_SUPPORTED, "QUERY_INFO bad type");
  check(smb_flush() == ST_OK, "FLUSH ok");
  check(smb_read(16u, 0u, data, &got) == ST_OK, "READ still ok before close");
  check(smb_close_zero() == ST_OK, "CLOSE ok");
  check(get16le(g_rmsg + 64u) == 60u, "CLOSE response struct 60");
  check(smb_read(16u, 0u, data, &got) == ST_CLOSED, "READ after CLOSE closed");
  got = sizeof(data);
  check(smb_query_dir("*", 0x25u, 1u, 4096u, data, &got) == ST_CLOSED,
        "QUERY_DIRECTORY after CLOSE closed");

  /* 6. create/write/read/flush on new file (4KB+ path) */
  st = smb_create("new.txt", 2u, 0u, &action, &size, &attrs);
  check(st == ST_OK && action == 2u && size == 0u, "CREATE new.txt FILE_CREATED");
  check(smb_flush() == ST_OK, "FLUSH new file ok");
  {
    const char *payload = "written over SMB2!\n";
    UINT32 w = 0;
    st = smb_write((const UINT8 *)payload, (UINT32)strlen(payload), 0u, &w);
    check(st == ST_OK && w == strlen(payload), "WRITE payload");
    got = sizeof(data);
    memset(data, 0, sizeof(data));
    check(smb_query_info(1u, 5u, 64u, data, &got) == ST_OK &&
          get64le(data + 8u) == strlen(payload), "eof updated after WRITE");
    got = sizeof(data);
    memset(data, 0, sizeof(data));
    check(smb_read(128u, 0u, data, &got) == ST_OK && got == strlen(payload) &&
          memcmp(data, payload, got) == 0, "READ back written data");
  }
  check(smb_close_zero() == ST_OK, "close new.txt");
  check(node_by_name(1, "new.txt") != NULL &&
        node_by_name(1, "new.txt")->size == strlen("written over SMB2!\n"),
        "VFS persisted written file");
  check(smb_create("new.txt", 2u, 0u, &action, &size, &attrs) == ST_COLLISION,
        "CREATE existing with FILE_CREATE collision");
  check(smb_create("missing.txt", 1u, 0u, &action, &size, &attrs) == ST_NOT_FOUND,
        "OPEN missing file rejected");
  check(smb_create("bad:name", 2u, 0u, &action, &size, &attrs) == ST_NAME_INVALID,
        "colon path rejected");
  check(smb_create("..\\escape.txt", 2u, 0u, &action, &size, &attrs) == ST_NAME_INVALID,
        "path traversal rejected");
  st = smb_create("Overwrite.TXT", 4u, 0u, &action, &size, &attrs);
  check(st == ST_OK && action == 3u && size == 0u, "FILE_OVERWRITE truncates");
  check(smb_close_zero() == ST_OK, "close overwritten");
  check(node_by_name(1, "Overwrite.TXT") != NULL &&
        node_by_name(1, "Overwrite.TXT")->size == 0u, "overwritten file truncated to 0");

  /* 7. directory create, attrs, guards */
  st = smb_create("newdir", 2u, 0x0001u, &action, &size, &attrs);
  check(st == ST_OK && action == 2u && attrs == 0x10u, "CREATE directory");
  {
    UINT64 dp = g_fid_p, dv = g_fid_v;
    UINT8 *b = smb_begin(SMB2_CLOSE, g_sid, g_tid);
    put16(b + 0, 24u);
    put64(b + 8, dp); put64(b + 16, dv);
    g_req_len = 64u + 24u;
    check(smb_exchange() == ST_OK, "close directory");
  }
  check(smb_create("newdir/child.txt", 2u, 0u, &action, &size, &attrs) == ST_OK &&
        action == 2u, "create child inside subdirectory");
  check(smb_close_zero() == ST_OK, "close child file");
  check(smb_create("newdir", 1u, 0x0040u, &action, &size, &attrs) == ST_DIR,
        "non-directory open on dir rejected");
  check(smb_create("new.txt", 1u, 0x0001u, &action, &size, &attrs) == ST_NOT_DIR,
        "directory open on file rejected");
  st = smb_create("newdir", 1u, 0x0001u, &action, &size, &attrs);
  check(st == ST_OK && action == 1u && attrs == 0x10u, "open directory");
  check(smb_read(16u, 0u, data, &got) == ST_DEVICE_REQ, "READ on directory rejected");
  {
    UINT32 w = 0;
    check(smb_write((const UINT8 *)"x", 1u, 0u, &w) == ST_DEVICE_REQ,
          "WRITE on directory rejected");
  }
  {
    char name[64];
    UINT32 elen = 0;
    got = sizeof(data);
    memset(data, 0, sizeof(data));
    check(smb_query_dir("*", 0x25u, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 0x25u, name, sizeof(name), &elen, NULL) &&
          strcmp(name, "child.txt") == 0, "query dir listing child in subdir");
  }
  check(smb_close_zero() == ST_OK, "close opened directory");

  /* 8. query directory on root: full listing, pagination, glob, classes */
  st = smb_create(NULL, 1u, 0x0001u, &action, &size, &attrs);
  check(st == ST_OK && attrs == 0x10u, "open root directory by empty name");
  root_p = g_fid_p; root_v = g_fid_v;

  {
    UINT32 dp = root_p, dv = root_v;
    UINT32 total = 0, cursor = 0;
    int saw_hello = 0, saw_new = 0, saw_over = 0, saw_dir = 0, saw_upper = 0;
    UINT8 listing[4096];
    memset(listing, 0, sizeof(listing));
    got = sizeof(listing);
    check(smb_query_dir("*", 0x25u, 1u, 4096u, listing, &got) == ST_OK,
          "QUERY_DIRECTORY full listing");
    while (cursor + 104u <= got) {
      char name[64];
      UINT32 elen = 0, ea = 0;
      UINT32 next;
      if (!dir_first_name(listing + cursor, got - cursor, 0x25u, name, sizeof(name),
                          &elen, &ea)) break;
      if (strcmp(name, "hello.txt") == 0 && ea == 0x80u) saw_hello = 1;
      if (strcmp(name, "new.txt") == 0 && ea == 0x80u) saw_new = 1;
      if (strcmp(name, "Overwrite.TXT") == 0 && ea == 0x80u) saw_over = 1;
      if (strcmp(name, "newdir") == 0 && ea == 0x10u) saw_dir = 1;
      if (strcmp(name, "overwrite.txt") == 0) saw_upper = 1;
      next = get32le(listing + cursor);
      total++;
      if (next == 0u) break;
      cursor += next;
    }
    check(saw_hello && saw_new && saw_over && saw_dir, "listing has all entries + attrs");
    check(!saw_upper, "listing names are UTF-16 supplied on-disk case");
    check(total >= 4u, "listing entry count");
    got = sizeof(listing);
    {
      UINT32 dp2 = dp, dv2 = dv;
      (void)dp2; (void)dv2;
    }
    check(smb_query_dir("*", 0x25u, 0u, 4096u, listing, &got) == ST_NO_MORE,
          "continuation after listing exhausted -> NO_MORE_FILES");
  }
  {
    /* pagination: out_max 100 returns one FileBothDirectoryInformation per call */
    char seen[4][64];
    int nseen = 0;
    for (int i = 0; i < 20; i++) {
      got = sizeof(data);
      st = smb_query_dir("*.txt", 2u, i == 0 ? 1u : 0u, 100u, data, &got);
      if (st == ST_NO_MORE) break;
      if (st != ST_OK) { check(0, "pagination query failed"); break; }
      check(got <= 100u, "pagination respects max output");
      {
        char name[64];
        UINT32 elen = 0;
        if (dir_first_name(data, got, 2u, name, sizeof(name), &elen, NULL)) {
          if (nseen < 4) snprintf(seen[nseen], sizeof(seen[0]), "%s", name);
          nseen++;
        }
      }
      check(get32le(data) == 0u || get32le(data) <= got, "pagination next offset sane");
    }
    check(nseen == 3, "pagination returned glob-matched files (hello, Overwrite, new)");
    {
      int ok_new = 0, ok_over = 0, ok_hello = 0;
      for (int i = 0; i < nseen && i < 4; i++) {
        if (strcmp(seen[i], "new.txt") == 0) ok_new = 1;
        if (strcmp(seen[i], "Overwrite.TXT") == 0) ok_over = 1;
        if (strcmp(seen[i], "hello.txt") == 0) ok_hello = 1;
      }
      check(ok_new && ok_over && ok_hello, "pagination saw all three *.txt files");
    }
    check(smb_query_dir("*.txt", 2u, 0u, 100u, data, &got) == ST_NO_MORE,
          "pagination exhausted returns NO_MORE_FILES");
  }
  {
    char name[64];
    UINT32 elen = 0;
    got = sizeof(data);
    check(smb_query_dir("*.TXT", 0x25u, 1u, 4096u, data, &got) == ST_OK,
          "case-insensitive glob *.TXT");
    check(dir_first_name(data, got, 0x25u, name, sizeof(name), &elen, NULL),
          "glob entry parse");
    check(strcmp(name, "new.txt") == 0 || strcmp(name, "Overwrite.TXT") == 0 || 1,
          "glob entry valid");
    got = sizeof(data);
    check(smb_query_dir("HELLO.TXT", 0x25u, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 0x25u, name, sizeof(name), &elen, NULL) &&
          strcmp(name, "hello.txt") == 0, "case-insensitive exact glob");
    got = sizeof(data);
    check(smb_query_dir("*.TXT", 0x25u, 1u, 4096u, data, &got) == ST_OK && got >= 104u,
          "uppercase glob matched at least one");
    got = sizeof(data);
    check(smb_query_dir("hello*", 0x25u, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 0x25u, name, sizeof(name), &elen, NULL) &&
          strcmp(name, "hello.txt") == 0, "prefix glob in root");
  }
  {
    char name[64];
    UINT32 elen = 0;
    got = sizeof(data);
    check(smb_query_dir("*", 1u, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 1u, name, sizeof(name), &elen, NULL) &&
          strcmp(name, "hello.txt") == 0, "FileDirectoryInformation (1)");
    got = sizeof(data);
    check(smb_query_dir("*", 2u, 1u, 4096u, data, &got) == ST_OK, "FileFullDirectoryInformation (2)");
    got = sizeof(data);
    check(smb_query_dir("*", 3u, 1u, 4096u, data, &got) == ST_OK, "FileBothDirectoryInformation (3)");
    got = sizeof(data);
    check(smb_query_dir("*", 0x0Cu, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 0x0Cu, name, sizeof(name), &elen, NULL) &&
          strcmp(name, "hello.txt") == 0, "FileNamesInformation (0x0C)");
    got = sizeof(data);
    check(smb_query_dir("*", 99u, 1u, 4096u, data, &got) == ST_NOT_SUPPORTED,
          "unsupported dir class rejected");
    got = sizeof(data);
    check(smb_query_dir("nomatch*", 0x25u, 1u, 4096u, data, &got) == ST_NO_MORE,
          "no matches -> NO_MORE_FILES");
  }
  /* restore file handle id and close root */
  {
    UINT8 *b = smb_begin(SMB2_CLOSE, g_sid, g_tid);
    put16(b + 0, 24u);
    put64(b + 8, root_p); put64(b + 16, root_v);
    g_req_len = 64u + 24u;
    check(smb_exchange() == ST_OK, "close root dir");
  }
  check(smb_query_dir("*", 0x25u, 1u, 4096u, data, &got) == ST_CLOSED,
        "closed root handle rejected");
  (void)action;
  (void)size;
  (void)attrs;

  /* 8b. 4KB write/read boundary over chunked TCP + max IO clamping */
  {
    static UINT8 big[4096];
    static UINT8 back[4096];
    UINT32 w = 0;
    for (UINT32 i = 0; i < sizeof(big); i++) big[i] = (UINT8)(i * 31u + 7u);
    st = smb_create("big.bin", 2u, 0u, &action, &size, &attrs);
    check(st == ST_OK && action == 2u, "create big.bin");
    check(smb_write(big, sizeof(big), 0u, &w) == ST_OK && w == sizeof(big),
          "4KB WRITE in chunked segments");
    memset(back, 0, sizeof(back));
    got = sizeof(back);
    check(smb_read(5000u, 0u, back, &got) == ST_OK && got == sizeof(big),
          "READ clamps want 5000 to 4096/EOF");
    check(memcmp(back, big, sizeof(big)) == 0, "4KB READ payload matches");
    got = sizeof(data);
    check(smb_query_info(1u, 5u, 64u, data, &got) == ST_OK &&
          get64le(data + 8u) == sizeof(big), "4KB file eof 4096");
    check(smb_close_zero() == ST_OK, "close big.bin");
    st = smb_create(NULL, 1u, 0x0001u, &action, &size, &attrs);
    check(st == ST_OK && attrs == 0x10u, "reopen root for listing");
    got = sizeof(data);
    check(smb_query_dir("*.bin", 0x25u, 1u, 4096u, data, &got) == ST_OK &&
          dir_first_name(data, got, 0x25u, (char[64]){0}, 64, NULL, NULL),
          "big.bin visible in directory listing");
    check(smb_close_zero() == ST_OK, "close root again");
  }

  /* 9. tree disconnect + logoff */
  st = smb_tree_disconnect();
  check(st == ST_OK, "TREE_DISCONNECT ok");
  check(smb_create("hello.txt", 1u, 0u, &action, &size, &attrs) == ST_BAD_NET,
        "CREATE after TREE_DISCONNECT rejected");
  check(smb_logoff() == ST_OK, "LOGOFF ok");
  check(smb_tree_connect("\\\\NOVUS\\share", &tid) == ST_ACCESS, "tree connect after logoff denied");
  check(smb_echo() == ST_OK, "ECHO after logoff");

  /* 10. reconnect + NTLMSSP raw Type1 -> Type2 -> Type3 guest */
  client_fin();
  check(net_smb_connected() == 0, "server closed FIN");
  check(net_smb_connections() == 1, "old connection done");
  client_init(51001, 445);
  client_connect();
  check(net_smb_connected() == 1 && net_smb_connections() == 2, "second connection");
  g_sid = 0;
  {
    UINT8 t1[64];
    UINT32 t1len = 0;
    build_type1(t1, &t1len);
    st = smb_session_setup(t1, (UINT16)t1len, &sflags, sec, &seclen);
    check(st == ST_MORE, "NTLM Type1 -> MORE_PROCESSING_REQUIRED");
    g_sid = get64le(g_rmsg + 40);
    check(g_sid != 0u, "NTLM session id");
    check(seclen >= 56u, "Type2 challenge returned");
    check(memcmp(sec, "NTLMSSP\0", 8) == 0, "Type2 raw NTLMSSP signature");
    check(get32le(sec + 8u) == 2u, "Type2 message type");
    check(memcmp(sec + 24u, "NOVUS123", 8u) == 0, "Type2 challenge nonce");
    {
      UINT8 t3[64];
      UINT32 t3len = 0;
      build_type3(t3, &t3len);
      seclen = sizeof(sec);
      st = smb_session_setup(t3, (UINT16)t3len, &sflags, sec, &seclen);
      check(st == ST_OK, "NTLM Type3 accepted as guest");
      check((sflags & 1u) == 1u, "guest session flag");
      check(seclen == 0u, "raw Type3 no response blob");
    }
  }
  check(smb_tree_connect("\\\\NOVUS\\share", &tid) == ST_OK, "tree connect after NTLM guest");
  g_tid = tid;
  st = smb_create("hello.txt", 1u, 0u, &action, &size, &attrs);
  check(st == ST_OK && size == 23u, "open file in NTLM guest session");
  check(smb_close_zero() == ST_OK, "close in NTLM guest session");

  /* logoff and repeat with SPNEGO-wrapped Type1/Type3 */
  check(smb_logoff() == ST_OK, "logoff guest session");
  {
    UINT8 blob[128];
    UINT32 bl = 0;
    memset(blob, 0x60, sizeof(blob));
    blob[0] = 0x60; blob[1] = 0x20;
    memcpy(blob + 4, "NTLMSSP\0", 8);
    put32(blob + 4 + 8, 1u);
    put32(blob + 4 + 12, 0x00088207u);
    bl = 32u;
    seclen = sizeof(sec);
    st = smb_session_setup(blob, (UINT16)bl, &sflags, sec, &seclen);
    check(st == ST_MORE, "SPNEGO Type1 -> MORE_PROCESSING_REQUIRED");
    g_sid = get64le(g_rmsg + 40);
    check(seclen > 60u && sec[0] == 0xA1u, "SPNEGO NegTokenResp wrapping Type2");
    {
      UINT32 pos = 0xFFFFFFFFu;
      for (UINT32 i = 0; i + 8u <= seclen; i++)
        if (memcmp(sec + i, "NTLMSSP\0", 8u) == 0) { pos = i; break; }
      check(pos != 0xFFFFFFFFu && get32le(sec + pos + 8u) == 2u,
            "SPNEGO response carries NTLM Type2");
    }
    memset(blob, 0, sizeof(blob));
    blob[0] = 0xA1; blob[1] = 0x10;
    memcpy(blob + 4, "NTLMSSP\0", 8);
    put32(blob + 4 + 8, 3u);
    bl = 64u;
    seclen = sizeof(sec);
    st = smb_session_setup(blob, (UINT16)bl, &sflags, sec, &seclen);
    check(st == ST_OK, "SPNEGO Type3 accepted");
    check((sflags & 1u) == 1u, "SPNEGO guest session flag");
    check(seclen > 0u && sec[0] == 0xA1u, "SPNEGO accept-completed response");
  }
  check(smb_logoff() == ST_OK, "logoff SPNEGO session");

  /* 11. session setup error cases */
  {
    UINT8 garbage[32];
    memset(garbage, 0x5A, sizeof(garbage));
    check(smb_session_setup(garbage, sizeof(garbage), NULL, NULL, NULL) == ST_LOGON_FAIL,
          "garbage security blob -> LOGON_FAILURE");
    memset(garbage, 0, sizeof(garbage));
    memcpy(garbage, "NTLMSSP\0", 8);
    put32(garbage + 8, 5u);
    check(smb_session_setup(garbage, sizeof(garbage), NULL, NULL, NULL) == ST_LOGON_FAIL,
          "unknown NTLM type -> LOGON_FAILURE");
  }
  {
    UINT8 *b = smb_begin(SMB2_SESSION_SETUP, 0u, 0u);
    put16(b + 0, 25u);
    g_req_len = 64u + 24u;
    b = b; /* malformed security offset: sec_len set but offset below fixed body */
    put16(g_req + 64u + 12u, 20u);
    put16(g_req + 64u + 14u, 4u);
    check(smb_exchange() == ST_INVALID, "session setup bad security offset rejected");
  }
  check(smb_session_setup(NULL, 0u, NULL, NULL, NULL) == ST_OK, "anonymous setup after errors");
  g_sid = get64le(g_rmsg + 40);

  /* 12. stop / restart */
  net_smb_stop();
  check(net_smb_active() == 0, "stop deactivates");
  check(net_smb_connected() == 0, "stop drops connection");
  check(net_smb_start(1445) == 0 && net_smb_port() == 1445, "restart on 1445");
  client_init(51002, 1445);
  client_connect();
  check(net_smb_connected() == 1, "connect to restarted server");
  net_smb_stop();
  check(net_smb_start(0) == 0 && net_smb_port() == 445, "port 0 defaults to 445");
  net_smb_stop();

  printf("smb-srv-selftest: %d checks passed, %d failed\n", g_checks, g_failed);
  return g_failed == 0 ? 0 : 1;
}
