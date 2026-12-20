/**
 * Novus OS - DHCP client (M10).
 *
 * Four messages, one lease: DISCOVER -> OFFER -> REQUEST -> ACK, all
 * broadcast from 0.0.0.0:68 to 255.255.255.255:67, retried once a second
 * for eight seconds. If the server never answers (QEMU can be started
 * without its user-mode network) the client falls back to the same static
 * address the emulated network uses, and says so in the log.
 *
 * A lease is not the end of the conversation. Before it runs out the client
 * asks for the same address again - unicast in RENEWING at T1, broadcast in
 * REBINDING at T2 - and rediscovers only when the server refuses or the lease
 * lapses. Without that step a machine left running longer than the lease kept
 * using an address the server was free to hand to the next host.
 */

#include "kernel.h"
#include "sched.h"
#include "net.h"

#if CONFIG_NOVUS_NET

#define DHCP_MAGIC 0x63825363u
/* Option 51 carries 0xFFFFFFFF for "lease forever". */
#define DHCP_INFINITE 0xFFFFFFFFu
/* sched_ticks() counts 10 ms ticks, and so does every deadline below. */
#define DHCP_TICKS_PER_S 100u

#define OPT_PAD    0u
#define OPT_MASK   1u
#define OPT_ROUTER 3u
#define OPT_DNS    6u
#define OPT_LEASE  51u
#define OPT_TYPE   53u
#define OPT_SERVER 54u
#define OPT_T1     58u
#define OPT_T2     59u
#define OPT_END    255u

#define DHCP_DISCOVER 1u
#define DHCP_OFFER    2u
#define DHCP_REQUEST  3u
#define DHCP_ACK      5u
#define DHCP_NAK      6u

static UINT32 g_xid;
static UINT32 g_xid_seq;
static UINT8  g_tries;
static UINT32 g_deadline;
static UINT32 g_offered;
static UINT32 g_server;
static UINT8  g_phase; /* 1 = wait offer, 2 = wait ack (selecting) */

/*
 * Lease state, kept apart from the transaction state: after the ACK there is
 * no transaction in flight, but the address still has a deadline. g_renew is
 * 1 while a unicast RENEWING request is outstanding and 2 while a broadcast
 * REBINDING one is, which is what tells an ACK apart from a stray reply.
 */
static UINT8  g_bound;
static UINT8  g_renew;
static UINT32 g_lease_s;   /* option 51 as offered, seconds */
static UINT32 g_t1_s;      /* option 58, 0 when the server did not send one */
static UINT32 g_t2_s;      /* option 59, likewise */
static UINT32 g_renew_at;  /* all three in ticks, absolute */
static UINT32 g_rebind_at;
static UINT32 g_expire_at;
static UINT32 g_next_send;

/*
 * The client keeps only the current transaction identifier and offered
 * address/server, not a general lease-renewal state machine. Phase 1 accepts
 * an OFFER and advances to phase 2; only an ACK in phase 2 binds the address
 * and stops retries.
 */
static UINT32 get32be(const UINT8 *p) {
  return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) |
         p[3];
}

/* Wire bytes -> our address type (little endian, like NET_IP). */
static UINT32 ip_from_wire_le(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT8 *opt_put(UINT8 *p, UINT8 code, UINT8 len, const UINT8 *val) {
  UINT32 i;

  *p++ = code;
  *p++ = len;
  for (i = 0; i < len; i++) {
    *p++ = val[i];
  }
  return p;
}

/* Seconds as offered by the server into ticks, saturating instead of wrapping:
 * 40,000,000 s is already more than four centuries and no deadline that far
 * out can fire anyway. */
static UINT32 dhcp_ticks(UINT32 seconds) {
  if (seconds == DHCP_INFINITE) {
    return DHCP_INFINITE;
  }
  if (seconds > 40000000u) {
    seconds = 40000000u;
  }
  return seconds * DHCP_TICKS_PER_S;
}

/*
 * The three deadlines of the lease in hand. Options 58/59 win over the RFC
 * 2131 defaults (T1 = 0.5 * lease, T2 = 0.875 * lease), but only when they
 * actually sit inside the lease: a server that sends T1 >= T2 would otherwise
 * make the client rebind before it renews.
 */
static void dhcp_schedule(UINT32 now) {
  UINT32 lease = dhcp_ticks(g_lease_s);
  UINT32 t1;
  UINT32 t2;

  g_renew_at = 0u;
  g_rebind_at = 0u;
  g_expire_at = 0u;
  g_next_send = 0u;
  if (lease == DHCP_INFINITE || lease == 0u) {
    return;
  }
  t1 = (g_t1_s != 0u) ? dhcp_ticks(g_t1_s) : lease / 2u;
  t2 = (g_t2_s != 0u) ? dhcp_ticks(g_t2_s) : (lease / 8u) * 7u;
  if (t1 == 0u || t1 >= lease) {
    t1 = lease / 2u;
  }
  if (t2 <= t1 || t2 >= lease) {
    t2 = (lease / 8u) * 7u;
  }
  if (t2 <= t1) {
    t2 = t1 + 1u;
  }
  g_renew_at = now + t1;
  g_rebind_at = now + t2;
  g_expire_at = now + lease;
  g_next_send = g_renew_at;
}

static void dhcp_send(UINT8 type) {
  UINT8  msg[300];
  UINT8 *p = msg;
  UINT32 i;
  UINT8  opt;
  UINT32 dst = 0xFFFFFFFFu;

  for (i = 0; i < sizeof(msg); i++) {
    msg[i] = 0;
  }
  msg[0] = 1;    /* BOOTREQUEST */
  msg[1] = 1;    /* ethernet */
  msg[2] = 6;    /* hw length */
  for (i = 0; i < 4u; i++) {
    msg[4u + i] = (UINT8)(g_xid >> (24u - i * 8u));
  }
  /*
   * BROADCAST flag while the host has no address of its own. RFC 2131 4.1
   * lets a server unicast the OFFER and ACK to the address it is lending us
   * when this bit is clear, and this stack drops every datagram that is not
   * addressed to it or to the broadcast address - so on a real network the
   * offer never arrived and the boot log ended in the QEMU fallback address.
   * With the bit set the server has to broadcast, which works before the
   * stack knows its own address.
   */
  if (g_renew == 0u && net_cfg()->ip == 0u) {
    msg[10] = 0x80u;
  }
  /* RENEWING/REBINDING carry the address in hand; a selecting REQUEST does
   * not (its ciaddr stays zero and the wanted address travels in option 50). */
  if (g_renew != 0u) {
    UINT32 cur = net_cfg()->ip;

    for (i = 0; i < 4u; i++) {
      msg[12u + i] = (UINT8)(cur >> (i * 8u));
    }
  }
  {
    netdev_t *d = net_active();

    for (i = 0; i < 6u && d != 0; i++) {
      msg[28u + i] = d->mac[i]; /* chaddr */
    }
  }
  msg[236] = 0x63;
  msg[237] = 0x82;
  msg[238] = 0x53;
  msg[239] = 0x63;
  p = msg + 240;
  opt = type;
  p = opt_put(p, OPT_TYPE, 1, &opt);
  if (type == DHCP_REQUEST && g_renew == 0u) {
    /* Only the selecting REQUEST names the address and the server; a renewing
     * one must not, or a server that honours option 50 treats the request as a
     * fresh bind of an address it already leases to us. */
    p = opt_put(p, 50, 4, (const UINT8 *)&g_offered);
    p = opt_put(p, 54, 4, (const UINT8 *)&g_server);
  }
  {
    UINT8 params[6] = {OPT_MASK, OPT_ROUTER, OPT_DNS, OPT_LEASE, OPT_T1, OPT_T2};

    p = opt_put(p, 55, 6, params);
  }
  *p++ = OPT_END;
  if (g_renew == 1u && g_server != 0u) {
    dst = g_server; /* RENEWING: unicast, the server is still reachable */
  }
  (void)net_udp_send(dst, 68u, 67u, msg, (UINT32)(p - msg));
}

void net_dhcp_start(void) {
  /* The counter keeps two discoveries in the same tick from sharing an xid;
   * the clock keeps two boots from marching in lockstep. */
  g_xid_seq++;
  g_xid = (sched_ticks() * 2654435761u) ^ (g_xid_seq * 40503u) ^ 0x5A5A0000u;
  g_tries = 0;
  g_phase = 1;
  g_renew = 0;
  g_bound = 0;
  g_lease_s = 0;
  g_t1_s = 0;
  g_t2_s = 0;
  g_renew_at = 0;
  g_rebind_at = 0;
  g_expire_at = 0;
  g_next_send = 0;
  g_deadline = sched_ticks() + 100u;
  dhcp_send(DHCP_DISCOVER);
  kputs("[NET] dhcp discover\n");
}

void net_dhcp_tick(void) {
  UINT32 now;

  if (g_phase == 0u) {
    if (!g_bound) {
      return;
    }
    now = sched_ticks();
    if (g_expire_at == 0u) {
      return; /* infinite lease: nothing to renew, nothing to expire */
    }
    if (now >= g_expire_at) {
      /* The lease is gone: the address belongs to the server again, so it
       * cannot stay configured while we ask for a new one. */
      kputs("[NET] dhcp lease expired\n");
      net_dhcp_release();
      net_dhcp_start();
      return;
    }
    if (now < g_next_send) {
      return;
    }
    if (now >= g_rebind_at) {
      if (g_renew != 2u) {
        kputs("[NET] dhcp rebind\n");
      }
      g_renew = 2u;
    } else if (now >= g_renew_at) {
      if (g_renew != 1u) {
        kputs("[NET] dhcp renew\n");
      }
      g_renew = 1u;
    } else {
      return;
    }
    g_next_send = now + 100u;
    dhcp_send(DHCP_REQUEST);
    return;
  }
  if (sched_ticks() < g_deadline) {
    return;
  }
  if (++g_tries > 8u) {
    g_phase = 0; /* stop retransmitting: one fallback, not a loop */
    g_bound = 0;
    kputs("[NET] dhcp timeout, using the emulated-network defaults\n");
    /* QEMU's user-mode network answers DNS on the gateway address + 1. */
    net_dns_set_server(NET_IP(10, 0, 2, 3));
    net_dhcp_apply(NET_IP(10, 0, 2, 15), NET_IP(255, 255, 255, 0),
                   NET_IP(10, 0, 2, 2));
    return;
  }
  g_deadline = sched_ticks() + 100u;
  dhcp_send((g_phase == 1u) ? DHCP_DISCOVER : DHCP_REQUEST);
}

/*
 * Replies are matched to the active xid and DHCP magic cookie before options
 * can affect state. A NAK drops the lease and starts over; a renewal ACK
 * refreshes the deadlines for the address already in hand.
 */
void net_dhcp_input(const UINT8 *p, UINT32 len) {
  UINT32 off;
  UINT8  type = 0;
  UINT32 mask = 0;
  UINT32 gw = 0;
  UINT32 dns = 0;
  UINT32 lease = 0;
  UINT32 t1 = 0;
  UINT32 t2 = 0;
  UINT8  has_mask = 0;
  UINT8  has_gw = 0;
  UINT32 yiaddr;

  if (len < 240u || p[0] != 2u) {
    return;
  }
  if (get32be(p + 4) != g_xid) {
    return;
  }
  if (get32be(p + 236) != DHCP_MAGIC) {
    return;
  }
  yiaddr = ip_from_wire_le(p + 16);
  off = 240;
  while (off < len && p[off] != OPT_END) {
    UINT8 code = p[off];
    UINT8 olen;

    /* RFC 2132 3.1: pad is a single byte, code 0, with no length field.
     * Consuming a length byte for it swallowed the option that followed -
     * a pad in front of the router or DNS option lost it silently and the
     * lease came up with the compile-time defaults. */
    if (code == OPT_PAD) {
      off++;
      continue;
    }
    if (len - off < 2u) {
      break;
    }
    olen = p[off + 1u];
    if ((UINT32)olen > len - off - 2u) {
      break;
    }
    if (code == OPT_TYPE && olen >= 1u) {
      type = p[off + 2u];
    } else if (code == OPT_MASK && olen == 4u) {
      mask = ip_from_wire_le(p + off + 2u);
      has_mask = 1;
    } else if (code == OPT_ROUTER && olen >= 4u) {
      gw = ip_from_wire_le(p + off + 2u);
      has_gw = 1;
    } else if (code == OPT_SERVER && olen == 4u) {
      g_server = ip_from_wire_le(p + off + 2u);
    } else if (code == OPT_DNS && olen >= 4u) {
      dns = ip_from_wire_le(p + off + 2u); /* first server in the list */
    } else if (code == OPT_LEASE && olen == 4u) {
      lease = get32be(p + off + 2u);
    } else if (code == OPT_T1 && olen == 4u) {
      t1 = get32be(p + off + 2u);
    } else if (code == OPT_T2 && olen == 4u) {
      t2 = get32be(p + off + 2u);
    }
    off += (UINT32)olen + 2u;
  }

  if (type == DHCP_NAK) {
    /* The server refuses the address we hold (or asked for). Go back to the
     * beginning instead of retransmitting a REQUEST it will never accept
     * until the eight-try limit drops the host onto the QEMU fallback. */
    kputs("[NET] dhcp nak\n");
    g_phase = 0;
    g_bound = 0;
    g_renew = 0;
    net_dhcp_release();
    net_dhcp_start();
    return;
  }

  if (type == DHCP_OFFER && g_phase == 1u) {
    g_offered = yiaddr;
    g_phase = 2;
    g_tries = 0;
    g_deadline = sched_ticks() + 100u;
    kputs("[NET] dhcp offer\n");
    dhcp_send(DHCP_REQUEST);
  } else if (type == DHCP_ACK && (g_phase == 2u || g_renew != 0u)) {
    UINT32 addr;

    g_phase = 0; /* stop retransmitting; the lease is ours */
    g_bound = 1;
    g_renew = 0;
    g_tries = 0;
    if (lease != 0u) {
      g_lease_s = lease;
    }
    g_t1_s = t1;
    g_t2_s = t2;
    if (dns != 0u) {
      net_dns_set_server(dns);
    }
    /* A renewal ACK may leave yiaddr zero and omit the mask/router options;
     * whatever it does not name keeps the value already in use instead of
     * falling back to 255.255.255.0 and a zero gateway. */
    addr = (yiaddr != 0u) ? yiaddr : net_cfg()->ip;
    if (addr != 0u) {
      net_dhcp_apply(addr, has_mask ? mask : net_cfg()->mask,
                     has_gw ? gw : net_cfg()->gw);
    }
    dhcp_schedule(sched_ticks());
    kputs("[NET] dhcp bound, renew in ");
    kputs_dec((UINT64)(g_renew_at - sched_ticks()));
    kputs(" ticks\n");
  }
}

#else

void net_dhcp_start(void) {}
void net_dhcp_tick(void) {}
void net_dhcp_input(const UINT8 *p, UINT32 l) { (void)p; (void)l; }

#endif
