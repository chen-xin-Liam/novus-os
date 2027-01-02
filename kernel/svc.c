/**
 * Novus OS - the single service entry.
 *
 * The port is a service port: a request that arrives here is handled in
 * the caller's context, and the result is written into the caller's own
 * memory. Nothing is queued, so the caller's inbox stays free for the
 * window events that belong there.
 *
 * Before a request runs, the layer answers three questions:
 *
 *   - Is the number an operation at all, and is it on the right path?
 *   - Who is asking, and may it run this operation?
 *   - Are the pointer and length arguments safe to hand to a handler?
 *
 * The answers now come from one dense registry (g_svc_ops) instead of a
 * capability switch and a separate transport list. Every number in
 * 1..SVC_OP_MAX has a row; unassigned numbers say so explicitly. A refusal
 * carries a specific errno from errno.h so userland can tell a bad pointer
 * from a missing capability.
 */

#include "kernel.h"
#include "ipc.h"
#include "klog.h"
#include "hwcap.h"
#include "sched.h"
#include "svc.h"
#include "uid.h"
#include "vm.h"
#include "perm.h"

static UINT64 g_svc_port;
static UINT32 g_svc_calls;
static UINT32 g_svc_refused;

/* One row per operation number, indexed by that number. Row 0 is the
 * sentinel returned for an out-of-range lookup. Reserved rows 39 and
 * 44..59 are deliberate: 39 was the old 3D-draw number that collided with
 * sleep, and 44..59 were never assigned after diagnostics moved to 61.
 * Keeping the slots makes the range closed and the collision impossible to
 * reintroduce by accident. */
const svc_op_desc_t g_svc_ops[SVC_OP_MAX + 1u] = {
    [0] = {0u, "invalid", 0u, 0u, SVC_A_RESERVED, 0u},

    [SYS_YIELD] = {SYS_YIELD, "yield", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_WRITE] = {SYS_WRITE, "write", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_GETPID] = {SYS_GETPID, "getpid", 0u, 0u, SVC_A_OPAQUE, 0u},
    [SYS_IPC_SEND] = {SYS_IPC_SEND, "ipc_send", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_IPC_RECV] = {SYS_IPC_RECV, "ipc_recv", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_IPC_LOOKUP] = {SYS_IPC_LOOKUP, "ipc_lookup", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_IPC_STATS] = {SYS_IPC_STATS, "ipc_stats", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_OPEN] = {SYS_OPEN, "open", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_READ] = {SYS_READ, "read", UID_CAP_FS, 0u, SVC_A_READ_IO, FS_IO_MAX},
    [SYS_FWRITE] = {SYS_FWRITE, "fs_write", UID_CAP_FS, 0u, SVC_A_WRITE_IO, FS_IO_MAX},
    [SYS_CLOSE] = {SYS_CLOSE, "close", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_STAT] = {SYS_STAT, "stat", UID_CAP_FS, 0u, SVC_A_OUT_B_FIXED, FS_STAT_BYTES},
    [SYS_OPENDIR] = {SYS_OPENDIR, "opendir", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_READDIR] = {SYS_READDIR, "readdir", UID_CAP_FS, 0u, SVC_A_OUT_B_FIXED, FS_DIRENT_BYTES},
    [SYS_MKDIR] = {SYS_MKDIR, "mkdir", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_POWEROFF] = {SYS_POWEROFF, "power_off", UID_CAP_POWER, 0u, SVC_A_OPAQUE, 0u},
    [SYS_REBOOT] = {SYS_REBOOT, "power_reboot", UID_CAP_POWER, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SESSION] = {SYS_SESSION, "session", UID_CAP_SESSION, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SETUP] = {SYS_SETUP, "setup", UID_CAP_INSTALL, 0u, SVC_A_OPAQUE, 0u},
    [SYS_UNLINK] = {SYS_UNLINK, "unlink", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_RENAME] = {SYS_RENAME, "rename", UID_CAP_FS, 0u, SVC_A_CSTR_PAIR, FS_PATH_MAX},
    [SYS_MOUNT] = {SYS_MOUNT, "mount", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_UMOUNT] = {SYS_UMOUNT, "umount", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_MOUNTS] = {SYS_MOUNTS, "mounts", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_UPDATE] = {SYS_UPDATE, "update", UID_CAP_UPDATE, 0u, SVC_A_OPAQUE, 0u},
    [SYS_HTTPS] = {SYS_HTTPS, "https", UID_CAP_NET, 0u, SVC_A_OPAQUE, 0u},
    [SYS_CONSOLE] = {SYS_CONSOLE, "console", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_VMEM_ALLOC] = {SYS_VMEM_ALLOC, "vmem_alloc", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_VMEM_FREE] = {SYS_VMEM_FREE, "vmem_free", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_VMEM_MAP] = {SYS_VMEM_MAP, "vmem_map", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_VMEM_GRANT] = {SYS_VMEM_GRANT, "vmem_grant", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SURFACE_PRESENT] = {SYS_SURFACE_PRESENT, "surface_present", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_WAIT_VSYNC] = {SYS_WAIT_VSYNC, "wait_vsync", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SET_EXCLUSIVE] = {SYS_SET_EXCLUSIVE, "set_exclusive", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SET_CURSOR] = {SYS_SET_CURSOR, "set_cursor", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_DWM_QUERY] = {SYS_DWM_QUERY, "dwm_query", UID_CAP_GPU, 0u, SVC_A_OUT, 128u},
    [SYS_SET_MODE] = {SYS_SET_MODE, "set_mode", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_SLEEP] = {SYS_SLEEP, "sleep", 0u, 1u, SVC_A_OPAQUE, 0u},
    [39u] = {39u, "reserved-39", 0u, 0u, SVC_A_RESERVED, 0u},

    [SYS_WIN32] = {SYS_WIN32, "win32", UID_CAP_WIN32, 1u, SVC_A_OPAQUE, 0u},
    [SYS_PE32_EXEC] = {SYS_PE32_EXEC, "pe32_exec", UID_CAP_INSTALL, 0u, SVC_A_OPAQUE, 0u},
    [SYS_GFX3D_DRAW] = {SYS_GFX3D_DRAW, "gfx3d_draw", UID_CAP_GPU, 0u, SVC_A_OPAQUE, 0u},
    [SYS_GFX3D_QUERY] = {SYS_GFX3D_QUERY, "gfx3d_query", UID_CAP_GPU, 0u, SVC_A_OUT, 128u},

    /* The numbers 44..59 used to be reserved. Acceptance sections 2.3, 2.4
 * and 2.5 needed them: the process-control calls (signals, waitpid, exec,
 * threads), the clock calls and the filesystem calls that were missing. */
    [SYS_KILL] = {SYS_KILL, "kill", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_TGKILL] = {SYS_TGKILL, "tgkill", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_SIGACTION] = {SYS_SIGACTION, "sigaction", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_SIGPROCMASK] = {SYS_SIGPROCMASK, "sigprocmask", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_SIGPENDING] = {SYS_SIGPENDING, "sigpending", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_WAITPID] = {SYS_WAITPID, "waitpid", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_EXECVE] = {SYS_EXECVE, "execve", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_CLONE] = {SYS_CLONE, "clone", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_CLOCK_GETTIME] = {SYS_CLOCK_GETTIME, "clock_gettime", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_GETTIMEOFDAY] = {SYS_GETTIMEOFDAY, "gettimeofday", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_LINK] = {SYS_LINK, "link", UID_CAP_FS, 0u, SVC_A_CSTR_PAIR, FS_PATH_MAX},
    [SYS_OPENAT] = {SYS_OPENAT, "openat", UID_CAP_FS, 0u, SVC_A_OPENAT, FS_PATH_MAX},
    [SYS_PREAD] = {SYS_PREAD, "pread", UID_CAP_FS, 0u, SVC_A_READ_IO, FS_IO_MAX},
    [SYS_PWRITE] = {SYS_PWRITE, "pwrite", UID_CAP_FS, 0u, SVC_A_WRITE_IO, FS_IO_MAX},
    [SYS_FSYNC] = {SYS_FSYNC, "fsync", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_WORKRUN] = {SYS_WORKRUN, "workrun", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_EXIT] = {SYS_EXIT, "exit", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_DMESG] = {SYS_DMESG, "dmesg", UID_CAP_DIAG, 0u, SVC_A_OUT, KLOG_SNAPSHOT_CAP},
    [SYS_LSEEK] = {SYS_LSEEK, "lseek", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_PS] = {SYS_PS, "ps", UID_CAP_DIAG, 0u, SVC_A_OPAQUE, 0u},
    [SYS_MMAP] = {SYS_MMAP, "mmap", UID_CAP_MEM, 0u, SVC_A_OPAQUE, 0u},
    [SYS_MUNMAP] = {SYS_MUNMAP, "munmap", UID_CAP_MEM, 0u, SVC_A_OPAQUE, 0u},
    [SYS_FORK] = {SYS_FORK, "fork", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_WAIT] = {SYS_WAIT, "wait", 0u, 1u, SVC_A_OPAQUE, 0u},
    /* The clock's zone is a display preference, not a diagnostic. It used to
     * sit behind UID_CAP_DIAG, whose other members are the kernel log, the
     * process list and raw console input; that made the setting unreachable
     * from any GUI (settings, browser, the first-boot guide all got -6 back)
     * and would have handed them those three to get it. UID_CAP_TIME is the
     * narrow bit that only covers tz. */
    [SYS_TZ] = {SYS_TZ, "tz", UID_CAP_TIME, 0u, SVC_A_OPAQUE, 0u},
    [SYS_LOCALTIME] = {SYS_LOCALTIME, "localtime", 0u, 0u, SVC_A_FIXED_OUT, 8u},
    [SYS_FONT_TABLE] = {SYS_FONT_TABLE, "font_table", 0u, 0u, SVC_A_FIXED_OUT, 512u},
    [SYS_STATFS] = {SYS_STATFS, "statfs", UID_CAP_FS, 0u, SVC_A_OUT_B_FIXED, 32u},
    [SYS_READV] = {SYS_READV, "readv", UID_CAP_FS, 0u, SVC_A_IOV, FS_IOV_MAX},
    [SYS_WRITEV] = {SYS_WRITEV, "writev", UID_CAP_FS, 0u, SVC_A_IOV, FS_IOV_MAX},
    [SYS_FTRUNCATE] = {SYS_FTRUNCATE, "ftruncate", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_RMDIR] = {SYS_RMDIR, "rmdir", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_IOCTL] = {SYS_IOCTL, "ioctl", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_FSTAT] = {SYS_FSTAT, "fstat", UID_CAP_FS, 0u, SVC_A_OUT_B_FIXED, FS_STAT_BYTES},
    [SYS_TRUNCATE] = {SYS_TRUNCATE, "truncate", UID_CAP_FS, 0u, SVC_A_CSTR, FS_PATH_MAX},
    [SYS_DUP] = {SYS_DUP, "dup", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_DUP2] = {SYS_DUP2, "dup2", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_FCNTL] = {SYS_FCNTL, "fcntl", UID_CAP_FS, 0u, SVC_A_OPAQUE, 0u},
    [SYS_HWCAP] = {SYS_HWCAP, "hwcap", UID_CAP_DIAG, 0u, SVC_A_OUT, HWCAP_SNAPSHOT_CAP},
    [SYS_NCGL] = {SYS_NCGL, "ncgl", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_TUNE] = {SYS_TUNE, "tune", 0u, 0u, SVC_A_OPAQUE, 0u},
    [SYS_NVGPU] = {SYS_NVGPU, "nvgpu", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_SANDBOX] = {SYS_SANDBOX, "sandbox", 0u, 1u, SVC_A_OPAQUE, 0u},
    [SYS_NETPROTO] = {SYS_NETPROTO, "netproto", UID_CAP_NET, 1u, SVC_A_OPAQUE, 0u},
    [SYS_FTPD] = {SYS_FTPD, "ftpd", UID_CAP_NET, 1u, SVC_A_OPAQUE, 0u},
    [SYS_SMBD] = {SYS_SMBD, "smbd", UID_CAP_NET, 1u, SVC_A_OPAQUE, 0u},
    [SYS_PERM] = {SYS_PERM, "perm", 0u, 0u, SVC_A_OPAQUE, 0u},
};

UINT32 svc_call_count(void) { return g_svc_calls; }
UINT32 svc_refused_count(void) { return g_svc_refused; }

const svc_op_desc_t *svc_op_desc(UINT32 op) {
  if (op == 0u || op > SVC_OP_MAX) return &g_svc_ops[0];
  return &g_svc_ops[op];
}

int svc_op_valid(UINT32 op) {
  return op != 0u && op <= SVC_OP_MAX &&
         g_svc_ops[op].args != SVC_A_RESERVED;
}

int svc_is_transport(UINT32 op) {
  /* Transport operations have their own ABI on the trap path: fork needs
   * the real trap frame and wait rewrites its exit status there. Allowing
   * them on the service port would rebuild a frame with no caller context. */
  return svc_op_desc(op)->transport != 0u;
}

int svc_sandbox_denies(UINT32 flags, UINT32 op) {
  if (flags == 0u) return 0;
  if ((flags & SANDBOX_DENY_WRITE) != 0u) {
    switch (op) {
      case SYS_FWRITE: case SYS_PWRITE: case SYS_WRITEV:
      case SYS_MKDIR: case SYS_UNLINK: case SYS_RENAME: case SYS_LINK:
      case SYS_TRUNCATE: case SYS_FTRUNCATE: case SYS_RMDIR:
      case SYS_MOUNT: case SYS_UMOUNT: case SYS_SETUP:
      case SYS_POWEROFF: case SYS_REBOOT: case SYS_SESSION:
        return 1;
      default: break;
    }
  }
  if ((flags & SANDBOX_DENY_NET) != 0u) {
    if (op == SYS_HTTPS || op == SYS_UPDATE || op == SYS_NETPROTO ||
        op == SYS_FTPD || op == SYS_SMBD) return 1;
  }
  if ((flags & SANDBOX_DENY_EXEC) != 0u) {
    switch (op) {
      case SYS_FORK: case SYS_CLONE: case SYS_EXECVE:
      case SYS_PE32_EXEC: case SYS_WIN32: case SYS_KILL: case SYS_TGKILL:
        return 1;
      default: break;
    }
  }
  /* UPDATE also mutates the signature store, so write-only sandboxes refuse
   * it even when networking is otherwise allowed. */
  if ((flags & SANDBOX_DENY_WRITE) != 0u && op == SYS_UPDATE) return 1;
  return 0;
}

UINT32 svc_cap_for_op(UINT32 op) { return svc_op_desc(op)->cap; }

/* Answer the page-table part of svc_args_ok with the caller's address
 * space. ctx is the caller's cr3, passed as an opaque value. */
static int svc_page_perm(UINT64 va, int write, void *ctx) {
  vm_space_t sp;

  memset(&sp, 0, sizeof(sp));
  sp.pml4_phys = (UINT64)ctx & ~0xFFFULL;
  return vm_user_access(&sp, va, write) ? 0 : -1;
}

static void svc_report_refusal(UINT64 sender, UINT32 op, INT64 err) {
  g_svc_refused++;
  if (g_svc_refused <= 8u) {
    kputs("[SVC] refused op=");
    kputs_hex((UINT64)op);
    kputs(" sender=");
    kputs_hex(sender);
    kputs(" err=");
    kputs_hex((UINT64)err);
    kputs("\n");
  } else if (g_svc_refused == 9u) {
    kputs("[SVC] further refusals suppressed\n");
  }
}

static void svc_reply(task_t *t, UINT64 out, INT64 status) {
  if (out != 0u) {
    (void)user_copy(t->cr3, out, &status, sizeof(status), 1);
  }
}

/* Refuse a request and tell the caller why through its reply slot. */
static void svc_refuse(task_t *t, UINT64 sender, UINT32 op, INT64 err,
                       UINT64 out) {
  svc_report_refusal(sender, op, err);
  svc_reply(t, out, err);
}

/* Round a byte count up to pages without overflowing near UINT64_MAX. */
static UINT32 svc_pages(UINT64 bytes) {
  UINT64 pages = bytes / 4096u;

  if ((bytes & 0xFFFULL) != 0u) pages++;
  return pages > 0xFFFFFFFFULL ? 0u : (UINT32)pages;
}

/* The request handler. It runs in the caller's context: the caller's
 * address space is the one that is installed, so the operation writes into
 * the caller's buffers exactly as it did through the trap. */
static void svc_handle(UINT64 dst_port, UINT64 sender, UINT16 type,
                       UINT16 flags, const void *payload, UINT32 len,
                       void *ctx) {
  svc_req_t            req;
  task_t              *t;
  const svc_op_desc_t *desc;
  uid_t                uid;
  INT64                result;
  INT64                status;
  UINT32               cap;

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

  /* The reply slot is a user pointer too. A caller that hands us a bogus
   * one has nowhere to receive an errno, so stop before dispatching. */
  if (!svc_ptr_ok(req.out, (UINT64)sizeof(status), 1, svc_page_perm,
                  (void *)t->cr3)) {
    svc_report_refusal(sender, req.op, SVC_EFAULT);
    return;
  }

  if (!svc_op_valid(req.op)) {
    svc_refuse(t, sender, req.op, SVC_ENOSYS, req.out);
    return;
  }
  desc = svc_op_desc(req.op);

  if (svc_is_transport(req.op)) {
    svc_refuse(t, sender, req.op, SVC_EINVAL, req.out);
    return;
  }

  /* A compatibility process is held to its own gate: it may reach the
   * Win32 call and nothing else, even when it learns the native numbers. */
  if ((t->abi == TASK_ABI_WIN32 || t->abi == TASK_ABI_WOW32) &&
      req.op != SYS_WIN32 && req.op != SYS_EXIT) {
    svc_refuse(t, sender, req.op, SVC_EACCES, req.out);
    return;
  }

  /* Sandbox policy is checked before the capability table: a sandboxed task
   * may hold UID_CAP_NET/FS but must still be refused by its own policy. */
  if (svc_sandbox_denies(t->sandbox_flags, req.op) != 0) {
    svc_refuse(t, sender, req.op, SVC_EACCES, req.out);
    return;
  }

  cap = desc->cap;
  /* File and network operations are gated by the runtime permission table:
   * the first use by an untrusted app raises the unified modal dialog and
   * waits for the user's answer. A granted runtime permission stands in for
   * the static capability, so an app without UID_CAP_NET can still reach the
   * network after the user explicitly allows it. Trusted system components
   * bypass the prompt inside perm_gate(). */
  {
    UINT32 pbit = perm_bit_for_op(req.op);
    int runtime_ok = 0;

    if (pbit != 0u && uid != UID_KERNEL) {
      const uid_res_t *ur = uid_get(uid);
      const char *aname = (ur != 0) ? ur->name : "unknown";

      if (perm_gate(uid, aname, pbit) != 0) {
        svc_refuse(t, sender, req.op, SVC_EACCES, req.out);
        return;
      }
      runtime_ok = 1;
    }
    if (!runtime_ok && cap != 0u && uid_has(uid, cap) == 0) {
      svc_refuse(t, sender, req.op, SVC_EPERM, req.out);
      return;
    }
  }

  /* Pointer lanes and byte counts declared by the registry are checked
   * here, before any handler runs. OPAQUE operations carry structured
   * requests whose pointer lanes depend on a sub-op; their handlers own
   * the equivalent checks. */
  status = svc_args_ok(desc->args, req.a, req.b, req.c, req.d,
                       (UINT64)desc->max_len, svc_page_perm, (void *)t->cr3);
  if (status != SVC_OK) {
    svc_refuse(t, sender, req.op, status, req.out);
    return;
  }

  /* Memory and graphics objects also have a budget, not just a capability.
   * Each object an application creates consumes one slot of its UID; a
   * failed allocation gives the slot back. */
  if (req.op == SYS_VMEM_ALLOC && uid_charge_vmem(uid) == 0) {
    svc_refuse(t, sender, req.op, SVC_ENOMEM, req.out);
    return;
  }
  /* Anonymous mappings count against the UID's page budget. Without this
   * any application could map the whole of physical memory in a loop. */
  if (req.op == SYS_MMAP) {
    UINT32 pages = svc_pages(req.a);

    if (req.a == 0u || pages == 0u || uid_charge_mem(uid, pages) == 0) {
      svc_refuse(t, sender, req.op, SVC_ENOMEM, req.out);
      return;
    }
  }

  result = svc_invoke(req.op, req.a, req.b, req.c, req.d);
  if (req.op == SYS_MMAP && result <= 0) {
    uid_release_mem(uid, svc_pages(req.a));
  }
  if (req.op == SYS_MUNMAP && result == 0) {
    uid_release_mem(uid, svc_pages(req.b));
  }
  if (req.op == SYS_VMEM_ALLOC && result == 0) {
    uid_release_vmem(uid);
  }
  if (req.op == SYS_VMEM_FREE && result == 0) {
    uid_release_vmem(uid);
  }
  svc_reply(t, req.out, result);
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
  kputs("\" (");
  kputs_hex((UINT64)SVC_OP_MAX);
  kputs(" registered numbers)\n");
}
