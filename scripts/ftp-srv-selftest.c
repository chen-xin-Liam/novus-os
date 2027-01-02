/* Host regression for the built-in FTP server (drivers/net/net_ftp.c).
 *
 * Drives the real server over a loopback TCP harness: handshake, anonymous
 * login, PASV, RETR, STOR, LIST, directory commands, rename/delete and QUIT.
 * The file system is an in-memory VFS stub with a real hello.txt file.
 */

#include <stdio.h>
#include <string.h>

#include "../drivers/net/net_ftp.c"

/* ---- fake VFS ----------------------------------------------------------- */

typedef struct {
  int used;
  UINT32 ino;
  UINT32 parent;
  char name[32];
  UINT16 mode;
  UINT32 size;
  UINT8 data[256];
} fake_node;

static fake_node g_nodes[16];
static UINT32 g_next_ino = 1;
static vfs_fs_t g_fake_fs;

static fake_node *node_by_ino(UINT32 ino) {
  for (int i = 0; i < 16; i++) if (g_nodes[i].used && g_nodes[i].ino == ino) return &g_nodes[i];
  return NULL;
}
static fake_node *node_by_name(UINT32 parent, const char *name) {
  for (int i = 0; i < 16; i++)
    if (g_nodes[i].used && g_nodes[i].parent == parent && strcmp(g_nodes[i].name, name) == 0)
      return &g_nodes[i];
  return NULL;
}
static fake_node *new_node(UINT32 parent, const char *name, UINT16 mode) {
  for (int i = 0; i < 16; i++) {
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
  for (int i = 0; i < 16; i++) {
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
  char tmp[FTP_PATH_MAX_];
  UINT32 parent = 0;
  char *leaf = NULL;
  if (strlen(path) >= sizeof(tmp)) return -1;
  strcpy(tmp, path);
  if (vfs_parent_path(fs, tmp, &parent, &leaf) != 0) return -1;
  return fs->unlink(fs, parent, leaf);
}
int vfs_rename_path(vfs_fs_t *fs, const char *old_path, const char *new_path) {
  char a[FTP_PATH_MAX_], b[FTP_PATH_MAX_];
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

/* ---- fake kernel/network ------------------------------------------------- */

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

static out_seg g_out[256];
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
  if (g_out_tail >= 256) return -1;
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

/* ---- loopback FTP client ------------------------------------------------ */

#define CLIENT_IP NET_IP(10, 0, 2, 2)
#define SERVER_IP NET_IP(10, 0, 2, 15)

typedef struct {
  UINT16 lport;
  UINT16 sport;
  UINT32 seq;
  UINT32 ack;
  UINT8 rx[8192];
  UINT32 rxlen;
  int fin;
} client_t;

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

static void send_raw(client_t *c, UINT8 flags, const UINT8 *data, UINT16 len) {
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
  if (flags & 0x03) c->seq += 1; /* SYN/FIN consume one sequence number */
  net_ftp_input(seg, 20u + len, CLIENT_IP);
}

static client_t g_ctrl_cli;
static client_t g_data_cli;

static client_t *find_client(UINT16 lport) {
  if (g_ctrl_cli.lport == lport) return &g_ctrl_cli;
  if (g_data_cli.lport == lport) return &g_data_cli;
  return NULL;
}

static void pump(void) {
  UINT32 guard = 0;
  while (g_out_head < g_out_tail && guard++ < 5000) {
    out_seg s = g_out[g_out_head++];
    client_t *c = find_client(s.dport);
    if (!c) continue;
    if (s.flags & 0x02) { /* SYN */
      c->ack = s.seq + 1;
      send_raw(c, 0x10, NULL, 0);
    }
    if (s.len) {
      if (c->rxlen + s.len <= sizeof(c->rx)) {
        memcpy(c->rx + c->rxlen, s.data, s.len);
        c->rxlen += s.len;
      }
      c->ack = s.seq + s.len;
      send_raw(c, 0x10, NULL, 0);
    }
    if (s.flags & 0x01) { /* FIN */
      c->ack = s.seq + s.len + 1;
      send_raw(c, 0x10, NULL, 0);
      c->fin = 1;
    }
  }
  g_out_head = g_out_tail = 0;
}

static void client_init(client_t *c, UINT16 lport, UINT16 sport) {
  memset(c, 0, sizeof(*c));
  c->lport = lport;
  c->sport = sport;
  c->seq = 1000u + lport;
}

static void client_connect(client_t *c) {
  send_raw(c, 0x02, NULL, 0); /* SYN */
  pump();                     /* SYN-ACK -> ACK; server handshake complete */
  net_ftp_tick();
  pump();
}

static int rx_contains(client_t *c, const char *needle) {
  c->rx[c->rxlen] = '\0';
  return strstr((const char *)c->rx, needle) != NULL;
}

static void client_clear(client_t *c) { c->rxlen = 0; c->rx[0] = '\0'; }

static void client_cmd(client_t *c, const char *cmd) {
  send_raw(c, 0x18, (const UINT8 *)cmd, (UINT16)strlen(cmd));
  pump();
  net_ftp_tick();
  pump();
}

static int parse_pasv_port(client_t *c) {
  char *p;
  int a, b, cc, d, e, f;
  c->rx[c->rxlen] = '\0';
  p = strstr((const char *)c->rx, "227 Entering Passive Mode (");
  if (!p) return 0;
  p += strlen("227 Entering Passive Mode (");
  if (sscanf(p, "%d,%d,%d,%d,%d,%d", &a, &b, &cc, &d, &e, &f) != 6) return 0;
  return e * 256 + f;
}

static void connect_data(UINT16 dport, UINT16 lport) {
  client_init(&g_data_cli, lport, dport);
  send_raw(&g_data_cli, 0x02, NULL, 0);
  pump();
}

int main(void) {
  fake_node *root, *hello;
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
  root = new_node(0, "/", VFS_MODE_DIR);
  (void)root;
  hello = fake_add_file(1, "hello.txt", "Hello FTP from Novus!\n");
  (void)hello;

  /* 1. start + anonymous login + banner */
  check(net_ftp_start(2121) == 0, "start");
  g_us = 1000000ull;
  client_init(&g_ctrl_cli, 50000, 2121);
  client_connect(&g_ctrl_cli);
  check(rx_contains(&g_ctrl_cli, "220 NovusFTP"), "banner 220");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "USER anonymous\r\n");
  check(rx_contains(&g_ctrl_cli, "331"), "USER 331");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "PASS test@example.com\r\n");
  check(rx_contains(&g_ctrl_cli, "230"), "PASS 230");
  client_clear(&g_ctrl_cli);

  /* 2. PWD + PASV + RETR */
  client_cmd(&g_ctrl_cli, "PWD\r\n");
  check(rx_contains(&g_ctrl_cli, "257 \"/\""), "PWD root");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "PASV\r\n");
  {
    int dp = parse_pasv_port(&g_ctrl_cli);
    check(dp > 0, "PASV reply port");
    check(rx_contains(&g_ctrl_cli, "10,0,2,15"), "PASV advertises server IP");
    client_clear(&g_ctrl_cli);
    g_us += 20000ull;
    connect_data((UINT16)dp, 50001);
    check(net_ftp_data_connected(), "data connected");
    client_cmd(&g_ctrl_cli, "RETR hello.txt\r\n");
    check(rx_contains(&g_ctrl_cli, "150"), "RETR 150");
    check(rx_contains(&g_ctrl_cli, "226"), "RETR 226");
    check(g_data_cli.rxlen == strlen("Hello FTP from Novus!\n") &&
          memcmp(g_data_cli.rx, "Hello FTP from Novus!\n", g_data_cli.rxlen) == 0,
          "RETR payload");
    check(g_data_cli.fin == 1, "RETR data FIN");
    check(net_ftp_files_sent() == 1, "files_sent counter");
    client_clear(&g_ctrl_cli);
  }

  /* 3. STOR a new file */
  client_cmd(&g_ctrl_cli, "PASV\r\n");
  {
    int dp = parse_pasv_port(&g_ctrl_cli);
    fake_node *up;
    check(dp > 0, "PASV #2 port");
    client_clear(&g_ctrl_cli);
    g_us += 20000ull;
    connect_data((UINT16)dp, 50002);
    client_cmd(&g_ctrl_cli, "STOR upload.txt\r\n");
    check(rx_contains(&g_ctrl_cli, "150"), "STOR 150");
    client_clear(&g_ctrl_cli);
    {
      const char *payload = "uploaded via FTP!\n";
      send_raw(&g_data_cli, 0x18, (const UINT8 *)payload, (UINT16)strlen(payload));
      pump();
      net_ftp_tick();
      pump();
    }
    /* client sends FIN on the data connection */
    send_raw(&g_data_cli, 0x11, NULL, 0);
    pump();
    net_ftp_tick();
    pump();
    up = node_by_name(1, "upload.txt");
    check(up && up->size == strlen("uploaded via FTP!\n") &&
          memcmp(up->data, "uploaded via FTP!\n", up->size) == 0, "STOR content");
    check(rx_contains(&g_ctrl_cli, "226"), "STOR 226");
    check(net_ftp_files_recv() == 1, "files_recv counter");
    client_clear(&g_ctrl_cli);
  }

  /* 4. LIST lists both files */
  client_cmd(&g_ctrl_cli, "PASV\r\n");
  {
    int dp = parse_pasv_port(&g_ctrl_cli);
    client_clear(&g_ctrl_cli);
    g_us += 20000ull;
    connect_data((UINT16)dp, 50003);
    client_cmd(&g_ctrl_cli, "LIST\r\n");
    g_data_cli.rx[g_data_cli.rxlen] = '\0';
    check(rx_contains(&g_ctrl_cli, "226"), "LIST 226");
    check(strstr((char *)g_data_cli.rx, "hello.txt") != NULL, "LIST hello.txt");
    check(strstr((char *)g_data_cli.rx, "upload.txt") != NULL, "LIST upload.txt");
    client_clear(&g_ctrl_cli);
  }

  /* 5. directory + rename/size/delete */
  client_cmd(&g_ctrl_cli, "MKD testdir\r\n");
  check(rx_contains(&g_ctrl_cli, "257"), "MKD 257");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "CWD testdir\r\n");
  check(rx_contains(&g_ctrl_cli, "250"), "CWD 250");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "PWD\r\n");
  check(rx_contains(&g_ctrl_cli, "/testdir"), "PWD testdir");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "CDUP\r\n");
  check(rx_contains(&g_ctrl_cli, "250"), "CDUP 250");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "RMD testdir\r\n");
  check(rx_contains(&g_ctrl_cli, "250"), "RMD 250");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "SIZE hello.txt\r\n");
  check(rx_contains(&g_ctrl_cli, "213 22"), "SIZE 22");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "RNFR hello.txt\r\n");
  check(rx_contains(&g_ctrl_cli, "350"), "RNFR 350");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "RNTO renamed.txt\r\n");
  check(rx_contains(&g_ctrl_cli, "250"), "RNTO 250");
  check(node_by_name(1, "renamed.txt") != NULL, "renamed file exists");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "DELE renamed.txt\r\n");
  check(rx_contains(&g_ctrl_cli, "250"), "DELE 250");
  client_clear(&g_ctrl_cli);

  /* 6. feature/unknown/quit */
  client_cmd(&g_ctrl_cli, "FEAT\r\n");
  check(rx_contains(&g_ctrl_cli, "211-Features:") && rx_contains(&g_ctrl_cli, "EPSV"), "FEAT");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "PORT 10,0,2,2,195,80\r\n");
  check(rx_contains(&g_ctrl_cli, "502"), "PORT refused 502");
  client_clear(&g_ctrl_cli);
  client_cmd(&g_ctrl_cli, "QUIT\r\n");
  check(rx_contains(&g_ctrl_cli, "221"), "QUIT 221");
  net_ftp_stop();
  check(net_ftp_active() == 0, "stopped");

  printf("ftp-srv-selftest: %d checks passed, %d failed\n", g_checks, g_failed);
  return g_failed == 0 ? 0 : 1;
}
