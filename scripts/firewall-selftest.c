/* Host-side check for the IPv4 firewall rule engine (net_firewall.c).
 *
 * Covers:
 *   - default policy, master switch, simple block switches, first-match rules;
 *   - port/protocol/direction/action validation and name sanitisation;
 *   - rule add/set/delete/toggle/clear/reset, 16-rule capacity;
 *   - firewall.cfg persistence, corrupt/short/version fallback, live root and
 *     write failure;
 *   - packet counters (passed/blocked/in/out) and side-effect-free would_block;
 *   - listening/bound port view with dynamic FTP/SMB listeners and firewall
 *     state reflected in each entry.
 *
 * Build/run: scripts/firewall-selftest.sh */

#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "net.h"
#include "net_http3.h"
#include "net_firewall.h"
#include "nvus_paths.h"
#include "vfs.h"

static vfs_fs_t g_fake_fs;
static UINT8    g_file[1024];
static UINT32   g_file_len;
static int      g_present;
static int      g_persistent = 1;
static int      g_write_fail;
static UINT32   g_writes;
static UINT32   checks;
static UINT32   failures;

static int      g_ftp_active;
static UINT16   g_ftp_port;
static int      g_smb_active;
static UINT16   g_smb_port;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_dec(UINT64 v) { (void)v; }
void kputs_hex(UINT64 v) { (void)v; }

int net_ftp_active(void) { return g_ftp_active; }
UINT16 net_ftp_port(void) { return g_ftp_port; }
int net_smb_active(void) { return g_smb_active; }
UINT16 net_smb_port(void) { return g_smb_port; }

vfs_fs_t *vfs_root(void) { return &g_fake_fs; }
int vfs_root_persistent(void) { return g_persistent; }

int vfs_read_file(vfs_fs_t *fs, const char *path, void *buf, UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_FIREWALL_CFG_FILE) != 0) {
    return -1;
  }
  if (!g_present || len != g_file_len || len > sizeof(g_file)) return -1;
  memcpy(buf, g_file, len);
  return 0;
}

int vfs_write_file(vfs_fs_t *fs, const char *path, const void *buf,
                   UINT32 len) {
  if (fs != &g_fake_fs || path == NULL ||
      strcmp(path, NVUS_FIREWALL_CFG_FILE) != 0) {
    return -1;
  }
  if (g_write_fail || len > sizeof(g_file)) return -1;
  memcpy(g_file, buf, len);
  g_file_len = len;
  g_present = 1;
  g_writes++;
  return 0;
}

static void reset_medium(int present, int persistent) {
  memset(&g_fake_fs, 0, sizeof(g_fake_fs));
  memset(g_file, 0, sizeof(g_file));
  g_file_len = 0;
  g_present = present;
  g_persistent = persistent;
  g_write_fail = 0;
  g_writes = 0;
  g_ftp_active = 0;
  g_ftp_port = 0;
  g_smb_active = 0;
  g_smb_port = 0;
}

static fw_rule_t make_rule(UINT8 dir, UINT8 proto, UINT8 action, UINT16 port,
                           UINT8 enabled, const char *name) {
  fw_rule_t r;
  memset(&r, 0, sizeof(r));
  r.enabled = enabled;
  r.direction = dir;
  r.proto = proto;
  r.action = action;
  r.port = port;
  if (name != 0) {
    UINT32 i = 0;
    while (i < sizeof(r.name) - 1u && name[i] != '\0') {
      r.name[i] = name[i];
      i++;
    }
  }
  return r;
}

static int add_rule(UINT8 dir, UINT8 proto, UINT8 action, UINT16 port,
                    UINT8 enabled, const char *name) {
  fw_rule_t r = make_rule(dir, proto, action, port, enabled, name);
  UINT32 idx = 999u;
  int rc = net_firewall_add_rule(&r, &idx);
  if (rc == NET_FW_OK && idx >= NET_FW_RULE_MAX) return -99;
  return rc;
}

static void test_defaults_and_persistence(void) {
  fw_status_t st;
  fw_rule_t r;
  UINT32 idx = 0;
  UINT32 writes_before;

  reset_medium(0, 1);
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u);
  CHECK(st.block_all_inbound == 0u);
  CHECK(st.block_all_outbound == 0u);
  CHECK(st.block_icmp == 0u);
  CHECK(st.rule_count == 0u);
  CHECK(st.version == 1u);
  CHECK(st.passed == 0u && st.blocked == 0u);
  CHECK(st.blocked_in == 0u && st.blocked_out == 0u);

  /* Invalid simple switches are rejected without touching the policy. */
  CHECK(net_firewall_set_config(2u, 0u, 0u, 0u) == NET_FW_EINVAL);
  CHECK(net_firewall_set_config(1u, 2u, 0u, 0u) == NET_FW_EINVAL);
  CHECK(net_firewall_set_config(1u, 0u, 2u, 0u) == NET_FW_EINVAL);
  CHECK(net_firewall_set_config(1u, 0u, 0u, 2u) == NET_FW_EINVAL);
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_inbound == 0u);
  CHECK(g_writes == 0u);

  CHECK(net_firewall_set_config(1u, 1u, 0u, 1u) == NET_FW_OK);
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_inbound == 1u);
  CHECK(st.block_all_outbound == 0u && st.block_icmp == 1u);
  CHECK(st.version == 2u);
  CHECK(g_writes == 1u);

  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 80u,
                 1u, "allow web") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 22u,
                 1u, "deny ssh") == NET_FW_OK);
  CHECK(g_writes == 3u);
  CHECK(g_file_len == 528u);
  net_firewall_get_status(&st);
  CHECK(st.rule_count == 2u);
  CHECK(st.version == 4u);

  /* Reload from the saved image (same medium, fresh init). */
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_inbound == 1u && st.block_icmp == 1u);
  CHECK(st.rule_count == 2u);
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK);
  CHECK(r.direction == NET_FW_DIR_IN && r.proto == NET_FW_PROTO_TCP);
  CHECK(r.action == NET_FW_ACTION_ALLOW && r.port == 80u && r.enabled == 1u);
  CHECK(strcmp(r.name, "allow web") == 0);
  CHECK(net_firewall_get_rule(1u, &r) == NET_FW_OK);
  CHECK(r.action == NET_FW_ACTION_BLOCK && r.port == 22u);
  CHECK(strcmp(r.name, "deny ssh") == 0);

  /* Bad magic: fallback to defaults. */
  g_file[0] ^= 0xFFu;
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_inbound == 0u && st.rule_count == 0u);

  /* Save a valid image again, then damage the version word. */
  net_firewall_set_config(1u, 0u, 1u, 0u);
  CHECK(g_present == 1 && g_file_len == 528u);
  g_file[4] = 9u;
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_outbound == 0u);

  /* Short/truncated image: fallback. */
  g_present = 1;
  g_file_len = 200u;
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.rule_count == 0u);

  /* Live (non-persistent) root: mutations stay in RAM and never write. */
  reset_medium(0, 0);
  net_firewall_init();
  writes_before = g_writes;
  CHECK(net_firewall_set_config(1u, 1u, 1u, 1u) == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_UDP, NET_FW_ACTION_BLOCK, 53u,
                 1u, "live") == NET_FW_OK);
  CHECK(g_writes == writes_before);
  net_firewall_get_status(&st);
  CHECK(st.block_all_outbound == 1u && st.rule_count == 1u);
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.block_all_outbound == 0u && st.rule_count == 0u);

  /* Write failure: memory policy still changes, no crash, no saved length. */
  reset_medium(0, 1);
  g_write_fail = 1;
  net_firewall_init();
  CHECK(net_firewall_set_config(1u, 0u, 0u, 1u) == NET_FW_OK);
  CHECK(g_writes == 0u && g_present == 0);
  net_firewall_get_status(&st);
  CHECK(st.block_icmp == 1u);

  /* NULL outputs are tolerated. */
  net_firewall_get_status(0);
  CHECK(net_firewall_get_rule(0u, 0) == NET_FW_EINVAL);
  CHECK(net_firewall_listen_get(0u, 0) == NET_FW_EINVAL);
  CHECK(net_firewall_add_rule(0, &idx) == NET_FW_EINVAL);
}

static void test_rule_validation_and_management(void) {
  fw_status_t st;
  fw_rule_t r;
  UINT32 idx = 0;
  fw_rule_t names[NET_FW_RULE_MAX];

  reset_medium(0, 1);
  net_firewall_init();

  /* Field validation. */
  CHECK(net_firewall_add_rule(&(fw_rule_t){0}, &idx) == NET_FW_OK);
  CHECK(idx == 0u);
  CHECK(add_rule(2u, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 1u, 1u, "bad") ==
        NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, 99u, NET_FW_ACTION_BLOCK, 1u, 1u, "bad") ==
        NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, 2u, 1u, 1u, "bad") ==
        NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 1u,
                 2u, "bad") == NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_ICMP, NET_FW_ACTION_BLOCK, 7u,
                 1u, "bad") == NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_ANY, NET_FW_ACTION_BLOCK, 80u,
                 1u, "bad") == NET_FW_EINVAL);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_ICMP, NET_FW_ACTION_BLOCK, 0u,
                 1u, "icmp") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_ANY, NET_FW_ACTION_ALLOW, 0u,
                 1u, "any-out") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 0u,
                 1u, "tcp-any-port") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_UDP, NET_FW_ACTION_ALLOW, 5353u,
                 0u, "udp-disabled") == NET_FW_OK);
  net_firewall_get_status(&st);
  CHECK(st.rule_count == 5u);

  /* Name sanitisation/truncation up to 23 bytes + NUL. */
  memset(&r, 0, sizeof(r));
  r.enabled = 1u;
  r.direction = NET_FW_DIR_IN;
  r.proto = NET_FW_PROTO_TCP;
  r.action = NET_FW_ACTION_BLOCK;
  r.port = 8080u;
  r.name[0] = 'a'; r.name[1] = '\t'; r.name[2] = 'b'; r.name[3] = 0x7F;
  r.name[4] = 'c';
  CHECK(net_firewall_set_rule(1u, &(fw_rule_t){0}) == NET_FW_OK);
  CHECK(net_firewall_set_rule(1u, &r) == NET_FW_OK);
  CHECK(net_firewall_set_rule(1u, &r) == NET_FW_OK);
  CHECK(net_firewall_get_rule(1u, &r) == NET_FW_OK);
  CHECK(strcmp(r.name, "a b c") == 0);
  CHECK(net_firewall_get_rule(1u, &r) == NET_FW_OK);
  CHECK(r.port == 8080u && r.action == NET_FW_ACTION_BLOCK);
  CHECK(net_firewall_set_rule(NET_FW_RULE_MAX, &r) == NET_FW_ENOTFOUND);
  CHECK(net_firewall_set_rule(1u, 0) == NET_FW_EINVAL);
  CHECK(net_firewall_get_rule(NET_FW_RULE_MAX, &r) == NET_FW_ENOTFOUND);

  net_firewall_clear_rules();
  net_firewall_get_status(&st);
  CHECK(st.rule_count == 0u);
  CHECK(net_firewall_del_rule(0u) == NET_FW_ENOTFOUND);
  CHECK(net_firewall_toggle_rule(0u) == NET_FW_ENOTFOUND);

  /* Fill to capacity and verify ordering. */
  for (UINT32 i = 0; i < NET_FW_RULE_MAX; i++) {
    char name[16];
    snprintf(name, sizeof(name), "r%u", (unsigned)i);
    names[i] = make_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK,
                         (UINT16)(1000u + i), 1u, name);
    CHECK(net_firewall_add_rule(&names[i], &idx) == NET_FW_OK);
    CHECK(idx == i);
  }
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 1u,
                 1u, "overflow") == NET_FW_EFULL);
  net_firewall_get_status(&st);
  CHECK(st.rule_count == NET_FW_RULE_MAX);

  /* Delete index 3, order shifts, last slot cleared. */
  CHECK(net_firewall_del_rule(3u) == NET_FW_OK);
  net_firewall_get_status(&st);
  CHECK(st.rule_count == NET_FW_RULE_MAX - 1u);
  CHECK(net_firewall_get_rule(3u, &r) == NET_FW_OK && r.port == 1004u);
  CHECK(net_firewall_get_rule(14u, &r) == NET_FW_OK && r.port == 1015u);
  CHECK(net_firewall_get_rule(15u, &r) == NET_FW_ENOTFOUND);

  /* Toggle index 0 twice. */
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK && r.enabled == 1u);
  CHECK(net_firewall_toggle_rule(0u) == NET_FW_OK);
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK && r.enabled == 0u);
  CHECK(net_firewall_toggle_rule(0u) == NET_FW_OK);
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK && r.enabled == 1u);

  /* Clear and reset. */
  CHECK(net_firewall_clear_rules() == NET_FW_OK);
  net_firewall_get_status(&st);
  CHECK(st.rule_count == 0u);
  CHECK(net_firewall_set_config(1u, 1u, 1u, 1u) == NET_FW_OK);
  net_firewall_reset_defaults();
  net_firewall_get_status(&st);
  CHECK(st.enabled == 1u && st.block_all_inbound == 0u);
  CHECK(st.block_all_outbound == 0u && st.block_icmp == 0u);
  CHECK(st.rule_count == 0u && st.version == 1u);
  CHECK(st.passed == 0u && st.blocked == 0u);
}

static void test_filtering(void) {
  fw_status_t st;
  fw_rule_t r;

  reset_medium(0, 0);
  net_firewall_init();

  /* Default: allow everything, count passes. */
  CHECK(net_firewall_filter(1, NET_FW_PROTO_TCP, 80u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 53u) == 1);
  net_firewall_get_status(&st);
  CHECK(st.passed == 2u && st.blocked == 0u);

  /* Default block switches + ICMP block. */
  CHECK(net_firewall_set_config(1u, 1u, 1u, 1u) == NET_FW_OK);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_TCP, 80u) == 0);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_ICMP, 0u) == 0);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 443u) == 0);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 53u) == 0);
  net_firewall_get_status(&st);
  CHECK(st.blocked == 4u);
  CHECK(st.blocked_in == 2u && st.blocked_out == 2u);
  CHECK(st.passed == 2u);

  /* Allow rule punches through block-all-inbound; first match wins. */
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 8080u,
                 1u, "allow 8080") == NET_FW_OK);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_TCP, 8080u) == 1);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_TCP, 8081u) == 0);
  /* Port 8080 on a different direction is not matched by the inbound rule. */
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 8080u) == 0);
  /* Same port with UDP is not matched either. */
  CHECK(net_firewall_filter(1, NET_FW_PROTO_UDP, 8080u) == 0);

  /* Allow rule overrides ICMP default block; wildcard port any. */
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_ICMP, NET_FW_ACTION_ALLOW, 0u,
                 1u, "allow ping") == NET_FW_OK);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_ICMP, 0u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_ICMP, 0u) == 0);

  /* First-match order: block TCP 25 then allow TCP 25 never reaches allow. */
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 25u,
                 1u, "deny smtp") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 25u,
                 1u, "late allow") == NET_FW_OK);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 25u) == 0);
  CHECK(net_firewall_toggle_rule(2u) == NET_FW_OK); /* disable deny smtp */
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 25u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 26u) == 0);
  CHECK(net_firewall_toggle_rule(2u) == NET_FW_OK); /* re-enable deny smtp */
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 25u) == 0);

  /* Wildcard port TCP rule blocks every TCP port in that direction. */
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 0u,
                 1u, "tcp all") == NET_FW_OK);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 12345u) == 0);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 12345u) == 0);

  /* Disabled rule is skipped; an allow after it wins. */
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_UDP, NET_FW_ACTION_BLOCK, 9999u,
                 0u, "off udp") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_UDP, NET_FW_ACTION_ALLOW, 9999u,
                 1u, "allow udp 9999") == NET_FW_OK);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 9999u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 9998u) == 0);

  /* Master off bypasses rules, block-all and ICMP block. */
  CHECK(net_firewall_set_config(0u, 1u, 1u, 1u) == NET_FW_OK);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_TCP, 80u) == 1);
  CHECK(net_firewall_filter(1, NET_FW_PROTO_ICMP, 0u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_TCP, 25u) == 1);
  CHECK(net_firewall_filter(0, NET_FW_PROTO_UDP, 53u) == 1);

  /* would_block must not change counters. */
  CHECK(net_firewall_set_config(1u, 1u, 0u, 0u) == NET_FW_OK);
  net_firewall_get_status(&st);
  {
    UINT32 p0 = st.passed, b0 = st.blocked, bi0 = st.blocked_in;
    CHECK(net_firewall_would_block(1, NET_FW_PROTO_TCP, 80u) == 1);
    CHECK(net_firewall_would_block(1, NET_FW_PROTO_TCP, 8080u) == 0);
    CHECK(net_firewall_would_block(0, NET_FW_PROTO_TCP, 25u) == 1);
    CHECK(net_firewall_would_block(0, NET_FW_PROTO_UDP, 1u) == 0);
    net_firewall_get_status(&st);
    CHECK(st.passed == p0 && st.blocked == b0 && st.blocked_in == bi0);
  }

  /* get NULL rule and valid copy. */
  CHECK(net_firewall_add_rule(0, 0) == NET_FW_EINVAL);
  r = make_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 1u,
                1u, "x");
  CHECK(net_firewall_add_rule(&r, 0) == NET_FW_OK);
}

static void test_listeners(void) {
  fw_listen_t l;
  UINT32 n;
  fw_status_t st;

  reset_medium(0, 0);
  net_firewall_init();
  g_ftp_active = 0;
  g_smb_active = 0;
  n = net_firewall_listen_count();
  CHECK(n == 5u);
  CHECK(net_firewall_listen_get(0u, &l) == NET_FW_OK);
  CHECK(l.proto == NET_FW_PROTO_UDP && l.port == 68u && l.blocked == 0u);
  CHECK(strcmp(l.name, "DHCP 客户端") == 0);
  CHECK(net_firewall_listen_get(1u, &l) == NET_FW_OK);
  CHECK(l.port == NET_DNS_LOCAL_PORT && l.name[0] != '\0');
  CHECK(net_firewall_listen_get(2u, &l) == NET_FW_OK);
  CHECK(l.port == NET_NTP_LOCAL_PORT);
  CHECK(net_firewall_listen_get(3u, &l) == NET_FW_OK);
  CHECK(l.port == NET_H3_LOCAL_PORT);
  CHECK(net_firewall_listen_get(4u, &l) == NET_FW_OK);
  CHECK(l.port == NETPROTO_UDP_LOCAL_PORT);
  CHECK(net_firewall_listen_get(5u, &l) == NET_FW_ENOTFOUND);

  /* Dynamic FTP + SMB listeners appear first, in that order. */
  g_ftp_active = 1;
  g_ftp_port = 2121u;
  g_smb_active = 1;
  g_smb_port = 445u;
  CHECK(net_firewall_listen_count() == 7u);
  CHECK(net_firewall_listen_get(0u, &l) == NET_FW_OK);
  CHECK(l.proto == NET_FW_PROTO_TCP && l.port == 2121u && l.blocked == 0u);
  CHECK(strcmp(l.name, "FTP 服务器") == 0);
  CHECK(net_firewall_listen_get(1u, &l) == NET_FW_OK);
  CHECK(l.proto == NET_FW_PROTO_TCP && l.port == 445u);
  CHECK(strcmp(l.name, "SMB2 服务器") == 0);
  CHECK(net_firewall_listen_get(2u, &l) == NET_FW_OK && l.port == 68u);
  CHECK(net_firewall_listen_get(6u, &l) == NET_FW_OK);
  CHECK(l.port == NETPROTO_UDP_LOCAL_PORT);
  CHECK(net_firewall_listen_get(7u, &l) == NET_FW_ENOTFOUND);

  /* Inbound block-all marks every listener blocked unless a rule allows it. */
  CHECK(net_firewall_set_config(1u, 1u, 0u, 0u) == NET_FW_OK);
  CHECK(net_firewall_listen_get(0u, &l) == NET_FW_OK && l.blocked == 1u);
  CHECK(net_firewall_listen_get(1u, &l) == NET_FW_OK && l.blocked == 1u);
  CHECK(net_firewall_listen_get(2u, &l) == NET_FW_OK && l.blocked == 1u);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 445u,
                 1u, "allow smb") == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_UDP, NET_FW_ACTION_ALLOW, 68u,
                 1u, "allow dhcp") == NET_FW_OK);
  CHECK(net_firewall_listen_get(0u, &l) == NET_FW_OK && l.blocked == 1u);
  CHECK(net_firewall_listen_get(1u, &l) == NET_FW_OK && l.blocked == 0u);
  CHECK(net_firewall_listen_get(2u, &l) == NET_FW_OK && l.blocked == 0u);
  CHECK(net_firewall_listen_get(3u, &l) == NET_FW_OK && l.blocked == 1u);

  /* A blocking rule beats the global block-all result. */
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_BLOCK, 2121u,
                 1u, "deny ftp") == NET_FW_OK);
  CHECK(net_firewall_listen_get(0u, &l) == NET_FW_OK && l.blocked == 1u);

  /* Master off clears every blocked flag. */
  CHECK(net_firewall_set_config(0u, 1u, 1u, 1u) == NET_FW_OK);
  for (UINT32 i = 0; i < net_firewall_listen_count(); i++) {
    CHECK(net_firewall_listen_get(i, &l) == NET_FW_OK && l.blocked == 0u);
  }

  /* Listener queries do not touch packet counters. */
  net_firewall_get_status(&st);
  CHECK(st.passed == 0u && st.blocked == 0u);
}

static void test_reload_after_mutations(void) {
  fw_status_t st;
  fw_rule_t r;

  reset_medium(0, 1);
  net_firewall_init();
  CHECK(add_rule(NET_FW_DIR_OUT, NET_FW_PROTO_UDP, NET_FW_ACTION_BLOCK, 53u,
                 1u, "dns-out") == NET_FW_OK);
  CHECK(net_firewall_set_config(1u, 0u, 0u, 1u) == NET_FW_OK);
  CHECK(net_firewall_toggle_rule(0u) == NET_FW_OK);
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.block_icmp == 1u && st.rule_count == 1u);
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK);
  CHECK(r.enabled == 0u && r.port == 53u && r.action == NET_FW_ACTION_BLOCK);

  /* Two rules survive save/reload in evaluation order. */
  CHECK(net_firewall_toggle_rule(0u) == NET_FW_OK);
  CHECK(add_rule(NET_FW_DIR_IN, NET_FW_PROTO_TCP, NET_FW_ACTION_ALLOW, 22u,
                 1u, "ssh-in") == NET_FW_OK);
  net_firewall_init();
  net_firewall_get_status(&st);
  CHECK(st.rule_count == 2u);
  CHECK(net_firewall_get_rule(0u, &r) == NET_FW_OK && r.port == 53u);
  CHECK(net_firewall_get_rule(1u, &r) == NET_FW_OK && r.port == 22u);
}

int main(void) {
  test_defaults_and_persistence();
  test_rule_validation_and_management();
  test_filtering();
  test_listeners();
  test_reload_after_mutations();
  if (failures != 0u) {
    fprintf(stderr, "firewall-selftest: %u checks, %u failures\n",
            (unsigned)checks, (unsigned)failures);
    return 1;
  }
  printf("firewall-selftest: %u checks, 0 failures\n", (unsigned)checks);
  return 0;
}
