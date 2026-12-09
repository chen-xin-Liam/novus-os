/**
 * Novus OS - IPC message queues (M6, README part 10.2-10.3).
 *
 * Static everything: a port table, a bounded ring per port, no allocation
 * on the send path, so a misbehaving client can only fill its own queue
 * and is then told IPC_EBUSY.
 */

#include "kernel.h"
#include "ipc.h"
#include "sched.h"

typedef struct {
  UINT8     used;
  char      name[IPC_NAME_MAX];
  UINT64    id;
  UINT64    owner;
  UINT32    head;
  UINT32    tail;
  UINT32    count;
  UINT32    dropped; /* refusals this port has handed back, cumulated */
  /* A service port: the message is handed to the handler in the sender's
   * context instead of being queued. The handler runs with the caller's
   * address space, so it can write straight into the caller's buffers -
   * what a syscall did, without a syscall. */
  ipc_handler_fn handler;
  void         *handler_ctx;
  ipc_msg_t q[IPC_QUEUE_LEN];
} ipc_port_t;

static ipc_port_t  g_ports[IPC_MAX_PORTS];
static ipc_stats_t g_stats;
/* Sender-side keystroke probe: which task to timestamp and how many lines
 * are left. See ipc_probe_sender(). */
static UINT64      g_probe_sender;
static UINT32      g_probe_left;
static UINT64      g_next_id = IPC_PORT_BASE;

/* FNV-1a over the fields the kernel owns plus the payload. Cheap, and it
 * exists to catch a torn queue entry, not to stop a forger - a forger
 * never gets to write the header. */
static UINT32 ipc_checksum(const ipc_hdr_t *h, const UINT8 *payload) {
  UINT32        sum = 0x811C9DC5u;
  UINT32        i;
  const UINT8  *b = (const UINT8 *)h;

  for (i = 0; i < IPC_HDR_SIZE - 4u; i++) { /* everything but the checksum */
    sum = (sum ^ b[i]) * 0x01000193u;
  }
  for (i = 0; i < h->len && i < IPC_PAYLOAD_MAX; i++) {
    sum = (sum ^ payload[i]) * 0x01000193u;
  }
  return sum;
}

static ipc_port_t *port_by_id(UINT64 id) {
  UINT32 i;

  for (i = 0; i < IPC_MAX_PORTS; i++) {
    if (g_ports[i].used && g_ports[i].id == id) {
      return &g_ports[i];
    }
  }
  return 0;
}

void ipc_init(void) {
  memset(g_ports, 0, sizeof(g_ports));
  memset(&g_stats, 0, sizeof(g_stats));
  g_next_id = IPC_PORT_BASE;
  kputs("[IPC] message ports ready: queue ");
  kputs_hex(IPC_QUEUE_LEN);
  kputs(", payload ");
  kputs_hex(IPC_PAYLOAD_MAX);
  kputs(" bytes\n");
}

int ipc_port_create(const char *name, UINT64 owner, UINT64 id_hint,
                    UINT64 *out_id) {
  ipc_port_t *p = 0;
  UINT32      i;

  for (i = 0; i < IPC_MAX_PORTS; i++) {
    if (!g_ports[i].used) {
      p = &g_ports[i];
      break;
    }
  }
  if (p == 0) {
    return IPC_EBUSY;
  }
  memset(p, 0, sizeof(*p));
  p->used = 1;
  p->owner = owner;
  p->id = (id_hint != 0) ? id_hint : g_next_id++;
  if (name != 0) {
    for (i = 0; i + 1u < IPC_NAME_MAX && name[i] != '\0'; i++) {
      p->name[i] = name[i];
    }
    p->name[i] = '\0';
    /* One line per named port, so a "[IPC] full target=0x…" line in the
     * same log can be turned back into a service name without guessing. */
    kputs("[IPC] port \"");
    kputs(p->name);
    kputs("\" id=");
    kputs_hex(p->id);
    kputs(" owner=");
    kputs_hex(owner);
    kputs("\n");
  }
  if (out_id != 0) {
    *out_id = p->id;
  }
  return IPC_OK;
}

int ipc_port_lookup(const char *name, UINT64 *out_id) {
  UINT32 i;

  if (name == 0) {
    return IPC_ENOENT;
  }
  for (i = 0; i < IPC_MAX_PORTS; i++) {
    const char *a = g_ports[i].name;
    const char *b = name;

    if (!g_ports[i].used || g_ports[i].name[0] == '\0') {
      continue;
    }
    while (*a != '\0' && *a == *b) {
      a++;
      b++;
    }
    if (*a == '\0' && *b == '\0') {
      if (out_id != 0) {
        *out_id = g_ports[i].id;
      }
      return IPC_OK;
    }
  }
  return IPC_ENOENT;
}

/* One-shot dump of the port table. Called once the desktop is up: with
 * "[IPC] full target=0x…" lines in the same log and the id/owner of every
 * port here, the target stops being a hex number nobody can name. */
void ipc_dump_ports(void) {
  UINT32 i;

  kputs("[IPC] port table:\n");
  for (i = 0; i < IPC_MAX_PORTS; i++) {
    const ipc_port_t *p = &g_ports[i];

    if (!p->used) {
      continue;
    }
    kputs("[IPC]  idx=");
    kputs_hex(i);
    kputs(" id=");
    kputs_hex(p->id);
    kputs(" owner=");
    kputs_hex(p->owner);
    kputs(" queued=");
    kputs_hex(p->count);
    kputs(" refused=");
    kputs_hex(p->dropped);
    if (p->name[0] != '\0') {
      kputs(" name=");
      kputs(p->name);
    }
    kputs("\n");
  }
}

int ipc_task_attach(UINT64 pid) {
  UINT64 id = 0;
  /* Port id 0 is the recv ABI's "my inbox" sentinel, so pid 0 (the idle
   * task) gets a different one. Nothing ever answers it: the shell is a
   * client of the WM inside the kernel, never over IPC. */
  int    rc = ipc_port_create(0, pid, (pid != 0u) ? pid : IPC_PORT_BASE - 1u,
                              &id);

  if (rc != IPC_OK) {
    kputs("[IPC] warning: no inbox for pid ");
    kputs_hex(pid);
    kputs("\n");
  }
  return rc;
}

void ipc_owner_exit(UINT64 pid) {
  UINT32 i;

  /* Owner 0 means a kernel service (svc, sysinfo, nwm, dwm), not the idle
   * task's inbox - the idle task uses its pid as an owner. A task exiting
   * must never destroy those ports; they live until shutdown. */
  if (pid == 0u) {
    return;
  }
  for (i = 0; i < IPC_MAX_PORTS; i++) {
    if (g_ports[i].used && g_ports[i].owner == pid) {
      memset(&g_ports[i], 0, sizeof(g_ports[i]));
    }
  }
}

int ipc_port_set_handler(UINT64 port, ipc_handler_fn fn, void *ctx) {
  ipc_port_t *p = port_by_id(port);

  if (p == 0) {
    return IPC_ENOENT;
  }
  p->handler = fn;
  p->handler_ctx = ctx;
  return IPC_OK;
}

int ipc_send(UINT64 dst_port, UINT64 sender, UINT16 type, UINT16 flags,
             const void *payload, UINT32 len) {
  ipc_port_t *p = port_by_id(dst_port);
  ipc_msg_t  *m;
  UINT32      next;

  if (g_probe_left != 0u && sender == g_probe_sender) {
    g_probe_left--;
    kputs("[IPS] send type=");
    kputs_hex(type);
    kputs(" t=");
    kputs_hex(sched_ticks());
    kputs("\n");
  }
  if (p == 0) {
    return IPC_ENOENT;
  }
  if (len > IPC_PAYLOAD_MAX) {
    g_stats.bad++;
    return IPC_EMSGSIZE;
  }
  /* A service port answers in the caller's context: the request is handed
   * to the handler, which writes the result straight into the caller's
   * memory. Nothing is queued, so the caller's inbox keeps only the
   * messages meant for it (window events), and the caller does not wait
   * for a scheduler tick to have the answer. */
  if (p->handler != 0) {
    g_stats.sent++;
    p->handler(dst_port, sender, type, flags, payload, len, p->handler_ctx);
    return IPC_OK;
  }
  /* One slot is always kept free so head == tail can never mean both
   * "empty" and "full". */
  next = (p->head + 1u) % IPC_QUEUE_LEN;
  if (next == p->tail) {
    /* First refusals only: a client retrying a full queue can produce tens
     * of thousands per second, and the one thing worth knowing is who it is
     * (sender), which port is full (target) and what kind of traffic it is.
     * Sixteen lines are enough to see it in a serial log. */
    if (p->dropped == 0u && g_stats.dropped < 16u) {
      kputs("[IPC] full target=");
      kputs_hex(dst_port);
      kputs(" sender=");
      kputs_hex(sender);
      kputs(" type=");
      kputs_hex(type);
      kputs("\n");
    }
    g_stats.dropped++;
    p->dropped++;
    return IPC_EBUSY;
  }
  m = &p->q[p->head];
  memset(m, 0, sizeof(*m));
  m->hdr.magic = IPC_MAGIC;
  m->hdr.type = type;
  m->hdr.flags = flags;
  m->hdr.sender = sender;
  m->hdr.target = dst_port;
  m->hdr.len = len;
  if (payload != 0 && len > 0u) {
    memcpy(m->payload, payload, len);
  }
  m->hdr.checksum = ipc_checksum(&m->hdr, m->payload);
  p->head = next;
  p->count++;
  g_stats.sent++;
  sched_wake_port(dst_port);
  return IPC_OK;
}

int ipc_try_recv(UINT64 port, ipc_msg_t *out) {
  ipc_port_t *p = port_by_id(port);
  ipc_msg_t  *m;

  if (p == 0) {
    return IPC_EBADF;
  }
  while (p->tail != p->head) {
    UINT32 want;

    m = &p->q[p->tail];
    /* Skip a torn entry rather than deliver it, then keep looking: one
     * corrupted message must not wedge the queue. */
    want = ipc_checksum(&m->hdr, m->payload);
    p->tail = (p->tail + 1u) % IPC_QUEUE_LEN;
    if (p->count > 0u) {
      p->count--;
    }
    if (m->hdr.magic != IPC_MAGIC || m->hdr.len > IPC_PAYLOAD_MAX ||
        want != m->hdr.checksum) {
      /* Two per boot on QEMU: worth naming, because a rejected message is
       * a request a client believes it delivered (a repaint that never
       * happens). Sixteen lines are enough to identify the sender. */
      if (g_stats.bad < 16u) {
        kputs("[IPC] bad target=");
        kputs_hex(port);
        kputs(" sender=");
        kputs_hex(m->hdr.sender);
        kputs(" type=");
        kputs_hex(m->hdr.type);
        kputs(" len=");
        kputs_hex(m->hdr.len);
        kputs(" magic=");
        kputs_hex(m->hdr.magic);
        kputs("\n");
      }
      g_stats.bad++;
      continue;
    }
    if (out != 0) {
      *out = *m;
    }
    g_stats.delivered++;
    return (int)m->hdr.len;
  }
  return IPC_EAGAIN;
}

int ipc_recv(UINT64 port, ipc_msg_t *out, int block) {
  int rc = ipc_try_recv(port, out);

  if (rc != IPC_EAGAIN) {
    return rc;
  }
  if (!block) {
    return IPC_EAGAIN;
  }
  if (sched_current() == 0) {
    return IPC_EAGAIN; /* no task to park (boot-time caller) */
  }
  g_stats.blocked++;
  sched_park(port, 500u); /* 5 s at 100 Hz, then ETIMEDOUT via wait_err */
  /* Checking for a message and going to sleep cannot be made one step here:
   * the timer that drives the WM can deliver a message between the empty
   * queue above and the park below, and sched_wake_port() then finds no
   * waiter (wait_port is still 0), so the wakeup is lost and the message
   * sits in the queue until the 5 s deadline expires. Re-check once: a
   * message that landed in that window is the answer we were waiting for,
   * and the park is undone instead of sleeping on it. */
  {
    int again = ipc_try_recv(port, out);

    if (again != IPC_EAGAIN) {
      g_stats.rescue++;
      sched_wake_port(port); /* clears wait_port/deadline, task is READY */
      return again;
    }
  }
  return IPC_ERETRY;
}

const ipc_stats_t *ipc_stats(void) { return &g_stats; }

/* A blocking receive whose park had already expired answered anyway: the
 * reply was queued the moment the deadline passed. Counted separately so a
 * machine where it happens often is visible in the stats line instead of
 * looking like a slow client. */
void ipc_note_late_delivery(void) { g_stats.late++; }

/* One task at a time; the next key re-arms it. Bounded so a chatty client
 * cannot flood the serial line. */
void ipc_probe_sender(UINT64 pid) {
  g_probe_sender = pid;
  g_probe_left = 40u;
}

/* ---- self test --------------------------------------------------------- */

static int check(int cond, const char *what) {
  if (!cond) {
    kputs("[IPC] FAIL: ");
    kputs(what);
    kputs("\n");
  }
  return cond;
}

void ipc_selftest(void) {
  UINT64     a = 0;
  UINT64     b = 0;
  UINT64     got = 0;
  ipc_msg_t  msg;
  UINT8      payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  UINT32     i;
  ipc_port_t *pa;
  int        pass = 1;
  int        rc;

  pass &= check(ipc_port_create("selftest.a", 0, 0, &a) == IPC_OK, "port a");
  pass &= check(ipc_port_create("selftest.b", 0, 0, &b) == IPC_OK, "port b");
  pass &= check(a != b, "distinct ids");
  pass &= check(ipc_port_lookup("selftest.a", &got) == IPC_OK && got == a,
                "lookup by name");
  pass &= check(ipc_port_lookup("nope", &got) == IPC_ENOENT, "lookup miss");

  /* Round trip, and the header the receiver sees. */
  memset(&msg, 0, sizeof(msg));
  rc = ipc_send(a, 42u, 0x1234u, IPC_F_SYNC, payload, 8u);
  pass &= check(rc == IPC_OK, "send");
  rc = ipc_recv(a, &msg, 0);
  pass &= check(rc == 8, "recv length");
  pass &= check(msg.hdr.magic == IPC_MAGIC, "magic");
  pass &= check(msg.hdr.type == 0x1234u && msg.hdr.flags == IPC_F_SYNC,
                "type/flags");
  pass &= check(msg.hdr.sender == 42u && msg.hdr.target == a, "identity");
  pass &= check(memcmp(msg.payload, payload, 8) == 0, "payload");

  /* Length limit. */
  pass &= check(ipc_send(a, 0, 1u, 0, payload,
                         IPC_PAYLOAD_MAX + 1u) == IPC_EMSGSIZE,
                "oversize refused");

  /* Flood protection: the queue stops at its documented depth. */
  for (i = 0; i < IPC_QUEUE_LEN; i++) {
    (void)ipc_send(a, 0, 2u, 0, payload, 4u);
  }
  pass &= check(ipc_send(a, 0, 2u, 0, payload, 4u) == IPC_EBUSY,
                "queue full refuses");
  for (i = 0; i < IPC_QUEUE_LEN; i++) {
    (void)ipc_try_recv(a, &msg);
  }

  /* Corruption is detected, not delivered. */
  (void)ipc_send(b, 0, 3u, 0, payload, 4u);
  pa = port_by_id(b);
  if (pa != 0) {
    pa->q[pa->tail].payload[0] ^= 0xFFu;
  }
  pass &= check(ipc_recv(b, &msg, 0) == IPC_EAGAIN, "corrupt entry dropped");

  pass &= check(ipc_send(0xDEADu, 0, 1u, 0, 0, 0) == IPC_ENOENT,
                "unknown port");
  pass &= check(ipc_recv(0xDEADu, &msg, 0) == IPC_EBADF, "unknown recv");

  /* Give the table slots back: the boot-time self test must not eat into
   * the ports real clients need. */
  {
    ipc_port_t *p;

    p = port_by_id(a);
    if (p != 0) {
      memset(p, 0, sizeof(*p));
    }
    p = port_by_id(b);
    if (p != 0) {
      memset(p, 0, sizeof(*p));
    }
  }

  kputs("[IPC] selftest: ");
  kputs(pass ? "PASS" : "FAIL");
  kputs("\n");
}
