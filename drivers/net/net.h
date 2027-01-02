/**
 * Novus OS - network core (M10).
 *
 * One device abstraction for every link type, one protocol stack on top of
 * it, and a tiny polled I/O model: `net_tick()` runs from the timer tick,
 * asks the active device for a bounded number of frames and feeds them to
 * ARP / IPv4 / ICMP / UDP / DHCP / TCP. Nothing blocks and nothing sleeps,
 * so a slow or missing link can never stall the desktop.
 *
 * Addresses are stored in wire byte order inside a UINT32 (x86 is little
 * endian, so NET_IP(10,0,2,15) lays out as 0A 00 02 0F on the wire).
 */

#ifndef NOVUS_NET_H
#define NOVUS_NET_H

#include "uefi.h"

#define NET_MAX_DEVS 8

#define NET_LINK_ETHER 1u
#define NET_LINK_FIBER 2u
#define NET_LINK_WIFI  3u

#define NET_STATE_DOWN  0u
#define NET_STATE_UP    1u
#define NET_STATE_NODRV 2u

/* Driver family a PCI network device belongs to; see net_ids.c. */
#define NET_FAMILY_NONE   0u
#define NET_FAMILY_E1000  1u
#define NET_FAMILY_IGB    2u
#define NET_FAMILY_VIRTIO 3u
#define NET_FAMILY_WIFI   4u
#define NET_FAMILY_RTL8139 5u
#define NET_FAMILY_RTL8168 6u
#define NET_FAMILY_NE2K   7u

#define NET_IP(a, b, c, d)                                                    \
  ((UINT32)(a) | ((UINT32)(b) << 8) | ((UINT32)(c) << 16) |                   \
   ((UINT32)(d) << 24))

typedef struct netdev netdev_t;

struct netdev {
  char     name[12];
  /* Human-readable controller name from the PCI ID table ("Intel Wi-Fi 6E
   * AX211 160MHz"); empty when the ID is unknown. */
  char     model[32];
  UINT8    link;  /* NET_LINK_* */
  UINT8    state; /* NET_STATE_* */
  UINT8    mac[6];
  UINT16   mtu;
  UINT32   speed_mbps;
  UINT64   rx_pkts;
  UINT64   tx_pkts;
  UINT64   rx_bytes;
  UINT64   tx_bytes;
  UINT64   rx_err;
  UINT64   tx_err;
  UINT64   rx_drop;
  /* Send one Ethernet frame. Returns 0 on success. */
  int (*send)(netdev_t *d, const UINT8 *frame, UINT32 len);
  /* Next received frame, or 0 when the ring is empty. */
  int (*poll)(netdev_t *d, UINT8 *buf, UINT32 cap, UINT32 *out_len);
  void *priv;
};

typedef struct {
  UINT32 ip;
  UINT32 mask;
  UINT32 gw;
} net_cfg_t;

/* ---- network diagnostics: ARP table, route table and lower-level cache -- */

#define NET_ARP_SLOTS          8
#define NET_ARP_TTL_MS         30000u /* 30 s at 100 Hz */
#define NET_ROUTE_MAX          4
#define NET_ROUTE_CACHE_SLOTS  8
#define NET_ROUTE_CACHE_TTL_MS 30000u

#define NET_ARP_FLAG_VALID   0x01u
#define NET_ARP_FLAG_GATEWAY 0x02u

#define NET_ROUTE_FLAG_UP        0x01u
#define NET_ROUTE_FLAG_DEFAULT   0x02u
#define NET_ROUTE_FLAG_CONNECTED 0x04u
#define NET_ROUTE_FLAG_CACHE     0x08u

typedef struct {
  UINT32 ip;
  UINT8  mac[6];
  UINT8  flags;
  UINT8  pad;
  UINT32 age_ms;
  UINT32 ttl_ms;
  UINT32 hits;
  UINT32 slot;
} net_arp_info_t;

typedef struct {
  UINT32 dest;
  UINT32 mask;
  UINT32 gateway;
  UINT32 metric;
  UINT32 flags;
  UINT32 age_ms; /* 0 for a routing-table entry, age since cached for a cache hit */
  UINT32 hits;   /* lookup hits captured by the route cache */
  char   iface[12];
  UINT8  prefix; /* prefix length (number of mask bits) */
  UINT8  pad[3];
} net_route_info_t;

typedef struct {
  UINT32 arp_entries;
  UINT32 arp_capacity;
  UINT32 arp_hits;
  UINT32 arp_misses;
  UINT32 arp_learns;
  UINT32 arp_expired;
  UINT32 arp_evictions;
  UINT32 arp_flushes;
  UINT32 route_entries;
  UINT32 route_capacity;
  UINT32 route_cache_entries;
  UINT32 route_cache_capacity;
  UINT32 route_hits;
  UINT32 route_misses;
  UINT32 route_flushes;
  UINT32 route_rebuilds;
  UINT32 route_generation;
  UINT32 reserved;
} net_diag_stats_t;

/* DHCP state machine states, also reported to the UI. */
#define NET_DHCP_IDLE    0u
#define NET_DHCP_WAIT    1u
#define NET_DHCP_BOUND   2u
#define NET_DHCP_FALLBACK 3u

/* Drivers register themselves here; the first one that reports UP becomes
 * the active link for the protocol stack. */
void net_register(netdev_t *d);

/* Bring up PCI, probe the drivers, start DHCP (asynchronous). */
int net_init(void);
/* Timer tick: poll the active device and run the protocol timers. */
void net_tick(void);

int       net_count(void);
netdev_t *net_dev(int i);
netdev_t *net_active(void);
/* Sum of received/transmitted Ethernet frame bytes over all registered
 * devices since boot, for the task manager's live network graph. */
void net_io_stats(UINT64 *rx_bytes, UINT64 *tx_bytes);
const net_cfg_t *net_cfg(void);
UINT8     net_dhcp_state(void);
UINT32    net_dhcp_leased_ms(void);
const char *net_link_name(UINT8 link);
const char *net_state_name(UINT8 state);

/* Network diagnostics. Snapshot functions fill up to `max` entries and return
 * the total number of live entries (so a paged client can size its list). An
 * `out == 0` or `max == 0` call is a pure count. */
UINT32 net_arp_snapshot(net_arp_info_t *out, UINT32 max);
UINT32 net_arp_flush(void);
UINT32 net_route_snapshot(net_route_info_t *out, UINT32 max);
UINT32 net_route_cache_snapshot(net_route_info_t *out, UINT32 max);
UINT32 net_route_flush(void);
UINT32 net_route_lookup(UINT32 dst);
void   net_route_rebuild(void);
void   net_diag_stats(net_diag_stats_t *out);

/* ICMP echo: starts a request; result is latched for the UI. */
int  net_ping(UINT32 ip);
int  net_ping_status(void); /* 0 idle, 1 ARP, 2 sent, 3 ok, 4 timeout */
UINT32 net_ping_rtt_ms(void);
UINT32 net_ping_target(void);

/* Minimal TCP client used by the "network" app's echo test. */
int  net_tcp_test(UINT32 ip, UINT16 port);
int  net_tcp_status(void);  /* 0 idle, 1 connecting, 2 ok, 3 failed */
UINT32 net_tcp_bytes(void);

/* The same client, generalised: connect, push one request, collect the reply
 * into a fixed buffer. One session at a time, no window scaling. */
#define NET_TCP_RX_CAP 4096u
#define NET_TCP_TX_CAP 192u

#define NET_TCP_IDLE   0u
#define NET_TCP_WAIT   1u /* ARP / SYN */
#define NET_TCP_OPEN   2u
#define NET_TCP_CLOSED 3u /* peer sent FIN, reply is complete */
#define NET_TCP_FAIL   4u

int          net_tcp_open(UINT32 ip, UINT16 port, const UINT8 *tx, UINT32 txlen);
void         net_tcp_close(void);
int          net_tcp_phase(void);
/* Return of the last transmit attempt (0 sent, <0 net_send_ip failure such as
 * an ARP miss). Lets a waiting caller log whether its SYN left the host. */
int          net_tcp_tx_rc(void);
/* Retransmit the pending SYN at most every 250 ms, paced by the caller's own
 * clock; needed because the tick-driven retry cannot fire inside a syscall. */
void         net_tcp_kick(UINT64 now_us);
UINT32       net_tcp_rx_len(void);
const UINT8 *net_tcp_rx_data(void);

/* Streaming extensions for TLS: send arbitrary bytes in <=MSS segments and
 * consume received bytes so the buffer drains as the peer is read. */
int  net_tcp_send(const UINT8 *data, UINT32 len);
void net_tcp_consume(UINT32 n);

/* ---- built-in FTP server (passive mode, anonymous login) ---------------- */

typedef struct {
  UINT32 active;
  UINT32 port;
  UINT32 data_connected;
  UINT32 commands;
  UINT32 files_sent;
  UINT32 files_recv;
} user_ftp_status_t;

int    net_ftp_start(UINT16 port);   /* 0 ok, -1 no active NIC */
void   net_ftp_stop(void);
int    net_ftp_active(void);
UINT16 net_ftp_port(void);
UINT32 net_ftp_commands(void);
UINT32 net_ftp_files_sent(void);
UINT32 net_ftp_files_recv(void);
int    net_ftp_data_connected(void);
void   net_ftp_input(const UINT8 *p, UINT32 len, UINT32 src);
void   net_ftp_tick(void);

/* ---- built-in SMB2/SMB 2.1 file server (port 445) ---------------------- */

typedef struct {
  UINT32 active;
  UINT32 port;
  UINT32 connected;
  UINT32 connections;
  UINT32 requests;
  UINT32 reads;
  UINT32 writes;
  UINT32 dialect;
} user_smb_status_t;

int    net_smb_start(UINT16 port);   /* 0 ok, -1 no active NIC */
void   net_smb_stop(void);
int    net_smb_active(void);
UINT16 net_smb_port(void);
int    net_smb_connected(void);
UINT32 net_smb_connections(void);
UINT32 net_smb_requests(void);
UINT32 net_smb_reads(void);
UINT32 net_smb_writes(void);
UINT32 net_smb_dialect(void);
void   net_smb_input(const UINT8 *p, UINT32 len, UINT32 src);
void   net_smb_tick(void);

/* ---- DNS: one A query over UDP ---------------------------------------- */

/* Fixed local port for the single outstanding query; UDP replies are matched
 * on it in net_udp_input(). */
#define NET_DNS_LOCAL_PORT 5353u

void   net_dns_set_server(UINT32 ip);UINT32 net_dns_server(void);
/* 0 = query started, -1 = no link or no server configured. */
int    net_dns_resolve(const char *name);
/* Names that must not reach the resolver: an IPv4 literal (a fourth dot is the
 * root suffix, RFC 3986 3.2.2) and "localhost"/"localhost." (RFC 6761 6.5, the
 * loopback interface). 1 = `out` holds the address in kernel byte order, 0 = the
 * name has to go through the resolver. */
int    net_host_addr(const char *name, UINT32 *out);
int    net_dns_status(void); /* 0 idle, 1 running, 2 ok, 3 failed,
                              * 4 truncated answer, finish it with net_dns_tcp() */
UINT32 net_dns_addr(void);
/* Retry a truncated (TC) query over TCP and latch the outcome. 0 = resolved
 * (status 2), -1 = failed (status 3). Runs the network itself, so it must be
 * called from a task context that is already waiting for the answer - never
 * from inside net_tick(). */
int    net_dns_tcp(void);
/* A reply only counts when it comes from the server that was asked, from the
 * resolver's port (53) back to NET_DNS_LOCAL_PORT: `src`/`sport` are the
 * sender's IP and UDP source port. */
void   net_dns_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport);
void   net_dns_tick(void);
/* Resend the query in flight (1 when one was resent). For a caller waiting on
 * the answer in its own context, where the tick's retry may not run. */
int    net_dns_kick(void);

/* ---- SNTP: automatic wall-clock sync from ntp.aliyun.com --------------- */

/* Fixed local UDP port for the one outstanding NTP query. */
#define NET_NTP_LOCAL_PORT 12345u

/* Started after net_init(); driven from net_tick(). Resolves the server via
 * DNS once, keeps the address cached, then re-syncs hourly. */
void net_ntp_init(void);
void net_ntp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport);
void net_ntp_tick(void);
int  net_ntp_status(void); /* 0 off, 1 link, 2 dns, 3 sent, 4 waiting, 5 synced */
UINT32 net_ntp_server(void);

/* ---- NCSI: is the machine really on the internet? --------------------- */

#define NET_NCSI_IDLE         0u
#define NET_NCSI_DNS          1u
#define NET_NCSI_TCP          2u
#define NET_NCSI_HTTP         3u
#define NET_NCSI_OK           4u
#define NET_NCSI_FAIL_LINK    5u
#define NET_NCSI_FAIL_DNS     6u
#define NET_NCSI_FAIL_TCP     7u
#define NET_NCSI_FAIL_HTTP    8u
#define NET_NCSI_FAIL_TIMEOUT 9u

/* GET http://ncsi.novus-os.ryzn.pro/connecttest.txt, then latch the verdict
 * (NET_NCSI_OK or a NET_NCSI_FAIL_*). Re-entrant calls are refused while a
 * check is in flight. */
int         net_ncsi_check(void);
int         net_ncsi_status(void);
UINT16      net_ncsi_http_code(void);
UINT32      net_ncsi_elapsed_ms(void);
const char *net_ncsi_status_name(void);
void        net_ncsi_tick(void);

/* ---- generic application-protocol transport (SYS_NETPROTO) ------------ */

#define NETPROTO_MODE_TCP 0u
#define NETPROTO_MODE_UDP 1u
#define NETPROTO_TX_MAX   512u
#define NETPROTO_RX_MAX   8192u
#define NETPROTO_HOST_MAX 64u
#define NETPROTO_UDP_LOCAL_PORT 40001u

typedef struct __attribute__((packed)) {
  UINT32 mode;
  UINT16 port;
  UINT16 reserved0;
  UINT32 timeout_ms;
  UINT32 tx_len;
  char   host[NETPROTO_HOST_MAX];
  UINT8  tx[NETPROTO_TX_MAX];
} user_netproto_req_t;

int  net_proto_tcp(UINT32 dst, UINT16 dport, const UINT8 *tx, UINT32 txlen,
                   UINT8 *rx, UINT32 cap, UINT32 timeout_ms);
int  net_proto_udp(UINT32 dst, UINT16 dport, const UINT8 *tx, UINT32 txlen,
                   UINT8 *rx, UINT32 cap, UINT32 timeout_ms);
void net_proto_udp_input(const UINT8 *p, UINT32 len, UINT32 src, UINT16 sport);

/* Used by the protocol modules. */
int net_send_frame(const UINT8 *frame, UINT32 len);
int net_send_ip(UINT32 dst, UINT8 proto, const UINT8 *payload, UINT32 len);
void net_log(void);

/* Protocol entry points, called from net.c's dispatcher. */
void net_arp_input(const UINT8 *p, UINT32 len);
int  net_arp_lookup(UINT32 ip, UINT8 *mac);
void net_arp_request(UINT32 ip);
void net_arp_tick(void);
void net_icmp_input(const UINT8 *p, UINT32 len, UINT32 src);
void net_icmp_tick(void);
void net_udp_input(const UINT8 *p, UINT32 len, UINT32 src);
/* Receive accounting for the IPv4 fragment path: datagrams reassembled and
 * handed up, fragments (or whole datagrams) refused, and datagrams dropped for
 * an overlap. See net_frag_input() in net.c. */
void net_frag_stats(UINT32 *assembled, UINT32 *dropped, UINT32 *overlap);
/* Drop a reassembly in flight whose last fragment never came. Called from
 * net_tick so a lost tail does not keep the one slot busy forever. */
void net_frag_tick(void);
/* Receive accounting for the UDP path: datagrams dispatched to a parser, ones
 * whose header length did not match the segment, and ones whose checksum did
 * not verify. A zero checksum means "not computed" and is accepted, so these
 * three add up to every datagram that reached net_udp_input(). */
void net_udp_stats(UINT32 *ok, UINT32 *bad_len, UINT32 *bad_csum);
void net_dhcp_input(const UINT8 *p, UINT32 len);
void net_dhcp_tick(void);
void net_dhcp_start(void);
void net_dhcp_apply(UINT32 ip, UINT32 mask, UINT32 gw);
/* Drop the lease: address, mask and gateway go back to "not configured". Used
 * when the server NAKs the address or the lease runs out, so a stale address
 * is not kept in use while a new one is negotiated. */
void net_dhcp_release(void);
void net_tcp_input(const UINT8 *p, UINT32 len, UINT32 src);
void net_tcp_tick(void);
int  net_udp_send(UINT32 dst, UINT16 sport, UINT16 dport, const UINT8 *data,
                  UINT32 len);

/* Driver probes. Each returns 0 when it took the device. */
int net_e1000_probe(void);
int net_igb_probe(void);
int net_virtio_probe(void);
int net_rtl8139_probe(void);
int net_rtl8168_probe(void);
int net_ne2k_probe(void);
int net_wifi_probe(void);

/* ---- PCI identity table (net_ids.c) ----------------------------------- */

/* Which driver family owns this vendor/device pair, or NET_FAMILY_NONE. */
UINT8 net_id_family(UINT16 vendor, UINT16 device);
/* Marketing name of the controller, or 0 when the ID is not in the table. */
const char *net_id_name(UINT16 vendor, UINT16 device);
/* A short fallback name derived from the vendor ID, for unknown devices. */
const char *net_vendor_name(UINT16 vendor);
/* Copy at most `cap` bytes of `s` into dst and always terminate it. */
void net_strcpy(char *dst, UINT32 cap, const char *s);

#endif /* NOVUS_NET_H */
