/**
 * Novus OS - IPv4 firewall rules and simple inbound/outbound blocking.
 *
 * The rule table is intentionally small and fixed-size (16 rules) so the
 * firewall can live in kernel BSS without allocators. Rules are evaluated
 * top-to-bottom; the first matching rule wins. If no rule matches, the simple
 * switches (block-all inbound, block-all outbound, block ICMP) act as default
 * policy. The master `enabled` switch bypasses the whole engine.
 *
 * Persistence lives at /Novus/kernel/core/firewall.cfg (528 bytes, magic
 * "FW LG" / version 1); a live root keeps the policy in memory only.
 */
#ifndef NOVUS_NET_FIREWALL_H
#define NOVUS_NET_FIREWALL_H

#include "kernel.h"

#define NET_FW_RULE_MAX    16u
#define NET_FW_RULE_NAME   24u
#define NET_FW_LISTEN_MAX  12u

/* Direction values (fw_rule_t.direction). */
#define NET_FW_DIR_IN      0u
#define NET_FW_DIR_OUT     1u

/* Protocol values use the IPv4 protocol number; 0 is a wildcard. */
#define NET_FW_PROTO_ANY   0u
#define NET_FW_PROTO_ICMP  1u
#define NET_FW_PROTO_TCP   6u
#define NET_FW_PROTO_UDP   17u

/* Action values. */
#define NET_FW_ACTION_ALLOW 0u
#define NET_FW_ACTION_BLOCK 1u

/* Return codes. */
#define NET_FW_OK          0
#define NET_FW_EINVAL     -1
#define NET_FW_EFULL      -2
#define NET_FW_ENOTFOUND  -3

typedef struct {
  UINT8 enabled;
  UINT8 direction;  /* NET_FW_DIR_* */
  UINT8 proto;      /* NET_FW_PROTO_* (IPv4 protocol number, 0 = any) */
  UINT8 action;     /* NET_FW_ACTION_* */
  UINT16 port;      /* 0 = any; only valid for TCP/UDP rules */
  UINT16 reserved;
  char name[NET_FW_RULE_NAME];
} fw_rule_t;

typedef struct {
  UINT16 version;
  UINT16 rule_count;
  UINT8 enabled;
  UINT8 block_all_inbound;
  UINT8 block_all_outbound;
  UINT8 block_icmp;
  UINT32 passed;
  UINT32 blocked;
  UINT32 blocked_in;
  UINT32 blocked_out;
} fw_status_t;

typedef struct {
  UINT8 proto;       /* NET_FW_PROTO_TCP or NET_FW_PROTO_UDP */
  UINT16 port;
  UINT8 blocked;     /* 1 when an inbound packet to this port would be blocked */
  UINT8 reserved;
  char name[NET_FW_RULE_NAME];
} fw_listen_t;

/* Load firewall.cfg (or defaults). Safe to call more than once; every public
 * operation also lazily initializes if the boot path did not. */
void net_firewall_init(void);

void net_firewall_get_status(fw_status_t *out);

int net_firewall_set_config(UINT8 enabled, UINT8 block_all_inbound,
                            UINT8 block_all_outbound, UINT8 block_icmp);

/* Rules are addressed by 0-based index in evaluation order. */
int net_firewall_get_rule(UINT32 index, fw_rule_t *out);
int net_firewall_add_rule(const fw_rule_t *rule, UINT32 *out_index);
int net_firewall_set_rule(UINT32 index, const fw_rule_t *rule);
int net_firewall_del_rule(UINT32 index);
int net_firewall_toggle_rule(UINT32 index);
int net_firewall_clear_rules(void);
void net_firewall_reset_defaults(void);

/* Packet path hooks.
 *   inbound: 1 for received IPv4 packets, 0 for locally sent IPv4 packets.
 *   ip_proto: IPv4 protocol number (1 ICMP, 6 TCP, 17 UDP, ...).
 *   port: transport destination port for TCP/UDP, 0 for other protocols.
 * `net_firewall_filter` updates counters and returns 1 to allow, 0 to block.
 * `net_firewall_would_block` is side-effect free (used by the port list). */
int net_firewall_filter(int inbound, UINT8 ip_proto, UINT16 port);
int net_firewall_would_block(int inbound, UINT8 ip_proto, UINT16 port);

/* Listening/bound port view aggregated from built-in services and fixed
 * UDP client sockets. */
UINT32 net_firewall_listen_count(void);
int net_firewall_listen_get(UINT32 index, fw_listen_t *out);

#endif /* NOVUS_NET_FIREWALL_H */
