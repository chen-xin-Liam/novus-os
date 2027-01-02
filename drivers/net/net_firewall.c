/**
 * Novus OS - firewall rule engine and simple block policy.
 *
 * See net_firewall.h for the rule semantics. The module is deliberately
 * standalone (no net.c internals) so host tests can compile it directly; the
 * listening view only calls the public net_ftp and net_smb queries.
 */

#include "kernel.h"
#include "vfs.h"
#include "nvus_paths.h"
#include "net.h"
#include "net_http3.h"
#include "net_firewall.h"

#define FW_MAGIC   0x474C5746u /* "FWLG" little-endian */
#define FW_DISK_VER 1u

/* On-disk image: 16-byte header + 16 * 32-byte rules = 528 bytes. */
typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT16 count;
  UINT8 enabled;
  UINT8 block_all_inbound;
  UINT8 block_all_outbound;
  UINT8 block_icmp;
  UINT32 reserved;
  fw_rule_t rules[NET_FW_RULE_MAX];
} fw_disk_t;

_Static_assert(sizeof(fw_rule_t) == 32u, "firewall rule layout");
_Static_assert(sizeof(fw_disk_t) == 528u, "firewall disk layout");

static struct {
  UINT8 enabled;
  UINT8 block_all_inbound;
  UINT8 block_all_outbound;
  UINT8 block_icmp;
  UINT16 version;
  UINT16 count;
  fw_rule_t rules[NET_FW_RULE_MAX];
} g_fw;

static UINT32 g_passed;
static UINT32 g_blocked;
static UINT32 g_blocked_in;
static UINT32 g_blocked_out;
static UINT8  g_inited;

static void fw_zero(void *p, UINT32 n) {
  UINT8 *b = (UINT8 *)p;
  UINT32 i;
  for (i = 0; i < n; i++) b[i] = 0;
}

static void fw_defaults(void) {
  fw_zero(&g_fw, sizeof(g_fw));
  g_fw.enabled = 1u;   /* engine active, default policy allow */
  g_fw.version = 1u;
  g_fw.count = 0u;
  g_passed = 0u;
  g_blocked = 0u;
  g_blocked_in = 0u;
  g_blocked_out = 0u;
}

/* Copy a wire/disk name into a canonical NUL-terminated string: controls are
 * folded to spaces and the 24th byte is always NUL. */
static void fw_name_copy(char dst[NET_FW_RULE_NAME], const char *src) {
  UINT32 i = 0u;
  while (i < NET_FW_RULE_NAME - 1u && src[i] != '\0') {
    UINT8 c = (UINT8)src[i];
    dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : src[i];
    i++;
  }
  while (i < NET_FW_RULE_NAME) dst[i++] = '\0';
}

static int fw_proto_valid(UINT8 proto) {
  return proto == NET_FW_PROTO_ANY || proto == NET_FW_PROTO_ICMP ||
         proto == NET_FW_PROTO_TCP || proto == NET_FW_PROTO_UDP;
}

static int fw_rule_valid(const fw_rule_t *r) {
  if (r == 0) return 0;
  if (r->enabled > 1u || r->direction > 1u || r->action > 1u) return 0;
  if (!fw_proto_valid(r->proto)) return 0;
  /* Ports only make sense for TCP/UDP; ANY/ICMP must stay portless. */
  if (r->proto != NET_FW_PROTO_TCP && r->proto != NET_FW_PROTO_UDP &&
      r->port != 0u) {
    return 0;
  }
  return 1;
}

static void fw_rule_store(fw_rule_t *dst, const fw_rule_t *src) {
  fw_zero(dst, sizeof(*dst));
  dst->enabled = src->enabled;
  dst->direction = src->direction;
  dst->proto = src->proto;
  dst->action = src->action;
  dst->port = src->port;
  fw_name_copy(dst->name, src->name);
}

static void fw_log_config(const char *tag) {
  kputs("[FW] ");
  kputs(tag);
  kputs(": enabled=");
  kputs_dec((UINT64)g_fw.enabled);
  kputs(" in=");
  kputs_dec((UINT64)g_fw.block_all_inbound);
  kputs(" out=");
  kputs_dec((UINT64)g_fw.block_all_outbound);
  kputs(" icmp=");
  kputs_dec((UINT64)g_fw.block_icmp);
  kputs(" rules=");
  kputs_dec((UINT64)g_fw.count);
  kputs("\n");
}

static void fw_save(void) {
  vfs_fs_t *fs;
  fw_disk_t disk;

  if (!vfs_root_persistent()) return;
  fs = vfs_root();
  if (fs == 0) return;
  fw_zero(&disk, sizeof(disk));
  disk.magic = FW_MAGIC;
  disk.version = (UINT16)FW_DISK_VER;
  disk.count = g_fw.count;
  disk.enabled = g_fw.enabled;
  disk.block_all_inbound = g_fw.block_all_inbound;
  disk.block_all_outbound = g_fw.block_all_outbound;
  disk.block_icmp = g_fw.block_icmp;
  for (UINT32 i = 0; i < g_fw.count; i++) {
    fw_rule_store(&disk.rules[i], &g_fw.rules[i]);
  }
  if (vfs_write_file(fs, NVUS_FIREWALL_CFG_FILE, &disk, sizeof(disk)) != 0) {
    kputs("[FW] WARN: cannot save firewall.cfg\n");
  }
}

static int fw_unpack_disk(const fw_disk_t *disk) {
  if (disk == 0) return 0;
  if (disk->magic != FW_MAGIC) return 0;
  if (disk->version != (UINT16)FW_DISK_VER) return 0;
  if (disk->count > NET_FW_RULE_MAX) return 0;
  if (disk->enabled > 1u || disk->block_all_inbound > 1u ||
      disk->block_all_outbound > 1u || disk->block_icmp > 1u) {
    return 0;
  }
  for (UINT32 i = 0; i < disk->count; i++) {
    const fw_rule_t *r = &disk->rules[i];
    if (!fw_rule_valid(r)) return 0;
    if (r->action != NET_FW_ACTION_ALLOW && r->action != NET_FW_ACTION_BLOCK) {
      return 0;
    }
  }
  fw_defaults();
  g_fw.enabled = disk->enabled;
  g_fw.block_all_inbound = disk->block_all_inbound;
  g_fw.block_all_outbound = disk->block_all_outbound;
  g_fw.block_icmp = disk->block_icmp;
  g_fw.count = disk->count;
  for (UINT32 i = 0; i < disk->count; i++) {
    fw_rule_store(&g_fw.rules[i], &disk->rules[i]);
  }
  return 1;
}

static void fw_init_internal(void) {
  fw_defaults();
  g_inited = 1u;
  if (vfs_root_persistent()) {
    vfs_fs_t *fs = vfs_root();
    if (fs != 0) {
      fw_disk_t disk;
      fw_zero(&disk, sizeof(disk));
      if (vfs_read_file(fs, NVUS_FIREWALL_CFG_FILE, &disk, sizeof(disk)) == 0 &&
          fw_unpack_disk(&disk)) {
        /* loaded */
      } else {
        kputs("[FW] cfg: defaults (no valid firewall.cfg)\n");
      }
    }
  }
  fw_log_config("init");
}

static void fw_ensure_init(void) {
  if (!g_inited) fw_init_internal();
}

void net_firewall_init(void) {
  fw_init_internal();
}

void net_firewall_get_status(fw_status_t *out) {
  if (out == 0) return;
  fw_ensure_init();
  fw_zero(out, sizeof(*out));
  out->version = g_fw.version;
  out->rule_count = g_fw.count;
  out->enabled = g_fw.enabled;
  out->block_all_inbound = g_fw.block_all_inbound;
  out->block_all_outbound = g_fw.block_all_outbound;
  out->block_icmp = g_fw.block_icmp;
  out->passed = g_passed;
  out->blocked = g_blocked;
  out->blocked_in = g_blocked_in;
  out->blocked_out = g_blocked_out;
}

int net_firewall_set_config(UINT8 enabled, UINT8 block_all_inbound,
                            UINT8 block_all_outbound, UINT8 block_icmp) {
  fw_ensure_init();
  if (enabled > 1u || block_all_inbound > 1u ||
      block_all_outbound > 1u || block_icmp > 1u) {
    return NET_FW_EINVAL;
  }
  g_fw.enabled = enabled;
  g_fw.block_all_inbound = block_all_inbound;
  g_fw.block_all_outbound = block_all_outbound;
  g_fw.block_icmp = block_icmp;
  g_fw.version++;
  fw_save();
  fw_log_config("cfg");
  return NET_FW_OK;
}

int net_firewall_get_rule(UINT32 index, fw_rule_t *out) {
  fw_ensure_init();
  if (out == 0) return NET_FW_EINVAL;
  if (index >= g_fw.count) return NET_FW_ENOTFOUND;
  fw_rule_store(out, &g_fw.rules[index]);
  return NET_FW_OK;
}

int net_firewall_add_rule(const fw_rule_t *rule, UINT32 *out_index) {
  fw_ensure_init();
  if (!fw_rule_valid(rule)) return NET_FW_EINVAL;
  if (g_fw.count >= NET_FW_RULE_MAX) return NET_FW_EFULL;
  fw_rule_store(&g_fw.rules[g_fw.count], rule);
  if (out_index != 0) *out_index = g_fw.count;
  g_fw.count++;
  g_fw.version++;
  fw_save();
  fw_log_config("rule+");
  return NET_FW_OK;
}

int net_firewall_set_rule(UINT32 index, const fw_rule_t *rule) {
  fw_ensure_init();
  if (index >= g_fw.count) return NET_FW_ENOTFOUND;
  if (!fw_rule_valid(rule)) return NET_FW_EINVAL;
  fw_rule_store(&g_fw.rules[index], rule);
  g_fw.version++;
  fw_save();
  fw_log_config("rule~");
  return NET_FW_OK;
}

int net_firewall_del_rule(UINT32 index) {
  fw_ensure_init();
  if (index >= g_fw.count) return NET_FW_ENOTFOUND;
  for (UINT32 i = index; i + 1u < g_fw.count; i++) {
    g_fw.rules[i] = g_fw.rules[i + 1u];
  }
  g_fw.count--;
  fw_zero(&g_fw.rules[g_fw.count], sizeof(fw_rule_t));
  g_fw.version++;
  fw_save();
  fw_log_config("rule-");
  return NET_FW_OK;
}

int net_firewall_toggle_rule(UINT32 index) {
  fw_ensure_init();
  if (index >= g_fw.count) return NET_FW_ENOTFOUND;
  g_fw.rules[index].enabled = (UINT8)(g_fw.rules[index].enabled ? 0u : 1u);
  g_fw.version++;
  fw_save();
  fw_log_config("ruletoggle");
  return NET_FW_OK;
}

int net_firewall_clear_rules(void) {
  fw_ensure_init();
  fw_zero(g_fw.rules, sizeof(g_fw.rules));
  g_fw.count = 0u;
  g_fw.version++;
  fw_save();
  fw_log_config("clear");
  return NET_FW_OK;
}

void net_firewall_reset_defaults(void) {
  fw_ensure_init();
  fw_defaults();
  /* Keep a monotonically increasing version across resets so clients can
   * still notice that the policy changed. */
  g_fw.version = 1u;
  fw_save();
  fw_log_config("reset");
}

/* ---- evaluation ------------------------------------------------------- */

static int fw_rule_matches(const fw_rule_t *r, int inbound, UINT8 ip_proto,
                           UINT16 port) {
  UINT8 dir = inbound ? NET_FW_DIR_IN : NET_FW_DIR_OUT;
  if (r->enabled == 0u) return 0;
  if (r->direction != dir) return 0;
  if (r->proto != NET_FW_PROTO_ANY && r->proto != ip_proto) return 0;
  if (r->port != 0u && r->port != port) return 0;
  return 1;
}

static int fw_eval(int inbound, UINT8 ip_proto, UINT16 port) {
  if (g_fw.enabled == 0u) return 1;
  for (UINT32 i = 0; i < g_fw.count; i++) {
    if (fw_rule_matches(&g_fw.rules[i], inbound, ip_proto, port)) {
      return g_fw.rules[i].action == NET_FW_ACTION_BLOCK ? 0 : 1;
    }
  }
  if (ip_proto == NET_FW_PROTO_ICMP && g_fw.block_icmp) return 0;
  if (inbound && g_fw.block_all_inbound) return 0;
  if (!inbound && g_fw.block_all_outbound) return 0;
  return 1;
}

int net_firewall_filter(int inbound, UINT8 ip_proto, UINT16 port) {
  int ok;
  fw_ensure_init();
  ok = fw_eval(inbound, ip_proto, port);
  if (ok) {
    g_passed++;
  } else {
    g_blocked++;
    if (inbound) g_blocked_in++;
    else g_blocked_out++;
  }
  return ok;
}

int net_firewall_would_block(int inbound, UINT8 ip_proto, UINT16 port) {
  fw_ensure_init();
  return fw_eval(inbound, ip_proto, port) ? 0 : 1;
}

/* ---- listening/bound port view ---------------------------------------- */

/* Fixed ports the network stack answers on: DHCP client, one-shot DNS/NTP
 * query sockets, HTTP/3 QUIC and the generic NETPROTO UDP endpoint. These
 * match the dispatch table in drivers/net/net.c. */
static const struct {
  UINT16 port;
  UINT8 proto;
  const char *name;
} g_fixed_listeners[] = {
  {68u, NET_FW_PROTO_UDP, "DHCP 客户端"},
  {NET_DNS_LOCAL_PORT, NET_FW_PROTO_UDP, "DNS 解析"},
  {NET_NTP_LOCAL_PORT, NET_FW_PROTO_UDP, "NTP 对时"},
  {NET_H3_LOCAL_PORT, NET_FW_PROTO_UDP, "HTTP/3 (QUIC)"},
  {NETPROTO_UDP_LOCAL_PORT, NET_FW_PROTO_UDP, "通用协议 UDP"},
};

static UINT32 fw_listen_fixed_count(void) {
  return (UINT32)(sizeof(g_fixed_listeners) / sizeof(g_fixed_listeners[0]));
}

UINT32 net_firewall_listen_count(void) {
  UINT32 n = fw_listen_fixed_count();
  fw_ensure_init();
  if (net_ftp_active()) n++;
  if (net_smb_active()) n++;
  return n;
}

int net_firewall_listen_get(UINT32 index, fw_listen_t *out) {
  UINT32 n = 0u;
  fw_ensure_init();
  if (out == 0) return NET_FW_EINVAL;
  fw_zero(out, sizeof(*out));

  if (net_ftp_active()) {
    if (n == index) {
      out->proto = NET_FW_PROTO_TCP;
      out->port = net_ftp_port();
      out->blocked = (UINT8)net_firewall_would_block(1, NET_FW_PROTO_TCP,
                                                     out->port);
      fw_name_copy(out->name, "FTP 服务器");
      return NET_FW_OK;
    }
    n++;
  }
  if (net_smb_active()) {
    if (n == index) {
      out->proto = NET_FW_PROTO_TCP;
      out->port = net_smb_port();
      out->blocked = (UINT8)net_firewall_would_block(1, NET_FW_PROTO_TCP,
                                                     out->port);
      fw_name_copy(out->name, "SMB2 服务器");
      return NET_FW_OK;
    }
    n++;
  }
  for (UINT32 i = 0; i < fw_listen_fixed_count(); i++) {
    if (n == index) {
      out->proto = g_fixed_listeners[i].proto;
      out->port = g_fixed_listeners[i].port;
      out->blocked = (UINT8)net_firewall_would_block(1, out->proto, out->port);
      fw_name_copy(out->name, g_fixed_listeners[i].name);
      return NET_FW_OK;
    }
    n++;
  }
  return NET_FW_ENOTFOUND;
}
