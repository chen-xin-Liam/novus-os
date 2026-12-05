/**
 * Novus OS - the single service entry.
 *
 * The port is a service port: a request that arrives here is handled in
 * the caller's context, and the result is written into the caller's own
 * memory. Nothing is queued, so the caller's inbox stays free for the
 * window events that belong there.
 *
 * Before a request runs, the layer answers two questions:
 *
 *   - Who is asking? The sender of the message is a pid; the pid has a
 *     UID; the UID has a capability set.
 *   - May it? Every operation belongs to a capability, and an operation
 *     without one is open to every program.
 *
 * The answer decides the request's fate: refused requests are counted and
 * reported once, never silently dropped.
 */

#include "kernel.h"
#include "ipc.h"
#include "sched.h"
#include "svc.h"
#include "uid.h"

static UINT64 g_svc_port;
static UINT32 g_svc_calls;
static UINT32 g_svc_refused;

UINT32 svc_call_count(void) { return g_svc_calls; }
UINT32 svc_refused_count(void) { return g_svc_refused; }

int svc_is_transport(UINT32 op) {
  /* The transport is what an application needs before it can do anything
   * else: hand over the CPU, sleep, leave, and the two IPC calls that
   * carry the request and the reply. The two output primitives and the
   * compatibility gate stay here as well: the kernel's own trampolines
   * (a NUC program that prints on exit) and the WOW64 gate use them
   * without an identity to check. */
  return op == SYS_YIELD || op == SYS_SLEEP || op == SYS_EXIT ||
         op == SYS_IPC_SEND || op == SYS_IPC_RECV || op == SYS_IPC_LOOKUP ||
         op == SYS_IPC_STATS || op == SYS_WRITE || op == SYS_CONSOLE ||
         op == SYS_WIN32 ||
         /* fork must see the caller's real trap frame, not the synthetic
          * one the service layer builds; wait shares its exit-status
          * rewrite. Both are process primitives, not services. */
         op == SYS_FORK || op == SYS_WAIT;
}

UINT32 svc_cap_for_op(UINT32 op) {
  switch (op) {
  case SYS_OPEN:
  case SYS_READ:
  case SYS_FWRITE:
  case SYS_CLOSE:
  case SYS_STAT:
  case SYS_OPENDIR:
  case SYS_READDIR:
  case SYS_MKDIR:
  case SYS_UNLINK:
  case SYS_RENAME:
  case SYS_MOUNT:
  case SYS_UMOUNT:
  case SYS_MOUNTS:
    return UID_CAP_FS;
  case SYS_MMAP:
  case SYS_MUNMAP:
    return UID_CAP_MEM;
  case SYS_VMEM_ALLOC:
  case SYS_VMEM_FREE:
  case SYS_VMEM_MAP:
  case SYS_VMEM_GRANT:
  case SYS_SURFACE_PRESENT:
  case SYS_WAIT_VSYNC:
  case SYS_SET_EXCLUSIVE:
  case SYS_SET_CURSOR:
  case SYS_DWM_QUERY:
  case SYS_SET_MODE:
  case SYS_GFX3D_DRAW:
  case SYS_GFX3D_QUERY:
    return UID_CAP_GPU;
  case SYS_POWEROFF:
  case SYS_REBOOT:
    return UID_CAP_POWER;
  case SYS_SESSION:
    return UID_CAP_SESSION;
  case SYS_SETUP:
  case SYS_PE32_EXEC:
    return UID_CAP_INSTALL;
  case SYS_UPDATE:
    return UID_CAP_UPDATE;
  case SYS_HTTPS:
    return UID_CAP_NET;
  case SYS_WIN32:
    return UID_CAP_WIN32;
  default:
    return 0u; /* open to every program: logging, pid, console */
  }
}

static void svc_report_refusal(UINT64 sender, UINT32 op, UINT32 cap) {
  g_svc_refused++;
  if (g_svc_refused <= 8u) {
    kputs("[SVC] refused op=");
    kputs_hex((UINT64)op);
    kputs(" sender=");
    kputs_hex(sender);
    kputs(" needs cap=");
    kputs_hex((UINT64)cap);
    kputs("\n");
  } else if (g_svc_refused == 9u) {
    kputs("[SVC] further refusals suppressed\n");
  }
}

/* The request handler. It runs in the caller's context: the caller's
 * address space is the one that is installed, so the operation writes into
 * the caller's buffers exactly as it did through the trap. */
static void svc_handle(UINT64 dst_port, UINT64 sender, UINT16 type,
                       UINT16 flags, const void *payload, UINT32 len,
                       void *ctx) {
  svc_req_t   req;
  task_t     *t;
  uid_t       uid;
  UINT32      cap;
  INT64       result;
  INT64       status;

  (void)dst_port;
  (void)flags;
  (void)ctx;
  if (type != SVC_REQ || payload == 0 || len < sizeof(req)) {
    return;
  }
  memcpy(&req, payload, sizeof(req));
  g_svc_calls++;

  t = sched_find_pid(sender);
  if (t == 0) {
    return;
  }
  uid = (uid_t)t->uid;

  /* Transport operations have their own ABI on the trap path. Allowing
   * them here would let a hand-built request park the caller, rewind a
   * synthetic frame or exit through a path that has no caller context. */
  if (svc_is_transport(req.op) != 0) {
    svc_report_refusal(sender, req.op, 0u);
    status = -1;
    (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
    return;
  }

  /* A compatibility process is held to its own gate: it may reach the
   * Win32 call and nothing else, even when it learns the native numbers. */
  if ((t->abi == TASK_ABI_WIN32 || t->abi == TASK_ABI_WOW32) &&
      req.op != SYS_WIN32 && req.op != SYS_EXIT) {
    svc_report_refusal(sender, req.op, 0u);
    status = -1;
    (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
    return;
  }

  cap = svc_cap_for_op(req.op);
  if (cap != 0u && uid_has(uid, cap) == 0) {
    svc_report_refusal(sender, req.op, cap);
    status = -1;
    (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
    return;
  }

  /* Memory and graphics objects also have a budget, not just a capability.
   * Each object an application creates consumes one slot of its UID; a
   * failed allocation gives the slot back. */
  if (req.op == SYS_VMEM_ALLOC && uid_charge_vmem(uid) == 0) {
    svc_report_refusal(sender, req.op, UID_CAP_GPU);
    status = -1;
    (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
    return;
  }
  /* Anonymous mappings count against the UID's page budget. Without this
   * any application could map the whole of physical memory in a loop. */
  if (req.op == SYS_MMAP) {
    UINT32 pages = (UINT32)((req.a + 4095u) / 4096u);

    if (req.a == 0u || pages == 0u || uid_charge_mem(uid, pages) == 0) {
      svc_report_refusal(sender, req.op, UID_CAP_MEM);
      status = -1;
      (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
      return;
    }
  }
  result = svc_invoke(req.op, req.a, req.b, req.c, req.d);
  if (req.op == SYS_MMAP) {
    UINT32 pages = (UINT32)((req.a + 4095u) / 4096u);

    if (result <= 0) {
      uid_release_mem(uid, pages);
    }
  }
  if (req.op == SYS_MUNMAP && result == 0) {
    UINT32 pages = (UINT32)((req.b + 4095u) / 4096u);

    uid_release_mem(uid, pages);
  }
  if (req.op == SYS_VMEM_ALLOC && result == 0) {
    uid_release_vmem(uid);
  }
  if (req.op == SYS_VMEM_FREE && result == 0) {
    uid_release_vmem(uid);
  }
  status = result;
  if (req.out != 0u) {
    (void)user_copy(t->cr3, req.out, &status, sizeof(status), 1);
  }
}

void svc_init(void) {
  int rc;

  g_svc_port = 0u;
  g_svc_calls = 0u;
  g_svc_refused = 0u;
  rc = ipc_port_create(SVC_PORT_NAME, 0u, 0u, &g_svc_port);
  if (rc != IPC_OK) {
    kputs("[SVC] ERROR: the service port could not be created\n");
    return;
  }
  (void)ipc_port_set_handler(g_svc_port, svc_handle, 0);
  kputs("[SVC] single service entry ready on port \"");
  kputs(SVC_PORT_NAME);
  kputs("\"\n");
}
